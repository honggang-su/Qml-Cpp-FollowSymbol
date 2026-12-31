#include "qmlcppfollowsymbolplugin.h"
#include "registrationindex.h"

#include <QApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QRegularExpression>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>

#include <coreplugin/actionmanager/actioncontainer.h>
#include <coreplugin/actionmanager/actionmanager.h>
#include <coreplugin/actionmanager/command.h>
#include <coreplugin/coreconstants.h>
#include <coreplugin/editormanager/editormanager.h>
#include <coreplugin/icontext.h>
#include <cplusplus/CppDocument.h>
#include <cplusplus/Literals.h>
#include <cplusplus/Scope.h>
#include <cplusplus/Symbol.h>
#include <cppeditor/cppmodelmanager.h>
#include <languageclient/client.h>
#include <languageclient/documentsymbolcache.h>
#include <languageclient/languageclientmanager.h>
#include <languageclient/languageclientutils.h>
#include <languageserverprotocol/languagefeatures.h>
#include <languageserverprotocol/lsptypes.h>
#include <languageserverprotocol/textsynchronization.h>
#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>
#include <texteditor/textdocument.h>
#include <texteditor/texteditor.h>
#include <texteditor/texteditorconstants.h>
#include <utils/filepath.h>
#include <utils/link.h>

namespace QmlCppFollowSymbol::Constants {

// 注册索引由 RegistrationIndex 按文件增量维护（类型、上下文属性、图像提供者）。
const char ACTION_ID[] = "QmlCppFollowSymbol.Action";
const char MENU_ID[] = "QmlCppFollowSymbol.Menu";

}  // namespace QmlCppFollowSymbol::Constants

namespace QmlCppFollowSymbol::Internal {

QmlCppFollowSymbolPlugin::QmlCppFollowSymbolPlugin(void)
    : mFallbackInProgress(false)
    , mOwnFollowAction(nullptr)
    , mLastInterceptMs(0)
    , mRescanTimer(new QTimer(this))
{
    mInterceptTimer.start();
}

QmlCppFollowSymbolPlugin::~QmlCppFollowSymbolPlugin(void)
{
}

void QmlCppFollowSymbolPlugin::initialize(void)
{
    qWarning("[QmlCppFollowSymbol] initialize begin");
    Core::ActionContainer* menu = Core::ActionManager::createMenu(Constants::MENU_ID);
    menu->menu()->setTitle(QObject::tr("QmlCppFollowSymbol"));
    Core::ActionManager::actionContainer(Core::Constants::M_TOOLS)->addMenu(menu);

    Core::ActionBuilder(this, Constants::ACTION_ID)
        .setContext(Core::Context("QmlJSEditor.QMLJSEditor"))
        .addToContainer(Constants::MENU_ID)
        .setText(QObject::tr("Follow QML Symbol to C++"))
        .setDefaultKeySequence(QKeySequence("Ctrl+Alt+F"))
        .addOnTriggered(this, [this] { followSymbol(); });

    mRescanTimer->setSingleShot(true);
    mRescanTimer->setInterval(300);
    connect(mRescanTimer, &QTimer::timeout, this, &QmlCppFollowSymbolPlugin::flushPendingRescans);

    ProjectExplorer::ProjectManager* projectManager = ProjectExplorer::ProjectManager::instance();
    connect(projectManager, &ProjectExplorer::ProjectManager::projectAdded,
            this, &QmlCppFollowSymbolPlugin::handleProjectAdded);
    connect(projectManager, &ProjectExplorer::ProjectManager::projectRemoved,
            this, &QmlCppFollowSymbolPlugin::handleProjectRemoved);

    CppEditor::CppModelManager* modelManager = CppEditor::CppModelManager::instance();
    connect(modelManager, &CppEditor::CppModelManager::documentUpdated, this,
            [this](const CPlusPlus::Document::Ptr& document) {
                if (!document || document->filePath().isEmpty()) {
                    return;
                }
                scheduleFileRescan(document->filePath().toString(),
                                   QString::fromUtf8(document->utf8Source()));
            });
    connect(modelManager, &CppEditor::CppModelManager::sourceFilesRefreshed, this,
            [this](const QSet<Utils::FilePath>& files) {
                for (const Utils::FilePath& file : files) {
                    scheduleDiskRescan(file.toString());
                }
            });

    const QList<ProjectExplorer::Project*> projects = ProjectExplorer::ProjectManager::projects();
    for (ProjectExplorer::Project* project : projects) {
        initializeProjectIndex(project);
    }

    qApp->installEventFilter(this);
    qWarning("[QmlCppFollowSymbol] eventFilter installed");
}

void QmlCppFollowSymbolPlugin::extensionsInitialized(void)
{
}

ExtensionSystem::IPlugin::ShutdownFlag QmlCppFollowSymbolPlugin::aboutToShutdown(void)
{
    qApp->removeEventFilter(this);
    return SynchronousShutdown;
}

bool QmlCppFollowSymbolPlugin::eventFilter(QObject* watched, QEvent* event)
{
    const QEvent::Type eventType = event->type();
    if (eventType == QEvent::ShortcutOverride || eventType == QEvent::KeyPress) {
        const QKeyEvent* keyEvent = static_cast<QKeyEvent*>(event);
        if (keyEvent->key() != Qt::Key_F2 || keyEvent->modifiers() != Qt::NoModifier) {
            return ExtensionSystem::IPlugin::eventFilter(watched, event);
        }
    } else if (eventType == QEvent::MouseButtonPress) {
        const QMouseEvent* mouseEvent = static_cast<QMouseEvent*>(event);
        if (mouseEvent->button() != Qt::LeftButton
            || !(mouseEvent->modifiers() & Qt::ControlModifier)) {
            return ExtensionSystem::IPlugin::eventFilter(watched, event);
        }
    } else {
        return ExtensionSystem::IPlugin::eventFilter(watched, event);
    }

    TextEditor::BaseTextEditor* editor = TextEditor::BaseTextEditor::currentTextEditor();
    if (!editor || !editor->textDocument()) {
        return ExtensionSystem::IPlugin::eventFilter(watched, event);
    }

    const QString suffix = editor->textDocument()->filePath().suffix();
    if (suffix.compare("qml", Qt::CaseInsensitive) != 0
        && suffix.compare("js", Qt::CaseInsensitive) != 0) {
        return ExtensionSystem::IPlugin::eventFilter(watched, event);
    }

    const qint64 now = mInterceptTimer.elapsed();
    if (now - mLastInterceptMs < 200) {
        return true;
    }
    mLastInterceptMs = now;

    QTextCursor cursor = editor->textCursor();
    if (eventType == QEvent::MouseButtonPress) {
        const QMouseEvent* mouseEvent = static_cast<const QMouseEvent*>(event);
        TextEditor::TextEditorWidget* editorWidget = editor->editorWidget();
        if (editorWidget == nullptr) {
            return ExtensionSystem::IPlugin::eventFilter(watched, event);
        }
        const QPoint viewportPos = editorWidget->viewport()->mapFromGlobal(
            mouseEvent->globalPosition().toPoint());
        if (!editorWidget->viewport()->rect().contains(viewportPos)) {
            return ExtensionSystem::IPlugin::eventFilter(watched, event);
        }
        cursor = editorWidget->cursorForPosition(viewportPos);
        editor->setTextCursor(cursor);
    }

    if (eventType == QEvent::ShortcutOverride) {
        static_cast<QKeyEvent*>(event)->accept();
    }
    qWarning("[QmlCppFollowSymbol] eventFilter intercepted %s (type=%d)",
             eventType == QEvent::MouseButtonPress ? "Ctrl+Left" : "F2",
             static_cast<int>(eventType));
    followSymbol(cursor);
    return true;
}

QString QmlCppFollowSymbolPlugin::wordAt(const QString& line, int column) const
{
    static const QRegularExpression wordRegExp(QStringLiteral("[A-Za-z_][A-Za-z0-9_]*"));
    QRegularExpressionMatchIterator matches = wordRegExp.globalMatch(line);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        if (column >= match.capturedStart() && column < match.capturedEnd()) {
            return match.captured();
        }
    }
    return QString();
}

LanguageClient::Client* QmlCppFollowSymbolPlugin::findClient(
    ProjectExplorer::Project* project, const Utils::FilePath& filePath) const
{
    const QList<LanguageClient::Client*> clients = LanguageClient::LanguageClientManager::clients();
    qWarning("[QmlCppFollowSymbol] total clients=%d", clients.size());

    LanguageClient::Client* projectClient = nullptr;
    for (LanguageClient::Client* client : clients) {
        qWarning("[QmlCppFollowSymbol] candidate id=%s name=%s project=%p reachable=%d state=%d",
                 qPrintable(client->id().toString()), qPrintable(client->name()),
                 static_cast<void*>(client->project()), client->reachable() ? 1 : 0,
                 static_cast<int>(client->state()));
        if (!client->reachable() || client->project() != project) {
            continue;
        }
        const QString id = client->id().toString();
        const QString name = client->name();
        if (id.contains("clangd", Qt::CaseInsensitive)
            || name.contains("clangd", Qt::CaseInsensitive)) {
            return client;
        }
        if (projectClient == nullptr) {
            projectClient = client;
        }
    }
    if (projectClient != nullptr) {
        return projectClient;
    }
    return LanguageClient::LanguageClientManager::clientForFilePath(filePath);
}

bool QmlCppFollowSymbolPlugin::findInCodeModel(const QString& className)
{
    QElapsedTimer searchTimer;
    searchTimer.start();
    const CPlusPlus::Snapshot snapshot = CppEditor::CppModelManager::snapshot();
    qWarning("[QmlCppFollowSymbol] code model snapshot size=%d",
             snapshot.size());
    for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
        const CPlusPlus::Document::Ptr document = it.value();
        if (!document) {
            continue;
        }
        for (int i = 0; i < document->globalSymbolCount(); ++i) {
            CPlusPlus::Symbol* symbol = document->globalSymbolAt(i);
            if (symbol->asClass() == nullptr) {
                continue;
            }
            const CPlusPlus::Identifier* identifier = symbol->identifier();
            if (identifier == nullptr) {
                continue;
            }
            const QString name = QString::fromUtf8(identifier->chars(), identifier->size());
            if (name == className) {
                qWarning("[QmlCppFollowSymbol] HIT code model %s -> %s:%d elapsed=%lld ms",
                         qPrintable(name), qPrintable(symbol->filePath().toString()),
                         symbol->line(), static_cast<long long>(searchTimer.elapsed()));
                Core::EditorManager::openEditorAt(
                    Utils::Link(symbol->filePath(), symbol->line(), symbol->column()));
                return true;
            }
        }
    }
    qWarning("[QmlCppFollowSymbol] code model miss %s elapsed=%lld ms",
             qPrintable(className), static_cast<long long>(searchTimer.elapsed()));
    return false;
}

bool QmlCppFollowSymbolPlugin::findSymbolInCodeModel(const QString& symbolName,
                                                     const QString& preferredFilePath,
                                                     QString* filePath, int* line,
                                                     int* column) const
{
    QElapsedTimer searchTimer;
    searchTimer.start();
    const CPlusPlus::Snapshot snapshot = CppEditor::CppModelManager::snapshot();
    filePath->clear();
    *line = 0;
    *column = 0;
    for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
        const CPlusPlus::Document::Ptr document = it.value();
        if (!document) {
            continue;
        }
        for (int i = 0; i < document->globalSymbolCount(); ++i) {
            if (searchSymbol(document->globalSymbolAt(i), symbolName, preferredFilePath,
                             filePath, line, column)) {
                qWarning("[QmlCppFollowSymbol] HIT symbol %s -> %s:%d elapsed=%lld ms",
                         qPrintable(symbolName), qPrintable(*filePath), *line,
                         static_cast<long long>(searchTimer.elapsed()));
                return true;
            }
        }
    }
    if (!filePath->isEmpty()) {
        qWarning("[QmlCppFollowSymbol] HIT symbol %s -> %s:%d elapsed=%lld ms",
                 qPrintable(symbolName), qPrintable(*filePath), *line,
                 static_cast<long long>(searchTimer.elapsed()));
        return true;
    }
    qWarning("[QmlCppFollowSymbol] symbol miss %s elapsed=%lld ms",
             qPrintable(symbolName), static_cast<long long>(searchTimer.elapsed()));
    return false;
}

bool QmlCppFollowSymbolPlugin::searchSymbol(CPlusPlus::Symbol* symbol, const QString& symbolName,
                                            const QString& preferredFilePath,
                                            QString* filePath, int* line, int* column) const
{
    if (symbol == nullptr) {
        return false;
    }
    const CPlusPlus::Identifier* identifier = symbol->identifier();
    if (identifier != nullptr) {
        const QString name = QString::fromUtf8(identifier->chars(), identifier->size());
        if (name == symbolName) {
            const QString candidatePath = symbol->filePath().toString();
            const bool preferred = preferredFilePath.isEmpty()
                || candidatePath == preferredFilePath;
            if (preferred || filePath->isEmpty()) {
                *filePath = candidatePath;
                *line = symbol->line();
                *column = symbol->column();
                if (preferred) {
                    return true;
                }
            }
        }
    }
    if (const CPlusPlus::Scope* scope = symbol->asScope()) {
        for (int i = 0; i < scope->memberCount(); ++i) {
            if (searchSymbol(scope->memberAt(i), symbolName, preferredFilePath,
                             filePath, line, column)) {
                return true;
            }
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::findSymbolInFile(const QString& filePath,
                                                const QString& symbolName,
                                                int* line, int* column) const
{
    if (filePath.isEmpty() || symbolName.isEmpty()) {
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QString content = QString::fromUtf8(file.readAll());
    const QRegularExpression pattern(
        QStringLiteral("\\b[A-Za-z_][A-Za-z0-9_:<>]*\\s*[*&]?\\s*")
        + QRegularExpression::escape(symbolName)
        + QStringLiteral("\\b\\s*(?:;|=|\\(|\\{|,)"));
    QRegularExpressionMatchIterator matches = pattern.globalMatch(content);
    if (!matches.hasNext()) {
        return false;
    }
    const QRegularExpressionMatch match = matches.next();
    const int offset = match.capturedStart();
    *line = content.left(offset).count(QLatin1Char('\n')) + 1;
    *column = offset - content.lastIndexOf(QLatin1Char('\n'), offset - 1);
    return true;
}

ProjectExplorer::Project* QmlCppFollowSymbolPlugin::findProjectForFile(
    const Utils::FilePath& filePath) const
{
    ProjectExplorer::Project* project =
        ProjectExplorer::ProjectManager::projectForFile(filePath);
    if (project != nullptr) {
        return project;
    }

    const QString normalized = QDir::cleanPath(filePath.toString());
    ProjectExplorer::Project* bestMatch = nullptr;
    int bestLength = -1;
    const QList<ProjectExplorer::Project*> projects = ProjectExplorer::ProjectManager::projects();
    for (ProjectExplorer::Project* candidate : projects) {
        QString projectPath = QDir::cleanPath(candidate->projectDirectory().toString());
        if (!projectPath.endsWith(QLatin1Char('/'))) {
            projectPath.append(QLatin1Char('/'));
        }
        if (normalized.startsWith(projectPath, Qt::CaseInsensitive)
            && projectPath.size() > bestLength) {
            bestMatch = candidate;
            bestLength = projectPath.size();
        }
    }
    if (bestMatch != nullptr) {
        return bestMatch;
    }
    return ProjectExplorer::ProjectManager::startupProject();
}

void QmlCppFollowSymbolPlugin::followSymbol(void)
{
    TextEditor::BaseTextEditor* editor = TextEditor::BaseTextEditor::currentTextEditor();
    if (!editor) {
        mFollowTimer.start();
        qWarning("[QmlCppFollowSymbol] followSymbol entered");
        qWarning("[QmlCppFollowSymbol] no current editor, fallback");
        fallbackToBuiltin();
        return;
    }
    followSymbol(editor->textCursor());
}

void QmlCppFollowSymbolPlugin::followSymbol(const QTextCursor& cursor)
{
    mFollowTimer.start();
    qWarning("[QmlCppFollowSymbol] followSymbol entered");
    TextEditor::BaseTextEditor* editor = TextEditor::BaseTextEditor::currentTextEditor();
    if (!editor) {
        qWarning("[QmlCppFollowSymbol] no current editor, fallback");
        fallbackToBuiltin();
        return;
    }

    TextEditor::TextDocument* textDocument = editor->textDocument();
    if (!textDocument || !textDocument->document()) {
        qWarning("[QmlCppFollowSymbol] no text document, fallback");
        fallbackToBuiltin();
        return;
    }

    ProjectExplorer::Project* project = findProjectForFile(textDocument->filePath());
    if (!project) {
        qWarning("[QmlCppFollowSymbol] no project for file, fallback");
        fallbackToBuiltin();
        return;
    }

    const qint64 indexStartMs = mFollowTimer.elapsed();
    RegistrationIndex* index = ensureProjectIndex(project);
    if (index == nullptr) {
        qWarning("[QmlCppFollowSymbol] no project index, fallback");
        fallbackToBuiltin();
        return;
    }
    if (mRescanTimer->isActive()) {
        flushPendingRescans();
    }

    const QString token = wordAt(cursor.block().text(), cursor.columnNumber());
    const QString className = index->classNameFor(token);
    const QString headerPath = index->filePathFor(className);
    const QString symbolName = index->symbolNameFor(token);
    const QString symbolFilePath = index->symbolFilePathFor(token);
    const int symbolLine = index->symbolLineFor(token);
    qWarning("[QmlCppFollowSymbol] file=%s line=%d col=%d token=%s className=%s header=%s symbol=%s symbolFile=%s symbolLine=%d registrations=%d indexWait=%lld ms",
             qPrintable(textDocument->filePath().toString()), cursor.blockNumber() + 1,
             cursor.columnNumber(), qPrintable(token), qPrintable(className),
             qPrintable(headerPath), qPrintable(symbolName), qPrintable(symbolFilePath),
             symbolLine, index->count(),
             static_cast<long long>(mFollowTimer.elapsed() - indexStartMs));
    if (className.isEmpty() && symbolName.isEmpty()) {
        qWarning("[QmlCppFollowSymbol] no mapping, fallback");
        fallbackToBuiltin();
        return;
    }
    if (!className.isEmpty()) {
        if (findInCodeModel(className)) {
            return;
        }
        if (headerPath.isEmpty()) {
            qWarning("[QmlCppFollowSymbol] no header path, fallback");
            fallbackToBuiltin();
            return;
        }
    } else {
        QString targetFile;
        int targetLine = 0;
        int targetColumn = 0;
        if (findSymbolInCodeModel(symbolName, symbolFilePath,
                                  &targetFile, &targetLine, &targetColumn)) {
            Core::EditorManager::openEditorAt(
                Utils::Link(Utils::FilePath::fromString(targetFile), targetLine, targetColumn));
            return;
        }
        if (findSymbolInFile(symbolFilePath, symbolName, &targetLine, &targetColumn)) {
            qWarning("[QmlCppFollowSymbol] HIT symbol file %s -> %s:%d",
                     qPrintable(symbolName), qPrintable(symbolFilePath), targetLine);
            Core::EditorManager::openEditorAt(
                Utils::Link(Utils::FilePath::fromString(symbolFilePath), targetLine, targetColumn));
            return;
        }
        if (!symbolFilePath.isEmpty() && symbolLine > 0) {
            qWarning("[QmlCppFollowSymbol] HIT registration %s -> %s:%d",
                     qPrintable(symbolName), qPrintable(symbolFilePath), symbolLine);
            Core::EditorManager::openEditorAt(
                Utils::Link(Utils::FilePath::fromString(symbolFilePath), symbolLine, 1));
            return;
        }
        qWarning("[QmlCppFollowSymbol] symbol target not found, fallback");
        fallbackToBuiltin();
        return;
    }

    const Utils::FilePath filePath = Utils::FilePath::fromString(headerPath);
    LanguageClient::Client* client = findClient(project, filePath);
    qWarning("[QmlCppFollowSymbol] client=%p reachable=%d state=%d",
             static_cast<void*>(client), client ? client->reachable() : -1,
             client ? static_cast<int>(client->state()) : -1);
    if (!client || !client->reachable()) {
        qWarning("[QmlCppFollowSymbol] no reachable clangd client, fallback");
        fallbackToBuiltin();
        return;
    }

    const LanguageServerProtocol::DocumentUri uri = client->hostPathToServerUri(filePath);
    QFile file(filePath.toString());
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        LanguageServerProtocol::TextDocumentItem item;
        item.setUri(uri);
        item.setLanguageId("cpp");
        item.setVersion(1);
        item.setText(QString::fromUtf8(file.readAll()));
        client->sendMessage(LanguageServerProtocol::DidOpenTextDocumentNotification(
            LanguageServerProtocol::DidOpenTextDocumentParams(item)));
        qWarning("[QmlCppFollowSymbol] sent didOpen chars=%d", item.text().size());
    } else {
        qWarning("[QmlCppFollowSymbol] cannot open header file");
    }
    LanguageClient::DocumentSymbolCache* cache = client->documentSymbolCache();
    qWarning("[QmlCppFollowSymbol] requestSymbols uri=%s elapsed=%lld ms",
             qPrintable(uri.toString()), static_cast<long long>(mFollowTimer.elapsed()));
    connect(cache, &LanguageClient::DocumentSymbolCache::gotSymbols, this,
            [this, className, client](const LanguageServerProtocol::DocumentUri& gotUri,
                                      const LanguageServerProtocol::DocumentSymbolsResult& symbols) {
                handleSymbols(gotUri, symbols, className, client);
            },
            Qt::SingleShotConnection);
    cache->requestSymbols(uri, LanguageClient::Schedule::Now);
}

void QmlCppFollowSymbolPlugin::handleSymbols(
    const LanguageServerProtocol::DocumentUri& uri,
    const LanguageServerProtocol::DocumentSymbolsResult& symbols,
    const QString& className,
    LanguageClient::Client* client)
{
    qWarning("[QmlCppFollowSymbol] handleSymbols className=%s index=%zu elapsed=%lld ms",
             qPrintable(className), symbols.index(), static_cast<long long>(mFollowTimer.elapsed()));
    if (const auto* infos = std::get_if<QList<LanguageServerProtocol::SymbolInformation>>(&symbols)) {
        qWarning("[QmlCppFollowSymbol] SymbolInformation count=%d", infos->size());
        for (const LanguageServerProtocol::SymbolInformation& info : *infos) {
            if (info.name() == className && info.location().isValid()) {
                const Utils::Link link = info.location().toLink(client->hostPathMapper());
                qWarning("[QmlCppFollowSymbol] HIT SymbolInformation %s -> %s:%d",
                         qPrintable(info.name()),
                         qPrintable(link.targetFilePath.toString()), link.target.line);
                Core::EditorManager::openEditorAt(link);
                return;
            }
        }
    } else if (const auto* docs = std::get_if<QList<LanguageServerProtocol::DocumentSymbol>>(&symbols)) {
        qWarning("[QmlCppFollowSymbol] DocumentSymbol count=%d", docs->size());
        for (const LanguageServerProtocol::DocumentSymbol& symbol : *docs) {
            if (symbol.name() == className) {
                const LanguageServerProtocol::Position pos = symbol.range().start();
                const Utils::FilePath path = client->serverUriToHostPath(uri);
                qWarning("[QmlCppFollowSymbol] HIT DocumentSymbol %s -> %s:%d",
                         qPrintable(symbol.name()), qPrintable(path.toString()), pos.line() + 1);
                Core::EditorManager::openEditorAt(
                    Utils::Link(path, pos.line() + 1, pos.character() + 1));
                return;
            }
        }
    } else {
        qWarning("[QmlCppFollowSymbol] result is null (clangd returned no symbols)");
    }

    qWarning("[QmlCppFollowSymbol] symbol not found, fallback");
    fallbackToBuiltin();
}

void QmlCppFollowSymbolPlugin::fallbackToBuiltin(void)
{
    qWarning("[QmlCppFollowSymbol] fallbackToBuiltin entered, inProgress=%d elapsed=%lld ms",
             mFallbackInProgress ? 1 : 0, static_cast<long long>(mFollowTimer.elapsed()));
    if (mFallbackInProgress) {
        return;
    }

    mFallbackInProgress = true;
    int candidateCount = 0;
    for (Core::Command* command : Core::ActionManager::commands()) {
        if (command->id() == TextEditor::Constants::FOLLOW_SYMBOL_UNDER_CURSOR
            && command->action() != nullptr && command->action() != mOwnFollowAction) {
            ++candidateCount;
            qWarning("[QmlCppFollowSymbol] trigger builtin action=%p",
                     static_cast<void*>(command->action()));
            command->action()->trigger();
            break;
        }
    }
    qWarning("[QmlCppFollowSymbol] fallback candidates=%d", candidateCount);
    mFallbackInProgress = false;
}

void QmlCppFollowSymbolPlugin::initializeProjectIndex(ProjectExplorer::Project* project)
{
    if (project == nullptr) {
        return;
    }
    const QString projectPath = QDir::cleanPath(project->projectDirectory().toString());
    if (mProjectIndexes.contains(projectPath)) {
        return;
    }

    qWarning("[QmlCppFollowSymbol] index build begin project=%s", qPrintable(projectPath));
    QElapsedTimer buildTimer;
    buildTimer.start();
    QSharedPointer<RegistrationIndex> index(new RegistrationIndex);
    index->scanProject(projectPath);
    mProjectIndexes.insert(projectPath, index);
    qWarning("[QmlCppFollowSymbol] index built project=%s files=%d registrations=%d elapsed=%lld ms",
             qPrintable(projectPath), index->fileCount(), index->count(),
             static_cast<long long>(buildTimer.elapsed()));
}

void QmlCppFollowSymbolPlugin::removeProjectIndex(ProjectExplorer::Project* project)
{
    if (project == nullptr) {
        return;
    }
    const QString projectPath = QDir::cleanPath(project->projectDirectory().toString());
    if (!mProjectIndexes.remove(projectPath)) {
        return;
    }

    QString prefix = projectPath;
    if (!prefix.endsWith(QLatin1Char('/'))) {
        prefix.append(QLatin1Char('/'));
    }
    for (auto it = mPendingContents.begin(); it != mPendingContents.end();) {
        if (it.key().startsWith(prefix, Qt::CaseInsensitive)) {
            it = mPendingContents.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = mPendingDiskFiles.begin(); it != mPendingDiskFiles.end();) {
        if ((*it).startsWith(prefix, Qt::CaseInsensitive)) {
            it = mPendingDiskFiles.erase(it);
        } else {
            ++it;
        }
    }
    if (mPendingContents.isEmpty() && mPendingDiskFiles.isEmpty()) {
        mRescanTimer->stop();
    }
    qWarning("[QmlCppFollowSymbol] index cleared project=%s", qPrintable(projectPath));
}

RegistrationIndex* QmlCppFollowSymbolPlugin::ensureProjectIndex(ProjectExplorer::Project* project)
{
    if (project == nullptr) {
        return nullptr;
    }
    const QString projectPath = QDir::cleanPath(project->projectDirectory().toString());
    RegistrationIndex* index = projectIndex(projectPath);
    if (index != nullptr) {
        return index;
    }
    initializeProjectIndex(project);
    return projectIndex(projectPath);
}

RegistrationIndex* QmlCppFollowSymbolPlugin::projectIndex(const QString& projectPath) const
{
    const QSharedPointer<RegistrationIndex> index = mProjectIndexes.value(projectPath);
    return index.data();
}

RegistrationIndex* QmlCppFollowSymbolPlugin::indexForFile(const QString& filePath) const
{
    const QString normalized = QDir::cleanPath(QFileInfo(filePath).absoluteFilePath());
    QString bestPath;
    RegistrationIndex* bestIndex = nullptr;
    for (auto it = mProjectIndexes.constBegin(); it != mProjectIndexes.constEnd(); ++it) {
        QString prefix = it.key();
        if (!prefix.endsWith(QLatin1Char('/'))) {
            prefix.append(QLatin1Char('/'));
        }
        if (normalized.startsWith(prefix, Qt::CaseInsensitive)
            && prefix.size() > bestPath.size()) {
            bestPath = prefix;
            bestIndex = it.value().data();
        }
    }
    return bestIndex;
}

void QmlCppFollowSymbolPlugin::handleProjectAdded(ProjectExplorer::Project* project)
{
    initializeProjectIndex(project);
}

void QmlCppFollowSymbolPlugin::handleProjectRemoved(ProjectExplorer::Project* project)
{
    removeProjectIndex(project);
}

void QmlCppFollowSymbolPlugin::scheduleFileRescan(const QString& filePath, const QString& content)
{
    RegistrationIndex* index = indexForFile(filePath);
    if (index == nullptr || !index->isRelevantUpdate(filePath, content)) {
        return;
    }
    const QString normalized = QDir::cleanPath(QFileInfo(filePath).absoluteFilePath());
    mPendingDiskFiles.remove(normalized);
    mPendingContents.insert(normalized, content);
    mRescanTimer->start();
}

void QmlCppFollowSymbolPlugin::scheduleDiskRescan(const QString& filePath)
{
    RegistrationIndex* index = indexForFile(filePath);
    if (index == nullptr || !index->isTrackedFile(filePath)) {
        return;
    }
    const QString normalized = QDir::cleanPath(QFileInfo(filePath).absoluteFilePath());
    if (mPendingContents.contains(normalized)) {
        return;
    }
    mPendingDiskFiles.insert(normalized);
    mRescanTimer->start();
}

void QmlCppFollowSymbolPlugin::flushPendingRescans(void)
{
    mRescanTimer->stop();
    if (mPendingContents.isEmpty() && mPendingDiskFiles.isEmpty()) {
        return;
    }

    QElapsedTimer flushTimer;
    flushTimer.start();
    const QHash<QString, QString> pendingContents = mPendingContents;
    const QSet<QString> pendingDiskFiles = mPendingDiskFiles;
    mPendingContents.clear();
    mPendingDiskFiles.clear();

    for (auto it = pendingContents.constBegin(); it != pendingContents.constEnd(); ++it) {
        RegistrationIndex* index = indexForFile(it.key());
        if (index != nullptr) {
            index->updateFile(it.key(), it.value());
        }
    }
    for (const QString& filePath : pendingDiskFiles) {
        RegistrationIndex* index = indexForFile(filePath);
        if (index != nullptr) {
            index->updateFileFromDisk(filePath);
        }
    }
    qWarning("[QmlCppFollowSymbol] index updated files=%d elapsed=%lld ms",
             pendingContents.size() + pendingDiskFiles.size(),
             static_cast<long long>(flushTimer.elapsed()));
}

}  // namespace QmlCppFollowSymbol::Internal

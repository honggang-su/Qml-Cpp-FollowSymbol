#include "qmlcppfollowsymbolplugin.h"
#include "registrationindex.h"

#include <QApplication>
#include <QCursor>
#include <QDebug>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPointer>
#include <QRegularExpression>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTimer>
#include <QWidget>

#include <coreplugin/actionmanager/actioncontainer.h>
#include <coreplugin/actionmanager/actionmanager.h>
#include <coreplugin/actionmanager/command.h>
#include <coreplugin/coreconstants.h>
#include <coreplugin/editormanager/editormanager.h>
#include <coreplugin/icontext.h>
#include <cplusplus/CoreTypes.h>
#include <cplusplus/CppDocument.h>
#include <cplusplus/Literals.h>
#include <cplusplus/Scope.h>
#include <cplusplus/Symbol.h>
#include <cppeditor/cppmodelmanager.h>
#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>
#include <texteditor/textdocument.h>
#include <texteditor/texteditor.h>
#include <texteditor/texteditorconstants.h>
#include <texteditor/fontsettings.h>
#include <utils/filepath.h>
#include <utils/id.h>
#include <utils/link.h>

namespace QmlCppFollowSymbol::Constants {

// 注册索引由 RegistrationIndex 按文件增量维护（类型、上下文属性、图像提供者）。
const char ACTION_ID[] = "QmlCppFollowSymbol.Action";
const char MENU_ID[] = "QmlCppFollowSymbol.Menu";
const char HOVER_LINK_ID[] = "QmlCppFollowSymbol.HoverLink";

}  // namespace QmlCppFollowSymbol::Constants

namespace QmlCppFollowSymbol::Internal {

QmlCppFollowSymbolPlugin::QmlCppFollowSymbolPlugin(void)
    : mFallbackInProgress(false)
    , mOwnFollowAction(nullptr)
    , mLastInterceptMs(0)
    , mRescanTimer(new QTimer(this))
    , mHoverTimer(new QTimer(this))
    , mPendingHoverTokenStart(-1)
    , mPendingHoverTokenEnd(-1)
    , mHoverTokenStart(-1)
    , mHoverTokenEnd(-1)
    , mHoverLinkShown(false)
    , mHoverOverrideCursor(false)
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

    mHoverTimer->setSingleShot(true);
    mHoverTimer->setInterval(0);
    connect(mHoverTimer, &QTimer::timeout, this, &QmlCppFollowSymbolPlugin::flushHoverUpdate);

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
    clearHoverLink("shutdown");
    return SynchronousShutdown;
}

bool QmlCppFollowSymbolPlugin::eventFilter(QObject* watched, QEvent* event)
{
    const QEvent::Type eventType = event->type();
    if (eventType == QEvent::MouseMove) {
        const QMouseEvent* mouseEvent = static_cast<const QMouseEvent*>(event);
        if ((mouseEvent->modifiers() & Qt::ControlModifier) || mHoverEditorWidget != nullptr
            || mHoverTimer->isActive()) {
            if (handleHoverMouseMove(watched, mouseEvent)) {
                return true;
            }
        }
        return ExtensionSystem::IPlugin::eventFilter(watched, event);
    }
    if (eventType == QEvent::KeyPress || eventType == QEvent::KeyRelease) {
        const QKeyEvent* keyEvent = static_cast<const QKeyEvent*>(event);
        if (keyEvent->key() == Qt::Key_Control) {
            handleHoverModifierChanged(eventType == QEvent::KeyPress);
            return ExtensionSystem::IPlugin::eventFilter(watched, event);
        }
    }
    if (eventType == QEvent::Leave) {
        QWidget* widget = qobject_cast<QWidget*>(watched);
        if (widget != nullptr) {
            TextEditor::TextEditorWidget* hoverEditor = mHoverEditorWidget.data();
            if (hoverEditor == nullptr) {
                hoverEditor = mPendingHoverEditorWidget.data();
            }
            if (hoverEditor != nullptr && widget == hoverEditor->viewport()) {
                mHoverTimer->stop();
                mPendingHoverEditorWidget = nullptr;
                clearHoverLink("leave");
            }
        }
        return ExtensionSystem::IPlugin::eventFilter(watched, event);
    }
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

bool QmlCppFollowSymbolPlugin::findClassInCodeModel(const QString& className,
                                                    QString* filePath, int* line,
                                                    int* column) const
{
    filePath->clear();
    *line = 0;
    *column = 0;
    const CPlusPlus::Snapshot snapshot = CppEditor::CppModelManager::snapshot();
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
                *filePath = symbol->filePath().toString();
                *line = symbol->line();
                *column = symbol->column();
                return true;
            }
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::locateClassWithCodeModel(const QString& className,
                                                        QString* filePath, int* line,
                                                        int* column)
{
    const bool hit = findClassInCodeModel(className, filePath, line, column);
    if (hit) {
        qWarning("[QmlCppFollowSymbol] HIT code model %s -> %s:%d:%d",
                 qPrintable(className), qPrintable(*filePath), *line, *column);
    } else {
        qWarning("[QmlCppFollowSymbol] code model miss %s", qPrintable(className));
    }
    return hit;
}

bool QmlCppFollowSymbolPlugin::findInCodeModel(const QString& className)
{
    QElapsedTimer searchTimer;
    searchTimer.start();
    QString filePath;
    int line = 0;
    int column = 0;
    if (findClassInCodeModel(className, &filePath, &line, &column)) {
        qWarning("[QmlCppFollowSymbol] HIT code model %s -> %s:%d elapsed=%lld ms",
                 qPrintable(className), qPrintable(filePath), line,
                 static_cast<long long>(searchTimer.elapsed()));
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(filePath), line, qMax(0, column - 1)));
        return true;
    }
    qWarning("[QmlCppFollowSymbol] code model miss %s elapsed=%lld ms",
             qPrintable(className), static_cast<long long>(searchTimer.elapsed()));
    return false;
}

bool QmlCppFollowSymbolPlugin::findSymbolInCodeModel(const QString& symbolName,
                                                     const QString& preferredFilePath,
                                                     QString* filePath, int* line,
                                                     int* column, bool verbose) const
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
                             filePath, line, column, nullptr)) {
                if (verbose) {
                    qWarning("[QmlCppFollowSymbol] HIT symbol %s -> %s:%d elapsed=%lld ms",
                             qPrintable(symbolName), qPrintable(*filePath), *line,
                             static_cast<long long>(searchTimer.elapsed()));
                }
                return true;
            }
        }
    }
    if (!filePath->isEmpty()) {
        if (verbose) {
            qWarning("[QmlCppFollowSymbol] HIT symbol %s -> %s:%d elapsed=%lld ms",
                     qPrintable(symbolName), qPrintable(*filePath), *line,
                     static_cast<long long>(searchTimer.elapsed()));
        }
        return true;
    }
    if (verbose) {
        qWarning("[QmlCppFollowSymbol] symbol miss %s elapsed=%lld ms",
                 qPrintable(symbolName), static_cast<long long>(searchTimer.elapsed()));
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::searchSymbol(CPlusPlus::Symbol* symbol, const QString& symbolName,
                                            const QString& preferredFilePath,
                                            QString* filePath, int* line, int* column,
                                            QString* typeName) const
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
                if (typeName != nullptr) {
                    *typeName = symbolTypeName(symbol);
                }
                if (preferred) {
                    return true;
                }
            }
        }
    }
    if (const CPlusPlus::Scope* scope = symbol->asScope()) {
        for (int i = 0; i < scope->memberCount(); ++i) {
            if (searchSymbol(scope->memberAt(i), symbolName, preferredFilePath,
                             filePath, line, column, typeName)) {
                return true;
            }
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::findSymbolTypeName(const QString& symbolName,
                                                  const QString& preferredFilePath,
                                                  QString* typeName) const
{
    typeName->clear();
    const CPlusPlus::Snapshot snapshot = CppEditor::CppModelManager::snapshot();
    QString filePath;
    int line = 0;
    int column = 0;
    for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
        const CPlusPlus::Document::Ptr document = it.value();
        if (!document) {
            continue;
        }
        for (int i = 0; i < document->globalSymbolCount(); ++i) {
            if (searchSymbol(document->globalSymbolAt(i), symbolName, preferredFilePath,
                             &filePath, &line, &column, typeName)) {
                return !typeName->isEmpty();
            }
        }
    }
    return !typeName->isEmpty();
}

QString QmlCppFollowSymbolPlugin::symbolTypeName(CPlusPlus::Symbol* symbol) const
{
    if (symbol == nullptr) {
        return QString();
    }
    CPlusPlus::FullySpecifiedType type;
    if (const CPlusPlus::Function* function = symbol->asFunction()) {
        type = function->returnType();
    } else {
        type = symbol->type();
    }
    while (type.type() != nullptr) {
        if (const CPlusPlus::PointerType* pointer = type->asPointerType()) {
            type = pointer->elementType();
            continue;
        }
        if (const CPlusPlus::ReferenceType* reference = type->asReferenceType()) {
            type = reference->elementType();
            continue;
        }
        if (const CPlusPlus::ArrayType* array = type->asArrayType()) {
            type = array->elementType();
            continue;
        }
        if (const CPlusPlus::NamedType* named = type->asNamedType()) {
            const CPlusPlus::Name* name = named->name();
            if (name != nullptr) {
                const CPlusPlus::Identifier* identifier = name->identifier();
                if (identifier != nullptr) {
                    return QString::fromUtf8(identifier->chars(), identifier->size());
                }
            }
            break;
        }
        break;
    }
    return QString();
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

int QmlCppFollowSymbolPlugin::wordStartAt(const QString& line, int column) const
{
    static const QRegularExpression wordRegExp(QStringLiteral("[A-Za-z_][A-Za-z0-9_]*"));
    QRegularExpressionMatchIterator matches = wordRegExp.globalMatch(line);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        if (column >= match.capturedStart() && column < match.capturedEnd()) {
            return match.capturedStart();
        }
    }
    return -1;
}

bool QmlCppFollowSymbolPlugin::findMemberAccess(const QString& line, int column,
                                                QString* receiver, QString* member) const
{
    const int tokenStart = wordStartAt(line, column);
    if (tokenStart < 0) {
        return false;
    }
    int pos = tokenStart - 1;
    while (pos >= 0 && line.at(pos).isSpace()) {
        --pos;
    }
    if (pos < 0 || line.at(pos) != QLatin1Char('.')) {
        return false;
    }
    --pos;
    while (pos >= 0 && line.at(pos).isSpace()) {
        --pos;
    }
    const int receiverEnd = pos + 1;
    while (pos >= 0
           && (line.at(pos).isLetterOrNumber() || line.at(pos) == QLatin1Char('_'))) {
        --pos;
    }
    const int receiverStart = pos + 1;
    if (receiverStart >= receiverEnd) {
        return false;
    }
    *receiver = line.mid(receiverStart, receiverEnd - receiverStart);
    *member = wordAt(line, column);
    return !receiver->isEmpty() && !member->isEmpty();
}

bool QmlCppFollowSymbolPlugin::resolveReceiverClass(const RegistrationIndex& index,
                                                    const QString& receiver,
                                                    QString* className) const
{
    const QString registeredClass = index.classNameFor(receiver);
    if (!registeredClass.isEmpty()) {
        *className = registeredClass;
        return true;
    }
    const QString symbolName = index.symbolNameFor(receiver);
    if (symbolName.isEmpty()) {
        return false;
    }
    const QString preferredFile = index.symbolFilePathFor(receiver);
    QString typeName;
    if (!findSymbolTypeName(symbolName, preferredFile, &typeName) || typeName.isEmpty()) {
        typeName = findVariableTypeInFile(preferredFile, symbolName);
    }
    if (typeName.isEmpty()) {
        return false;
    }
    *className = typeName;
    return true;
}

QString QmlCppFollowSymbolPlugin::findVariableTypeInFile(const QString& filePath,
                                                        const QString& symbolName) const
{
    if (filePath.isEmpty() || symbolName.isEmpty()) {
        return QString();
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    const QString content = QString::fromUtf8(file.readAll());
    static const QRegularExpression keywordRegExp(
        QStringLiteral("^(?:return|new|delete|throw|case|else|if|while|for|switch|using|typedef|"
                       "const|static|auto|extern|register|volatile|mutable|class|struct|typename|"
                       "operator|sizeof|co_return|co_await|co_yield)$"));
    const QRegularExpression pattern(
        QStringLiteral("\\b([A-Za-z_][A-Za-z0-9_:]*)(?:\\s*[*&]+\\s*|\\s+)")
        + QRegularExpression::escape(symbolName)
        + QStringLiteral("\\b\\s*(?:;|=|\\{|\\(|,)"));
    QRegularExpressionMatchIterator matches = pattern.globalMatch(content);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        const QString typeName = match.captured(1);
        if (!keywordRegExp.match(typeName).hasMatch()) {
            return typeName;
        }
    }
    return QString();
}

bool QmlCppFollowSymbolPlugin::findMethodInClass(const QString& className,
                                                 const QString& methodName,
                                                 QString* filePath, int* line,
                                                 int* column) const
{
    const CPlusPlus::Snapshot snapshot = CppEditor::CppModelManager::snapshot();
    for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
        const CPlusPlus::Document::Ptr document = it.value();
        if (!document) {
            continue;
        }
        for (int i = 0; i < document->globalSymbolCount(); ++i) {
            CPlusPlus::Class* classSymbol = document->globalSymbolAt(i)->asClass();
            if (classSymbol == nullptr) {
                continue;
            }
            const CPlusPlus::Identifier* classIdentifier = classSymbol->identifier();
            if (classIdentifier == nullptr) {
                continue;
            }
            const QString currentClassName = QString::fromUtf8(classIdentifier->chars(),
                                                               classIdentifier->size());
            if (currentClassName != className) {
                continue;
            }
            for (int j = 0; j < classSymbol->memberCount(); ++j) {
                CPlusPlus::Symbol* member = classSymbol->memberAt(j);
                if (member == nullptr || member->asFunction() == nullptr) {
                    continue;
                }
                const CPlusPlus::Identifier* memberIdentifier = member->identifier();
                if (memberIdentifier == nullptr) {
                    continue;
                }
                const QString currentMemberName = QString::fromUtf8(memberIdentifier->chars(),
                                                                    memberIdentifier->size());
                if (currentMemberName != methodName) {
                    continue;
                }
                *filePath = member->filePath().toString();
                *line = member->line();
                *column = member->column();
                return true;
            }
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::findMethodInFile(const QString& filePath,
                                                const QString& methodName,
                                                int* line, int* column) const
{
    if (filePath.isEmpty() || methodName.isEmpty()) {
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QString content = QString::fromUtf8(file.readAll());
    static const QRegularExpression callPrefixRegExp(
        QStringLiteral("(?:^|[^A-Za-z0-9_])(?:return|else|if|while|for|switch|catch|throw|new|"
                       "delete|case|co_return|co_await)$"));
    const QRegularExpression pattern(QStringLiteral("\\b")
                                     + QRegularExpression::escape(methodName)
                                     + QStringLiteral("\\s*\\("));
    QRegularExpressionMatchIterator matches = pattern.globalMatch(content);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        const int offset = match.capturedStart();
        const int lineStart = content.lastIndexOf(QLatin1Char('\n'), offset - 1) + 1;
        const QString prefix = content.mid(lineStart, offset - lineStart).trimmed();
        if (prefix.isEmpty()) {
            continue;
        }
        const QChar last = prefix.at(prefix.size() - 1);
        if (!(last.isLetterOrNumber() || last == QLatin1Char('_') || last == QLatin1Char('*')
              || last == QLatin1Char('&') || last == QLatin1Char('>'))) {
            continue;
        }
        if (callPrefixRegExp.match(prefix).hasMatch()) {
            continue;
        }
        int depth = 0;
        int pos = match.capturedEnd() - 1;
        for (; pos < content.size(); ++pos) {
            const QChar ch = content.at(pos);
            if (ch == QLatin1Char('(')) {
                ++depth;
            } else if (ch == QLatin1Char(')')) {
                --depth;
                if (depth == 0) {
                    ++pos;
                    break;
                }
            }
        }
        if (depth != 0) {
            continue;
        }
        while (pos < content.size() && content.at(pos).isSpace()) {
            ++pos;
        }
        const QString tail = content.mid(pos, 16);
        if (!(tail.startsWith(QLatin1Char(';')) || tail.startsWith(QLatin1Char('{'))
              || tail.startsWith(QLatin1String("const")) || tail.startsWith(QLatin1String("override"))
              || tail.startsWith(QLatin1String("noexcept")) || tail.startsWith(QLatin1String("final"))
              || tail.startsWith(QLatin1String("->")) || tail.startsWith(QLatin1Char(':')))) {
            continue;
        }
        *line = content.left(offset).count(QLatin1Char('\n')) + 1;
        *column = offset - content.lastIndexOf(QLatin1Char('\n'), offset - 1);
        return true;
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::findMemberChain(const QString& line, int column,
                                               QStringList* chain) const
{
    chain->clear();
    const int tokenStart = wordStartAt(line, column);
    if (tokenStart < 0) {
        return false;
    }
    int tokenEnd = tokenStart;
    while (tokenEnd < line.size()
           && (line.at(tokenEnd).isLetterOrNumber() || line.at(tokenEnd) == QLatin1Char('_'))) {
        ++tokenEnd;
    }
    chain->prepend(line.mid(tokenStart, tokenEnd - tokenStart));
    int pos = tokenStart - 1;
    while (true) {
        while (pos >= 0 && line.at(pos).isSpace()) {
            --pos;
        }
        if (pos < 0 || line.at(pos) != QLatin1Char('.')) {
            break;
        }
        --pos;
        while (pos >= 0 && line.at(pos).isSpace()) {
            --pos;
        }
        const int receiverEnd = pos + 1;
        while (pos >= 0
               && (line.at(pos).isLetterOrNumber() || line.at(pos) == QLatin1Char('_'))) {
            --pos;
        }
        const int receiverStart = pos + 1;
        if (receiverStart >= receiverEnd) {
            chain->clear();
            return false;
        }
        chain->prepend(line.mid(receiverStart, receiverEnd - receiverStart));
    }
    return chain->size() >= 2;
}

bool QmlCppFollowSymbolPlugin::isMemberCall(const QString& line, int column) const
{
    const int tokenStart = wordStartAt(line, column);
    if (tokenStart < 0) {
        return false;
    }
    int pos = tokenStart;
    while (pos < line.size()
           && (line.at(pos).isLetterOrNumber() || line.at(pos) == QLatin1Char('_'))) {
        ++pos;
    }
    while (pos < line.size() && line.at(pos).isSpace()) {
        ++pos;
    }
    return pos < line.size() && line.at(pos) == QLatin1Char('(');
}

QString QmlCppFollowSymbolPlugin::maskedCode(const QString& content) const
{
    QString masked = content;
    int state = 0;  // 0 普通代码, 1 行注释, 2 块注释, 3 字符串, 4 字符
    for (int i = 0; i < masked.size(); ++i) {
        const QChar ch = masked.at(i);
        const QChar next = (i + 1 < masked.size()) ? masked.at(i + 1) : QChar();
        if (state == 0) {
            if (ch == QLatin1Char('/') && next == QLatin1Char('/')) {
                masked[i] = QLatin1Char(' ');
                masked[i + 1] = QLatin1Char(' ');
                ++i;
                state = 1;
            } else if (ch == QLatin1Char('/') && next == QLatin1Char('*')) {
                masked[i] = QLatin1Char(' ');
                masked[i + 1] = QLatin1Char(' ');
                ++i;
                state = 2;
            } else if (ch == QLatin1Char('"')) {
                masked[i] = QLatin1Char(' ');
                state = 3;
            } else if (ch == QLatin1Char('\'')) {
                masked[i] = QLatin1Char(' ');
                state = 4;
            }
        } else if (state == 1) {
            if (ch == QLatin1Char('\n')) {
                state = 0;
            } else {
                masked[i] = QLatin1Char(' ');
            }
        } else if (state == 2) {
            if (ch == QLatin1Char('*') && next == QLatin1Char('/')) {
                masked[i] = QLatin1Char(' ');
                masked[i + 1] = QLatin1Char(' ');
                ++i;
                state = 0;
            } else if (ch != QLatin1Char('\n')) {
                masked[i] = QLatin1Char(' ');
            }
        } else {
            const QChar quote = (state == 3) ? QLatin1Char('"') : QLatin1Char('\'');
            if (ch == QLatin1Char('\\')) {
                masked[i] = QLatin1Char(' ');
                if (i + 1 < masked.size()) {
                    masked[i + 1] = QLatin1Char(' ');
                    ++i;
                }
            } else if (ch == quote) {
                masked[i] = QLatin1Char(' ');
                state = 0;
            } else if (ch != QLatin1Char('\n')) {
                masked[i] = QLatin1Char(' ');
            }
        }
    }
    return masked;
}

QString QmlCppFollowSymbolPlugin::simpleTypeName(const QString& typeName) const
{
    QString name = typeName.trimmed();
    const int templateStart = name.indexOf(QLatin1Char('<'));
    if (templateStart >= 0) {
        name = name.left(templateStart);
    }
    static const QRegularExpression qualifierRegExp(QStringLiteral("\\b(?:const|volatile)\\b"));
    name.remove(qualifierRegExp);
    name.remove(QLatin1Char('*'));
    name.remove(QLatin1Char('&'));
    name = name.trimmed();
    const int separator = name.lastIndexOf(QLatin1String("::"));
    if (separator >= 0) {
        name = name.mid(separator + 2);
    }
    return name.trimmed();
}

bool QmlCppFollowSymbolPlugin::findPropertyInContent(const QString& content,
                                                     const QString& className,
                                                     const QString& propertyName,
                                                     QString* typeName, int* line,
                                                     int* column) const
{
    if (typeName != nullptr) {
        typeName->clear();
    }
    *line = 0;
    *column = 0;
    const QString masked = maskedCode(content);

    int bodyStart = 0;
    int bodyEnd = masked.size();
    if (!className.isEmpty()) {
        const QRegularExpression classRegExp(
            QStringLiteral("\\b(?:class|struct)\\s+") + QRegularExpression::escape(className)
            + QStringLiteral("\\b"));
        bool foundBody = false;
        QRegularExpressionMatchIterator classMatches = classRegExp.globalMatch(masked);
        while (classMatches.hasNext()) {
            const QRegularExpressionMatch classMatch = classMatches.next();
            int pos = classMatch.capturedEnd();
            while (pos < masked.size() && masked.at(pos).isSpace()) {
                ++pos;
            }
            if (pos >= masked.size() || masked.at(pos) == QLatin1Char(';')) {
                continue;
            }
            const int openBrace = masked.indexOf(QLatin1Char('{'), pos);
            const int semicolon = masked.indexOf(QLatin1Char(';'), pos);
            if (openBrace < 0 || (semicolon >= 0 && semicolon < openBrace)) {
                continue;
            }
            int depth = 1;
            int closeBrace = openBrace + 1;
            for (; closeBrace < masked.size(); ++closeBrace) {
                const QChar ch = masked.at(closeBrace);
                if (ch == QLatin1Char('{')) {
                    ++depth;
                } else if (ch == QLatin1Char('}')) {
                    --depth;
                    if (depth == 0) {
                        break;
                    }
                }
            }
            if (depth != 0) {
                continue;
            }
            bodyStart = openBrace + 1;
            bodyEnd = closeBrace;
            foundBody = true;
            break;
        }
        if (!foundBody) {
            return false;
        }
    }
    const QString body = masked.mid(bodyStart, bodyEnd - bodyStart);

    static const QRegularExpression qPropertyRegExp(QStringLiteral("\\bQ_PROPERTY\\s*\\("));
    static const QRegularExpression attributeRegExp(
        QStringLiteral("\\b(?:READ|WRITE|MEMBER|RESET|NOTIFY|REVISION|DESIGNABLE|SCRIPTABLE|"
                       "STORED|USER|BINDABLE|CONSTANT|FINAL|REQUIRED)\\b"));
    static const QRegularExpression nameRegExp(
        QStringLiteral("([A-Za-z_][A-Za-z0-9_]*)\\s*$"));
    QRegularExpressionMatchIterator propertyMatches = qPropertyRegExp.globalMatch(body);
    while (propertyMatches.hasNext()) {
        const QRegularExpressionMatch match = propertyMatches.next();
        const int innerStart = match.capturedEnd();
        int depth = 1;
        int pos = innerStart;
        for (; pos < body.size(); ++pos) {
            const QChar ch = body.at(pos);
            if (ch == QLatin1Char('(')) {
                ++depth;
            } else if (ch == QLatin1Char(')')) {
                --depth;
                if (depth == 0) {
                    break;
                }
            }
        }
        if (depth != 0) {
            continue;
        }
        const QString inner = body.mid(innerStart, pos - innerStart);
        const QRegularExpressionMatch attributeMatch = attributeRegExp.match(inner);
        const int prefixLength = attributeMatch.hasMatch()
            ? attributeMatch.capturedStart() : inner.size();
        const QString prefix = inner.left(prefixLength);
        const QRegularExpressionMatch nameMatch = nameRegExp.match(prefix);
        if (!nameMatch.hasMatch() || nameMatch.captured(1) != propertyName) {
            continue;
        }
        const int nameOffset = bodyStart + innerStart + nameMatch.capturedStart(1);
        *line = masked.left(nameOffset).count(QLatin1Char('\n')) + 1;
        const int lineStart = masked.lastIndexOf(QLatin1Char('\n'), nameOffset - 1) + 1;
        *column = nameOffset - lineStart + 1;
        if (typeName != nullptr) {
            *typeName = prefix.left(nameMatch.capturedStart(1)).trimmed();
        }
        return true;
    }

    static const QRegularExpression macroRegExp(
        QStringLiteral("\\bREGISTER_QML_PROPERTY\\s*\\("));
    QRegularExpressionMatchIterator macroMatches = macroRegExp.globalMatch(body);
    while (macroMatches.hasNext()) {
        const QRegularExpressionMatch match = macroMatches.next();
        const int invocationLineStart = body.lastIndexOf(QLatin1Char('\n'),
                                                        match.capturedStart()) + 1;
        const QString invocationPrefix =
            body.mid(invocationLineStart, match.capturedStart() - invocationLineStart).trimmed();
        if (invocationPrefix.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const int innerStart = match.capturedEnd();
        int depth = 1;
        int pos = innerStart;
        for (; pos < body.size(); ++pos) {
            const QChar ch = body.at(pos);
            if (ch == QLatin1Char('(')) {
                ++depth;
            } else if (ch == QLatin1Char(')')) {
                --depth;
                if (depth == 0) {
                    break;
                }
            }
        }
        if (depth != 0) {
            continue;
        }
        QStringList arguments;
        QList<int> argumentStarts;
        int argumentStart = innerStart;
        int angleDepth = 0;
        int parenDepth = 0;
        for (int i = innerStart; i <= pos; ++i) {
            const QChar ch = body.at(i);
            if (ch == QLatin1Char('<')) {
                ++angleDepth;
            } else if (ch == QLatin1Char('>')) {
                if (angleDepth > 0) {
                    --angleDepth;
                }
            } else if (ch == QLatin1Char('(')) {
                ++parenDepth;
            } else if (ch == QLatin1Char(')')) {
                if (parenDepth > 0) {
                    --parenDepth;
                }
            }
            if ((ch == QLatin1Char(',') && angleDepth == 0 && parenDepth == 0) || i == pos) {
                arguments.append(body.mid(argumentStart, i - argumentStart).trimmed());
                argumentStarts.append(argumentStart);
                argumentStart = i + 1;
            }
        }
        if (arguments.size() < 2 || arguments.at(1) != propertyName) {
            continue;
        }
        int nameOffset = argumentStarts.at(1);
        while (nameOffset < pos && body.at(nameOffset).isSpace()) {
            ++nameOffset;
        }
        nameOffset += bodyStart;
        *line = masked.left(nameOffset).count(QLatin1Char('\n')) + 1;
        const int lineStart = masked.lastIndexOf(QLatin1Char('\n'), nameOffset - 1) + 1;
        *column = nameOffset - lineStart + 1;
        if (typeName != nullptr) {
            *typeName = arguments.at(0);
        }
        return true;
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::findPropertyInFile(const QString& filePath,
                                                  const QString& className,
                                                  const QString& propertyName,
                                                  QString* typeName, int* line,
                                                  int* column) const
{
    if (filePath.isEmpty() || propertyName.isEmpty()) {
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QString content = QString::fromUtf8(file.readAll());
    return findPropertyInContent(content, className, propertyName, typeName, line, column);
}

bool QmlCppFollowSymbolPlugin::findEnumValueInFile(const QString& filePath,
                                                  const QString& className,
                                                  const QString& enumTypeName,
                                                  const QString& enumValue,
                                                  int* line, int* column) const
{
    if (filePath.isEmpty() || enumValue.isEmpty()) {
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QString content = QString::fromUtf8(file.readAll());
    return findEnumValueInContent(content, className, enumTypeName, enumValue, line, column);
}

bool QmlCppFollowSymbolPlugin::findEnumValueInContent(const QString& content,
                                                      const QString& className,
                                                      const QString& enumTypeName,
                                                      const QString& enumValue,
                                                      int* line, int* column) const
{
    *line = 0;
    *column = 0;
    const QString masked = maskedCode(content);
    const auto positionAtOffset = [&](int offset) {
        *line = masked.left(offset).count(QLatin1Char('\n')) + 1;
        const int lineStart = masked.lastIndexOf(QLatin1Char('\n'), offset - 1) + 1;
        *column = offset - lineStart + 1;
    };

    int bodyStart = 0;
    int bodyEnd = masked.size();
    if (!className.isEmpty()) {
        const QRegularExpression classRegExp(
            QStringLiteral("\\b(?:class|struct)\\s+") + QRegularExpression::escape(className)
            + QStringLiteral("\\b"));
        bool foundBody = false;
        QRegularExpressionMatchIterator classMatches = classRegExp.globalMatch(masked);
        while (classMatches.hasNext()) {
            const QRegularExpressionMatch classMatch = classMatches.next();
            int pos = classMatch.capturedEnd();
            while (pos < masked.size() && masked.at(pos).isSpace()) {
                ++pos;
            }
            if (pos >= masked.size() || masked.at(pos) == QLatin1Char(';')) {
                continue;
            }
            const int openBrace = masked.indexOf(QLatin1Char('{'), pos);
            const int semicolon = masked.indexOf(QLatin1Char(';'), pos);
            if (openBrace < 0 || (semicolon >= 0 && semicolon < openBrace)) {
                continue;
            }
            int depth = 1;
            int closeBrace = openBrace + 1;
            for (; closeBrace < masked.size(); ++closeBrace) {
                const QChar ch = masked.at(closeBrace);
                if (ch == QLatin1Char('{')) {
                    ++depth;
                } else if (ch == QLatin1Char('}')) {
                    --depth;
                    if (depth == 0) {
                        break;
                    }
                }
            }
            if (depth != 0) {
                continue;
            }
            bodyStart = openBrace + 1;
            bodyEnd = closeBrace;
            foundBody = true;
            break;
        }
        if (!foundBody) {
            return false;
        }
    }

    const QString body = masked.mid(bodyStart, bodyEnd - bodyStart);
    static const QRegularExpression enumRegExp(
        QStringLiteral("\\benum\\s+(?:(?:class|struct)\\s+)?([A-Za-z_][A-Za-z0-9_]*)?[^;{]*\\{"));
    static const QRegularExpression itemRegExp(
        QStringLiteral("^\\s*([A-Za-z_][A-Za-z0-9_]*)\\s*(?:=|$)"));

    QRegularExpressionMatchIterator enumMatches = enumRegExp.globalMatch(body);
    while (enumMatches.hasNext()) {
        const QRegularExpressionMatch enumMatch = enumMatches.next();
        const QString currentEnumName = enumMatch.captured(1);
        const int openBrace = enumMatch.capturedEnd() - 1;
        int depth = 1;
        int closeBrace = openBrace + 1;
        for (; closeBrace < body.size(); ++closeBrace) {
            const QChar ch = body.at(closeBrace);
            if (ch == QLatin1Char('{')) {
                ++depth;
            } else if (ch == QLatin1Char('}')) {
                --depth;
                if (depth == 0) {
                    break;
                }
            }
        }
        if (depth != 0) {
            continue;
        }
        if (!enumTypeName.isEmpty() && currentEnumName != enumTypeName) {
            continue;
        }
        if (enumTypeName.isEmpty() && !currentEnumName.isEmpty()
            && currentEnumName == enumValue) {
            positionAtOffset(bodyStart + enumMatch.capturedStart(1));
            return true;
        }

        int itemStart = openBrace + 1;
        int nestedDepth = 0;
        for (int i = openBrace + 1; i <= closeBrace; ++i) {
            const QChar ch = body.at(i);
            if (ch == QLatin1Char('(') || ch == QLatin1Char('[') || ch == QLatin1Char('{')) {
                ++nestedDepth;
            } else if (ch == QLatin1Char(')') || ch == QLatin1Char(']')
                       || ch == QLatin1Char('}')) {
                if (nestedDepth > 0) {
                    --nestedDepth;
                }
            }
            if ((ch == QLatin1Char(',') && nestedDepth == 0) || i == closeBrace) {
                const QString item = body.mid(itemStart, i - itemStart);
                const QRegularExpressionMatch itemMatch = itemRegExp.match(item);
                if (itemMatch.hasMatch()
                    && itemMatch.captured(1) == enumValue) {
                    positionAtOffset(bodyStart + itemStart
                                     + itemMatch.capturedStart(1));
                    return true;
                }
                itemStart = i + 1;
            }
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::resolveEnumTarget(const QStringList& chain,
                                                 const RegistrationIndex& index,
                                                 QString* filePath, int* line,
                                                 int* column) const
{
    if (chain.size() < 2) {
        return false;
    }
    QString currentClass;
    if (!resolveReceiverClass(index, chain.first(), &currentClass)) {
        return false;
    }
    QString enumTypeName;
    for (int i = 1; i < chain.size() - 1; ++i) {
        QString classFile = index.filePathFor(currentClass);
        if (classFile.isEmpty()) {
            QString classFilePath;
            int classLine = 0;
            int classColumn = 0;
            if (findClassInCodeModel(currentClass, &classFilePath, &classLine, &classColumn)) {
                classFile = classFilePath;
            }
        }
        if (classFile.isEmpty()) {
            return false;
        }
        const QString& segment = chain.at(i);
        QString typeName;
        int propertyLine = 0;
        int propertyColumn = 0;
        if (findPropertyInFile(classFile, currentClass, segment, &typeName,
                               &propertyLine, &propertyColumn)) {
            currentClass = simpleTypeName(typeName);
            enumTypeName.clear();
            if (currentClass.isEmpty()) {
                return false;
            }
        } else {
            enumTypeName = segment;
        }
    }

    QString classFile = index.filePathFor(currentClass);
    if (classFile.isEmpty()) {
        QString classFilePath;
        int classLine = 0;
        int classColumn = 0;
        if (findClassInCodeModel(currentClass, &classFilePath, &classLine, &classColumn)) {
            classFile = classFilePath;
        }
    }
    if (classFile.isEmpty()) {
        return false;
    }

    const QString& enumValue = chain.last();
    if (findEnumValueInFile(classFile, currentClass, enumTypeName, enumValue, line, column)
        || (!enumTypeName.isEmpty()
            && findEnumValueInFile(classFile, currentClass, QString(), enumValue,
                                  line, column))) {
        *filePath = classFile;
        qWarning("[QmlCppFollowSymbol] HIT enum %s -> %s:%d",
                 qPrintable(chain.join(QLatin1Char('.'))),
                 qPrintable(classFile), *line);
        return true;
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::resolvePropertyTarget(const QStringList& chain,
                                                     const RegistrationIndex& index,
                                                     QString* filePath, int* line,
                                                     int* column) const
{
    if (chain.size() < 2) {
        return false;
    }
    QString currentClass;
    if (!resolveReceiverClass(index, chain.first(), &currentClass)) {
        return false;
    }
    for (int i = 1; i < chain.size(); ++i) {
        const QString& propertyName = chain.at(i);
        QString classFile = index.filePathFor(currentClass);
        if (classFile.isEmpty()) {
            QString classFilePath;
            int classLine = 0;
            int classColumn = 0;
            if (findClassInCodeModel(currentClass, &classFilePath, &classLine, &classColumn)) {
                classFile = classFilePath;
            }
        }
        if (classFile.isEmpty()) {
            return false;
        }
        QString typeName;
        int propertyLine = 0;
        int propertyColumn = 0;
        if (!findPropertyInFile(classFile, currentClass, propertyName, &typeName,
                                &propertyLine, &propertyColumn)) {
            return false;
        }
        if (i == chain.size() - 1) {
            *filePath = classFile;
            *line = propertyLine;
            *column = propertyColumn;
            qWarning("[QmlCppFollowSymbol] HIT property %s -> %s:%d",
                     qPrintable(chain.join(QLatin1Char('.'))),
                     qPrintable(classFile), propertyLine);
            return true;
        }
        currentClass = simpleTypeName(typeName);
        if (currentClass.isEmpty()) {
            return false;
        }
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::resolveMemberTarget(const QTextCursor& cursor,
                                                   const RegistrationIndex& index,
                                                   QString* filePath, int* line,
                                                   int* column)
{
    const QString lineText = cursor.block().text();
    QString receiver;
    QString member;
    if (!findMemberAccess(lineText, cursor.columnNumber(), &receiver, &member)) {
        return false;
    }
    if (!isMemberCall(lineText, cursor.columnNumber())) {
        QStringList chain;
        if (findMemberChain(lineText, cursor.columnNumber(), &chain)) {
            if (resolveEnumTarget(chain, index, filePath, line, column)
                || resolvePropertyTarget(chain, index, filePath, line, column)) {
                return true;
            }
        }
    }
    QString receiverClass;
    if (!resolveReceiverClass(index, receiver, &receiverClass)) {
        return false;
    }
    const QString classFile = index.filePathFor(receiverClass);
    if (!classFile.isEmpty() && findMethodInFile(classFile, member, line, column)) {
        *filePath = classFile;
        return true;
    }
    if (findMethodInClass(receiverClass, member, filePath, line, column)) {
        return true;
    }
    if (classFile.isEmpty()) {
        QString classFilePath;
        int classLine = 0;
        int classColumn = 0;
        if (findClassInCodeModel(receiverClass, &classFilePath, &classLine, &classColumn)
            && findMethodInFile(classFilePath, member, line, column)) {
            *filePath = classFilePath;
            return true;
        }
    }
    return false;
}

QString QmlCppFollowSymbolPlugin::signalNameFromHandler(const QString& token) const
{
    if (token.size() < 3 || !token.startsWith(QLatin1String("on")) || !token.at(2).isUpper()) {
        return QString();
    }
    QString signalName = token.mid(2);
    signalName[0] = signalName.at(0).toLower();
    return signalName;
}

QString QmlCppFollowSymbolPlugin::findConnectionsTarget(const QTextCursor& cursor) const
{
    QTextDocument* document = cursor.document();
    if (document == nullptr) {
        return QString();
    }
    const QString masked = maskedCode(document->toPlainText());
    const int cursorPos = qMin(cursor.position(), masked.size());
    int depth = 0;
    for (int i = cursorPos - 1; i >= 0; --i) {
        const QChar ch = masked.at(i);
        if (ch == QLatin1Char('}')) {
            ++depth;
            continue;
        }
        if (ch == QLatin1Char('{')) {
            if (depth > 0) {
                --depth;
                continue;
            }
            const int lineStart = masked.lastIndexOf(QLatin1Char('\n'), i - 1) + 1;
            const QString prefix = masked.mid(lineStart, i - lineStart).trimmed();
            if (prefix != QLatin1String("Connections")) {
                continue;
            }
            int bodyDepth = 1;
            int closePos = i + 1;
            for (; closePos < masked.size(); ++closePos) {
                const QChar bodyChar = masked.at(closePos);
                if (bodyChar == QLatin1Char('{')) {
                    ++bodyDepth;
                } else if (bodyChar == QLatin1Char('}')) {
                    --bodyDepth;
                    if (bodyDepth == 0) {
                        break;
                    }
                }
            }
            if (bodyDepth != 0) {
                return QString();
            }
            const QString body = masked.mid(i + 1, closePos - i - 1);
            static const QRegularExpression targetRegExp(
                QStringLiteral("\\btarget\\s*:\\s*([A-Za-z_][A-Za-z0-9_]*)"));
            const QRegularExpressionMatch match = targetRegExp.match(body);
            if (match.hasMatch()) {
                return match.captured(1);
            }
            return QString();
        }
    }
    return QString();
}

bool QmlCppFollowSymbolPlugin::resolveSignalTarget(const QTextCursor& cursor,
                                                   const RegistrationIndex& index,
                                                   QString* filePath, int* line, int* column)
{
    const QString token = wordAt(cursor.block().text(), cursor.columnNumber());
    const QString signalName = signalNameFromHandler(token);
    if (signalName.isEmpty()) {
        return false;
    }
    const QString target = findConnectionsTarget(cursor);
    QString className;
    if (!target.isEmpty()) {
        if (!resolveReceiverClass(index, target, &className)) {
            return false;
        }
    } else {
        const QString objectType = findEnclosingObjectType(cursor);
        if (objectType.isEmpty() || !resolveReceiverClass(index, objectType, &className)) {
            return false;
        }
    }
    QString classFile = index.filePathFor(className);
    if (!classFile.isEmpty() && findMethodInFile(classFile, signalName, line, column)) {
        *filePath = classFile;
        return true;
    }
    if (findMethodInClass(className, signalName, filePath, line, column)) {
        return true;
    }
    if (classFile.isEmpty()) {
        QString classFilePath;
        int classLine = 0;
        int classColumn = 0;
        if (findClassInCodeModel(className, &classFilePath, &classLine, &classColumn)
            && findMethodInFile(classFilePath, signalName, line, column)) {
            *filePath = classFilePath;
            return true;
        }
    }
    return false;
}

QString QmlCppFollowSymbolPlugin::findEnclosingObjectType(const QTextCursor& cursor) const
{
    QTextDocument* document = cursor.document();
    if (document == nullptr) {
        return QString();
    }
    const QString masked = maskedCode(document->toPlainText());
    const int cursorPos = qMin(cursor.position(), masked.size());
    int depth = 0;
    for (int i = cursorPos - 1; i >= 0; --i) {
        const QChar ch = masked.at(i);
        if (ch == QLatin1Char('}')) {
            ++depth;
            continue;
        }
        if (ch != QLatin1Char('{')) {
            continue;
        }
        if (depth > 0) {
            --depth;
            continue;
        }
        const int lineStart = masked.lastIndexOf(QLatin1Char('\n'), i - 1) + 1;
        const QString prefix = masked.mid(lineStart, i - lineStart).trimmed();
        static const QRegularExpression typeRegExp(
            QStringLiteral("([A-Za-z_][A-Za-z0-9_]*)\\s*$"));
        const QRegularExpressionMatch match = typeRegExp.match(prefix);
        return match.hasMatch() ? match.captured(1) : QString();
    }
    return QString();
}

bool QmlCppFollowSymbolPlugin::resolveObjectPropertyTarget(const QTextCursor& cursor,
                                                           const RegistrationIndex& index,
                                                           QString* filePath, int* line,
                                                           int* column)
{
    const QString lineText = cursor.block().text();
    const int columnNumber = cursor.columnNumber();
    QString receiver;
    QString member;
    if (findMemberAccess(lineText, columnNumber, &receiver, &member)) {
        return false;
    }
    const QString propertyName = wordAt(lineText, columnNumber);
    if (propertyName.isEmpty()) {
        return false;
    }
    int tokenEnd = columnNumber;
    if (tokenEnd > lineText.size()) {
        tokenEnd = lineText.size();
    }
    while (tokenEnd < lineText.size()
           && (lineText.at(tokenEnd).isLetterOrNumber()
               || lineText.at(tokenEnd) == QLatin1Char('_'))) {
        ++tokenEnd;
    }
    while (tokenEnd < lineText.size() && lineText.at(tokenEnd).isSpace()) {
        ++tokenEnd;
    }
    if (tokenEnd >= lineText.size() || lineText.at(tokenEnd) != QLatin1Char(':')) {
        return false;
    }
    const QString objectType = findEnclosingObjectType(cursor);
    if (objectType.isEmpty()) {
        return false;
    }
    QString className;
    if (!resolveReceiverClass(index, objectType, &className)) {
        return false;
    }
    QString classFile = index.filePathFor(className);
    if (classFile.isEmpty()) {
        QString classFilePath;
        int classLine = 0;
        int classColumn = 0;
        if (findClassInCodeModel(className, &classFilePath, &classLine, &classColumn)) {
            classFile = classFilePath;
        }
    }
    if (classFile.isEmpty()) {
        return false;
    }
    QString typeName;
    int propertyLine = 0;
    int propertyColumn = 0;
    if (!findPropertyInFile(classFile, className, propertyName, &typeName,
                            &propertyLine, &propertyColumn)) {
        return false;
    }
    *filePath = classFile;
    *line = propertyLine;
    *column = propertyColumn;
    return true;
}

bool QmlCppFollowSymbolPlugin::resolveTarget(const QTextCursor& cursor,
                                             const RegistrationIndex& index,
                                             QString* filePath, int* line,
                                             int* column)
{
    if (resolveMemberTarget(cursor, index, filePath, line, column)) {
        return true;
    }
    if (resolveSignalTarget(cursor, index, filePath, line, column)) {
        return true;
    }
    if (resolveObjectPropertyTarget(cursor, index, filePath, line, column)) {
        return true;
    }
    const QString token = wordAt(cursor.block().text(), cursor.columnNumber());
    const QString className = index.classNameFor(token);
    if (!className.isEmpty()) {
        return findClassInCodeModel(className, filePath, line, column);
    }
    const QString symbolName = index.symbolNameFor(token);
    if (symbolName.isEmpty()) {
        return false;
    }
    const QString symbolFilePath = index.symbolFilePathFor(token);
    if (findSymbolInCodeModel(symbolName, symbolFilePath, filePath, line, column, false)) {
        return true;
    }
    if (findSymbolInFile(symbolFilePath, symbolName, line, column)) {
        *filePath = symbolFilePath;
        return true;
    }
    const int symbolLine = index.symbolLineFor(token);
    if (!symbolFilePath.isEmpty() && symbolLine > 0) {
        *filePath = symbolFilePath;
        *line = symbolLine;
        *column = 1;
        return true;
    }
    return false;
}

bool QmlCppFollowSymbolPlugin::handleHoverMouseMove(QObject* watched, const QMouseEvent* event)
{
    QWidget* widget = qobject_cast<QWidget*>(watched);
    if (widget == nullptr) {
        return false;
    }
    if (!(event->modifiers() & Qt::ControlModifier)) {
        if (mHoverTimer->isActive() || mPendingHoverEditorWidget != nullptr
            || mHoverEditorWidget != nullptr) {
            mHoverTimer->stop();
            mPendingHoverEditorWidget = nullptr;
            clearHoverLink("no-modifier");
        }
        return false;
    }
    TextEditor::TextEditorWidget* editorWidget =
        qobject_cast<TextEditor::TextEditorWidget*>(watched);
    QPoint viewportPos;
    if (editorWidget != nullptr) {
        viewportPos = editorWidget->viewport()->mapFrom(editorWidget, event->position().toPoint());
    } else if (widget != nullptr) {
        TextEditor::TextEditorWidget* parentEditor =
            qobject_cast<TextEditor::TextEditorWidget*>(widget->parentWidget());
        if (parentEditor != nullptr && widget == parentEditor->viewport()) {
            editorWidget = parentEditor;
            viewportPos = event->position().toPoint();
        }
    }
    if (editorWidget == nullptr) {
        mHoverTimer->stop();
        mPendingHoverEditorWidget = nullptr;
        clearHoverLink("no-editor");
        return false;
    }
    TextEditor::TextDocument* textDocument = editorWidget->textDocument();
    if (textDocument == nullptr) {
        mHoverTimer->stop();
        mPendingHoverEditorWidget = nullptr;
        clearHoverLink("no-document");
        return false;
    }
    const QString suffix = textDocument->filePath().suffix();
    if (suffix.compare("qml", Qt::CaseInsensitive) != 0
        && suffix.compare("js", Qt::CaseInsensitive) != 0) {
        if (mHoverEditorWidget == editorWidget || mPendingHoverEditorWidget == editorWidget) {
            mHoverTimer->stop();
            mPendingHoverEditorWidget = nullptr;
            clearHoverLink("not-qml");
        }
        return false;
    }
    const bool swallow = scheduleHoverUpdate(editorWidget, viewportPos);
    return swallow && event->buttons() == Qt::NoButton;
}

void QmlCppFollowSymbolPlugin::handleHoverModifierChanged(bool ctrlDown)
{
    if (!ctrlDown) {
        mHoverTimer->stop();
        mPendingHoverEditorWidget = nullptr;
        clearHoverLink("ctrl-release");
        return;
    }
    TextEditor::BaseTextEditor* editor = TextEditor::BaseTextEditor::currentTextEditor();
    if (editor == nullptr || editor->editorWidget() == nullptr) {
        return;
    }
    TextEditor::TextEditorWidget* editorWidget = editor->editorWidget();
    const QPoint viewportPos = editorWidget->viewport()->mapFromGlobal(QCursor::pos());
    if (!editorWidget->viewport()->rect().contains(viewportPos)) {
        return;
    }
    scheduleHoverUpdate(editorWidget, viewportPos);
}

bool QmlCppFollowSymbolPlugin::scheduleHoverUpdate(TextEditor::TextEditorWidget* editorWidget,
                                                   const QPoint& viewportPos)
{
    const QTextCursor cursor = editorWidget->cursorForPosition(viewportPos);
    int tokenStart = 0;
    int tokenEnd = 0;
    if (!hoverTokenRange(cursor, &tokenStart, &tokenEnd)) {
        if (mHoverEditorWidget == editorWidget || mPendingHoverEditorWidget == editorWidget) {
            mHoverTimer->stop();
            mPendingHoverEditorWidget = nullptr;
            clearHoverLink("no-token");
        }
        return false;
    }
    if (mHoverEditorWidget == editorWidget
        && mHoverTokenStart == tokenStart && mHoverTokenEnd == tokenEnd) {
        return mHoverLinkShown;
    }
    if (mPendingHoverEditorWidget == editorWidget
        && mPendingHoverTokenStart == tokenStart && mPendingHoverTokenEnd == tokenEnd) {
        mPendingHoverViewportPos = viewportPos;
        return false;
    }
    if (mHoverLinkShown) {
        clearHoverLink("token-change");
    }
    mPendingHoverEditorWidget = editorWidget;
    mPendingHoverViewportPos = viewportPos;
    mPendingHoverTokenStart = tokenStart;
    mPendingHoverTokenEnd = tokenEnd;
    mHoverTimer->start(0);
    return false;
}

void QmlCppFollowSymbolPlugin::flushHoverUpdate(void)
{
    TextEditor::TextEditorWidget* editorWidget = mPendingHoverEditorWidget;
    mPendingHoverEditorWidget = nullptr;
    mPendingHoverTokenStart = -1;
    mPendingHoverTokenEnd = -1;
    if (editorWidget == nullptr) {
        return;
    }
    if (!(QGuiApplication::keyboardModifiers() & Qt::ControlModifier)
        || !editorWidget->viewport()->rect().contains(mPendingHoverViewportPos)) {
        clearHoverLink("timer-guard");
        return;
    }
    updateHoverLink(editorWidget, editorWidget->cursorForPosition(mPendingHoverViewportPos));
}

void QmlCppFollowSymbolPlugin::updateHoverLink(TextEditor::TextEditorWidget* editorWidget,
                                               const QTextCursor& cursor)
{
    if (editorWidget == nullptr) {
        clearHoverLink("update-null");
        return;
    }
    int documentStart = 0;
    int documentEnd = 0;
    if (!hoverTokenRange(cursor, &documentStart, &documentEnd)) {
        clearHoverLink("update-no-token");
        return;
    }
    if (mHoverEditorWidget == editorWidget
        && mHoverTokenStart == documentStart
        && mHoverTokenEnd == documentEnd) {
        return;
    }

    clearHoverLink("new-token");
    mHoverEditorWidget = editorWidget;
    mHoverTokenStart = documentStart;
    mHoverTokenEnd = documentEnd;

    TextEditor::TextDocument* textDocument = editorWidget->textDocument();
    if (textDocument == nullptr) {
        return;
    }
    ProjectExplorer::Project* project = findProjectForFile(textDocument->filePath());
    if (project == nullptr) {
        return;
    }
    RegistrationIndex* index = ensureProjectIndex(project);
    if (index == nullptr) {
        return;
    }
    if (mRescanTimer->isActive()) {
        flushPendingRescans();
    }

    QTextCursor tokenCursor(editorWidget->document());
    tokenCursor.setPosition(documentStart);
    QString targetFile;
    int targetLine = 0;
    int targetColumn = 0;
    if (!resolveTarget(tokenCursor, *index, &targetFile, &targetLine, &targetColumn)) {
        return;
    }

    QTextEdit::ExtraSelection selection;
    selection.cursor = QTextCursor(editorWidget->document());
    selection.cursor.setPosition(documentStart);
    selection.cursor.setPosition(documentEnd, QTextCursor::KeepAnchor);
    selection.format = textDocument->fontSettings().toTextCharFormat(TextEditor::C_LINK);
    selection.format.setFontUnderline(true);
    QList<QTextEdit::ExtraSelection> selections;
    selections.append(selection);
    editorWidget->setExtraSelections(Utils::Id(Constants::HOVER_LINK_ID), selections);
    editorWidget->viewport()->setCursor(Qt::PointingHandCursor);
    if (!mHoverOverrideCursor) {
        QApplication::setOverrideCursor(Qt::PointingHandCursor);
        mHoverOverrideCursor = true;
    }
    mHoverLinkShown = true;
}

bool QmlCppFollowSymbolPlugin::hoverTokenRange(const QTextCursor& cursor,
                                               int* documentStart,
                                               int* documentEnd) const
{
    const QString lineText = cursor.block().text();
    int column = cursor.columnNumber();
    int tokenStart = wordStartAt(lineText, column);
    if (tokenStart < 0 && column > 0) {
        --column;
        tokenStart = wordStartAt(lineText, column);
    }
    if (tokenStart < 0) {
        return false;
    }
    int tokenEnd = tokenStart;
    while (tokenEnd < lineText.size()
           && (lineText.at(tokenEnd).isLetterOrNumber()
               || lineText.at(tokenEnd) == QLatin1Char('_'))) {
        ++tokenEnd;
    }
    *documentStart = cursor.block().position() + tokenStart;
    *documentEnd = cursor.block().position() + tokenEnd;
    return true;
}

void QmlCppFollowSymbolPlugin::clearHoverLink(const char* reason)
{
    Q_UNUSED(reason)
    if (mHoverOverrideCursor) {
        QApplication::restoreOverrideCursor();
        mHoverOverrideCursor = false;
    }
    if (mHoverEditorWidget != nullptr) {
        mHoverEditorWidget->setExtraSelections(Utils::Id(Constants::HOVER_LINK_ID),
                                               QList<QTextEdit::ExtraSelection>());
        if (mHoverLinkShown) {
            mHoverEditorWidget->viewport()->setCursor(Qt::IBeamCursor);
        }
    }
    mHoverEditorWidget = nullptr;
    mHoverTokenStart = -1;
    mHoverTokenEnd = -1;
    mHoverLinkShown = false;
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
    QString receiver;
    QString member;
    if (findMemberAccess(cursor.block().text(), cursor.columnNumber(), &receiver, &member)) {
        QString methodFile;
        int methodLine = 0;
        int methodColumn = 0;
        if (resolveMemberTarget(cursor, *index, &methodFile, &methodLine, &methodColumn)) {
            qWarning("[QmlCppFollowSymbol] HIT member %s.%s -> %s:%d",
                     qPrintable(receiver), qPrintable(member),
                     qPrintable(methodFile), methodLine);
            Core::EditorManager::openEditorAt(
                Utils::Link(Utils::FilePath::fromString(methodFile), methodLine,
                            qMax(0, methodColumn - 1)));
            return;
        }
        QString receiverClass;
        resolveReceiverClass(*index, receiver, &receiverClass);
        qWarning("[QmlCppFollowSymbol] member miss receiver=%s member=%s receiverClass=%s",
                 qPrintable(receiver), qPrintable(member), qPrintable(receiverClass));
    }
    QString signalFile;
    int signalLine = 0;
    int signalColumn = 0;
    if (resolveSignalTarget(cursor, *index, &signalFile, &signalLine, &signalColumn)) {
        qWarning("[QmlCppFollowSymbol] HIT signal %s -> %s:%d",
                 qPrintable(token), qPrintable(signalFile), signalLine);
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(signalFile), signalLine,
                        qMax(0, signalColumn - 1)));
        return;
    }
    QString objectPropertyFile;
    int objectPropertyLine = 0;
    int objectPropertyColumn = 0;
    if (resolveObjectPropertyTarget(cursor, *index, &objectPropertyFile, &objectPropertyLine,
                                    &objectPropertyColumn)) {
        qWarning("[QmlCppFollowSymbol] HIT object property %s -> %s:%d",
                 qPrintable(token), qPrintable(objectPropertyFile), objectPropertyLine);
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(objectPropertyFile), objectPropertyLine,
                        qMax(0, objectPropertyColumn - 1)));
        return;
    }
    const QString className = index->classNameFor(token);
    QString headerPath = index->filePathFor(className);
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
        QString codeModelFile;
        int codeModelLine = 0;
        int codeModelColumn = 0;
        if (locateClassWithCodeModel(className, &codeModelFile, &codeModelLine,
                                     &codeModelColumn)) {
            Core::EditorManager::openEditorAt(
                Utils::Link(Utils::FilePath::fromString(codeModelFile), codeModelLine,
                            qMax(0, codeModelColumn - 1)));
            return;
        }
        qWarning("[QmlCppFollowSymbol] class target not found, fallback");
        fallbackToBuiltin();
        return;
    }

    QString targetFile;
    int targetLine = 0;
    int targetColumn = 0;
    if (findSymbolInCodeModel(symbolName, symbolFilePath,
                              &targetFile, &targetLine, &targetColumn)) {
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(targetFile), targetLine,
                        qMax(0, targetColumn - 1)));
        return;
    }
    if (findSymbolInFile(symbolFilePath, symbolName, &targetLine, &targetColumn)) {
        qWarning("[QmlCppFollowSymbol] HIT symbol file %s -> %s:%d",
                 qPrintable(symbolName), qPrintable(symbolFilePath), targetLine);
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(symbolFilePath), targetLine,
                        qMax(0, targetColumn - 1)));
        return;
    }
    if (!symbolFilePath.isEmpty() && symbolLine > 0) {
        qWarning("[QmlCppFollowSymbol] HIT registration %s -> %s:%d",
                 qPrintable(symbolName), qPrintable(symbolFilePath), symbolLine);
        Core::EditorManager::openEditorAt(
            Utils::Link(Utils::FilePath::fromString(symbolFilePath), symbolLine, 0));
        return;
    }
    qWarning("[QmlCppFollowSymbol] symbol target not found, fallback");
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

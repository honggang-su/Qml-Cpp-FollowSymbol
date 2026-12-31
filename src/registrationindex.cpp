#include "registrationindex.h"

#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

RegistrationIndex::RegistrationIndex(void)
{
}

void RegistrationIndex::scanProject(const QString& projectPath)
{
    clear();
    QElapsedTimer scanTimer;
    scanTimer.start();
    mProjectPath = QDir::cleanPath(QDir(projectPath).absolutePath());

    QStringList filePaths;
    QStringList nameFilters;
    nameFilters << "*.cpp" << "*.h" << "*.hpp" << "*.cc" << "*.cxx";
    QDirIterator it(mProjectPath, nameFilters,
                    QDir::Files | QDir::NoSymLinks | QDir::Readable,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        filePaths.append(normalizedFilePath(it.next()));
    }
    qWarning("[QmlCppFollowSymbol] index scan collect files=%d elapsed=%lld ms",
             filePaths.size(), static_cast<long long>(scanTimer.elapsed()));

    const qint64 registrationsStartMs = scanTimer.elapsed();
    for (const QString& filePath : filePaths) {
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray bytes = file.readAll();
        if (bytes.contains("#define")) {
            scanStringMacros(QString::fromUtf8(bytes), &mStringMacros);
        }
        if (!bytes.contains("qmlRegisterType")
            && !bytes.contains("qmlRegisterSingletonInstance")
            && !bytes.contains("qmlRegisterUncreatableType")
            && !bytes.contains("setContextProperty")
            && !bytes.contains("addImageProvider")) {
            continue;
        }

        FileRegistration registration;
        scanFileContent(QString::fromUtf8(bytes), &registration);
        if (!registration.qmlNameToClassName.isEmpty()
            || !registration.qmlNameToSymbolName.isEmpty()
            || !registration.macroToSymbolName.isEmpty()) {
            mFileRegistrations.insert(filePath, registration);
        }
    }
    for (auto it = mFileRegistrations.begin(); it != mFileRegistrations.end(); ++it) {
        FileRegistration& registration = it.value();
        resolveMacroSymbols(&registration);
    }
    rebuildQmlMappings();
    qWarning("[QmlCppFollowSymbol] index scan registrations files=%d elapsed=%lld ms",
             mFileRegistrations.size(),
             static_cast<long long>(scanTimer.elapsed() - registrationsStartMs));

    const QSet<QString> classNames = registeredClassNames(mQmlNameToClassName);
    if (classNames.isEmpty()) {
        return;
    }
    const qint64 declarationsStartMs = scanTimer.elapsed();
    const QList<QByteArray> nameBytes = classNameBytes(classNames);
    for (const QString& filePath : filePaths) {
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray bytes = file.readAll();
        if (!containsAnyClassName(bytes, nameBytes)) {
            continue;
        }

        QSet<QString> declaredClasses;
        scanClassDeclarations(QString::fromUtf8(bytes), classNames, &declaredClasses);
        if (declaredClasses.isEmpty()) {
            continue;
        }
        mDeclaredClassesByFile.insert(filePath, declaredClasses);
        for (const QString& className : declaredClasses) {
            mClassNameToFilePath.insert(className, filePath);
        }
    }
    qWarning("[QmlCppFollowSymbol] index scan declarations classes=%d elapsed=%lld ms",
             mClassNameToFilePath.size(),
             static_cast<long long>(scanTimer.elapsed() - declarationsStartMs));
}

void RegistrationIndex::updateFile(const QString& filePath, const QString& content)
{
    const QString normalized = normalizedFilePath(filePath);
    if (!isCppFile(normalized)) {
        return;
    }

    const bool wasRegistrationFile = mFileRegistrations.contains(normalized);
    const bool wasDeclarationFile = mDeclaredClassesByFile.contains(normalized);
    const bool hasRegistrations = containsRegistrationSyntax(content);
    if (!wasRegistrationFile && !wasDeclarationFile && !hasRegistrations) {
        const QSet<QString> classNames = registeredClassNames(mQmlNameToClassName);
        if (classNames.isEmpty()
            || !containsAnyClassName(content.toUtf8(), classNameBytes(classNames))) {
            return;
        }
    }

    FileRegistration registration;
    if (hasRegistrations) {
        scanFileContent(content, &registration);
    }
    if (content.contains(QLatin1String("#define"))) {
        scanStringMacros(content, &mStringMacros);
    }
    resolveMacroSymbols(&registration);
    if (registration.qmlNameToClassName.isEmpty()
        && registration.qmlNameToSymbolName.isEmpty()) {
        mFileRegistrations.remove(normalized);
    } else {
        mFileRegistrations.insert(normalized, registration);
    }
    rebuildQmlMappings();

    const QSet<QString> classNames = registeredClassNames(mQmlNameToClassName);
    QSet<QString> missingClasses;
    for (const QString& className : classNames) {
        if (!mClassNameToFilePath.contains(className)
            && !mDeclarationScanAttempted.contains(className)) {
            missingClasses.insert(className);
        }
    }
    if (!missingClasses.isEmpty()) {
        scanMissingDeclarations(missingClasses);
    }
    QSet<QString> declaredClasses;
    if (!classNames.isEmpty()
        && containsAnyClassName(content.toUtf8(), classNameBytes(classNames))) {
        scanClassDeclarations(content, classNames, &declaredClasses);
    }

    const QSet<QString> oldDeclared = mDeclaredClassesByFile.value(normalized);
    if (declaredClasses.isEmpty()) {
        mDeclaredClassesByFile.remove(normalized);
    } else {
        mDeclaredClassesByFile.insert(normalized, declaredClasses);
    }
    for (const QString& className : oldDeclared) {
        if (!declaredClasses.contains(className)
            && mClassNameToFilePath.value(className) == normalized) {
            mClassNameToFilePath.remove(className);
            mDeclarationScanAttempted.remove(className);
        }
    }
    for (const QString& className : declaredClasses) {
        mClassNameToFilePath.insert(className, normalized);
    }
}

void RegistrationIndex::updateFileFromDisk(const QString& filePath)
{
    const QString normalized = normalizedFilePath(filePath);
    if (!isCppFile(normalized)) {
        return;
    }

    if (!QFileInfo::exists(normalized)) {
        removeFile(normalized);
        return;
    }

    QFile file(normalized);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return;
    }
    updateFile(normalized, QString::fromUtf8(file.readAll()));
}

void RegistrationIndex::removeFile(const QString& filePath)
{
    const QString normalized = normalizedFilePath(filePath);
    bool changed = mFileRegistrations.remove(normalized);
    changed = mDeclaredClassesByFile.remove(normalized) || changed;
    if (!changed) {
        return;
    }

    rebuildQmlMappings();
    for (auto it = mClassNameToFilePath.begin(); it != mClassNameToFilePath.end();) {
        if (it.value() == normalized) {
            it = mClassNameToFilePath.erase(it);
        } else {
            ++it;
        }
    }
}

void RegistrationIndex::clear(void)
{
    mProjectPath.clear();
    mFileRegistrations.clear();
    mDeclaredClassesByFile.clear();
    mQmlNameToClassName.clear();
    mClassNameToFilePath.clear();
    mQmlNameToSymbolName.clear();
    mQmlNameToSymbolFile.clear();
    mQmlNameToSymbolLine.clear();
    mStringMacros.clear();
    mDeclarationScanAttempted.clear();
}

QString RegistrationIndex::classNameFor(const QString& qmlName) const
{
    return mQmlNameToClassName.value(qmlName);
}

QString RegistrationIndex::filePathFor(const QString& className) const
{
    return mClassNameToFilePath.value(className);
}

QString RegistrationIndex::symbolNameFor(const QString& qmlName) const
{
    return mQmlNameToSymbolName.value(qmlName);
}

QString RegistrationIndex::symbolFilePathFor(const QString& qmlName) const
{
    return mQmlNameToSymbolFile.value(qmlName);
}

int RegistrationIndex::symbolLineFor(const QString& qmlName) const
{
    return mQmlNameToSymbolLine.value(qmlName);
}

int RegistrationIndex::count(void) const
{
    return mQmlNameToClassName.size() + mQmlNameToSymbolName.size();
}

int RegistrationIndex::fileCount(void) const
{
    return mFileRegistrations.size();
}

bool RegistrationIndex::isRelevantUpdate(const QString& filePath, const QString& content) const
{
    const QString normalized = normalizedFilePath(filePath);
    if (!isCppFile(normalized)) {
        return false;
    }
    if (mFileRegistrations.contains(normalized) || mDeclaredClassesByFile.contains(normalized)) {
        return true;
    }
    if (containsRegistrationSyntax(content)) {
        return true;
    }
    const QSet<QString> classNames = registeredClassNames(mQmlNameToClassName);
    if (classNames.isEmpty()) {
        return false;
    }
    return containsAnyClassName(content.toUtf8(), classNameBytes(classNames));
}

bool RegistrationIndex::isTrackedFile(const QString& filePath) const
{
    const QString normalized = normalizedFilePath(filePath);
    return mFileRegistrations.contains(normalized) || mDeclaredClassesByFile.contains(normalized);
}

void RegistrationIndex::scanFileContent(const QString& content,
                                        FileRegistration* registration) const
{
    static const QRegularExpression typeRegExp(
        QStringLiteral("qmlRegister(?:Type|SingletonInstance|UncreatableType)\\s*<\\s*([A-Za-z_][A-Za-z0-9_:]*)\\s*>\\s*\\(([^;]*)\\)"));
    static const QRegularExpression stringRegExp(QStringLiteral("\"([A-Za-z_][A-Za-z0-9_]*)\""));
    static const QRegularExpression contextPropertyRegExp(
        QStringLiteral("setContextProperty\\s*\\(\\s*(?:(?:QStringLiteral|QLatin1String|QString)\\s*\\(\\s*)?\"([^\"]+)\"\\s*\\)?\\s*,\\s*([^;]+?)\\s*\\)\\s*;"));
    static const QRegularExpression imageProviderRegExp(
        QStringLiteral("addImageProvider\\s*\\(\\s*(?:(?:QStringLiteral|QLatin1String|QString)\\s*\\(\\s*)?\"([^\"]+)\"\\s*\\)?\\s*,\\s*([^;]+?)\\s*\\)\\s*;"));

    QRegularExpressionMatchIterator typeMatches = typeRegExp.globalMatch(content);
    while (typeMatches.hasNext()) {
        const QRegularExpressionMatch match = typeMatches.next();
        const QString className = match.captured(1);
        const QString arguments = match.captured(2);

        QString qmlName;
        QRegularExpressionMatchIterator stringMatches = stringRegExp.globalMatch(arguments);
        while (stringMatches.hasNext()) {
            qmlName = stringMatches.next().captured(1);
        }

        if (!qmlName.isEmpty()) {
            registration->qmlNameToClassName.insert(qmlName, className);
        }
    }

    QRegularExpressionMatchIterator contextMatches = contextPropertyRegExp.globalMatch(content);
    while (contextMatches.hasNext()) {
        const QRegularExpressionMatch match = contextMatches.next();
        const QString qmlName = match.captured(1);
        const QString symbolName = lastIdentifier(match.captured(2));
        if (!qmlName.isEmpty() && !symbolName.isEmpty()) {
            registration->qmlNameToSymbolName.insert(qmlName, symbolName);
            registration->qmlNameToLine.insert(qmlName,
                                                lineNumberAt(content, match.capturedStart()));
        }
    }

    QRegularExpressionMatchIterator providerMatches = imageProviderRegExp.globalMatch(content);
    while (providerMatches.hasNext()) {
        const QRegularExpressionMatch match = providerMatches.next();
        const QString qmlName = match.captured(1);
        const QString symbolName = lastIdentifier(match.captured(2));
        if (!qmlName.isEmpty() && !symbolName.isEmpty()) {
            registration->qmlNameToSymbolName.insert(qmlName, symbolName);
            registration->qmlNameToLine.insert(qmlName,
                                                lineNumberAt(content, match.capturedStart()));
        }
    }

    static const QRegularExpression macroImageProviderRegExp(
        QStringLiteral("addImageProvider\\s*\\(\\s*(?:QStringLiteral|QLatin1String|QString)\\s*\\(\\s*([A-Za-z_][A-Za-z0-9_]*)\\s*\\)\\s*,\\s*([^;]+?)\\s*\\)\\s*;"));
    QRegularExpressionMatchIterator macroProviderMatches =
        macroImageProviderRegExp.globalMatch(content);
    while (macroProviderMatches.hasNext()) {
        const QRegularExpressionMatch match = macroProviderMatches.next();
        const QString macroName = match.captured(1);
        const QString symbolName = lastIdentifier(match.captured(2));
        if (!macroName.isEmpty() && !symbolName.isEmpty()) {
            registration->macroToSymbolName.insert(macroName, symbolName);
            registration->qmlNameToLine.insert(macroName,
                                               lineNumberAt(content, match.capturedStart()));
        }
    }
}

void RegistrationIndex::scanStringMacros(const QString& content,
                                         QHash<QString, QString>* macros) const
{
    static const QRegularExpression macroRegExp(
        QStringLiteral("#define\\s+([A-Za-z_][A-Za-z0-9_]*)\\s+\\(?\\s*\"([^\"]*)\""));
    QRegularExpressionMatchIterator matches = macroRegExp.globalMatch(content);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        macros->insert(match.captured(1), match.captured(2));
    }
}

void RegistrationIndex::resolveMacroSymbols(FileRegistration* registration) const
{
    for (auto it = registration->macroToSymbolName.constBegin();
         it != registration->macroToSymbolName.constEnd(); ++it) {
        const QString qmlName = mStringMacros.value(it.key());
        if (qmlName.isEmpty()) {
            continue;
        }
        registration->qmlNameToSymbolName.insert(qmlName, it.value());
        registration->qmlNameToLine.insert(qmlName,
                                           registration->qmlNameToLine.value(it.key()));
    }
}

void RegistrationIndex::scanClassDeclarations(const QString& content,
                                              const QSet<QString>& classNames,
                                              QSet<QString>* declaredClasses) const
{
    static const QRegularExpression classRegExp(
        QStringLiteral("\\b(?:class|struct)\\s+([A-Za-z_][A-Za-z0-9_]*)\\b"));

    QRegularExpressionMatchIterator classMatches = classRegExp.globalMatch(content);
    while (classMatches.hasNext()) {
        const QRegularExpressionMatch match = classMatches.next();
        const QString className = match.captured(1);
        if (!classNames.contains(className)) {
            continue;
        }
        int pos = match.capturedEnd();
        while (pos < content.size() && content.at(pos).isSpace()) {
            ++pos;
        }
        if (pos < content.size() && content.at(pos) == QLatin1Char(';')) {
            continue;
        }
        declaredClasses->insert(className);
    }
}

void RegistrationIndex::rebuildQmlMappings(void)
{
    mQmlNameToClassName.clear();
    mQmlNameToSymbolName.clear();
    mQmlNameToSymbolFile.clear();
    mQmlNameToSymbolLine.clear();
    for (auto it = mFileRegistrations.constBegin(); it != mFileRegistrations.constEnd(); ++it) {
        const FileRegistration& registration = it.value();
        for (auto classIt = registration.qmlNameToClassName.constBegin();
             classIt != registration.qmlNameToClassName.constEnd(); ++classIt) {
            mQmlNameToClassName.insert(classIt.key(), classIt.value());
        }
        for (auto symbolIt = registration.qmlNameToSymbolName.constBegin();
             symbolIt != registration.qmlNameToSymbolName.constEnd(); ++symbolIt) {
            mQmlNameToSymbolName.insert(symbolIt.key(), symbolIt.value());
            mQmlNameToSymbolFile.insert(symbolIt.key(), it.key());
            mQmlNameToSymbolLine.insert(symbolIt.key(),
                                        registration.qmlNameToLine.value(symbolIt.key()));
        }
    }

    const QSet<QString> classNames = registeredClassNames(mQmlNameToClassName);
    for (auto it = mClassNameToFilePath.begin(); it != mClassNameToFilePath.end();) {
        if (!classNames.contains(it.key())) {
            mDeclarationScanAttempted.remove(it.key());
            it = mClassNameToFilePath.erase(it);
        } else {
            ++it;
        }
    }
}

void RegistrationIndex::scanMissingDeclarations(const QSet<QString>& classNames)
{
    for (const QString& className : classNames) {
        mDeclarationScanAttempted.insert(className);
    }
    if (classNames.isEmpty() || mProjectPath.isEmpty()) {
        return;
    }
    const QList<QByteArray> nameBytes = classNameBytes(classNames);
    QStringList nameFilters;
    nameFilters << "*.cpp" << "*.h" << "*.hpp" << "*.cc" << "*.cxx";
    QDirIterator it(mProjectPath, nameFilters,
                    QDir::Files | QDir::NoSymLinks | QDir::Readable,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString filePath = normalizedFilePath(it.next());
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray bytes = file.readAll();
        if (!containsAnyClassName(bytes, nameBytes)) {
            continue;
        }
        QSet<QString> declaredClasses;
        scanClassDeclarations(QString::fromUtf8(bytes), classNames, &declaredClasses);
        if (declaredClasses.isEmpty()) {
            continue;
        }
        QSet<QString>& fileDeclared = mDeclaredClassesByFile[filePath];
        for (const QString& className : declaredClasses) {
            fileDeclared.insert(className);
            mClassNameToFilePath.insert(className, filePath);
        }
    }
    qWarning("[QmlCppFollowSymbol] index rescan declarations classes=%d", classNames.size());
}

QSet<QString> RegistrationIndex::registeredClassNames(
    const QHash<QString, QString>& qmlNameToClassName)
{
    QSet<QString> classNames;
    for (auto it = qmlNameToClassName.constBegin(); it != qmlNameToClassName.constEnd(); ++it) {
        classNames.insert(it.value());
    }
    return classNames;
}

QList<QByteArray> RegistrationIndex::classNameBytes(const QSet<QString>& classNames)
{
    QList<QByteArray> bytes;
    for (const QString& className : classNames) {
        bytes.append(className.toUtf8());
    }
    return bytes;
}

bool RegistrationIndex::containsAnyClassName(const QByteArray& content,
                                             const QList<QByteArray>& classNameBytes)
{
    for (const QByteArray& className : classNameBytes) {
        if (content.contains(className)) {
            return true;
        }
    }
    return false;
}

bool RegistrationIndex::containsRegistrationSyntax(const QString& content)
{
    return content.contains(QLatin1String("qmlRegisterType"))
        || content.contains(QLatin1String("qmlRegisterSingletonInstance"))
        || content.contains(QLatin1String("qmlRegisterUncreatableType"))
        || content.contains(QLatin1String("setContextProperty"))
        || content.contains(QLatin1String("addImageProvider"));
}

QString RegistrationIndex::lastIdentifier(const QString& expression)
{
    QString trimmed = expression.trimmed();
    while (!trimmed.isEmpty()) {
        const QChar last = trimmed.at(trimmed.size() - 1);
        if (last == QLatin1Char(')') || last == QLatin1Char('(') || last.isSpace()) {
            trimmed.chop(1);
        } else {
            break;
        }
    }
    static const QRegularExpression identifierRegExp(QStringLiteral("([A-Za-z_][A-Za-z0-9_]*)$"));
    const QRegularExpressionMatch match = identifierRegExp.match(trimmed);
    return match.hasMatch() ? match.captured(1) : QString();
}

int RegistrationIndex::lineNumberAt(const QString& content, int offset)
{
    return content.left(offset).count(QLatin1Char('\n')) + 1;
}

QString RegistrationIndex::normalizedFilePath(const QString& filePath)
{
    return QDir::cleanPath(QFileInfo(filePath).absoluteFilePath());
}

bool RegistrationIndex::isCppFile(const QString& filePath)
{
    const QString suffix = QFileInfo(filePath).suffix();
    return suffix.compare("cpp", Qt::CaseInsensitive) == 0
        || suffix.compare("h", Qt::CaseInsensitive) == 0
        || suffix.compare("hpp", Qt::CaseInsensitive) == 0
        || suffix.compare("cc", Qt::CaseInsensitive) == 0
        || suffix.compare("cxx", Qt::CaseInsensitive) == 0;
}

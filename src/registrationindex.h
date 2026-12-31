#ifndef REGISTRATIONINDEX_H
#define REGISTRATIONINDEX_H

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>

class RegistrationIndex
{
public:
    RegistrationIndex(void);

    void scanProject(const QString& projectPath);
    void updateFile(const QString& filePath, const QString& content);
    void updateFileFromDisk(const QString& filePath);
    void removeFile(const QString& filePath);
    void clear(void);
    QString classNameFor(const QString& qmlName) const;
    QString filePathFor(const QString& className) const;
    QString symbolNameFor(const QString& qmlName) const;
    QString symbolFilePathFor(const QString& qmlName) const;
    int symbolLineFor(const QString& qmlName) const;
    int count(void) const;
    int fileCount(void) const;
    bool isRelevantUpdate(const QString& filePath, const QString& content) const;
    bool isTrackedFile(const QString& filePath) const;

private:
    struct FileRegistration {
        QHash<QString, QString> qmlNameToClassName;
        QHash<QString, QString> qmlNameToSymbolName;
        QHash<QString, QString> macroToSymbolName;
        QHash<QString, int> qmlNameToLine;
    };

private:
    void scanFileContent(const QString& content, FileRegistration* registration) const;
    void scanStringMacros(const QString& content, QHash<QString, QString>* macros) const;
    void resolveMacroSymbols(FileRegistration* registration) const;
    void scanClassDeclarations(const QString& content, const QSet<QString>& classNames,
                               QSet<QString>* declaredClasses) const;
    void rebuildQmlMappings(void);
    void scanMissingDeclarations(const QSet<QString>& classNames);
    static QSet<QString> registeredClassNames(const QHash<QString, QString>& qmlNameToClassName);
    static QList<QByteArray> classNameBytes(const QSet<QString>& classNames);
    static bool containsAnyClassName(const QByteArray& content,
                                     const QList<QByteArray>& classNameBytes);
    static bool containsRegistrationSyntax(const QString& content);
    static QString lastIdentifier(const QString& expression);
    static int lineNumberAt(const QString& content, int offset);
    static QString normalizedFilePath(const QString& filePath);
    static bool isCppFile(const QString& filePath);

private:
    QString mProjectPath;
    QHash<QString, FileRegistration> mFileRegistrations;
    QHash<QString, QSet<QString>> mDeclaredClassesByFile;
    QHash<QString, QString> mQmlNameToClassName;
    QHash<QString, QString> mClassNameToFilePath;
    QHash<QString, QString> mQmlNameToSymbolName;
    QHash<QString, QString> mQmlNameToSymbolFile;
    QHash<QString, int> mQmlNameToSymbolLine;
    QHash<QString, QString> mStringMacros;
    QSet<QString> mDeclarationScanAttempted;
};

#endif // REGISTRATIONINDEX_H

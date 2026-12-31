#pragma once

#include "registrationindex.h"

#include <extensionsystem/iplugin.h>

#include <QAction>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QSharedPointer>
#include <QString>

class QTimer;
class QTextCursor;

namespace LanguageServerProtocol {
class DocumentUri;
class DocumentSymbolsResult;
}  // namespace LanguageServerProtocol

namespace LanguageClient {
class Client;
}  // namespace LanguageClient

namespace Utils {
class FilePath;
}  // namespace Utils

namespace ProjectExplorer {
class Project;
}  // namespace ProjectExplorer

namespace CPlusPlus {
class Symbol;
}  // namespace CPlusPlus

namespace QmlCppFollowSymbol::Internal {

class QmlCppFollowSymbolPlugin final : public ExtensionSystem::IPlugin
{
    Q_OBJECT

    Q_PLUGIN_METADATA(IID "org.qt-project.Qt.QtCreatorPlugin" FILE "QmlCppFollowSymbol.json")

public:
    QmlCppFollowSymbolPlugin(void);

    ~QmlCppFollowSymbolPlugin(void) final;

    void initialize(void) final;

    void extensionsInitialized(void) final;

    ShutdownFlag aboutToShutdown(void) final;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QString wordAt(const QString& line, int column) const;
    LanguageClient::Client* findClient(ProjectExplorer::Project* project,
                                       const Utils::FilePath& filePath) const;
    bool findInCodeModel(const QString& className);
    bool findSymbolInCodeModel(const QString& symbolName, const QString& preferredFilePath,
                               QString* filePath, int* line, int* column) const;
    bool searchSymbol(CPlusPlus::Symbol* symbol, const QString& symbolName,
                      const QString& preferredFilePath, QString* filePath,
                      int* line, int* column) const;
    bool findSymbolInFile(const QString& filePath, const QString& symbolName,
                          int* line, int* column) const;
    ProjectExplorer::Project* findProjectForFile(const Utils::FilePath& filePath) const;
    void followSymbol(void);
    void followSymbol(const QTextCursor& cursor);
    void handleSymbols(const LanguageServerProtocol::DocumentUri& uri,
                       const LanguageServerProtocol::DocumentSymbolsResult& symbols,
                       const QString& className,
                       LanguageClient::Client* client);
    void fallbackToBuiltin(void);
    void initializeProjectIndex(ProjectExplorer::Project* project);
    void removeProjectIndex(ProjectExplorer::Project* project);
    RegistrationIndex* ensureProjectIndex(ProjectExplorer::Project* project);
    RegistrationIndex* indexForFile(const QString& filePath) const;
    RegistrationIndex* projectIndex(const QString& projectPath) const;
    void handleProjectAdded(ProjectExplorer::Project* project);
    void handleProjectRemoved(ProjectExplorer::Project* project);
    void scheduleFileRescan(const QString& filePath, const QString& content);
    void scheduleDiskRescan(const QString& filePath);
    void flushPendingRescans(void);

private:
    bool mFallbackInProgress;
    QAction* mOwnFollowAction;
    QElapsedTimer mInterceptTimer;
    QElapsedTimer mFollowTimer;
    qint64 mLastInterceptMs;
    QHash<QString, QSharedPointer<RegistrationIndex>> mProjectIndexes;
    QHash<QString, QString> mPendingContents;
    QSet<QString> mPendingDiskFiles;
    QTimer* mRescanTimer;
};

}  // namespace QmlCppFollowSymbol::Internal

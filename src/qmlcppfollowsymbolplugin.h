#pragma once

#include "registrationindex.h"

#include <extensionsystem/iplugin.h>

#include <QAction>
#include <QElapsedTimer>
#include <QHash>
#include <QPointer>
#include <QPoint>
#include <QSet>
#include <QSharedPointer>
#include <QString>
#include <QStringList>

class QMouseEvent;
class QTimer;
class QTextCursor;

namespace Utils {
class FilePath;
}  // namespace Utils

namespace ProjectExplorer {
class Project;
}  // namespace ProjectExplorer

namespace TextEditor {
class TextEditorWidget;
}  // namespace TextEditor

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
    bool findInCodeModel(const QString& className);
    bool findClassInCodeModel(const QString& className, QString* filePath,
                              int* line, int* column) const;
    bool locateClassWithCodeModel(const QString& className, QString* filePath,
                                  int* line, int* column);
    bool findSymbolInCodeModel(const QString& symbolName, const QString& preferredFilePath,
                               QString* filePath, int* line, int* column,
                               bool verbose = true) const;
    bool searchSymbol(CPlusPlus::Symbol* symbol, const QString& symbolName,
                      const QString& preferredFilePath, QString* filePath,
                      int* line, int* column, QString* typeName) const;
    bool findSymbolInFile(const QString& filePath, const QString& symbolName,
                          int* line, int* column) const;
    bool findSymbolTypeName(const QString& symbolName, const QString& preferredFilePath,
                            QString* typeName) const;
    QString symbolTypeName(CPlusPlus::Symbol* symbol) const;
    int wordStartAt(const QString& line, int column) const;
    bool findMemberAccess(const QString& line, int column, QString* receiver,
                          QString* member) const;
    bool resolveReceiverClass(const RegistrationIndex& index, const QString& receiver,
                              QString* className) const;
    QString findVariableTypeInFile(const QString& filePath, const QString& symbolName) const;
    bool findMethodInClass(const QString& className, const QString& methodName,
                           QString* filePath, int* line, int* column) const;
    bool findMethodInFile(const QString& filePath, const QString& methodName,
                          int* line, int* column) const;
    bool findMemberChain(const QString& line, int column, QStringList* chain) const;
    bool isMemberCall(const QString& line, int column) const;
    bool resolvePropertyTarget(const QStringList& chain, const RegistrationIndex& index,
                               QString* filePath, int* line, int* column) const;
    bool findPropertyInFile(const QString& filePath, const QString& className,
                            const QString& propertyName, QString* typeName,
                            int* line, int* column) const;
    bool findEnumValueInFile(const QString& filePath, const QString& className,
                             const QString& enumTypeName, const QString& enumValue,
                             int* line, int* column) const;
    bool findEnumValueInContent(const QString& content, const QString& className,
                                const QString& enumTypeName, const QString& enumValue,
                                int* line, int* column) const;
    bool resolveEnumTarget(const QStringList& chain, const RegistrationIndex& index,
                           QString* filePath, int* line, int* column) const;
    bool findPropertyInContent(const QString& content, const QString& className,
                               const QString& propertyName, QString* typeName,
                               int* line, int* column) const;
    QString maskedCode(const QString& content) const;
    QString simpleTypeName(const QString& typeName) const;
    bool resolveMemberTarget(const QTextCursor& cursor, const RegistrationIndex& index,
                             QString* filePath, int* line, int* column);
    QString signalNameFromHandler(const QString& token) const;
    QString findConnectionsTarget(const QTextCursor& cursor) const;
    QString findEnclosingObjectType(const QTextCursor& cursor) const;
    bool resolveSignalTarget(const QTextCursor& cursor, const RegistrationIndex& index,
                             QString* filePath, int* line, int* column);
    bool resolveObjectPropertyTarget(const QTextCursor& cursor, const RegistrationIndex& index,
                                     QString* filePath, int* line, int* column);
    bool resolveTarget(const QTextCursor& cursor, const RegistrationIndex& index,
                       QString* filePath, int* line, int* column);
    bool handleHoverMouseMove(QObject* watched, const QMouseEvent* event);
    void handleHoverModifierChanged(bool ctrlDown);
    bool scheduleHoverUpdate(TextEditor::TextEditorWidget* editorWidget,
                             const QPoint& viewportPos);
    void flushHoverUpdate(void);
    bool hoverTokenRange(const QTextCursor& cursor, int* documentStart,
                         int* documentEnd) const;
    void updateHoverLink(TextEditor::TextEditorWidget* editorWidget, const QTextCursor& cursor);
    void clearHoverLink(const char* reason);
    ProjectExplorer::Project* findProjectForFile(const Utils::FilePath& filePath) const;
    void followSymbol(void);
    void followSymbol(const QTextCursor& cursor);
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
    QTimer* mHoverTimer;
    QPointer<TextEditor::TextEditorWidget> mPendingHoverEditorWidget;
    QPoint mPendingHoverViewportPos;
    int mPendingHoverTokenStart;
    int mPendingHoverTokenEnd;
    QPointer<TextEditor::TextEditorWidget> mHoverEditorWidget;
    int mHoverTokenStart;
    int mHoverTokenEnd;
    bool mHoverLinkShown;
    bool mHoverOverrideCursor;
};

}  // namespace QmlCppFollowSymbol::Internal

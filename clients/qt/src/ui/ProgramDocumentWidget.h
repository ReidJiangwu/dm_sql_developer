#pragma once

#include "../codeintel/LanguageServerClient.h"
#include "../data/MetadataTypes.h"

#include <QHash>
#include <QMutex>
#include <QSet>
#include <QPointer>
#include <QWidget>
#include <QVariantMap>
#include <QWaitCondition>
#include <memory>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTimer;
class QTabWidget;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;
class SqlEditor;
class QToolBar;

class ProgramDocumentWidget final : public QWidget {
    Q_OBJECT

public:
    explicit ProgramDocumentWidget(ObjectKey key, QWidget* parent = nullptr);
    ~ProgramDocumentWidget() override;

    [[nodiscard]] const ObjectKey& primaryKey() const;
    [[nodiscard]] const QSet<int>& bodyBreakpointLines() const { return bodyBreakpointLines_; }
    struct SavedBreakpoint {
        ObjectKey package;
        int line;
        bool enabled;
    };
    [[nodiscard]] static QList<SavedBreakpoint> savedBreakpoints(
        const QString& connectionId, const QList<ObjectKey>& openPackages);
    // Returns -1 for an ambiguous location, 0 for no hit, or a package-body line.
    static int cachedBreakpointLine(const ObjectKey& body, const QString& method,
        int reportedLine, const QString& statement, bool& anyEnabled);
    [[nodiscard]] int bodyDebugLine(const QString& method, int reportedLine,
        const QString& statement) const;
    [[nodiscard]] bool accepts(const ObjectKey& key) const;
    [[nodiscard]] ObjectKey currentKey() const;
    [[nodiscard]] QString currentSource() const;
    [[nodiscard]] bool isModified() const;
    [[nodiscard]] bool isBusy() const;
    [[nodiscard]] QString activityDisplay() const;
    [[nodiscard]] QString displayName() const;
    [[nodiscard]] QString tabTitle() const;
    [[nodiscard]] static bool isDebuggableMember(
        const QString& sourceUnit, const QString& role, const QString& memberKind);
    void setLoading(const ObjectKey& key);
    void applySource(const ProgramSource& source);
    [[nodiscard]] bool applyCompileResult(const ProgramCompileResult& result);
    void setError(const ObjectKey& key, const QString& message);
    void setCompletionWords(const QStringList& words);
    void setColumns(const QVector<MetadataColumn>& columns);
    void setDependencies(const QVector<MetadataDependency>& dependencies);
    void setObjectComment(const QString& comment);
    void requestCompile();
    void requestCompileModified();
    void requestObjectAtCursor();
    void formatCurrent();
    [[nodiscard]] bool saveCurrentToFile();
    // A nonpositive line selects the source unit without moving its cursor.
    QToolBar* createSourceDebugToolbar(QObject* session);
    void navigateToLocation(const ObjectKey& key, int line, int column, bool selectLine = false);

signals:
    void compilationFinished(bool succeeded);
    void compileRequested(ProgramCompileRequest request);
    void reloadRequested(ObjectKey key);
    void testRequested(ObjectKey key);
    void routineTestRequested(ObjectKey key, QString routineName, QString signature);
    void dependencyOpenRequested(ObjectKey key);
    void objectDrillRequested(ObjectKey context, QStringList parts);
    void detailsRequested(ObjectKey key);
    void titleChanged();
    void statusChanged();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void flushCursorState(bool force = false);
    QTimer* cursorSaveTimer_ = nullptr;
    QVariantMap pendingCursorState_;
    bool tabMemberRefreshPending_ = false;
    QHash<QString, QPair<int, int>> pendingEditorCursors_;
    void clearErrorTextSelection();
    SqlEditor* editorFor(const ObjectKey& key) const;
    QHash<const SqlEditor*, QPair<int, bool>> nonBlankSource_;
    void updateState();
    void setActivityState(const QString& state);
    void requestCompileAll();
    void requestCompileUnit(const ObjectKey& key);
    void startCompile(const ProgramCompileRequest& request);
    [[nodiscard]] ProgramCompileRequest compileRequest(
        const ObjectKey& key, const QString& source) const;
    void appendCompileResult(const ProgramCompileResult& result);
    void invalidateCompileDiagnostics(const ObjectKey& key);
    void appendCancelledBody();
    [[nodiscard]] QString serverFingerprintFor(const ObjectKey& key) const;
    [[nodiscard]] QString serverSourceFor(const ObjectKey& key) const;
    [[nodiscard]] bool objectExistsFor(const ObjectKey& key) const;
    [[nodiscard]] quint64 documentVersionFor(const ObjectKey& key) const;
    void setServerSnapshot(const ObjectKey& key, const QString& source, const QString& fingerprint);
    void showDifference(const ObjectKey& key, const QString& databaseSource,
        const QString& baseSource = {}, const QString& localSource = {});
    [[nodiscard]] static QString sourceFingerprint(const QString& source);
    void saveCurrentDraft(bool closing = false);
    void refreshCurrent();
    void navigateToError(int row);
    void requestPendingSymbols();
    void rebuildMembers();
    void refreshMemberRows(bool specChanged, bool bodyChanged, bool preserveTabCache = false);
    void switchMemberRows();
    void clearCachedMemberRows();
    void updateMemberSummary();
    QHash<int, QList<QTreeWidgetItem*>> cachedMemberRows_;
    int displayedMemberSource_ = -1;
    void queueMemberUpdate(SqlEditor* editor);
    QSet<SqlEditor*> dirtyMemberEditors_;
    QHash<SqlEditor*, quint64> savedDraftVersions_;
    QHash<SqlEditor*, QString> draftBaselines_;

    ObjectKey key_;
    QTabWidget* sourceTabs_ = nullptr;
    QToolBar* sourceDebugToolbar_ = nullptr;
    QPointer<QObject> sourceDebugSession_;
    SqlEditor* specification_ = nullptr;
    SqlEditor* body_ = nullptr;
    QSet<int> bodyBreakpointLines_;
    QTableWidget* errors_ = nullptr;
    QTableWidget* columns_ = nullptr;
    QTableWidget* dependencies_ = nullptr;
    QLabel* viewStatus_ = nullptr;
    QLabel* viewColumnCount_ = nullptr;
    QLabel* viewDependencyCount_ = nullptr;
    QPlainTextEdit* viewComment_ = nullptr;
    QPlainTextEdit* differences_ = nullptr;
    QWidget* memberPane_ = nullptr;
    QPointer<QLineEdit> errorTextSelection_;
    int errorTextAnchor_ = -1;
    bool selectingErrorText_ = false;
    QTreeWidget* outline_ = nullptr;
    QLineEdit* memberFilter_ = nullptr;
    QComboBox* memberSourceFilter_ = nullptr;
    QComboBox* memberSort_ = nullptr;
    QLabel* memberCount_ = nullptr;
    QLabel* state_ = nullptr;
    QString activityState_ = QStringLiteral("等待源码");
    QPushButton* compile_ = nullptr;
    QPushButton* compileBody_ = nullptr;
    QPushButton* compileAll_ = nullptr;
    QPushButton* applyMerge_ = nullptr;
    QTimer* draftTimer_ = nullptr;
    QTimer* symbolTimer_ = nullptr;
    QSet<SqlEditor*> pendingSymbolEditors_;
    QSet<SqlEditor*> loadedSourceEditors_;
    QSet<SqlEditor*> refreshingSourceEditors_;
    QSet<SqlEditor*> symbolRequestsInFlight_;
    QVector<CodeSymbol> specificationSymbols_;
    QVector<CodeSymbol> bodySymbols_;
    QString specificationSymbolError_;
    QString bodySymbolError_;
    bool busy_ = false;
    int pendingCompiles_ = 0;
    bool applyingSource_ = false;
    // External functions have no package/member model.  Keep this capability
    // decision stable while asynchronous symbol requests complete.
    bool externalFunctionWithoutMembers_ = false;
    bool compileAllActive_ = false;
    bool compileAllSpecificationSucceeded_ = false;
    ProgramCompileRequest queuedBodyRequest_;
    QString specificationServerSource_;
    QString bodyServerSource_;
    QString specificationServerFingerprint_;
    QString bodyServerFingerprint_;
    bool specificationExists_ = true;
    bool bodyExists_ = true;
    quint64 specificationVersion_ = 0;
    quint64 bodyVersion_ = 0;
    ObjectKey pendingNavigationKey_;
    int pendingNavigationLine_ = 0;
    int pendingNavigationColumn_ = 0;
    bool pendingNavigationSelectLine_ = false;
    struct DraftWriteState {
        QMutex mutex;
        QHash<QString, quint64> latestTickets;
        quint64 nextTicket = 0;
    };
    struct CursorWriteState {
        QMutex mutex;
        QWaitCondition finished;
        QVariantMap pendingValues;
        bool writing = false;
    };
    qint64 latestDiffRequest_ = 0;
    QString pendingMergedSource_;
    ObjectKey pendingDiffKey_;
    quint64 pendingDiffVersion_ = 0;
    std::shared_ptr<DraftWriteState> draftWriteState_ = std::make_shared<DraftWriteState>();
    std::shared_ptr<CursorWriteState> cursorWriteState_ = std::make_shared<CursorWriteState>();
};

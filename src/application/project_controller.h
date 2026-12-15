#pragma once

#include "core/project_state.h"
#include "density_build_operation.h"
#include "import_operation.h"
#include "persistence/save_transaction_v2.h"

#include <QObject>
#include <QElapsedTimer>
#include <QPointer>

#include <optional>
#include <variant>
#include <vector>

namespace cadcontour {

persistence::OpenV2Limits applicationOpenV2Limits(persistence::ManifestLimits manifest,
    cache::ResourceLimits pointCache, std::optional<std::uint64_t> densityGridComparisonBudget = {}) noexcept;

struct SaveRequest {
    QString manifestPath; // first Save and Save As require an absolute path
    persistence::ManifestLimits limits{4ULL << 20, 4096, 32};
    std::optional<persistence::SaveV2Limits> catalogLimits;
};

struct PartialSaveAsRequest {
    QUuid token;
    persistence::SaveAsConsentV2 consent;
};

struct OpenRequest {
    QString manifestPath;
    persistence::ManifestLimits limits{4ULL << 20, 4096, 32};
    cache::ResourceLimits readerLimits{1ULL << 20, 0, 2};
    bool replacementConfirmed = false;
    std::optional<ImportContext> expectedContext;
    std::optional<std::uint64_t> densityGridComparisonBudget; // further restricts the application limit for v2
};
struct RecoveryRequest {
    persistence::RecoveryCandidate candidate;
    persistence::RecoveryLimits limits;
    cache::ResourceLimits readerLimits{1ULL << 20, 0, 2};
    bool replacementConfirmed = false;
    std::optional<ImportContext> expectedContext;
    std::optional<std::uint64_t> densityGridComparisonBudget; // further restricts the application limit for envelope 3
};

class ProjectController : public QObject {
    Q_OBJECT

public:
    explicit ProjectController(QObject *parent = nullptr);
    explicit ProjectController(QString storageRoot, QObject *parent = nullptr);
    ~ProjectController() override;

    const ProjectState *project() const noexcept;
    bool canUndo() const noexcept { return session_ && session_->history.canUndo(); }
    bool canRedo() const noexcept { return session_ && session_->history.canRedo(); }
    const OperationState &operation() const noexcept { return operation_; }
    ShutdownState shutdownState() const noexcept { return shutdown_; }
    // Owner-thread consumer registration; detach/destruction cancels an active import.
    CommandResult setNonZeroZConsumer(QObject *consumer);
    std::optional<NonZeroZRequest> pendingNonZeroZ() const;
    // Stale, duplicate or invalid responses return Rejected/InvalidValue.
    CommandResult answerNonZeroZ(const NonZeroZRequest &request, io::ZDecision decision);

    CommandResult newProject();
    CommandResult importAscXyz(ImportRequest request);
    CommandResult startDensityBuild(density::BuildLimits limits = applicationDensityBuildLimits());
    // Owner-thread view of the current session. Build preparation can invalidate entry references.
    // Replacing or closing the session invalidates the view itself.
    const std::vector<DensityMapEntry> &densityMaps() const noexcept;
    std::optional<DensityMapId> activeDensityMapId() const noexcept;
    std::shared_ptr<const DensityMapDescription> activeDensityMap() const noexcept;
    bool preciseStarted() const noexcept { return session_ && bool(session_->precise); }
    CommandResult selectDensityMap(DensityMapId id);
    CommandResult answerPreciseReset(const PreciseResetRequest &request, bool confirmed);
    CommandResult saveProject(SaveRequest request = {});
    CommandResult saveProjectAs(SaveRequest request);
    std::shared_ptr<const PartialSaveAsRequest> pendingPartialSaveAs() const noexcept;
    CommandResult answerPartialSaveAs(QUuid token, bool confirmed);
    CommandResult openProject(OpenRequest request);
    CommandResult recheckPointCache(cache::ResourceLimits limits = {1ULL << 20, 0, 2});
    CommandResult recheckDatasets(persistence::OpenV2Limits limits);
    const persistence::CacheAvailability *pointCacheAvailability() const noexcept;
    const persistence::DensityAvailability *densityAvailability(DensityMapId id) const noexcept;
    const persistence::DensityAvailability *densityAvailabilityAt(std::size_t index) const noexcept;
    // Explicit dataset I/O. Call on the owner thread to capture the binding, or use
    // retained immutable descriptions with the headless reader on a worker.
    persistence::Result<persistence::DensityReaderOpen> openDensityMapReader(DensityMapId id,
        density::TileBudgets budgets, const density::Cancel &cancel = {}) const;
    bool canEditCell() const noexcept;
    bool isDirty() const noexcept;
    const persistence::SavedProject *savedProject() const noexcept;
    const persistence::SavedProject *unconfirmedSave() const noexcept;
    const persistence::SavedProjectV2 *savedProjectV2() const noexcept;
    const persistence::SavedProjectV2 *unconfirmedSaveV2() const noexcept;
    CommandResult autosave(); // timer tick: Busy is skipped, never queued
    CommandResult discoverRecovery(persistence::RecoveryLimits limits = {});
    const std::vector<persistence::RecoveryCandidate> &recoveryCandidates() const noexcept;
    CommandResult restoreRecovery(RecoveryRequest request);
    CommandResult rejectRecovery(persistence::RecoveryCandidate candidate, persistence::RecoveryLimits limits = {});
    const persistence::RecoveryRecord *recoveryRecord() const noexcept;
    bool recoveryRequiresSaveAs() const noexcept;
    // UI captures this before file selection; startImport rechecks it before launching.
    std::optional<ImportContext> importContext() const noexcept;
    // Intent applicability during notifications/Autosave, independent of admission.
    std::optional<ImportContext> importSelectionContext() const noexcept;
    // Read-only lifecycle context even while Busy; this never grants admission.
    std::optional<ImportContext> fileCommandContext() const noexcept;
    CommandResult closeProject(bool discardConfirmed = false);
    CommandResult setCell(double value);
    CommandResult undo();
    CommandResult redo();
    CommandResult cancelOperation();
    CommandResult requestShutdown(bool discardConfirmed = false);

signals:
    // Emitted once with both domain state and undo history settled; reentry is rejected.
    void stateChanged();
    void operationChanged();
    void shutdownChanged();
    void nonZeroZConfirmationChanged();
    void recoveryChanged();
    // Retry hint after an outer CommandScope releases its guard, not an admission grant.
    void commandTransitionFinished();

private:
    friend class ProjectControllerTestAccess;
    friend class OperationTestAccess;
    friend class SaveTestAccess;
    friend class OpenTestAccess;
    friend class RecoveryTestAccess;
    class CommandScope;
    struct CellEdit { double before; double after; };
    struct DensitySelectionEdit { std::optional<DensityMapId> before; std::optional<DensityMapId> after; };
    using Edit = std::variant<CellEdit, DensitySelectionEdit>;
    struct EditHistory {
        std::vector<Edit> entries;
        std::size_t next = 0;
        int index() const noexcept { return static_cast<int>(next); }
        int count() const noexcept { return static_cast<int>(entries.size()); }
        bool canUndo() const noexcept { return next != 0; }
        bool canRedo() const noexcept { return next != entries.size(); }
        const Edit *step(bool undo) const noexcept;
        CommandResult preparePush();
        void push(Edit edit) noexcept;
        void move(bool undo) noexcept { undo ? --next : ++next; }
    };
    struct PendingPreciseReset {
        PreciseResetRequest request;
        OperationStamp project;
        WorkingInputStamp working;
        std::uint64_t preciseRevision;
        int historyIndex;
    };
    // One owner for stage content and its own edit history. A stage may be
    // started before any geometry has been produced.
    struct PreciseStageState { virtual ~PreciseStageState() = default; };
    struct PendingPartialSaveAs {
        std::shared_ptr<const PartialSaveAsRequest> offer;
        std::shared_ptr<const persistence::SaveInputV2> capture;
        OperationStamp stamp;
        OperationId intent;
    };
    // DatasetLocation retains accepted files across session/controller destruction.
    struct ProjectSession {
        explicit ProjectSession(ProjectState value) : state(std::move(value)) {}
        ProjectState state;
        EditHistory history;
        std::optional<PendingPreciseReset> pendingPreciseReset;
        std::unique_ptr<PreciseStageState> precise;
        std::uint64_t preciseRevision = 0;
        std::shared_ptr<const persistence::SavedProject> saved;
        std::shared_ptr<const persistence::SavedProject> unconfirmed;
        // Effective dataset observation from Open/Restore/Recheck or a persisted Save receipt.
        std::shared_ptr<const persistence::SavedProject> datasetBinding;
        bool catalogSchema = false;
        std::uint64_t catalogBoundaryComparisons = 0; // sum for the immutable grids in state
        std::shared_ptr<const persistence::SavedProjectV2> catalogSaved, catalogUnconfirmed;
        std::vector<persistence::DensityAvailability> densityObservations;
        std::shared_ptr<const persistence::CacheAvailability> availability =
            std::make_shared<const persistence::CacheAvailability>();
        QUuid recoveryId = QUuid::createUuid();
        std::shared_ptr<const persistence::RecoveryRecord> recovery;
        std::shared_ptr<const persistence::RecoveryLease> recoveryLease;
        std::shared_ptr<const persistence::RecoveryRecord> recoverySaveAsSource;
        bool recoveryConflict = false;
        bool discardRecoveryOnShutdown = false;
        std::optional<PendingPartialSaveAs> partialSaveAs;
    };
    struct VerificationState {
        std::uint64_t generation = 0;
        double sourceCell = 0;
        std::uint64_t value = 0;
        std::unique_ptr<VerificationProduct> acceptedProduct;
    };
    struct DensityBuildSnapshot {
        ImportedDataset dataset;
        cache::CacheMetadata source;
        density::BuildLimits limits;
        std::uint64_t revision;
    };
    CommandResult checkEntry() const noexcept;
    CommandResult moveHistory(bool undo);
    CommandResult applyCell(double value, std::optional<bool> undo);
    CommandResult changeDensitySelection(DensitySelectionAction action, std::optional<DensityMapId> target,
                                        bool confirmed = false);
    void invalidateAfterInputChange(bool selection);
    CommandResult startOperation(OperationWork work,
                                std::function<void(VerificationState &)> finalize = {});
    CommandResult startWork(OperationWork work, OperationKind kind, bool replacementConfirmed = false,
                            std::optional<DensityBuildSnapshot> densitySnapshot = {});
    CommandResult startImport(ImportRequest request, io::ZHandler handler);
    CommandResult startSave(SaveRequest request, bool saveAs);
    CommandResult startSaveV2(SaveRequest request, bool saveAs);
    CommandResult launchSaveV2(std::shared_ptr<const persistence::SaveInputV2> capture,
                               std::shared_ptr<const PartialSaveAsRequest> confirmed = {});
    void prepareSaveV2Adoption(const persistence::SavedProjectV2 &prepared);
    void processSaveV2Receipt(OperationId id, persistence::SaveCommitResultV2 receipt);
    bool cacheAvailable() const noexcept;
    void processSaveReceipt(OperationId id, std::shared_ptr<const persistence::SavedProject> prepared,
                            persistence::SaveCommitResult receipt);
    std::unique_ptr<ProjectSession> prepareImport(const ImportReadyProduct &product);
    static std::shared_ptr<const persistence::SavedProject> projectV2Summary(const persistence::SavedProjectV2 &project);
    bool acceptCatalogOpen(OperationId id, ReadyProductLease &lease,
        const persistence::LoadedProjectV2 &loaded, const persistence::RestoredCatalogRecovery *restored);
    void adoptCatalogProject(std::unique_ptr<ProjectSession> &candidate) noexcept;
    void invalidateOperation(bool logInvalidation = true);
    bool applicable(OperationId id) const noexcept;
    bool acceptDensityBuild(OperationId id, ReadyProductLease &lease);
    void processReady(OperationId id);
    void finishOperation(OperationId id, WorkerStatus status, OperationFailure failure, bool warning);
    void finishCommand();
    void notifyNonZeroZConfirmation();
    void processRecoveryReceipt(OperationId id, std::shared_ptr<const persistence::RecoveryRecord> record,
        std::shared_ptr<const persistence::RecoveryLease> lease, persistence::RecoveryReceipt receipt);
    void acceptRecoverySaveAs() noexcept;
    void retireRecovery(bool discardConfirmed = false);
    void finishRecoverySessions();
    bool preemptAutosave();

    std::unique_ptr<ProjectSession> session_;
    QString storageRoot_;
    QString recoveryRoot_;
    QTimer autosaveTimer_;
    QTimer autosaveSoon_;
    struct RetiredRecovery {
        QUuid id;
        std::shared_ptr<const persistence::RecoveryLease> lease;
        bool discard = false;
    };
    std::vector<RetiredRecovery> retiredRecoveries_;
    std::shared_ptr<const std::vector<persistence::RecoveryCandidate>> recoveryCandidates_;
    bool recoveryClosing_ = false;
    std::function<persistence::Result<std::unique_ptr<persistence::RecoveryTransaction>>(
        QString, persistence::RecoveryRecord, std::shared_ptr<const persistence::RecoveryLease>,
        persistence::RecoveryLimits, std::function<bool()>)> recoveryPrepare_;
    QString importSourcePath_;
    OperationSnapshot snapshot_;
    std::optional<DensityBuildSnapshot> densityBuildSnapshot_;
    std::uint64_t contextEpoch_ = 0;
    // Internal fault seam; tests can cancel/invalidate or fail during preparation.
    std::function<void()> prepareImportHook_;
    std::function<void()> prepareOpenHook_;
    std::function<void(const DensityReadyProduct &)> prepareDensityHook_;
    std::function<void(WorkerOutcome &, const OperationSnapshot &, const WorkerControl &)> densityWorkHook_;
    std::function<persistence::SaveResult<std::unique_ptr<persistence::SaveTransaction>>(
        persistence::SaveInput, persistence::SaveCallbacks)> savePrepare_;
    std::function<persistence::SavePreparationV2(persistence::SaveInputV2, persistence::SaveCallbacks)> saveV2Prepare_;
    struct SaveV2Adoption {
        struct Map {
            std::shared_ptr<const DensityMapDescription> before;
            std::shared_ptr<const DensityMapDescription> published;
            persistence::DensityAvailability availability;
        };
        std::shared_ptr<const persistence::SavedProject> summary;
        std::shared_ptr<const persistence::CacheAvailability> cacheAvailability;
        std::vector<Map> maps;
    };
    std::shared_ptr<const persistence::SaveInputV2> saveV2Capture_;
    std::shared_ptr<const PartialSaveAsRequest> saveV2Offer_;
    std::optional<SaveV2Adoption> saveV2Adoption_;
    std::unique_ptr<ProjectSession> catalogRestoreAdoption_;
    std::uint64_t lastIdentity_ = 0;
    bool executing_ = false;
    OperationRunner runner_;
    OperationState operation_;
    OperationId lastOperationId_ = 0;
    OperationId lastImportContextOperation_ = 0;
    ShutdownState shutdown_ = ShutdownState::Open;
    QElapsedTimer operationClock_;
    std::function<void(VerificationState &)> finalize_;
    std::unique_ptr<VerificationState> verification_;
    std::unique_ptr<VerificationState> previousVerification_;
    bool completionPending_ = false;
    bool operationNotificationPending_ = false;
    bool confirmationNotificationPending_ = false;
    bool transitionNotificationPosted_ = false;
    QPointer<QObject> zConsumer_;
    QMetaObject::Connection zConsumerDestroyed_;
};

} // namespace cadcontour

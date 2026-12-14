#pragma once

#include "core/project_state.h"
#include "density/density_build.h"
#include "io/asc_xyz_importer.h"
#include "persistence/save_transaction.h"
#include "persistence/save_transaction_v2.h"
#include "persistence/project_open.h"
#include "persistence/recovery_store.h"

#include <QTemporaryDir>
#include <QUuid>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace cadcontour {

using OperationId = std::uint64_t;

bool sameCacheMetadata(const cache::CacheMetadata &a, const cache::CacheMetadata &b) noexcept;

// Presence in the mailbox means a decision is pending. The token is unique even
// across controller lifetimes, where OperationId starts over. One request per operation.
struct NonZeroZRequest {
    OperationId operationId = 0;
    QUuid requestId;
    std::uint64_t line = 0;
    double value = 0;
    bool operator==(const NonZeroZRequest &) const = default;
};
enum class OperationPhase { Preparing, Computing, Parsing, BuildingCache, Finalizing, Cleanup,
                            DensityScan, DensityReplay, DensityHandoff };
enum class WorkerStatus { Succeeded, Cancelled, Failed };
enum class PublicationDecision { Pending, Accept, Discard };
enum class OperationStatus { Idle, Starting, Running, Cancelling, Finishing,
                             Succeeded, Cancelled, Failed, Discarded, ConfirmationRequired };
enum class ShutdownState { Open, Closing, Ready };
enum class FailureCategory { InvalidInput, ResourceUnavailable, ExecutionFailure };
enum class FailureReason { PreparationFailed, LaunchFailed, NativeObservationFailed, OutOfMemory, StandardException,
                           UnknownException, InvalidProduct, PublicationFailed, ImportFailed, CandidatePreparationFailed,
                           SaveFailed, OpenFailed, RecoveryFailed, DensityBuildFailed };
enum class OperationKind { Verification, Import, Save, Open, RecheckCache, Autosave,
                           DiscoverRecovery, RestoreRecovery, RejectRecovery, CloseRecovery, BuildDensity,
                           Rough, Precise };

constexpr bool usesWorkingDensity(OperationKind kind) noexcept
{
    return kind == OperationKind::Rough || kind == OperationKind::Precise;
}

struct OperationFailure {
    FailureCategory category = FailureCategory::ExecutionFailure;
    FailureReason reason = FailureReason::UnknownException;
    OperationPhase phase = OperationPhase::Preparing;
    std::array<char, 192> detail{};
    std::optional<std::uint32_t> systemCode;
    std::optional<cache::Error> importError; // preserves parser/cache category, phase and source location
    std::optional<persistence::SaveError> saveError;
    std::optional<persistence::SaveErrorV2> saveErrorV2;
    std::optional<persistence::Error> openError;
    std::optional<persistence::Error> recoveryError;
    std::optional<density::BuildError> densityError;
    std::optional<persistence::Error> densityPathError;
    std::optional<cache::FileCleanupError> densityCleanupError;
    std::optional<cache::FileCleanupError> densityDirectoryCleanupError;
    bool hasDensityCleanupError() const noexcept;
    static OperationFailure make(FailureReason reason, OperationPhase phase,
                                 const char *detail = nullptr) noexcept;
};

// Fixed-size, latest-value mailbox; neither strings nor per-update Qt events.
struct OperationProgress {
    OperationPhase phase = OperationPhase::Preparing;
    std::uint64_t completed = 0;
    std::optional<std::uint64_t> total;
    bool operator==(const OperationProgress &) const = default;
};

struct OperationSnapshot {
    OperationStamp stamp{};
    double cell = 0;
    // No stamp is invented for NoProject. Epoch distinguishes changes of application context.
    std::optional<OperationStamp> projectContext;
    std::uint64_t contextEpoch = 0;
    OperationKind kind = OperationKind::Verification;
    bool replacementConfirmed = false;
    bool nonZeroZConsumerAvailable = false;
    std::optional<WorkingInputStamp> workingInput;
    std::optional<std::uint64_t> preciseRevision;
};

// Task 02 verification transport, isolated from ProjectState and production datasets.
struct VerificationProduct {
    double sourceCell = 1.0;
    std::uint64_t value = 0;
    std::shared_ptr<const void> resource; // optional immutable RAII lifetime token
};

struct ImportReadyProduct {
    cache::CacheMetadata metadata;
    io::SourceSummary source;
    QString sourcePath;
    QString storageId;
    QString storageDirectory;
    QString relativeCachePath;
};

// Worker-only: never installed in OperationContext or borrowed by the application.
// Member order destroys PendingCache before its containing directory guard.
struct WorkerImportProduct {
    std::unique_ptr<QTemporaryDir> directory;
    io::ImportProduct data;
    ImportReadyProduct ready;
};

struct DensityReadyProduct {
    QString path;
    QString directory;
    DensityFileFingerprint fingerprint;
    cache::CacheMetadata source;
    RasterGrid grid;
    density::BuildLimits limits;
    density::BuildMetrics metrics;
};

// Owns the newly created directory by handle. Discard removes only that
// directory, and succeeds only when it is empty.
class DensityAttemptDirectory {
public:
    DensityAttemptDirectory() = default;
    DensityAttemptDirectory(void *handle, QString path) noexcept;
    DensityAttemptDirectory(DensityAttemptDirectory &&) noexcept;
    DensityAttemptDirectory &operator=(DensityAttemptDirectory &&) = delete;
    ~DensityAttemptDirectory();
    const QString &path() const noexcept { return path_; }
    explicit operator bool() const noexcept { return handle_ != nullptr; }
    void releaseToOwner() noexcept;
    std::optional<cache::FileCleanupError> discard() noexcept;
private:
    void *handle_ = nullptr;
    QString path_;
};

struct WorkerDensityProduct {
    // Destroy the D guard before the containing directory.
    DensityAttemptDirectory directory;
    density::BuildProduct data;
    DensityReadyProduct ready;
    cache::CacheMetadata source;
    density::BuildLimits limits;
};

struct WorkerOutcome {
    WorkerStatus status = WorkerStatus::Failed;
    OperationFailure failure;
    std::unique_ptr<VerificationProduct> product;
    std::unique_ptr<WorkerImportProduct> imported;
    std::unique_ptr<persistence::SaveTransaction> save;
    std::unique_ptr<persistence::SaveTransactionV2> saveV2;
    std::shared_ptr<const persistence::SaveAsConsentV2> saveAsOffer;
    std::shared_ptr<const persistence::LoadedProject> loaded;
    std::shared_ptr<const persistence::LoadedProjectV2> loadedCatalog;
    std::unique_ptr<persistence::RecoveryTransaction> recovery;
    std::shared_ptr<const persistence::RestoredRecovery> restored;
    std::shared_ptr<const persistence::RestoredCatalogRecovery> restoredCatalog;
    std::shared_ptr<const std::vector<persistence::RecoveryCandidate>> discovered;
    std::unique_ptr<WorkerDensityProduct> density;
    static WorkerOutcome success(std::unique_ptr<VerificationProduct> product) noexcept;
    static WorkerOutcome success(std::unique_ptr<WorkerImportProduct> product) noexcept;
    static WorkerOutcome success(std::unique_ptr<persistence::SaveTransaction> product) noexcept;
    static WorkerOutcome success(std::shared_ptr<const persistence::LoadedProject> product) noexcept;
    static WorkerOutcome success(std::unique_ptr<WorkerDensityProduct> product) noexcept;
    static WorkerOutcome success(std::nullptr_t) noexcept { return success(std::unique_ptr<VerificationProduct>{}); }
    static WorkerOutcome cancelled(OperationFailure failure = {}) noexcept;
    static WorkerOutcome failed(OperationFailure failure) noexcept;
};

// Only immutable values and the legacy verification token cross the Ready boundary.
struct ReadyOutcome {
    WorkerStatus status = WorkerStatus::Failed;
    OperationFailure failure;
    std::unique_ptr<VerificationProduct> product;
    std::optional<ImportReadyProduct> imported;
    std::shared_ptr<const persistence::SavedProject> save;
    std::shared_ptr<const persistence::SavedProjectV2> saveV2;
    std::shared_ptr<const persistence::SaveAsConsentV2> saveAsOffer;
    std::shared_ptr<const persistence::LoadedProject> loaded;
    std::shared_ptr<const persistence::LoadedProjectV2> loadedCatalog;
    std::shared_ptr<const persistence::RecoveryRecord> recovery;
    std::shared_ptr<const persistence::RecoveryLease> recoveryLease;
    std::shared_ptr<const persistence::RestoredRecovery> restored;
    std::shared_ptr<const persistence::RestoredCatalogRecovery> restoredCatalog;
    std::shared_ptr<const std::vector<persistence::RecoveryCandidate>> discovered;
    std::optional<DensityReadyProduct> density;
};

struct OperationState {
    OperationId id = 0;
    OperationStamp stamp{};
    OperationKind kind = OperationKind::Verification;
    OperationStatus status = OperationStatus::Idle;
    OperationProgress progress;
    std::optional<WorkerStatus> workerStatus;
    std::optional<OperationFailure> failure;
    PublicationDecision decision = PublicationDecision::Pending;
    bool active = false;
    bool publicationRevoked = false;
    bool cancellationRequested = false;
    bool cleanupWarning = false;
    std::optional<OperationFailure> cleanupFailure; // Build release diagnostics, independent of status/failure
    std::optional<density::BuildMetrics> densityBuildMetrics; // accepted Build of this operation
    std::optional<density::IoMetrics> densityProbeReads;
    std::uint32_t catalogPeakOpenFiles = 0;
    std::uint64_t catalogBoundaryComparisons = 0;
    std::optional<persistence::SaveV2Metrics> saveV2Metrics; // v2 publication attempt completed
    bool saveAsRequired = false; // first in-place v2 Save could not carry its captured datasets
    std::optional<std::uint32_t> completionObservationError;
};

} // namespace cadcontour

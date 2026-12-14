#pragma once

#include "project_open.h"
#include "project_open_v2.h"
#include "recovery_record_v3.h"

#include <functional>

class QFileDevice;

namespace cadcontour { class ProjectController; }

namespace cadcontour::persistence {

enum class RecoveryDisposition { Open, Closed, Rejected };
enum class RecoverySessionState { Active, Interrupted, Closed, Rejected, Invalid };
enum class RecoveryRelation { Unsaved, MatchesExplicit, Modified, Conflict, Unknown };
struct RecoveryLimits {
    ManifestLimits manifest{4ULL << 20, 4096, 32};
    std::uint64_t maxRecordBytes = 12ULL << 20;
    std::uint32_t maxRecords = 1024;
    std::uint64_t maxDiscoveryBytes = 64ULL << 20;
};

// Kernel-only lifetime marker: destruction performs no filesystem I/O. The marker
// disappears on process termination, including a crash; UUIDs prevent PID reuse.
class RecoveryLease {
public:
    ~RecoveryLease();
    static Result<std::shared_ptr<const RecoveryLease>> acquire(QUuid session);
    static Result<bool> active(QUuid session);
    QUuid sessionId() const noexcept { return session_; }
private:
    RecoveryLease(void *handle, QUuid session) : handle_(handle), session_(session) {}
    void *handle_;
    QUuid session_;
};

// Transient owner evidence. It is issued only after an applicable persisted Save As,
// and is scoped to the recovery version and the exact new explicit baseline.
class RecoverySaveAsEvidence {
    friend class cadcontour::ProjectController;
    friend class RecoveryTransaction;
    RecoverySaveAsEvidence(QUuid session, QByteArray before, QString path, QByteArray digest)
        : session_(session), before_(std::move(before)), path_(std::move(path)), digest_(std::move(digest)) {}
    QUuid session_;
    QByteArray before_;
    QString path_;
    QByteArray digest_;
};

struct RecoveryRecord {
    QUuid sessionId;
    RecoveryDisposition disposition = RecoveryDisposition::Open;
    std::shared_ptr<const SavedProject> state;
    std::shared_ptr<const SavedProject> baseline;
    QByteArray digest;
    bool requiresSaveAs = false; // established conflict; baseline is provenance, not a saved state
    std::shared_ptr<const RecoveryStateV3> catalogState;
    std::shared_ptr<const RecoverySaveAsEvidence> saveAsEvidence;
};
struct RecoveryCandidate {
    QUuid sessionId;
    RecoverySessionState session = RecoverySessionState::Invalid;
    RecoveryRelation relation = RecoveryRelation::Unknown;
    std::shared_ptr<const RecoveryRecord> record;
    std::optional<Error> error;
};
struct RestoredRecovery {
    LoadedProject project; // state/physical binding, not the explicit baseline
    std::shared_ptr<const SavedProject> baseline;
    std::shared_ptr<const RecoveryRecord> source;
    std::shared_ptr<const RecoveryLease> lease;
    bool conflict = false;
};
struct RestoredCatalogRecovery {
    LoadedProjectV2 project; // effective catalog and per-dataset availability
    std::shared_ptr<const RecoveryBaseline> baseline; // current explicit metadata, only if usable
    std::shared_ptr<const RecoveryRecord> source; // retains the exact state schema and original provenance
    std::shared_ptr<const RecoveryLease> lease;
    bool conflict = false;
    bool cleanupWarning = false;
};

// Metadata-only capture of accepted state and immutable working references.
// Retain the selected v2 schema even when the catalog is empty.
Result<RecoveryStateV3> captureCatalogRecovery(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    bool retainV2, ManifestLimits limits, std::optional<RecoveryBaseline> baseline = {});

// All functions below perform bounded metadata I/O and belong on the managed worker.
// Discovery never claims, accepts, rejects, removes or probes datasets.
Result<std::vector<RecoveryCandidate>> discoverRecovery(const QString &root, RecoveryLimits limits = {},
    cache::CacheReader::CancelCheck cancel = nullptr, void *context = nullptr);
Result<RestoredRecovery> restoreRecovery(const QString &root, const RecoveryCandidate &candidate,
    RecoveryLimits limits, cache::ResourceLimits readerLimits,
    cache::CacheReader::CancelCheck cancel = nullptr, void *context = nullptr);
Result<std::vector<RecoveryCandidate>> discoverCatalogRecovery(const QString &root, RecoveryLimits limits = {},
    const density::Cancel &cancel = {});
// Mixed discovery for the controller. Legacy records retain their legacy representation.
Result<std::vector<RecoveryCandidate>> discoverProjectRecovery(const QString &root, RecoveryLimits limits = {},
    const density::Cancel &cancel = {});
Result<RestoredCatalogRecovery> restoreCatalogRecovery(const QString &root, const RecoveryCandidate &candidate,
    RecoveryLimits limits, OpenV2Limits openLimits, const density::Cancel &cancel = {});
Status rejectRecovery(const QString &root, const RecoveryCandidate &candidate, RecoveryLimits limits = {});
Status closeRecovery(const QString &root, QUuid session, RecoveryLimits limits = {},
    std::shared_ptr<const RecoveryLease> lease = {}, bool discardConfirmed = false);
QString recoveryFileName(QUuid session);

enum class RecoveryPhase { Target, BeforeLock, Open, Write, Flush, BeforeCommit, Published, Cleanup };
struct RecoveryReceipt {
    bool published = false;
    bool cleanupWarning = false;
    std::optional<Error> error;
};
class RecoveryTransactionTestAccess;
class RecoveryTransaction {
public:
    static Result<std::unique_ptr<RecoveryTransaction>> prepare(QString root, RecoveryRecord record,
        std::shared_ptr<const RecoveryLease> lease, RecoveryLimits limits,
        std::function<bool()> cancelled = {});
    ~RecoveryTransaction();
    const std::shared_ptr<const RecoveryRecord> &prepared() const noexcept;
    const std::shared_ptr<const RecoveryLease> &lease() const noexcept;
    RecoveryReceipt commit() noexcept; // after owner permission; never changes domain state
private:
    friend class RecoveryTransactionTestAccess;
    struct TestHooks {
        std::function<void(RecoveryPhase)> phase;
        std::function<qint64(QIODevice &, const char *, qint64)> write;
        std::function<bool(QFileDevice &)> flush;
        std::function<bool(QSaveFile &)> commit;
    };
    struct Impl;
    explicit RecoveryTransaction(std::unique_ptr<Impl> impl);
    static Result<std::unique_ptr<RecoveryTransaction>> prepareImpl(QString root, RecoveryRecord record,
        std::shared_ptr<const RecoveryLease> lease, RecoveryLimits limits,
        std::function<bool()> cancelled, std::shared_ptr<TestHooks> hooks);
    std::unique_ptr<Impl> impl_;
};

struct PreparedCatalogRecovery {
    RestoredCatalogRecovery restored;
    std::unique_ptr<RecoveryTransaction> publication; // optional lifecycle update, subject to owner permission
};
Result<PreparedCatalogRecovery> prepareCatalogRecovery(const QString &root, const RecoveryCandidate &candidate,
    RecoveryLimits limits, OpenV2Limits openLimits, const density::Cancel &cancel = {});

} // namespace cadcontour::persistence

#pragma once

#include "project_open_v2.h"

namespace cadcontour::persistence {

using SaveDatasetId = std::variant<cache::CacheId, DensityMapId>;

struct SaveOmissionV2 {
    SaveDatasetId dataset;
    DatasetOmission reason;
    bool operator==(const SaveOmissionV2 &) const = default;
};

struct SaveAsConsentV2 {
    QUuid contextId;
    QString canonicalTarget;
    QByteArray captureDigest;
    std::uint64_t targetVolume = 0;
    std::uint64_t targetDirectory = 0;
    std::vector<SaveOmissionV2> omissions;
    bool operator==(const SaveAsConsentV2 &) const = default;
};

// Latest unavailable source or in-place slot observation during preparation.
// Future Open independently observes the published target slot.
struct SaveDatasetObservationV2 {
    std::optional<DatasetOmission> unavailable;
    std::optional<SaveError> diagnostic;
};

struct SaveDensitySource {
    DensityMapId id;
    DensityBinding binding;
    std::optional<DatasetFileIdentity> identity;
    SaveDatasetObservationV2 observation;
};

struct SavedProjectV2 {
    ProjectSnapshotV2 snapshot;
    QString manifestPath;
    QByteArray manifestDigest;
    ImportedDataset pointCache;
    std::optional<DatasetFileIdentity> pointCacheIdentity;
    std::vector<SaveDensitySource> density;
    SaveDatasetObservationV2 pointCacheObservation;
};

using SaveV2Baseline = std::variant<std::monostate, std::shared_ptr<const SavedProject>,
    std::shared_ptr<const SavedProjectV2>>;

struct SaveV2Limits {
    OpenV2Limits validation;
    std::uint64_t maxWorkingBytes = 0;
    std::uint64_t maxStagingBytes = 0;
    std::uint32_t maxOpenFiles = 0;
};

struct SaveV2DatasetMetrics {
    std::uint64_t probeReadBytes = 0;
    std::uint64_t copyReadBytes = 0;
    std::uint64_t copyWriteBytes = 0;
    std::uint64_t verifyReadBytes = 0;
    std::uint64_t pointPages = 0;
    std::uint64_t decodedKeys = 0;
    std::uint64_t copies = 0;
};

struct SaveV2Metrics {
    SaveV2DatasetMetrics pointCache;
    SaveV2DatasetMetrics density;
    std::uint64_t manifestReadBytes = 0;
    std::uint64_t manifestWriteBytes = 0;
    std::uint64_t peakWorkingBytes = 0;
    std::uint64_t boundaryComparisons = 0;
    std::uint32_t peakOpenFiles = 0;
};

struct SaveInputV2 {
    ProjectSnapshotV2 snapshot;
    ImportedDataset pointCache;
    std::optional<DatasetFileIdentity> pointCacheIdentity;
    std::vector<SaveDensitySource> density;
    QString targetPath;
    SaveV2Baseline previous;
    bool saveAs = false;
    QUuid contextId;
    std::optional<SaveAsConsentV2> consent;
    SaveV2Limits limits{};
    // For controller captures, select the published slots after baseline verification.
    // A captured identity can supersede the baseline identity for the same slot.
    bool usePublishedBindings = false;
};

struct SaveErrorV2 {
    SaveError error;
    std::optional<SaveDatasetId> dataset;
    std::optional<DatasetOmission> unavailable;
};

struct SaveCommitResultV2 {
    SavePublication publication = SavePublication::NotPublished;
    std::optional<SaveErrorV2> error;
    bool cleanupWarning = false;
    std::shared_ptr<const SavedProjectV2> evidence;
    SaveV2Metrics metrics;
};

class SaveTransactionV2;
class SaveTransactionV2TestAccess;
using SavePreparationV2 = std::variant<std::unique_ptr<SaveTransactionV2>, SaveAsConsentV2, SaveErrorV2>;

// Worker-thread object. The prepared bindings can be adopted only after a Persisted
// receipt. Destroying the transaction or denying permission abandons the publication.
class SaveTransactionV2 {
public:
    static SavePreparationV2 prepare(SaveInputV2 input, SaveCallbacks callbacks = {});
    ~SaveTransactionV2();
    const std::shared_ptr<const SavedProjectV2> &prepared() const noexcept;
    const SaveV2Metrics &metrics() const noexcept;
    SaveCommitResultV2 commit(bool permission) noexcept;

private:
    friend class SaveTransactionV2TestAccess;
    struct TestHooks;
    struct Impl;
    explicit SaveTransactionV2(std::unique_ptr<Impl> impl);
    static SavePreparationV2 prepareImpl(SaveInputV2 input, SaveCallbacks callbacks, std::shared_ptr<TestHooks> hooks);
    std::unique_ptr<Impl> impl_;
};

} // namespace cadcontour::persistence

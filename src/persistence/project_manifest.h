#pragma once

#include "core/project_state.h"
#include "cache/point_cache_format.h"

#include <QByteArray>
#include <QIODevice>
#include <QUuid>

#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace cadcontour::persistence {

enum class ErrorCode {
    InvalidJson, UnsupportedVersion, UnsupportedFormat, MissingField, InvalidType,
    NumericRange, InvalidValue, InconsistentState, InvalidReference, ResourceExhausted, FileIO,
    BudgetExceeded, Cancelled
};
struct Error {
    ErrorCode code;
    QString field;
    QString detail;
    std::uint32_t systemCode = 0;
    bool admissionBudgetExceeded = false;
};
template<class T> class Result {
public:
    Result(T value) : data_(std::move(value)) {}
    Result(Error error) : data_(std::move(error)) {}
    explicit operator bool() const noexcept { return std::holds_alternative<T>(data_); }
    T &value() { return std::get<T>(data_); }
    const T &value() const { return std::get<T>(data_); }
    const Error &error() const { return std::get<Error>(data_); }
private:
    std::variant<T, Error> data_;
};
using Status = Result<std::monostate>;

// Caller-selected metadata admission budgets; zero is never unlimited. No version count cap.
// Tokens include property names, scalars and opening containers. Not a process RSS limit.
struct ManifestLimits {
    std::uint64_t maxBytes;
    std::uint64_t maxTokens;
    std::uint32_t maxDepth;
};
struct SourceMetadata {
    QString path; // informational only; never resolved as an internal dataset
    std::uint64_t bytes = 0;
    std::uint64_t lines = 0;
};
struct DatasetDescriptor {
    QString relativePath;
    cache::CacheMetadata metadata; // v1 point cache; new kinds require a schema version
};
struct ProjectSnapshot {
    ProjectId projectId;
    QUuid storageId;
    QUuid snapshotId;
    double cell = 1;
    SourceMetadata source;
    cache::CacheId pointCacheId;
    std::vector<DatasetDescriptor> datasets;
};

// A publication omission is historical metadata. Dataset availability is probed separately.
enum class DatasetOmission { Missing, Corrupt, Inaccessible, UnsupportedVersion };

struct DensityFingerprint {
    std::uint64_t fileSize = 0;
    QByteArray envelopeSha256; // SHA-256 of raw D header followed by raw index, 32 bytes
};
struct DensityMapFingerprint {
    DensityMapId id;
    DensityFingerprint fingerprint;
};
struct DensityMapMetadata {
    DensityMapId id;
    cache::CacheId cacheId; // the cache descriptor and root source are the logical provenance
    double cell = 0;
    cache::BoundingBox bounds; // minimum is the grid origin
    std::uint64_t width = 0;
    std::uint64_t height = 0;
    DensityBuildMethod method = DensityBuildMethod::C1;
    std::uint64_t tileSide = 0;
    std::uint64_t constructionGroupSide = 0;
};
struct DensityDatasetDescriptor {
    DensityMapId id;
    QString relativePath;
    std::uint32_t formatVersion = 0;
    DensityFingerprint fingerprint;
    std::optional<DatasetOmission> omission;
};
struct ProjectSnapshotV2 {
    ProjectSnapshot project;
    std::optional<DatasetOmission> pointCacheOmission;
    std::optional<DensityMapId> activeDensityMapId;
    std::vector<DensityMapMetadata> densityMaps;
    std::vector<DensityDatasetDescriptor> densityDatasets;
};

using VersionedProjectSnapshot = std::variant<ProjectSnapshot, ProjectSnapshotV2>;

// Metadata-only projection for a prospective destination. Does not save, copy, read a
// dataset, establish a save baseline or assert the destination files are available.
// These entry points are strictly v1.
Result<ProjectSnapshot> captureSnapshot(const ProjectState &state, QUuid storageId, QUuid snapshotId);
Result<QByteArray> encodeManifest(const ProjectSnapshot &snapshot, ManifestLimits limits);
Result<ProjectSnapshot> decodeManifest(const QByteArray &utf8, ManifestLimits limits);
// Bounded read from an already opened metadata device; no dataset I/O.
Result<ProjectSnapshot> readManifest(QIODevice &device, ManifestLimits limits);
// Digest of the exact bytes decoded, assigned only on success (no second file read).
Result<ProjectSnapshot> readManifest(QIODevice &device, ManifestLimits limits, QByteArray *digest);

// v2 projection uses the catalog's retained fingerprints. It performs no dataset I/O.
Result<ProjectSnapshotV2> captureSnapshotV2(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    ManifestLimits limits);
// Explicit fingerprints are in catalog order and must identify each map.
Result<ProjectSnapshotV2> captureSnapshotV2(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    std::span<const DensityMapFingerprint> fingerprints, ManifestLimits limits);
Result<QByteArray> encodeManifestV2(const ProjectSnapshotV2 &snapshot, ManifestLimits limits);
Result<ProjectSnapshotV2> decodeManifestV2(const QByteArray &utf8, ManifestLimits limits);
Result<ProjectSnapshotV2> readManifestV2(QIODevice &device, ManifestLimits limits, QByteArray *digest = nullptr);
Result<VersionedProjectSnapshot> readVersionedManifest(QIODevice &device, ManifestLimits limits,
    QByteArray *digest);

} // namespace cadcontour::persistence

#pragma once

#include "project_open.h"
#include "density/density_tile_store.h"

namespace cadcontour::persistence {

// Expected binding, constructed by the manifest reader from a canonical root and slot.
struct DensityBinding {
    QString root;
    QString relativePath;
    std::uint32_t formatVersion;
    std::uint64_t tileSide;
    density::TileDimensions dimensions;
    DensityFileFingerprint fingerprint;
};

using DatasetAccess = CacheAccess;
struct DensityAvailability {
    DatasetAccess access = DatasetAccess::AvailableLimited;
    std::optional<DatasetFileIdentity> identity;
    std::optional<Error> pathError;
    std::optional<density::Error> readError;
    density::IoMetrics reads;
};
struct DensityReaderOpen {
    DensityAvailability availability;
    std::unique_ptr<density::TileReader> reader; // absent for a per-dataset failure
};

Result<DensityAvailability> probeDensity(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel = {});
// Revalidates the expected binding and keeps the validated file protected for all reads.
Result<DensityReaderOpen> openDensityReader(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel = {});

struct OpenV2Limits {
    ManifestLimits manifest;
    cache::ResourceLimits pointCache; // maxOpenFiles also bounds this preparation's overall file handles
    density::TileBudgets density;
    std::uint64_t maxBoundaryComparisons;
};
struct LoadedDensityMap {
    DensityMapId id;
    RasterGrid grid;
    DensityRoughState rough;
    DensityBinding binding;
    DensityAvailability availability;
};
struct LoadedProjectV2 {
    ProjectSnapshotV2 snapshot;
    QString manifestPath;
    QString root;
    QByteArray manifestDigest;
    ImportedDataset pointCache; // also the common build provenance of all loaded maps
    std::optional<DatasetFileIdentity> pointCacheIdentity;
    CacheAvailability pointCacheAvailability;
    std::vector<LoadedDensityMap> densityMaps;
    std::uint64_t boundaryComparisons = 0;
    std::uint32_t peakOpenFiles = 0;
};

struct DatasetLocationV2 {
    QString root;
    QString relativePath;
    bool operator==(const DatasetLocationV2 &) const = default;
};

// Probes physical locations for a codec-validated snapshot. Locations are in catalog
// order. Manifest slots and the active ID stay intact; manifest receipt fields are empty.
Result<LoadedProjectV2> prepareProjectV2(ProjectSnapshotV2 snapshot, const DatasetLocationV2 &pointCache,
    std::span<const DatasetLocationV2> densityMaps, OpenV2Limits limits, const density::Cancel &cancel = {});

// Worker-only read-only preparation. No live dataset files or index/codec buffers in the result.
Result<LoadedProjectV2> loadProjectV2(const QString &manifestPath, OpenV2Limits limits,
    const density::Cancel &cancel = {});

using VersionedLoadedProject = std::variant<LoadedProject, LoadedProjectV2>;
Result<VersionedLoadedProject> loadVersionedProject(const QString &manifestPath, OpenV2Limits limits,
    const density::Cancel &cancel = {});

} // namespace cadcontour::persistence

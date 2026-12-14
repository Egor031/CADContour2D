#pragma once

#include "cache/cache_reader.h"
#include "core/raster_grid.h"
#include "density_tile_store.h"

#include <array>

namespace cadcontour::density {

inline constexpr std::uint64_t constructionGroupSide = 512;

struct BuildLimits {
    // All byte limits are literal. Individual reader/writer reserves contribute
    // to the total while those components are live.
    std::uint64_t memoryBytes = 0;
    std::uint64_t readerBytes = 0;
    std::uint64_t writerIndexBytes = 0;
    std::uint64_t writerCodecBytes = 0;
    std::uint64_t scratchBytes = 0;
    std::uint64_t outputBytes = 0;
    // Logical bytes on each volume. Both limits apply to the sum of scratch
    // and D unless the files are known to be on different volumes.
    std::uint64_t scratchVolumeBytes = 0;
    std::uint64_t outputVolumeBytes = 0;
    std::uint64_t maxBoundaryComparisons = 0;
    std::uint32_t maxTemporaryFiles = 0;
    std::uint32_t maxOpenFiles = 0;
    // Positive and at most 65,536. Bounds the sorting and scratch I/O units.
    std::size_t chunkRecords = 0;
    bool operator==(const BuildLimits &) const = default;
};

struct BuildRequest {
    QString cachePath;
    cache::CacheMetadata expected;
    double cell;
    QString scratchDirectory;
    QString outputPath;
    BuildLimits limits;
};

enum class BuildPhase { Prepare, Scan, Replay, Finalize, Handoff };

struct BuildProgress {
    BuildPhase phase;
    std::uint64_t completed;
    // Zero denotes an unknown total.
    std::uint64_t total;
};

struct BuildCallbacks {
    std::function<void(const BuildProgress &)> progress;
    Cancel isCancelled;
    cache::CacheReader::OpenCheck checkSource = {};
};

struct BuildMetrics {
    cache::ReadStatistics open, scan;
    IoMetrics writer, readback;
    std::uint64_t pointPages = 0;
    std::uint64_t acceptedRecords = 0, replayedRecords = 0, storedCount = 0;
    std::uint64_t occupiedGroups = 0, visitedGroups = 0;
    std::uint64_t peakMemoryBytes = 0, peakScratchBytes = 0;
    std::uint64_t scratchReadBytes = 0, scratchWriteBytes = 0;
    std::uint64_t scratchReadCalls = 0, scratchWriteCalls = 0, scratchSeekCalls = 0;
    std::uint32_t peakTemporaryFiles = 0, peakOpenFiles = 0;
    std::array<std::uint64_t, 5> phaseNs{};
    std::uint64_t appendNs = 0; // includes encoding and writing
    std::uint64_t boundaryComparisons = 0;
    bool operator==(const BuildMetrics &) const = default;
};

enum class BuildErrorCode {
    InvalidInput, SnapshotMismatch, MissingCache, EmptyCache, Grid, Address,
    BudgetExceeded, CacheIo, ScratchIo, TileIo, ResourceExhausted, Cancelled, Cleanup, Conservation,
    VolumeIo
};
enum class BuildResource {
    Memory, ReaderMemory, WriterIndex, WriterCodec, BoundaryComparisons,
    ScratchBytes, OutputBytes, ScratchVolume, OutputVolume, TemporaryFiles, OpenFiles, FreeSpace
};

struct BuildVolumeError {
    QString directory;
    std::uint32_t systemCode; // Win32 free space query failure
};

struct BuildError {
    BuildErrorCode code;
    BuildPhase phase;
    QString detail;
    std::optional<BuildResource> resource;
    std::optional<cache::Error> cacheError;
    std::optional<RasterGridError> gridError;
    std::optional<Error> tileError;
    std::optional<cache::FileCleanupError> cleanup;
    std::optional<cache::FileCleanupError> secondaryCleanup;
    std::optional<BuildVolumeError> volumeError;
};

struct BuildProduct {
    cache::PublishedFile file;
    DensityFileFingerprint fingerprint;
    cache::CacheId cacheId;
    std::uint64_t pointCount;
    RasterGrid grid;
    BuildMetrics metrics;
};

using BuildResult = std::variant<BuildProduct, BuildError>;

// Synchronous worker entry point. Keep the immutable cache alive throughout.
// The request and its limits are captured and relative paths are resolved
// against the working directory before the first callback.
// Callbacks run synchronously, must not throw, and must not reenter this build.
// The output guard owns the new file until the owner calls releaseToOwner().
BuildResult buildDensityMap(const BuildRequest &request, const BuildCallbacks &callbacks = {});

} // namespace cadcontour::density

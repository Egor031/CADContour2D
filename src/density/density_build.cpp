#include "density_build_test_access.h"

#include "cache/windows_file_name.h"
#include "density_tile_format.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#define NOMINMAX
#include <Windows.h>
#include <winternl.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <memory_resource>
#include <string>
#include <utility>

// The desktop SDK declares IO_STATUS_BLOCK but omits this native volume query.
extern "C" NTSTATUS NTAPI NtQueryVolumeInformationFile(
    HANDLE, PIO_STATUS_BLOCK, void *, ULONG, ULONG);

namespace cadcontour::density {
namespace {

using Clock = std::chrono::steady_clock;
using Key = std::pair<std::uint64_t, std::uint64_t>;
namespace checked = cache::checked;
namespace binary = cache::binary;

constexpr auto groupSide = constructionGroupSide;
constexpr std::uint64_t groupBytes = groupSide * groupSide * sizeof(std::uint64_t);
constexpr std::uint64_t tileBytes = tileSide * tileSide * sizeof(std::uint64_t);
constexpr std::uint64_t noOffset = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t runHeaderBytes = 32;
constexpr std::size_t maxChunkRecords = 65536;
static_assert(groupSide % tileSide == 0);
static_assert(groupSide * groupSide <= std::numeric_limits<std::uint32_t>::max());

struct Event {
    Key key;
    std::uint32_t local;
};

struct Group {
    std::uint64_t last = noOffset;
    std::uint64_t records = 0;
};

constexpr bool addCount(std::uint64_t &count, std::uint64_t amount)
{
    if (amount > std::numeric_limits<std::uint64_t>::max() - count) return false;
    count += amount;
    return true;
}

static_assert([] {
    constexpr auto maxCount = std::numeric_limits<std::uint64_t>::max();
    auto count = maxCount - 1;
    return addCount(count, 1) && count == maxCount && !addCount(count, 1) && count == maxCount;
}());

bool sameMetadata(const cache::CacheMetadata &a, const cache::CacheMetadata &b)
{
    auto bits = [](double x) { return std::bit_cast<std::uint64_t>(x); };
    return a.id == b.id && a.pointCount == b.pointCount && a.hasNonZeroZ == b.hasNonZeroZ
        && bits(a.bounds.minX) == bits(b.bounds.minX) && bits(a.bounds.minY) == bits(b.bounds.minY)
        && bits(a.bounds.maxX) == bits(b.bounds.maxX) && bits(a.bounds.maxY) == bits(b.bounds.maxY);
}

bool missing(const QString &path)
{
    std::error_code error;
    const auto status = std::filesystem::status(std::filesystem::path(path.toStdWString()), error);
    return status.type() == std::filesystem::file_type::not_found
        || error == std::errc::no_such_file_or_directory;
}

std::optional<std::uint64_t> volumeSerial(HANDLE handle)
{
    FILE_ID_INFO info{};
    if (!handle || !GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info))
        || !info.VolumeSerialNumber)
        return std::nullopt;
    return info.VolumeSerialNumber;
}

bool chargeTogether(std::optional<std::uint64_t> scratch, std::optional<std::uint64_t> output)
{
    return !scratch || !output || *scratch == *output;
}

// FileFsFullSizeInformation reports free allocation units for the caller's quota.
constexpr ULONG fullSizeInformation = 7;
struct VolumeFullSize {
    LARGE_INTEGER totalUnits, callerAvailableUnits, actualAvailableUnits;
    ULONG sectorsPerUnit, bytesPerSector;
};
static_assert(sizeof(VolumeFullSize) == 32);

QString existingDirectory(const QString &path)
{
    const QFileInfo info(path);
    return info.isDir() ? info.canonicalFilePath() : QString{};
}

std::uint64_t elapsed(Clock::time_point since)
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - since).count());
}

class Builder {
public:
    Builder(const BuildRequest &request, const BuildCallbacks &callbacks, const ScratchIoHook *hook)
        : request_(request), callbacks_(callbacks), scratchHook_(hook) {}

    BuildResult run();

private:
    // The map's actual allocation request (including the MSVC sentinel) is
    // admitted before allocation. Reserve changes for the other phase buffers.
    class GroupMemory final : public std::pmr::memory_resource {
    public:
        explicit GroupMemory(Builder &owner) : owner_(owner) {}
    private:
        void *do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            owner_.reserve(bytes);
            try {
                return std::pmr::new_delete_resource()->allocate(bytes, alignment);
            } catch (...) {
                owner_.release(bytes);
                throw;
            }
        }
        void do_deallocate(void *ptr, std::size_t bytes, std::size_t alignment) override
        {
            std::pmr::new_delete_resource()->deallocate(ptr, bytes, alignment);
            owner_.release(bytes);
        }
        bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
        {
            return this == &other;
        }
        Builder &owner_;
    };

    BuildError error(BuildErrorCode code, QString detail) const;
    [[noreturn]] void budget(BuildResource resource, QString detail) const;
    [[noreturn]] void address() const;
    [[noreturn]] void malformed(std::uint64_t offset) const;
    [[noreturn]] void cacheFailure(const cache::Error &cause, BuildErrorCode code) const;
    [[noreturn]] void tileFailure(const Error &cause) const;
    [[noreturn]] void volumeFailure(const QString &directory, DWORD systemCode) const;
    std::uint64_t directoryAvailableBytes(const QString &directory) const;
    std::uint64_t availableBytes(HANDLE handle, const QString &directory) const;
    std::optional<std::uint64_t> preflightOutputVolume() const;
    void reserve(std::uint64_t bytes);
    void release(std::uint64_t bytes) { liveMemory_ -= bytes; }
    void admitFiles(std::uint32_t files, std::uint32_t handles, bool record);
    void checkpoint() const;
    void progress(std::uint64_t completed, std::uint64_t total) const;
    void phase(BuildPhase next, std::uint64_t total = 0);

    void prepare();
    void scan();
    void flushChunk();
    void spoolWrite(cache::Bytes bytes);
    void spoolRead(std::uint64_t offset, cache::MutableBytes bytes);
    void replay();
    void replayGroup(const Key &key, const Group &group);
    void writeTiles(const Key &key, std::span<const std::uint64_t> counts,
                    std::uint64_t width, std::uint64_t height);
    std::optional<cache::FileCleanupError> discardScratch();
    void cleanup(BuildError &primary);
    void checkScratchBytes(std::uint64_t bytes) const;
    void constrainOutput(std::uint64_t bytes, BuildResource resource);
    void checkVolumes(std::uint64_t scratch, std::uint64_t output, bool shared) const;

    BuildRequest request_;
    const BuildLimits &limits_ = request_.limits;
    const BuildCallbacks &callbacks_;
    const ScratchIoHook *scratchHook_;
    BuildPhase phase_ = BuildPhase::Prepare;
    Clock::time_point started_;
    BuildMetrics metrics_;
    std::uint64_t liveMemory_ = 0;
    GroupMemory groupMemory_{*this};
    // Delay even the allocation of the map sentinel until after preflight.
    std::optional<std::pmr::map<Key, Group>> groups_;
    std::unique_ptr<cache::CacheReader> reader_;
    std::optional<RasterGrid> grid_;
    std::unique_ptr<cache::OwnedTemporaryFile> scratch_;
    std::unique_ptr<cache::StagedFile> staging_;
    std::unique_ptr<TileWriter> writer_;
    std::optional<cache::PublishedFile> published_;
    QString scratchDirectory_, outputDirectory_;
    bool sharedScratchBudget_ = true;
    std::uint64_t availableScratch_ = 0;
    std::uint64_t scratchEnd_ = 0, outputLimit_ = 0;
    BuildResource outputConstraint_ = BuildResource::OutputBytes;
    std::size_t used_ = 0;
    std::unique_ptr<Event[]> events_;
    std::unique_ptr<std::byte[]> transfer_;
    std::unique_ptr<std::uint64_t[]> counts_, tile_;
};

BuildError Builder::error(BuildErrorCode code, QString detail) const
{
    return {code, phase_, std::move(detail), {}, {}, {}, {}, {}, {}, {}};
}

void Builder::budget(BuildResource resource, QString detail) const
{
    auto result = error(BuildErrorCode::BudgetExceeded, std::move(detail));
    result.resource = resource;
    throw result;
}

void Builder::address() const
{
    throw error(BuildErrorCode::Address, QStringLiteral("Density construction address or count exceeds its range"));
}

void Builder::malformed(std::uint64_t offset) const
{
    cacheFailure(cache::makeError(cache::ErrorCode::CorruptCache, cache::Phase::FileIO,
                                 cache::Operation::Decode, QStringLiteral("Invalid density scratch run"), offset),
                 BuildErrorCode::ScratchIo);
}

void Builder::cacheFailure(const cache::Error &cause, BuildErrorCode code) const
{
    auto result = error(code, cause.detail);
    result.cacheError = cause;
    throw result;
}

void Builder::tileFailure(const Error &cause) const
{
    auto code = BuildErrorCode::TileIo;
    std::optional<BuildResource> resource;
    switch (cause.code) {
    case ErrorCode::Cancelled: code = BuildErrorCode::Cancelled; break;
    case ErrorCode::ResourceExhausted: code = BuildErrorCode::ResourceExhausted; break;
    case ErrorCode::BudgetExceeded:
        code = BuildErrorCode::BudgetExceeded;
        if (cause.budget == TileBudgetResource::File) resource = outputConstraint_;
        if (cause.budget == TileBudgetResource::Index) resource = BuildResource::WriterIndex;
        if (cause.budget == TileBudgetResource::Codec) resource = BuildResource::WriterCodec;
        break;
    default: break;
    }
    auto result = error(code, cause.detail);
    result.resource = resource;
    result.tileError = cause;
    result.cleanup = cause.cleanup;
    throw result;
}

void Builder::volumeFailure(const QString &directory, DWORD systemCode) const
{
    auto result = error(BuildErrorCode::VolumeIo, QStringLiteral("Cannot query density build free space"));
    result.volumeError = BuildVolumeError{directory, systemCode};
    throw result;
}

std::uint64_t Builder::directoryAvailableBytes(const QString &directory) const
{
    auto native = cache::file::nativeWindowsPath(directory);
    // GetDiskFreeSpaceExW requires a trailing separator for UNC paths.
    if (!native.ends_with(L'\\')) native.push_back(L'\\');
    ULARGE_INTEGER available{};
    if (GetDiskFreeSpaceExW(native.c_str(), &available, nullptr, nullptr)) return available.QuadPart;
    volumeFailure(directory, GetLastError());
}

std::uint64_t Builder::availableBytes(HANDLE handle, const QString &directory) const
{
    if (!handle) volumeFailure(directory, ERROR_INVALID_HANDLE);
    IO_STATUS_BLOCK io{};
    VolumeFullSize space{};
    const auto status = NtQueryVolumeInformationFile(handle, &io, &space, sizeof(space), fullSizeInformation);
    if (status < 0) volumeFailure(directory, RtlNtStatusToDosError(status));
    if (io.Information != sizeof(space) || space.callerAvailableUnits.QuadPart < 0
        || !space.sectorsPerUnit || !space.bytesPerSector)
        volumeFailure(directory, ERROR_INVALID_DATA);
    const auto unitBytes = static_cast<std::uint64_t>(space.sectorsPerUnit) * space.bytesPerSector;
    const auto available = checked::multiply(unitBytes, static_cast<std::uint64_t>(space.callerAvailableUnits.QuadPart));
    if (!available) address();
    return *available;
}

std::optional<std::uint64_t> Builder::preflightOutputVolume() const
{
    const auto path = cache::file::nativeWindowsPath(outputDirectory_);
    const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) volumeFailure(outputDirectory_, GetLastError());
    const auto close = qScopeGuard([&] { CloseHandle(handle); });
    if (availableBytes(handle, outputDirectory_) < detail::headerBytes)
        budget(BuildResource::FreeSpace, QStringLiteral("Insufficient reported free space for density output"));
    return volumeSerial(handle);
}

void Builder::reserve(std::uint64_t bytes)
{
    if (bytes > limits_.memoryBytes - liveMemory_)
        budget(BuildResource::Memory, QStringLiteral("Density build working memory exceeds budget"));
    liveMemory_ += bytes;
    metrics_.peakMemoryBytes = std::max(metrics_.peakMemoryBytes, liveMemory_);
}

void Builder::admitFiles(std::uint32_t files, std::uint32_t handles, bool record)
{
    if (files > limits_.maxTemporaryFiles)
        budget(BuildResource::TemporaryFiles, QStringLiteral("Density temporary file count exceeds budget"));
    if (handles > limits_.maxOpenFiles)
        budget(BuildResource::OpenFiles, QStringLiteral("Density open file count exceeds budget"));
    if (record) {
        metrics_.peakTemporaryFiles = std::max(metrics_.peakTemporaryFiles, files);
        metrics_.peakOpenFiles = std::max(metrics_.peakOpenFiles, handles);
    }
}

void Builder::checkpoint() const
{
    if (callbacks_.isCancelled && callbacks_.isCancelled())
        throw error(BuildErrorCode::Cancelled, QStringLiteral("Density build cancelled"));
}

void Builder::progress(std::uint64_t completed, std::uint64_t total) const
{
    if (callbacks_.progress)
        callbacks_.progress({phase_, completed, total});
    checkpoint();
}

void Builder::phase(BuildPhase next, std::uint64_t total)
{
    metrics_.phaseNs[static_cast<std::size_t>(phase_)] = elapsed(started_);
    phase_ = next;
    started_ = Clock::now();
    progress(0, total);
}

void Builder::checkScratchBytes(std::uint64_t bytes) const
{
    if (bytes > limits_.scratchBytes)
        budget(BuildResource::ScratchBytes, QStringLiteral("Density scratch bytes exceed budget"));
    checkVolumes(bytes, detail::headerBytes, sharedScratchBudget_);
    const auto staged = sharedScratchBudget_ ? detail::headerBytes : 0;
    if (availableScratch_ < staged || bytes > availableScratch_ - staged)
        budget(BuildResource::FreeSpace, QStringLiteral("Insufficient reported free space for density scratch"));
}

void Builder::checkVolumes(std::uint64_t scratch, std::uint64_t output, bool shared) const
{
    if (shared) {
        const auto total = checked::add(scratch, output);
        if (!total) address();
        scratch = output = *total;
    }
    if (scratch > limits_.scratchVolumeBytes)
        budget(BuildResource::ScratchVolume, QStringLiteral("Density scratch volume bytes exceed budget"));
    if (output > limits_.outputVolumeBytes)
        budget(BuildResource::OutputVolume, QStringLiteral("Density output volume bytes exceed budget"));
}

void Builder::constrainOutput(std::uint64_t bytes, BuildResource resource)
{
    if (bytes < outputLimit_) {
        outputLimit_ = bytes;
        outputConstraint_ = resource;
    }
}

void Builder::prepare()
{
    const auto outputName = QFileInfo(request_.outputPath).fileName();
    const auto outputHasNull = request_.outputPath.contains(u'\0');
    // Resolve the copied paths before either callback can change the working directory.
    for (auto *path : {&request_.cachePath, &request_.scratchDirectory, &request_.outputPath}) {
        if (!path->isEmpty()) *path = QFileInfo(*path).absoluteFilePath();
    }
    checkpoint();
    progress(0, 0);
    if (request_.cachePath.isEmpty() || request_.scratchDirectory.isEmpty() || request_.outputPath.isEmpty()
        || !std::isfinite(request_.cell) || request_.cell <= 0
        || !limits_.chunkRecords || limits_.chunkRecords > maxChunkRecords)
        throw error(BuildErrorCode::InvalidInput, QStringLiteral("Invalid density build paths, cell or chunk size"));

    const auto inputPathUnits = checked::add(request_.cachePath.size(), request_.scratchDirectory.size());
    const auto pathUnits = inputPathUnits ? checked::add(*inputPathUnits, request_.outputPath.size()) : std::nullopt;
    const auto pathBytes = pathUnits ? checked::multiply(*pathUnits, 32) : std::nullopt;
    const auto fixed = pathBytes ? checked::add(65536, *pathBytes) : std::nullopt;
    if (!fixed) address();
    reserve(*fixed);
    if (outputHasNull)
        throw error(BuildErrorCode::InvalidInput, QStringLiteral("Density output path contains a null character"));
    const QFileInfo destination(request_.outputPath);
    if (const auto detail = cache::file::windowsFileNameError(outputName); !detail.isEmpty())
        throw error(BuildErrorCode::InvalidInput, QStringLiteral("Invalid density output filename: ") + detail);

    admitFiles(0, 1, false);
    if (!limits_.readerBytes)
        budget(BuildResource::ReaderMemory, QStringLiteral("No cache reader memory budget"));
    reserve(limits_.readerBytes);
    auto opened = cache::CacheReader::open(request_.cachePath, {limits_.readerBytes, 0, 1},
        [](void *context) noexcept {
            const auto &self = *static_cast<const Builder *>(context);
            return self.callbacks_.isCancelled && self.callbacks_.isCancelled();
        }, this, callbacks_.checkSource);
    if (!opened) {
        const auto &cause = opened.error();
        if (cause.code == cache::ErrorCode::ResourceExhausted && cause.operation == cache::Operation::Open) {
            auto result = error(BuildErrorCode::BudgetExceeded, cause.detail);
            result.resource = BuildResource::ReaderMemory;
            result.cacheError = cause;
            throw result;
        }
        if (cause.code == cache::ErrorCode::Cancelled) cacheFailure(cause, BuildErrorCode::Cancelled);
        if (cause.code == cache::ErrorCode::SourceChanged) cacheFailure(cause, BuildErrorCode::SnapshotMismatch);
        if (cause.code == cache::ErrorCode::ResourceExhausted) cacheFailure(cause, BuildErrorCode::ResourceExhausted);
        if (cause.code == cache::ErrorCode::OpenFailed && missing(request_.cachePath))
            cacheFailure(cause, BuildErrorCode::MissingCache);
        cacheFailure(cause, BuildErrorCode::CacheIo);
    }
    reader_ = std::move(opened.value());
    admitFiles(0, 1, true);
    metrics_.open = reader_->statistics();
    metrics_.pointPages = reader_->layout().pointPages;
    if (!sameMetadata(request_.expected, reader_->metadata()))
        throw error(BuildErrorCode::SnapshotMismatch, QStringLiteral("Point Cache differs from the build snapshot"));
    if (!reader_->metadata().pointCount)
        throw error(BuildErrorCode::EmptyCache, QStringLiteral("Density build requires at least one measurement"));

    const auto bounds = reader_->metadata().bounds;
    auto raster = RasterGrid::create({bounds.minX, bounds.minY}, {bounds.maxX, bounds.maxY}, request_.cell,
                                    {limits_.maxBoundaryComparisons, callbacks_.isCancelled}, &metrics_.boundaryComparisons);
    if (auto *failure = std::get_if<RasterGridError>(&raster)) {
        auto result = error(BuildErrorCode::Grid, QStringLiteral("Cannot construct the density raster grid"));
        result.gridError = *failure;
        if (failure->code == RasterGridErrorCode::Cancelled) result.code = BuildErrorCode::Cancelled;
        if (failure->code == RasterGridErrorCode::ValidationBudgetExceeded) {
            result.code = BuildErrorCode::BudgetExceeded;
            result.resource = BuildResource::BoundaryComparisons;
            result.detail = QStringLiteral("Density RasterGrid boundary-comparison budget exhausted");
        }
        throw result;
    }
    grid_ = std::get<RasterGrid>(raster);

    scratchDirectory_ = existingDirectory(request_.scratchDirectory);
    outputDirectory_ = existingDirectory(destination.absolutePath());
    if (scratchDirectory_.isEmpty() || outputDirectory_.isEmpty() || destination.exists())
        throw error(BuildErrorCode::InvalidInput, QStringLiteral("Density build needs existing directories and a new output file"));
    if (limits_.outputBytes < detail::headerBytes)
        budget(BuildResource::OutputBytes, QStringLiteral("Density output budget cannot hold its envelope"));
    const auto raw = checked::multiply(reader_->metadata().pointCount, sizeof(std::uint32_t));
    if (!raw || !checked::fileOffset(*raw)) address();
    if (*raw > limits_.scratchBytes)
        budget(BuildResource::ScratchBytes, QStringLiteral("Density scratch bytes exceed budget"));

    const auto transferBytes = runHeaderBytes + limits_.chunkRecords * sizeof(std::uint32_t);
    const auto eventsBytes = limits_.chunkRecords * sizeof(Event);
    const auto replayBytes = checked::add(groupBytes + tileBytes + transferBytes, limits_.writerIndexBytes);
    const auto replayReserve = replayBytes ? checked::add(*replayBytes, limits_.writerCodecBytes) : std::nullopt;
    if (!replayReserve) address();
    if (*replayReserve > limits_.memoryBytes - *fixed)
        budget(BuildResource::Memory, QStringLiteral("Density replay buffers and writer reserves exceed working memory budget"));
    // Replay needs both the scratch file and a staging file for D.
    admitFiles(2, 2, false);
    reserve(transferBytes + eventsBytes);
    groups_.emplace(&groupMemory_);
    checkpoint();
    // Close the directory probe before opening scratch alongside the cache.
    const auto outputVolume = preflightOutputVolume();
    auto scratch = cache::OwnedTemporaryFile::create(scratchDirectory_, QStringLiteral(".density-spool-"));
    if (!scratch) cacheFailure(scratch.error(), BuildErrorCode::ScratchIo);
    scratch_ = std::move(scratch.value());
    admitFiles(1, 2, true);
    const auto scratchHandle = cache::file::nativeHandle(*scratch_);
    sharedScratchBudget_ = chargeTogether(volumeSerial(scratchHandle), outputVolume);
    availableScratch_ = availableBytes(scratchHandle, scratchDirectory_);
    checkScratchBytes(*raw);
    events_ = std::make_unique_for_overwrite<Event[]>(limits_.chunkRecords);
    transfer_ = std::make_unique_for_overwrite<std::byte[]>(transferBytes);
}

void Builder::spoolWrite(cache::Bytes bytes)
{
    if (scratchHook_) {
        if (auto status = (*scratchHook_)(cache::Operation::Write, scratch_->fileName()); !status)
            cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    }
    if (auto status = cache::file::writeExact(*scratch_, bytes); !status)
        cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    metrics_.scratchWriteBytes += bytes.size();
    ++metrics_.scratchWriteCalls;
}

void Builder::spoolRead(std::uint64_t offset, cache::MutableBytes bytes)
{
    checkpoint();
    if (scratchHook_) {
        if (auto status = (*scratchHook_)(cache::Operation::Read, scratch_->fileName()); !status)
            cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    }
    if (auto status = cache::file::seek(*scratch_, offset); !status)
        cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    ++metrics_.scratchSeekCalls;
    if (auto status = cache::file::readExact(*scratch_, bytes); !status)
        cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    metrics_.scratchReadBytes += bytes.size();
    ++metrics_.scratchReadCalls;
}

void Builder::flushChunk()
{
    checkpoint();
    const auto end = events_.get() + used_;
    std::sort(events_.get(), end, [](const Event &a, const Event &b) { return a.key < b.key; });
    for (auto *first = events_.get(); first != end;) {
        checkpoint();
        auto *last = std::find_if(first + 1, end, [first](const Event &event) { return event.key != first->key; });
        const auto count = static_cast<std::size_t>(last - first);
        const auto length = runHeaderBytes + count * sizeof(std::uint32_t);
        const auto next = checked::add(scratchEnd_, length);
        if (!next || !checked::fileOffset(*next)) address();
        checkScratchBytes(*next);

        auto &group = groups_->try_emplace(first->key).first->second;
        const auto records = checked::add(group.records, count);
        if (!records || *records > request_.expected.pointCount) address();
        const cache::MutableBytes bytes{transfer_.get(), length};
        binary::putU64(bytes, 0, group.last);
        binary::putU64(bytes, 8, count);
        binary::putU64(bytes, 16, first->key.first);
        binary::putU64(bytes, 24, first->key.second);
        for (std::size_t i = 0; i < count; ++i)
            binary::putU32(bytes, runHeaderBytes + i * sizeof(std::uint32_t), first[i].local);
        checkpoint();
        spoolWrite(bytes);
        group = {scratchEnd_, *records};
        scratchEnd_ = *next;
        metrics_.peakScratchBytes = scratchEnd_;
        first = last;
    }
    used_ = 0;
}

void Builder::scan()
{
    phase(BuildPhase::Scan, request_.expected.pointCount);
    std::optional<BuildError> rejected;
    const auto accept = [&](std::span<const cache::PointRecord> batch) -> cache::Status {
        try {
            checkpoint();
            const auto accepted = checked::add(metrics_.acceptedRecords, batch.size());
            if (!accepted || *accepted > request_.expected.pointCount) address();
            for (const auto &record : batch) {
                const auto cell = grid_->cellIndex(record.point);
                const auto *index = std::get_if<RasterCellIndex>(&cell);
                if (!index) {
                    auto result = error(BuildErrorCode::Grid, QStringLiteral("Cached measurement has no raster cell"));
                    result.gridError = std::get<RasterGridError>(cell);
                    throw result;
                }
                const auto local = (index->y % groupSide) * groupSide + index->x % groupSide;
                events_[used_++] = {{index->x / groupSide, index->y / groupSide}, static_cast<std::uint32_t>(local)};
                if (used_ == limits_.chunkRecords) flushChunk();
            }
            metrics_.acceptedRecords = *accepted;
            progress(*accepted, request_.expected.pointCount);
            return cache::success();
        } catch (BuildError &failure) {
            rejected = std::move(failure);
        } catch (const std::bad_alloc &) {
            rejected = error(BuildErrorCode::ResourceExhausted, QStringLiteral("Cannot allocate density grouping resources"));
        }
        return cache::makeError(cache::ErrorCode::ConsumerFailed, cache::Phase::CacheRead,
                                cache::Operation::Consume, QStringLiteral("Density grouping stopped"));
    };
    auto scanned = reader_->scanAll(accept, [](void *context) noexcept {
        const auto &self = *static_cast<const Builder *>(context);
        return self.callbacks_.isCancelled && self.callbacks_.isCancelled();
    }, this);
    if (rejected) throw std::move(*rejected);
    if (!scanned) {
        const auto &cause = scanned.error();
        if (cause.code == cache::ErrorCode::Cancelled) cacheFailure(cause, BuildErrorCode::Cancelled);
        if (cause.code == cache::ErrorCode::ResourceExhausted) cacheFailure(cause, BuildErrorCode::ResourceExhausted);
        cacheFailure(cause, BuildErrorCode::CacheIo);
    }
    metrics_.scan = scanned.value();
    if (used_) flushChunk();
    metrics_.occupiedGroups = groups_->size();
    reader_.reset();
    release(limits_.readerBytes);
    events_.reset();
    release(limits_.chunkRecords * sizeof(Event));
    checkpoint();
    if (auto status = cache::file::flush(*scratch_); !status)
        cacheFailure(status.error(), BuildErrorCode::ScratchIo);
    const auto size = cache::file::size(*scratch_);
    if (!size) cacheFailure(size.error(), BuildErrorCode::ScratchIo);
    if (size.value() != scratchEnd_) malformed(scratchEnd_);
}

void Builder::writeTiles(const Key &key, std::span<const std::uint64_t> counts,
                         std::uint64_t width, std::uint64_t height)
{
    // At most (groupSide / tileSide)^2 tiles. Edge tiles must be tightly packed
    // using the true shape, while group-local indices use the nominal stride.
    const auto tileX = key.first * (groupSide / tileSide);
    const auto tileY = key.second * (groupSide / tileSide);
    for (std::uint64_t y = 0; y < height; y += tileSide) {
        for (std::uint64_t x = 0; x < width; x += tileSide) {
            checkpoint();
            const auto w = std::min(tileSide, width - x);
            const auto h = std::min(tileSide, height - y);
            const auto size = w * h;
            std::uint64_t sum = 0;
            for (std::uint64_t row = 0; row < h; ++row) {
                const auto source = counts.subspan(static_cast<std::size_t>((y + row) * width + x),
                                                   static_cast<std::size_t>(w));
                std::copy(source.begin(), source.end(), tile_.get() + row * w);
                for (auto count : source) {
                    if (!addCount(sum, count)) address();
                }
            }
            if (!sum) continue;
            const auto stored = checked::add(metrics_.storedCount, sum);
            if (!stored || *stored > request_.expected.pointCount) address();
            const TileKey tile{tileX + x / tileSide, tileY + y / tileSide};
            const auto start = Clock::now();
            if (auto failure = writer_->append(tile, {tile_.get(), static_cast<std::size_t>(size)},
                                               callbacks_.isCancelled))
                tileFailure(*failure);
            metrics_.appendNs += elapsed(start);
            metrics_.storedCount = *stored;
        }
    }
}

void Builder::replayGroup(const Key &key, const Group &group)
{
    const auto x = checked::multiply(key.first, groupSide);
    const auto y = checked::multiply(key.second, groupSide);
    if (!x || !y || *x >= grid_->width() || *y >= grid_->height()) address();
    const auto width = std::min(groupSide, grid_->width() - *x);
    const auto height = std::min(groupSide, grid_->height() - *y);
    const auto size = static_cast<std::size_t>(width * height);
    std::span<std::uint64_t> counts{counts_.get(), size};
    std::fill(counts.begin(), counts.end(), 0);

    auto offset = group.last;
    auto remaining = group.records;
    auto end = scratchEnd_;
    while (offset != noOffset) {
        if (!checked::range(offset, runHeaderBytes, end)) malformed(offset);
        const cache::MutableBytes header{transfer_.get(), runHeaderBytes};
        spoolRead(offset, header);
        const auto prior = *binary::getU64(header, 0);
        const auto count = *binary::getU64(header, 8);
        if (!count || count > limits_.chunkRecords || count > remaining
            || *binary::getU64(header, 16) != key.first || *binary::getU64(header, 24) != key.second)
            malformed(offset);
        const auto payload = static_cast<std::size_t>(count) * sizeof(std::uint32_t);
        if (!checked::range(offset + runHeaderBytes, payload, end)
            || (prior != noOffset && prior >= offset))
            malformed(offset);
        const cache::MutableBytes bytes{transfer_.get(), payload};
        spoolRead(offset + runHeaderBytes, bytes);
        for (std::size_t i = 0; i < count; ++i) {
            const auto local = *binary::getU32(bytes, i * sizeof(std::uint32_t));
            const auto col = local % groupSide, row = local / groupSide;
            if (col >= width || row >= height) malformed(offset);
            auto &cell = counts[static_cast<std::size_t>(row * width + col)];
            if (!addCount(cell, 1)) address();
        }
        remaining -= count;
        end = offset;
        offset = prior;
    }
    if (remaining || !group.records) malformed(group.last);
    const auto replayed = checked::add(metrics_.replayedRecords, group.records);
    if (!replayed || *replayed > request_.expected.pointCount) address();
    writeTiles(key, counts, width, height);
    metrics_.replayedRecords = *replayed;
}

void Builder::replay()
{
    phase(BuildPhase::Replay, metrics_.occupiedGroups);
    reserve(groupBytes + tileBytes);
    reserve(limits_.writerIndexBytes);
    reserve(limits_.writerCodecBytes);
    const auto path = QDir(outputDirectory_).filePath(QFileInfo(request_.outputPath).fileName());
    checkpoint();
    auto opened = cache::StagedFile::createProtected(path);
    if (!opened) {
        // Preserve the native volume diagnostic when the directory became unavailable.
        if (opened.error().code != cache::ErrorCode::ResourceExhausted)
            directoryAvailableBytes(outputDirectory_);
        tileFailure(detail::fromIo(opened.error(), Phase::Create));
    }
    staging_ = std::move(opened.value());
    admitFiles(2, 2, true);
    const auto stageHandle = staging_->nativeHandle();
    const auto shared = chargeTogether(volumeSerial(cache::file::nativeHandle(*scratch_)), volumeSerial(stageHandle));
    checkVolumes(scratchEnd_, detail::headerBytes, shared);
    const auto available = availableBytes(stageHandle, outputDirectory_);
    outputLimit_ = limits_.outputBytes;
    if (shared)
        constrainOutput(limits_.scratchVolumeBytes - scratchEnd_, BuildResource::ScratchVolume);
    constrainOutput(limits_.outputVolumeBytes - (shared ? scratchEnd_ : 0), BuildResource::OutputVolume);
    constrainOutput(available, BuildResource::FreeSpace);
    if (outputLimit_ < detail::headerBytes)
        budget(outputConstraint_, QStringLiteral("Remaining density output space cannot hold its envelope"));
    outputLimit_ = std::min(outputLimit_, static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()));

    counts_ = std::make_unique_for_overwrite<std::uint64_t[]>(groupBytes / sizeof(std::uint64_t));
    tile_ = std::make_unique_for_overwrite<std::uint64_t[]>(tileBytes / sizeof(std::uint64_t));
    auto created = TileWriter::createFromStaging(std::move(staging_), {grid_->width(), grid_->height()},
                                                {limits_.writerIndexBytes, limits_.writerCodecBytes, outputLimit_});
    if (auto *failure = std::get_if<Error>(&created)) tileFailure(*failure);
    writer_ = std::move(std::get<std::unique_ptr<TileWriter>>(created));
    for (const auto &[key, group] : *groups_) {
        replayGroup(key, group);
        progress(++metrics_.visitedGroups, metrics_.occupiedGroups);
    }
    const auto expected = request_.expected.pointCount;
    if (metrics_.scan.returnedRecords != expected || metrics_.acceptedRecords != expected
        || metrics_.replayedRecords != expected || metrics_.storedCount != expected
        || metrics_.visitedGroups != metrics_.occupiedGroups)
        throw error(BuildErrorCode::Conservation, QStringLiteral("Density counts do not account for all measurements"));

    groups_.reset();
    counts_.reset();
    tile_.reset();
    transfer_.reset();
    release(groupBytes + tileBytes + runHeaderBytes + limits_.chunkRecords * sizeof(std::uint32_t));
}

std::optional<cache::FileCleanupError> Builder::discardScratch()
{
    if (!scratch_) return {};
    auto scratch = std::move(scratch_);
    std::optional<cache::FileCleanupError> failure;
    if (scratchHook_) {
        const auto path = scratch->fileName();
        if (auto status = (*scratchHook_)(cache::Operation::Remove, path); !status)
            failure = cache::FileCleanupError{path, status.error()};
    }
    if (!failure) return scratch->discard();
    scratch->release();
    return failure;
}

void Builder::cleanup(BuildError &primary)
{
    const auto record = [&](std::optional<cache::FileCleanupError> failure) {
        if (!failure) return;
        auto &slot = primary.cleanup ? primary.secondaryCleanup : primary.cleanup;
        slot = std::move(failure);
    };
    reader_.reset();
    if (staging_) {
        record(staging_->discard());
        staging_.reset();
    }
    if (writer_) {
        record(writer_->discard());
        writer_.reset();
    }
    if (published_) {
        record(published_->discard());
        published_.reset();
    }
    record(discardScratch());
}

BuildResult Builder::run()
{
    started_ = Clock::now();
    std::optional<BuildError> failed;
    try {
        prepare();
        scan();
        replay();
        phase(BuildPhase::Finalize, 1);
        // The publication guard briefly overlaps with the staging handle.
        // Replay has consumed scratch, so free its handle before sealing D.
        if (auto failure = discardScratch()) {
            auto result = error(BuildErrorCode::Cleanup, failure->error.detail);
            result.cleanup = std::move(failure);
            throw result;
        }
        auto finished = writer_->finish(callbacks_.isCancelled);
        if (auto *failure = std::get_if<Error>(&finished)) tileFailure(*failure);
        published_.emplace(std::move(std::get<cache::PublishedFile>(finished)));
        const auto fingerprint = writer_->fingerprint();
        if (!fingerprint)
            tileFailure({ErrorCode::Corrupt, Phase::Publish, QStringLiteral("Published density has no validated fingerprint")});
        metrics_.writer = writer_->metrics();
        metrics_.readback = writer_->readbackMetrics();
        writer_.reset();
        checkpoint();
        phase(BuildPhase::Handoff, 1);
        progress(1, 1);
        if (auto status = published_->verifyAndProtectPath(); !status)
            tileFailure(detail::fromIo(status.error(), Phase::Publish));
        metrics_.phaseNs[static_cast<std::size_t>(phase_)] = elapsed(started_);
        return BuildProduct{std::move(*published_), *fingerprint, request_.expected.id,
                            request_.expected.pointCount, *grid_, metrics_};
    } catch (BuildError &failure) {
        failed = std::move(failure);
    } catch (const std::bad_alloc &) {
        failed = error(BuildErrorCode::ResourceExhausted, QStringLiteral("Cannot allocate density build resources"));
    }
    cleanup(*failed);
    return std::move(*failed);
}

} // namespace

BuildResult buildDensityMap(const BuildRequest &request, const BuildCallbacks &callbacks)
{
    return Builder(request, callbacks, nullptr).run();
}

BuildResult buildDensityMapForTest(const BuildRequest &request, const BuildCallbacks &callbacks,
                                  const ScratchIoHook &scratchHook)
{
    return Builder(request, callbacks, &scratchHook).run();
}

} // namespace cadcontour::density

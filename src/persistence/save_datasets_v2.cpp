#include "save_datasets_v2.h"

#include "project_open_details.h"
#include "cache/windows_file_name.h"

#include <QCryptographicHash>
#include <QFileInfo>
#include <QScopeGuard>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <exception>

namespace cadcontour::persistence::detail {
namespace {

namespace checked = cache::checked;

struct Probe {
    DatasetAttempt dataset;
    std::optional<cache::FileLayout> cacheLayout;
    QString path;
};

struct Digest {
    QByteArray bytes;
    bool badCachePage = false;
};

SaveError error(SaveErrorCode code, SavePhase phase, const QString &detail, std::uint32_t native = 0)
{
    SaveError result{code, phase, native};
    const auto text = detail.left(191).toUtf8();
    const auto length = std::min(result.detail.size() - 1, static_cast<std::size_t>(text.size()));
    std::copy_n(text.constData(), length, result.detail.begin());
    return result;
}

[[noreturn]] void resource(SavePhase phase, const QString &detail)
{
    throw error(SaveErrorCode::ResourceUnavailable, phase, detail);
}

void add(std::uint64_t &destination, std::uint64_t value, SavePhase phase)
{
    const auto total = checked::add(destination, value);
    if (!total) resource(phase, QStringLiteral("Dataset I/O counter exceeds its range"));
    destination = *total;
}

bool cancelled(const DatasetTransferContext &ctx)
{
    return ctx.callbacks.cancelled && ctx.callbacks.cancelled();
}

void step(DatasetTransferContext &ctx, SavePhase phase)
{
    if (ctx.step) ctx.step(phase);
    if (cancelled(ctx))
        throw error(SaveErrorCode::Cancelled, phase, QStringLiteral("Dataset preparation cancelled"));
}

void admitHandles(DatasetTransferContext &ctx, std::uint32_t simultaneous, SavePhase phase)
{
    if (ctx.liveHandles > ctx.limits.maxOpenFiles || simultaneous > ctx.limits.maxOpenFiles - ctx.liveHandles)
        resource(phase, QStringLiteral("Dataset exceeds the open-file budget"));
    ctx.metrics.peakOpenFiles = std::max(ctx.metrics.peakOpenFiles, ctx.liveHandles + simultaneous);
}

std::uint64_t availableWorking(DatasetTransferContext &ctx, SavePhase phase)
{
    auto active = ctx.retainedWorkingBytes;
    add(active, ctx.copyBuffer.capacity(), phase);
    if (active > ctx.limits.maxWorkingBytes)
        resource(phase, QStringLiteral("Dataset exceeds the working buffer budget"));
    return ctx.limits.maxWorkingBytes - active;
}

void noteWorking(DatasetTransferContext &ctx, std::uint64_t extra, SavePhase phase)
{
    const auto remaining = availableWorking(ctx, phase);
    if (extra > remaining)
        resource(phase, QStringLiteral("Dataset exceeds the working buffer budget"));
    const auto used = ctx.limits.maxWorkingBytes - remaining + extra;
    ctx.metrics.peakWorkingBytes = std::max(ctx.metrics.peakWorkingBytes, used);
}

SaveV2DatasetMetrics &metrics(const SaveDatasetSpec &spec, DatasetTransferContext &ctx)
{
    return std::holds_alternative<cache::CacheMetadata>(spec.expected) ? ctx.metrics.pointCache : ctx.metrics.density;
}

DatasetAttempt unavailable(DatasetAttempt result, DatasetOmission reason, SaveError cause)
{
    result.unavailable = reason;
    result.unavailableError = cause;
    return result;
}

DatasetAttempt pathUnavailable(Error cause)
{
    constexpr auto phase = SavePhase::Source;
    if (cause.code == ErrorCode::ResourceExhausted)
        throw error(SaveErrorCode::ResourceUnavailable, phase, cause.detail, cause.systemCode);
    if (cause.code == ErrorCode::InvalidReference)
        throw error(SaveErrorCode::InvalidTarget, phase, cause.detail, cause.systemCode);
    if (missingFileError(cause.systemCode))
        return unavailable({}, DatasetOmission::Missing,
            error(SaveErrorCode::MissingDataset, phase, cause.detail, cause.systemCode));
    switch (cause.systemCode) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_NETWORK_ACCESS_DENIED:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_NOT_READY:
        return unavailable({}, DatasetOmission::Inaccessible,
            error(SaveErrorCode::FileIO, phase, cause.detail, cause.systemCode));
    default:
        throw error(SaveErrorCode::FileIO, phase, cause.detail, cause.systemCode);
    }
}

DatasetFileIdentity verifyFile(void *handle, const SaveDatasetSpec &spec, const QString &absolute, SavePhase phase)
{
    auto observed = verifyBinding(handle, spec.root, spec.relativePath, absolute);
    if (!observed) {
        const auto &cause = observed.error();
        const auto code = cause.code == ErrorCode::ResourceExhausted ? SaveErrorCode::ResourceUnavailable
            : cause.code == ErrorCode::InvalidReference || missingFileError(cause.systemCode)
                ? SaveErrorCode::ChangedDataset : SaveErrorCode::FileIO;
        throw error(code, phase, cause.detail, cause.systemCode);
    }
    return observed.value();
}

void checkSame(void *handle, const SaveDatasetSpec &spec, const QString &absolute,
    const DatasetFileIdentity &identity, SavePhase phase)
{
    if (verifyFile(handle, spec, absolute, phase) != identity)
        throw error(SaveErrorCode::ChangedDataset, phase, QStringLiteral("Dataset identity changed"));
}

bool samePath(const QString &first, const QString &second)
{
    return first.size() < 32767 && second.size() < 32767
        && CompareStringOrdinal(reinterpret_cast<LPCWCH>(first.utf16()), static_cast<int>(first.size()),
            reinterpret_cast<LPCWCH>(second.utf16()), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
}

std::optional<DatasetOmission> validateDensity(QIODevice &file, std::uint64_t size,
    const DensityBinding &binding, DatasetTransferContext &ctx, SaveV2DatasetMetrics &counts,
    const QString &path, SavePhase phase, bool full)
{
    if (binding.formatVersion != density::tileFormatVersion || binding.tileSide != density::tileSide)
        return DatasetOmission::UnsupportedVersion;
    if (size != binding.fingerprint.fileSize)
        return DatasetOmission::Corrupt;
    const auto pathBytes = checked::multiply(path.size(), 16);
    auto extra = std::uint64_t{4096};
    if (!pathBytes) resource(phase, QStringLiteral("Dataset path exceeds the working buffer budget"));
    add(extra, *pathBytes, phase);
    noteWorking(ctx, extra, phase);
    density::IoMetrics io;
    std::uint64_t decoded = 0;
    const auto stop = [&ctx] { return cancelled(ctx); };
    const auto failure = density::TileReader::validateContents(file, size, binding.dimensions, binding.fingerprint,
        ctx.limits.validation.density, availableWorking(ctx, phase) - extra, full, stop, io, decoded);
    auto &read = full ? counts.verifyReadBytes : counts.probeReadBytes;
    add(read, io.envelopeBytes, phase);
    add(read, io.indexBytes, phase);
    add(read, io.payloadBytes, phase);
    add(counts.decodedKeys, decoded, phase);
    add(extra, io.peakBufferBytes, phase);
    noteWorking(ctx, extra, phase);
    if (!failure) return {};
    switch (failure->code) {
    case density::ErrorCode::UnsupportedVersion: return DatasetOmission::UnsupportedVersion;
    case density::ErrorCode::Corrupt:
    case density::ErrorCode::Incomplete: return DatasetOmission::Corrupt;
    case density::ErrorCode::Cancelled: throw error(SaveErrorCode::Cancelled, phase, failure->detail);
    case density::ErrorCode::ResourceExhausted:
    case density::ErrorCode::BudgetExceeded: resource(phase, failure->detail);
    default: throw error(SaveErrorCode::FileIO, phase, failure->detail);
    }
}

SaveError contentError(DatasetOmission reason, SavePhase phase)
{
    return error(SaveErrorCode::ChangedDataset, phase, reason == DatasetOmission::UnsupportedVersion
        ? QStringLiteral("Unsupported dataset format")
        : QStringLiteral("Dataset contents differ from the captured binding or are corrupt"));
}

Probe probe(const SaveDatasetSpec &spec, DatasetTransferContext &ctx)
{
    constexpr auto phase = SavePhase::Source;
    step(ctx, phase);
    auto path = resolveDatasetPathAtCanonicalRoot(spec.root, spec.relativePath);
    if (!path) return {pathUnavailable(path.error()), {}, {}};
    // The captured root is already canonical. Reject a rebound ancestor even
    // if the expected dataset file is absent in the redirected directory.
    admitHandles(ctx, 1, phase);
    auto physicalRoot = canonicalDirectory(spec.root);
    if (!physicalRoot) {
        if (missingFileError(physicalRoot.error().systemCode))
            throw error(SaveErrorCode::ChangedDataset, phase, physicalRoot.error().detail,
                physicalRoot.error().systemCode);
        return {pathUnavailable(physicalRoot.error()), {}, {}};
    }
    if (!samePath(physicalRoot.value(), spec.root))
        throw error(SaveErrorCode::InvalidTarget, phase, QStringLiteral("Captured dataset root was redirected"));
    if (!path.value().exists)
        return {unavailable({}, DatasetOmission::Missing,
            error(SaveErrorCode::MissingDataset, phase, QStringLiteral("Source dataset is missing"),
                ERROR_FILE_NOT_FOUND)), {}, {}};
    auto absolute = std::move(path.value().absolutePath);
    auto device = openLeasedFile(absolute);
    if (!device) {
        if (missingFileError(device.error().systemCode))
            throw error(SaveErrorCode::ChangedDataset, phase, device.error().detail, device.error().systemCode);
        return {pathUnavailable(device.error()), {}, std::move(absolute)};
    }
    auto &file = *device.value();
    auto *handle = cache::file::nativeHandle(file);
    admitHandles(ctx, 2, phase);
    const auto identity = verifyFile(handle, spec, absolute, phase);
    if (spec.identity && identity != spec.identity)
        throw error(SaveErrorCode::ChangedDataset, phase, QStringLiteral("Source differs from its captured file identity"));

    std::optional<DatasetOmission> reason;
    std::optional<cache::FileLayout> layout;
    auto &counts = metrics(spec, ctx);
    if (const auto *expected = std::get_if<cache::CacheMetadata>(&spec.expected)) {
        if (identity.size < cache::format::headerSize + cache::format::footerSize) {
            reason = DatasetOmission::Corrupt;
        } else {
            auto limits = ctx.limits.validation.pointCache;
            limits.memoryBytes = std::min(limits.memoryBytes, availableWorking(ctx, phase));
            if (!limits.memoryBytes || !limits.maxOpenFiles)
                resource(phase, QStringLiteral("Point Cache probe has no reader budget"));
            struct CancelContext {
                const DatasetTransferContext &transfer;
                std::exception_ptr failure;
            } cancellation{ctx, {}};
            auto checkedCache = cache::CacheReader::probeProtected(file, absolute.size(), limits,
                [](void *context) noexcept {
                    auto &state = *static_cast<CancelContext *>(context);
                    try {
                        return cancelled(state.transfer);
                    } catch (...) {
                        state.failure = std::current_exception();
                        return true;
                    }
                }, &cancellation);
            if (cancellation.failure) std::rethrow_exception(cancellation.failure);
            if (checkedCache) {
                noteWorking(ctx, checkedCache.value().workingBytes, phase);
                add(counts.probeReadBytes, checkedCache.value().reads.readBytes, phase);
                if (!pointCacheMetadataMatches(checkedCache.value().metadata, *expected))
                    reason = DatasetOmission::Corrupt;
                layout = checkedCache.value().layout;
            } else {
                const auto &cause = checkedCache.error();
                switch (cause.code) {
                case cache::ErrorCode::UnsupportedFormat: reason = DatasetOmission::UnsupportedVersion; break;
                case cache::ErrorCode::IncompleteCache:
                case cache::ErrorCode::CorruptCache: reason = DatasetOmission::Corrupt; break;
                case cache::ErrorCode::Cancelled: throw error(SaveErrorCode::Cancelled, phase, cause.detail);
                case cache::ErrorCode::ResourceExhausted: resource(phase, cause.detail);
                default: throw error(SaveErrorCode::FileIO, phase, cause.detail);
                }
            }
        }
    } else {
        reason = validateDensity(file, identity.size, std::get<DensityBinding>(spec.expected), ctx, counts,
            absolute, phase, false);
    }
    checkSame(handle, spec, absolute, identity, phase);
    DatasetAttempt result;
    result.identity = identity;
    result.lease = std::move(device.value());
    if (reason) result = unavailable(std::move(result), *reason, contentError(*reason, phase));
    return {std::move(result), layout, std::move(absolute)};
}

void admitCopyBuffer(DatasetTransferContext &ctx, SavePhase phase)
{
    if (ctx.copyBuffer.empty()) {
        if (cache::format::pageSize > availableWorking(ctx, phase))
            resource(phase, QStringLiteral("Cannot reserve one dataset transfer buffer"));
        ctx.copyBuffer.resize(cache::format::pageSize);
    }
    noteWorking(ctx, 0, phase);
}

void checkFreeSpace(cache::StagedFile &staged, const QString &path, std::uint64_t required,
    const DatasetTransferContext &ctx)
{
    constexpr auto phase = SavePhase::Staging;
    auto actual = finalPath(staged.nativeHandle());
    if (!actual)
        throw error(SaveErrorCode::FileIO, phase, actual.error().detail, actual.error().systemCode);
    if (!samePath(actual.value(), path))
        throw error(SaveErrorCode::ChangedDataset, phase, QStringLiteral("Staging directory changed"));
    auto native = cache::file::nativeWindowsPath(QFileInfo(actual.value()).absolutePath());
    if (!native.ends_with(L'\\')) native.push_back(L'\\');
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(native.c_str(), &available, nullptr, nullptr))
        throw error(SaveErrorCode::FileIO, phase, QStringLiteral("Cannot query space on the staging volume"),
            GetLastError());
    const auto capacity = ctx.availableBytes ? ctx.availableBytes(available.QuadPart) : available.QuadPart;
    if (required > capacity)
        throw error(SaveErrorCode::ResourceUnavailable, phase, QStringLiteral("Insufficient staging volume space"),
            ERROR_DISK_FULL);
}

Digest hashFile(QIODevice &file, std::uint64_t size, DatasetTransferContext &ctx, SaveV2DatasetMetrics &counts,
    SavePhase phase, cache::StagedFile *staging = nullptr, const cache::FileLayout *layout = nullptr)
{
    if (const auto seek = cache::file::seek(file, 0); !seek)
        throw error(SaveErrorCode::FileIO, phase, seek.error().detail);
    auto &read = staging ? counts.copyReadBytes : counts.verifyReadBytes;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    bool badPage = false;
    for (std::uint64_t offset = 0; offset < size;) {
        step(ctx, phase);
        const auto block = layout && (offset == 0 || offset == layout->footerOffset)
            ? cache::format::headerSize : ctx.copyBuffer.size();
        const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(block, size - offset));
        const auto bytes = cache::MutableBytes(ctx.copyBuffer).first(length);
        auto *destination = reinterpret_cast<char *>(bytes.data());
        const auto requested = static_cast<qint64>(length);
        const auto received = ctx.read ? ctx.read(phase, file, destination, requested)
            : file.read(destination, requested);
        if (received != requested)
            throw error(SaveErrorCode::FileIO, phase, QStringLiteral("Short or failed dataset block read"));
        hash.addData(QByteArrayView(reinterpret_cast<const char *>(bytes.data()), length));
        add(read, length, phase);
        if (layout && offset >= cache::format::headerSize && offset < layout->footerOffset) {
            if (offset < layout->indexOffset) add(counts.pointPages, 1, phase);
            if (!cache::validatePage(bytes)) badPage = true;
        }
        offset += length; // length is bounded by the remaining representable file length
        if (staging) {
            constexpr auto writePhase = SavePhase::CopyWrite;
            step(ctx, writePhase);
            if (const auto result = staging->write(bytes, ctx.write); !result)
                throw error(SaveErrorCode::FileIO, writePhase, result.error().detail);
            add(counts.copyWriteBytes, length, writePhase);
            if (ctx.callbacks.progress) ctx.callbacks.progress(ctx.stagedBytes + offset, ctx.limits.maxStagingBytes);
        }
    }
    return {hash.result(), badPage};
}

std::optional<DatasetOmission> verifyCopy(QIODevice &file, std::uint64_t size, const Probe &source,
    const SaveDatasetSpec &spec, const QByteArray &original, const QString &path, DatasetTransferContext &ctx)
{
    constexpr auto phase = SavePhase::CopyVerify;
    auto &counts = metrics(spec, ctx);
    const auto copy = hashFile(file, size, ctx, counts, phase, nullptr,
        source.cacheLayout ? &*source.cacheLayout : nullptr);
    if (copy.bytes != original)
        throw error(SaveErrorCode::ChangedDataset, phase, QStringLiteral("Dataset readback SHA-256 differs from source"));
    // At this point byte identity proves any structural failure was also in the protected source.
    if (copy.badCachePage) return DatasetOmission::Corrupt;
    if (const auto *binding = std::get_if<DensityBinding>(&spec.expected))
        return validateDensity(file, size, *binding, ctx, counts, path, phase, true);
    return {};
}

struct Readback {
    const SaveDatasetSpec &spec;
    const Probe &source;
    const QByteArray &original;
    const QString &path;
    DatasetTransferContext &ctx;
    std::optional<DatasetOmission> reason;
};

cache::Status readback(QIODevice &device, std::uint64_t size, void *opaque)
{
    auto &data = *static_cast<Readback *>(opaque);
    data.reason = verifyCopy(device, size, data.source, data.spec, data.original, data.path, data.ctx);
    if (!data.reason) return cache::success();
    return cache::makeError(cache::ErrorCode::CorruptCache, cache::Phase::Publication, cache::Operation::Publish,
        QStringLiteral("Source dataset fails full payload validation"));
}

} // namespace

SaveResult<DatasetAttempt> probeSaveDataset(const SaveDatasetSpec &spec, DatasetTransferContext &ctx)
try {
    return probe(spec, ctx).dataset;
} catch (const SaveError &failure) { return failure; }

SaveResult<DatasetAttempt> stageSaveDataset(const SaveDatasetSpec &spec, const QString &stagingPath,
    DatasetTransferContext &ctx)
try {
    auto source = probe(spec, ctx);
    if (source.dataset.unavailable) {
        source.dataset.lease.reset();
        return std::move(source.dataset);
    }
    constexpr auto phase = SavePhase::Staging;
    step(ctx, phase);
    const auto size = source.dataset.identity->size;
    const auto stored = checked::add(ctx.stagedBytes, size);
    if (!checked::fileOffset(size) || !stored || *stored > ctx.limits.maxStagingBytes)
        resource(phase, QStringLiteral("Dataset staging byte budget exceeded"));
    admitCopyBuffer(ctx, phase);
    admitHandles(ctx, 2, phase);
    auto staged = cache::StagedFile::createProtected(stagingPath);
    if (!staged)
        throw error(SaveErrorCode::FileIO, phase, staged.error().detail,
            static_cast<std::uint32_t>(staged.error().deviceCode));
    const auto path = staged.value()->temporaryPath();
    checkFreeSpace(*staged.value(), path, size, ctx);
    const auto original = hashFile(*source.dataset.lease, size, ctx, metrics(spec, ctx),
        SavePhase::CopyRead, staged.value().get());
    ctx.stagedBytes = *stored;
    step(ctx, SavePhase::CopyVerify);
    // One source lease and the staged file's identity plus one validation handle.
    admitHandles(ctx, 3, SavePhase::CopyVerify);
    Readback validation{spec, source, original.bytes, path, ctx, {}};
    auto sealed = staged.value()->sealProtected(size, &readback, &validation);
    checkSame(cache::file::nativeHandle(*source.dataset.lease), spec, source.path,
        *source.dataset.identity, SavePhase::CopyVerify);
    if (!sealed) {
        if (const auto cleanup = staged.value()->discard())
            throw error(SaveErrorCode::FileIO, SavePhase::Cleanup, cleanup->error.detail,
                static_cast<std::uint32_t>(cleanup->error.deviceCode));
        if (validation.reason)
            return unavailable({}, *validation.reason, contentError(*validation.reason, SavePhase::CopyVerify));
        throw error(SaveErrorCode::FileIO, SavePhase::CopyVerify, sealed.error().detail);
    }
    DatasetAttempt output;
    output.staged.emplace(std::move(sealed.value()));
    return output;
} catch (const SaveError &failure) { return failure; }

SaveResult<DatasetAttempt> adoptSaveDataset(const SaveDatasetSpec &sourceSpec, const SaveDatasetSpec &targetSpec,
    DatasetTransferContext &ctx)
try {
    auto source = probe(sourceSpec, ctx);
    if (source.dataset.unavailable)
        throw error(SaveErrorCode::Conflict, SavePhase::Source, QStringLiteral("Cannot prove identity of existing slot"));
    admitHandles(ctx, 3, SavePhase::Source); // source lease plus destination lease and binding re-observation
    ++ctx.liveHandles;
    auto target = [&] {
        const auto reset = qScopeGuard([&ctx] { --ctx.liveHandles; });
        return probe(targetSpec, ctx);
    }();
    constexpr auto phase = SavePhase::CopyVerify;
    if (target.dataset.unavailable || target.dataset.identity->size != source.dataset.identity->size)
        throw error(SaveErrorCode::Conflict, phase, QStringLiteral("Existing slot is absent or incompatible"));
    admitCopyBuffer(ctx, phase);
    const auto size = source.dataset.identity->size;
    const auto original = hashFile(*source.dataset.lease, size, ctx, metrics(sourceSpec, ctx), phase);
    try {
        if (verifyCopy(*target.dataset.lease, size, source, targetSpec, original.bytes, target.path, ctx))
            throw error(SaveErrorCode::Conflict, phase, QStringLiteral("Existing slot fails full validation"));
    } catch (SaveError failure) {
        if (failure.code == SaveErrorCode::ChangedDataset) failure.code = SaveErrorCode::Conflict;
        throw failure;
    }
    checkSame(cache::file::nativeHandle(*source.dataset.lease), sourceSpec, source.path, *source.dataset.identity, phase);
    checkSame(cache::file::nativeHandle(*target.dataset.lease), targetSpec, target.path, *target.dataset.identity, phase);
    return std::move(target.dataset);
} catch (const SaveError &failure) { return failure; }

SaveResult<std::monostate> publishSaveDataset(DatasetAttempt &attempt, const SaveDatasetSpec &target,
    DatasetTransferContext &ctx)
try {
    constexpr auto phase = SavePhase::DatasetPublish;
    step(ctx, phase);
    auto path = resolveDatasetPathAtCanonicalRoot(target.root, target.relativePath);
    if (!path || path.value().exists)
        throw error(SaveErrorCode::Conflict, phase, QStringLiteral("Unsafe or occupied dataset publication slot"));
    admitHandles(ctx, 2, phase); // original staged lease, final path guard and one observation at peak
    const auto &absolute = path.value().absolutePath;
    if (auto result = attempt.staged->renameProtectedTo(absolute); !result) {
        const auto code = static_cast<std::uint32_t>(result.error().deviceCode);
        const auto kind = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            || code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION
            ? SaveErrorCode::Conflict : SaveErrorCode::FileIO;
        throw error(kind, phase, result.error().detail, code);
    }
    attempt.staged->retainPublished(); // completed destinations survive even a failed final path check
    if (auto result = attempt.staged->verifyAndProtectPath(); !result)
        throw error(SaveErrorCode::ChangedDataset, phase, result.error().detail,
            static_cast<std::uint32_t>(result.error().deviceCode));
    attempt.identity = verifyFile(attempt.staged->readHandle(), target, absolute, phase);
    attempt.staged->retainPublished();
    add(metrics(target, ctx).copies, 1, phase);
    step(ctx, SavePhase::DatasetPublished);
    return std::monostate{};
} catch (const SaveError &failure) { return failure; }

SaveResult<std::monostate> checkSaveDataset(const DatasetAttempt &attempt, const SaveDatasetSpec &target,
    DatasetTransferContext &ctx)
try {
    constexpr auto phase = SavePhase::BeforeCommit;
    admitHandles(ctx, 1, phase);
    auto *handle = attempt.staged ? attempt.staged->readHandle() : cache::file::nativeHandle(*attempt.lease);
    checkSame(handle, target, QDir(target.root).filePath(target.relativePath), *attempt.identity, phase);
    return std::monostate{};
} catch (const SaveError &failure) { return failure; }

} // namespace cadcontour::persistence::detail

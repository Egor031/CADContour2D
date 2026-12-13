#include "density_tile_store.h"

#include "density_tile_format.h"
#include "density_zlib.h"

#include <algorithm>
#include <array>
#include <limits>
#include <new>

namespace cadcontour::density {
namespace {

namespace binary = cache::binary;
namespace checked = cache::checked;
using detail::Entry;
using detail::entryBytes;
using detail::fromIo;
using detail::headerBytes;

constexpr std::size_t entriesPerBlock = 128;
constexpr auto encoding = Z_DEFAULT_COMPRESSION;

Error cancelled(Phase phase, std::optional<TileKey> key = std::nullopt)
{
    return {ErrorCode::Cancelled, phase, QStringLiteral("Density storage write cancelled"), key};
}

bool stopped(const Cancel &cancel)
{
    return cancel && cancel();
}

Error terminal(Phase phase)
{
    return {ErrorCode::InvalidInput, phase, QStringLiteral("Density writer is no longer active")};
}

Status validateCreation(TileDimensions dimensions, TileBudgets budgets)
{
    if (dimensions.width == 0 || dimensions.height == 0)
        return Error{ErrorCode::InvalidInput, Phase::Create, QStringLiteral("Density dimensions must be positive")};
    if (budgets.fileBytes < headerBytes)
        return Error{ErrorCode::BudgetExceeded, Phase::Create, QStringLiteral("Density header exceeds file budget"),
                     {}, {}, TileBudgetResource::File};
    return {};
}

} // namespace

struct TileWriter::Impl {
    std::unique_ptr<cache::StagedFile> file;
    TileDimensions dimensions{};
    TileBudgets budgets;
    IoMetrics writes;
    IoMetrics readback;
    std::optional<DensityFileFingerprint> fingerprint;
    std::unique_ptr<Entry[]> entries;
    std::size_t size = 0;
    std::size_t capacity = 0;
    std::uint64_t cursor = headerBytes;

    std::optional<cache::FileCleanupError> discard()
    {
        entries.reset();
        auto stage = std::move(file);
        return stage ? stage->discard() : std::nullopt;
    }

    Error fail(Error error)
    {
        error.cleanup = discard();
        return error;
    }

    void trackAppendBuffers(std::uint64_t indexBytes, std::uint64_t codecBytes) noexcept
    {
        writes.peakIndexBytes = std::max(writes.peakIndexBytes, indexBytes);
        writes.peakCodecBytes = std::max(writes.peakCodecBytes, codecBytes);
        writes.peakBufferBytes = std::max(writes.peakBufferBytes, indexBytes + codecBytes);
    }

    Status growIndex(TileKey key, std::uint64_t liveCodecBytes)
    {
        if (size < capacity)
            return {};
        const auto nextCapacity = capacity == 0 ? std::optional<std::uint64_t>{1}
                                               : checked::multiply(capacity, 2);
        const auto nextBytes = nextCapacity ? checked::multiply(*nextCapacity, sizeof(Entry)) : std::nullopt;
        const auto peakBytes = nextBytes ? checked::add(*nextBytes, capacity * sizeof(Entry)) : std::nullopt;
        if (!peakBytes || !checked::memorySize(*nextBytes)
            || *nextBytes > static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())
            || *peakBytes > budgets.indexBytes)
            return Error{ErrorCode::BudgetExceeded, Phase::Index, QStringLiteral("Density index growth exceeds budget"),
                         key, {}, TileBudgetResource::Index};
        auto next = std::make_unique_for_overwrite<Entry[]>(static_cast<std::size_t>(*nextCapacity));
        trackAppendBuffers(*peakBytes, liveCodecBytes);
        if (size != 0)
            std::copy_n(entries.get(), size, next.get());
        entries = std::move(next);
        capacity = static_cast<std::size_t>(*nextCapacity);
        return {};
    }

    Status append(TileKey key, std::span<const std::uint64_t> counts, const Cancel &cancel)
    {
        if (stopped(cancel))
            return cancelled(Phase::Append, key);
        const auto shape = detail::shape(dimensions, key);
        if (!shape)
            return Error{ErrorCode::InvalidKey, Phase::Append, QStringLiteral("Tile key lies outside the density grid"), key};
        if (counts.size() != shape->width * shape->height)
            return Error{ErrorCode::InvalidInput, Phase::Append, QStringLiteral("Count span does not match the tile shape"), key};
        const auto maximum = *std::max_element(counts.begin(), counts.end());
        if (maximum == 0)
            return stopped(cancel) ? Status{cancelled(Phase::Append, key)} : Status{};
        const std::uint32_t countBytes = maximum <= UINT32_MAX ? 4 : 8;

        // The v1 shape bounds these sizes before we convert to codec and memory types.
        const std::uint64_t rawBytes = counts.size() * countBytes;
        const std::uint64_t bound = detail::compressedBound(rawBytes);
        if (rawBytes + bound > budgets.codecBytes || !checked::memorySize(rawBytes + bound)
            || bound > std::numeric_limits<uInt>::max() || rawBytes > std::numeric_limits<uInt>::max())
            return Error{ErrorCode::BudgetExceeded, Phase::Payload, QStringLiteral("Density encoder buffers exceed budget"),
                         key, {}, TileBudgetResource::Codec};
        auto raw = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(rawBytes));
        const auto indexStorageBytes = capacity * sizeof(Entry);
        trackAppendBuffers(indexStorageBytes, rawBytes);
        auto compressed = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(bound));
        const cache::MutableBytes rawSpan{raw.get(), static_cast<std::size_t>(rawBytes)};
        if (countBytes == 4) {
            for (std::size_t i = 0; i < counts.size(); ++i)
                binary::putU32(rawSpan, i * 4, static_cast<std::uint32_t>(counts[i]));
        } else {
            for (std::size_t i = 0; i < counts.size(); ++i)
                binary::putU64(rawSpan, i * 8, counts[i]);
        }

        z_stream stream{};
        std::uint64_t codecPeakBytes = 0;
        detail::ZlibBudget workspace(budgets.codecBytes, rawBytes + bound, codecPeakBytes);
        workspace.install(stream);
        int rc = deflateInit(&stream, encoding);
        if (rc == Z_OK) {
            stream.next_in = reinterpret_cast<Bytef *>(raw.get());
            stream.avail_in = static_cast<uInt>(rawBytes);
            stream.next_out = reinterpret_cast<Bytef *>(compressed.get());
            stream.avail_out = static_cast<uInt>(bound);
            rc = deflate(&stream, Z_FINISH);
            const int endCode = deflateEnd(&stream);
            if (rc == Z_STREAM_END && endCode != Z_OK)
                rc = endCode;
        }
        trackAppendBuffers(indexStorageBytes, codecPeakBytes);
        if (workspace.limitExceeded())
            return Error{ErrorCode::BudgetExceeded, Phase::Payload, QStringLiteral("Density zlib workspace exceeds budget"),
                         key, {}, TileBudgetResource::Codec};
        if (rc == Z_MEM_ERROR)
            return Error{ErrorCode::ResourceExhausted, Phase::Payload, QStringLiteral("Cannot allocate density zlib workspace"), key};
        const auto length = static_cast<std::uint64_t>(stream.total_out);
        if (rc != Z_STREAM_END || stream.total_in != rawBytes || length == 0 || length > bound)
            return Error{ErrorCode::Io, Phase::Payload, QStringLiteral("Density zlib encoder did not complete"), key};
        if (stopped(cancel))
            return cancelled(Phase::Append, key);

        const auto end = checked::add(cursor, length);
        const auto nextCount = checked::add(size, 1);
        const auto indexLength = nextCount ? checked::multiply(*nextCount, entryBytes) : std::nullopt;
        const auto fileLength = end && indexLength ? checked::add(*end, *indexLength) : std::nullopt;
        if (!fileLength || !checked::fileOffset(*fileLength) || *fileLength > budgets.fileBytes)
            return Error{ErrorCode::BudgetExceeded, Phase::Append, QStringLiteral("Density output including index exceeds budget"),
                         key, cursor, TileBudgetResource::File};
        // zlib workspace was released above; the raw and compressed arrays remain live.
        if (auto error = growIndex(key, rawBytes + bound))
            return error;
        if (auto result = file->write({compressed.get(), static_cast<std::size_t>(length)}); !result)
            return fromIo(result.error(), Phase::Payload, key);
        writes.payloadBytes += length;
        ++writes.payloadCalls;
        if (writes.rawPayloadBytes)
            writes.rawPayloadBytes = checked::add(*writes.rawPayloadBytes, rawBytes);
        ++writes.storedTiles;
        // Fill the allocated slot directly to keep the append within the index budget.
        auto &entry = entries[size];
        entry.key = key;
        entry.offset = cursor;
        entry.length = length;
        entry.rawCrc = detail::crc32(rawSpan);
        entry.countBytes = countBytes;
        ++size;
        cursor = *end;
        return {};
    }

    Status writeIndex(detail::Header &header, const Cancel &cancel)
    {
        if (size == 0)
            return {};
        const auto peakBytes = checked::add(capacity * sizeof(Entry), entriesPerBlock * entryBytes);
        if (!peakBytes || *peakBytes > budgets.indexBytes)
            return Error{ErrorCode::BudgetExceeded, Phase::Index, QStringLiteral("Density index serialization exceeds budget"),
                         {}, {}, TileBudgetResource::Index};
        writes.peakIndexBytes = std::max(writes.peakIndexBytes, *peakBytes);
        writes.peakBufferBytes = std::max(writes.peakBufferBytes, *peakBytes);

        std::array<std::byte, entriesPerBlock * entryBytes> block;
        for (std::size_t begin = 0; begin < size;) {
            if (stopped(cancel))
                return cancelled(Phase::Index);
            const auto count = std::min(entriesPerBlock, size - begin);
            for (std::size_t i = 0; i < count; ++i)
                detail::encodeEntry(std::span{block}.subspan(i * entryBytes).first<entryBytes>(),
                                    entries[begin + i]);
            const cache::Bytes bytes{block.data(), count * entryBytes};
            header.indexCrc = detail::crc32(bytes, header.indexCrc);
            if (auto result = file->write(bytes); !result)
                return fromIo(result.error(), Phase::Index);
            writes.indexBytes += bytes.size();
            ++writes.indexCalls;
            begin += count;
        }
        return {};
    }

    Result<cache::PublishedFile> finish(const Cancel &cancel)
    {
        if (stopped(cancel))
            return cancelled(Phase::Publish);
        // Each append checked the exact index length and final file size.
        detail::Header header{dimensions, size, cursor, cursor + size * entryBytes, 0};
        if (auto error = writeIndex(header, cancel))
            return *error;
        entries.reset();
        if (stopped(cancel))
            return cancelled(Phase::Publish);
        if (auto result = file->seek(0); !result)
            return fromIo(result.error(), Phase::Header);
        if (auto result = file->write(detail::encodeHeader(header)); !result)
            return fromIo(result.error(), Phase::Header);
        writes.envelopeBytes += headerBytes;
        ++writes.envelopeCalls;

        struct Publication {
            Impl &writer;
            const Cancel &cancel;
            Status validationError;
            DensityFileFingerprint fingerprint;
        } context{*this, cancel, {}, {}};
        const auto validate = [](QIODevice &device, std::uint64_t size, void *data) -> cache::Status {
            auto &ctx = *static_cast<Publication *>(data);
            auto result = detail::validateEnvelope(device, size, ctx.writer.budgets, ctx.writer.readback, ctx.cancel);
            if (const auto *error = std::get_if<Error>(&result))
                ctx.validationError = *error;
            else if (stopped(ctx.cancel))
                ctx.validationError = cancelled(Phase::Publish);
            if (ctx.validationError)
                return cache::makeError(cache::ErrorCode::InvalidState, cache::Phase::Publication,
                                        cache::Operation::Publish, ctx.validationError->detail);
            ctx.fingerprint = std::get<detail::Envelope>(result).fingerprint;
            return cache::success();
        };
        auto published = file->publishProtected(header.fileSize, validate, &context);
        if (context.validationError)
            return *context.validationError;
        if (!published)
            return fromIo(published.error(), Phase::Publish);
        fingerprint = context.fingerprint;
        return std::move(published.value());
    }
};

TileWriter::TileWriter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TileWriter::~TileWriter() = default;

Result<std::unique_ptr<TileWriter>> TileWriter::create(
    const QString &path, TileDimensions dimensions, TileBudgets budgets)
{
    if (auto failure = validateCreation(dimensions, budgets)) return std::move(*failure);
    auto staged = cache::StagedFile::create(path);
    if (!staged) return fromIo(staged.error(), Phase::Create);
    return createFromStaging(std::move(staged.value()), dimensions, budgets);
}

Result<std::unique_ptr<TileWriter>> TileWriter::createFromStaging(
    std::unique_ptr<cache::StagedFile> staged, TileDimensions dimensions, TileBudgets budgets)
{
    if (!staged)
        return Error{ErrorCode::InvalidInput, Phase::Create, QStringLiteral("Density staging file is missing")};
    if (auto failure = validateCreation(dimensions, budgets)) {
        failure->cleanup = staged->discard();
        return std::move(*failure);
    }
    std::unique_ptr<TileWriter> writer;
    try {
        writer.reset(new TileWriter(std::make_unique<Impl>()));
        auto &impl = *writer->impl_;
        impl.file = std::move(staged);
        impl.dimensions = dimensions;
        impl.budgets = budgets;
        const std::array<std::byte, headerBytes> placeholder{};
        if (auto result = impl.file->write(placeholder); !result)
            return impl.fail(fromIo(result.error(), Phase::Create));
        impl.writes.envelopeBytes = placeholder.size();
        impl.writes.envelopeCalls = 1;
        return writer;
    } catch (const std::bad_alloc &) {
        Error error{ErrorCode::ResourceExhausted, Phase::Create, QStringLiteral("Cannot allocate density writer")};
        if (writer) return writer->impl_->fail(std::move(error));
        error.cleanup = staged->discard();
        return error;
    }
}

Status TileWriter::append(TileKey key, std::span<const std::uint64_t> counts, const Cancel &cancel)
{
    if (!impl_->file)
        return terminal(Phase::Append);
    try {
        if (auto error = impl_->append(key, counts, cancel))
            return impl_->fail(std::move(*error));
        return {};
    } catch (const std::bad_alloc &) {
        return impl_->fail(Error{ErrorCode::ResourceExhausted, Phase::Append,
                                 QStringLiteral("Cannot allocate density writer buffers"), key});
    }
}

Result<cache::PublishedFile> TileWriter::finish(const Cancel &cancel)
{
    if (!impl_->file)
        return terminal(Phase::Publish);
    try {
        auto result = impl_->finish(cancel);
        if (auto *error = std::get_if<Error>(&result))
            return impl_->fail(std::move(*error));
        impl_->file.reset(); // the guard now owns the published file
        return result;
    } catch (const std::bad_alloc &) {
        return impl_->fail(Error{ErrorCode::ResourceExhausted, Phase::Publish,
                                 QStringLiteral("Cannot allocate density publication buffers")});
    }
}

const IoMetrics &TileWriter::metrics() const noexcept { return impl_->writes; }
const IoMetrics &TileWriter::readbackMetrics() const noexcept { return impl_->readback; }
std::optional<DensityFileFingerprint> TileWriter::fingerprint() const noexcept { return impl_->fingerprint; }
std::optional<cache::FileCleanupError> TileWriter::discard() { return impl_->discard(); }
cache::StagedFile *TileWriter::stagedFile() noexcept { return impl_->file.get(); }

} // namespace cadcontour::density

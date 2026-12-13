#include "density_tile_format.h"

#include <QCryptographicHash>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace cadcontour::density::detail {
namespace {

using cache::binary::getU32;
using cache::binary::getU64;
using cache::binary::putU32;
using cache::binary::putU64;

constexpr std::size_t headerCrcOffset = 76;
constexpr std::uint64_t maxIndexBlockBytes = 64 * 1024;

Result<Header> decodeHeader(const HeaderBytes &bytes, std::uint64_t fileSize)
{
    if (std::all_of(bytes.begin(), bytes.end(), [](std::byte value) { return value == std::byte{}; }))
        return Error{ErrorCode::Incomplete, Phase::Header, QStringLiteral("Header is not finalized"), {}, 0};
    if (!std::equal(magic.begin(), magic.end(), bytes.begin()))
        return Error{ErrorCode::Corrupt, Phase::Header, QStringLiteral("Wrong density dataset magic"), {}, 0};
    if (crc32(cache::Bytes{bytes}.first(headerCrcOffset)) != *getU32(bytes, headerCrcOffset))
        return Error{ErrorCode::Corrupt, Phase::Header, QStringLiteral("Header CRC mismatch"), {}, headerCrcOffset};
    if (*getU32(bytes, 8) != tileFormatVersion)
        return Error{ErrorCode::UnsupportedVersion, Phase::Header,
                     QStringLiteral("Unsupported density dataset version"), {}, 8};
    if (*getU32(bytes, 68) == 0)
        return Error{ErrorCode::Incomplete, Phase::Header, QStringLiteral("Header is not finalized"), {}, 68};
    if (*getU32(bytes, 12) != headerBytes || *getU32(bytes, 32) != tileSide
        || *getU32(bytes, 36) != entryBytes || *getU32(bytes, 68) != completed || *getU32(bytes, 72) != 0)
        return Error{ErrorCode::Corrupt, Phase::Header, QStringLiteral("Invalid v1 header fields"), {}, 0};

    const Header header{{*getU64(bytes, 16), *getU64(bytes, 24)}, *getU64(bytes, 40),
                        *getU64(bytes, 48), *getU64(bytes, 56), *getU32(bytes, 64)};
    const auto indexSize = cache::checked::multiply(header.count, entryBytes);
    if (header.dimensions.width == 0 || header.dimensions.height == 0 || header.indexOffset < headerBytes
        || !cache::checked::fileOffset(header.fileSize) || !indexSize
        || !cache::checked::range(header.indexOffset, *indexSize, header.fileSize)
        || *indexSize != header.fileSize - header.indexOffset)
        return Error{ErrorCode::Corrupt, Phase::Header, QStringLiteral("Invalid dimensions or file coverage"), {}, 0};
    if (header.fileSize != fileSize)
        return Error{header.fileSize > fileSize ? ErrorCode::Incomplete : ErrorCode::Corrupt, Phase::Header,
                     QStringLiteral("Unexpected dataset size"), {}, 56};
    return header;
}

Status decodeEntry(cache::Bytes bytes, const Header &header, std::uint64_t offset,
                   std::uint64_t indexOffset, Entry &entry)
{
    entry.key.x = *getU64(bytes, 0);
    entry.key.y = *getU64(bytes, 8);
    entry.offset = offset;
    entry.length = *getU64(bytes, 16);
    entry.rawCrc = *getU32(bytes, 24);
    entry.countBytes = *getU32(bytes, 28);
    const auto tile = shape(header.dimensions, entry.key);
    if (!tile || (entry.countBytes != 4 && entry.countBytes != 8))
        return Error{ErrorCode::Corrupt, Phase::Index, QStringLiteral("Invalid tile key or count encoding"),
                     entry.key, indexOffset};
    const auto rawBytes = tile->width * tile->height * entry.countBytes;
    if (entry.length == 0 || entry.length > compressedBound(rawBytes)
        || !cache::checked::range(offset, entry.length, header.indexOffset))
        return Error{ErrorCode::Corrupt, Phase::Index, QStringLiteral("Invalid tile payload length"),
                     entry.key, indexOffset};
    return {};
}

void siftDown(Entry *entries, std::size_t root, std::size_t size, const Entry &saved) noexcept
{
    // Move the larger child into the hole until the saved entry belongs there.
    while (root < size / 2) {
        auto child = 2 * root + 1;
        if (child + 1 < size && keyLess(entries[child].key, entries[child + 1].key))
            ++child;
        if (!keyLess(saved.key, entries[child].key))
            break;
        entries[root] = entries[child];
        root = child;
    }
    entries[root] = saved;
}

void sortEntries(Entry *entries, std::size_t size) noexcept
{
    // Build a max heap, then move each maximum to the end of the remaining range.
    Entry scratch;
    for (auto parent = size / 2; parent > 0; --parent) {
        const auto root = parent - 1;
        scratch = entries[root];
        siftDown(entries, root, size, scratch);
    }
    for (auto remaining = size - 1; remaining > 0; --remaining) {
        scratch = entries[remaining];
        entries[remaining] = entries[0];
        siftDown(entries, 0, remaining, scratch);
    }
}

} // namespace

std::optional<TileDimensions> shape(TileDimensions dimensions, TileKey key) noexcept
{
    if (dimensions.width == 0 || dimensions.height == 0
        || key.x > (dimensions.width - 1) / tileSide || key.y > (dimensions.height - 1) / tileSide)
        return {};
    return TileDimensions{std::min<std::uint64_t>(tileSide, dimensions.width - key.x * tileSide),
                          std::min<std::uint64_t>(tileSide, dimensions.height - key.y * tileSide)};
}

std::uint32_t crc32(cache::Bytes bytes, std::uint32_t initial) noexcept
{
    if (bytes.empty()) return initial;
    return static_cast<std::uint32_t>(::crc32_z(initial, reinterpret_cast<const Bytef *>(bytes.data()), bytes.size()));
}

HeaderBytes encodeHeader(const Header &header) noexcept
{
    HeaderBytes bytes{};
    std::copy(magic.begin(), magic.end(), bytes.begin());
    putU32(bytes, 8, tileFormatVersion);
    putU32(bytes, 12, headerBytes);
    putU64(bytes, 16, header.dimensions.width);
    putU64(bytes, 24, header.dimensions.height);
    putU32(bytes, 32, tileSide);
    putU32(bytes, 36, entryBytes);
    putU64(bytes, 40, header.count);
    putU64(bytes, 48, header.indexOffset);
    putU64(bytes, 56, header.fileSize);
    putU32(bytes, 64, header.indexCrc);
    putU32(bytes, 68, completed);
    putU32(bytes, headerCrcOffset, crc32(cache::Bytes{bytes}.first(headerCrcOffset)));
    return bytes;
}

void encodeEntry(std::span<std::byte, entryBytes> bytes, const Entry &entry) noexcept
{
    putU64(bytes, 0, entry.key.x);
    putU64(bytes, 8, entry.key.y);
    putU64(bytes, 16, entry.length);
    putU32(bytes, 24, entry.rawCrc);
    putU32(bytes, 28, entry.countBytes);
}

bool keyLess(const TileKey &a, const TileKey &b) noexcept
{
    return a.y < b.y || (a.y == b.y && a.x < b.x);
}

Error fromIo(const cache::Error &error, Phase phase, std::optional<TileKey> key)
{
    auto code = ErrorCode::Io;
    switch (error.code) {
    case cache::ErrorCode::InvalidInput:
        if (phase == Phase::Create) code = ErrorCode::InvalidInput;
        break;
    case cache::ErrorCode::UnsupportedFormat: code = ErrorCode::UnsupportedVersion; break;
    case cache::ErrorCode::IncompleteCache: code = ErrorCode::Incomplete; break;
    case cache::ErrorCode::CorruptCache: code = ErrorCode::Corrupt; break;
    case cache::ErrorCode::ResourceExhausted: code = ErrorCode::ResourceExhausted; break;
    case cache::ErrorCode::Cancelled: code = ErrorCode::Cancelled; break;
    default: break;
    }
    return {code, phase, error.detail, key, error.offset, {}, error};
}

Result<Envelope> validateEnvelope(QIODevice &device, std::uint64_t fileSize, TileBudgets budgets,
                                  IoMetrics &metrics, const Cancel &cancel)
{
    if (cancel && cancel())
        return Error{ErrorCode::Cancelled, Phase::Header, QStringLiteral("Dataset validation cancelled"), {}, 0};
    if (fileSize < headerBytes)
        return Error{ErrorCode::Incomplete, Phase::Header, QStringLiteral("Truncated header"), {}, 0};
    if (fileSize > budgets.fileBytes)
        return Error{ErrorCode::BudgetExceeded, Phase::Header, QStringLiteral("Dataset exceeds the file budget"),
                     {}, 0, TileBudgetResource::File};

    HeaderBytes headerData;
    if (const auto status = cache::file::seek(device, 0); !status)
        return fromIo(status.error(), Phase::Header);
    if (const auto status = cache::file::readExact(device, headerData); !status)
        return fromIo(status.error(), Phase::Header);
    ++metrics.envelopeCalls;
    metrics.envelopeBytes += headerData.size();
    const auto decoded = decodeHeader(headerData, fileSize);
    if (const auto *error = std::get_if<Error>(&decoded)) return *error;
    const auto header = std::get<Header>(decoded);

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(headerData.data()),
                                static_cast<qsizetype>(headerData.size())));
    std::uint32_t indexCrc = 0;
    std::uint64_t payloadOffset = headerBytes;
    std::uint64_t sortPeakBytes = 0;
    Envelope envelope{header, {}, 0, {}};
    if (header.count != 0) {
        const auto storedBytes = cache::checked::multiply(header.count, sizeof(Entry));
        const std::uint64_t sortScratchBytes = header.count > 1 ? sizeof(Entry) : 0;
        // The read buffer is released before sortEntries uses its scratch entry.
        const auto minimumScratchBytes = std::max<std::uint64_t>(entryBytes, sortScratchBytes);
        if (!storedBytes || !cache::checked::memorySize(*storedBytes)
            || *storedBytes > static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())
            || *storedBytes > budgets.indexBytes || budgets.indexBytes - *storedBytes < minimumScratchBytes)
            return Error{ErrorCode::BudgetExceeded, Phase::Index,
                         QStringLiteral("Index entries and scratch exceed the index budget"),
                         {}, header.indexOffset, TileBudgetResource::Index};

        sortPeakBytes = *storedBytes + sortScratchBytes;
        const auto available = budgets.indexBytes - *storedBytes;
        const auto serializedSize = fileSize - header.indexOffset;
        const auto blockSize = static_cast<std::size_t>(std::min({maxIndexBlockBytes, serializedSize, available})
                                                        / entryBytes * entryBytes);
        try {
            envelope.size = static_cast<std::size_t>(header.count);
            envelope.entries = std::make_unique_for_overwrite<Entry[]>(envelope.size);
            metrics.peakIndexBytes = std::max(metrics.peakIndexBytes, *storedBytes);
            metrics.peakBufferBytes = metrics.peakIndexBytes;
            auto buffer = std::make_unique_for_overwrite<std::byte[]>(blockSize);
            metrics.peakIndexBytes = std::max(metrics.peakIndexBytes, *storedBytes + blockSize);
            metrics.peakBufferBytes = metrics.peakIndexBytes;
            if (const auto status = cache::file::seek(device, header.indexOffset); !status)
                return fromIo(status.error(), Phase::Index);

            std::size_t position = 0;
            std::uint64_t indexOffset = header.indexOffset;
            while (indexOffset < fileSize) {
                if (cancel && cancel())
                    return Error{ErrorCode::Cancelled, Phase::Index, QStringLiteral("Index validation cancelled"),
                                 {}, indexOffset};
                const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(blockSize, fileSize - indexOffset));
                const cache::MutableBytes block{buffer.get(), size};
                if (const auto status = cache::file::readExact(device, block); !status)
                    return fromIo(status.error(), Phase::Index);
                ++metrics.indexCalls;
                metrics.indexBytes += size;
                indexCrc = crc32(block, indexCrc);
                hash.addData(QByteArrayView(reinterpret_cast<const char *>(block.data()),
                                            static_cast<qsizetype>(block.size())));
                for (std::size_t i = 0; i < size; i += entryBytes) {
                    auto &entry = envelope.entries[position];
                    if (auto error = decodeEntry(block.subspan(i, entryBytes), header, payloadOffset,
                                                 indexOffset + i, entry))
                        return *error;
                    payloadOffset += entry.length;
                    ++position;
                }
                indexOffset += size;
            }
        } catch (const std::bad_alloc &) {
            return Error{ErrorCode::ResourceExhausted, Phase::Index,
                         QStringLiteral("Cannot allocate index buffers"), {}, header.indexOffset};
        }
    }
    if (indexCrc != header.indexCrc || payloadOffset != header.indexOffset)
        return Error{ErrorCode::Corrupt, Phase::Index, QStringLiteral("Index CRC or payload coverage mismatch"),
                     {}, header.indexOffset};
    if (cancel && cancel())
        return Error{ErrorCode::Cancelled, Phase::Index, QStringLiteral("Index validation cancelled"), {}, header.indexOffset};

    if (envelope.size > 1) {
        auto *const first = envelope.entries.get();
        auto *const end = first + envelope.size;
        metrics.peakIndexBytes = std::max(metrics.peakIndexBytes, sortPeakBytes);
        metrics.peakBufferBytes = metrics.peakIndexBytes;
        sortEntries(first, envelope.size);
        const auto *duplicate = std::adjacent_find(first, end, [](const Entry &a, const Entry &b) {
            return a.key.x == b.key.x && a.key.y == b.key.y;
        });
        if (duplicate != end)
            return Error{ErrorCode::Corrupt, Phase::Index, QStringLiteral("Duplicate stored tile key"),
                         duplicate->key, duplicate->offset};
        if (cancel && cancel())
            return Error{ErrorCode::Cancelled, Phase::Index, QStringLiteral("Index validation cancelled"),
                         {}, header.indexOffset};
    }
    metrics.storedTiles = header.count;
    envelope.fingerprint.fileSize = fileSize;
    std::memcpy(envelope.fingerprint.envelopeSha256.data(), hash.resultView().data(),
                envelope.fingerprint.envelopeSha256.size());
    return envelope;
}

} // namespace cadcontour::density::detail

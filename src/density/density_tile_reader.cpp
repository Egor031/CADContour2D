#include "density_tile_format.h"
#include "density_zlib.h"

#include <QFile>

#include <algorithm>
#include <limits>
#include <new>

namespace cadcontour::density {
namespace {

using detail::Entry;

Error payloadError(ErrorCode code, QString detail, TileKey key, const Entry *entry)
{
    return {code, Phase::Payload, std::move(detail), key,
            entry ? std::optional{entry->offset} : std::nullopt};
}

Status decodePayload(cache::MutableBytes compressed, cache::MutableBytes raw, const Entry &entry,
                     detail::ZlibBudget &budget)
{
    constexpr auto maxRawBytes = tileSide * tileSide * sizeof(std::uint64_t);
    static_assert(detail::compressedBound(maxRawBytes) <= std::numeric_limits<uInt>::max());

    z_stream stream{};
    budget.install(stream);
    auto code = inflateInit(&stream);
    bool exactLength = false;
    if (code == Z_OK) {
        stream.next_in = reinterpret_cast<Bytef *>(compressed.data());
        stream.avail_in = static_cast<uInt>(compressed.size());
        stream.next_out = reinterpret_cast<Bytef *>(raw.data());
        stream.avail_out = static_cast<uInt>(raw.size());
        code = inflate(&stream, Z_FINISH);
        exactLength = stream.avail_in == 0 && stream.avail_out == 0;
        const auto endCode = inflateEnd(&stream);
        if (code == Z_STREAM_END && endCode != Z_OK)
            code = endCode;
    }
    if (code == Z_MEM_ERROR)
        return payloadError(budget.limitExceeded() ? ErrorCode::BudgetExceeded : ErrorCode::ResourceExhausted,
                            QStringLiteral("Cannot allocate zlib decoder workspace"), entry.key, &entry);
    if (code != Z_STREAM_END || !exactLength)
        return payloadError(ErrorCode::Corrupt, QStringLiteral("Invalid zlib stream or decoded size"), entry.key, &entry);
    if (detail::crc32(raw) != entry.rawCrc)
        return payloadError(ErrorCode::Corrupt, QStringLiteral("Tile CRC mismatch"), entry.key, &entry);
    return {};
}

} // namespace

struct TileReader::Impl {
    const Entry *find(TileKey key) const noexcept
    {
        if (envelope.size == 0) return nullptr;
        const auto *const begin = envelope.entries.get();
        const auto *const end = begin + envelope.size;
        const auto *const entry = std::lower_bound(begin, end, key, [](const Entry &value, TileKey target) {
            return detail::keyLess(value.key, target);
        });
        return entry != end && entry->key == key ? entry : nullptr;
    }

    std::unique_ptr<QFile> file;
    QIODevice *device;
    TileBudgets budgets;
    IoMetrics metrics;
    detail::Envelope envelope{};
};

TileReader::TileReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TileReader::~TileReader() = default;

Result<std::unique_ptr<TileReader>> TileReader::open(const QString &path, TileBudgets budgets, const Cancel &cancel)
{
    if (path.isEmpty())
        return Error{ErrorCode::InvalidInput, Phase::Header, QStringLiteral("Dataset path is empty")};
    try {
        auto file = std::make_unique<QFile>(path);
        if (!file->open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            return Error{ErrorCode::Io, Phase::Header, file->errorString()};
        IoMetrics metrics;
        return openFile(std::move(file), budgets, cancel, metrics);
    } catch (const std::bad_alloc &) {
        return Error{ErrorCode::ResourceExhausted, Phase::Header, QStringLiteral("Cannot allocate dataset reader")};
    }
}

Result<std::unique_ptr<TileReader>> TileReader::openProtected(
    std::unique_ptr<QFile> file, TileBudgets budgets, const Cancel &cancel, IoMetrics *openMetrics)
{
    IoMetrics localMetrics;
    auto &metrics = openMetrics ? *openMetrics : localMetrics;
    metrics = {};
    if (!file || file->openMode() != (QIODevice::ReadOnly | QIODevice::Unbuffered))
        return Error{ErrorCode::InvalidInput, Phase::Header, QStringLiteral("Open requires an unbuffered read-only file")};
    return openFile(std::move(file), budgets, cancel, metrics);
}

Result<std::unique_ptr<TileReader>> TileReader::openFile(
    std::unique_ptr<QFile> file, TileBudgets budgets, const Cancel &cancel, IoMetrics &metrics)
{
    const auto size = cache::file::size(*file);
    if (!size) return detail::fromIo(size.error(), Phase::Header);
    auto opened = openDevice(*file, size.value(), budgets, cancel, metrics);
    if (auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened))
        (*reader)->impl_->file = std::move(file);
    return opened;
}

Result<std::unique_ptr<TileReader>> TileReader::openDevice(
    QIODevice &device, std::uint64_t size, TileBudgets budgets, const Cancel &cancel, IoMetrics &metrics)
{
    try {
        auto envelope = detail::validateEnvelope(device, size, budgets, metrics, cancel);
        if (auto *error = std::get_if<Error>(&envelope)) return std::move(*error);
        auto impl = std::make_unique<Impl>(
            Impl{{}, &device, budgets, metrics, std::get<detail::Envelope>(std::move(envelope))});
        return std::unique_ptr<TileReader>(new TileReader(std::move(impl)));
    } catch (const std::bad_alloc &) {
        return Error{ErrorCode::ResourceExhausted, Phase::Header, QStringLiteral("Cannot allocate dataset reader")};
    }
}

Status TileReader::validateContents(QIODevice &device, std::uint64_t size,
    TileDimensions dimensions, const DensityFileFingerprint &fingerprint,
    TileBudgets budgets, std::uint64_t workingBytes, bool readPayloads, const Cancel &cancel,
    IoMetrics &metrics, std::uint64_t &decodedKeys)
{
    metrics = {};
    decodedKeys = 0;
    budgets.indexBytes = std::min(budgets.indexBytes, workingBytes);
    auto opened = openDevice(device, size, budgets, cancel, metrics);
    if (auto *error = std::get_if<Error>(&opened)) return std::move(*error);
    auto &reader = *std::get<std::unique_ptr<TileReader>>(opened);
    if (reader.dimensions() != dimensions || reader.fingerprint() != fingerprint)
        return Error{ErrorCode::Corrupt, Phase::Header,
            QStringLiteral("Density Map dimensions or envelope fingerprint differ from the binding")};
    if (!readPayloads) return {};
    const auto indexBytes = reader.storedTileCount() * sizeof(Entry);
    reader.impl_->budgets.codecBytes = std::min(budgets.codecBytes, workingBytes - indexBytes);
    for (std::size_t i = 0; i < reader.storedTileCount(); ++i) {
        const auto tile = reader.read(*reader.storedKey(i), i, cancel);
        metrics = reader.metrics();
        metrics.peakBufferBytes = std::max(metrics.peakBufferBytes, indexBytes + metrics.peakCodecBytes);
        if (const auto *error = std::get_if<Error>(&tile)) return *error;
        ++decodedKeys;
    }
    return {};
}

TileDimensions TileReader::dimensions() const noexcept { return impl_->envelope.header.dimensions; }
DensityFileFingerprint TileReader::fingerprint() const noexcept { return impl_->envelope.fingerprint; }
const IoMetrics &TileReader::metrics() const noexcept { return impl_->metrics; }
std::size_t TileReader::storedTileCount() const noexcept { return impl_->envelope.size; }

std::optional<TileKey> TileReader::storedKey(std::size_t ordinal) const noexcept
{
    if (ordinal >= impl_->envelope.size) return {};
    return impl_->envelope.entries[ordinal].key;
}

Result<TileCounts> TileReader::read(TileKey key, const Cancel &cancel)
{
    return read(key, std::nullopt, cancel);
}

Result<TileCounts> TileReader::read(TileKey key, std::optional<std::size_t> ordinal, const Cancel &cancel)
{
    const auto shape = detail::shape(dimensions(), key);
    if (!shape)
        return payloadError(ErrorCode::InvalidKey, QStringLiteral("Tile key outside grid"), key, nullptr);
    const auto *entry = ordinal ? &impl_->envelope.entries[*ordinal] : impl_->find(key);
    if (cancel && cancel())
        return payloadError(ErrorCode::Cancelled, QStringLiteral("Tile read cancelled"), key, entry);

    // Both axes are bounded by tileSide, and each validated index entry has a bounded length.
    const auto cells = static_cast<std::size_t>(shape->width * shape->height);
    const auto countBytes = cells * sizeof(std::uint64_t);
    const auto rawBytes = entry ? cells * entry->countBytes : 0;
    const auto compressedBytes = entry ? static_cast<std::size_t>(entry->length) : 0;
    const auto encodedBytes = rawBytes + compressedBytes;
    if (countBytes + encodedBytes > impl_->budgets.codecBytes)
        return payloadError(ErrorCode::BudgetExceeded, QStringLiteral("Tile buffers exceed the codec budget"), key, entry);

    try {
        TileCounts result{*shape, std::vector<std::uint64_t>(cells)};
        const auto resultBytes = result.counts.capacity() * sizeof(std::uint64_t);
        auto &metrics = impl_->metrics;
        metrics.peakCodecBytes = std::max<std::uint64_t>(metrics.peakCodecBytes, resultBytes);
        if (resultBytes > impl_->budgets.codecBytes - encodedBytes)
            return payloadError(ErrorCode::BudgetExceeded, QStringLiteral("Tile buffers exceed the codec budget"), key, entry);
        if (!entry) return Result<TileCounts>{std::move(result)};

        auto compressed = std::make_unique_for_overwrite<std::byte[]>(compressedBytes);
        metrics.peakCodecBytes = std::max<std::uint64_t>(metrics.peakCodecBytes, resultBytes + compressedBytes);
        auto raw = std::make_unique_for_overwrite<std::byte[]>(rawBytes);
        detail::ZlibBudget workspace(impl_->budgets.codecBytes, resultBytes + encodedBytes, metrics.peakCodecBytes);
        if (const auto status = cache::file::seek(*impl_->device, entry->offset); !status)
            return detail::fromIo(status.error(), Phase::Payload, key);
        if (const auto status = cache::file::readExact(*impl_->device, {compressed.get(), compressedBytes}); !status)
            return detail::fromIo(status.error(), Phase::Payload, key);
        ++metrics.payloadCalls;
        metrics.payloadBytes += compressedBytes;
        if (cancel && cancel())
            return payloadError(ErrorCode::Cancelled, QStringLiteral("Tile read cancelled"), key, entry);
        if (const auto error = decodePayload({compressed.get(), compressedBytes}, {raw.get(), rawBytes}, *entry, workspace))
            return *error;

        const cache::Bytes bytes{raw.get(), rawBytes};
        for (std::size_t i = 0; i < cells; ++i) {
            const auto offset = i * entry->countBytes;
            result.counts[i] = entry->countBytes == 4 ? *cache::binary::getU32(bytes, offset)
                                                     : *cache::binary::getU64(bytes, offset);
        }
        if (cancel && cancel())
            return payloadError(ErrorCode::Cancelled, QStringLiteral("Tile read cancelled"), key, entry);
        return Result<TileCounts>{std::move(result)};
    } catch (const std::bad_alloc &) {
        return payloadError(ErrorCode::ResourceExhausted, QStringLiteral("Cannot allocate tile buffers"), key, entry);
    }
}

} // namespace cadcontour::density

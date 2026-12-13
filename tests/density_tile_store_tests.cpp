#include "density/density_tile_store.h"
#include "cache_file_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <span>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace cadcontour::density {
class TileWriterTestAccess {
public:
    static cache::StagedFile &stage(TileWriter &writer) { return *writer.stagedFile(); }
};
} // namespace cadcontour::density

using namespace cadcontour::density;

namespace {

constexpr std::uint64_t maxNarrow = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t maxCount = std::numeric_limits<std::uint64_t>::max();
constexpr TileBudgets budgets{8'000'000, 8'000'000, 64'000'000};
constexpr qsizetype headerBytes = 80;
constexpr qsizetype indexEntryBytes = 32;
constexpr std::uint64_t fixtureTileSide = 256;
constexpr qsizetype versionField = 8;
constexpr qsizetype widthField = 16;
constexpr qsizetype countField = 40;
constexpr qsizetype indexOffsetField = 48;
constexpr qsizetype fileSizeField = 56;
constexpr qsizetype indexCrcField = 64;
constexpr qsizetype completionField = 68;
constexpr qsizetype reservedField = 72;
constexpr qsizetype headerCrcField = 76;
constexpr qsizetype entryLengthField = 16;
constexpr qsizetype entryRawCrcField = 24;
constexpr qsizetype entryEncodingField = 28;

// Test-side byte codec. Do not share production layout or endian helpers here.
void putLittle(QByteArray &bytes, qsizetype offset, std::uint64_t value, unsigned width)
{
    for (unsigned index = 0; index < width; ++index) {
        bytes[offset + index] = static_cast<char>(value & 0xFFU);
        value >>= 8;
    }
}

std::uint64_t getLittle(const QByteArray &bytes, qsizetype offset, unsigned width)
{
    std::uint64_t value = 0;
    for (unsigned index = 0; index < width; ++index) {
        const auto byte = static_cast<unsigned char>(bytes.at(offset + index));
        value |= static_cast<std::uint64_t>(byte) << (8 * index);
    }
    return value;
}

std::uint32_t checksum(const QByteArray &bytes)
{
    return static_cast<std::uint32_t>(
        crc32(0, reinterpret_cast<const Bytef *>(bytes.constData()), static_cast<uInt>(bytes.size())));
}

void flipByte(QByteArray &bytes, qsizetype offset)
{
    bytes[offset] = static_cast<char>(static_cast<unsigned char>(bytes.at(offset)) ^ 0x01U);
}

QByteArray countBytes(std::span<const std::uint64_t> counts, unsigned width)
{
    QByteArray result(static_cast<qsizetype>(counts.size() * width), '\0');
    qsizetype offset = 0;
    for (const auto count : counts) {
        putLittle(result, offset, count, width);
        offset += width;
    }
    return result;
}

QByteArray encodeStream(const QByteArray &raw)
{
    const auto rawSize = static_cast<uLong>(raw.size());
    uLongf compressedSize = compressBound(rawSize);
    QByteArray result(static_cast<qsizetype>(compressedSize), '\0');
    const auto status = compress2(reinterpret_cast<Bytef *>(result.data()), &compressedSize,
                                  reinterpret_cast<const Bytef *>(raw.constData()), rawSize,
                                  Z_NO_COMPRESSION);
    EXPECT_EQ(status, Z_OK);
    result.resize(static_cast<qsizetype>(compressedSize));
    return result;
}

QByteArray decodeStream(const QByteArray &stream, qsizetype rawSize)
{
    QByteArray raw(rawSize, '\0');
    auto compressedSize = static_cast<uLong>(stream.size());
    auto outputSize = static_cast<uLongf>(rawSize);
    const auto status = uncompress2(reinterpret_cast<Bytef *>(raw.data()), &outputSize,
                                    reinterpret_cast<const Bytef *>(stream.constData()), &compressedSize);
    EXPECT_EQ(status, Z_OK);
    EXPECT_EQ(compressedSize, static_cast<uLong>(stream.size()));
    EXPECT_EQ(outputSize, static_cast<uLongf>(rawSize));
    return raw;
}

bool writeFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        ADD_FAILURE() << "Cannot open the fixture file";
        return {};
    }
    return file.readAll();
}

QStringList artifacts(const QTemporaryDir &directory)
{
    return QDir(directory.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
}

void repairHeaderCrc(QByteArray &bytes)
{
    putLittle(bytes, headerCrcField, checksum(bytes.first(headerCrcField)), 4);
}

void repairIndexAndHeaderCrc(QByteArray &bytes, qsizetype indexOffset)
{
    putLittle(bytes, indexCrcField, checksum(bytes.sliced(indexOffset)), 4);
    repairHeaderCrc(bytes);
}

struct FixtureTile {
    TileKey key;
    unsigned encoding;
    std::uint32_t rawCrc;
    QByteArray stream;
};

FixtureTile makeFixtureTile(TileKey key, unsigned encoding, const QByteArray &raw)
{
    return {key, encoding, checksum(raw), encodeStream(raw)};
}

QByteArray makeFixture(TileDimensions dimensions, std::span<const FixtureTile> tiles)
{
    QByteArray bytes(headerBytes, '\0');
    QByteArray index(static_cast<qsizetype>(tiles.size()) * indexEntryBytes, '\0');
    qsizetype entry = 0;
    for (const auto &tile : tiles) {
        putLittle(index, entry, tile.key.x, 8);
        putLittle(index, entry + 8, tile.key.y, 8);
        putLittle(index, entry + entryLengthField, static_cast<std::uint64_t>(tile.stream.size()), 8);
        putLittle(index, entry + entryRawCrcField, tile.rawCrc, 4);
        putLittle(index, entry + entryEncodingField, tile.encoding, 4);
        bytes.append(tile.stream);
        entry += indexEntryBytes;
    }
    const auto indexOffset = bytes.size();
    bytes.append(index);
    bytes.replace(0, 8, "PC2DDENS");
    putLittle(bytes, versionField, 1, 4);
    putLittle(bytes, 12, headerBytes, 4);
    putLittle(bytes, widthField, dimensions.width, 8);
    putLittle(bytes, 24, dimensions.height, 8);
    putLittle(bytes, 32, fixtureTileSide, 4);
    putLittle(bytes, 36, indexEntryBytes, 4);
    putLittle(bytes, countField, tiles.size(), 8);
    putLittle(bytes, indexOffsetField, static_cast<std::uint64_t>(indexOffset), 8);
    putLittle(bytes, fileSizeField, static_cast<std::uint64_t>(bytes.size()), 8);
    putLittle(bytes, completionField, 1, 4);
    repairIndexAndHeaderCrc(bytes, indexOffset);
    return bytes;
}

QByteArray fingerprintBytes(const cadcontour::DensityFileFingerprint &fingerprint)
{
    return QByteArray(reinterpret_cast<const char *>(fingerprint.envelopeSha256.data()),
                      fingerprint.envelopeSha256.size());
}

TileDimensions shapeOf(TileDimensions dimensions, TileKey key)
{
    return {std::min(fixtureTileSide, dimensions.width - key.x * fixtureTileSide),
            std::min(fixtureTileSide, dimensions.height - key.y * fixtureTileSide)};
}

std::vector<std::uint64_t> tileValues(TileDimensions shape, std::uint64_t value = 0)
{
    return std::vector<std::uint64_t>(static_cast<std::size_t>(shape.width * shape.height), value);
}

template<class Value>
void expectError(const Result<Value> &result, ErrorCode code)
{
    const auto *error = std::get_if<Error>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->detail.toStdString();
}

void expectError(const Status &result, ErrorCode code)
{
    ASSERT_TRUE(result);
    EXPECT_EQ(result->code, code) << result->detail.toStdString();
}

void expectTile(TileReader &reader, TileKey key, TileDimensions shape,
                const std::vector<std::uint64_t> &expected)
{
    const auto result = reader.read(key);
    const auto *tile = std::get_if<TileCounts>(&result);
    ASSERT_NE(tile, nullptr) << std::get<Error>(result).detail.toStdString();
    EXPECT_EQ(tile->shape.width, shape.width);
    EXPECT_EQ(tile->shape.height, shape.height);
    EXPECT_EQ(tile->counts, expected);
}

void expectStoredKey(const TileReader &reader, std::size_t index, TileKey expected)
{
    const auto key = reader.storedKey(index);
    ASSERT_TRUE(key);
    EXPECT_EQ(key->x, expected.x);
    EXPECT_EQ(key->y, expected.y);
}

cadcontour::cache::Status failFlush(QFileDevice &)
{
    namespace cache = cadcontour::cache;
    return cache::makeError(cache::ErrorCode::FlushFailed, cache::Phase::FileIO, cache::Operation::Flush,
                     QStringLiteral("Injected density tile flush failure"));
}

} // namespace

TEST(DensityTileStore, OpensIndependentlyEncodedWideAndMissingTiles)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("test.density"));
    const std::array<std::uint64_t, 4> expected{0, maxNarrow, maxNarrow + 1, maxCount};
    const std::array tiles{makeFixtureTile({1, 1}, 8, countBytes(expected, 8))};
    ASSERT_TRUE(writeFile(path, makeFixture({258, 258}, tiles)));

    auto opened = TileReader::open(path, budgets);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
    EXPECT_EQ((*reader)->dimensions().width, 258u);
    EXPECT_EQ((*reader)->dimensions().height, 258u);
    EXPECT_EQ((*reader)->storedTileCount(), 1u);
    expectStoredKey(**reader, 0, {1, 1});
    EXPECT_FALSE((*reader)->storedKey(1));
    EXPECT_EQ((*reader)->metrics().indexBytes, 32u);
    EXPECT_EQ((*reader)->metrics().payloadBytes, 0u);
    expectTile(**reader, {0, 1}, {256, 2}, tileValues({256, 2}));
    EXPECT_EQ((*reader)->metrics().payloadBytes, 0u);
    EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
    expectTile(**reader, {1, 1}, {2, 2}, std::vector<std::uint64_t>(expected.begin(), expected.end()));
    EXPECT_EQ((*reader)->metrics().payloadBytes, static_cast<std::uint64_t>(tiles[0].stream.size()));
    EXPECT_EQ((*reader)->metrics().payloadCalls, 1u);
    expectError((*reader)->read({2, 1}), ErrorCode::InvalidKey);
}

TEST(DensityTileStore, WriterPreservesGroupOrderAndReaderUsesSortedKeys)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("groups.density"));
    constexpr TileDimensions dimensions{1021, 1017};
    constexpr std::array<TileKey, 16> physicalOrder{{{0, 0}, {1, 0}, {0, 1}, {1, 1},
        {2, 0}, {3, 0}, {2, 1}, {3, 1}, {0, 2}, {1, 2}, {0, 3}, {1, 3},
        {2, 2}, {3, 2}, {2, 3}, {3, 3}}};
    auto created = TileWriter::create(path, dimensions, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr) << std::get<Error>(created).detail.toStdString();
    std::mt19937_64 random(6001);
    std::array<std::vector<std::uint64_t>, physicalOrder.size()> oracle;
    for (std::size_t index = 0; index < physicalOrder.size(); ++index) {
        const auto key = physicalOrder[index];
        auto &values = oracle[index];
        values = tileValues(shapeOf(dimensions, key));
        for (auto &value : values)
            value = (index == 15) ? random() : (random() & maxNarrow);
        values[0] = 0;
        values[1] = maxNarrow;
        if (index == 15) {
            values[2] = maxNarrow + 1;
            values[3] = maxCount;
        }
        ASSERT_FALSE((*writer)->append(key, values));
    }
    ASSERT_FALSE(QFile::exists(path));
    EXPECT_FALSE((*writer)->fingerprint());
    auto published = (*writer)->finish();
    auto *guard = std::get_if<cadcontour::cache::PublishedFile>(&published);
    ASSERT_NE(guard, nullptr) << std::get<Error>(published).detail.toStdString();
    EXPECT_EQ(guard->releaseToOwner(), path);
    EXPECT_TRUE(QFile::exists(path));

    // Decode the writer's file with local byte readers and zlib, independently of TileReader.
    const auto serialized = readFile(path);
    ASSERT_GE(serialized.size(), headerBytes);
    EXPECT_EQ(serialized.first(8), "PC2DDENS");
    EXPECT_EQ(getLittle(serialized, versionField, 4), 1u);
    EXPECT_EQ(getLittle(serialized, 12, 4), 80u);
    EXPECT_EQ(getLittle(serialized, widthField, 8), dimensions.width);
    EXPECT_EQ(getLittle(serialized, 24, 8), dimensions.height);
    EXPECT_EQ(getLittle(serialized, 32, 4), fixtureTileSide);
    EXPECT_EQ(getLittle(serialized, 36, 4), 32u);
    EXPECT_EQ(getLittle(serialized, countField, 8), oracle.size());
    EXPECT_EQ(getLittle(serialized, fileSizeField, 8), static_cast<std::uint64_t>(serialized.size()));
    EXPECT_EQ(getLittle(serialized, completionField, 4), 1u);
    EXPECT_EQ(getLittle(serialized, reservedField, 4), 0u);
    EXPECT_EQ(getLittle(serialized, headerCrcField, 4), checksum(serialized.first(headerCrcField)));
    const auto indexOffset = getLittle(serialized, indexOffsetField, 8);
    ASSERT_GE(indexOffset, static_cast<std::uint64_t>(headerBytes));
    ASSERT_EQ(indexOffset, static_cast<std::uint64_t>(serialized.size()) - oracle.size() * indexEntryBytes);
    const auto indexBytes = serialized.sliced(static_cast<qsizetype>(indexOffset));
    EXPECT_EQ(getLittle(serialized, indexCrcField, 4), checksum(indexBytes));
    const auto fingerprint = (*writer)->fingerprint();
    ASSERT_TRUE(fingerprint);
    EXPECT_EQ(fingerprint->fileSize, static_cast<std::uint64_t>(serialized.size()));
    EXPECT_EQ(fingerprintBytes(*fingerprint),
              QCryptographicHash::hash(serialized.first(headerBytes) + indexBytes, QCryptographicHash::Sha256));
    qsizetype payloadOffset = headerBytes;
    for (std::size_t index = 0; index < physicalOrder.size(); ++index) {
        SCOPED_TRACE(index);
        const auto entry = static_cast<qsizetype>(index) * indexEntryBytes;
        const auto key = physicalOrder[index];
        EXPECT_EQ(getLittle(indexBytes, entry, 8), key.x);
        EXPECT_EQ(getLittle(indexBytes, entry + 8, 8), key.y);
        const auto size = getLittle(indexBytes, entry + entryLengthField, 8);
        ASSERT_GT(size, 0u);
        ASSERT_LE(size, indexOffset - static_cast<std::uint64_t>(payloadOffset));
        const unsigned encoding = index == 15 ? 8 : 4;
        EXPECT_EQ(getLittle(indexBytes, entry + entryEncodingField, 4), encoding);
        const auto raw = countBytes(oracle[index], encoding);
        EXPECT_EQ(getLittle(indexBytes, entry + entryRawCrcField, 4), checksum(raw));
        const auto compressedSize = static_cast<qsizetype>(size);
        EXPECT_EQ(decodeStream(serialized.sliced(payloadOffset, compressedSize), raw.size()), raw);
        payloadOffset += compressedSize;
    }
    EXPECT_EQ(static_cast<std::uint64_t>(payloadOffset), indexOffset);
    EXPECT_EQ((*writer)->readbackMetrics().payloadBytes, 0u);
    EXPECT_EQ((*writer)->readbackMetrics().indexBytes, oracle.size() * indexEntryBytes);

    auto opened = TileReader::open(path, budgets);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
    EXPECT_EQ((*reader)->fingerprint(), *fingerprint);
    ASSERT_EQ((*reader)->storedTileCount(), oracle.size());
    for (std::size_t index = 0; index < physicalOrder.size(); ++index) {
        expectStoredKey(**reader, index, {index % 4, index / 4});
        expectTile(**reader, physicalOrder[index], shapeOf(dimensions, physicalOrder[index]), oracle[index]);
    }
}

TEST(DensityTileStore, ExplicitZeroBlocksOmitPayloadAndGuardDiscardsCompletedFile)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("zero.density"));
    auto created = TileWriter::create(path, {259, 261}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    const auto zeros = tileValues({3, 5});
    ASSERT_FALSE((*writer)->append({1, 1}, zeros));
    ASSERT_FALSE((*writer)->append({1, 1}, zeros));
    ASSERT_EQ(artifacts(directory).size(), 1);
    {
        auto published = (*writer)->finish();
        auto *guard = std::get_if<cadcontour::cache::PublishedFile>(&published);
        ASSERT_NE(guard, nullptr) << std::get<Error>(published).detail.toStdString();
        auto movedGuard = std::move(*guard);
        EXPECT_EQ(movedGuard.path(), path);
        EXPECT_EQ(artifacts(directory), QStringList{QStringLiteral("zero.density")});
        const auto serialized = readFile(path);
        EXPECT_EQ(serialized, makeFixture({259, 261}, {}));
        const auto fingerprint = (*writer)->fingerprint();
        ASSERT_TRUE(fingerprint);
        EXPECT_EQ(fingerprint->fileSize, static_cast<std::uint64_t>(headerBytes));
        EXPECT_EQ(fingerprintBytes(*fingerprint), QCryptographicHash::hash(serialized, QCryptographicHash::Sha256));

        auto opened = TileReader::open(path, budgets);
        auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
        ASSERT_NE(reader, nullptr);
        EXPECT_EQ((*reader)->fingerprint(), *fingerprint);
        EXPECT_EQ((*reader)->storedTileCount(), 0u);
        EXPECT_FALSE((*reader)->storedKey(0));
        expectTile(**reader, {1, 1}, {3, 5}, zeros);
        expectTile(**reader, {0, 0}, {256, 256}, tileValues({256, 256}));
        EXPECT_EQ((*reader)->metrics().payloadBytes, 0u);
        EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
    }
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, IndependentlyAddressesFourCornersAboveFlatOrdinalRange)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("huge.density"));
    constexpr std::uint64_t dimension = std::uint64_t{1} << 40;
    constexpr std::uint64_t lastTile = (std::uint64_t{1} << 32) - 1;
    constexpr std::array<TileKey, 4> corners{{{0, 0}, {lastTile, 0}, {0, lastTile}, {lastTile, lastTile}}};
    auto created = TileWriter::create(path, {dimension, dimension}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    auto counts = tileValues({256, 256});
    for (std::size_t index = 0; index < corners.size(); ++index) {
        counts[0] = index + 1;
        ASSERT_FALSE((*writer)->append(corners[index], counts));
    }
    auto published = (*writer)->finish();
    ASSERT_TRUE(std::holds_alternative<cadcontour::cache::PublishedFile>(published));
    auto opened = TileReader::open(path, budgets);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    EXPECT_EQ((*reader)->dimensions().width, dimension);
    EXPECT_EQ((*reader)->dimensions().height, dimension);
    EXPECT_EQ((*reader)->storedTileCount(), corners.size());
    for (std::size_t index = 0; index < corners.size(); ++index) {
        expectStoredKey(**reader, index, corners[index]);
        counts[0] = index + 1;
        expectTile(**reader, corners[index], {256, 256}, counts);
    }
    const auto readBytes = (*reader)->metrics().payloadBytes;
    counts[0] = 0;
    expectTile(**reader, {lastTile / 2, lastTile / 2}, {256, 256}, counts);
    EXPECT_EQ((*reader)->metrics().payloadBytes, readBytes);
    expectError((*reader)->read({lastTile + 1, 0}), ErrorCode::InvalidKey);
}

TEST(DensityTileStore, RejectsInvalidDimensionsTileKeyAndPartialTileSize)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("invalid-input.density"));
    expectError(TileWriter::create(path, {0, 3}, budgets), ErrorCode::InvalidInput);
    expectError(TileWriter::create(path, {3, 0}, budgets), ErrorCode::InvalidInput);
    EXPECT_TRUE(artifacts(directory).isEmpty());

    {
        auto created = TileWriter::create(path, {257, 259}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        const auto values = tileValues({1, 3}, 15);
        expectError((*writer)->append({maxCount, 1}, values), ErrorCode::InvalidKey);
    }
    EXPECT_TRUE(artifacts(directory).isEmpty());

    for (const std::size_t size : {0, 2, 4, 256 * 256}) {
        SCOPED_TRACE(size);
        auto created = TileWriter::create(path, {257, 259}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        const std::vector<std::uint64_t> values(size, 0);
        expectError((*writer)->append({1, 1}, values), ErrorCode::InvalidInput);
    }
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, DuplicateRecordedTileIsRejectedAndCannotBePublishedOnRetry)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("duplicate.density"));
    auto created = TileWriter::create(path, {1, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    ASSERT_FALSE((*writer)->append({0, 0}, std::array<std::uint64_t, 1>{42}));
    const auto duplicate = (*writer)->append({0, 0}, std::array<std::uint64_t, 1>{43});
    if (!duplicate) {
        expectError((*writer)->finish(), ErrorCode::Corrupt);
    } else {
        // A writer may detect a duplicate at append or defer to seal readback.
        EXPECT_TRUE(duplicate->code == ErrorCode::InvalidInput || duplicate->code == ErrorCode::Corrupt);
    }
    EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, RejectsUnsealedTruncatedAndChecksumDamagedHeader)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("envelope.density"));
    const auto valid = makeFixture({2, 5}, {});
    auto unsealed = valid;
    putLittle(unsealed, completionField, 0, 4);
    repairHeaderCrc(unsealed);
    ASSERT_TRUE(writeFile(path, unsealed));
    expectError(TileReader::open(path, budgets), ErrorCode::Incomplete);

    ASSERT_TRUE(writeFile(path, valid.first(headerBytes - 1)));
    expectError(TileReader::open(path, budgets), ErrorCode::Incomplete);

    auto badCrc = valid;
    flipByte(badCrc, widthField);
    ASSERT_TRUE(writeFile(path, badCrc));
    expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);

    badCrc = valid;
    flipByte(badCrc, versionField);
    ASSERT_TRUE(writeFile(path, badCrc));
    expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);
}

TEST(DensityTileStore, RejectsUnknownVersionAndInvalidHeaderFieldsWithValidChecksum)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("fields.density"));
    const auto valid = makeFixture({3, 5}, {});
    auto otherVersion = valid;
    putLittle(otherVersion, versionField, 2, 4);
    repairHeaderCrc(otherVersion);
    ASSERT_TRUE(writeFile(path, otherVersion));
    expectError(TileReader::open(path, budgets), ErrorCode::UnsupportedVersion);

    struct HeaderMutation { qsizetype offset; std::uint64_t value; unsigned width; };
    const std::array<HeaderMutation, 8> invalid{{
        {12, 72, 4}, {widthField, 0, 8}, {32, 255, 4}, {36, 16, 4},
        {countField, maxCount, 8}, {indexOffsetField, headerBytes - 1, 8},
        {fileSizeField, maxCount, 8}, {reservedField, 1, 4}}};
    for (const auto &mutation : invalid) {
        SCOPED_TRACE(mutation.offset);
        auto bytes = valid;
        putLittle(bytes, mutation.offset, mutation.value, mutation.width);
        repairHeaderCrc(bytes);
        ASSERT_TRUE(writeFile(path, bytes));
        expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);
    }
}

TEST(DensityTileStore, ChecksWholeIndexBeforeExposingAnOmittedKey)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("index.density"));
    const std::array<std::uint64_t, 1> values{42};
    const std::array tiles{makeFixtureTile({1, 1}, 4, countBytes(values, 4))};
    auto bytes = makeFixture({257, 257}, tiles);
    ASSERT_TRUE(writeFile(path, bytes));
    auto opened = TileReader::open(path, budgets);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    expectTile(**reader, {0, 0}, {256, 256}, tileValues({256, 256}));
    reader->reset();

    flipByte(bytes, bytes.size() - indexEntryBytes + entryRawCrcField);
    ASSERT_TRUE(writeFile(path, bytes));
    const auto corrupted = TileReader::open(path, budgets);
    expectError(corrupted, ErrorCode::Corrupt);
    EXPECT_FALSE(std::holds_alternative<std::unique_ptr<TileReader>>(corrupted));
}

TEST(DensityTileStore, RejectsChecksumCorrectInvalidIndexEntriesAndCoverage)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("coverage.density"));
    const std::array<std::uint64_t, 1> values{42};
    const std::array tiles{makeFixtureTile({1, 1}, 4, countBytes(values, 4))};
    const auto valid = makeFixture({257, 257}, tiles);
    const auto indexOffset = valid.size() - indexEntryBytes;
    const auto length = static_cast<std::uint64_t>(tiles[0].stream.size());
    struct EntryMutation { qsizetype offset; std::uint64_t value; unsigned width; };
    const std::array<EntryMutation, 8> invalid{{{0, 2, 8}, {8, maxCount, 8},
        {entryLengthField, 0, 8}, {entryLengthField, maxCount, 8},
        {entryLengthField, length - 1, 8}, {entryLengthField, length + 1, 8},
        {entryLengthField, 4 + 64 + 1, 8}, {entryEncodingField, 2, 4}}};
    for (const auto &mutation : invalid) {
        SCOPED_TRACE(::testing::Message() << mutation.offset << ":" << mutation.value);
        auto bytes = valid;
        putLittle(bytes, indexOffset + mutation.offset, mutation.value, mutation.width);
        repairIndexAndHeaderCrc(bytes, indexOffset);
        ASSERT_TRUE(writeFile(path, bytes));
        expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);
    }

    const std::array duplicate{tiles[0], tiles[0]};
    ASSERT_TRUE(writeFile(path, makeFixture({257, 257}, duplicate)));
    expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);

    // Neither a physical truncation nor an extra byte can masquerade as an omitted tile.
    ASSERT_TRUE(writeFile(path, valid.chopped(1)));
    expectError(TileReader::open(path, budgets), ErrorCode::Incomplete);
    ASSERT_TRUE(writeFile(path, valid + '\0'));
    expectError(TileReader::open(path, budgets), ErrorCode::Corrupt);
}

TEST(DensityTileStore, RejectsDamagedPayloadOnlyWhenThatTileIsRead)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("payload.density"));
    constexpr TileKey damagedKey{1, 1};
    const std::array<std::uint64_t, 4> expected{1, 0, 3, 4};
    const auto raw = countBytes(expected, 4);
    const auto original = makeFixtureTile(damagedKey, 4, raw);
    const auto goodCounts = tileValues({2, 256}, 101);
    const auto good = makeFixtureTile({1, 0}, 4, countBytes(goodCounts, 4));
    auto badChecksum = original;
    flipByte(badChecksum.stream, badChecksum.stream.size() - 1);
    auto truncated = original;
    truncated.stream.chop(1);
    auto trailingByte = original;
    trailingByte.stream.append('\0');
    auto secondStream = original;
    secondStream.stream.append(original.stream);
    auto shortOutput = original;
    shortOutput.stream = encodeStream(raw.chopped(4));
    auto longOutput = original;
    longOutput.stream = encodeStream(raw + raw.first(4));
    auto bitChangeInCounts = original;
    auto changedRaw = raw;
    flipByte(changedRaw, 0);
    bitChangeInCounts.stream = encodeStream(changedRaw);
    // The test fixes the index CRC and file sizes in every case. The counts-bit
    // case has a valid zlib checksum as well, so only the raw CRC can catch it.
    const std::array cases{std::pair{"zlib checksum", badChecksum},
        std::pair{"truncated stream", truncated}, std::pair{"trailing byte", trailingByte},
        std::pair{"second stream", secondStream}, std::pair{"short output", shortOutput},
        std::pair{"long output", longOutput}, std::pair{"count bytes CRC", bitChangeInCounts}};
    for (const auto &[name, bad] : cases) {
        SCOPED_TRACE(name);
        const std::array entries{bad, good};
        ASSERT_TRUE(writeFile(path, makeFixture({258, 258}, entries)));
        auto opened = TileReader::open(path, budgets);
        auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
        ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
        ASSERT_EQ((*reader)->storedTileCount(), 2u);
        EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
        expectTile(**reader, {0, 1}, {256, 2}, tileValues({256, 2}));
        EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
        expectStoredKey(**reader, 0, {1, 0});
        expectTile(**reader, {1, 0}, {2, 256}, goodCounts);
        EXPECT_EQ((*reader)->metrics().payloadCalls, 1u);
        EXPECT_EQ((*reader)->metrics().payloadBytes, static_cast<std::uint64_t>(good.stream.size()));
        expectStoredKey(**reader, 1, damagedKey);
        const auto read = (*reader)->read(damagedKey);
        const auto *error = std::get_if<Error>(&read);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->code, ErrorCode::Corrupt);
        EXPECT_EQ(error->phase, Phase::Payload);
        EXPECT_EQ(error->key, damagedKey);
        EXPECT_EQ(error->offset, static_cast<std::uint64_t>(headerBytes));
        expectTile(**reader, {1, 0}, {2, 256}, goodCounts);
    }
}

TEST(DensityTileStore, ProtectedOpenFingerprintsEnvelopeWithoutDecodingPayload)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("limited.density"));
    const std::array<std::uint64_t, 1> values{42};
    const auto tile = makeFixtureTile({1, 1}, 4, countBytes(values, 4));
    auto bytes = makeFixture({257, 257}, std::span{&tile, 1});
    const auto expected = QCryptographicHash::hash(bytes.first(headerBytes) + bytes.last(indexEntryBytes),
                                                   QCryptographicHash::Sha256);
    flipByte(bytes, headerBytes + tile.stream.size() - 1);
    ASSERT_TRUE(writeFile(path, bytes));

    auto file = std::make_unique<QFile>(path);
    ASSERT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    IoMetrics io;
    auto opened = TileReader::openProtected(std::move(file), {budgets.indexBytes, 0, budgets.fileBytes}, {}, &io);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
    EXPECT_EQ(fingerprintBytes((*reader)->fingerprint()), expected);
    EXPECT_EQ(io.envelopeBytes, headerBytes);
    EXPECT_EQ(io.indexBytes, indexEntryBytes);
    EXPECT_EQ(io.payloadCalls, 0u);
    EXPECT_EQ(io.payloadBytes, 0u);
    EXPECT_EQ(io.peakCodecBytes, 0u);
    reader->reset();

    file = std::make_unique<QFile>(path);
    ASSERT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    opened = TileReader::openProtected(std::move(file), budgets);
    reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
    expectError((*reader)->read({1, 1}), ErrorCode::Corrupt);
    expectTile(**reader, {0, 1}, {256, 1}, tileValues({256, 1}));
}

TEST(DensityTileStore, BudgetsRefuseIndexCodecAndOutputIncludingFutureIndex)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("budget.density"));
    auto limits = budgets;
    limits.fileBytes = headerBytes - 1;
    expectError(TileWriter::create(path, {1, 1}, limits), ErrorCode::BudgetExceeded);
    EXPECT_TRUE(artifacts(directory).isEmpty());

    const std::array<std::uint64_t, 1> values{42};
    const std::array tests{std::pair{TileBudgets{1, budgets.codecBytes, budgets.fileBytes}, Phase::Index},
        std::pair{TileBudgets{budgets.indexBytes, 1, budgets.fileBytes}, Phase::Payload},
        std::pair{TileBudgets{budgets.indexBytes, 100, budgets.fileBytes}, Phase::Payload},
        std::pair{TileBudgets{budgets.indexBytes, budgets.codecBytes, headerBytes + indexEntryBytes}, Phase::Append}};
    for (const auto &[budget, phase] : tests) {
        SCOPED_TRACE(static_cast<int>(phase));
        auto created = TileWriter::create(path, {1, 1}, budget);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        const auto appended = (*writer)->append({0, 0}, values);
        ASSERT_TRUE(appended);
        EXPECT_EQ(appended->code, ErrorCode::BudgetExceeded);
        EXPECT_EQ(appended->phase, phase);
        EXPECT_EQ((*writer)->metrics().payloadBytes, 0u);
        EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
        EXPECT_TRUE(artifacts(directory).isEmpty());
    }

    const std::array tiles{makeFixtureTile({0, 0}, 4, countBytes(values, 4))};
    const auto sealed = makeFixture({1, 1}, tiles);
    ASSERT_TRUE(writeFile(path, sealed));
    limits = budgets;
    limits.indexBytes = 1;
    expectError(TileReader::open(path, limits), ErrorCode::BudgetExceeded);
    limits = budgets;
    limits.fileBytes = static_cast<std::uint64_t>(sealed.size() - 1);
    expectError(TileReader::open(path, limits), ErrorCode::BudgetExceeded);
    limits = budgets;
    limits.codecBytes = 1;
    auto opened = TileReader::open(path, limits);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    expectError((*reader)->read({0, 0}), ErrorCode::BudgetExceeded);
    EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
}

TEST(DensityTileStore, FirstAppendFitsOneIndexEntry)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("first-index-entry.density"));
    const std::array<std::uint64_t, 1> counts{17};
    constexpr std::uint64_t entryStorageBytes = 40;
    auto limits = budgets;

    for (const auto indexBudget : {entryStorageBytes - 1, entryStorageBytes}) {
        SCOPED_TRACE(indexBudget);
        limits.indexBytes = indexBudget;
        auto created = TileWriter::create(path, {1, 1}, limits);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        const auto appended = (*writer)->append({0, 0}, counts);
        if (indexBudget < entryStorageBytes) {
            ASSERT_TRUE(appended);
            EXPECT_EQ(appended->code, ErrorCode::BudgetExceeded);
            EXPECT_EQ(appended->phase, Phase::Index);
            EXPECT_EQ((*writer)->metrics().peakIndexBytes, 0u);
            EXPECT_EQ((*writer)->metrics().payloadCalls, 0u);
            expectError((*writer)->finish(), ErrorCode::InvalidInput);
        } else {
            ASSERT_FALSE(appended);
            EXPECT_EQ((*writer)->metrics().peakIndexBytes, entryStorageBytes);
            EXPECT_EQ((*writer)->metrics().payloadCalls, 1u);
            const auto sealed = (*writer)->finish();
            const auto *error = std::get_if<Error>(&sealed);
            ASSERT_NE(error, nullptr);
            EXPECT_EQ(error->code, ErrorCode::BudgetExceeded);
            EXPECT_EQ(error->phase, Phase::Index);
        }
        EXPECT_TRUE(artifacts(directory).isEmpty());
    }
}

TEST(DensityTileStore, IndexGrowthBudgetIncludesBothOldAndNewStorage)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("index-growth.density"));
    constexpr TileDimensions dimensions{257, 1};
    const auto fullTile = tileValues({256, 1}, 42);
    auto limits = budgets;
    {
        auto created = TileWriter::create(path, dimensions, limits);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        ASSERT_FALSE((*writer)->append({0, 0}, fullTile));
        const auto firstAllocation = (*writer)->metrics().peakIndexBytes;
        ASSERT_GT(firstAllocation, 0u);
        limits.indexBytes = firstAllocation * 2;
    }
    EXPECT_TRUE(artifacts(directory).isEmpty());

    auto created = TileWriter::create(path, dimensions, limits);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    ASSERT_FALSE((*writer)->append({0, 0}, fullTile));
    const auto error = (*writer)->append({1, 0}, std::array<std::uint64_t, 1>{42});
    expectError(error, ErrorCode::BudgetExceeded);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->phase, Phase::Index);
    EXPECT_EQ((*writer)->metrics().payloadCalls, 1u);
    EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, IndexBudgetAtSealAndReadbackBoundaries)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("index-seal.density"));
    const std::vector<std::uint64_t> counts{42};
    constexpr std::uint64_t entryStorageBytes = 40;
    constexpr auto sealBytes = entryStorageBytes + 4096;
    constexpr auto readbackBytes = entryStorageBytes + indexEntryBytes;
    auto limits = budgets;

    for (const auto indexBudget : {sealBytes - 1, sealBytes}) {
        SCOPED_TRACE(indexBudget);
        limits.indexBytes = indexBudget;
        auto created = TileWriter::create(path, {1, 1}, limits);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        ASSERT_FALSE((*writer)->append({0, 0}, counts));
        EXPECT_EQ((*writer)->metrics().peakIndexBytes, entryStorageBytes);

        auto published = (*writer)->finish();
        if (indexBudget < sealBytes) {
            const auto *error = std::get_if<Error>(&published);
            ASSERT_NE(error, nullptr);
            EXPECT_EQ(error->code, ErrorCode::BudgetExceeded);
            EXPECT_EQ(error->phase, Phase::Index);
            EXPECT_EQ((*writer)->metrics().indexCalls, 0u);
            EXPECT_EQ((*writer)->metrics().peakIndexBytes, entryStorageBytes);
            EXPECT_FALSE(QFile::exists(path));
            EXPECT_TRUE(artifacts(directory).isEmpty());
            expectError((*writer)->finish(), ErrorCode::InvalidInput);
            continue;
        }

        ASSERT_TRUE(std::holds_alternative<cadcontour::cache::PublishedFile>(published));
        EXPECT_EQ((*writer)->metrics().peakIndexBytes, sealBytes);
        EXPECT_EQ((*writer)->readbackMetrics().peakIndexBytes, readbackBytes);
        EXPECT_EQ(artifacts(directory), QStringList{QStringLiteral("index-seal.density")});

        limits.indexBytes = readbackBytes - 1;
        expectError(TileReader::open(path, limits), ErrorCode::BudgetExceeded);
        limits.indexBytes = readbackBytes;
        auto opened = TileReader::open(path, limits);
        auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
        ASSERT_NE(reader, nullptr);
        EXPECT_EQ((*reader)->metrics().peakIndexBytes, readbackBytes);
        expectTile(**reader, {0, 0}, {1, 1}, counts);
    }
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, IndexBudgetIncludesSortingScratch)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("index-sort.density"));
    auto created = TileWriter::create(path, {257, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    const std::vector<std::uint64_t> edgeCounts{1};
    auto fullCounts = tileValues({256, 1});
    fullCounts.front() = 2;
    ASSERT_FALSE((*writer)->append({1, 0}, edgeCounts));
    ASSERT_FALSE((*writer)->append({0, 0}, fullCounts));
    auto published = (*writer)->finish();
    ASSERT_TRUE(std::holds_alternative<cadcontour::cache::PublishedFile>(published));

    constexpr std::uint64_t entryStorageBytes = 40;
    constexpr auto sortPeak = 3 * entryStorageBytes;
    EXPECT_EQ((*writer)->readbackMetrics().peakIndexBytes, 2 * (entryStorageBytes + indexEntryBytes));

    auto limits = budgets;
    limits.indexBytes = sortPeak - 1;
    auto rejected = TileReader::open(path, limits);
    const auto *error = std::get_if<Error>(&rejected);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::BudgetExceeded);
    EXPECT_EQ(error->phase, Phase::Index);

    limits.indexBytes = sortPeak;
    auto opened = TileReader::open(path, limits);
    auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    EXPECT_EQ((*reader)->metrics().peakIndexBytes, sortPeak);
    EXPECT_EQ((*reader)->metrics().indexCalls, 2u);
    EXPECT_EQ((*reader)->metrics().payloadCalls, 0u);
    ASSERT_EQ((*reader)->storedTileCount(), 2u);
    expectStoredKey(**reader, 0, {0, 0});
    expectStoredKey(**reader, 1, {1, 0});
    expectTile(**reader, {0, 0}, {256, 1}, fullCounts);
    expectTile(**reader, {1, 0}, {1, 1}, edgeCounts);
}

TEST(DensityTileStore, CancellationDuringAppendAbandonsPriorStagingAndNeverPublishes)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("cancel-append.density"));
    auto created = TileWriter::create(path, {512, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    const auto positive = tileValues({256, 1}, 42);
    ASSERT_FALSE((*writer)->append({0, 0}, positive));
    std::size_t cancelChecks = 0;
    expectError((*writer)->append({1, 0}, positive, [&] { return ++cancelChecks == 2; }), ErrorCode::Cancelled);
    EXPECT_EQ((*writer)->metrics().payloadCalls, 1u);
    EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, CancellationAfterReadbackAtPublishGateDeletesStaging)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("cancel-rename.density"));
    auto created = TileWriter::create(path, {1, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    ASSERT_FALSE((*writer)->append({0, 0}, std::array<std::uint64_t, 1>{42}));
    std::size_t checksAfterIndexRead = 0;
    auto published = (*writer)->finish([&] {
        // With one entry there is a checkpoint after the index read and a
        // separate one at the end of validation, immediately before rename.
        return (*writer)->readbackMetrics().indexCalls == 1 && ++checksAfterIndexRead == 2;
    });
    const auto *error = std::get_if<Error>(&published);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::Cancelled);
    EXPECT_EQ(error->phase, Phase::Publish);
    EXPECT_EQ((*writer)->readbackMetrics().indexBytes, 32u);
    EXPECT_FALSE((*writer)->fingerprint());
    EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

TEST(DensityTileStore, MetricsCountActuallyOverlappingBuffersAndEncodedWidths)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("resource-metrics.density"));
    auto created = TileWriter::create(path, {513, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    const auto narrow = tileValues({256, 1}, 42);
    ASSERT_FALSE((*writer)->append({0, 0}, narrow));
    const auto first = (*writer)->metrics();
    ASSERT_EQ(first.rawPayloadBytes, 256u * 4);
    EXPECT_EQ(first.peakBufferBytes, first.peakCodecBytes);

    ASSERT_FALSE((*writer)->append({1, 0}, narrow));
    const auto second = (*writer)->metrics();
    EXPECT_EQ(second.peakIndexBytes, 3 * first.peakIndexBytes);
    EXPECT_EQ(second.peakCodecBytes, first.peakCodecBytes);
    // At the codec peak, only the previous index is live. Growth happens
    // later, when the raw/compressed arrays remain but zlib workspace is gone.
    EXPECT_EQ(second.peakBufferBytes, second.peakCodecBytes + first.peakIndexBytes);

    ASSERT_FALSE((*writer)->append({2, 0}, std::array{maxNarrow + 1}));
    auto published = (*writer)->finish();
    auto *guard = std::get_if<cadcontour::cache::PublishedFile>(&published);
    ASSERT_NE(guard, nullptr);
    EXPECT_EQ((*writer)->metrics().rawPayloadBytes, 2u * 256 * 4 + 8);
    EXPECT_EQ((*writer)->metrics().storedTiles, 3u);
    const auto &readback = (*writer)->readbackMetrics();
    EXPECT_EQ(readback.peakBufferBytes, readback.peakIndexBytes);
    EXPECT_EQ(readback.storedTiles, 3u);
    EXPECT_FALSE(guard->discard());
    EXPECT_TRUE(guard->path().isEmpty());
    EXPECT_TRUE(artifacts(directory).isEmpty());
}

#ifdef _WIN32
TEST(DensityTileStore, FailedExplicitRemovalReportsOwnedPathAndPreservesPrimaryError)
{
    namespace cache = cadcontour::cache;
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("locked.density"));
    const auto lockDeletion = [](const QString &filePath) {
        return CreateFileW(reinterpret_cast<LPCWSTR>(filePath.utf16()), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    struct Lock {
        HANDLE handle;
        ~Lock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    };

    QString stage;
    {
        auto created = TileWriter::create(path, {1, 1}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        stage = TileWriterTestAccess::stage(**writer).temporaryPath();
        const Lock lock{lockDeletion(QDir::toNativeSeparators(stage))};
        ASSERT_NE(lock.handle, INVALID_HANDLE_VALUE) << GetLastError();
        const auto error = (*writer)->append({1, 0}, std::array<std::uint64_t, 1>{42});
        ASSERT_TRUE(error);
        EXPECT_EQ(error->code, ErrorCode::InvalidKey);
        ASSERT_TRUE(error->cleanup);
        EXPECT_EQ(error->cleanup->path, stage);
        EXPECT_EQ(error->cleanup->error.code, cache::ErrorCode::CleanupFailed);
        EXPECT_EQ(error->cleanup->error.operation, cache::Operation::Remove);
        EXPECT_TRUE(QFile::exists(stage));
        EXPECT_FALSE(QFile::exists(path));
        EXPECT_FALSE((*writer)->discard());
    }
    ASSERT_TRUE(QFile::remove(stage));

    {
        auto created = TileWriter::create(path, {1, 1}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        ASSERT_FALSE((*writer)->append({0, 0}, std::array<std::uint64_t, 1>{42}));
        auto published = (*writer)->finish();
        auto *guard = std::get_if<cache::PublishedFile>(&published);
        ASSERT_NE(guard, nullptr);
        const Lock lock{lockDeletion(QDir::toNativeSeparators(path))};
        ASSERT_NE(lock.handle, INVALID_HANDLE_VALUE) << GetLastError();
        const auto failure = guard->discard();
        ASSERT_TRUE(failure);
        EXPECT_EQ(failure->path, path);
        EXPECT_EQ(failure->error.code, cache::ErrorCode::CleanupFailed);
        EXPECT_TRUE(guard->path().isEmpty());
    }
    ASSERT_TRUE(QFile::remove(path));
    EXPECT_TRUE(artifacts(directory).isEmpty());
}
#endif

TEST(DensityTileStore, StagedWriteAndFlushFailuresAreTerminalAndCleanUp)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("io.density"));
    const std::array<std::uint64_t, 1> positive{42};
    {
        auto created = TileWriter::create(path, {257, 1}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        const auto first = tileValues({256, 1}, 12);
        ASSERT_FALSE((*writer)->append({0, 0}, first));
        cadcontour::cache::CacheFileTestAccess::close(TileWriterTestAccess::stage(**writer));
        const auto appended = (*writer)->append({1, 0}, positive);
        ASSERT_TRUE(appended);
        EXPECT_EQ(appended->code, ErrorCode::Io);
        EXPECT_EQ(appended->phase, Phase::Payload);
        ASSERT_TRUE(appended->io);
        EXPECT_EQ(appended->io->operation, cadcontour::cache::Operation::Write);
        EXPECT_FALSE(appended->cleanup);
        EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
        EXPECT_TRUE(artifacts(directory).isEmpty());
    }
    {
        auto created = TileWriter::create(path, {1, 1}, budgets);
        auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
        ASSERT_NE(writer, nullptr);
        ASSERT_FALSE((*writer)->append({0, 0}, positive));
        cadcontour::cache::CacheFileTestAccess::setFlush(TileWriterTestAccess::stage(**writer), failFlush);
        auto published = (*writer)->finish();
        const auto *error = std::get_if<Error>(&published);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->code, ErrorCode::Io);
        EXPECT_EQ(error->phase, Phase::Publish);
        EXPECT_EQ(error->detail, QStringLiteral("Injected density tile flush failure"));
        ASSERT_TRUE(error->io);
        EXPECT_EQ(error->io->code, cadcontour::cache::ErrorCode::FlushFailed);
        EXPECT_FALSE(error->cleanup);
        EXPECT_EQ((*writer)->readbackMetrics().envelopeCalls, 0u);
        EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
        EXPECT_TRUE(artifacts(directory).isEmpty());
    }
}

TEST(DensityTileStore, RenameRefusesExistingDestinationAndPreservesSentinel)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("sentinel.density"));
    auto created = TileWriter::create(path, {1, 1}, budgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    ASSERT_FALSE((*writer)->append({0, 0}, std::array<std::uint64_t, 1>{42}));
    const QByteArray sentinel("\1existing version\0\377", 19);
    ASSERT_TRUE(writeFile(path, sentinel));
    auto published = (*writer)->finish();
    const auto *error = std::get_if<Error>(&published);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::Io);
    EXPECT_EQ(error->phase, Phase::Publish);
    EXPECT_GT((*writer)->readbackMetrics().indexCalls, 0u);
    EXPECT_TRUE(std::holds_alternative<Error>((*writer)->finish()));
    EXPECT_EQ(readFile(path), sentinel);
    EXPECT_EQ(artifacts(directory), QStringList{QStringLiteral("sentinel.density")});
}

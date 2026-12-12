#include "cache/cache_writer.h"
#include "density/density_build.h"
#include "density/density_build_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <numeric>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using cache::Measurement;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr std::uint64_t oracleTileSide = 256;
constexpr double infinity = std::numeric_limits<double>::infinity();
constexpr cache::ResourceLimits cacheLimits{8 * mib, 64 * mib, 4};
constexpr TileBudgets readBudgets{8 * mib, 8 * mib, 64 * mib};
constexpr std::array<Measurement, 4> corners{{{0, 0, 1}, {513, 0}, {0, 515}, {513, 515}}};

static_assert(!std::is_copy_constructible_v<BuildProduct>);
static_assert(std::is_move_constructible_v<BuildProduct>);

BuildLimits limits()
{
    return {.memoryBytes = 64 * mib,
            .readerBytes = 4 * mib,
            .writerIndexBytes = 8 * mib,
            .writerCodecBytes = 4 * mib,
            .scratchBytes = 64 * mib,
            .outputBytes = 64 * mib,
            .scratchVolumeBytes = 128 * mib,
            .outputVolumeBytes = 128 * mib,
            .maxBoundaryComparisons = 1'000,
            .maxTemporaryFiles = 2,
            .maxOpenFiles = 2,
            .chunkRecords = 43};
}

bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        && file.write(contents) == contents.size() && file.flush();
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        ADD_FAILURE() << file.errorString().toStdString();
        return {};
    }
    return file.readAll();
}

QByteArray fingerprint(const QString &path)
{
    return QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256);
}

QStringList artifacts(const QString &path)
{
    return QDir(path).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
}

struct OpenedFileInfo {
    FILE_ID_INFO identity{};
    std::uint64_t bytes = 0;
};

std::optional<OpenedFileInfo> openedFileInfo(const QString &path, bool directory)
{
    const auto nativePath = QDir::toNativeSeparators(path).toStdWString();
    const auto handle = CreateFileW(nativePath.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        ADD_FAILURE() << "Cannot open " << path.toStdString() << ": " << error;
        return {};
    }
    const auto close = qScopeGuard([&] { CloseHandle(handle); });
    OpenedFileInfo info;
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &info.identity, sizeof(info.identity))
        || (!directory && !GetFileSizeEx(handle, &size))) {
        const auto error = GetLastError();
        ADD_FAILURE() << "Cannot inspect " << path.toStdString() << ": " << error;
        return {};
    }
    info.bytes = static_cast<std::uint64_t>(size.QuadPart);
    return info;
}

void expectIdentity(const FILE_ID_INFO &actual, const FILE_ID_INFO &expected)
{
    EXPECT_EQ(actual.VolumeSerialNumber, expected.VolumeSerialNumber);
    EXPECT_EQ(std::memcmp(actual.FileId.Identifier, expected.FileId.Identifier,
                          sizeof(actual.FileId.Identifier)), 0);
}

void createFixtureJunction(const QString &link, const QString &target)
{
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("CADCONTOUR_DENSITY_FIXTURE_LINK"), QDir::toNativeSeparators(link));
    environment.insert(QStringLiteral("CADCONTOUR_DENSITY_FIXTURE_TARGET"), QDir::toNativeSeparators(target));
    QProcess command;
    command.setProcessEnvironment(environment);
    command.setProgram(QDir(qEnvironmentVariable("SystemRoot")).filePath(QStringLiteral("System32/cmd.exe")));
    command.setNativeArguments(QStringLiteral(
        "/d /v:off /c mklink /J \"%CADCONTOUR_DENSITY_FIXTURE_LINK%\" \"%CADCONTOUR_DENSITY_FIXTURE_TARGET%\""));
    command.start();
    ASSERT_TRUE(command.waitForFinished()) << command.errorString().toStdString();
    ASSERT_EQ(command.exitStatus(), QProcess::NormalExit);
    ASSERT_EQ(command.exitCode(), 0) << command.readAllStandardError().toStdString();
}

void removeFixtureJunction(const QString &link)
{
    const auto path = QDir::toNativeSeparators(link).toStdWString();
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return;
    const auto removed = RemoveDirectoryW(path.c_str());
    const auto error = GetLastError();
    EXPECT_TRUE(removed) << "Cannot remove fixture junction: " << error;
}

void rebindEmptyDirectory(const QString &directory, const QString &retained, const QString &target)
{
    ASSERT_TRUE(artifacts(directory).isEmpty());
    const auto nativeDirectory = QDir::toNativeSeparators(directory).toStdWString();
    const auto nativeRetained = QDir::toNativeSeparators(retained).toStdWString();
    const auto moved = MoveFileExW(nativeDirectory.c_str(), nativeRetained.c_str(), 0);
    const auto error = GetLastError();
    ASSERT_TRUE(moved) << "Cannot move empty fixture directory: " << error;
    createFixtureJunction(directory, target);
}

const BuildProduct *expectProduct(const BuildResult &result)
{
    if (const auto *product = std::get_if<BuildProduct>(&result)) return product;
    ADD_FAILURE() << std::get<BuildError>(result).detail.toStdString();
    return nullptr;
}

void expectError(const BuildResult &result, BuildErrorCode code,
                 std::optional<BuildResource> resource = std::nullopt)
{
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->detail.toStdString();
    EXPECT_EQ(error->resource, resource) << error->detail.toStdString();
}

void expectScan(const BuildMetrics &metrics, const cache::PendingCache &saved)
{
    const auto &layout = saved.layout();
    const auto count = saved.metadata().pointCount;
    EXPECT_EQ(metrics.open.indexPages, 1u);
    EXPECT_EQ(metrics.open.pointPages, 0u);
    EXPECT_EQ(metrics.open.readBytes,
              cache::format::headerSize + cache::format::footerSize + cache::format::pageSize);
    EXPECT_EQ(metrics.scan.indexPages, 0u);
    EXPECT_EQ(metrics.scan.pointPages, layout.pointPages);
    EXPECT_EQ(metrics.scan.readBytes, layout.pointPages * cache::format::pageSize);
    EXPECT_EQ(metrics.pointPages, layout.pointPages);
    EXPECT_EQ(metrics.scan.returnedRecords, count);
    EXPECT_EQ(metrics.acceptedRecords, count);
    EXPECT_EQ(metrics.replayedRecords, count);
    EXPECT_EQ(metrics.storedCount, count);
    EXPECT_EQ(metrics.visitedGroups, metrics.occupiedGroups);
    EXPECT_EQ(metrics.scratchReadBytes, metrics.scratchWriteBytes);
    EXPECT_EQ(metrics.peakScratchBytes, metrics.scratchWriteBytes);
    EXPECT_GE(metrics.scratchWriteBytes, count * sizeof(std::uint32_t));
    EXPECT_EQ(metrics.peakTemporaryFiles, 2u);
    EXPECT_EQ(metrics.peakOpenFiles, 2u);
}

using Coordinate = std::pair<std::uint64_t, std::uint64_t>; // (Y, X)

TileDimensions expectedShape(TileDimensions raster, Coordinate key)
{
    return {std::min(oracleTileSide, raster.width - key.second * oracleTileSide),
            std::min(oracleTileSide, raster.height - key.first * oracleTileSide)};
}

class Oracle {
public:
    explicit Oracle(TileDimensions raster) : raster_(raster) {}

    void count(std::uint64_t x, std::uint64_t y)
    {
        const Coordinate key{y / oracleTileSide, x / oracleTileSide};
        auto &tile = tiles_[key];
        const auto shape = expectedShape(raster_, key);
        if (tile.empty()) tile.resize(static_cast<std::size_t>(shape.width * shape.height));
        ++tile[static_cast<std::size_t>((y % oracleTileSide) * shape.width + x % oracleTileSide)];
        ++total_;
    }

    void verify(const QString &path, std::optional<Coordinate> omitted = std::nullopt) const
    {
        auto opened = TileReader::open(path, readBudgets);
        const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
        ASSERT_NE(reader, nullptr) << std::get<Error>(opened).detail.toStdString();
        EXPECT_EQ((*reader)->dimensions(), raster_);
        ASSERT_EQ((*reader)->storedTileCount(), tiles_.size());
        std::uint64_t total = 0;
        std::size_t ordinal = 0;
        for (const auto &[key, counts] : tiles_) {
            SCOPED_TRACE(testing::Message() << "tile x=" << key.second << " y=" << key.first);
            const TileKey tileKey{key.second, key.first};
            ASSERT_EQ((*reader)->storedKey(ordinal++), tileKey);
            const auto payload = (*reader)->read(tileKey);
            const auto *tile = std::get_if<TileCounts>(&payload);
            ASSERT_NE(tile, nullptr) << std::get<Error>(payload).detail.toStdString();
            EXPECT_EQ(tile->shape, expectedShape(raster_, key));
            EXPECT_EQ(tile->counts, counts);
            total = std::accumulate(tile->counts.begin(), tile->counts.end(), total);
        }
        EXPECT_EQ(total, total_);
        if (!omitted) return;
        ASSERT_FALSE(tiles_.contains(*omitted));
        const auto reads = (*reader)->metrics().payloadCalls;
        const auto missing = (*reader)->read({omitted->second, omitted->first});
        const auto *tile = std::get_if<TileCounts>(&missing);
        ASSERT_NE(tile, nullptr) << std::get<Error>(missing).detail.toStdString();
        const auto shape = expectedShape(raster_, *omitted);
        EXPECT_EQ(tile->shape, shape);
        ASSERT_EQ(tile->counts.size(), shape.width * shape.height);
        EXPECT_TRUE(std::ranges::all_of(tile->counts, [](auto count) { return count == 0; }));
        EXPECT_EQ((*reader)->metrics().payloadCalls, reads);
    }

private:
    TileDimensions raster_;
    std::map<Coordinate, std::vector<std::uint64_t>> tiles_;
    std::uint64_t total_ = 0;
};

// Fixtures with binary-exact origins and cell=1 let the oracle enumerate rounded
// boundaries directly, independent of production validation/search and scratch addressing.
std::uint64_t linearIndex(double value, double origin, std::uint64_t cells)
{
    std::uint64_t index = 0;
    while (index + 1 < cells && value >= origin + static_cast<double>(index + 1)) ++index;
    return index;
}

void expectYDropInPhysicalOrder(const QString &path)
{
    const auto bytes = readFile(path);
    const auto little = [&bytes](qsizetype offset) {
        std::uint64_t value = 0;
        for (unsigned index = 0; index < 8; ++index)
            value |= std::uint64_t{static_cast<unsigned char>(bytes.at(offset + index))} << (8 * index);
        return value;
    };
    ASSERT_GE(bytes.size(), 80);
    const auto indexStart = little(48);
    const auto records = little(40);
    ASSERT_LE(indexStart, bytes.size());
    ASSERT_EQ(records * 32, static_cast<std::uint64_t>(bytes.size()) - indexStart);
    bool dropped = false;
    TileKey previous{};
    for (std::uint64_t index = 0; index < records; ++index) {
        const auto offset = static_cast<qsizetype>(indexStart + index * 32);
        const TileKey key{little(offset), little(offset + 8)};
        if (index && key.x / 2 > previous.x / 2 && key.y < previous.y) dropped = true;
        previous = key;
    }
    EXPECT_TRUE(dropped);
}

class DensityBuild : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(directory_.isValid());
        ASSERT_TRUE(QDir(directory_.path()).mkdir(QStringLiteral("scratch")));
        ASSERT_TRUE(writeFile(sentinel(), "neighbor"));
    }

    QString scratch() const { return directory_.filePath(QStringLiteral("scratch")); }
    QString sentinel() const { return QDir(scratch()).filePath(QStringLiteral("neighbor.tmp")); }
    QString output() const { return directory_.filePath(QStringLiteral("counts.d")); }
    QString cachePath() const { return directory_.filePath(QStringLiteral("points.cache")); }

    QString stagedDensityPath() const
    {
        const QDir directory(directory_.path());
        const auto files = directory.entryList({QStringLiteral(".pc2d-*.tmp")}, QDir::Files | QDir::Hidden);
        return files.size() == 1 ? directory.filePath(files.front()) : QString{};
    }

    cache::Result<cache::PendingCache> writeCache(std::span<const Measurement> input)
    {
        auto writer = cache::CacheWriter::create(cachePath(), cacheLimits, directory_.path());
        if (!writer) return writer.error();
        if (const auto appended = writer.value()->append(input); !appended) return appended.error();
        return writer.value()->finish();
    }

    BuildRequest request(const cache::PendingCache &saved) const
    {
        return {saved.path(), saved.metadata(), 1, scratch(), output(), limits()};
    }

    void expectClean(const QByteArray &digest, bool outputExists = false) const
    {
        EXPECT_EQ(fingerprint(cachePath()), digest);
        EXPECT_EQ(readFile(sentinel()), "neighbor");
        EXPECT_EQ(artifacts(scratch()), QStringList{QStringLiteral("neighbor.tmp")});
        auto expected = QStringList{QStringLiteral("points.cache"), QStringLiteral("scratch")};
        if (outputExists) expected.prepend(QStringLiteral("counts.d"));
        EXPECT_EQ(artifacts(directory_.path()), expected);
    }

    void expectRetry(const BuildRequest &input, const QByteArray &digest) const
    {
        {
            const auto result = buildDensityMap(input);
            const auto *product = expectProduct(result);
            ASSERT_NE(product, nullptr);
            EXPECT_EQ(product->pointCount, input.expected.pointCount);
            expectClean(digest, true);
        }
        expectClean(digest);
    }

    QTemporaryDir directory_;
};

TEST_F(DensityBuild, ExactCellsAcrossPagesChunksAndTileAndGroupBoundaries)
{
    constexpr ModelPoint origin{-1.5, -3.25};
    constexpr ModelPoint maximum{origin.x + 513, origin.y + 514.75};
    constexpr TileDimensions dimensions{513, 515};
    const Measurement repeated{origin.x + 9.75, origin.y + 12.25, 2};
    std::vector<Measurement> points(2 * cache::format::pointCapacity + 23, repeated);
    points.insert(points.end(), {{origin.x, origin.y}, {maximum.x, maximum.y},
                                 {origin.x, maximum.y}, {maximum.x, origin.y}});
    for (double index : {255., 256., 511., 512.}) {
        const double x = origin.x + index;
        const double y = origin.y + index;
        for (double neighbor : {-infinity, infinity}) {
            points.push_back({std::nextafter(x, neighbor), origin.y + 11.5});
            points.push_back({origin.x + 2.5, std::nextafter(y, neighbor)});
        }
        points.push_back({x, origin.y + 11.5});
        points.push_back({origin.x + 2.5, y});
    }
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    ASSERT_GT(saved.value().layout().pointPages, 2u);
    const auto digest = fingerprint(cachePath());

    auto input = request(saved.value());
    std::vector<BuildProgress> progress;
    const auto result = buildDensityMap(input, {[&](const BuildProgress &value) { progress.push_back(value); }, {}});
    const auto *product = expectProduct(result);
    ASSERT_NE(product, nullptr);
    EXPECT_EQ(product->cacheId, saved.value().metadata().id);
    EXPECT_EQ(product->pointCount, points.size());
    EXPECT_EQ(product->grid.width(), dimensions.width);
    EXPECT_EQ(product->grid.height(), dimensions.height);
    EXPECT_EQ(product->grid.origin().x, origin.x);
    EXPECT_EQ(product->grid.origin().y, origin.y);
    EXPECT_EQ(product->grid.minimum().x, origin.x);
    EXPECT_EQ(product->grid.minimum().y, origin.y);
    EXPECT_EQ(product->grid.maximum().x, maximum.x);
    EXPECT_EQ(product->grid.maximum().y, maximum.y);
    EXPECT_EQ(product->grid.cell(), input.cell);
    EXPECT_EQ(product->file.path(), output());
    EXPECT_EQ(product->metrics.occupiedGroups, 4u);
    expectScan(product->metrics, saved.value());
    EXPECT_GT(product->metrics.scratchWriteCalls, saved.value().layout().pointPages);
    EXPECT_GT(product->metrics.scratchReadCalls, saved.value().layout().pointPages);
    EXPECT_EQ(product->metrics.readback.envelopeBytes, 80u);
    EXPECT_EQ(product->metrics.readback.indexBytes, product->metrics.writer.storedTiles * 32);
    EXPECT_EQ(product->metrics.readback.payloadBytes, 0u);
    for (auto phase : {BuildPhase::Prepare, BuildPhase::Scan, BuildPhase::Replay, BuildPhase::Finalize}) {
        EXPECT_TRUE(std::ranges::any_of(progress, [phase](const auto &value) { return value.phase == phase; }));
    }
    EXPECT_TRUE(std::ranges::any_of(progress, [&](const auto &value) {
        return value.phase == BuildPhase::Scan && value.completed == points.size();
    }));
    EXPECT_TRUE(std::ranges::any_of(progress, [&](const auto &value) {
        return value.phase == BuildPhase::Replay && value.completed == product->metrics.occupiedGroups;
    }));

    Oracle oracle(dimensions);
    for (const auto point : points)
        oracle.count(linearIndex(point.x, origin.x, dimensions.width),
                     linearIndex(point.y, origin.y, dimensions.height));
    oracle.verify(output(), Coordinate{1, 2}); // partial width, omitted inside an occupied X group
    expectYDropInPhysicalOrder(output());
    expectClean(digest, true);
}

TEST_F(DensityBuild, CapturesInputsBeforeCallingBack)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    for (auto mutationPhase : {BuildPhase::Prepare, BuildPhase::Handoff}) {
        SCOPED_TRACE(static_cast<int>(mutationPhase));
        auto input = request(saved.value());
        bool mutated = false;
        const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
            if (progress.phase != mutationPhase || mutated) return;
            mutated = true;
            input.cachePath.clear();
            input.expected = {};
            input.cell = 0;
            input.scratchDirectory.clear();
            input.outputPath.clear();
            input.limits = {};
        }, {}});
        EXPECT_TRUE(mutated);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        EXPECT_EQ(product->cacheId, saved.value().metadata().id);
        EXPECT_EQ(product->pointCount, corners.size());
        EXPECT_EQ(product->grid.cell(), 1);
        EXPECT_EQ(product->file.path(), output());
        expectScan(product->metrics, saved.value());
        Oracle oracle({513, 515});
        for (const auto point : corners)
            oracle.count(linearIndex(point.x, 0, 513), linearIndex(point.y, 0, 515));
        oracle.verify(output());
        expectClean(digest, true);
    }
    expectClean(digest);
}

TEST_F(DensityBuild, ResolvesRelativePathsBeforeEitherCallback)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    QTemporaryDir other;
    ASSERT_TRUE(other.isValid());
    ASSERT_TRUE(QDir(other.path()).mkdir(QStringLiteral("scratch")));

    auto input = request(saved.value());
    const QDir origin(directory_.path());
    input.cachePath = origin.relativeFilePath(input.cachePath);
    input.scratchDirectory = origin.relativeFilePath(input.scratchDirectory);
    input.outputPath = origin.relativeFilePath(input.outputPath);
    const auto previous = QDir::currentPath();
    const auto restore = qScopeGuard([&] { EXPECT_TRUE(QDir::setCurrent(previous)); });

    for (const bool changeOnCancellationCheck : {false, true}) {
        SCOPED_TRACE(changeOnCancellationCheck);
        ASSERT_TRUE(QDir::setCurrent(origin.path()));
        bool moved = false;
        const auto move = [&] {
            if (!moved) moved = QDir::setCurrent(other.path());
        };
        bool wrote = false;
        const auto result = buildDensityMapForTest(input, {
            [&](const BuildProgress &progress) {
                if (!changeOnCancellationCheck && progress.phase == BuildPhase::Prepare) move();
            }, [&] {
                if (changeOnCancellationCheck) move();
                return false;
            }
        }, [&](cache::Operation operation, const QString &path) -> cache::Status {
            if (operation == cache::Operation::Write) {
                wrote = true;
                EXPECT_EQ(QFileInfo(path).absolutePath(), scratch());
            }
            return cache::success();
        });
        EXPECT_TRUE(moved);
        EXPECT_TRUE(wrote);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        EXPECT_EQ(product->file.path(), output());
        EXPECT_EQ(product->metrics.storedCount, corners.size());
        expectClean(digest, true);
        EXPECT_EQ(artifacts(other.path()), QStringList{QStringLiteral("scratch")});
        EXPECT_TRUE(artifacts(other.filePath(QStringLiteral("scratch"))).isEmpty());
    }
    expectClean(digest);
}

TEST_F(DensityBuild, DegenerateAxisAndGuardOwnership)
{
    const std::array<Measurement, 4> points{{{-2, 0}, {-2, 255.5}, {-2, 256}, {-2, 258.25}}};
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    expectRetry(input, digest);

    {
        auto result = buildDensityMap(input);
        ASSERT_NE(expectProduct(result), nullptr);
        auto &product = std::get<BuildProduct>(result);
        EXPECT_EQ(product.file.releaseToOwner(), output());
        EXPECT_TRUE(product.file.path().isEmpty());
    }
    expectClean(digest, true);
    Oracle oracle({1, 259});
    for (const auto point : points) oracle.count(0, linearIndex(point.y, 0, 259));
    oracle.verify(output());
}

TEST_F(DensityBuild, LogicalGroupRectangleCanExceedUint64)
{
    constexpr std::uint64_t size = std::uint64_t{1} << 42;
    constexpr double high = static_cast<double>(size);
    const std::array<Measurement, 4> points{{{0, 0}, {high, 0}, {0, high}, {high, high}}};
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    auto input = request(saved.value());
    input.limits.outputBytes = mib;
    input.limits.scratchBytes = 1024;
    input.limits.scratchVolumeBytes = 2 * mib;
    input.limits.outputVolumeBytes = 2 * mib;

    const auto result = buildDensityMap(input);
    const auto *product = expectProduct(result);
    ASSERT_NE(product, nullptr);
    EXPECT_EQ(product->grid.width(), size);
    EXPECT_EQ(product->grid.height(), size);
    expectScan(product->metrics, saved.value());
    EXPECT_EQ(product->metrics.occupiedGroups, 4u);
    EXPECT_EQ(product->metrics.writer.storedTiles, 4u);
    Oracle oracle({size, size});
    for (auto y : {std::uint64_t{0}, size - 1})
        for (auto x : {std::uint64_t{0}, size - 1}) oracle.count(x, y);
    oracle.verify(output(), Coordinate{1u << 25, 1u << 25});
}

TEST_F(DensityBuild, ChecksEachSnapshotFieldBitwiseOnOpen)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    const std::array<void (*)(cache::CacheMetadata &), 7> changes{{
        [](auto &meta) { meta.id.bytes[0] ^= std::byte{1}; },
        [](auto &meta) { ++meta.pointCount; },
        [](auto &meta) { meta.hasNonZeroZ = !meta.hasNonZeroZ; },
        [](auto &meta) {
            meta.bounds.minX = std::bit_cast<double>(
                std::bit_cast<std::uint64_t>(meta.bounds.minX) ^ (std::uint64_t{1} << 63));
        },
        [](auto &meta) { meta.bounds.minY = std::nextafter(meta.bounds.minY, infinity); },
        [](auto &meta) { meta.bounds.maxX = std::nextafter(meta.bounds.maxX, infinity); },
        [](auto &meta) { meta.bounds.maxY = std::nextafter(meta.bounds.maxY, infinity); },
    }};
    for (std::size_t change = 0; change < changes.size(); ++change) {
        SCOPED_TRACE(change);
        auto mismatch = input;
        changes[change](mismatch.expected);
        expectError(buildDensityMap(mismatch), BuildErrorCode::SnapshotMismatch);
        expectClean(digest);
    }
    expectRetry(input, digest);
}

TEST_F(DensityBuild, DistinguishesEmptyMissingAndInvalidInput)
{
    auto saved = writeCache({});
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    expectError(buildDensityMap(input), BuildErrorCode::EmptyCache);
    auto missing = input;
    missing.cachePath = directory_.filePath(QStringLiteral("absent.cache"));
    expectError(buildDensityMap(missing), BuildErrorCode::MissingCache);
    expectClean(digest);
}

TEST_F(DensityBuild, RejectsInvalidOutputNamesBeforeScan)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());

    for (const auto &name : {QStringLiteral("new?.dct"), QStringLiteral("file:dct"),
                             QStringLiteral("Nul.dct"), QStringLiteral("COM\u00b9.dct"),
                             QStringLiteral("alias.dct "), QStringLiteral("alias.dct."),
                             QStringLiteral("new\0.dct"), QString(256, u'x')}) {
        SCOPED_TRACE(name.toStdString());
        input.outputPath = directory_.filePath(name);
        bool advanced = false;
        const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
            advanced |= progress.phase != BuildPhase::Prepare;
        }, {}});
        expectError(result, BuildErrorCode::InvalidInput);
        if (const auto *error = std::get_if<BuildError>(&result))
            EXPECT_EQ(error->phase, BuildPhase::Prepare);
        EXPECT_FALSE(advanced);
    }
    expectClean(digest);

    input.outputPath = directory_.filePath(QStringLiteral(".map \u00e9 \U0001F5FA.dct"));
    {
        const auto result = buildDensityMap(input);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        EXPECT_EQ(product->file.path(), input.outputPath);
        EXPECT_TRUE(QFileInfo::exists(input.outputPath));
    }
    expectClean(digest);
}

TEST_F(DensityBuild, RejectsInvalidCellAndUnrepresentableGrid)
{
    constexpr auto maximum = std::numeric_limits<double>::max();
    const std::array<Measurement, 2> points{{{0, 0}, {maximum, 1}}};
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    for (double cell : {0.0, -1.0, infinity, std::numeric_limits<double>::quiet_NaN()}) {
        auto invalid = input;
        invalid.cell = cell;
        expectError(buildDensityMap(invalid), BuildErrorCode::InvalidInput);
        expectClean(digest);
    }
    const auto result = buildDensityMap(input);
    expectError(result, BuildErrorCode::Grid);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    ASSERT_TRUE(error->gridError);
    EXPECT_EQ(error->gridError->code, RasterGridErrorCode::Unrepresentable);
    expectClean(digest);
}

TEST_F(DensityBuild, SharesExactBoundaryValidationAllowanceBetweenAxes)
{
    constexpr double origin = 0x1p52;
    const std::array<Measurement, 2> points{{{origin, origin + 10}, {origin + 3, origin + 12}}};
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());
    input.limits.maxBoundaryComparisons = 5;
    expectRetry(input, digest);

    input.limits.maxBoundaryComparisons = 4;
    const auto result = buildDensityMap(input);
    expectError(result, BuildErrorCode::BudgetExceeded, BuildResource::BoundaryComparisons);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    ASSERT_TRUE(error->gridError);
    EXPECT_EQ(error->gridError->code, RasterGridErrorCode::ValidationBudgetExceeded);
    EXPECT_EQ(error->gridError->axis, RasterGridAxis::Y);
    expectClean(digest);
}

TEST_F(DensityBuild, ChecksMandatoryAndActualIoExpenses)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());

    using Limit = std::uint64_t BuildLimits::*;
    struct Case { Limit limit; std::uint64_t bytes; BuildResource resource; BuildPhase phase; };
    const std::array cases{
        Case{&BuildLimits::readerBytes, 1, BuildResource::ReaderMemory, BuildPhase::Prepare},
        Case{&BuildLimits::scratchBytes, corners.size() * sizeof(std::uint32_t) - 1,
             BuildResource::ScratchBytes, BuildPhase::Prepare},
        Case{&BuildLimits::scratchBytes, corners.size() * sizeof(std::uint32_t),
             BuildResource::ScratchBytes, BuildPhase::Scan},
        Case{&BuildLimits::outputBytes, 79, BuildResource::OutputBytes, BuildPhase::Prepare},
        Case{&BuildLimits::outputBytes, 80, BuildResource::OutputBytes, BuildPhase::Replay},
        Case{&BuildLimits::writerIndexBytes, 1, BuildResource::WriterIndex, BuildPhase::Replay},
        Case{&BuildLimits::writerCodecBytes, 1, BuildResource::WriterCodec, BuildPhase::Replay},
    };
    for (const auto &test : cases) {
        SCOPED_TRACE(testing::Message() << static_cast<int>(test.resource) << " limit " << test.bytes);
        auto constrained = input;
        constrained.limits.*test.limit = test.bytes;
        const auto result = buildDensityMap(constrained);
        expectError(result, BuildErrorCode::BudgetExceeded, test.resource);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, test.phase);
        expectClean(digest);
    }
    auto constrained = input;
    constrained.limits.maxTemporaryFiles = 1;
    constrained.limits.chunkRecords = 1;
    bool startedScan = false;
    bool wrote = false;
    const auto result = buildDensityMapForTest(constrained, {[&](const BuildProgress &progress) {
        startedScan |= progress.phase == BuildPhase::Scan;
    }, {}}, [&](cache::Operation operation, const QString &) -> cache::Status {
        wrote |= operation == cache::Operation::Write;
        return cache::success();
    });
    expectError(result, BuildErrorCode::BudgetExceeded, BuildResource::TemporaryFiles);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->phase, BuildPhase::Prepare);
    EXPECT_FALSE(startedScan);
    EXPECT_FALSE(wrote);
    expectClean(digest);
    constrained.limits.maxTemporaryFiles = 2;
    {
        const auto control = buildDensityMap(constrained);
        const auto *product = expectProduct(control);
        ASSERT_NE(product, nullptr);
        EXPECT_EQ(product->metrics.storedCount, corners.size());
        expectClean(digest, true);
    }
    expectClean(digest);
    constrained = input;
    constrained.limits.maxOpenFiles = 1;
    expectError(buildDensityMap(constrained), BuildErrorCode::BudgetExceeded, BuildResource::OpenFiles);
    expectClean(digest);
    expectRetry(input, digest);
}

TEST_F(DensityBuild, RejectsOverflowingMandatoryReplayReservation)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    for (auto limit : {&BuildLimits::writerIndexBytes, &BuildLimits::writerCodecBytes}) {
        auto oversized = input;
        oversized.limits.*limit = std::numeric_limits<std::uint64_t>::max();
        const auto result = buildDensityMap(oversized);
        expectError(result, BuildErrorCode::Address);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Prepare);
        expectClean(digest);
    }
    expectRetry(input, digest);
}

TEST_F(DensityBuild, EnforcesJointDiskPeakIncludingFutureOutputIndexOnSameVolume)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto measured = request(saved.value());
    std::uint64_t total = 0;
    {
        const auto result = buildDensityMap(measured);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        const auto outputSize = QFileInfo(output()).size();
        ASSERT_GT(outputSize, 80);
        total = product->metrics.peakScratchBytes + static_cast<std::uint64_t>(outputSize);
    }
    ASSERT_GT(total, 80 + corners.size() * sizeof(std::uint32_t));
    measured.limits.scratchVolumeBytes = measured.limits.outputVolumeBytes = total;
    expectRetry(measured, digest);

    for (auto [resource, limit] : {
             std::pair{BuildResource::ScratchVolume, &BuildLimits::scratchVolumeBytes},
             std::pair{BuildResource::OutputVolume, &BuildLimits::outputVolumeBytes}}) {
        auto constrained = measured;
        constrained.limits.*limit = total - 1;
        const auto result = buildDensityMap(constrained);
        expectError(result, BuildErrorCode::BudgetExceeded, resource);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Replay);
        expectClean(digest);
    }
}

TEST_F(DensityBuild, UsesOpenedFileVolumesAfterOutputDirectoryRebind)
{
    constexpr auto variable = "CADCONTOUR_DENSITY_TEST_SECOND_VOLUME";
    if (!qEnvironmentVariableIsSet(variable))
        GTEST_SKIP() << "Set " << variable << " to a writable directory on a second volume";
    const auto otherRoot = qEnvironmentVariable(variable);
    ASSERT_TRUE(QFileInfo(otherRoot).isDir()) << otherRoot.toStdString();
    QTemporaryDir otherVolume(QDir(otherRoot).absoluteFilePath(QStringLiteral("density-r9-XXXXXX")));
    QTemporaryDir junctionTarget;
    ASSERT_TRUE(otherVolume.isValid()) << otherVolume.errorString().toStdString();
    ASSERT_TRUE(junctionTarget.isValid()) << junctionTarget.errorString().toStdString();

    const auto scratchDirectory = openedFileInfo(scratch(), true);
    const auto targetDirectory = openedFileInfo(junctionTarget.path(), true);
    const auto otherDirectory = openedFileInfo(otherVolume.path(), true);
    ASSERT_TRUE(scratchDirectory && targetDirectory && otherDirectory);
    const auto scratchVolume = scratchDirectory->identity.VolumeSerialNumber;
    ASSERT_EQ(targetDirectory->identity.VolumeSerialNumber, scratchVolume);
    ASSERT_NE(otherDirectory->identity.VolumeSerialNumber, scratchVolume);

    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());
    constexpr std::uint64_t scratchLimit = 250;
    constexpr std::uint64_t headerOnlyLimit = 100;
    input.limits.chunkRecords = 1;
    input.limits.scratchVolumeBytes = scratchLimit;
    const auto expectBudgetFailure = [](const BuildResult &result, BuildResource resource) {
        expectError(result, BuildErrorCode::BudgetExceeded, resource);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Replay);
        EXPECT_FALSE(error->cleanup);
        EXPECT_FALSE(error->secondaryCleanup);
    };

    expectBudgetFailure(buildDensityMap(input), BuildResource::ScratchVolume);
    expectClean(digest);

    auto separate = input;
    const auto outputName = QStringLiteral("counts.d");
    separate.outputPath = otherVolume.filePath(outputName);
    std::uint64_t scratchBytes = 0;
    std::uint64_t outputBytes = 0;
    {
        const auto result = buildDensityMap(separate);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        expectScan(product->metrics, saved.value());
        scratchBytes = product->metrics.peakScratchBytes;
        const auto outputInfo = openedFileInfo(separate.outputPath, false);
        ASSERT_TRUE(outputInfo);
        EXPECT_EQ(outputInfo->identity.VolumeSerialNumber, otherDirectory->identity.VolumeSerialNumber);
        outputBytes = outputInfo->bytes;
        EXPECT_EQ(product->metrics.writer.indexBytes, corners.size() * 32);
        Oracle oracle({513, 515});
        for (const auto point : corners)
            oracle.count(linearIndex(point.x, 0, 513), linearIndex(point.y, 0, 515));
        oracle.verify(separate.outputPath, Coordinate{1, 1});
    }
    EXPECT_TRUE(artifacts(otherVolume.path()).isEmpty());
    expectClean(digest);

    ASSERT_EQ(scratchBytes, corners.size() * (32 + 4));
    ASSERT_GT(scratchBytes, headerOnlyLimit);
    const auto jointBytes = scratchBytes + outputBytes;
    ASSERT_GT(jointBytes, scratchLimit);
    auto boundary = input;
    boundary.limits.scratchVolumeBytes = boundary.limits.outputVolumeBytes = jointBytes;
    expectRetry(boundary, digest);
    boundary.limits.outputVolumeBytes = jointBytes - 1;
    expectBudgetFailure(buildDensityMap(boundary), BuildResource::OutputVolume);
    expectClean(digest);

    const auto sentinelName = QStringLiteral("neighbor.tmp");
    const auto targetSentinel = junctionTarget.filePath(sentinelName);
    ASSERT_TRUE(writeFile(targetSentinel, "output neighbor"));
    for (const auto &[atCheckpoint, outputLimit, resource] : {
             std::tuple{false, input.limits.outputVolumeBytes, BuildResource::ScratchVolume},
             std::tuple{false, headerOnlyLimit, BuildResource::OutputVolume},
             std::tuple{true, headerOnlyLimit, BuildResource::OutputVolume}}) {
        SCOPED_TRACE(testing::Message() << "checkpoint=" << atCheckpoint << " output limit=" << outputLimit);
        QTemporaryDir attempt(otherVolume.filePath(QStringLiteral("attempt-XXXXXX")));
        ASSERT_TRUE(attempt.isValid()) << attempt.errorString().toStdString();
        ASSERT_TRUE(QDir(attempt.path()).mkdir(QStringLiteral("output")));
        const auto outputDirectory = attempt.filePath(QStringLiteral("output"));
        const auto movedDirectory = attempt.filePath(QStringLiteral("original"));
        const auto original = openedFileInfo(outputDirectory, true);
        ASSERT_TRUE(original);
        ASSERT_EQ(original->identity.VolumeSerialNumber, otherDirectory->identity.VolumeSerialNumber);
        auto redirected = input;
        redirected.outputPath = QDir(outputDirectory).filePath(outputName);
        redirected.limits.outputVolumeBytes = outputLimit;

        const auto cleanup = qScopeGuard([&] { removeFixtureJunction(outputDirectory); });
        const auto rebind = [&] {
            rebindEmptyDirectory(outputDirectory, movedDirectory, junctionTarget.path());
        };

        std::uint64_t scanned = 0;
        bool enteredReplay = false;
        unsigned replayCheckpoints = 0;
        std::optional<OpenedFileInfo> spool;
        std::optional<qint64> stagedBytesAtFirstReplayRead;
        {
            const auto result = buildDensityMapForTest(redirected, {
                .progress = [&](const BuildProgress &progress) {
                    if (progress.phase == BuildPhase::Scan) scanned = progress.completed;
                    if (progress.phase != BuildPhase::Replay || progress.completed != 0) return;
                    enteredReplay = true;
                    const QDir folder(scratch());
                    const auto files = folder.entryList({QStringLiteral(".density-spool-*")},
                                                        QDir::Files | QDir::Hidden);
                    ASSERT_EQ(files.size(), 1);
                    spool = openedFileInfo(folder.filePath(files.front()), false);
                    if (!atCheckpoint) rebind();
                },
                .isCancelled = [&] {
                    if (atCheckpoint && enteredReplay && ++replayCheckpoints == 2) rebind();
                    return false;
                }}, [&](cache::Operation op, const QString &) {
                    if (op == cache::Operation::Read && !stagedBytesAtFirstReplayRead) {
                        const QDir folder(junctionTarget.path());
                        const auto files = folder.entryList({QStringLiteral(".pc2d-*.tmp")},
                                                           QDir::Files | QDir::Hidden);
                        stagedBytesAtFirstReplayRead = files.size() == 1
                            ? QFileInfo(folder.filePath(files.front())).size() : -1;
                    }
                    return cache::success();
                });
            ASSERT_EQ(scanned, corners.size());
            ASSERT_TRUE(spool);
            ASSERT_EQ(spool->bytes, scratchBytes);
            ASSERT_EQ(spool->identity.VolumeSerialNumber, scratchVolume);
            const auto attached = openedFileInfo(outputDirectory, true);
            const auto retained = openedFileInfo(movedDirectory, true);
            ASSERT_TRUE(attached && retained);
            expectIdentity(attached->identity, targetDirectory->identity);
            expectIdentity(retained->identity, original->identity);

            if (const auto *product = std::get_if<BuildProduct>(&result)) {
                const auto published = openedFileInfo(product->file.path(), false);
                ASSERT_TRUE(published);
                EXPECT_EQ(published->identity.VolumeSerialNumber, spool->identity.VolumeSerialNumber);
                ADD_FAILURE() << "Unexpected BuildProduct on the scratch volume: scratch=" << spool->bytes
                              << " D=" << published->bytes << " scratch limit=" << scratchLimit;
            } else {
                expectBudgetFailure(result, resource);
                EXPECT_FALSE(QFileInfo::exists(redirected.outputPath));
            }
            if (outputLimit == headerOnlyLimit) {
                EXPECT_FALSE(stagedBytesAtFirstReplayRead.has_value())
                    << "A scratch read started despite insufficient space for the staged header. "
                    << "Visible staging size at the read: " << stagedBytesAtFirstReplayRead.value_or(-1);
            }
        }
        EXPECT_TRUE(artifacts(movedDirectory).isEmpty());
        EXPECT_EQ(artifacts(junctionTarget.path()), QStringList{sentinelName});
        EXPECT_EQ(readFile(targetSentinel), "output neighbor");
        expectClean(digest);
    }
    EXPECT_TRUE(artifacts(otherVolume.path()).isEmpty());
}

TEST_F(DensityBuild, UsesOpenedScratchVolumeAfterPrepareDirectoryRebind)
{
    constexpr auto variable = "CADCONTOUR_DENSITY_TEST_SECOND_VOLUME";
    if (!qEnvironmentVariableIsSet(variable))
        GTEST_SKIP() << "Set " << variable << " to a writable directory on a second volume";
    const auto otherRoot = qEnvironmentVariable(variable);
    ASSERT_TRUE(QFileInfo(otherRoot).isDir()) << otherRoot.toStdString();
    QTemporaryDir otherVolume(QDir(otherRoot).absoluteFilePath(QStringLiteral("density-r9-XXXXXX")));
    QTemporaryDir junctionTarget;
    ASSERT_TRUE(otherVolume.isValid()) << otherVolume.errorString().toStdString();
    ASSERT_TRUE(junctionTarget.isValid()) << junctionTarget.errorString().toStdString();
    ASSERT_TRUE(QDir(otherVolume.path()).mkdir(QStringLiteral("scratch")));
    const auto scratchDirectory = otherVolume.filePath(QStringLiteral("scratch"));
    const auto retainedDirectory = otherVolume.filePath(QStringLiteral("original"));
    const auto original = openedFileInfo(scratchDirectory, true);
    const auto outputDirectory = openedFileInfo(directory_.path(), true);
    const auto target = openedFileInfo(junctionTarget.path(), true);
    ASSERT_TRUE(original && outputDirectory && target);
    ASSERT_NE(original->identity.VolumeSerialNumber, outputDirectory->identity.VolumeSerialNumber);
    ASSERT_EQ(target->identity.VolumeSerialNumber, outputDirectory->identity.VolumeSerialNumber);
    const auto cleanup = qScopeGuard([&] { removeFixtureJunction(scratchDirectory); });

    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());
    input.scratchDirectory = scratchDirectory;
    input.limits.chunkRecords = 1;

    bool preparing = false;
    unsigned checkpoints = 0;
    unsigned beforeOpen = 0;
    // Measure the last Prepare checkpoint with no scratch on the same input first.
    // This targets the checkpoint ahead of open without counting reader/grid internals.
    const auto progress = [&](const BuildProgress &value) { preparing = value.phase == BuildPhase::Prepare; };
    {
        const auto result = buildDensityMap(input, {.progress = progress, .isCancelled = [&] {
            if (preparing && artifacts(scratchDirectory).isEmpty()) beforeOpen = ++checkpoints;
            return false;
        }});
        ASSERT_NE(expectProduct(result), nullptr);
    }
    ASSERT_GT(beforeOpen, 1u);
    ASSERT_TRUE(artifacts(scratchDirectory).isEmpty());
    expectClean(digest);

    preparing = false;
    checkpoints = 0;
    input.limits.outputVolumeBytes = 100;
    QString foreignScratch;
    std::optional<OpenedFileInfo> openedScratch;
    unsigned scratchWrites = 0;
    const auto result = buildDensityMapForTest(input, {
        .progress = [&](const BuildProgress &value) {
            progress(value);
            if (value.phase != BuildPhase::Scan || value.completed != 0) return;
            const auto files = artifacts(junctionTarget.path());
            ASSERT_EQ(files.size(), 1);
            openedScratch = openedFileInfo(junctionTarget.filePath(files.front()), false);
            // Repoint only the junction. The opened scratch stays on the output volume.
            foreignScratch = QDir(retainedDirectory).filePath(files.front());
            ASSERT_TRUE(writeFile(foreignScratch, "foreign scratch"));
            removeFixtureJunction(scratchDirectory);
            createFixtureJunction(scratchDirectory, retainedDirectory);
        },
        .isCancelled = [&] {
            if (preparing && ++checkpoints == beforeOpen)
                rebindEmptyDirectory(scratchDirectory, retainedDirectory, junctionTarget.path());
            return false;
        }}, [&](cache::Operation op, const QString &) {
            if (op == cache::Operation::Write) ++scratchWrites;
            return cache::success();
        });

    ASSERT_TRUE(openedScratch);
    EXPECT_EQ(openedScratch->identity.VolumeSerialNumber, outputDirectory->identity.VolumeSerialNumber);
    EXPECT_EQ(openedScratch->bytes, 0u);
    const auto attached = openedFileInfo(scratchDirectory, true);
    ASSERT_TRUE(attached);
    expectIdentity(attached->identity, original->identity);
    expectError(result, BuildErrorCode::BudgetExceeded, BuildResource::OutputVolume);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->phase, BuildPhase::Scan);
    EXPECT_FALSE(error->cleanup);
    EXPECT_FALSE(error->secondaryCleanup);
    EXPECT_EQ(scratchWrites, 0u);
    EXPECT_TRUE(artifacts(junctionTarget.path()).isEmpty());
    EXPECT_EQ(artifacts(retainedDirectory), QStringList{QFileInfo(foreignScratch).fileName()});
    EXPECT_EQ(readFile(foreignScratch), "foreign scratch");
    expectClean(digest);
}

TEST_F(DensityBuild, ReportsNativeVolumeFailureWhenOutputDirectoryDisappearsAfterScan)
{
    const std::array<Measurement, 2> points{{{0, 0, 0}, {1, 0, 0}}};
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const QDir root(directory_.path());
    const auto outputName = QStringLiteral("output");
    ASSERT_TRUE(root.mkdir(outputName));
    const QDir outputDirectory(root.filePath(outputName));
    const auto canonicalDirectory = outputDirectory.canonicalPath();
    ASSERT_FALSE(canonicalDirectory.isEmpty());
    auto input = request(saved.value());
    input.outputPath = outputDirectory.filePath(QStringLiteral("counts.d"));

    std::uint64_t scanned = 0;
    const auto result = buildDensityMap(input, {.progress = [&](const BuildProgress &progress) {
        if (progress.phase == BuildPhase::Scan) scanned = progress.completed;
        if (progress.phase == BuildPhase::Replay && progress.completed == 0)
            EXPECT_TRUE(root.rmdir(outputName));
    }});
    EXPECT_EQ(scanned, points.size());
    expectError(result, BuildErrorCode::VolumeIo);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->phase, BuildPhase::Replay);
    ASSERT_TRUE(error->volumeError);
    EXPECT_EQ(error->volumeError->directory, canonicalDirectory);
    EXPECT_EQ(error->volumeError->systemCode, ERROR_PATH_NOT_FOUND);
    EXPECT_FALSE(error->cleanup);
    EXPECT_FALSE(error->secondaryCleanup);
    expectClean(digest);

    ASSERT_TRUE(root.mkdir(outputName));
    {
        const auto retried = buildDensityMap(input);
        const auto *product = expectProduct(retried);
        ASSERT_NE(product, nullptr);
        EXPECT_EQ(product->pointCount, points.size());
        Oracle oracle({1, 1});
        for (const auto &point : points)
            oracle.count(linearIndex(point.x, 0, 1), 0);
        oracle.verify(input.outputPath);
    }
    ASSERT_TRUE(root.rmdir(outputName));
    expectClean(digest);
}

TEST_F(DensityBuild, BuildsViaUncAndChargesMixedAliasesToTheSameVolume)
{
    const auto localRoot = QFileInfo(directory_.path()).canonicalFilePath();
    if (localRoot.size() < 3 || localRoot.at(1) != u':' || localRoot.at(2) != u'/')
        GTEST_SKIP() << "The test directory has no local drive path";
    const QDir remote(QStringLiteral("//localhost/%1$%2").arg(localRoot.at(0)).arg(localRoot.mid(2)));
    const QDir remoteScratch(remote.filePath(QStringLiteral("scratch")));
    const auto remoteOutput = remote.filePath(QStringLiteral("counts.d"));
    {
        QTemporaryFile probe(remote.filePath(QStringLiteral("probe-XXXXXX")));
        if (!probe.open() || !QFileInfo::exists(remoteScratch.filePath(QStringLiteral("neighbor.tmp"))))
            GTEST_SKIP() << "The current token cannot use the loopback drive share";
    }

    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto local = request(saved.value());
    auto unc = local;
    unc.scratchDirectory = remoteScratch.path();
    unc.outputPath = remoteOutput;
    std::uint64_t total = 0;
    {
        const auto result = buildDensityMap(unc);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        expectScan(product->metrics, saved.value());
        Oracle oracle({513, 515});
        for (const auto &point : corners)
            oracle.count(linearIndex(point.x, 0, 513), linearIndex(point.y, 0, 515));
        oracle.verify(remoteOutput);
        const auto size = QFileInfo(output()).size();
        ASSERT_GT(size, 80);
        total = product->metrics.peakScratchBytes + static_cast<std::uint64_t>(size);
        expectClean(digest, true);
    }
    expectClean(digest);

    for (bool useUncForScratch : {false, true}) {
        SCOPED_TRACE(useUncForScratch);
        auto mixed = local;
        if (useUncForScratch)
            mixed.scratchDirectory = unc.scratchDirectory;
        else
            mixed.outputPath = unc.outputPath;
        mixed.limits.scratchVolumeBytes = mixed.limits.outputVolumeBytes = total;
        expectRetry(mixed, digest);
        mixed.limits.outputVolumeBytes = total - 1;
        const auto result = buildDensityMap(mixed);
        expectError(result, BuildErrorCode::BudgetExceeded, BuildResource::OutputVolume);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Replay);
        expectClean(digest);
    }
}

TEST_F(DensityBuild, AccountsConcurrentBuffersAndReleasesDisjointPhaseReservations)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    for (bool readerDominates : {false, true}) {
        SCOPED_TRACE(readerDominates);
        auto measured = request(saved.value());
        measured.limits.chunkRecords = 1;
        if (readerDominates) measured.limits.readerBytes = 24 * mib;
        std::uint64_t peak = 0;
        {
            const auto result = buildDensityMap(measured);
            const auto *product = expectProduct(result);
            ASSERT_NE(product, nullptr);
            peak = product->metrics.peakMemoryBytes;
            // Each phase needs additional owned storage beyond its lower-level reserve.
            EXPECT_GT(peak, measured.limits.readerBytes);
            EXPECT_GT(peak, measured.limits.writerIndexBytes + measured.limits.writerCodecBytes);
            EXPECT_LT(peak, measured.limits.readerBytes + measured.limits.writerIndexBytes
                             + measured.limits.writerCodecBytes);
        }
        measured.limits.memoryBytes = peak;
        expectRetry(measured, digest);

        measured.limits.memoryBytes = peak - 1;
        const auto result = buildDensityMap(measured);
        expectError(result, BuildErrorCode::BudgetExceeded, BuildResource::Memory);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, readerDominates ? BuildPhase::Scan : BuildPhase::Replay);
        expectClean(digest);
    }
}

TEST_F(DensityBuild, DetectsSecondPageCorruptionAfterWritingTheValidPrefix)
{
    const std::vector<Measurement> points(cache::format::pointCapacity + 1, Measurement{4, 5, 0});
    auto saved = writeCache(points);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    ASSERT_EQ(saved.value().layout().pointPages, 2u);
    const auto digest = fingerprint(cachePath());
    auto corrupt = request(saved.value());
    corrupt.cachePath = directory_.filePath(QStringLiteral("corrupt.cache"));
    ASSERT_TRUE(QFile::copy(cachePath(), corrupt.cachePath));
    {
        QFile file(corrupt.cachePath);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        constexpr qint64 offset = cache::format::headerSize + cache::format::pageSize + 100;
        ASSERT_TRUE(file.seek(offset));
        char byte = 0;
        ASSERT_TRUE(file.getChar(&byte));
        ASSERT_TRUE(file.seek(offset));
        ASSERT_TRUE(file.putChar(static_cast<char>(static_cast<unsigned char>(byte) ^ 1)));
        ASSERT_TRUE(file.flush());
    }
    const auto corruptedDigest = fingerprint(corrupt.cachePath);
    std::uint64_t prefix = 0;
    std::size_t chunks = 0;
    const auto result = buildDensityMapForTest(corrupt, {[&](const BuildProgress &progress) {
        if (progress.phase == BuildPhase::Scan) prefix = progress.completed;
    }, {}}, [&](cache::Operation op, const QString &) {
        if (op == cache::Operation::Write) ++chunks;
        return cache::success();
    });
    expectError(result, BuildErrorCode::CacheIo);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    ASSERT_TRUE(error->cacheError);
    EXPECT_EQ(error->cacheError->code, cache::ErrorCode::CorruptCache);
    EXPECT_EQ(error->phase, BuildPhase::Scan);
    EXPECT_EQ(prefix, cache::format::pointCapacity);
    EXPECT_GT(chunks, 1u);
    EXPECT_EQ(fingerprint(corrupt.cachePath), corruptedDigest);
    ASSERT_TRUE(QFile::remove(corrupt.cachePath));
    expectClean(digest);
    expectRetry(request(saved.value()), digest);
}

TEST_F(DensityBuild, PreservesScratchIoCauseAndReportsAnyOwnedRemainder)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());
    input.limits.chunkRecords = 1;
    QString remaining;
    using Op = cache::Operation;
    using Code = cache::ErrorCode;
    const auto fail = [&](Op failure, Code code, bool refuseRemoval) {
        return buildDensityMapForTest(input, {}, [&](Op op, const QString &path) -> cache::Status {
            if (op == Op::Remove && refuseRemoval) {
                remaining = path;
                return cache::makeError(Code::CleanupFailed, cache::Phase::Cleanup, op,
                                        QStringLiteral("Injected scratch removal refusal"));
            }
            if (op == failure) {
                return cache::makeError(code, cache::Phase::FileIO, op,
                                        QStringLiteral("Injected scratch I/O failure"), 17, 5);
            }
            return cache::success();
        });
    };
    for (const auto &[operation, code] : {std::pair{Op::Write, Code::WriteFailed}, std::pair{Op::Read, Code::ReadFailed}}) {
        SCOPED_TRACE(static_cast<int>(operation));
        const auto result = fail(operation, code, false);
        expectError(result, BuildErrorCode::ScratchIo);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        ASSERT_TRUE(error->cacheError);
        EXPECT_EQ(error->cacheError->code, code);
        EXPECT_EQ(error->cacheError->operation, operation);
        EXPECT_EQ(error->cacheError->offset, 17u);
        EXPECT_EQ(error->cacheError->deviceCode, 5);
        EXPECT_FALSE(error->cleanup);
        expectClean(digest);
    }
    {
        const auto result = buildDensityMapForTest(input, {}, [](Op op, const QString &) {
            if (op == Op::Write) throw std::bad_alloc{};
            return cache::success();
        });
        expectError(result, BuildErrorCode::ResourceExhausted);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Scan);
        EXPECT_FALSE(error->cacheError);
        expectClean(digest);
    }
    const auto inspectRemaining = [&](const BuildResult &result) {
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        ASSERT_TRUE(error->cleanup);
        EXPECT_EQ(error->cleanup->path, remaining);
        EXPECT_EQ(error->cleanup->error.code, Code::CleanupFailed);
        EXPECT_EQ(error->cleanup->error.operation, Op::Remove);
        ASSERT_FALSE(remaining.isEmpty());
        EXPECT_NE(remaining, sentinel());
        EXPECT_EQ(QFileInfo(remaining).absolutePath(), scratch());
        EXPECT_TRUE(QFileInfo::exists(remaining));
        EXPECT_FALSE(QFileInfo::exists(output()));
        ASSERT_TRUE(QFile::remove(remaining));
        expectClean(digest);
    };
    {
        const auto failure = fail(Op::Write, Code::WriteFailed, true);
        expectError(failure, BuildErrorCode::ScratchIo);
        const auto *error = std::get_if<BuildError>(&failure);
        ASSERT_NE(error, nullptr);
        ASSERT_TRUE(error->cacheError);
        EXPECT_EQ(error->cacheError->code, Code::WriteFailed);
        inspectRemaining(failure);
    }
    {
        remaining.clear();
        // No primary I/O failure. Refusal to remove required scratch still blocks handoff.
        const auto failure = fail(Op::Remove, Code::CleanupFailed, true);
        expectError(failure, BuildErrorCode::Cleanup);
        inspectRemaining(failure);
    }
    expectRetry(input, digest);
}

TEST_F(DensityBuild, CancelsAtEveryPhaseIncludingAfterRenameAndCanRetry)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    auto input = request(saved.value());
    input.limits.chunkRecords = 1;
    for (const auto phase : {BuildPhase::Prepare, BuildPhase::Scan, BuildPhase::Replay,
                             BuildPhase::Finalize, BuildPhase::Handoff}) {
        SCOPED_TRACE(static_cast<int>(phase));
        bool cancel = phase == BuildPhase::Prepare;
        bool renamed = false;
        const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
            if (progress.phase != phase) return;
            if ((phase == BuildPhase::Scan || phase == BuildPhase::Replay) && !progress.completed) return;
            if (phase == BuildPhase::Handoff) renamed = QFileInfo::exists(output());
            cancel = true;
        }, [&] { return cancel; }});
        expectError(result, BuildErrorCode::Cancelled);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, phase);
        EXPECT_TRUE(cancel);
        EXPECT_EQ(renamed, phase == BuildPhase::Handoff);
        expectClean(digest);
    }
    expectRetry(input, digest);
}

TEST_F(DensityBuild, CancelsAfterRenameWithoutRemovingReplacement)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    const auto moved = output() + QStringLiteral(".moved");
    const QByteArray replacement("another file at the previous output path");
    for (const bool keepReader : {false, true}) {
        SCOPED_TRACE(keepReader);
        QFile reader(moved);
        bool cancel = false;
        const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
            if (progress.phase != BuildPhase::Handoff || cancel) return;
            ASSERT_TRUE(QFile::rename(output(), moved));
            ASSERT_TRUE(writeFile(output(), replacement));
            if (keepReader)
                ASSERT_TRUE(reader.open(QIODevice::ReadOnly));
            cancel = true;
        }, [&] { return cancel; }});
        ASSERT_TRUE(cancel);
        expectError(result, BuildErrorCode::Cancelled);
        const auto *error = std::get_if<BuildError>(&result);
        ASSERT_NE(error, nullptr);
        EXPECT_EQ(error->phase, BuildPhase::Handoff);
        EXPECT_EQ(readFile(output()), replacement);
        EXPECT_EQ(QFileInfo::exists(moved), keepReader);
        if (keepReader) {
            ASSERT_TRUE(error->cleanup);
            EXPECT_EQ(error->cleanup->path, moved);
            EXPECT_EQ(error->cleanup->error.code, cache::ErrorCode::CleanupFailed);
            EXPECT_EQ(error->cleanup->error.operation, cache::Operation::Remove);
            EXPECT_NE(error->cleanup->error.deviceCode, 0);
            reader.close();
            ASSERT_TRUE(QFile::remove(moved));
        } else {
            EXPECT_FALSE(error->cleanup);
        }
        EXPECT_FALSE(error->secondaryCleanup);
        expectClean(digest, true);
        ASSERT_TRUE(QFile::remove(output()));
    }
    expectRetry(input, digest);
}

TEST_F(DensityBuild, RejectsReplacementAtHandoffAndProtectsVerifiedOutputUntilTransfer)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    const auto moved = output() + QStringLiteral(".moved");
    const auto replacement = output() + QStringLiteral(".replacement");
    constexpr TileDimensions dimensions{513, 515};

    auto created = TileWriter::create(replacement, dimensions, readBudgets);
    auto *writer = std::get_if<std::unique_ptr<TileWriter>>(&created);
    ASSERT_NE(writer, nullptr);
    std::vector<std::uint64_t> counts(oracleTileSide * oracleTileSide);
    counts.front() = 99;
    ASSERT_FALSE((*writer)->append({0, 0}, counts));
    auto finished = (*writer)->finish();
    auto *file = std::get_if<cache::PublishedFile>(&finished);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(file->releaseToOwner(), replacement);
    const auto replacementDigest = fingerprint(replacement);

    bool replaced = false;
    const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
        if (progress.phase != BuildPhase::Handoff || progress.completed != 1) return;
        QFile editor(output());
        ASSERT_FALSE(editor.open(QIODevice::ReadWrite));
        ASSERT_TRUE(QFile::rename(output(), moved));
        ASSERT_TRUE(QFile::rename(replacement, output()));
        replaced = true;
    }, {}});
    ASSERT_TRUE(replaced);
    expectError(result, BuildErrorCode::TileIo);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->phase, BuildPhase::Handoff);
    ASSERT_TRUE(error->tileError);
    EXPECT_EQ(error->tileError->phase, Phase::Publish);
    ASSERT_TRUE(error->tileError->io);
    EXPECT_EQ(error->tileError->io->code, cache::ErrorCode::PublishFailed);
    EXPECT_FALSE(error->cleanup);
    EXPECT_FALSE(error->secondaryCleanup);
    EXPECT_EQ(fingerprint(output()), replacementDigest);
    EXPECT_FALSE(QFileInfo::exists(moved));
    expectClean(digest, true);
    ASSERT_TRUE(QFile::remove(output()));

    auto retried = buildDensityMap(input);
    auto *product = std::get_if<BuildProduct>(&retried);
    ASSERT_NE(product, nullptr) << std::get<BuildError>(retried).detail.toStdString();
    EXPECT_EQ(product->cacheId, input.expected.id);
    EXPECT_EQ(product->pointCount, corners.size());
    EXPECT_EQ(product->grid.width(), dimensions.width);
    EXPECT_EQ(product->grid.height(), dimensions.height);
    EXPECT_EQ(product->metrics.storedCount, corners.size());
    EXPECT_FALSE(QFile::rename(output(), moved));
    EXPECT_FALSE(QFileInfo::exists(moved));
    QFile editor(output());
    EXPECT_FALSE(editor.open(QIODevice::ReadWrite));
    editor.close();
    Oracle oracle(dimensions);
    oracle.count(0, 0);
    oracle.count(512, 0);
    oracle.count(0, 514);
    oracle.count(512, 514);
    oracle.verify(product->file.path());
    EXPECT_EQ(product->file.releaseToOwner(), output());
    ASSERT_TRUE(QFile::rename(output(), moved));
    oracle.verify(moved);
    ASSERT_TRUE(QFile::remove(moved));
    expectClean(digest);
}

TEST_F(DensityBuild, ProtectsSealedFileBeforeFinalValidation)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    bool finalizing = false;
    unsigned sealedCheckpoints = 0;
    {
        const auto result = buildDensityMap(request(saved.value()), {
            [&](const BuildProgress &progress) { finalizing = progress.phase == BuildPhase::Finalize; },
            [&] {
                if (!finalizing) return false;
                const auto staged = stagedDensityPath();
                if (staged.isEmpty()) return false;
                QFile reader(staged);
                if (!reader.open(QIODevice::ReadOnly) || reader.read(8) != "PC2DDENS") return false;
                reader.close();

                ++sealedCheckpoints;
                const auto path = QDir::toNativeSeparators(staged).toStdWString();
                const auto writer = CreateFileW(path.c_str(), FILE_WRITE_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                const auto failure = writer == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
                EXPECT_EQ(failure, ERROR_SHARING_VIOLATION) << "Sealed checkpoint " << sealedCheckpoints;
                if (writer != INVALID_HANDLE_VALUE) {
                    const auto close = qScopeGuard([&] { CloseHandle(writer); });
                    // The fifth checkpoint followed envelope validation without a write guard.
                    if (sealedCheckpoints == 5) {
                        DWORD written = 0;
                        EXPECT_TRUE(WriteFile(writer, "X", 1, &written, nullptr));
                        EXPECT_EQ(written, 1u);
                    }
                }
                return false;
            }
        });
        EXPECT_GT(sealedCheckpoints, 0u);
        const auto *product = expectProduct(result);
        ASSERT_NE(product, nullptr);
        Oracle oracle({513, 515});
        oracle.count(0, 0);
        oracle.count(512, 0);
        oracle.count(0, 514);
        oracle.count(512, 514);
        oracle.verify(product->file.path());
        expectClean(digest, true);
    }
    expectClean(digest);
}

TEST_F(DensityBuild, RejectsOutstandingStagedWriterBeforeValidation)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    const auto result = [&] {
        HANDLE writer = INVALID_HANDLE_VALUE;
        const auto close = qScopeGuard([&] {
            if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        });
        auto built = buildDensityMap(input, {[&](const BuildProgress &progress) {
            if (progress.phase != BuildPhase::Finalize) return;
            ASSERT_EQ(writer, INVALID_HANDLE_VALUE);
            const auto staged = stagedDensityPath();
            ASSERT_FALSE(staged.isEmpty());
            const auto path = QDir::toNativeSeparators(staged).toStdWString();
            writer = CreateFileW(path.c_str(), FILE_WRITE_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            const auto failure = writer == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
            EXPECT_EQ(failure, ERROR_SUCCESS);
        }, {}});
        EXPECT_NE(writer, INVALID_HANDLE_VALUE);
        return built;
    }();
    expectError(result, BuildErrorCode::TileIo);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->phase, BuildPhase::Finalize);
    ASSERT_TRUE(error->tileError);
    EXPECT_EQ(error->tileError->phase, Phase::Publish);
    ASSERT_TRUE(error->tileError->io);
    EXPECT_EQ(error->tileError->io->code, cache::ErrorCode::PublishFailed);
    EXPECT_EQ(error->tileError->io->deviceCode, static_cast<int>(ERROR_SHARING_VIOLATION));
    EXPECT_FALSE(error->cleanup);
    EXPECT_FALSE(error->secondaryCleanup);
    expectClean(digest);
    expectRetry(input, digest);
}

TEST_F(DensityBuild, RenameCannotReplaceAnOutputCreatedWhileReplaying)
{
    auto saved = writeCache(corners);
    ASSERT_TRUE(saved) << saved.error().detail.toStdString();
    const auto digest = fingerprint(cachePath());
    const auto input = request(saved.value());
    bool wrote = false;
    const auto result = buildDensityMap(input, {[&](const BuildProgress &progress) {
        if (!wrote && progress.phase == BuildPhase::Replay && progress.completed > 0) {
            wrote = writeFile(output(), "preexisting destination");
            EXPECT_TRUE(wrote);
        }
    }, {}});
    ASSERT_TRUE(wrote);
    expectError(result, BuildErrorCode::TileIo);
    const auto *error = std::get_if<BuildError>(&result);
    ASSERT_NE(error, nullptr);
    ASSERT_TRUE(error->tileError);
    EXPECT_EQ(error->tileError->phase, Phase::Publish);
    EXPECT_EQ(readFile(output()), "preexisting destination");
    expectClean(digest, true);
    ASSERT_TRUE(QFile::remove(output()));
    expectRetry(input, digest);
}

} // namespace

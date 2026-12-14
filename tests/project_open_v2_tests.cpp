#include "cache/windows_file_name.h"
#include "density/density_build.h"
#include "io/asc_xyz_importer.h"
#include "persistence/project_open_v2.h"
#include "persistence/project_open_v2_test_access.h"
#include "persistence/project_storage.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QStorageInfo>
#include <QStringList>
#include <QTemporaryDir>
#include <QtEndian>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <future>
#include <initializer_list>

namespace {

using namespace cadcontour;
using namespace cadcontour::persistence;
constexpr std::uint64_t mib = 1024 * 1024;
constexpr ManifestLimits manifestLimits{mib, 4096, 32};
constexpr cache::ResourceLimits setupLimits{16 * mib, 64 * mib, 8};
constexpr density::TileBudgets tileLimits{4 * mib, 4 * mib, 64 * mib};
constexpr OpenV2Limits openLimits{manifestLimits, {4 * mib, 0, 2}, {4 * mib, 0, 64 * mib}, 0};
constexpr density::BuildLimits buildLimits{32 * mib, 4 * mib, 4 * mib, 4 * mib,
    8 * mib, 64 * mib, 128 * mib, 128 * mib, 0, 2, 3, 32};
constexpr auto fourPoints = "0 0 0\n0 0 0\n1 0 0\n2.5 1.5 0\n";
constexpr auto sixPoints = "-1.5 -3.25 0\n-1.5 -3.25 0\n255 -3.25 0\n-1.5 253.25 0\n"
                           "254.5 -2.25 0\n254.25 -2.5 0\n";

template<class T> testing::AssertionResult succeeded(const Result<T> &result)
{
    if (result) return testing::AssertionSuccess();
    return testing::AssertionFailure() << result.error().field.toStdString() << ": "
                                      << result.error().detail.toStdString();
}

template<class Id> std::pair<Id, QString> newId()
{
    const auto uuid = QUuid::createUuid();
    Id id;
    const auto bytes = uuid.toRfc4122();
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return {id, uuid.toString(QUuid::WithoutBraces)};
}

bool writeBytes(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray readBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        ADD_FAILURE() << file.errorString().toStdString();
        return {};
    }
    return file.readAll();
}

DensityFingerprint independentFingerprint(const QByteArray &bytes)
{
    if (bytes.size() < 80) {
        ADD_FAILURE() << "truncated fixture header";
        return {};
    }
    const auto offset = qFromLittleEndian<std::uint64_t>(bytes.constData() + 48);
    if (offset > static_cast<std::uint64_t>(bytes.size())) {
        ADD_FAILURE() << "invalid fixture index offset";
        return {};
    }
    return {static_cast<std::uint64_t>(bytes.size()), QCryptographicHash::hash(
        bytes.first(80) + bytes.sliced(static_cast<qsizetype>(offset)), QCryptographicHash::Sha256)};
}

std::uint32_t referenceCrc32(QByteArrayView bytes)
{
    std::uint32_t crc = 0xffffffff;
    for (unsigned char byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return ~crc;
}

HANDLE openNative(const QString &path, DWORD access, DWORD share)
{
    return CreateFileW(cache::file::nativeWindowsPath(path).c_str(), access, share,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void expectUnleased(const QString &path)
{
    const auto handle = openNative(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0);
    const auto code = GetLastError();
    ASSERT_NE(handle, INVALID_HANDLE_VALUE) << path.toStdString() << " Win32 " << code;
    EXPECT_TRUE(CloseHandle(handle));
}

void expectUnavailable(const DensityAvailability &availability, DatasetAccess access)
{
    EXPECT_EQ(availability.access, access);
    EXPECT_FALSE(availability.identity);
}

void expectMetadataReads(const DensityAvailability &availability, std::uint64_t tiles)
{
    EXPECT_EQ(availability.access, DatasetAccess::AvailableLimited);
    EXPECT_TRUE(availability.identity);
    EXPECT_EQ(availability.reads.envelopeBytes, 80u);
    EXPECT_EQ(availability.reads.envelopeCalls, 1u);
    EXPECT_EQ(availability.reads.indexBytes, 32u * tiles);
    EXPECT_EQ(availability.reads.payloadBytes, 0u);
    EXPECT_EQ(availability.reads.payloadCalls, 0u);
    EXPECT_EQ(availability.reads.peakCodecBytes, 0u);
}

void expectCounts(const DensityBinding &binding, density::TileDimensions shape,
                  const std::vector<std::uint64_t> &expected, density::TileKey key = {0, 0})
{
    auto result = openDensityReader(binding, tileLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().availability.access, DatasetAccess::AvailableLimited);
    ASSERT_TRUE(result.value().reader);
    const auto tile = result.value().reader->read(key);
    if (const auto *error = std::get_if<density::Error>(&tile))
        FAIL() << error->detail.toStdString();
    const auto &actual = std::get<density::TileCounts>(tile);
    EXPECT_EQ(actual.shape, shape);
    EXPECT_EQ(actual.counts, expected);
}

class ProjectOpenV2 : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(area_.isValid());
        root_ = area_.filePath(QStringLiteral("исходный проект"));
        ASSERT_TRUE(QDir().mkpath(root_));
        manifest_ = QDir(root_).filePath(QStringLiteral("деталь.pc2dproj"));
        snapshot_.project.projectId = newId<ProjectId>().first;
        snapshot_.project.storageId = QUuid::createUuid();
        snapshot_.project.snapshotId = QUuid::createUuid();
        snapshot_.project.cell = 0x1.999999999999bp-4;
        source_ = QDir(root_).filePath(QStringLiteral("первичное облако.xyz"));
    }

    void makeMeasured(const QByteArray &points = fourPoints, std::initializer_list<double> cells = {1, 2, 0.5})
    {
        ASSERT_TRUE(writeBytes(source_, points));
        const auto temporaryCache = QDir(root_).filePath(QStringLiteral("seed.pc2dcache"));
        auto product = io::importAscXyz(source_, temporaryCache, root_, setupLimits, {});
        ASSERT_TRUE(product) << product.error().detail.toStdString();
        const auto metadata = product.value().cache.metadata();
        const auto summary = product.value().source;
        setCache(metadata, summary.bytesRead, summary.physicalLines);
        product.value().cache.releaseToOwner();
        ASSERT_TRUE(QDir().mkpath(QFileInfo(cachePath()).absolutePath()));
        ASSERT_TRUE(QFile::rename(temporaryCache, cachePath()));
        for (double cell : cells) {
            auto d = newMap();
            const auto path = QDir(root_).filePath(d.relativePath);
            auto built = density::buildDensityMap({cachePath(), metadata, cell, root_, path, buildLimits});
            if (const auto *error = std::get_if<density::BuildError>(&built))
                FAIL() << error->detail.toStdString();
            auto &dataset = std::get<density::BuildProduct>(built);
            dataset.file.releaseToOwner();
            d.fingerprint = independentFingerprint(readBytes(path));
            addMap(cell, dataset.grid.width(), dataset.grid.height(), std::move(d));
        }
        ASSERT_TRUE(QFile::remove(source_));
        if (!snapshot_.densityMaps.empty()) snapshot_.activeDensityMapId = snapshot_.densityMaps.front().id;
        ASSERT_NO_FATAL_FAILURE(save());
    }

    void setCache(cache::CacheMetadata metadata, std::uint64_t bytes, std::uint64_t lines)
    {
        snapshot_.project.source = {source_, bytes, lines};
        snapshot_.project.pointCacheId = metadata.id;
        snapshot_.project.datasets = {{pointCacheRelativePath(snapshot_.project.storageId, metadata.id), metadata}};
    }

    DensityDatasetDescriptor newMap() const
    {
        const auto [id, text] = newId<DensityMapId>();
        const auto d = QFileInfo(snapshot_.project.datasets[0].relativePath).path();
        return {id, d + u'/' + text + QStringLiteral(".pc2ddensity"), density::tileFormatVersion,
                {80, QByteArray(32, '\0')}, {}};
    }

    void addMap(double cell, std::uint64_t width, std::uint64_t height, DensityDatasetDescriptor descriptor)
    {
        snapshot_.densityMaps.push_back({descriptor.id, snapshot_.project.pointCacheId, cell,
            snapshot_.project.datasets[0].metadata.bounds, width, height, DensityBuildMethod::C1,
            density::tileSide, density::constructionGroupSide});
        snapshot_.densityDatasets.push_back(std::move(descriptor));
    }

    void save()
    {
        const auto result = encodeManifestV2(snapshot_, manifestLimits);
        ASSERT_TRUE(succeeded(result));
        ASSERT_TRUE(writeBytes(manifest_, result.value()));
    }

    QString cachePath() const { return QDir(root_).filePath(snapshot_.project.datasets[0].relativePath); }
    QString densityPath(std::size_t n) const { return QDir(root_).filePath(snapshot_.densityDatasets.at(n).relativePath); }

    void copyTo(const QString &destination) const
    {
        ASSERT_TRUE(QDir().mkpath(destination));
        const QDir output(destination);
        const auto cache = output.filePath(snapshot_.project.datasets[0].relativePath);
        ASSERT_TRUE(QDir().mkpath(QFileInfo(cache).absolutePath()));
        ASSERT_TRUE(QFile::copy(cachePath(), cache));
        ASSERT_TRUE(QFile::copy(manifest_, output.filePath(QFileInfo(manifest_).fileName())));
        for (std::size_t n = 0; n < snapshot_.densityDatasets.size(); ++n)
            ASSERT_TRUE(QFile::copy(densityPath(n), output.filePath(snapshot_.densityDatasets[n].relativePath)));
    }

    QTemporaryDir area_;
    QString root_, manifest_, source_;
    ProjectSnapshotV2 snapshot_;
};

TEST_F(ProjectOpenV2, OrderedCatalogWithReorderedDescriptorsAndOptionalChoice)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    const auto buildingOrder = snapshot_.densityDatasets;
    std::ranges::reverse(snapshot_.densityDatasets);
    const std::array shapes{density::TileDimensions{3, 2}, density::TileDimensions{2, 1}, density::TileDimensions{5, 3}};
    const std::array<std::vector<std::uint64_t>, 3> counts{{
        {2, 1, 0, 0, 0, 1}, {3, 1}, {2, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}};
    for (const bool active : {true, false}) {
        if (!active) snapshot_.activeDensityMapId.reset();
        ASSERT_NO_FATAL_FAILURE(save());
        const auto result = std::async(std::launch::async, [&] { return loadProjectV2(manifest_, openLimits); }).get();
        ASSERT_TRUE(succeeded(result));
        const auto &loaded = result.value();
        EXPECT_EQ(loaded.manifestDigest, QCryptographicHash::hash(readBytes(manifest_), QCryptographicHash::Sha256));
        EXPECT_EQ(loaded.manifestPath, QFileInfo(manifest_).canonicalFilePath());
        EXPECT_EQ(loaded.root, QFileInfo(root_).canonicalFilePath());
        EXPECT_EQ(std::bit_cast<std::uint64_t>(loaded.snapshot.project.cell),
                  std::bit_cast<std::uint64_t>(snapshot_.project.cell));
        EXPECT_EQ(loaded.snapshot.project.projectId, snapshot_.project.projectId);
        EXPECT_EQ(loaded.snapshot.project.storageId, snapshot_.project.storageId);
        EXPECT_EQ(loaded.snapshot.project.snapshotId, snapshot_.project.snapshotId);
        EXPECT_EQ(loaded.snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
        EXPECT_EQ(loaded.boundaryComparisons, 0u);
        EXPECT_EQ(loaded.peakOpenFiles, 2u);
        EXPECT_EQ(loaded.pointCacheAvailability.access, CacheAccess::AvailableLimited);
        EXPECT_TRUE(loaded.pointCacheIdentity);
        EXPECT_EQ(loaded.pointCacheAvailability.reads.readBytes, 73728u);
        EXPECT_EQ(loaded.pointCacheAvailability.reads.pointPages, 0u);
        EXPECT_EQ(loaded.pointCache.cacheId, snapshot_.project.pointCacheId);
        EXPECT_EQ(loaded.pointCache.sourcePath, std::filesystem::path(source_.toStdWString()));
        EXPECT_EQ(loaded.pointCache.sourceLines, 4u);
        EXPECT_EQ(loaded.pointCache.sourceBytes, static_cast<std::uint64_t>(QByteArrayView(fourPoints).size()));
        EXPECT_EQ(loaded.pointCache.pointCount, 4u);
        EXPECT_EQ(loaded.pointCache.cachePath(), std::filesystem::path(cachePath().toStdWString()));
        ASSERT_EQ(loaded.densityMaps.size(), shapes.size());
        for (std::size_t n = 0; n < shapes.size(); ++n) {
            SCOPED_TRACE(n);
            const auto &mapped = loaded.densityMaps.at(n);
            EXPECT_EQ(mapped.id, snapshot_.densityMaps.at(n).id);
            EXPECT_EQ(mapped.grid.origin().x, 0.0);
            EXPECT_EQ(mapped.grid.origin().y, 0.0);
            EXPECT_EQ(mapped.grid.maximum().x, 2.5);
            EXPECT_EQ(mapped.grid.maximum().y, 1.5);
            EXPECT_EQ(mapped.grid.cell(), snapshot_.densityMaps.at(n).cell);
            EXPECT_EQ(mapped.grid.width(), shapes[n].width);
            EXPECT_EQ(mapped.grid.height(), shapes[n].height);
            EXPECT_EQ(loaded.snapshot.densityMaps[n].cacheId, loaded.pointCache.cacheId);
            EXPECT_EQ(mapped.rough.outerContour, ResultStatus::Missing);
            EXPECT_EQ(mapped.rough.holes, ResultStatus::Missing);
            EXPECT_EQ(mapped.rough.holeGroups, ResultStatus::Missing);
            EXPECT_EQ(mapped.binding.relativePath, buildingOrder[n].relativePath);
            EXPECT_EQ(mapped.binding.fingerprint.fileSize, buildingOrder[n].fingerprint.fileSize);
            EXPECT_EQ(QByteArray(reinterpret_cast<const char *>(mapped.binding.fingerprint.envelopeSha256.data()), 32),
                      buildingOrder[n].fingerprint.envelopeSha256);
            expectMetadataReads(mapped.availability, 1);
            expectCounts(mapped.binding, shapes[n], counts[n]);
            expectUnleased(QDir(root_).filePath(mapped.binding.relativePath));
        }
        expectUnleased(cachePath());
        expectUnleased(manifest_);
    }
    const auto legacy = loadProject(manifest_, manifestLimits, openLimits.pointCache);
    ASSERT_FALSE(legacy);
    EXPECT_EQ(legacy.error().code, ErrorCode::UnsupportedVersion);
}

TEST_F(ProjectOpenV2, AvailableMapsSurviveMissingCacheAndMissingActiveMap)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    const auto firstMap = readBytes(densityPath(0));
    ASSERT_TRUE(QFile::remove(densityPath(0)));
    const auto hiddenCache = cachePath() + QStringLiteral(".hidden");
    ASSERT_TRUE(QFile::rename(cachePath(), hiddenCache));
    auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    const auto &partial = result.value();
    EXPECT_EQ(partial.pointCacheAvailability.access, CacheAccess::Missing);
    EXPECT_FALSE(partial.pointCacheIdentity);
    EXPECT_EQ(partial.pointCacheAvailability.reads.pointPages, 0u);
    EXPECT_EQ(partial.snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
    ASSERT_EQ(partial.densityMaps.size(), 3u);
    expectUnavailable(partial.densityMaps[0].availability, DatasetAccess::Missing);
    EXPECT_EQ(partial.densityMaps[0].binding.relativePath, snapshot_.densityDatasets[0].relativePath);
    EXPECT_EQ(partial.densityMaps[0].binding.fingerprint.fileSize, static_cast<std::uint64_t>(firstMap.size()));
    expectCounts(partial.densityMaps[1].binding, {2, 1}, {3, 1});

    snapshot_.densityDatasets[0].omission = DatasetOmission::Missing;
    ASSERT_TRUE(writeBytes(densityPath(0), firstMap));
    ASSERT_TRUE(QFile::rename(hiddenCache, cachePath()));
    ASSERT_NO_FATAL_FAILURE(save());
    const auto cacheLock = openNative(cachePath(), GENERIC_READ, 0);
    ASSERT_NE(cacheLock, INVALID_HANDLE_VALUE);
    const auto closeCache = qScopeGuard([&] { CloseHandle(cacheLock); });
    const auto dLock = openNative(densityPath(1), GENERIC_READ, 0);
    ASSERT_NE(dLock, INVALID_HANDLE_VALUE);
    const auto closeD = qScopeGuard([&] { CloseHandle(dLock); });
    result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::FileIO);
    EXPECT_FALSE(result.value().pointCacheIdentity);
    ASSERT_TRUE(result.value().pointCacheAvailability.pathError);
    EXPECT_EQ(result.value().pointCacheAvailability.pathError->systemCode, ERROR_SHARING_VIOLATION);
    EXPECT_EQ(result.value().snapshot.densityDatasets[0].omission, DatasetOmission::Missing);
    expectMetadataReads(result.value().densityMaps[0].availability, 1);
    expectCounts(result.value().densityMaps[0].binding, {3, 2}, {2, 1, 0, 0, 0, 1});
    expectUnavailable(result.value().densityMaps[1].availability, DatasetAccess::FileIO);
    ASSERT_TRUE(result.value().densityMaps[1].availability.pathError);
    EXPECT_EQ(result.value().densityMaps[1].availability.pathError->systemCode, ERROR_SHARING_VIOLATION);
    expectMetadataReads(result.value().densityMaps[2].availability, 1);
}

TEST_F(ProjectOpenV2, EmptyCatalogNeverReadsDensityAndRetainsNoChoice)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {}));
    const auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_TRUE(result.value().densityMaps.empty());
    EXPECT_FALSE(result.value().snapshot.activeDensityMapId);
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_EQ(result.value().pointCacheAvailability.reads.pointPages, 0u);
    auto tiny = openLimits;
    tiny.manifest.maxBytes = static_cast<std::uint64_t>(QFileInfo(manifest_).size()) - 1;
    const auto rejected = loadProjectV2(manifest_, tiny);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code, ErrorCode::BudgetExceeded);
}

void writeDensity(const QString &path, density::TileDimensions shape, std::span<const std::uint64_t> counts)
{
    auto created = density::TileWriter::create(path, shape, tileLimits);
    if (const auto *error = std::get_if<density::Error>(&created)) FAIL() << error->detail.toStdString();
    auto &writer = std::get<std::unique_ptr<density::TileWriter>>(created);
    if (!counts.empty()) {
        const auto appended = writer->append({0, 0}, counts);
        ASSERT_FALSE(appended) << appended->detail.toStdString();
    }
    auto completed = writer->finish();
    if (const auto *error = std::get_if<density::Error>(&completed)) FAIL() << error->detail.toStdString();
    std::get<cache::PublishedFile>(completed).releaseToOwner();
}

TEST_F(ProjectOpenV2, RejectsReplacementEvenWhenSizeAndDimensionsMatch)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    const auto loaded = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(loaded));
    ASSERT_EQ(loaded.value().densityMaps.size(), 1u);
    const auto &binding = loaded.value().densityMaps[0].binding;
    const auto original = readBytes(densityPath(0));
    ASSERT_TRUE(QFile::remove(densityPath(0)));
    ASSERT_NO_FATAL_FAILURE(writeDensity(densityPath(0), {2, 1}, std::array<std::uint64_t, 2>{1, 3}));
    const auto wrong = readBytes(densityPath(0));
    ASSERT_EQ(wrong.size(), original.size());
    ASSERT_NE(independentFingerprint(wrong).envelopeSha256, independentFingerprint(original).envelopeSha256);
    auto reopened = openDensityReader(binding, tileLimits);
    ASSERT_TRUE(succeeded(reopened));
    expectUnavailable(reopened.value().availability, DatasetAccess::Corrupt);
    EXPECT_FALSE(reopened.value().reader);

    // Test the independent dimension check even when the expected digest matches the new file.
    ASSERT_TRUE(QFile::remove(densityPath(0)));
    ASSERT_NO_FATAL_FAILURE(writeDensity(densityPath(0), {2, 2}, std::array<std::uint64_t, 4>{1, 3, 0, 0}));
    snapshot_.densityDatasets[0].fingerprint = independentFingerprint(readBytes(densityPath(0)));
    ASSERT_NO_FATAL_FAILURE(save());
    const auto resized = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(resized));
    expectUnavailable(resized.value().densityMaps[0].availability, DatasetAccess::Corrupt);

    snapshot_.densityDatasets[0].fingerprint = independentFingerprint(original);
    ASSERT_NO_FATAL_FAILURE(save());
    ASSERT_TRUE(writeBytes(densityPath(0), original + '\0'));
    const auto longer = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(longer));
    expectUnavailable(longer.value().densityMaps[0].availability, DatasetAccess::Corrupt);
}

TEST_F(ProjectOpenV2, BadEnvelopeIsPerDatasetAndVersionRemainsDistinguishable)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    auto unsupported = readBytes(densityPath(0));
    qToLittleEndian<std::uint32_t>(2, unsupported.data() + 8);
    qToLittleEndian(referenceCrc32(QByteArrayView(unsupported).first(76)), unsupported.data() + 76);
    ASSERT_TRUE(writeBytes(densityPath(0), unsupported));
    auto corrupt = readBytes(densityPath(1));
    corrupt[0] = 'Z';
    ASSERT_TRUE(writeBytes(densityPath(1), corrupt));
    const auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    ASSERT_EQ(result.value().densityMaps.size(), 3u);
    expectUnavailable(result.value().densityMaps[0].availability, DatasetAccess::Unsupported);
    expectUnavailable(result.value().densityMaps[1].availability, DatasetAccess::Corrupt);
    expectMetadataReads(result.value().densityMaps[2].availability, 1);
}

TEST_F(ProjectOpenV2, PayloadDamageIsDeferredAndOnlyAbsentKeysReturnZero)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(sixPoints, {1, 1}));
    EXPECT_NE(snapshot_.densityMaps[0].id, snapshot_.densityMaps[1].id);
    EXPECT_EQ(readBytes(densityPath(0)), readBytes(densityPath(1)));
    auto damaged = readBytes(densityPath(0));
    damaged[80] = '\0'; // Break the first zlib header without changing header, index or file size.
    EXPECT_EQ(independentFingerprint(damaged).envelopeSha256, snapshot_.densityDatasets[0].fingerprint.envelopeSha256);
    ASSERT_TRUE(writeBytes(densityPath(0), damaged));
    const auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    ASSERT_EQ(result.value().densityMaps.size(), 2u);
    for (const auto &mapped : result.value().densityMaps) expectMetadataReads(mapped.availability, 3);

    const auto &binding = result.value().densityMaps[0].binding;
    auto opened = openDensityReader(binding, tileLimits);
    ASSERT_TRUE(succeeded(opened));
    ASSERT_TRUE(opened.value().reader);
    auto &reader = *opened.value().reader;
    const auto occupied = reader.read({0, 0});
    const auto *error = std::get_if<density::Error>(&occupied);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, density::ErrorCode::Corrupt);
    const auto payloadReads = reader.metrics().payloadCalls;
    EXPECT_EQ(payloadReads, 1u);
    const auto absent = reader.read({1, 1});
    ASSERT_TRUE(std::holds_alternative<density::TileCounts>(absent));
    EXPECT_EQ(std::get<density::TileCounts>(absent).counts, std::vector<std::uint64_t>{0});
    EXPECT_EQ(reader.metrics().payloadCalls, payloadReads);

    for (const auto access : std::array<DWORD, 2>{GENERIC_WRITE, DELETE}) {
        const auto denied = openNative(densityPath(0), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        const auto code = GetLastError();
        EXPECT_EQ(denied, INVALID_HANDLE_VALUE);
        if (denied != INVALID_HANDLE_VALUE) CloseHandle(denied);
        EXPECT_EQ(code, ERROR_SHARING_VIOLATION);
    }
    opened.value().reader.reset();
    expectUnleased(densityPath(0));
    EXPECT_TRUE(QFile::remove(densityPath(0)));
}

TEST_F(ProjectOpenV2, ExactGridBudgetIsSharedAcrossBothAxesAndMissingMaps)
{
    constexpr double origin = 0x1p52;
    setCache({cache::CacheId::create(), 2, {origin, origin + 10, origin + 3, origin + 12}, false}, 20, 2);
    addMap(1, 3, 2, newMap());
    addMap(1, 3, 2, newMap());
    snapshot_.activeDensityMapId = snapshot_.densityMaps.at(1).id;
    ASSERT_NO_FATAL_FAILURE(save());

    auto limits = openLimits;
    limits.maxBoundaryComparisons = 10;
    const auto full = loadProjectV2(manifest_, limits);
    ASSERT_TRUE(succeeded(full));
    EXPECT_EQ(full.value().boundaryComparisons, 10u);
    EXPECT_EQ(full.value().snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
    ASSERT_EQ(full.value().densityMaps.size(), 2u);
    for (const auto &mapped : full.value().densityMaps) {
        expectUnavailable(mapped.availability, DatasetAccess::Missing);
        const auto &grid = mapped.grid;
        const auto cell = grid.cellIndex({origin + 3, origin + 12});
        ASSERT_TRUE(std::holds_alternative<RasterCellIndex>(cell));
        EXPECT_EQ(std::get<RasterCellIndex>(cell).x, 2u);
        EXPECT_EQ(std::get<RasterCellIndex>(cell).y, 1u);
    }
    limits.maxBoundaryComparisons = 9;
    const auto shortBudget = loadProjectV2(manifest_, limits);
    ASSERT_FALSE(shortBudget);
    EXPECT_EQ(shortBudget.error().code, ErrorCode::BudgetExceeded);
    EXPECT_TRUE(shortBudget.error().field.contains(QFileInfo(densityPath(1)).completeBaseName()));
    expectUnleased(manifest_);
}

TEST_F(ProjectOpenV2, CollapsedRoundingFailsOpenEvenForMissingDensity)
{
    constexpr double origin = 0x1p53;
    setCache({cache::CacheId::create(), 2, {origin, 0, origin + 2, 0}, false}, 20, 2);
    addMap(1, 2, 1, newMap());
    ASSERT_NO_FATAL_FAILURE(save()); // T1's cheaper necessary conditions allow this width.
    ASSERT_TRUE(succeeded(decodeManifestV2(readBytes(manifest_), manifestLimits)));
    auto limits = openLimits;
    limits.maxBoundaryComparisons = 4;
    const auto result = loadProjectV2(manifest_, limits);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
    EXPECT_TRUE(result.error().field.contains(QFileInfo(densityPath(0)).completeBaseName()));
}

TEST_F(ProjectOpenV2, FastPathKeepsSignedZeroAndHugeDegenerateGridWithZeroExactBudget)
{
    constexpr std::uint64_t width = std::uint64_t{1} << 50;
    setCache({cache::CacheId::create(), 2, {-0.0, -0.0, double(width), -0.0}, false}, 20, 2);
    auto descriptor = newMap();
    const auto path = QDir(root_).filePath(descriptor.relativePath);
    ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath()));
    ASSERT_NO_FATAL_FAILURE(writeDensity(path, {width, 1}, {}));
    descriptor.fingerprint = independentFingerprint(readBytes(path));
    ASSERT_EQ(descriptor.fingerprint.fileSize, 80u);
    addMap(1, width, 1, std::move(descriptor));
    ASSERT_NO_FATAL_FAILURE(save());
    const auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().boundaryComparisons, 0u);
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::Missing);
    ASSERT_EQ(result.value().densityMaps.size(), 1u);
    const auto &map = result.value().densityMaps.at(0);
    const auto &grid = map.grid;
    EXPECT_EQ(grid.width(), width);
    EXPECT_EQ(grid.height(), 1u);
    constexpr auto minusZero = std::uint64_t{1} << 63;
    EXPECT_EQ(std::bit_cast<std::uint64_t>(grid.origin().x), minusZero);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(grid.origin().y), minusZero);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(grid.maximum().y), minusZero);
    expectMetadataReads(map.availability, 0);
    EXPECT_EQ(map.availability.reads.indexCalls, 0u);
    EXPECT_EQ(map.availability.reads.peakIndexBytes, 0u);
    expectUnleased(path);
}

TEST_F(ProjectOpenV2, DatasetLimitsRejectWholePreparationAndReleaseTheLeases)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    const auto cancelled = loadProjectV2(manifest_, openLimits, [] { return true; });
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);
    auto limits = openLimits;
    limits.pointCache.maxOpenFiles = 1;
    const auto missingHandleBudget = loadProjectV2(manifest_, limits);
    ASSERT_FALSE(missingHandleBudget);
    EXPECT_EQ(missingHandleBudget.error().code, ErrorCode::BudgetExceeded);
    limits = openLimits;
    limits.density.indexBytes = 0;
    const auto missingIndexBudget = loadProjectV2(manifest_, limits);
    ASSERT_FALSE(missingIndexBudget);
    EXPECT_EQ(missingIndexBudget.error().code, ErrorCode::BudgetExceeded);
    limits = openLimits;
    limits.density.fileBytes = snapshot_.densityDatasets[0].fingerprint.fileSize - 1;
    const auto missingFileBudget = loadProjectV2(manifest_, limits);
    ASSERT_FALSE(missingFileBudget);
    EXPECT_EQ(missingFileBudget.error().code, ErrorCode::BudgetExceeded);
    expectUnleased(manifest_);
    expectUnleased(cachePath());
    for (std::size_t n = 0; n < snapshot_.densityDatasets.size(); ++n) expectUnleased(densityPath(n));
}

TEST_F(ProjectOpenV2, CacheReserveIncludesAbsolutePathUtf16Units)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {}));
    const auto destination = root_ + QStringLiteral("-\U0001F4D0");
    ASSERT_NO_FATAL_FAILURE(copyTo(destination));
    const auto relocatedManifest = QDir(destination).filePath(QFileInfo(manifest_).fileName());
    const auto &descriptor = snapshot_.project.datasets.front();
    const auto originalSlot = QFileInfo(cachePath()).canonicalFilePath();
    const auto relocatedSlot = QFileInfo(QDir(destination).filePath(descriptor.relativePath)).canonicalFilePath();
    ASSERT_FALSE(originalSlot.isEmpty());
    ASSERT_EQ(relocatedSlot.size() - originalSlot.size(), 3); // Hyphen and a surrogate pair.

    constexpr std::uint64_t bufferBytes = 188200; // Encoded page, 2726 records and one frame on x64.
    const auto reserveFor = [](qsizetype pathUnits) {
        return 65536 + bufferBytes + 16 * static_cast<std::uint64_t>(pathUnits);
    };
    EXPECT_EQ(reserveFor(relocatedSlot.size()) - reserveFor(originalSlot.size()), 48u);
    const std::array fixtures{std::pair{manifest_, originalSlot}, std::pair{relocatedManifest, relocatedSlot}};
    for (const auto &[manifest, slot] : fixtures) {
        const auto reserve = reserveFor(slot.size());
        SCOPED_TRACE(testing::Message() << "UTF-16 path units: " << slot.size() << ", reserve bytes: " << reserve);
        auto limits = openLimits;
        limits.pointCache.memoryBytes = reserve;
        QStringList names{slot};
        if (const auto relative = QDir::current().relativeFilePath(slot); QDir::isRelativePath(relative))
            names.push_back(relative);
        for (const auto &name : names) {
            const auto opened = cache::CacheReader::open(name, limits.pointCache);
            ASSERT_TRUE(opened) << opened.error().detail.toStdString();
            EXPECT_EQ(opened.value()->index().height, 1u);
            EXPECT_EQ(opened.value()->statistics().bufferBytes, bufferBytes);
            auto insufficient = limits.pointCache;
            --insufficient.memoryBytes;
            const auto rejected = cache::CacheReader::open(name, insufficient);
            ASSERT_FALSE(rejected);
            EXPECT_EQ(rejected.error().code, cache::ErrorCode::ResourceExhausted);
            EXPECT_EQ(rejected.error().phase, cache::Phase::CacheRead);
            EXPECT_EQ(rejected.error().operation, cache::Operation::Open);
        }

        --limits.pointCache.memoryBytes;
        if (const auto rejected = loadProjectV2(manifest, limits); rejected) {
            ADD_FAILURE() << "Open v2 accepted reserve minus one with Cache identity confirmed: "
                          << rejected.value().pointCacheIdentity.has_value();
        } else {
            EXPECT_EQ(rejected.error().code, ErrorCode::BudgetExceeded);
        }
        expectUnleased(manifest);
        expectUnleased(slot);

        constexpr DWORD shareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const auto handle = openNative(slot, FILE_READ_ATTRIBUTES, shareAll);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const auto identity = observeDatasetFileIdentity(handle);
        EXPECT_TRUE(CloseHandle(handle));
        ASSERT_TRUE(succeeded(identity));

        ++limits.pointCache.memoryBytes;
        unsigned guardedCheckpoints = 0;
        const auto result = loadProjectV2(manifest, limits, [&] {
            unsigned blocked = 0;
            for (const DWORD access : std::array<DWORD, 2>{GENERIC_WRITE, DELETE}) {
                const auto attempt = openNative(slot, access, shareAll);
                if (attempt == INVALID_HANDLE_VALUE) {
                    EXPECT_EQ(GetLastError(), ERROR_SHARING_VIOLATION);
                    ++blocked;
                } else {
                    EXPECT_TRUE(CloseHandle(attempt));
                }
            }
            EXPECT_NE(blocked, 1u);
            if (blocked == 2) ++guardedCheckpoints;
            return false;
        });
        ASSERT_TRUE(succeeded(result));
        const auto &loaded = result.value();
        EXPECT_GE(guardedCheckpoints, 3u);
        EXPECT_EQ(loaded.pointCacheAvailability.access, CacheAccess::AvailableLimited);
        ASSERT_TRUE(loaded.pointCacheIdentity);
        EXPECT_EQ(*loaded.pointCacheIdentity, identity.value());
        EXPECT_EQ(loaded.pointCache.cacheId, descriptor.metadata.id);
        EXPECT_EQ(loaded.pointCache.pointCount, descriptor.metadata.pointCount);
        EXPECT_EQ(loaded.pointCache.cachePath(), std::filesystem::path(slot.toStdWString()));
        const auto &reads = loaded.pointCacheAvailability.reads;
        EXPECT_EQ(reads.readBytes, 73728u);
        EXPECT_EQ(reads.readOperations, 3u);
        EXPECT_EQ(reads.indexPages, 1u);
        EXPECT_EQ(reads.pointPages, 0u);
        EXPECT_EQ(reads.bufferBytes, bufferBytes);
        EXPECT_EQ(reads.traversalFrames, 1u);
        EXPECT_EQ(loaded.peakOpenFiles, 2u);
        expectUnleased(manifest);
        expectUnleased(slot);
    }
}

TEST_F(ProjectOpenV2, UnicodeRelocationAndLongPathRebindEveryProvenance)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    const auto moved = area_.filePath(QStringLiteral("перенесённый каталог/")) + QString(150, u'Я')
        + u'/' + QString(150, u'Д');
    ASSERT_NO_FATAL_FAILURE(copyTo(moved));
    const auto newManifest = QDir(moved).filePath(QFileInfo(manifest_).fileName());
    const auto result = loadProjectV2(newManifest, openLimits);
    ASSERT_TRUE(succeeded(result));
    const auto &loaded = result.value();
    EXPECT_EQ(loaded.root, QFileInfo(moved).canonicalFilePath());
    EXPECT_EQ(loaded.manifestPath, QFileInfo(newManifest).canonicalFilePath());
    EXPECT_EQ(loaded.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_EQ(loaded.densityMaps.size(), 3u);
    const auto newCache = QDir(loaded.root).filePath(snapshot_.project.datasets[0].relativePath);
    EXPECT_EQ(loaded.pointCache.cachePath(), std::filesystem::path(newCache.toStdWString()));
    EXPECT_EQ(loaded.pointCache.sourcePath, std::filesystem::path(source_.toStdWString()));
    for (const auto &mapped : loaded.densityMaps) {
        EXPECT_EQ(mapped.binding.root, loaded.root);
        expectMetadataReads(mapped.availability, 1);
    }
    expectCounts(loaded.densityMaps[0].binding, {3, 2}, {2, 1, 0, 0, 0, 1});
}

TEST_F(ProjectOpenV2, CrossVolumeCopyRebindsCountsAndCache)
{
    QTemporaryDir destination(QString::fromUtf8(OPEN_V2_TEST_WORKSPACE) + QStringLiteral("/open-v2-volume-XXXXXX"));
    ASSERT_TRUE(destination.isValid());
    if (QStorageInfo(area_.path()).device() == QStorageInfo(destination.path()).device())
        GTEST_SKIP() << "TEMP and build are on the same volume; rerun with TEMP on another volume";
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    ASSERT_NO_FATAL_FAILURE(copyTo(destination.path()));
    const auto original = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(original));
    const auto moved = loadProjectV2(destination.filePath(QFileInfo(manifest_).fileName()), openLimits);
    ASSERT_TRUE(succeeded(moved));
    const auto &rebound = moved.value();
    EXPECT_EQ(rebound.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_NE(rebound.pointCacheIdentity, original.value().pointCacheIdentity);
    EXPECT_EQ(rebound.snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
    EXPECT_EQ(rebound.manifestDigest, original.value().manifestDigest);
    ASSERT_EQ(rebound.densityMaps.size(), 1u);
    EXPECT_NE(rebound.densityMaps[0].availability.identity, original.value().densityMaps[0].availability.identity);
    expectCounts(rebound.densityMaps[0].binding, {2, 1}, {3, 1});
}

TEST_F(ProjectOpenV2, LoopbackUncLoadsCacheAndDensityFromTheSameRoot)
{
    const auto localRoot = QFileInfo(root_).canonicalFilePath();
    if (localRoot.size() < 3 || localRoot.at(1) != u':' || localRoot.at(2) != u'/')
        GTEST_SKIP() << "The fixture root has no local drive path";
    const auto remote = QStringLiteral("//localhost/%1$%2").arg(localRoot.at(0)).arg(localRoot.mid(2));
    if (!QFileInfo(remote).isDir()) GTEST_SKIP() << "The current token cannot use the loopback drive share";
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    const auto result = loadProjectV2(QDir(remote).filePath(QFileInfo(manifest_).fileName()), openLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_EQ(result.value().pointCacheAvailability.reads.pointPages, 0u);
    ASSERT_EQ(result.value().densityMaps.size(), 1u);
    expectMetadataReads(result.value().densityMaps[0].availability, 1);
    expectCounts(result.value().densityMaps[0].binding, {2, 1}, {3, 1});
}

void createJunction(const QString &link, const QString &target)
{
    QProcess command;
    command.start(QStringLiteral("cmd.exe"), {QStringLiteral("/d"), QStringLiteral("/c"), QStringLiteral("mklink"),
        QStringLiteral("/J"), QDir::toNativeSeparators(link), QDir::toNativeSeparators(target)});
    ASSERT_TRUE(command.waitForFinished()) << command.errorString().toStdString();
    ASSERT_EQ(command.exitStatus(), QProcess::NormalExit);
    ASSERT_EQ(command.exitCode(), 0) << command.readAllStandardError().toStdString();
}

TEST_F(ProjectOpenV2, PreparedCatalogUsesPhysicalLocationsAndRejectsJunctionAboveRoot)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {1, 2}));
    const DatasetLocationV2 cache{area_.filePath(QStringLiteral("cache-attempt")), QStringLiteral("cache.pc2dcache")};
    const auto secondParent = area_.filePath(QStringLiteral("other-attempts"));
    const std::array maps{
        DatasetLocationV2{area_.filePath(QStringLiteral("first-attempt")), QStringLiteral("density.d")},
        DatasetLocationV2{QDir(secondParent).filePath(QStringLiteral("second-attempt")), QStringLiteral("density.d")}};
    ASSERT_TRUE(QDir().mkpath(cache.root));
    ASSERT_TRUE(QDir().mkpath(maps[0].root));
    ASSERT_TRUE(QDir().mkpath(maps[1].root));
    ASSERT_TRUE(QFile::rename(cachePath(), QDir(cache.root).filePath(cache.relativePath)));
    ASSERT_TRUE(QFile::rename(densityPath(0), QDir(maps[0].root).filePath(maps[0].relativePath)));
    ASSERT_TRUE(QFile::rename(densityPath(1), QDir(maps[1].root).filePath(maps[1].relativePath)));
    ASSERT_TRUE(QFile::remove(manifest_));
    snapshot_.activeDensityMapId = snapshot_.densityMaps.back().id;
    std::ranges::reverse(snapshot_.densityDatasets);

    auto result = prepareProjectV2(snapshot_, cache, maps, openLimits);
    ASSERT_TRUE(succeeded(result));
    const auto &loaded = result.value();
    EXPECT_TRUE(loaded.manifestDigest.isEmpty());
    EXPECT_TRUE(loaded.manifestPath.isEmpty());
    EXPECT_EQ(loaded.snapshot.project.datasets.front().relativePath, snapshot_.project.datasets.front().relativePath);
    EXPECT_EQ(loaded.snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
    EXPECT_EQ(loaded.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_EQ(loaded.pointCacheAvailability.reads.readBytes, 73728u);
    EXPECT_EQ(loaded.pointCacheAvailability.reads.pointPages, 0u);
    EXPECT_EQ(loaded.peakOpenFiles, 2u);
    EXPECT_EQ(loaded.pointCache.cachePath(), std::filesystem::path(QDir(cache.root).filePath(cache.relativePath).toStdWString()));
    ASSERT_EQ(loaded.densityMaps.size(), maps.size());
    for (std::size_t n = 0; n < maps.size(); ++n) {
        EXPECT_EQ(loaded.densityMaps[n].id, snapshot_.densityMaps[n].id);
        EXPECT_EQ(loaded.densityMaps[n].binding.root, maps[n].root);
        EXPECT_EQ(loaded.densityMaps[n].binding.relativePath, maps[n].relativePath);
        expectMetadataReads(loaded.densityMaps[n].availability, 1);
        expectUnleased(QDir(maps[n].root).filePath(maps[n].relativePath));
    }
    expectCounts(loaded.densityMaps[0].binding, {3, 2}, {2, 1, 0, 0, 0, 1});
    expectCounts(loaded.densityMaps[1].binding, {2, 1}, {3, 1});

    const auto outside = area_.filePath(QStringLiteral("outside-parent"));
    ASSERT_TRUE(QDir().rename(secondParent, outside));
    ASSERT_NO_FATAL_FAILURE(createJunction(secondParent, outside));
    const auto removeJunction = qScopeGuard([&] {
        EXPECT_TRUE(RemoveDirectoryW(cache::file::nativeWindowsPath(secondParent).c_str()));
    });
    result = prepareProjectV2(snapshot_, cache, maps, openLimits);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().snapshot.activeDensityMapId, snapshot_.activeDensityMapId);
    expectMetadataReads(result.value().densityMaps[0].availability, 1);
    const auto &unsafe = result.value().densityMaps[1];
    expectUnavailable(unsafe.availability, DatasetAccess::UnsafePath);
    EXPECT_EQ(unsafe.binding.root, maps[1].root);
    EXPECT_EQ(unsafe.availability.reads.envelopeCalls, 0u);
    ASSERT_TRUE(unsafe.availability.pathError);
    EXPECT_TRUE(unsafe.availability.pathError->detail.contains(QStringLiteral("Dataset root crosses")));
}

TEST_F(ProjectOpenV2, JunctionEscapeIsUnsafeEvenWithMissingLeaf)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    const auto slot = QFileInfo(densityPath(0)).absolutePath();
    const auto outside = area_.filePath(QStringLiteral("outside"));
    ASSERT_TRUE(QDir().rename(slot, outside));
    ASSERT_NO_FATAL_FAILURE(createJunction(slot, outside));
    const auto removeJunction = qScopeGuard([&] {
        EXPECT_TRUE(RemoveDirectoryW(cache::file::nativeWindowsPath(slot).c_str()));
    });
    auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    ASSERT_EQ(result.value().densityMaps.size(), 1u);
    expectUnavailable(result.value().densityMaps[0].availability, DatasetAccess::UnsafePath);
    EXPECT_EQ(result.value().densityMaps[0].availability.reads.envelopeCalls, 0u);
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::UnsafePath);
    ASSERT_TRUE(QFile::remove(QDir(outside).filePath(QFileInfo(densityPath(0)).fileName())));
    result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    expectUnavailable(result.value().densityMaps[0].availability, DatasetAccess::UnsafePath);
    EXPECT_EQ(result.value().densityMaps[0].availability.reads.envelopeCalls, 0u);
}

TEST_F(ProjectOpenV2, FileSymlinkCannotSubstituteTheExpectedDataset)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    const auto outside = area_.filePath(QStringLiteral("outside.pc2ddensity"));
    const auto path = densityPath(0);
    ASSERT_TRUE(QFile::rename(path, outside));
    const auto nativePath = cache::file::nativeWindowsPath(path);
    if (!CreateSymbolicLinkW(nativePath.c_str(), cache::file::nativeWindowsPath(outside).c_str(),
                            SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        const auto code = GetLastError();
        if (code == ERROR_PRIVILEGE_NOT_HELD || code == ERROR_INVALID_PARAMETER)
            GTEST_SKIP() << "Windows file symlink privilege unavailable: " << code;
        FAIL() << "Cannot create fixture symlink: " << code;
    }
    const auto removeLink = qScopeGuard([&] { EXPECT_TRUE(DeleteFileW(nativePath.c_str())); });
    const auto result = loadProjectV2(manifest_, openLimits);
    ASSERT_TRUE(succeeded(result));
    ASSERT_EQ(result.value().densityMaps.size(), 1u);
    expectUnavailable(result.value().densityMaps[0].availability, DatasetAccess::UnsafePath);
    EXPECT_EQ(result.value().densityMaps[0].availability.reads.envelopeCalls, 0u);
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_TRUE(QFileInfo::exists(outside));
}

TEST_F(ProjectOpenV2, DirectorySubstitutionBetweenResolveAndOpenCannotReadThroughJunction)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(fourPoints, {2}));
    const auto slot = QFileInfo(densityPath(0)).absolutePath();
    const auto outside = area_.filePath(QStringLiteral("outside"));
    bool swapped = false;
    const auto removeJunction = qScopeGuard([&] {
        if (swapped) EXPECT_TRUE(RemoveDirectoryW(cache::file::nativeWindowsPath(slot).c_str()));
    });
    const auto result = ProjectOpenV2TestAccess::loadProject(manifest_, openLimits, {},
        [&](DensityCheckPoint checkpoint, const QString &path) -> std::uint32_t {
            if (checkpoint != DensityCheckPoint::BeforeOpen) return 0;
            EXPECT_EQ(path, densityPath(0));
            if (!QDir().rename(slot, outside)) {
                ADD_FAILURE() << "Cannot rename the disposable dataset directory";
                return ERROR_ACCESS_DENIED;
            }
            createJunction(slot, outside);
            swapped = QFileInfo(slot).isDir();
            return 0;
        });
    ASSERT_TRUE(swapped);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_EQ(result.value().densityMaps.size(), 1u);
    const auto &availability = result.value().densityMaps[0].availability;
    expectUnavailable(availability, DatasetAccess::UnsafePath);
    EXPECT_EQ(availability.reads.envelopeCalls, 0u);
    expectUnleased(QDir(outside).filePath(QFileInfo(densityPath(0)).fileName()));
}

TEST_F(ProjectOpenV2, NativeResourceFailuresAbortButIdentityIoIsPerMap)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured());
    constexpr std::array failures{std::pair{DensityCheckPoint::BeforeOpen, ERROR_NOT_ENOUGH_MEMORY},
        std::pair{DensityCheckPoint::BeforeIdentity, ERROR_NO_SYSTEM_RESOURCES},
        std::pair{DensityCheckPoint::BeforeRecheck, ERROR_NOT_ENOUGH_QUOTA}};
    for (const auto &[stage, expectedCode] : failures) {
        SCOPED_TRACE(expectedCode);
        const auto result = ProjectOpenV2TestAccess::loadProject(manifest_, openLimits, {},
            [&](DensityCheckPoint at, const QString &path) -> std::uint32_t {
                return at == stage && path == densityPath(1) ? expectedCode : 0;
            });
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::ResourceExhausted);
        EXPECT_EQ(result.error().systemCode, expectedCode);
        EXPECT_TRUE(result.error().field.contains(QFileInfo(densityPath(1)).completeBaseName()));
        for (std::size_t n = 0; n < snapshot_.densityDatasets.size(); ++n) expectUnleased(densityPath(n));
    }

    const auto result = ProjectOpenV2TestAccess::loadProject(manifest_, openLimits, {},
        [&](DensityCheckPoint at, const QString &path) -> std::uint32_t {
            return at == DensityCheckPoint::BeforeRecheck && path == densityPath(1) ? ERROR_ACCESS_DENIED : 0;
        });
    ASSERT_TRUE(succeeded(result));
    ASSERT_EQ(result.value().densityMaps.size(), 3u);
    expectMetadataReads(result.value().densityMaps[0].availability, 1);
    const auto &failure = result.value().densityMaps[1].availability;
    expectUnavailable(failure, DatasetAccess::FileIO);
    ASSERT_TRUE(failure.pathError);
    EXPECT_EQ(failure.pathError->systemCode, ERROR_ACCESS_DENIED);
    EXPECT_EQ(failure.reads.envelopeCalls, 1u);
    EXPECT_EQ(failure.reads.payloadCalls, 0u);
    expectMetadataReads(result.value().densityMaps[2].availability, 1);
}

TEST_F(ProjectOpenV2, CancellationBetweenMapsOrInsideExactFallbackYieldsNoCandidate)
{
    constexpr double origin = 0x1p52;
    setCache({cache::CacheId::create(), 2, {origin, 0, origin + 4096, 0}, false}, 20, 2);
    for (const std::uint64_t cell : {2, 1}) {
        auto descriptor = newMap();
        const auto path = QDir(root_).filePath(descriptor.relativePath);
        ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath()));
        ASSERT_NO_FATAL_FAILURE(writeDensity(path, {4096 / cell, 1}, {}));
        descriptor.fingerprint = independentFingerprint(readBytes(path));
        addMap(double(cell), 4096 / cell, 1, std::move(descriptor));
    }
    ASSERT_NO_FATAL_FAILURE(save());
    auto limits = openLimits;
    limits.maxBoundaryComparisons = 4096;
    const auto baseline = loadProjectV2(manifest_, limits);
    ASSERT_TRUE(succeeded(baseline));
    EXPECT_EQ(baseline.value().boundaryComparisons, 4096u);

    // After the first map's repeated identity observation, the next checkpoints
    // are its final validation, the next map, grid entry and the exact loop.
    for (const int cancelAt : {2, 4}) {
        bool firstChecked = false, secondOpened = false;
        int polls = 0;
        const auto result = ProjectOpenV2TestAccess::loadProject(manifest_, limits,
            [&] { return firstChecked && ++polls == cancelAt; },
            [&](DensityCheckPoint stage, const QString &path) -> std::uint32_t {
                if (stage == DensityCheckPoint::BeforeRecheck && path == densityPath(0)) firstChecked = true;
                if (stage == DensityCheckPoint::BeforeOpen && path == densityPath(1)) secondOpened = true;
                return 0;
            });
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::Cancelled);
        EXPECT_TRUE(firstChecked);
        EXPECT_FALSE(secondOpened);
        EXPECT_EQ(polls, cancelAt);
        expectUnleased(manifest_);
        expectUnleased(densityPath(0));
        expectUnleased(densityPath(1));
    }
}

TEST_F(ProjectOpenV2, CancellationBetweenIndexBlocksReleasesCurrentAndPriorDatasets)
{
    ASSERT_NO_FATAL_FAILURE(makeMeasured(sixPoints, {1, 1}));
    auto limits = openLimits;
    // Three 40-byte entries plus 40 bytes of scratch limit each read to one 32-byte record.
    limits.density.indexBytes = 160;
    const auto baseline = loadProjectV2(manifest_, limits);
    ASSERT_TRUE(succeeded(baseline));
    ASSERT_EQ(baseline.value().densityMaps.size(), 2u);
    EXPECT_EQ(baseline.value().densityMaps[1].availability.reads.indexCalls, 3u);
    EXPECT_EQ(baseline.value().densityMaps[1].availability.reads.peakIndexBytes, 160u);

    bool firstChecked = false, secondLeased = false, secondChecked = false;
    int polls = 0;
    const auto result = ProjectOpenV2TestAccess::loadProject(manifest_, limits,
        [&] { return secondLeased && ++polls == 3; }, // envelope, first block, second block
        [&](DensityCheckPoint stage, const QString &path) -> std::uint32_t {
            if (stage == DensityCheckPoint::BeforeRecheck && path == densityPath(0)) firstChecked = true;
            if (stage == DensityCheckPoint::BeforeIdentity && path == densityPath(1)) {
                expectUnleased(manifest_);
                expectUnleased(cachePath());
                expectUnleased(densityPath(0));
                secondLeased = true;
            }
            if (stage == DensityCheckPoint::BeforeRecheck && path == densityPath(1)) secondChecked = true;
            return 0;
        });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::Cancelled);
    EXPECT_TRUE(firstChecked);
    EXPECT_TRUE(secondLeased);
    EXPECT_FALSE(secondChecked);
    EXPECT_EQ(polls, 3);
    expectUnleased(densityPath(1));
}

} // namespace

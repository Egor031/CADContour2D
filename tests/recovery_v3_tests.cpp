#include "cache/windows_file_name.h"
#include "density/density_build.h"
#include "io/asc_xyz_importer.h"
#include "persistence/recovery_store.h"
#include "persistence/save_transaction_v2.h"
#include "project_state_test_access.h"
#include "recovery_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace {

using namespace cadcontour;
using namespace cadcontour::persistence;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr ManifestLimits manifestLimits{mib, 4096, 32};
constexpr density::TileBudgets tileLimits{4 * mib, 4 * mib, 64 * mib};
constexpr OpenV2Limits openLimits{manifestLimits, {4 * mib, 0, 4}, tileLimits, 0};
constexpr SaveV2Limits saveLimits{{manifestLimits, {8 * mib, 0, 32}, tileLimits, 0}, 32 * mib, 128 * mib, 32};
constexpr density::BuildLimits buildLimits{32 * mib, 4 * mib, 4 * mib, 4 * mib,
    8 * mib, 64 * mib, 128 * mib, 128 * mib, 0, 2, 3, 32};
constexpr auto points = "-1.5 -3.25 0\n-1.5 -3.25 0\n255 -3.25 0\n-1.5 253.25 0\n"
                        "254.5 -2.25 0\n254.25 -2.5 0\n";

template<class Id> Id newId()
{
    const auto bytes = QUuid::createUuid().toRfc4122();
    Id id;
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return id;
}

QByteArray readBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        ADD_FAILURE() << path.toStdString() << ": " << file.errorString().toStdString();
        return {};
    }
    return file.readAll();
}

bool writeBytes(const QString &path, QByteArrayView data)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        && file.write(data.data(), data.size()) == data.size() && file.flush();
}

QByteArray sha256(QByteArrayView data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha256); }

template<class T> testing::AssertionResult succeeded(const Result<T> &result)
{
    if (result) return testing::AssertionSuccess();
    return testing::AssertionFailure() << result.error().field.toStdString() << ": "
                                      << result.error().detail.toStdString();
}

QString densityPath(const DensityBinding &binding) { return QDir(binding.root).filePath(binding.relativePath); }

HANDLE openExclusive(const QString &path)
{
    return CreateFileW(cache::file::nativeWindowsPath(path).c_str(), GENERIC_READ, 0, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void expectUnleased(const QString &path)
{
    const auto handle = CreateFileW(cache::file::nativeWindowsPath(path).c_str(), GENERIC_READ | GENERIC_WRITE
        | DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE) << path.toStdString() << " Win32 " << GetLastError();
    EXPECT_TRUE(CloseHandle(handle));
}

void createJunction(const QString &junction, const QString &outside)
{
    QProcess command;
    command.start(QStringLiteral("cmd.exe"), {QStringLiteral("/d"), QStringLiteral("/c"), QStringLiteral("mklink"),
        QStringLiteral("/J"), QDir::toNativeSeparators(junction), QDir::toNativeSeparators(outside)});
    ASSERT_TRUE(command.waitForFinished()) << command.errorString().toStdString();
    ASSERT_EQ(command.exitStatus(), QProcess::NormalExit);
    ASSERT_EQ(command.exitCode(), 0) << command.readAllStandardError().toStdString();
}

QStringList inventory(const QString &root)
{
    QDirIterator entries(root, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
        QDirIterator::Subdirectories);
    QStringList names;
    while (entries.hasNext()) names.push_back(QDir(root).relativeFilePath(entries.next()));
    names.sort();
    return names;
}

QByteArray rechecksum(QList<QByteArray> lines)
{
    lines.removeLast(); // final trailing newline
    lines.removeLast(); // old checksum
    auto content = lines.join('\n') + '\n';
    return content + sha256(content).toHex() + '\n';
}

class RecoveryV3 : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(area_.isValid());
        root_ = area_.filePath(QStringLiteral("recovery"));
        cacheRoot_ = area_.filePath(QStringLiteral("Исходный кэш"));
        ASSERT_TRUE(QDir().mkpath(cacheRoot_));
        source_ = QDir(cacheRoot_).filePath(QStringLiteral("измерения.xyz"));
        cachePath_ = QDir(cacheRoot_).filePath(QStringLiteral("imported.pc2dcache"));
        savedPath_ = area_.filePath(QStringLiteral("сохранённый проект/деталь.pc2dproj"));
        ASSERT_TRUE(writeBytes(source_, points));
        auto imported = io::importAscXyz(source_, cachePath_, cacheRoot_, {16 * mib, 64 * mib, 8}, {});
        ASSERT_TRUE(imported) << imported.error().detail.toStdString();
        metadata_ = imported.value().cache.metadata();
        const auto &summary = imported.value().source;
        dataset_ = {metadata_.id, std::make_shared<const DatasetLocation>(DatasetLocation{
                "import-attempt", cacheRoot_.toStdWString(), L"imported.pc2dcache"}), source_.toStdWString(),
            summary.bytesRead, summary.physicalLines, metadata_.pointCount,
            {metadata_.bounds.minX, metadata_.bounds.minY}, {metadata_.bounds.maxX, metadata_.bounds.maxY},
            metadata_.hasNonZeroZ};
        imported.value().cache.releaseToOwner();
        ASSERT_TRUE(QFile::remove(source_));
    }

    void addMap(double cell = 1)
    {
        const auto root = area_.filePath(QStringLiteral("density-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        ASSERT_TRUE(QDir().mkpath(root));
        const auto relative = QStringLiteral("density.d");
        const auto path = QDir(root).filePath(relative);
        auto built = density::buildDensityMap({cachePath_, metadata_, cell, root, path, buildLimits});
        const auto *error = std::get_if<density::BuildError>(&built);
        ASSERT_EQ(error, nullptr) << (error ? error->detail.toStdString() : "");
        auto &product = std::get<density::BuildProduct>(built);
        const auto id = newId<DensityMapId>();
        entries_.push_back({std::make_shared<DensityMapDescription>(DensityMapDescription{id,
            path.toStdWString(), product.grid, dataset_, DensityBuildMethod::C1, density::tileFormatVersion,
            density::tileSide, density::constructionGroupSide, product.fingerprint}), {}});
        maps_.push_back({id, {QFileInfo(root).canonicalFilePath(), relative, density::tileFormatVersion,
            density::tileSide, {product.grid.width(), product.grid.height()}, product.fingerprint}, {}});
        product.file.releaseToOwner();
    }

    ProjectSnapshotV2 capture(std::optional<std::size_t> active = {}) const
    {
        ProjectState state(1, projectId_, dataset_, 0x1.999999999999bp-4);
        ProjectStateTestAccess::setDensityMaps(state, entries_);
        auto captured = captureSnapshotV2(state, capturedStorage_, capturedSnapshot_, manifestLimits);
        if (!captured) {
            ADD_FAILURE() << captured.error().detail.toStdString();
            return {};
        }
        if (active) captured.value().activeDensityMapId = maps_.at(*active).id;
        return std::move(captured.value());
    }

    void saveFirstMap()
    {
        ASSERT_EQ(maps_.size(), 1u);
        SaveInputV2 input{capture(0), dataset_, {}, maps_, savedPath_, {}, false, QUuid::createUuid(), {}, saveLimits};
        auto outcome = SaveTransactionV2::prepare(std::move(input));
        if (const auto *error = std::get_if<SaveErrorV2>(&outcome)) FAIL() << error->error.detail.data();
        auto *ready = std::get_if<std::unique_ptr<SaveTransactionV2>>(&outcome);
        ASSERT_NE(ready, nullptr);
        const auto receipt = (*ready)->commit(true);
        ASSERT_EQ(receipt.publication, SavePublication::Persisted);
        ASSERT_TRUE(receipt.evidence);
        saved_ = receipt.evidence;
        savedPath_ = saved_->manifestPath;
        maps_.front() = saved_->density.front();
    }

    RecoveryRecord record(std::optional<std::size_t> active = {}, QByteArray digest = {}) const
    {
        RecoveryRecord result;
        result.sessionId = session_;
        result.digest = std::move(digest);
        RecoveryStateV3 state;
        state.snapshot = capture(active);
        const auto cache = saved_ ? saved_->pointCache.location : dataset_.location;
        state.bindings.push_back({metadata_.id, QString::fromStdWString(cache->storageDirectory.generic_wstring()),
            QString::fromStdWString(cache->relativeCachePath.generic_wstring())});
        for (const auto &map : maps_) state.bindings.push_back({map.id, map.binding.root, map.binding.relativePath});
        if (saved_) state.baseline = RecoveryBaseline{saved_->snapshot, saved_->manifestPath, saved_->manifestDigest};
        result.catalogState = std::make_shared<const RecoveryStateV3>(std::move(state));
        return result;
    }

    QString recordPath() const { return QDir(root_).filePath(recoveryFileName(session_)); }
    QString mapPath(std::size_t index) const { return densityPath(maps_.at(index).binding); }
    QString savedCache() const { return QString::fromStdWString(saved_->pointCache.cachePath().generic_wstring()); }

    RecoveryCandidate candidate() const
    {
        auto found = discoverCatalogRecovery(root_);
        if (!succeeded(found) || found.value().size() != 1) {
            ADD_FAILURE() << "Expected exactly one candidate: " << succeeded(found).message();
            return {};
        }
        if (found.value()[0].error)
            ADD_FAILURE() << found.value()[0].error->detail.toStdString();
        return std::move(found.value()[0]);
    }

    void publish(RecoveryRecord value)
    {
        auto ready = RecoveryTransaction::prepare(root_, std::move(value), {}, {});
        ASSERT_TRUE(succeeded(ready));
        const auto receipt = ready.value()->commit();
        ASSERT_TRUE(receipt.published) << (receipt.error ? receipt.error->detail.toStdString() : "");
        EXPECT_FALSE(receipt.cleanupWarning);
    }

    QTemporaryDir area_;
    QString root_, cacheRoot_, source_, cachePath_, savedPath_;
    cache::CacheMetadata metadata_;
    ImportedDataset dataset_;
    std::vector<DensityMapEntry> entries_;
    std::vector<SaveDensitySource> maps_;
    std::shared_ptr<const SavedProjectV2> saved_;
    ProjectId projectId_ = newId<ProjectId>();
    QUuid capturedStorage_ = QUuid::createUuid(), capturedSnapshot_ = QUuid::createUuid();
    QUuid session_ = QUuid::createUuid();
};

void expectProbe(const DensityAvailability &availability, std::uint64_t tiles)
{
    EXPECT_EQ(availability.access, DatasetAccess::AvailableLimited);
    EXPECT_EQ(availability.reads.envelopeBytes, 80u);
    EXPECT_EQ(availability.reads.indexBytes, 32u * tiles);
    EXPECT_EQ(availability.reads.payloadBytes, 0u);
    EXPECT_EQ(availability.reads.payloadCalls, 0u);
}

void expect257Counts(const DensityBinding &binding)
{
    auto opened = openDensityReader(binding, tileLimits);
    ASSERT_TRUE(succeeded(opened));
    ASSERT_TRUE(opened.value().reader);
    auto &reader = *opened.value().reader;
    EXPECT_EQ(reader.dimensions(), (density::TileDimensions{257, 257}));
    const std::array keys{density::TileKey{0, 0}, density::TileKey{1, 0}, density::TileKey{0, 1}};
    ASSERT_EQ(reader.storedTileCount(), keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) EXPECT_EQ(reader.storedKey(i), keys.at(i));

    std::vector<std::uint64_t> expected(density::tileSide * density::tileSide);
    expected[0] = 2;
    expected[255] = 1;
    const auto interior = reader.read(keys[0]);
    ASSERT_TRUE(std::holds_alternative<density::TileCounts>(interior));
    EXPECT_EQ(std::get<density::TileCounts>(interior).counts, expected);
    for (std::size_t i = 1; i < keys.size(); ++i) {
        const auto edge = reader.read(keys.at(i));
        ASSERT_TRUE(std::holds_alternative<density::TileCounts>(edge));
        std::vector<std::uint64_t> edgeExpected(density::tileSide);
        edgeExpected[0] = 1;
        if (i == 1) edgeExpected[1] = 1;
        EXPECT_EQ(std::get<density::TileCounts>(edge).counts, edgeExpected);
    }
    const auto readCalls = reader.metrics().payloadCalls;
    const auto absent = reader.read({1, 1});
    ASSERT_TRUE(std::holds_alternative<density::TileCounts>(absent));
    EXPECT_EQ(std::get<density::TileCounts>(absent).counts, std::vector<std::uint64_t>{0});
    EXPECT_EQ(reader.metrics().payloadCalls, readCalls);
}

TEST_F(RecoveryV3, MixedRootsAndClosedRestorePreserveCatalogAndPhysicalBindings)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(saveFirstMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NE(maps_[0].binding.root, maps_[1].binding.root);
    ASSERT_NE(maps_[1].binding.root, maps_[2].binding.root);
    ASSERT_EQ(maps_[1].binding.relativePath, maps_[2].binding.relativePath);
    const std::array paths{savedPath_, savedCache(), mapPath(0), mapPath(1), mapPath(2)};
    std::array<QByteArray, paths.size()> hashes;
    for (std::size_t i = 0; i < paths.size(); ++i) hashes[i] = sha256(readBytes(paths[i]));
    const auto files = inventory(QFileInfo(savedPath_).absolutePath());
    {
        std::array<HANDLE, 4> locked;
        locked.fill(INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([&] {
            for (const auto handle : locked) if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        });
        for (std::size_t i = 0; i < locked.size(); ++i) {
            locked[i] = openExclusive(paths[i + 1]);
            ASSERT_NE(locked[i], INVALID_HANDLE_VALUE) << paths[i + 1].toStdString() << " Win32 " << GetLastError();
        }
        ASSERT_NO_FATAL_FAILURE(publish(record(1)));
        EXPECT_EQ(candidate().relation, RecoveryRelation::Modified);
        ASSERT_TRUE(succeeded(closeRecovery(root_, session_)));
    }

    const auto closed = candidate();
    ASSERT_EQ(closed.session, RecoverySessionState::Closed);
    ASSERT_EQ(closed.relation, RecoveryRelation::Modified);
    ASSERT_TRUE(closed.record && closed.record->catalogState);
    EXPECT_EQ(closed.record->catalogState->bindings, record(1).catalogState->bindings);
    EXPECT_TRUE(readBytes(recordPath()).startsWith("PC2D-RECOVERY 3\n"));
    ASSERT_TRUE(QFile::rename(savedCache(), savedCache() + ".hidden"));
    auto restored = restoreCatalogRecovery(root_, closed, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    const auto &result = restored.value();
    ASSERT_TRUE(result.source->catalogState && result.baseline);
    EXPECT_EQ(result.baseline->manifestDigest, hashes[0]);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(result.baseline->snapshot));
    EXPECT_EQ(result.source->disposition, RecoveryDisposition::Open);
    EXPECT_NE(result.source->digest, closed.record->digest);
    EXPECT_EQ(result.source->catalogState->bindings, closed.record->catalogState->bindings);
    EXPECT_EQ(result.project.snapshot.activeDensityMapId, maps_[1].id);
    EXPECT_EQ(result.project.pointCacheAvailability.access, CacheAccess::Missing);
    EXPECT_EQ(QString::fromStdWString(result.project.pointCache.cachePath().generic_wstring()), savedCache());
    ASSERT_EQ(result.project.densityMaps.size(), 3u);
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        const auto &map = result.project.densityMaps[i];
        EXPECT_EQ(map.id, maps_[i].id);
        EXPECT_EQ(densityPath(map.binding), mapPath(i));
        expectProbe(map.availability, 3);
        ASSERT_NO_FATAL_FAILURE(expect257Counts(map.binding));
        ASSERT_NO_FATAL_FAILURE(expectUnleased(mapPath(i)));
    }
    ASSERT_TRUE(QFile::rename(savedCache() + ".hidden", savedCache()));
    ASSERT_NO_FATAL_FAILURE(expectUnleased(savedCache()));
    EXPECT_FALSE(QFileInfo::exists(source_));
    EXPECT_EQ(inventory(QFileInfo(savedPath_).absolutePath()), files);
    for (std::size_t i = 0; i < paths.size(); ++i) EXPECT_EQ(sha256(readBytes(paths[i])), hashes[i]);
}

TEST_F(RecoveryV3, SelectedMapAvailabilityIsIndependentAndPayloadDamageIsDeferred)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(publish(record(1)));
    const auto initial = candidate();
    ASSERT_EQ(initial.relation, RecoveryRelation::Unsaved);
    ASSERT_TRUE(initial.record);
    const auto bytesBefore = readBytes(recordPath());
    const auto selected = mapPath(1);
    const auto original = readBytes(selected);
    ASSERT_GT(original.size(), 80);

    ASSERT_TRUE(QFile::rename(selected, selected + ".hidden"));
    {
        const auto restored = restoreCatalogRecovery(root_, initial, {}, openLimits);
        ASSERT_TRUE(succeeded(restored));
        ASSERT_EQ(restored.value().project.densityMaps.size(), 2u);
        EXPECT_EQ(restored.value().project.snapshot.activeDensityMapId, maps_[1].id);
        EXPECT_EQ(restored.value().project.pointCacheAvailability.reads.readBytes, 73728u);
        EXPECT_EQ(restored.value().project.pointCacheAvailability.reads.pointPages, 0u);
        expectProbe(restored.value().project.densityMaps[0].availability, 3);
        const auto &missing = restored.value().project.densityMaps[1];
        EXPECT_EQ(missing.availability.access, DatasetAccess::Missing);
        EXPECT_EQ(densityPath(missing.binding), selected);
    }
    ASSERT_TRUE(QFile::rename(selected + ".hidden", selected));
    {
        const auto handle = openExclusive(selected);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([&] { CloseHandle(handle); });
        const auto restored = restoreCatalogRecovery(root_, initial, {}, openLimits);
        ASSERT_TRUE(succeeded(restored));
        ASSERT_EQ(restored.value().project.densityMaps.size(), 2u);
        expectProbe(restored.value().project.densityMaps[0].availability, 3);
        EXPECT_EQ(restored.value().project.densityMaps[1].availability.access, DatasetAccess::FileIO);
    }

    auto brokenEnvelope = original;
    brokenEnvelope[0] = 'Z'; // Equal length, different immutable envelope.
    ASSERT_TRUE(writeBytes(selected, brokenEnvelope));
    {
        const auto restored = restoreCatalogRecovery(root_, initial, {}, openLimits);
        ASSERT_TRUE(succeeded(restored));
        ASSERT_EQ(restored.value().project.densityMaps.size(), 2u);
        EXPECT_EQ(restored.value().project.snapshot.activeDensityMapId, maps_[1].id);
        expectProbe(restored.value().project.densityMaps[0].availability, 3);
        EXPECT_EQ(restored.value().project.densityMaps[1].availability.access, DatasetAccess::Corrupt);
    }
    auto brokenPayload = original;
    brokenPayload[80] = '\0';
    ASSERT_TRUE(writeBytes(selected, brokenPayload));
    {
        const auto restored = restoreCatalogRecovery(root_, initial, {}, openLimits);
        ASSERT_TRUE(succeeded(restored));
        ASSERT_EQ(restored.value().project.densityMaps.size(), 2u);
        expectProbe(restored.value().project.densityMaps[0].availability, 3);
        const auto &map = restored.value().project.densityMaps[1];
        expectProbe(map.availability, 3);
        auto opened = openDensityReader(map.binding, tileLimits);
        ASSERT_TRUE(succeeded(opened));
        ASSERT_TRUE(opened.value().reader);
        const auto damaged = opened.value().reader->read({0, 0});
        ASSERT_TRUE(std::holds_alternative<density::Error>(damaged));
        EXPECT_EQ(std::get<density::Error>(damaged).code, density::ErrorCode::Corrupt);
    }
    ASSERT_TRUE(writeBytes(selected, original));
    EXPECT_EQ(readBytes(recordPath()), bytesBefore);
    ASSERT_NO_FATAL_FAILURE(expectUnleased(selected));
}

TEST_F(RecoveryV3, JunctionIsLexicallyCapturedButNeverTraversedDuringRestore)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    auto value = record(0);
    auto contents = *value.catalogState;
    const auto junction = area_.filePath(QStringLiteral("junction"));
    ASSERT_NO_FATAL_FAILURE(createJunction(junction, maps_[0].binding.root));
    const auto unlink = qScopeGuard([&] { EXPECT_TRUE(QDir().rmdir(junction)); });
    contents.bindings[1].root = junction;
    value.catalogState = std::make_shared<const RecoveryStateV3>(std::move(contents));
    ASSERT_NO_FATAL_FAILURE(publish(std::move(value)));
    const auto found = candidate();
    ASSERT_NE(found.record, nullptr);
    ASSERT_EQ(found.relation, RecoveryRelation::Unsaved);
    const auto restored = restoreCatalogRecovery(root_, found, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    ASSERT_EQ(restored.value().project.densityMaps.size(), 1u);
    const auto &map = restored.value().project.densityMaps.front();
    EXPECT_EQ(map.availability.access, DatasetAccess::UnsafePath);
    EXPECT_EQ(map.availability.reads.envelopeCalls, 0u);
    EXPECT_EQ(map.binding.root, junction);
    ASSERT_NO_FATAL_FAILURE(expectUnleased(mapPath(0)));
}

TEST_F(RecoveryV3, ExplicitVersionsAreIndependentAndStickyKeepsOriginalProvenance)
{
    const auto emptyV2 = capture();
    const auto legacy = encodeManifest(emptyV2.project, manifestLimits);
    ASSERT_TRUE(succeeded(legacy));
    ASSERT_TRUE(QDir().mkpath(QFileInfo(savedPath_).absolutePath()));
    ASSERT_TRUE(writeBytes(savedPath_, legacy.value()));
    const auto canonicalManifest = QFileInfo(savedPath_).canonicalFilePath();
    const auto legacyDigest = sha256(legacy.value());

    auto empty = record();
    auto emptyState = *empty.catalogState;
    emptyState.baseline = RecoveryBaseline{emptyV2.project, canonicalManifest, legacyDigest};
    empty.catalogState = std::make_shared<const RecoveryStateV3>(emptyState);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(empty)));
    auto beforeBuild = candidate();
    ASSERT_TRUE(beforeBuild.record && beforeBuild.record->catalogState);
    EXPECT_EQ(beforeBuild.relation, RecoveryRelation::MatchesExplicit);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(beforeBuild.record->catalogState->snapshot));
    ASSERT_TRUE(beforeBuild.record->catalogState->baseline);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(beforeBuild.record->catalogState->baseline->snapshot));

    ASSERT_NO_FATAL_FAILURE(addMap());
    auto added = record(0, beforeBuild.record->digest);
    auto edited = *added.catalogState;
    edited.baseline = emptyState.baseline;
    added.catalogState = std::make_shared<const RecoveryStateV3>(edited);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(added)));
    const auto modified = candidate();
    ASSERT_TRUE(modified.record);
    ASSERT_EQ(modified.relation, RecoveryRelation::Modified);
    {
        const auto restore = restoreCatalogRecovery(root_, modified, {}, openLimits);
        ASSERT_TRUE(succeeded(restore));
        ASSERT_TRUE(restore.value().baseline);
        EXPECT_EQ(restore.value().baseline->manifestDigest, legacyDigest);
        EXPECT_EQ(restore.value().project.snapshot.activeDensityMapId, maps_[0].id);
    }

    const auto differentV2 = encodeManifestV2(emptyV2, manifestLimits);
    ASSERT_TRUE(succeeded(differentV2));
    ASSERT_TRUE(writeBytes(canonicalManifest, differentV2.value()));
    const auto conflict = candidate();
    ASSERT_EQ(conflict.relation, RecoveryRelation::Conflict);
    auto currentV2 = encodeManifestV2(std::get<ProjectSnapshotV2>(edited.snapshot), manifestLimits);
    ASSERT_TRUE(succeeded(currentV2));
    {
        const auto restored = restoreCatalogRecovery(root_, conflict, {}, openLimits);
        ASSERT_TRUE(succeeded(restored));
        EXPECT_TRUE(restored.value().conflict);
        EXPECT_FALSE(restored.value().baseline);
        ASSERT_TRUE(restored.value().source->catalogState && restored.value().source->catalogState->baseline);
        EXPECT_EQ(restored.value().source->catalogState->baseline->manifestDigest, legacyDigest);
        EXPECT_TRUE(restored.value().source->requiresSaveAs);
        EXPECT_EQ(restored.value().source->catalogState->bindings, edited.bindings);
        const auto establishedBytes = readBytes(recordPath());
        auto tampered = *restored.value().source;
        auto alteredProvenance = *tampered.catalogState;
        std::get<ProjectSnapshot>(alteredProvenance.baseline->snapshot).cell = 0.125;
        tampered.catalogState = std::make_shared<const RecoveryStateV3>(std::move(alteredProvenance));
        auto rejected = RecoveryTransaction::prepare(root_, std::move(tampered), restored.value().lease, {});
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error().code, ErrorCode::InconsistentState);
        EXPECT_EQ(readBytes(recordPath()), establishedBytes);

        auto later = *restored.value().source;
        auto unchanged = *later.catalogState;
        later.catalogState = std::make_shared<const RecoveryStateV3>(std::move(unchanged));
        auto next = RecoveryTransaction::prepare(root_, std::move(later), restored.value().lease, {});
        ASSERT_TRUE(succeeded(next));
        ASSERT_TRUE(next.value()->commit().published);
    }
    ASSERT_TRUE(writeBytes(canonicalManifest, currentV2.value()));
    const auto sticky = candidate();
    ASSERT_EQ(sticky.relation, RecoveryRelation::Conflict);
    auto metadataOnly = RecoveryLimits{};
    metadataOnly.maxDiscoveryBytes = std::uint64_t(QFileInfo(recordPath()).size());
    const auto stillSticky = discoverCatalogRecovery(root_, metadataOnly);
    ASSERT_TRUE(succeeded(stillSticky));
    ASSERT_EQ(stillSticky.value().size(), 1u);
    EXPECT_EQ(stillSticky.value()[0].relation, RecoveryRelation::Conflict);
    const auto restoredAgain = restoreCatalogRecovery(root_, sticky, metadataOnly, openLimits);
    ASSERT_TRUE(succeeded(restoredAgain));
    EXPECT_TRUE(restoredAgain.value().conflict);
    EXPECT_FALSE(restoredAgain.value().baseline);
    EXPECT_EQ(sha256(readBytes(canonicalManifest)), sha256(currentV2.value()));
}

TEST_F(RecoveryV3, MatchingContentIgnoresStorageAndExactBytesButKeepsExactBaseline)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(saveFirstMap());
    const auto moved = area_.filePath(QStringLiteral("new-attempt"));
    ASSERT_TRUE(QDir().mkpath(moved));
    ASSERT_TRUE(QFile::copy(mapPath(0), QDir(moved).filePath("density.d")));
    auto working = record(0);
    auto state = *working.catalogState;
    state.bindings[1].root = moved;
    state.bindings[1].relativePath = "density.d";
    EXPECT_TRUE(matchesRecoveryContent(state.snapshot, working.catalogState->snapshot));
    EXPECT_FALSE(matchesRecoveryPublication(state, *working.catalogState));
    auto newBaseline = *working.catalogState;
    newBaseline.baseline->manifestPath = area_.filePath(QStringLiteral("other/project.pc2dproj"));
    EXPECT_FALSE(matchesRecoveryPublication(newBaseline, *working.catalogState));
    newBaseline.baseline->manifestPath = working.catalogState->baseline->manifestPath;
    newBaseline.baseline->manifestDigest[0] = char(newBaseline.baseline->manifestDigest[0] ^ 1);
    EXPECT_FALSE(matchesRecoveryPublication(newBaseline, *working.catalogState));
    working.catalogState = std::make_shared<const RecoveryStateV3>(state);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(working)));
    EXPECT_EQ(candidate().relation, RecoveryRelation::MatchesExplicit);

    auto layout = saved_->snapshot;
    layout.project.storageId = QUuid::createUuid();
    layout.project.snapshotId = QUuid::createUuid();
    layout.project.datasets[0].relativePath = pointCacheRelativePath(layout.project.storageId, layout.project.pointCacheId);
    layout.densityDatasets[0].relativePath = densityRelativePath(layout.project.storageId, maps_[0].id);
    layout.densityDatasets[0].omission = DatasetOmission::Missing;
    const auto bytes = encodeManifestV2(layout, manifestLimits);
    ASSERT_TRUE(succeeded(bytes));
    const auto explicitBytes = bytes.value() + '\n';
    ASSERT_NE(sha256(explicitBytes), saved_->manifestDigest);
    ASSERT_TRUE(writeBytes(savedPath_, explicitBytes));
    const auto compatible = candidate();
    ASSERT_EQ(compatible.relation, RecoveryRelation::MatchesExplicit);
    const auto restore = restoreCatalogRecovery(root_, compatible, {}, openLimits);
    ASSERT_TRUE(succeeded(restore));
    ASSERT_TRUE(restore.value().baseline);
    EXPECT_EQ(restore.value().baseline->manifestDigest, sha256(explicitBytes));
    ASSERT_EQ(restore.value().project.densityMaps.size(), 1u);
    EXPECT_EQ(restore.value().project.densityMaps[0].binding.root, moved);
    expectProbe(restore.value().project.densityMaps[0].availability, 3);
}

TEST_F(RecoveryV3, ActiveIdAndOrderedCatalogAreIndependentSemanticChanges)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    auto first = record(0);
    auto state = *first.catalogState;
    const auto exact = encodeManifestV2(std::get<ProjectSnapshotV2>(state.snapshot), manifestLimits);
    ASSERT_TRUE(succeeded(exact));
    auto descriptorOrderOnly = std::get<ProjectSnapshotV2>(state.snapshot);
    std::swap(descriptorOrderOnly.densityDatasets[0], descriptorOrderOnly.densityDatasets[1]);
    EXPECT_TRUE(matchesRecoveryContent(state.snapshot, descriptorOrderOnly));
    auto &digest = descriptorOrderOnly.densityDatasets[0].fingerprint.envelopeSha256;
    digest[0] = char(digest[0] ^ 1);
    EXPECT_FALSE(matchesRecoveryContent(state.snapshot, descriptorOrderOnly));
    ASSERT_TRUE(QDir().mkpath(QFileInfo(savedPath_).absolutePath()));
    ASSERT_TRUE(writeBytes(savedPath_, exact.value()));
    state.baseline = RecoveryBaseline{state.snapshot, QFileInfo(savedPath_).canonicalFilePath(), sha256(exact.value())};
    first.catalogState = std::make_shared<const RecoveryStateV3>(state);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(first)));
    EXPECT_EQ(candidate().relation, RecoveryRelation::MatchesExplicit);

    auto next = *candidate().record;
    auto activeOnly = state;
    std::get<ProjectSnapshotV2>(activeOnly.snapshot).activeDensityMapId = maps_[1].id;
    next.catalogState = std::make_shared<const RecoveryStateV3>(activeOnly);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(next)));
    EXPECT_EQ(candidate().relation, RecoveryRelation::Modified);

    next = *candidate().record;
    auto reordered = std::get<ProjectSnapshotV2>(state.snapshot);
    std::swap(reordered.densityMaps[0], reordered.densityMaps[1]);
    std::swap(reordered.densityDatasets[0], reordered.densityDatasets[1]);
    state.snapshot = reordered;
    next.catalogState = std::make_shared<const RecoveryStateV3>(state);
    ASSERT_NO_FATAL_FAILURE(publish(std::move(next)));
    const auto found = candidate();
    ASSERT_EQ(found.relation, RecoveryRelation::Modified);
    const auto restored = restoreCatalogRecovery(root_, found, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    ASSERT_EQ(restored.value().project.densityMaps.size(), 2u);
    EXPECT_EQ(restored.value().project.densityMaps[0].id, maps_[1].id);
    EXPECT_EQ(restored.value().project.densityMaps[0].binding.root, maps_[1].binding.root);
    EXPECT_EQ(restored.value().project.snapshot.activeDensityMapId, maps_[0].id);
}

TEST_F(RecoveryV3, GoldenEnvelopeDecodesExactSubnormalAndSignedZero)
{
    session_ = QUuid(QStringLiteral("4b837074-648b-4683-86bb-eef4c515afe9"));
    const auto golden = readBytes(QStringLiteral(MANIFEST_TEST_FIXTURES "/recovery-v3-empty.pc2drecovery"));
    ASSERT_TRUE(QDir().mkpath(root_));
    ASSERT_TRUE(writeBytes(recordPath(), golden));
    const auto found = candidate();
    ASSERT_EQ(found.relation, RecoveryRelation::Unsaved);
    ASSERT_TRUE(found.record && found.record->catalogState);
    EXPECT_EQ(found.record->digest, sha256(golden));
    const auto &state = *found.record->catalogState;
    ASSERT_TRUE(std::holds_alternative<ProjectSnapshotV2>(state.snapshot));
    const auto &snapshot = std::get<ProjectSnapshotV2>(state.snapshot);
    EXPECT_TRUE(snapshot.densityMaps.empty());
    EXPECT_FALSE(snapshot.activeDensityMapId);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(snapshot.project.cell), 1u);
    ASSERT_EQ(snapshot.project.datasets.size(), 1u);
    const auto &bounds = snapshot.project.datasets[0].metadata.bounds;
    EXPECT_EQ(std::bit_cast<std::uint64_t>(bounds.minX), std::uint64_t{1} << 63);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(bounds.minY), (std::uint64_t{1} << 63) | 1);
    auto different = snapshot;
    different.project.datasets[0].metadata.bounds.minX = 0.0;
    EXPECT_FALSE(matchesRecoveryContent(snapshot, different));
    ASSERT_EQ(state.bindings.size(), 1u);
    EXPECT_EQ(state.bindings[0].root, QStringLiteral("C:/Recovery fixture/prior import"));
    EXPECT_EQ(state.bindings[0].relativePath, QStringLiteral("points.pc2dcache"));
    EXPECT_EQ(readBytes(recordPath()), golden);
}

TEST_F(RecoveryV3, LegacyEnvelopesAreReadWithoutDiscoveryRewrite)
{
    const auto working = record();
    auto mutableLegacy = bindProjectSnapshot(capture().project, cacheRoot_);
    ASSERT_TRUE(succeeded(mutableLegacy));
    auto bound = std::make_shared<SavedProject>(*mutableLegacy.value());
    bound->content.location = dataset_.location;
    RecoveryRecord legacy;
    legacy.sessionId = session_;
    legacy.state = bound;
    ASSERT_NO_FATAL_FAILURE(publish(std::move(legacy)));
    const auto v2 = readBytes(recordPath());
    auto parts = v2.split('\n');
    ASSERT_EQ(parts.size(), 12);
    ASSERT_EQ(parts[0], "PC2D-RECOVERY 2");
    EXPECT_EQ(candidate().relation, RecoveryRelation::Unsaved);
    EXPECT_EQ(readBytes(recordPath()), v2);
    parts[0] = "PC2D-RECOVERY 1";
    parts.removeAt(9);
    const auto v1 = rechecksum(parts);
    ASSERT_TRUE(writeBytes(recordPath(), v1));
    const auto found = candidate();
    ASSERT_TRUE(found.record && found.record->catalogState);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(found.record->catalogState->snapshot));
    EXPECT_EQ(found.record->catalogState->bindings, working.catalogState->bindings);
    EXPECT_EQ(readBytes(recordPath()), v1);
    const auto restored = restoreCatalogRecovery(root_, found, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    EXPECT_EQ(restored.value().project.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    EXPECT_TRUE(restored.value().project.snapshot.densityMaps.empty());
    EXPECT_EQ(readBytes(recordPath()), v1);
}

TEST_F(RecoveryV3, V1WorkingStateCanRetainAnIndependentV2Baseline)
{
    const auto v2 = capture();
    auto current = encodeManifestV2(v2, manifestLimits);
    ASSERT_TRUE(succeeded(current));
    ASSERT_TRUE(QDir().mkpath(QFileInfo(savedPath_).absolutePath()));
    ASSERT_TRUE(writeBytes(savedPath_, current.value()));
    auto value = record();
    auto working = *value.catalogState;
    working.snapshot = v2.project;
    working.baseline = RecoveryBaseline{v2, QFileInfo(savedPath_).canonicalFilePath(), sha256(current.value())};
    value.catalogState = std::make_shared<const RecoveryStateV3>(std::move(working));
    ASSERT_NO_FATAL_FAILURE(publish(std::move(value)));
    const auto found = candidate();
    ASSERT_EQ(found.relation, RecoveryRelation::MatchesExplicit);
    ASSERT_TRUE(found.record && found.record->catalogState && found.record->catalogState->baseline);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(found.record->catalogState->snapshot));
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(found.record->catalogState->baseline->snapshot));
    const auto restored = restoreCatalogRecovery(root_, found, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    ASSERT_TRUE(restored.value().baseline);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(restored.value().baseline->snapshot));
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(restored.value().source->catalogState->snapshot));
}

TEST_F(RecoveryV3, RejectsInvalidBindingsChecksumVersionUtf8AndTightBudgets)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(publish(record(0)));
    const auto clean = readBytes(recordPath());
    const auto cleanLines = clean.split('\n');
    ASSERT_EQ(cleanLines.size(), 13);
    auto rejected = [&](const QByteArray &mutant) {
        ASSERT_TRUE(writeBytes(recordPath(), mutant));
        const auto all = discoverCatalogRecovery(root_);
        ASSERT_TRUE(succeeded(all));
        ASSERT_EQ(all.value().size(), 1u);
        EXPECT_EQ(all.value()[0].session, RecoverySessionState::Invalid);
        EXPECT_TRUE(all.value()[0].error);
        EXPECT_EQ(readBytes(recordPath()), mutant);
    };
    auto mutated = cleanLines;
    mutated[11][0] = mutated[11][0] == '0' ? '1' : '0';
    ASSERT_NO_FATAL_FAILURE(rejected(mutated.join('\n')));

    mutated = cleanLines;
    mutated[0] = "PC2D-RECOVERY 4";
    ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    mutated = cleanLines;
    auto snapshot = QByteArray::fromBase64(cleanLines[3]);
    ASSERT_TRUE(snapshot.contains("\"version\": 2"));
    snapshot.replace("\"version\": 2", "\"version\": 9");
    mutated[3] = snapshot.toBase64();
    ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));

    auto binding = cleanLines[10].split(' ');
    ASSERT_EQ(binding.size(), 4);
    for (const QByteArray &badRoot : {QByteArray("C:relative"), QByteArray("//server"), QByteArray("//./C$"),
         QByteArray("C:/foo/../outside"), QByteArray("C:/NUL"), QByteArray("C:/bad\xFF", 7)}) {
        SCOPED_TRACE(badRoot.toHex().toStdString());
        auto row = binding;
        row[2] = badRoot.toBase64();
        mutated = cleanLines;
        mutated[10] = row.join(' ');
        ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    }
    for (const QByteArray &badSlot : {QByteArray("../density.d"), QByteArray("density.d:stream"),
         QByteArray("CON.d"), QByteArray("D:/density.d")}) {
        SCOPED_TRACE(badSlot.toStdString());
        auto row = binding;
        row[3] = badSlot.toBase64();
        mutated = cleanLines;
        mutated[10] = row.join(' ');
        ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    }
    mutated = cleanLines;
    mutated[10] = mutated[9];
    ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    mutated = cleanLines;
    mutated[8] = "1";
    mutated.removeAt(10);
    ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    mutated = cleanLines;
    binding[1] = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
    mutated[10] = binding.join(' ');
    ASSERT_NO_FATAL_FAILURE(rejected(rechecksum(mutated)));
    ASSERT_TRUE(writeBytes(recordPath(), clean));

    auto limits = RecoveryLimits{};
    limits.maxDiscoveryBytes = static_cast<std::uint64_t>(clean.size() - 1);
    EXPECT_FALSE(discoverCatalogRecovery(root_, limits));
    limits.maxRecordBytes = limits.maxDiscoveryBytes;
    const auto oversized = discoverCatalogRecovery(root_, limits);
    ASSERT_TRUE(succeeded(oversized));
    ASSERT_EQ(oversized.value().size(), 1u);
    ASSERT_TRUE(oversized.value()[0].error);
    EXPECT_EQ(oversized.value()[0].session, RecoverySessionState::Invalid);
    EXPECT_TRUE(oversized.value()[0].error->admissionBudgetExceeded);
    limits = RecoveryLimits{};
    limits.manifest.maxTokens = 2;
    const auto found = discoverCatalogRecovery(root_, limits);
    ASSERT_TRUE(succeeded(found));
    ASSERT_EQ(found.value().size(), 1u);
    EXPECT_EQ(found.value()[0].session, RecoverySessionState::Invalid);
    EXPECT_TRUE(found.value()[0].error);
    EXPECT_EQ(readBytes(recordPath()), clean);
}

TEST_F(RecoveryV3, CapturedCatalogSurvivesEditsThroughPermissionAndNextCaptureSeesThem)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ProjectState live(1, projectId_, dataset_, 1);
    ProjectStateTestAccess::setDensityMaps(live, entries_);
    auto first = captureCatalogRecovery(live, capturedStorage_, capturedSnapshot_, true, manifestLimits);
    ASSERT_TRUE(succeeded(first));
    ASSERT_EQ(first.value().bindings.size(), 2u);
    RecoveryRecord initial;
    initial.sessionId = session_;
    const auto captured = std::make_shared<const RecoveryStateV3>(std::move(first.value()));
    initial.catalogState = captured;
    auto ready = RecoveryTransaction::prepare(root_, initial, {}, {});
    ASSERT_TRUE(succeeded(ready));
    ASSERT_NO_FATAL_FAILURE(addMap());
    ProjectStateTestAccess::setDensityMaps(live, entries_);
    auto next = captureCatalogRecovery(live, capturedStorage_, capturedSnapshot_, true, manifestLimits);
    ASSERT_TRUE(succeeded(next));
    std::get<ProjectSnapshotV2>(next.value().snapshot).activeDensityMapId = maps_[1].id;
    ASSERT_TRUE(ready.value()->commit().published);
    ready.value().reset();
    const auto firstRecord = candidate();
    ASSERT_TRUE(firstRecord.record && firstRecord.record->catalogState);
    EXPECT_EQ(firstRecord.record->catalogState->bindings, captured->bindings);
    const auto &firstSnapshot = std::get<ProjectSnapshotV2>(firstRecord.record->catalogState->snapshot);
    EXPECT_EQ(firstSnapshot.densityMaps.size(), 1u);
    EXPECT_FALSE(firstSnapshot.activeDensityMapId);

    auto updated = *firstRecord.record;
    updated.catalogState = std::make_shared<const RecoveryStateV3>(std::move(next.value()));
    ASSERT_NO_FATAL_FAILURE(publish(std::move(updated)));
    const auto secondRecord = candidate();
    ASSERT_TRUE(secondRecord.record && secondRecord.record->catalogState);
    ASSERT_EQ(secondRecord.record->catalogState->bindings.size(), 3u);
    const auto &secondSnapshot = std::get<ProjectSnapshotV2>(secondRecord.record->catalogState->snapshot);
    EXPECT_EQ(secondSnapshot.activeDensityMapId, maps_[1].id);
    EXPECT_NE(firstRecord.record->digest, secondRecord.record->digest);
}

TEST_F(RecoveryV3, FailuresBeforeCommitPreserveRecordAndAfterCommitReturnsWarning)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(saveFirstMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(publish(record(0)));
    const auto found = candidate();
    ASSERT_TRUE(found.record);
    const auto digest = found.record->digest;
    const auto previous = readBytes(recordPath());
    const auto inventoryBefore = inventory(root_);
    const std::array paths{savedPath_, savedCache(), mapPath(0), mapPath(1)};
    std::array<QByteArray, paths.size()> hashes;
    for (std::size_t i = 0; i < paths.size(); ++i) hashes[i] = sha256(readBytes(paths[i]));
    using Hooks = RecoveryTransactionTestAccess::Hooks;
    for (const auto failure : {RecoveryPhase::Write, RecoveryPhase::Flush, RecoveryPhase::BeforeCommit,
         RecoveryPhase::Published, RecoveryPhase::Cleanup}) {
        SCOPED_TRACE(int(failure));
        auto hooks = std::make_shared<Hooks>();
        bool cancelled = false;
        if (failure == RecoveryPhase::Write) {
            hooks->write = [](QIODevice &file, const char *data, qint64 size) {
                return file.write(data, size / 2);
            };
        } else if (failure == RecoveryPhase::Flush) {
            hooks->flush = [](QFileDevice &) { return false; };
        } else if (failure == RecoveryPhase::BeforeCommit) {
            hooks->phase = [&](RecoveryPhase phase) { if (phase == failure) cancelled = true; };
        } else if (failure == RecoveryPhase::Published) {
            hooks->commit = [](QSaveFile &) { return false; };
        } else {
            hooks->phase = [](RecoveryPhase phase) {
                if (phase == RecoveryPhase::Cleanup) throw std::runtime_error("injected post-commit cleanup failure");
            };
        }
        {
            auto prepared = RecoveryTransactionTestAccess::prepare(root_, record(1, digest), {}, {},
                [&] { return cancelled; }, hooks);
            if (failure == RecoveryPhase::Published || failure == RecoveryPhase::Cleanup) {
                ASSERT_TRUE(succeeded(prepared));
                const auto receipt = prepared.value()->commit();
                EXPECT_EQ(receipt.published, failure == RecoveryPhase::Cleanup);
                EXPECT_EQ(receipt.cleanupWarning, failure == RecoveryPhase::Cleanup);
            } else {
                ASSERT_FALSE(prepared);
            }
        }
        EXPECT_EQ(inventory(root_), inventoryBefore);
        for (std::size_t i = 0; i < paths.size(); ++i) {
            EXPECT_EQ(sha256(readBytes(paths[i])), hashes[i]);
            ASSERT_NO_FATAL_FAILURE(expectUnleased(paths[i]));
        }
        if (failure != RecoveryPhase::Cleanup) EXPECT_EQ(readBytes(recordPath()), previous);
    }
    const auto newer = candidate();
    ASSERT_TRUE(newer.record && newer.record->catalogState);
    EXPECT_EQ(std::get<ProjectSnapshotV2>(newer.record->catalogState->snapshot).activeDensityMapId, maps_[1].id);
    EXPECT_NE(newer.record->digest, digest);
    EXPECT_FALSE(restoreCatalogRecovery(root_, found, {}, openLimits));
    EXPECT_FALSE(rejectRecovery(root_, found));
    const auto current = candidate();
    ASSERT_TRUE(current.record);
    EXPECT_EQ(current.record->digest, newer.record->digest);

    {
        const auto lease = RecoveryLease::acquire(session_);
        ASSERT_TRUE(succeeded(lease));
        EXPECT_EQ(candidate().session, RecoverySessionState::Active);
        EXPECT_FALSE(restoreCatalogRecovery(root_, newer, {}, openLimits));
        EXPECT_FALSE(rejectRecovery(root_, newer));
    }
    ASSERT_TRUE(succeeded(rejectRecovery(root_, newer)));
    const auto rejected = candidate();
    EXPECT_EQ(rejected.session, RecoverySessionState::Rejected);
    ASSERT_TRUE(rejected.record && rejected.record->catalogState);
    EXPECT_EQ(rejected.record->catalogState->bindings, newer.record->catalogState->bindings);
    EXPECT_FALSE(restoreCatalogRecovery(root_, rejected, {}, openLimits));
}

TEST_F(RecoveryV3, RestoreCancellationAndAggregateBudgetDoNotPublishLifecycle)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(saveFirstMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(publish(record(1)));
    ASSERT_TRUE(succeeded(closeRecovery(root_, session_)));
    const auto closed = candidate();
    ASSERT_TRUE(closed.record);
    const auto prior = readBytes(recordPath());
    const auto explicitBytes = readBytes(savedPath_);
    auto limits = RecoveryLimits{};
    limits.maxDiscoveryBytes = std::uint64_t(prior.size() + explicitBytes.size() - 1);
    EXPECT_FALSE(discoverCatalogRecovery(root_, limits));
    EXPECT_FALSE(restoreCatalogRecovery(root_, closed, limits, openLimits));
    const auto stopped = restoreCatalogRecovery(root_, closed, {}, openLimits, [] { return true; });
    ASSERT_FALSE(stopped);
    EXPECT_EQ(stopped.error().code, ErrorCode::Cancelled);
    auto probeLimits = openLimits;
    probeLimits.density.indexBytes = 1;
    EXPECT_FALSE(restoreCatalogRecovery(root_, closed, {}, probeLimits));
    EXPECT_EQ(readBytes(recordPath()), prior);
    EXPECT_EQ(readBytes(savedPath_), explicitBytes);
    const auto retried = restoreCatalogRecovery(root_, candidate(), {}, openLimits);
    ASSERT_TRUE(succeeded(retried));
    EXPECT_EQ(retried.value().source->disposition, RecoveryDisposition::Open);
}

TEST_F(RecoveryV3, FirstPublicationRechecksAbsentRecordUnderTheLock)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_FALSE(QFileInfo::exists(recordPath()));
    const auto competing = record(1);
    const auto publishedBytes = encodeRecoveryV3(competing, {});
    ASSERT_TRUE(succeeded(publishedBytes));
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase phase) {
        if (phase == RecoveryPhase::BeforeLock) ASSERT_NO_FATAL_FAILURE(publish(competing));
    };
    const auto first = RecoveryTransactionTestAccess::prepare(root_, record(0), {}, {}, {}, std::move(hooks));
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().code, ErrorCode::InvalidValue);
    EXPECT_EQ(readBytes(recordPath()), publishedBytes.value());
    const auto established = candidate();
    ASSERT_TRUE(established.record && established.record->catalogState);
    EXPECT_EQ(established.record->digest, sha256(publishedBytes.value()));
    EXPECT_EQ(std::get<ProjectSnapshotV2>(established.record->catalogState->snapshot).activeDensityMapId, maps_[1].id);
}

TEST_F(RecoveryV3, ProcessTerminationPreservesOldRecordOrCompleteNewCatalog)
{
    ASSERT_NO_FATAL_FAILURE(addMap());
    ASSERT_NO_FATAL_FAILURE(saveFirstMap());
    ASSERT_NO_FATAL_FAILURE(addMap());
    const auto seed = area_.filePath(QStringLiteral("next-recovery-envelope"));
    const auto nextBytes = encodeRecoveryV3(record(1), {});
    ASSERT_TRUE(succeeded(nextBytes));
    ASSERT_TRUE(writeBytes(seed, nextBytes.value()));
    ASSERT_TRUE(QDir().mkpath(root_));
    const std::array paths{savedPath_, savedCache(), mapPath(0), mapPath(1)};
    std::array<QByteArray, paths.size()> hashes;
    for (std::size_t i = 0; i < paths.size(); ++i) hashes[i] = sha256(readBytes(paths[i]));
    const auto terminate = [&](const QString &phase) {
        QProcess child;
        child.start(QString::fromUtf8(RECOVERY_V3_CRASH_PROBE_EXE),
            {phase, root_, session_.toString(QUuid::WithoutBraces), seed});
        ASSERT_TRUE(child.waitForStarted()) << child.errorString().toStdString();
        ASSERT_TRUE(child.waitForFinished(10000)) << child.errorString().toStdString();
        EXPECT_EQ(child.exitCode(), 78) << child.readAllStandardError().toStdString();
        const auto lease = RecoveryLease::active(session_);
        ASSERT_TRUE(succeeded(lease));
        EXPECT_FALSE(lease.value());
        for (std::size_t i = 0; i < paths.size(); ++i) {
            EXPECT_EQ(sha256(readBytes(paths[i])), hashes[i]);
            ASSERT_NO_FATAL_FAILURE(expectUnleased(paths[i]));
        }
    };

    ASSERT_NO_FATAL_FAILURE(terminate("before"));
    EXPECT_FALSE(QFileInfo::exists(recordPath()));
    const auto missing = discoverCatalogRecovery(root_);
    ASSERT_TRUE(succeeded(missing));
    EXPECT_TRUE(missing.value().empty());
    ASSERT_NO_FATAL_FAILURE(publish(record(0))); // stale lock reclamation after termination
    const auto previous = readBytes(recordPath());
    ASSERT_NE(previous, nextBytes.value());

    ASSERT_NO_FATAL_FAILURE(terminate("before"));
    EXPECT_EQ(readBytes(recordPath()), previous);
    const auto oldCandidate = candidate();
    ASSERT_EQ(oldCandidate.session, RecoverySessionState::Interrupted);
    ASSERT_EQ(oldCandidate.relation, RecoveryRelation::Modified);
    ASSERT_TRUE(oldCandidate.record && oldCandidate.record->catalogState);
    EXPECT_EQ(oldCandidate.record->catalogState->bindings, record(0).catalogState->bindings);
    EXPECT_EQ(std::get<ProjectSnapshotV2>(oldCandidate.record->catalogState->snapshot).activeDensityMapId, maps_[0].id);

    ASSERT_NO_FATAL_FAILURE(terminate("after"));
    EXPECT_EQ(readBytes(recordPath()), nextBytes.value());
    const auto newCandidate = candidate();
    ASSERT_TRUE(newCandidate.record && newCandidate.record->catalogState);
    EXPECT_EQ(newCandidate.relation, RecoveryRelation::Modified);
    EXPECT_EQ(newCandidate.record->digest, sha256(nextBytes.value()));
    EXPECT_EQ(newCandidate.record->catalogState->bindings, record(1).catalogState->bindings);
    EXPECT_FALSE(restoreCatalogRecovery(root_, oldCandidate, {}, openLimits));
    ASSERT_TRUE(succeeded(closeRecovery(root_, session_)));
    EXPECT_EQ(candidate().session, RecoverySessionState::Closed);

    ASSERT_NO_FATAL_FAILURE(terminate("reopen"));
    const auto reopened = candidate();
    ASSERT_TRUE(reopened.record && reopened.record->catalogState);
    EXPECT_EQ(reopened.session, RecoverySessionState::Interrupted);
    EXPECT_EQ(reopened.record->disposition, RecoveryDisposition::Open);
    EXPECT_EQ(reopened.record->digest, sha256(nextBytes.value()));
    EXPECT_EQ(reopened.record->catalogState->bindings, record(1).catalogState->bindings);
    const auto restored = restoreCatalogRecovery(root_, reopened, {}, openLimits);
    ASSERT_TRUE(succeeded(restored));
    EXPECT_EQ(restored.value().project.snapshot.activeDensityMapId, maps_[1].id);
}

} // namespace

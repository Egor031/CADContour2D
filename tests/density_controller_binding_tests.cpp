#include "operation_test_support.h"
#include "persistence/project_storage.h"
#include "project_test_access.h"
#include "recovery_test_access.h"
#include "save_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtEndian>
#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <numeric>
#include <optional>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using namespace cadcontour::persistence;
using namespace cadcontour::test;

constexpr cache::ResourceLimits importLimits{8ULL << 20, 64ULL << 20, 8};
constexpr TileBudgets readBudgets{8ULL << 20, 8ULL << 20, 64ULL << 20};
constexpr ManifestLimits manifestLimits{4ULL << 20, 4096, 32};

QString qtPath(const std::filesystem::path &path)
{
    return QString::fromStdWString(path.wstring());
}

QByteArray digest(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
        ADD_FAILURE() << path.toStdString() << ": " << file.errorString().toStdString();
        return {};
    }
    return hash.result();
}

void expectManifestV1(const QString &path, const ProjectSnapshot &expected)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    const auto parsed = decodeManifest(bytes, manifestLimits);
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed.value().datasets.size(), 1u);
    const auto encoded = encodeManifest(expected, manifestLimits);
    ASSERT_TRUE(encoded);
    EXPECT_EQ(bytes, encoded.value());
}

void expectDatasetUnavailable(const CommandResult &result)
{
    EXPECT_EQ(result.outcome, CommandOutcome::Rejected);
    ASSERT_TRUE(result.failure);
    EXPECT_EQ(result.failure->category, CommandError::UnsafeState);
    EXPECT_EQ(result.failure->detail, ErrorDetail::DatasetUnavailable);
}

void expectCounts(const QString &path)
{
    auto opened = TileReader::open(path, readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr) << path.toStdString();
    constexpr std::array<TileKey, 3> written{{{0, 0}, {1, 0}, {0, 1}}};
    EXPECT_EQ((*reader)->dimensions(), (TileDimensions{257, 257}));
    ASSERT_EQ((*reader)->storedTileCount(), written.size());
    for (std::size_t i = 0; i < written.size(); ++i)
        EXPECT_EQ((*reader)->storedKey(i), written[i]);
    EXPECT_FALSE((*reader)->storedKey(written.size()));

    std::uint64_t sum = 0;
    for (std::uint64_t y = 0; y < 2; ++y) {
        for (std::uint64_t x = 0; x < 2; ++x) {
            SCOPED_TRACE(::testing::Message() << "tile " << x << ", " << y);
            const TileDimensions shape{x == 0 ? 256u : 1u, y == 0 ? 256u : 1u};
            auto result = (*reader)->read({x, y});
            const auto *tile = std::get_if<TileCounts>(&result);
            ASSERT_NE(tile, nullptr);
            EXPECT_EQ(tile->shape, shape);
            std::vector<std::uint64_t> expected(shape.width * shape.height);
            if (x == 0 && y == 0) {
                expected[0] = 2;
                expected[255] = 1;
            }
            if (x == 1 && y == 0) {
                expected[0] = 1;
                expected[1] = 1;
            }
            if (x == 0 && y == 1)
                expected[0] = 1;
            EXPECT_EQ(tile->counts, expected);
            sum += std::accumulate(tile->counts.begin(), tile->counts.end(), std::uint64_t{0});
        }
    }
    EXPECT_EQ(sum, 6u);
}

class DensityControllerBinding : public testing::Test {
protected:
    QTemporaryDir area;
    std::unique_ptr<ProjectController> controller;

    QString storage() const { return area.filePath(QStringLiteral("imports")); }
    QString recoveryRoot() const { return QDir(storage()).filePath(QStringLiteral("recovery")); }
    QString manifest() const { return area.filePath(QStringLiteral("saved/project.pc2dproj")); }
    QString secondManifest() const { return area.filePath(QStringLiteral("moved/project.pc2dproj")); }
    QString cachePath() const
    { return qtPath(controller->project()->dataset()->cachePath()); }
    QString recoveryPath() const
    { return QDir(recoveryRoot()).filePath(recoveryFileName(controller->recoveryRecord()->sessionId)); }
    QStringList attempts() const
    { return QDir(storage()).entryList({QStringLiteral("density-*")}, QDir::Dirs); }

    void SetUp() override
    {
        ASSERT_TRUE(area.isValid());
        restart();
        const auto source = area.filePath(QStringLiteral("fixture.xyz"));
        const QByteArray points = "-1.5 -3.25 0\n-1.5 -3.25 0\n255 -3.25 0\n"
                                  "-1.5 253.25 0\n254.5 -2.25 0\n254.25 -2.5 0\n";
        QFile input(source);
        ASSERT_TRUE(input.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        ASSERT_EQ(input.write(points), points.size());
        input.close();
        ASSERT_NO_FATAL_FAILURE(succeed(controller->importAscXyz({source, importLimits})));
        ASSERT_TRUE(QFile::remove(source));
        ASSERT_TRUE(controller->densityMaps().empty());
    }

    void restart()
    {
        controller.reset();
        controller = std::make_unique<ProjectController>(storage());
        RecoveryTestAccess::timers(*controller);
    }

    void succeed(const CommandResult &started)
    {
        ASSERT_EQ(started.outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(*controller));
        RecoveryTestAccess::timers(*controller);
        const auto &operation = controller->operation();
        ASSERT_EQ(operation.status, OperationStatus::Succeeded)
            << (operation.failure ? operation.failure->detail.data() : "no operation diagnostic");
    }

    void build()
    {
        const auto size = controller->densityMaps().size();
        ASSERT_NO_FATAL_FAILURE(succeed(controller->startDensityBuild()));
        EXPECT_EQ(controller->operation().kind, OperationKind::BuildDensity);
        EXPECT_EQ(controller->operation().decision, PublicationDecision::Accept);
        ASSERT_EQ(controller->densityMaps().size(), size + 1);
    }

    void expectBuildPrepareFailure(BuildErrorCode code)
    {
        const auto mapCount = controller->densityMaps().size();
        const auto files = attempts();
        const auto stamp = controller->project()->operationStamp();
        bool scanned = false;
        const auto observe = QObject::connect(controller.get(), &ProjectController::operationChanged,
            controller.get(), [&] {
                const auto &state = controller->operation();
                scanned |= state.kind == OperationKind::BuildDensity
                    && state.progress.phase == OperationPhase::DensityScan;
            });
        const auto started = controller->startDensityBuild();
        const bool finished = started.outcome == CommandOutcome::Applied && finish(*controller);
        QObject::disconnect(observe);
        ASSERT_EQ(started.outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finished);
        const auto &operation = controller->operation();
        EXPECT_EQ(operation.kind, OperationKind::BuildDensity);
        EXPECT_EQ(operation.status, OperationStatus::Failed);
        EXPECT_EQ(operation.decision, PublicationDecision::Discard);
        ASSERT_TRUE(operation.failure);
        EXPECT_EQ(operation.failure->reason, FailureReason::DensityBuildFailed);
        EXPECT_EQ(operation.failure->phase, OperationPhase::Preparing);
        ASSERT_TRUE(operation.failure->densityError);
        EXPECT_EQ(operation.failure->densityError->phase, BuildPhase::Prepare);
        EXPECT_EQ(operation.failure->densityError->code, code);
        EXPECT_FALSE(operation.failure->densityError->detail.isEmpty());
        EXPECT_FALSE(scanned);
        EXPECT_EQ(controller->densityMaps().size(), mapCount);
        EXPECT_EQ(attempts(), files);
        EXPECT_EQ(controller->project()->operationStamp(), stamp);
    }

    void expectPhysicalSubstitutionRejected()
    {
        const auto path = cachePath();
        const auto old = path + QStringLiteral(".original");
        const auto originalDigest = digest(path);
        const auto logicalId = controller->project()->dataset()->cacheId;
        ASSERT_TRUE(QFile::rename(path, old));
        ASSERT_TRUE(QFile::copy(old, path));
        EXPECT_EQ(digest(path), originalDigest);
        {
            auto reader = cache::CacheReader::open(path, importLimits);
            ASSERT_TRUE(reader);
            EXPECT_EQ(reader.value()->metadata().id, logicalId);
        }
        ASSERT_NO_FATAL_FAILURE(expectBuildPrepareFailure(BuildErrorCode::SnapshotMismatch));
        ASSERT_TRUE(controller->pointCacheAvailability());
        EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
        EXPECT_EQ(digest(path), originalDigest);
        EXPECT_EQ(digest(old), originalDigest);
        ASSERT_TRUE(QFile::remove(path));
        ASSERT_TRUE(QFile::rename(old, path));
        // A rename can change NTFS ChangeTime. Only explicit observation refreshes it.
        ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
        EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    }
};

TEST_F(DensityControllerBinding, RepeatedExplicitBuildAcceptsIndependentExactMaps)
{
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    const auto stamp = controller->project()->operationStamp();
    const auto &dataset = *controller->project()->dataset();
    EXPECT_EQ(controller->operation().kind, OperationKind::Import);

    OperationTestAccess::densityPreparation(*controller, [](const DensityReadyProduct &product) {
        EXPECT_EQ(product.limits, applicationDensityBuildLimits());
    });
    ASSERT_NO_FATAL_FAILURE(build());
    OperationTestAccess::densityPreparation(*controller, {});
    const auto first = controller->densityMaps().front().description;
    ASSERT_TRUE(first);
    const auto firstId = first->id;
    EXPECT_FALSE(firstId.isNull());
    EXPECT_EQ(first->source.cacheId, dataset.cacheId);
    EXPECT_EQ(first->source.location, dataset.location);
    EXPECT_EQ(first->source.sourcePath, dataset.sourcePath);
    EXPECT_EQ(first->source.sourceBytes, dataset.sourceBytes);
    EXPECT_EQ(first->source.sourceLines, 6u);
    EXPECT_EQ(first->source.pointCount, 6u);
    EXPECT_FALSE(first->source.hasNonZeroZ);
    EXPECT_DOUBLE_EQ(first->source.minimum.x, -1.5);
    EXPECT_DOUBLE_EQ(first->source.minimum.y, -3.25);
    EXPECT_DOUBLE_EQ(first->source.maximum.x, 255.0);
    EXPECT_DOUBLE_EQ(first->source.maximum.y, 253.25);
    EXPECT_EQ(first->method, DensityBuildMethod::C1);
    EXPECT_EQ(first->formatVersion, 1u);
    EXPECT_EQ(first->tileSide, tileSide);
    EXPECT_EQ(first->constructionGroupSide, constructionGroupSide);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(first->grid.cell()), std::bit_cast<std::uint64_t>(1.0));
    EXPECT_DOUBLE_EQ(first->grid.origin().x, -1.5);
    EXPECT_DOUBLE_EQ(first->grid.origin().y, -3.25);
    EXPECT_EQ(first->grid.width(), 257u);
    EXPECT_EQ(first->grid.height(), 257u);
    const auto upper = first->grid.cellIndex(first->source.maximum);
    ASSERT_TRUE(std::holds_alternative<RasterCellIndex>(upper));
    EXPECT_EQ(std::get<RasterCellIndex>(upper).x, 256u);
    EXPECT_EQ(std::get<RasterCellIndex>(upper).y, 256u);
    ASSERT_TRUE(controller->operation().densityBuildMetrics);
    EXPECT_EQ(controller->operation().densityBuildMetrics->scan.returnedRecords, 6u);
    EXPECT_EQ(controller->operation().densityBuildMetrics->storedCount, 6u);
    const auto firstPath = qtPath(first->path);
    ASSERT_NO_FATAL_FAILURE(expectCounts(firstPath));
    const auto firstHash = digest(firstPath);

    ASSERT_NO_FATAL_FAILURE(build());
    const auto second = controller->densityMaps().back().description;
    ASSERT_TRUE(second);
    EXPECT_FALSE(second->id.isNull());
    EXPECT_NE(firstId, second->id);
    EXPECT_NE(first->path, second->path);
    EXPECT_EQ(controller->densityMaps().front().description, first);
    EXPECT_EQ(controller->densityMaps().front().description->id, firstId);
    EXPECT_EQ(second->source.location, first->source.location);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(second->grid.cell()), std::bit_cast<std::uint64_t>(1.0));
    const auto secondPath = qtPath(second->path);
    ASSERT_NO_FATAL_FAILURE(expectCounts(secondPath));
    EXPECT_EQ(digest(secondPath), firstHash);
    EXPECT_EQ(digest(firstPath), firstHash);
    for (const auto &entry : controller->densityMaps()) {
        EXPECT_EQ(entry.rough.outerContour, ResultStatus::Missing);
        EXPECT_EQ(entry.rough.holes, ResultStatus::Missing);
        EXPECT_EQ(entry.rough.holeGroups, ResultStatus::Missing);
    }
    auto *rough = OperationTestAccess::densityRoughState(*controller, firstId);
    ASSERT_NE(rough, nullptr);
    rough->outerContour = ResultStatus::Current;
    EXPECT_EQ(controller->densityMaps().front().rough.outerContour, ResultStatus::Current);
    EXPECT_EQ(controller->densityMaps().back().rough.outerContour, ResultStatus::Missing);
    EXPECT_EQ(controller->densityMaps().front().description, first);
    EXPECT_EQ(first->id, firstId);
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(controller->project()->operationStamp(), stamp);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), 1);
    EXPECT_TRUE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_FALSE(controller->savedProject());
    EXPECT_FALSE(controller->recoveryRecord());

    ASSERT_EQ(controller->closeProject(true).outcome, CommandOutcome::Applied);
    EXPECT_TRUE(controller->densityMaps().empty());
    controller.reset();
    EXPECT_EQ(first->id, firstId);
    EXPECT_EQ(qtPath(first->source.cachePath()), cache);
    EXPECT_EQ(digest(qtPath(first->source.cachePath())), cacheHash);
    EXPECT_EQ(digest(qtPath(first->path)), firstHash);
    EXPECT_EQ(digest(qtPath(second->path)), firstHash);
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(first->path)));
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(second->path)));
}

TEST_F(DensityControllerBinding, RetainsReadyFingerprintForMetadataCapture)
{
    std::optional<DensityFileFingerprint> readyFingerprint;
    OperationTestAccess::densityPreparation(*controller, [&](const DensityReadyProduct &product) {
        readyFingerprint = product.fingerprint;
        EXPECT_EQ(product.metrics.readback.envelopeBytes, 80u);
        EXPECT_EQ(product.metrics.readback.envelopeCalls, 1u);
        EXPECT_EQ(product.metrics.readback.indexBytes, 3u * 32u);
        EXPECT_EQ(product.metrics.readback.indexCalls, 1u);
        EXPECT_EQ(product.metrics.readback.payloadBytes, 0u);
        EXPECT_EQ(product.metrics.readback.payloadCalls, 0u);
    });
    const auto releaseHook = qScopeGuard([&] { OperationTestAccess::densityPreparation(*controller, {}); });
    ASSERT_NO_FATAL_FAILURE(build());
    const auto &entry = controller->densityMaps().front();
    const auto map = controller->project()->densityMap(entry.description->id);
    ASSERT_EQ(map, entry.description);
    EXPECT_FALSE(controller->project()->densityMap({}));
    ASSERT_TRUE(readyFingerprint);
    ASSERT_EQ(map->fingerprint, readyFingerprint);

    const auto path = qtPath(map->path);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    file.close();
    ASSERT_GE(bytes.size(), 80);
    const auto indexOffset = qFromLittleEndian<std::uint64_t>(bytes.constData() + 48);
    ASSERT_EQ(indexOffset, static_cast<std::uint64_t>(bytes.size()) - 3u * 32u);
    const auto expected = QCryptographicHash::hash(bytes.first(80) + bytes.sliced(static_cast<qsizetype>(indexOffset)),
                                                   QCryptographicHash::Sha256);
    EXPECT_EQ(readyFingerprint->fileSize, static_cast<std::uint64_t>(bytes.size()));
    EXPECT_EQ(QByteArray(reinterpret_cast<const char *>(readyFingerprint->envelopeSha256.data()), 32), expected);

    ASSERT_EQ(controller->selectDensityMap(map->id).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(QFile::rename(path, path + QStringLiteral(".hidden")));
    const auto cache = cachePath();
    ASSERT_TRUE(QFile::rename(cache, cache + QStringLiteral(".hidden")));
    const auto snapshot = captureSnapshotV2(*controller->project(), QUuid::createUuid(), QUuid::createUuid(), manifestLimits);
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot.value().densityDatasets.size(), 1u);
    EXPECT_EQ(snapshot.value().activeDensityMapId, map->id);
    EXPECT_EQ(snapshot.value().densityDatasets.front().id, map->id);
    EXPECT_EQ(snapshot.value().densityDatasets.front().fingerprint.fileSize, readyFingerprint->fileSize);
    EXPECT_EQ(snapshot.value().densityDatasets.front().fingerprint.envelopeSha256, expected);
}

TEST_F(DensityControllerBinding, OpenBindsObservedIdentityAndKnownPartialAvailability)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->openProject(OpenRequest{.manifestPath = manifest(),
        .replacementConfirmed = true})));
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    ASSERT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = qtPath(controller->densityMaps().front().description->path);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first));
    const auto firstHash = digest(first);
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());

    const auto old = cache + QStringLiteral(".missing");
    ASSERT_TRUE(QFile::rename(cache, old));
    ASSERT_NO_FATAL_FAILURE(expectBuildPrepareFailure(BuildErrorCode::MissingCache));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::Missing);
    const auto errorState = controller->operation().id;
    const auto rejected = controller->startDensityBuild();
    ASSERT_TRUE(rejected.failure);
    EXPECT_EQ(rejected.outcome, CommandOutcome::Rejected);
    EXPECT_EQ(rejected.failure->category, CommandError::UnsafeState);
    EXPECT_EQ(rejected.failure->detail, ErrorDetail::DatasetUnavailable);
    EXPECT_EQ(controller->operation().id, errorState);
    ASSERT_TRUE(QFile::rename(old, cache));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(controller->densityMaps().back().description->path)));
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_FALSE(controller->isDirty());
}

TEST_F(DensityControllerBinding, MissingCacheAllowsDensitySelectionAndBlocksCellHistory)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    const auto manifestHash = digest(manifest());
    ASSERT_NO_FATAL_FAILURE(build());
    const auto a = controller->densityMaps().front().description;
    ASSERT_EQ(controller->setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(build());
    const auto b = controller->densityMaps().back().description;
    const auto aHash = digest(qtPath(a->path));
    const auto bHash = digest(qtPath(b->path));
    ASSERT_EQ(aHash.size(), 32);
    ASSERT_EQ(bHash.size(), 32);

    const auto absent = cache + QStringLiteral(".missing");
    ASSERT_TRUE(QFile::rename(cache, absent));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
    ASSERT_EQ(controller->pointCacheAvailability()->access, CacheAccess::Missing);
    const auto rechecked = controller->operation().id;
    ASSERT_EQ(controller->selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), a);
    ASSERT_EQ(controller->selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), b);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), a);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller->activeDensityMap());
    const auto index = ProjectControllerTestAccess::index(*controller);
    const auto count = ProjectControllerTestAccess::count(*controller);
    const auto stamp = controller->project()->operationStamp();
    expectDatasetUnavailable(controller->undo());
    expectDatasetUnavailable(controller->setCell(1));
    expectDatasetUnavailable(controller->startDensityBuild());
    expectDatasetUnavailable(controller->saveProject());
    expectDatasetUnavailable(controller->saveProjectAs({secondManifest()}));
    EXPECT_EQ(controller->operation().id, rechecked);
    EXPECT_EQ(controller->project()->operationStamp(), stamp);
    EXPECT_EQ(ProjectControllerTestAccess::index(*controller), index);
    EXPECT_EQ(ProjectControllerTestAccess::count(*controller), count);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), 2);
    EXPECT_TRUE(controller->canUndo());
    EXPECT_TRUE(controller->canRedo());
    EXPECT_EQ(digest(manifest()), manifestHash);
    EXPECT_FALSE(QFileInfo::exists(secondManifest()));
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), a);
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), b);

    ASSERT_TRUE(QFile::rename(absent, cache));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->activeDensityMap(), b);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), 1);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(digest(qtPath(a->path)), aHash);
    EXPECT_EQ(digest(qtPath(b->path)), bHash);
}

TEST_F(DensityControllerBinding, UnsavedRestoreAndRecheckObserveTheEffectiveBinding)
{
    const auto projectId = controller->project()->projectId();
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front().description;
    const auto firstHash = digest(qtPath(first->path));
    restart();
    ASSERT_NO_FATAL_FAILURE(succeed(controller->discoverRecovery()));
    ASSERT_EQ(controller->recoveryCandidates().size(), 1u);
    const auto candidate = controller->recoveryCandidates().front();
    EXPECT_EQ(candidate.relation, RecoveryRelation::Unsaved);
    ASSERT_TRUE(candidate.record);
    ASSERT_TRUE(candidate.record->state);
    EXPECT_FALSE(candidate.record->state->datasetIdentity);
    EXPECT_FALSE(candidate.record->baseline);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->restoreRecovery({candidate})));
    EXPECT_EQ(controller->project()->projectId(), projectId);
    EXPECT_EQ(cachePath(), cache);
    EXPECT_FALSE(controller->savedProject());
    EXPECT_TRUE(controller->isDirty());
    EXPECT_EQ(controller->project()->inputRevision(), 0u);
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(first->path)));
    EXPECT_EQ(qtPath(first->source.cachePath()), cache);

    ASSERT_NO_FATAL_FAILURE(build());
    const auto restored = controller->densityMaps().back().description;
    const auto prior = qtPath(restored->path);
    EXPECT_NE(restored->id, first->id);
    EXPECT_EQ(restored->source.location, controller->project()->dataset()->location);
    const auto priorHash = digest(prior);
    ASSERT_NO_FATAL_FAILURE(expectCounts(prior));
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    // The second fault is evaluated against the new observation from accepted Recheck.
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(controller->densityMaps().back().description->path)));
    EXPECT_EQ(digest(prior), priorHash);
    EXPECT_EQ(digest(qtPath(first->path)), firstHash);
    EXPECT_EQ(digest(cache), cacheHash);
}

TEST_F(DensityControllerBinding, DetachedRestoreRechecksTheRecoveryDataset)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    const auto cache = cachePath();
    const auto old = cache + QStringLiteral(".missing");
    const auto cacheHash = digest(cache);
    restart();
    ASSERT_TRUE(QFile::remove(manifest()));
    ASSERT_TRUE(QFile::rename(cache, old));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->discoverRecovery()));
    ASSERT_EQ(controller->recoveryCandidates().size(), 1u);
    const auto candidate = controller->recoveryCandidates().front();
    EXPECT_EQ(candidate.relation, RecoveryRelation::Conflict);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->restoreRecovery({candidate})));
    EXPECT_TRUE(controller->recoveryRequiresSaveAs());
    EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::Missing);
    const auto rejected = controller->startDensityBuild();
    ASSERT_TRUE(rejected.failure);
    EXPECT_EQ(rejected.failure->category, CommandError::UnsafeState);
    EXPECT_EQ(rejected.failure->detail, ErrorDetail::DatasetUnavailable);
    EXPECT_TRUE(controller->densityMaps().empty());

    ASSERT_TRUE(QFile::copy(old, cache));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->recheckPointCache()));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(controller->densityMaps().front().description->path)));
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(digest(old), cacheHash);
}

TEST_F(DensityControllerBinding, SaveAsBuildsFromTheNewPhysicalCache)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front().description;
    const auto firstId = first->id;
    const auto firstHash = digest(qtPath(first->path));
    EXPECT_EQ(first->source.location, controller->project()->dataset()->location);
    const auto original = cachePath();
    const auto originalDigest = digest(original);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProjectAs({secondManifest()})));
    ASSERT_EQ(controller->densityMaps().size(), 1u);
    const auto moved = cachePath();
    ASSERT_NE(moved, original);
    EXPECT_EQ(digest(moved), originalDigest);
    EXPECT_EQ(controller->densityMaps().front().description, first);
    EXPECT_EQ(first->id, firstId);
    EXPECT_EQ(qtPath(first->source.cachePath()), original);
    EXPECT_NE(first->source.location, controller->project()->dataset()->location);
    const auto renamed = original + QStringLiteral(".unavailable");
    ASSERT_TRUE(QFile::rename(original, renamed));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto second = controller->densityMaps().back().description;
    EXPECT_NE(firstId, second->id);
    EXPECT_EQ(first->source.cacheId, second->source.cacheId);
    EXPECT_EQ(qtPath(second->source.cachePath()), moved);
    EXPECT_EQ(second->source.location, controller->project()->dataset()->location);
    ASSERT_TRUE(first->fingerprint);
    EXPECT_EQ(second->fingerprint, first->fingerprint);
    const auto projected = captureSnapshotV2(*controller->project(), QUuid::createUuid(), QUuid::createUuid(), manifestLimits);
    ASSERT_TRUE(projected);
    ASSERT_EQ(projected.value().densityDatasets.size(), 2u);
    EXPECT_EQ(projected.value().densityDatasets[0].id, firstId);
    EXPECT_EQ(projected.value().densityDatasets[1].id, second->id);
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(second->path)));
    EXPECT_EQ(digest(qtPath(second->path)), firstHash);
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(controller->densityMaps().back().description->path)));
    ASSERT_TRUE(QFile::rename(renamed, original));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->openProject(OpenRequest{.manifestPath = secondManifest(),
        .replacementConfirmed = true})));
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_EQ(first->id, firstId);
    EXPECT_EQ(qtPath(first->source.cachePath()), original);
    EXPECT_EQ(qtPath(second->source.cachePath()), moved);
    EXPECT_EQ(digest(qtPath(first->path)), firstHash);
    EXPECT_EQ(digest(qtPath(second->path)), firstHash);
    EXPECT_EQ(digest(original), originalDigest);
    EXPECT_EQ(digest(moved), originalDigest);
}

TEST_F(DensityControllerBinding, FailedSaveAsAndUncertainSaveKeepTheObservedBinding)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    const auto binding = controller->project()->dataset()->location;
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    SaveTestAccess::configure(*controller, [](SavePhase phase) {
        if (phase == SavePhase::ManifestCommit)
            throw SaveError{SaveErrorCode::FileIO, phase};
    });
    ASSERT_EQ(controller->saveProjectAs({secondManifest()}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Failed);
    EXPECT_EQ(controller->project()->dataset()->location, binding);
    EXPECT_FALSE(controller->unconfirmedSave());
    EXPECT_FALSE(QFileInfo::exists(secondManifest()));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = qtPath(controller->densityMaps().front().description->path);
    const auto firstHash = digest(first);

    SaveTestAccess::configure(*controller, {}, {}, [](QSaveFile &file) { file.commit(); return false; });
    ASSERT_EQ(controller->saveProject().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Failed);
    ASSERT_TRUE(controller->operation().failure);
    ASSERT_TRUE(controller->operation().failure->saveError);
    EXPECT_EQ(controller->operation().failure->saveError->code, SaveErrorCode::PublicationUncertain);
    ASSERT_TRUE(controller->unconfirmedSave());
    EXPECT_EQ(controller->project()->dataset()->location, binding);
    EXPECT_EQ(cachePath(), cache);
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(controller->densityMaps().back().description->path)));
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(cache), cacheHash);
}

TEST_F(DensityControllerBinding, MapsLeaveHistoryAndPersistentContentV1Intact)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    const auto initialManifest = controller->savedProject()->snapshot;
    const auto initialRecovery = controller->recoveryRecord()->state->snapshot;
    const auto exactCell = std::nextafter(0.1, 1.0);
    ASSERT_EQ(controller->setCell(exactCell).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto stamp = controller->project()->operationStamp();
    const auto fileHash = digest(manifest());
    const auto recordHash = digest(recoveryPath());
    const auto recorded = controller->recoveryRecord()->digest;
    const auto baseline = controller->savedProject()->manifestDigest;
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_TRUE(controller->densityMaps().empty());

    ASSERT_NO_FATAL_FAILURE(build());
    const auto firstDescription = controller->densityMaps().front().description;
    const auto firstId = firstDescription->id;
    const auto first = qtPath(firstDescription->path);
    const auto firstHash = digest(first);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first));
    EXPECT_EQ(controller->project()->operationStamp(), stamp);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()), std::bit_cast<std::uint64_t>(1.0));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_TRUE(controller->canRedo());
    EXPECT_EQ(controller->savedProject()->snapshot.snapshotId, initialManifest.snapshotId);
    EXPECT_EQ(controller->savedProject()->manifestDigest, baseline);
    EXPECT_EQ(controller->recoveryRecord()->digest, recorded);
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_EQ(digest(manifest()), fileHash);
    EXPECT_EQ(digest(recoveryPath()), recordHash);

    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->densityMaps().size(), 1u);
    EXPECT_EQ(controller->densityMaps().front().description->id, firstId);
    ASSERT_NO_FATAL_FAILURE(build());
    const auto secondDescription = controller->densityMaps().back().description;
    const auto secondId = secondDescription->id;
    const auto second = qtPath(secondDescription->path);
    const auto secondHash = digest(second);
    EXPECT_NE(firstId, secondId);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(firstDescription->grid.cell()), std::bit_cast<std::uint64_t>(1.0));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(secondDescription->grid.cell()), std::bit_cast<std::uint64_t>(exactCell));
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()), std::bit_cast<std::uint64_t>(1.0));
    EXPECT_EQ(controller->densityMaps().front().description->id, firstId);
    EXPECT_EQ(controller->densityMaps().back().description->id, secondId);
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()), std::bit_cast<std::uint64_t>(exactCell));
    EXPECT_EQ(controller->densityMaps().front().description, firstDescription);
    EXPECT_EQ(controller->densityMaps().back().description, secondDescription);
    EXPECT_TRUE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    EXPECT_NE(digest(recoveryPath()), recordHash);
    EXPECT_NE(controller->recoveryRecord()->digest, recorded);
    const auto &currentRecovery = controller->recoveryRecord()->state->snapshot;
    auto expectedRecovery = initialRecovery;
    expectedRecovery.cell = exactCell;
    expectedRecovery.snapshotId = currentRecovery.snapshotId;
    const auto expectedRecoveryV1 = encodeManifest(expectedRecovery, manifestLimits);
    const auto currentRecoveryV1 = encodeManifest(currentRecovery, manifestLimits);
    ASSERT_TRUE(expectedRecoveryV1);
    ASSERT_TRUE(currentRecoveryV1);
    EXPECT_EQ(currentRecoveryV1.value(), expectedRecoveryV1.value());
    EXPECT_EQ(controller->savedProject()->manifestDigest, baseline);
    EXPECT_TRUE(controller->isDirty());

    const auto originalCache = cachePath();
    const auto cacheHash = digest(originalCache);
    ASSERT_EQ(controller->selectDensityMap(firstId).outcome, CommandOutcome::Applied);
    EXPECT_TRUE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject()));
    EXPECT_EQ(controller->activeDensityMap(), firstDescription);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(controller->densityMaps().size(), 2u);
    EXPECT_NE(controller->savedProject()->snapshot.snapshotId, initialManifest.snapshotId);
    EXPECT_NE(controller->savedProject()->manifestDigest, baseline);
    auto expectedManifest = initialManifest;
    expectedManifest.cell = exactCell;
    expectedManifest.snapshotId = controller->savedProject()->snapshot.snapshotId;
    ASSERT_NO_FATAL_FAILURE(expectManifestV1(manifest(), expectedManifest));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProjectAs({secondManifest()})));
    const auto movedCache = cachePath();
    EXPECT_EQ(controller->activeDensityMap(), firstDescription);
    expectedManifest.storageId = controller->savedProject()->snapshot.storageId;
    expectedManifest.snapshotId = controller->savedProject()->snapshot.snapshotId;
    expectedManifest.datasets.front().relativePath =
        pointCacheRelativePath(expectedManifest.storageId, expectedManifest.pointCacheId);
    ASSERT_NO_FATAL_FAILURE(expectManifestV1(secondManifest(), expectedManifest));
    EXPECT_EQ(controller->densityMaps().size(), 2u);
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(second), secondHash);
    restart();
    ASSERT_NO_FATAL_FAILURE(succeed(controller->openProject({secondManifest()})));
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_FALSE(controller->activeDensityMap());
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()),
              std::bit_cast<std::uint64_t>(exactCell));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(digest(originalCache), cacheHash);
    EXPECT_EQ(digest(movedCache), cacheHash);
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(second), secondHash);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first));
    auto opened = TileReader::open(second, readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    EXPECT_EQ((*reader)->dimensions(), (TileDimensions{2565, 2565}));
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < (*reader)->storedTileCount(); ++i) {
        const auto key = (*reader)->storedKey(i);
        ASSERT_TRUE(key);
        const auto read = (*reader)->read(*key);
        const auto *tile = std::get_if<TileCounts>(&read);
        ASSERT_NE(tile, nullptr);
        sum += std::accumulate(tile->counts.begin(), tile->counts.end(), std::uint64_t{0});
    }
    EXPECT_EQ(sum, 6u);
}

TEST_F(DensityControllerBinding, WorkingSelectionLeavesCleanV1AndModifiedRecoveryPayloadIntact)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    const auto explicitSnapshot = controller->savedProject()->snapshot;
    const auto explicitDigest = controller->savedProject()->manifestDigest;
    const auto explicitHash = digest(manifest());
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    const auto path = recoveryPath();
    const auto recoveryHash = digest(path);
    const auto recoveryDigest = controller->recoveryRecord()->digest;
    const auto initialRecovery = controller->recoveryRecord()->state->snapshot;
    const auto runtime = controller->project()->runtimeIdentity();

    ASSERT_NO_FATAL_FAILURE(build());
    const auto a = controller->densityMaps().front().description;
    ASSERT_EQ(controller->setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(build());
    const auto b = controller->densityMaps().back().description;
    const auto aHash = digest(qtPath(a->path));
    const auto bHash = digest(qtPath(b->path));
    ASSERT_EQ(aHash.size(), 32);
    ASSERT_EQ(bHash.size(), 32);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto staysClean = [&] {
        EXPECT_FALSE(controller->isDirty());
        EXPECT_EQ(controller->savedProject()->snapshot.snapshotId, explicitSnapshot.snapshotId);
        EXPECT_EQ(controller->savedProject()->manifestDigest, explicitDigest);
        EXPECT_EQ(controller->recoveryRecord()->digest, recoveryDigest);
        EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
        EXPECT_EQ(digest(manifest()), explicitHash);
        EXPECT_EQ(digest(path), recoveryHash);
    };
    ASSERT_EQ(controller->selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), a);
    staysClean();
    ASSERT_EQ(controller->selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), b);
    staysClean();
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), a);
    staysClean();
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->activeDensityMap(), b);
    staysClean();

    ASSERT_EQ(controller->setCell(0.5).outcome, CommandOutcome::Applied);
    EXPECT_TRUE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    ASSERT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
    const auto modifiedDigest = controller->recoveryRecord()->digest;
    EXPECT_NE(modifiedDigest, recoveryDigest);
    auto expected = initialRecovery;
    expected.cell = 0.5;
    expected.snapshotId = controller->recoveryRecord()->state->snapshot.snapshotId;
    const auto expectedBytes = encodeManifest(expected, manifestLimits);
    ASSERT_TRUE(expectedBytes);

    ASSERT_EQ(controller->closeProject().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(spinUntil([&] { return controller->operation().kind == OperationKind::CloseRecovery; }));
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    EXPECT_FALSE(controller->activeDensityMap());
    ASSERT_NO_FATAL_FAILURE(succeed(controller->discoverRecovery()));
    ASSERT_EQ(controller->recoveryCandidates().size(), 1u);
    const auto candidate = controller->recoveryCandidates().front();
    ASSERT_EQ(candidate.relation, RecoveryRelation::Modified);
    ASSERT_EQ(candidate.session, RecoverySessionState::Closed);
    ASSERT_TRUE(candidate.record && candidate.record->state && candidate.record->baseline);
    EXPECT_EQ(candidate.record->disposition, RecoveryDisposition::Closed);
    EXPECT_NE(candidate.record->digest, modifiedDigest);
    const auto closedBytes = encodeManifest(candidate.record->state->snapshot, manifestLimits);
    ASSERT_TRUE(closedBytes);
    EXPECT_EQ(closedBytes.value(), expectedBytes.value());
    EXPECT_EQ(candidate.record->baseline->manifestDigest, explicitDigest);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->restoreRecovery({candidate})));
    EXPECT_EQ(controller->project()->projectId(), explicitSnapshot.projectId);
    EXPECT_NE(controller->project()->runtimeIdentity(), runtime);
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_FALSE(controller->activeDensityMap());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_DOUBLE_EQ(controller->project()->cell(), 0.5);
    EXPECT_TRUE(controller->isDirty());
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->state);
    const auto restoredBytes = encodeManifest(controller->recoveryRecord()->state->snapshot, manifestLimits);
    ASSERT_TRUE(restoredBytes);
    EXPECT_EQ(restoredBytes.value(), expectedBytes.value());
    EXPECT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
    EXPECT_EQ(digest(manifest()), explicitHash);
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(digest(qtPath(a->path)), aHash);
    EXPECT_EQ(digest(qtPath(b->path)), bHash);
    ASSERT_NO_FATAL_FAILURE(expectCounts(qtPath(a->path)));

    ASSERT_NO_FATAL_FAILURE(build());
    const auto restoredMap = controller->densityMaps().back().description;
    const auto restoredHash = digest(qtPath(restoredMap->path));
    ASSERT_EQ(restoredHash.size(), 32);
    ASSERT_EQ(controller->selectDensityMap(restoredMap->id).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->openProject(OpenRequest{.manifestPath = manifest(),
        .replacementConfirmed = true})));
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_FALSE(controller->activeDensityMap());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_FALSE(controller->isDirty());
    EXPECT_DOUBLE_EQ(controller->project()->cell(), 1);
    EXPECT_EQ(digest(manifest()), explicitHash);
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(digest(qtPath(restoredMap->path)), restoredHash);
    EXPECT_EQ(digest(qtPath(a->path)), aHash);
    EXPECT_EQ(digest(qtPath(b->path)), bHash);
}

} // namespace

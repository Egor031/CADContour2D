#include "operation_test_support.h"
#include "recovery_test_access.h"
#include "save_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using namespace cadcontour::persistence;
using namespace cadcontour::test;

constexpr cache::ResourceLimits importLimits{8ULL << 20, 64ULL << 20, 8};
constexpr TileBudgets readBudgets{8ULL << 20, 8ULL << 20, 64ULL << 20};
constexpr ManifestLimits manifestLimits{4ULL << 20, 4096, 32};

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
    { return QString::fromStdWString(controller->project()->dataset()->cachePath().wstring()); }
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

    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front();
    EXPECT_EQ(first.source.id, dataset.cacheId);
    EXPECT_EQ(first.source.pointCount, 6u);
    EXPECT_FALSE(first.source.hasNonZeroZ);
    EXPECT_DOUBLE_EQ(first.source.bounds.minX, -1.5);
    EXPECT_DOUBLE_EQ(first.source.bounds.minY, -3.25);
    EXPECT_DOUBLE_EQ(first.source.bounds.maxX, 255.0);
    EXPECT_DOUBLE_EQ(first.source.bounds.maxY, 253.25);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(first.grid.cell()), std::bit_cast<std::uint64_t>(1.0));
    EXPECT_DOUBLE_EQ(first.grid.origin().x, -1.5);
    EXPECT_DOUBLE_EQ(first.grid.origin().y, -3.25);
    EXPECT_EQ(first.grid.width(), 257u);
    EXPECT_EQ(first.grid.height(), 257u);
    EXPECT_EQ(first.limits, applicationDensityBuildLimits());
    EXPECT_EQ(first.metrics.scan.returnedRecords, 6u);
    EXPECT_EQ(first.metrics.storedCount, 6u);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first.path));
    const auto firstHash = digest(first.path);

    ASSERT_NO_FATAL_FAILURE(build());
    const auto second = controller->densityMaps().back().path;
    EXPECT_NE(first.path, second);
    ASSERT_NO_FATAL_FAILURE(expectCounts(second));
    EXPECT_EQ(digest(first.path), firstHash);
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
    ASSERT_NO_FATAL_FAILURE(expectCounts(first.path));
    ASSERT_NO_FATAL_FAILURE(expectCounts(second));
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
    const auto first = controller->densityMaps().front().path;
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
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().back().path));
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_FALSE(controller->isDirty());
}

TEST_F(DensityControllerBinding, UnsavedRestoreAndRecheckObserveTheEffectiveBinding)
{
    const auto projectId = controller->project()->projectId();
    const auto cache = cachePath();
    const auto cacheHash = digest(cache);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front().path;
    const auto firstHash = digest(first);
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

    ASSERT_NO_FATAL_FAILURE(build());
    const auto prior = controller->densityMaps().back().path;
    const auto priorHash = digest(prior);
    ASSERT_NO_FATAL_FAILURE(expectCounts(prior));
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    // The second fault is evaluated against the new observation from accepted Recheck.
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().back().path));
    EXPECT_EQ(digest(prior), priorHash);
    EXPECT_EQ(digest(first), firstHash);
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
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().front().path));
    EXPECT_EQ(digest(cache), cacheHash);
    EXPECT_EQ(digest(old), cacheHash);
}

TEST_F(DensityControllerBinding, SaveAsBuildsFromTheNewPhysicalCache)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front().path;
    const auto firstHash = digest(first);
    const auto original = cachePath();
    const auto originalDigest = digest(original);
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProjectAs({secondManifest()})));
    ASSERT_EQ(controller->densityMaps().size(), 1u);
    ASSERT_NE(cachePath(), original);
    EXPECT_EQ(digest(cachePath()), originalDigest);
    const auto renamed = original + QStringLiteral(".unavailable");
    ASSERT_TRUE(QFile::rename(original, renamed));
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().back().path));
    ASSERT_NO_FATAL_FAILURE(expectPhysicalSubstitutionRejected());
    ASSERT_NO_FATAL_FAILURE(build());
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().back().path));
    ASSERT_TRUE(QFile::rename(renamed, original));
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(original), originalDigest);
    EXPECT_EQ(digest(cachePath()), originalDigest);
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
    const auto first = controller->densityMaps().front().path;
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
    ASSERT_NO_FATAL_FAILURE(expectCounts(controller->densityMaps().back().path));
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(cache), cacheHash);
}

TEST_F(DensityControllerBinding, MapsLeaveHistoryAndPersistentContentV1Intact)
{
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject({manifest()})));
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    const auto exactCell = std::nextafter(0.1, 1.0);
    ASSERT_EQ(controller->setCell(exactCell).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto stamp = controller->project()->operationStamp();
    const auto snapshotId = controller->savedProject()->snapshot.snapshotId;
    const auto fileHash = digest(manifest());
    const auto recordHash = digest(recoveryPath());
    const auto recorded = controller->recoveryRecord()->digest;
    const auto baseline = controller->savedProject()->manifestDigest;
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_TRUE(controller->densityMaps().empty());

    ASSERT_NO_FATAL_FAILURE(build());
    const auto first = controller->densityMaps().front().path;
    const auto firstHash = digest(first);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first));
    EXPECT_EQ(controller->project()->operationStamp(), stamp);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_TRUE(controller->canRedo());
    EXPECT_EQ(controller->savedProject()->snapshot.snapshotId, snapshotId);
    EXPECT_EQ(controller->savedProject()->manifestDigest, baseline);
    EXPECT_EQ(controller->recoveryRecord()->digest, recorded);
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_EQ(digest(manifest()), fileHash);
    EXPECT_EQ(digest(recoveryPath()), recordHash);

    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->densityMaps().size(), 1u);
    ASSERT_NO_FATAL_FAILURE(build());
    const auto second = controller->densityMaps().back().path;
    const auto secondHash = digest(second);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->densityMaps().front().grid.cell()),
              std::bit_cast<std::uint64_t>(1.0));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->densityMaps().back().grid.cell()),
              std::bit_cast<std::uint64_t>(exactCell));
    EXPECT_TRUE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    ASSERT_NO_FATAL_FAILURE(succeed(controller->autosave()));
    EXPECT_NE(digest(recoveryPath()), recordHash);
    EXPECT_NE(controller->recoveryRecord()->digest, recorded);
    EXPECT_EQ(controller->recoveryRecord()->state->snapshot.datasets.size(), 1u);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->recoveryRecord()->state->snapshot.cell),
              std::bit_cast<std::uint64_t>(exactCell));
    EXPECT_EQ(controller->savedProject()->manifestDigest, baseline);
    EXPECT_TRUE(controller->isDirty());

    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProject()));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(controller->densityMaps().size(), 2u);
    EXPECT_NE(controller->savedProject()->snapshot.snapshotId, snapshotId);
    EXPECT_NE(controller->savedProject()->manifestDigest, baseline);
    {
        QFile file(manifest());
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const auto parsed = readManifest(file, manifestLimits);
        ASSERT_TRUE(parsed);
        EXPECT_EQ(parsed.value().datasets.size(), 1u);
        EXPECT_EQ(parsed.value().pointCacheId, controller->project()->dataset()->cacheId);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(parsed.value().cell),
                  std::bit_cast<std::uint64_t>(exactCell));
    }
    ASSERT_NO_FATAL_FAILURE(succeed(controller->saveProjectAs({secondManifest()})));
    EXPECT_EQ(controller->densityMaps().size(), 2u);
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(second), secondHash);
    restart();
    ASSERT_NO_FATAL_FAILURE(succeed(controller->openProject({secondManifest()})));
    EXPECT_TRUE(controller->densityMaps().empty());
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()),
              std::bit_cast<std::uint64_t>(exactCell));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(digest(first), firstHash);
    EXPECT_EQ(digest(second), secondHash);
    ASSERT_NO_FATAL_FAILURE(expectCounts(first));
}

} // namespace

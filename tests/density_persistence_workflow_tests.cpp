#include "operation_test_support.h"
#include "persistence/project_open_v2.h"
#include "recovery_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::persistence;
using namespace cadcontour::test;

constexpr cache::ResourceLimits cacheLimits{8ULL << 20, 64ULL << 20, 8};
constexpr ManifestLimits manifestLimits{4ULL << 20, 4096, 32};
constexpr density::TileBudgets tileBudgets{8ULL << 20, 8ULL << 20, 64ULL << 20};

const QByteArray fourPoints = "0 0 0\n0 0 0\n1 0 0\n2.5 1.5 0\n";
const QByteArray sixPoints = "-1.5 -3.25 0\n-1.5 -3.25 0\n255 -3.25 0\n"
                             "-1.5 253.25 0\n254.5 -2.25 0\n254.25 -2.5 0\n";

struct CellCount {
    std::uint64_t x;
    std::uint64_t y;
    std::uint64_t count;
};

QString pathString(const std::filesystem::path &path)
{
    return QString::fromStdWString(path.wstring());
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        ADD_FAILURE() << path.toStdString() << ": " << file.errorString().toStdString();
        return {};
    }
    return file.readAll();
}

bool writeNew(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray sha(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
        ADD_FAILURE() << path.toStdString() << ": " << file.errorString().toStdString();
        return {};
    }
    return hash.result();
}

void expectCounts(const ProjectController &controller, DensityMapId id, density::TileDimensions shape,
                  std::initializer_list<CellCount> counts, std::size_t stored)
{
    auto result = controller.openDensityMapReader(id, tileBudgets);
    ASSERT_TRUE(result);
    auto &reader = result.value().reader;
    ASSERT_TRUE(reader);
    EXPECT_EQ(reader->dimensions(), shape);
    EXPECT_EQ(reader->storedTileCount(), stored);
    EXPECT_EQ(reader->metrics().payloadBytes, 0u);
    for (std::uint64_t sy = 0; sy < shape.height; sy += density::tileSide) {
        for (std::uint64_t sx = 0; sx < shape.width; sx += density::tileSide) {
            const density::TileDimensions tileShape{
                std::min(density::tileSide, shape.width - sx), std::min(density::tileSide, shape.height - sy)};
            std::vector<std::uint64_t> expected(tileShape.width * tileShape.height);
            for (const auto &cell : counts) {
                if (cell.x >= sx && cell.x < sx + tileShape.width && cell.y >= sy && cell.y < sy + tileShape.height)
                    expected[(cell.y - sy) * tileShape.width + cell.x - sx] = cell.count;
            }
            const auto payloadBefore = reader->metrics().payloadBytes;
            const auto read = reader->read({sx / density::tileSide, sy / density::tileSide});
            const auto *tile = std::get_if<density::TileCounts>(&read);
            ASSERT_NE(tile, nullptr);
            EXPECT_EQ(tile->shape, tileShape);
            EXPECT_EQ(tile->counts, expected);
            if (std::ranges::all_of(expected, [](auto count) { return count == 0; }))
                EXPECT_EQ(reader->metrics().payloadBytes, payloadBefore);
            else
                EXPECT_GT(reader->metrics().payloadBytes, payloadBefore);
        }
    }
}

class DensityControllerPersistence : public testing::Test {
protected:
    QTemporaryDir area;
    std::unique_ptr<ProjectController> controller;

    QString manifest() const { return area.filePath(QStringLiteral("сохранено/деталь.pc2dproj")); }
    QString cachePath() const { return pathString(controller->project()->dataset()->cachePath()); }
    QString mapPath(DensityMapId id) const { return pathString(controller->project()->densityMap(id)->path); }

    void SetUp() override
    {
        ASSERT_TRUE(area.isValid());
        restart();
    }

    void restart()
    {
        controller.reset();
        controller = std::make_unique<ProjectController>(area.filePath(QStringLiteral("scratch")));
        RecoveryTestAccess::timers(*controller);
    }

    void complete(const CommandResult &started, OperationKind kind)
    {
        ASSERT_EQ(started.outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(*controller));
        RecoveryTestAccess::timers(*controller);
        const auto &op = controller->operation();
        ASSERT_EQ(op.kind, kind);
        ASSERT_EQ(op.status, OperationStatus::Succeeded)
            << (op.failure ? op.failure->detail.data() : "no operation diagnostic");
    }

    void awaitCatalogOperation(OperationKind kind, OperationStatus expected = OperationStatus::Succeeded)
    {
        const auto id = controller->operation().id;
        ASSERT_TRUE(controller->operation().active);
        ASSERT_EQ(controller->operation().kind, kind);
        QElapsedTimer deadline;
        deadline.start();
        while (controller->operation().active && deadline.elapsed() < 10000) {
            OperationTestAccess::poll(*controller);
            RecoveryTestAccess::timers(*controller);
            ASSERT_EQ(controller->operation().id, id);
            if (controller->operation().active) QThread::msleep(1);
        }
        const auto &op = controller->operation();
        ASSERT_FALSE(op.active);
        ASSERT_EQ(op.status, expected)
            << (op.failure ? op.failure->detail.data() : "no operation diagnostic");
    }

    void completeCatalogOperation(const CommandResult &started, OperationKind kind,
                                  OperationStatus expected = OperationStatus::Succeeded)
    {
        ASSERT_EQ(started.outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(awaitCatalogOperation(kind, expected));
    }

    void waitUntilReady() const
    {
        const auto context = OperationRunnerTestAccess::context(OperationTestAccess::runner(*controller));
        ASSERT_TRUE(context && waitContext(context, true));
    }

    void import(const QByteArray &points)
    {
        const auto path = area.filePath(QStringLiteral("скан.xyz"));
        ASSERT_TRUE(writeNew(path, points));
        ASSERT_NO_FATAL_FAILURE(complete(controller->importAscXyz({path, cacheLimits}), OperationKind::Import));
        ASSERT_TRUE(QFile::remove(path));
    }

    void build(double cell)
    {
        const auto result = controller->setCell(cell);
        ASSERT_TRUE(result.outcome == CommandOutcome::Applied || result.outcome == CommandOutcome::NoChange);
        const auto previous = controller->densityMaps().size();
        ASSERT_NO_FATAL_FAILURE(complete(controller->startDensityBuild(), OperationKind::BuildDensity));
        ASSERT_EQ(controller->densityMaps().size(), previous + 1);
    }

    DensityMapId lastMap() const { return controller->densityMaps().back().description->id; }

    void open(const QString &path)
    {
        ASSERT_NO_FATAL_FAILURE(complete(controller->openProject({
            .manifestPath = path, .replacementConfirmed = true}), OperationKind::Open));
    }

    void expectCatalog(std::initializer_list<DensityMapId> ids, std::optional<DensityMapId> active)
    {
        ASSERT_EQ(controller->densityMaps().size(), ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i)
            EXPECT_EQ(controller->densityMaps()[i].description->id, ids.begin()[i]);
        EXPECT_EQ(controller->activeDensityMapId(), active);
    }

    void restore(QUuid recoveryId)
    {
        ASSERT_NO_FATAL_FAILURE(complete(controller->discoverRecovery(), OperationKind::DiscoverRecovery));
        const auto &candidates = controller->recoveryCandidates();
        const auto found = std::ranges::find(candidates, recoveryId, &RecoveryCandidate::sessionId);
        ASSERT_NE(found, candidates.end());
        ASSERT_EQ(found->session, RecoverySessionState::Closed);
        ASSERT_EQ(found->relation, RecoveryRelation::Modified);
        ASSERT_NO_FATAL_FAILURE(complete(controller->restoreRecovery({*found}), OperationKind::RestoreRecovery));
    }

    void expectProvenance(DensityMapId id, const DensityMapDescription &original)
    {
        const auto current = controller->project()->densityMap(id);
        ASSERT_TRUE(current);
        EXPECT_EQ(current->source.cacheId, original.source.cacheId);
        EXPECT_EQ(current->source.sourcePath, original.source.sourcePath);
        EXPECT_EQ(current->source.sourceBytes, original.source.sourceBytes);
        EXPECT_EQ(current->source.sourceLines, original.source.sourceLines);
        EXPECT_EQ(current->source.pointCount, original.source.pointCount);
        EXPECT_EQ(current->source.minimum.x, original.source.minimum.x);
        EXPECT_EQ(current->source.minimum.y, original.source.minimum.y);
        EXPECT_EQ(current->source.maximum.x, original.source.maximum.x);
        EXPECT_EQ(current->source.maximum.y, original.source.maximum.y);
        EXPECT_EQ(current->method, original.method);
        EXPECT_EQ(current->fingerprint, original.fingerprint);
        EXPECT_EQ(current->grid.cell(), original.grid.cell());
    }
};

TEST_F(DensityControllerPersistence, ExactCatalogThroughSaveOpenAutosaveRestoreAndSaveAs)
{
    ASSERT_NO_FATAL_FAILURE(import(fourPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    const auto originalA = controller->project()->densityMap(a);
    const auto cacheDigest = sha(cachePath());
    const auto aDigest = sha(mapPath(a));
    ASSERT_NO_FATAL_FAILURE(build(2));
    const auto b = lastMap();
    const auto originalB = controller->project()->densityMap(b);
    const auto bDigest = sha(mapPath(b));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, std::nullopt));
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject({manifest()}), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller->activeDensityMapId());
    EXPECT_TRUE(controller->isDirty());
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller->isDirty());
    const auto oldRuntime = controller->project()->runtimeIdentity();
    const auto explicitDigest = sha(manifest());
    const auto explicitProject = decodeManifestV2(readFile(manifest()), manifestLimits);
    ASSERT_TRUE(explicitProject);
    EXPECT_EQ(explicitProject.value().activeDensityMapId, b);

    ASSERT_NO_FATAL_FAILURE(open(manifest()));
    EXPECT_NE(controller->project()->runtimeIdentity(), oldRuntime);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, a, {3, 2}, {{0, 0, 2}, {1, 0, 1}, {2, 1, 1}}, 1));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
    EXPECT_EQ(sha(cachePath()), cacheDigest);
    EXPECT_EQ(sha(mapPath(a)), aDigest);
    EXPECT_EQ(sha(mapPath(b)), bDigest);

    ASSERT_NO_FATAL_FAILURE(build(.5));
    const auto c = lastMap();
    const auto originalC = controller->project()->densityMap(c);
    const auto cDigest = sha(mapPath(c));
    ASSERT_EQ(controller->selectDensityMap(c).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->autosave(), OperationKind::Autosave));
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->catalogState);
    const auto recoveryId = controller->recoveryRecord()->sessionId;
    EXPECT_TRUE(controller->isDirty());
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_EQ(sha(manifest()), explicitDigest);

    restart();
    ASSERT_NO_FATAL_FAILURE(restore(recoveryId));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b, c}, c));
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(controller->project()->cell(), .5);
    EXPECT_TRUE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, c, {5, 3}, {{0, 0, 2}, {2, 0, 1}, {4, 2, 1}}, 1));
    const auto copy = area.filePath(QStringLiteral("копия/новый проект.pc2dproj"));
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProjectAs({copy}), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(sha(manifest()), explicitDigest);
    EXPECT_EQ(sha(cachePath()), cacheDigest);
    EXPECT_EQ(sha(mapPath(a)), aDigest);
    EXPECT_EQ(sha(mapPath(b)), bDigest);
    EXPECT_EQ(sha(mapPath(c)), cDigest);
    EXPECT_EQ(sha(pathString(originalA->path)), aDigest);
    EXPECT_EQ(sha(pathString(originalB->path)), bDigest);
    EXPECT_EQ(sha(pathString(originalC->path)), cDigest);
    ASSERT_NO_FATAL_FAILURE(expectProvenance(a, *originalA));
    ASSERT_NO_FATAL_FAILURE(expectProvenance(b, *originalB));
    ASSERT_NO_FATAL_FAILURE(expectProvenance(c, *originalC));

    ASSERT_NO_FATAL_FAILURE(open(copy));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b, c}, c));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, a, {3, 2}, {{0, 0, 2}, {1, 0, 1}, {2, 1, 1}}, 1));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, c, {5, 3}, {{0, 0, 2}, {2, 0, 1}, {4, 2, 1}}, 1));
}

TEST_F(DensityControllerPersistence, ExpensiveCatalogRemainsReadableAfterExplicitAndRecoveryPublication)
{
    constexpr double origin = 4503599627370496.;
    constexpr double end = 4503599627970496.;
    ASSERT_NO_FATAL_FAILURE(import("4503599627370496 0 0\n4503599627970496 0 0\n"));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject({manifest()}), OperationKind::Save));
    const auto explicitDigest = sha(manifest());
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto b = lastMap();
    ASSERT_NE(a, b);
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    const auto cacheDigest = sha(cachePath());
    const std::array mapDigests{sha(mapPath(a)), sha(mapPath(b))};

    const auto verify = [&] {
        ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
        EXPECT_EQ(sha(cachePath()), cacheDigest);
        const std::array ids{a, b};
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto id = ids[i];
            EXPECT_EQ(sha(mapPath(id)), mapDigests[i]);
            const auto &grid = controller->project()->densityMap(id)->grid;
            EXPECT_EQ(std::bit_cast<std::uint64_t>(grid.cell()), std::bit_cast<std::uint64_t>(1.));
            EXPECT_EQ(grid.width(), 600000u);
            EXPECT_EQ(grid.height(), 1u);
            const auto first = grid.cellIndex({origin, 0});
            const auto last = grid.cellIndex({end, 0});
            ASSERT_TRUE(std::holds_alternative<RasterCellIndex>(first));
            ASSERT_TRUE(std::holds_alternative<RasterCellIndex>(last));
            EXPECT_EQ(std::get<RasterCellIndex>(first).x, 0u);
            EXPECT_EQ(std::get<RasterCellIndex>(last).x, 599999u);
            auto opened = controller->openDensityMapReader(id, tileBudgets);
            ASSERT_TRUE(opened && opened.value().reader);
            auto &reader = *opened.value().reader;
            EXPECT_EQ(reader.storedTileCount(), 2u);
            for (const auto x : {0u, 256u, 599999u}) {
                const auto read = reader.read({x / density::tileSide, 0});
                const auto *tile = std::get_if<density::TileCounts>(&read);
                ASSERT_NE(tile, nullptr);
                std::vector<std::uint64_t> expected(tile->shape.width);
                if (x != 256) expected[x % density::tileSide] = 1;
                EXPECT_EQ(tile->counts, expected);
            }
        }
    };

    ASSERT_NO_FATAL_FAILURE(complete(controller->autosave(), OperationKind::Autosave));
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->catalogState);
    const auto recoveryId = controller->recoveryRecord()->sessionId;
    EXPECT_EQ(sha(manifest()), explicitDigest);
    restart();
    ASSERT_NO_FATAL_FAILURE(restore(recoveryId));
    EXPECT_TRUE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(verify());

    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject(), OperationKind::Save));
    const auto revisedDigest = sha(manifest());
    EXPECT_NE(revisedDigest, explicitDigest);
    ASSERT_NO_FATAL_FAILURE(open(manifest()));
    EXPECT_FALSE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(verify());

    const auto copy = area.filePath(QStringLiteral("копия/новый проект.pc2dproj"));
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProjectAs({copy}), OperationKind::Save));
    EXPECT_EQ(sha(manifest()), revisedDigest);
    restart();
    ASSERT_NO_FATAL_FAILURE(open(copy));
    EXPECT_FALSE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(verify());
}

TEST_F(DensityControllerPersistence, ExplicitCatalogBudgetPreservesStateAndChecksUnavailableMaps)
{
    ASSERT_NO_FATAL_FAILURE(import("4503599627370496 4503599627370506 0\n4503599627370499 4503599627370508 0\n"));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto b = lastMap();
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProject({manifest()}), OperationKind::Save));
    ASSERT_EQ(controller->setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->setCell(3).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto explicitBytes = readFile(manifest());
    const auto baseline = controller->savedProjectV2();
    const auto stamp = controller->project()->operationStamp();
    const auto boundA = controller->project()->densityMap(a);
    const auto boundB = controller->project()->densityMap(b);
    const auto cacheBinding = controller->project()->dataset()->location;
    const auto expectUnchanged = [&] {
        EXPECT_EQ(controller->savedProjectV2(), baseline);
        EXPECT_EQ(controller->project()->operationStamp(), stamp);
        EXPECT_EQ(controller->project()->densityMap(a), boundA);
        EXPECT_EQ(controller->project()->densityMap(b), boundB);
        EXPECT_EQ(controller->project()->dataset()->location, cacheBinding);
        EXPECT_EQ(controller->activeDensityMapId(), b);
        EXPECT_TRUE(controller->isDirty());
        EXPECT_TRUE(controller->canUndo());
        EXPECT_TRUE(controller->canRedo());
        EXPECT_EQ(readFile(manifest()), explicitBytes);
    };
    auto openLimits = applicationOpenV2Limits(manifestLimits, cacheLimits);
    openLimits.maxBoundaryComparisons = 9;
    constexpr auto mib = std::uint64_t{1} << 20;
    SaveV2Limits saveLimits{openLimits, 256 * mib, 64 * mib, 16};
    const auto copy = area.filePath(QStringLiteral("копия/новый проект.pc2dproj"));

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->openProject({.manifestPath = manifest(),
        .replacementConfirmed = true, .densityGridComparisonBudget = 9}), OperationKind::Open, OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure && controller->operation().failure->openError);
    EXPECT_EQ(controller->operation().failure->openError->code, ErrorCode::BudgetExceeded);
    EXPECT_EQ(controller->operation().failure->category, FailureCategory::ResourceUnavailable);
    expectUnchanged();
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->recheckDatasets(openLimits),
        OperationKind::RecheckCache, OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure && controller->operation().failure->openError);
    EXPECT_EQ(controller->operation().failure->openError->code, ErrorCode::BudgetExceeded);
    expectUnchanged();
    for (const auto saveAs : {false, true}) {
        const auto result = saveAs ? controller->saveProjectAs({copy, manifestLimits, saveLimits})
                                   : controller->saveProject({{}, manifestLimits, saveLimits});
        ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(result, OperationKind::Save, OperationStatus::Failed));
        ASSERT_TRUE(controller->operation().failure && controller->operation().failure->saveError);
        EXPECT_EQ(controller->operation().failure->saveError->code, SaveErrorCode::ResourceUnavailable);
        expectUnchanged();
        EXPECT_FALSE(QFileInfo::exists(copy));
    }

    ++openLimits.maxBoundaryComparisons;
    saveLimits.validation = openLimits;
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->recheckDatasets(openLimits), OperationKind::RecheckCache));
    EXPECT_EQ(controller->operation().catalogBoundaryComparisons, 10u);
    expectUnchanged();

    ASSERT_EQ(controller->saveProject({{}, manifestLimits, saveLimits}).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(waitUntilReady());
    ASSERT_EQ(controller->setCell(4).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(awaitCatalogOperation(OperationKind::Save));
    ASSERT_TRUE(controller->operation().saveV2Metrics && controller->savedProjectV2());
    EXPECT_EQ(controller->operation().saveV2Metrics->boundaryComparisons, 10u);
    EXPECT_EQ(controller->savedProjectV2()->snapshot.project.cell, 2.);
    EXPECT_EQ(controller->project()->cell(), 4.);
    EXPECT_TRUE(controller->isDirty());

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProjectAs({copy, manifestLimits, saveLimits}),
        OperationKind::Save));
    ASSERT_TRUE(controller->operation().saveV2Metrics);
    EXPECT_EQ(controller->operation().saveV2Metrics->boundaryComparisons, 10u);
    EXPECT_FALSE(controller->isDirty());
    const auto path = mapPath(b);
    ASSERT_TRUE(QFile::rename(path, path + QStringLiteral(".held")));
    const auto partialRequest = [&](std::uint64_t budget) {
        return OpenRequest{.manifestPath = copy, .replacementConfirmed = true, .densityGridComparisonBudget = budget};
    };
    const auto savedCopy = controller->savedProjectV2();
    const auto copyBytes = readFile(copy);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->openProject(partialRequest(9)),
        OperationKind::Open, OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure && controller->operation().failure->openError);
    EXPECT_EQ(controller->operation().failure->openError->code, ErrorCode::BudgetExceeded);
    EXPECT_EQ(controller->savedProjectV2(), savedCopy);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->openProject(partialRequest(10)), OperationKind::Open));
    EXPECT_EQ(controller->operation().catalogBoundaryComparisons, 10u);
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    EXPECT_EQ(controller->project()->cell(), 4.);
    ASSERT_NE(controller->densityAvailability(b), nullptr);
    EXPECT_EQ(controller->densityAvailability(b)->access, DatasetAccess::Missing);
    EXPECT_EQ(readFile(copy), copyBytes);
}

TEST_F(DensityControllerPersistence, RestoreCatalogBudgetAndCancellationPreserveClosedRecovery)
{
    ASSERT_NO_FATAL_FAILURE(import("4503599627370496 4503599627370506 0\n4503599627370499 4503599627370508 0\n"));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProject({manifest()}), OperationKind::Save));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto b = lastMap();
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->autosave(), OperationKind::Autosave));
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->catalogState);
    const auto recoveryId = controller->recoveryRecord()->sessionId;
    const auto recoveryPath = QDir(RecoveryTestAccess::root(*controller)).filePath(recoveryFileName(recoveryId));
    const auto bDigest = sha(mapPath(b));
    restart();
    const auto recoveryBytes = readFile(recoveryPath);
    const auto explicitBytes = readFile(manifest());

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->openProject({.manifestPath = manifest()}),
        OperationKind::Open));
    ASSERT_EQ(controller->selectDensityMap(a).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto baseline = controller->savedProjectV2();
    const auto stamp = controller->project()->operationStamp();
    const auto binding = controller->project()->dataset()->location;
    const auto map = controller->project()->densityMap(a);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->discoverRecovery(), OperationKind::DiscoverRecovery));
    const auto &candidates = controller->recoveryCandidates();
    const auto found = std::ranges::find(candidates, recoveryId, &RecoveryCandidate::sessionId);
    ASSERT_NE(found, candidates.end());
    ASSERT_EQ(found->session, RecoverySessionState::Closed);
    ASSERT_EQ(found->relation, RecoveryRelation::Modified);
    const auto candidate = *found;
    const auto request = [&](std::uint64_t budget) {
        return RecoveryRequest{.candidate = candidate, .replacementConfirmed = true, .densityGridComparisonBudget = budget};
    };
    const auto expectUnchanged = [&] {
        EXPECT_EQ(controller->project()->operationStamp(), stamp);
        EXPECT_EQ(controller->savedProjectV2(), baseline);
        EXPECT_EQ(controller->project()->dataset()->location, binding);
        EXPECT_EQ(controller->project()->densityMap(a), map);
        EXPECT_EQ(controller->activeDensityMapId(), a);
        EXPECT_TRUE(controller->isDirty());
        EXPECT_TRUE(controller->canUndo());
        EXPECT_TRUE(controller->canRedo());
        EXPECT_EQ(readFile(manifest()), explicitBytes);
        EXPECT_EQ(readFile(recoveryPath), recoveryBytes);
    };

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->restoreRecovery(request(9)),
        OperationKind::RestoreRecovery, OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure && controller->operation().failure->recoveryError);
    EXPECT_EQ(controller->operation().failure->recoveryError->code, ErrorCode::BudgetExceeded);
    EXPECT_EQ(controller->operation().failure->category, FailureCategory::ResourceUnavailable);
    expectUnchanged();

    ASSERT_EQ(controller->restoreRecovery(request(10)).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(waitUntilReady());
    EXPECT_EQ(readFile(recoveryPath), recoveryBytes);
    ASSERT_EQ(controller->cancelOperation().outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(awaitCatalogOperation(OperationKind::RestoreRecovery, OperationStatus::Cancelled));
    expectUnchanged();

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->restoreRecovery(request(10)), OperationKind::RestoreRecovery));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    EXPECT_EQ(controller->operation().catalogBoundaryComparisons, 10u);
    EXPECT_EQ(sha(mapPath(b)), bDigest);
    EXPECT_TRUE(controller->isDirty());
    EXPECT_FALSE(controller->canUndo());
    EXPECT_FALSE(controller->canRedo());
    EXPECT_EQ(readFile(manifest()), explicitBytes);
    ASSERT_TRUE(controller->recoveryRecord());
    EXPECT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
}

TEST_F(DensityControllerPersistence, FastCatalogOpensAndRestoresWithZeroComparisons)
{
    ASSERT_NO_FATAL_FAILURE(import(fourPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(2));
    const auto b = lastMap();
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProject({manifest()}), OperationKind::Save));
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->openProject({.manifestPath = manifest(),
        .replacementConfirmed = true, .densityGridComparisonBudget = 0}), OperationKind::Open));
    EXPECT_EQ(controller->operation().catalogBoundaryComparisons, 0u);
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->autosave(), OperationKind::Autosave));
    ASSERT_TRUE(controller->recoveryRecord());
    const auto recoveryId = controller->recoveryRecord()->sessionId;
    restart();
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->discoverRecovery(), OperationKind::DiscoverRecovery));
    const auto &candidates = controller->recoveryCandidates();
    const auto found = std::ranges::find(candidates, recoveryId, &RecoveryCandidate::sessionId);
    ASSERT_NE(found, candidates.end());
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->restoreRecovery({.candidate = *found,
        .densityGridComparisonBudget = 0}), OperationKind::RestoreRecovery));
    EXPECT_EQ(controller->operation().catalogBoundaryComparisons, 0u);
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
}

TEST_F(DensityControllerPersistence, BuildExhaustsCatalogComparisonsWithoutPublishingOrLeaking)
{
    ASSERT_NO_FATAL_FAILURE(import("4503599627370496 0 0\n4503599627970496 0 0\n"));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProject({manifest()}), OperationKind::Save));
    for (int i = 0; i < 5; ++i) ASSERT_NO_FATAL_FAILURE(build(1));
    const auto currentId = lastMap();
    ASSERT_EQ(controller->selectDensityMap(currentId).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->autosave(), OperationKind::Autosave));
    ASSERT_TRUE(controller->recoveryRecord());
    const auto recovery = controller->recoveryRecord();
    const auto recoveryPath = QDir(RecoveryTestAccess::root(*controller)).filePath(recoveryFileName(recovery->sessionId));
    const auto recoveryBytes = readFile(recoveryPath);
    const auto explicitBytes = readFile(manifest());
    const auto baseline = controller->savedProjectV2();
    const auto stamp = controller->project()->operationStamp();
    const auto pointBinding = controller->project()->dataset()->location;
    const auto firstMap = controller->project()->densityMap(a);
    const auto currentMap = controller->project()->densityMap(currentId);
    const QDir attemptsRoot(area.filePath(QStringLiteral("scratch")));
    const auto attempts = [&] { return attemptsRoot.entryList({QStringLiteral("density-*")}, QDir::Dirs); };
    const auto priorAttempts = attempts();
    ASSERT_FALSE(priorAttempts.isEmpty());

    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->startDensityBuild(),
        OperationKind::BuildDensity, OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure && controller->operation().failure->densityError);
    EXPECT_EQ(controller->operation().failure->category, FailureCategory::ResourceUnavailable);
    EXPECT_EQ(controller->operation().failure->densityError->resource, density::BuildResource::BoundaryComparisons);
    EXPECT_FALSE(controller->operation().cleanupWarning);
    EXPECT_EQ(attempts(), priorAttempts);
    EXPECT_EQ(controller->densityMaps().size(), 6u);
    EXPECT_EQ(controller->project()->operationStamp(), stamp);
    EXPECT_EQ(controller->project()->dataset()->location, pointBinding);
    EXPECT_EQ(controller->project()->densityMap(a), firstMap);
    EXPECT_EQ(controller->project()->densityMap(currentId), currentMap);
    EXPECT_EQ(controller->activeDensityMapId(), currentId);
    EXPECT_EQ(controller->savedProjectV2(), baseline);
    EXPECT_EQ(controller->recoveryRecord(), recovery);
    EXPECT_TRUE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    EXPECT_TRUE(controller->canRedo());
    EXPECT_EQ(readFile(manifest()), explicitBytes);
    EXPECT_EQ(readFile(recoveryPath), recoveryBytes);

    ASSERT_NO_FATAL_FAILURE(build(2));
    EXPECT_EQ(controller->densityMaps().size(), 7u);
    EXPECT_EQ(controller->activeDensityMapId(), currentId);
    ASSERT_NO_FATAL_FAILURE(completeCatalogOperation(controller->saveProject(), OperationKind::Save));
    ASSERT_TRUE(controller->operation().saveV2Metrics);
    EXPECT_EQ(controller->operation().saveV2Metrics->boundaryComparisons, 3600000u);
}

TEST_F(DensityControllerPersistence, LegacySaveAndMixedVersionRecoveryUpgradeInPlace)
{
    ASSERT_NO_FATAL_FAILURE(import(sixPoints));
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject({manifest()}), OperationKind::Save));
    const auto explicitBytes = readFile(manifest());
    const auto explicitV1 = decodeManifest(explicitBytes, manifestLimits);
    ASSERT_TRUE(explicitV1);
    const auto cache = cachePath();
    const auto cacheDigest = sha(cache);
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto b = lastMap();
    ASSERT_NE(a, b);
    EXPECT_EQ(sha(mapPath(a)), sha(mapPath(b)));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, std::nullopt));
    ASSERT_NO_FATAL_FAILURE(complete(controller->autosave(), OperationKind::Autosave));
    const auto record = controller->recoveryRecord();
    ASSERT_TRUE(record && record->catalogState && record->catalogState->baseline);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(record->catalogState->snapshot));
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(record->catalogState->baseline->snapshot));
    EXPECT_EQ(record->catalogState->baseline->manifestDigest, sha(manifest()));
    const auto recoveryId = record->sessionId;
    EXPECT_EQ(readFile(manifest()), explicitBytes);

    restart();
    ASSERT_NO_FATAL_FAILURE(restore(recoveryId));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, std::nullopt));
    EXPECT_TRUE(controller->isDirty());
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject(), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());
    ASSERT_TRUE(controller->operation().saveV2Metrics);
    EXPECT_EQ(controller->operation().saveV2Metrics->pointCache.copies, 0u);
    EXPECT_EQ(controller->operation().saveV2Metrics->density.copies, 2u);
    const auto explicitV2 = decodeManifestV2(readFile(manifest()), manifestLimits);
    ASSERT_TRUE(explicitV2);
    EXPECT_EQ(explicitV2.value().project.storageId, explicitV1.value().storageId);
    EXPECT_EQ(cachePath(), cache);
    EXPECT_EQ(sha(cachePath()), cacheDigest);

    ASSERT_NO_FATAL_FAILURE(open(manifest()));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, std::nullopt));
    ASSERT_EQ(controller->selectDensityMap(a).outcome, CommandOutcome::Applied);
    const auto cell = std::nextafter(.1, 1.);
    ASSERT_EQ(controller->setCell(cell).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject(), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());
    ASSERT_TRUE(controller->operation().saveV2Metrics);
    EXPECT_EQ(controller->operation().saveV2Metrics->density.copies, 0u);
    EXPECT_EQ(controller->operation().saveV2Metrics->density.verifyReadBytes, 0u);
    EXPECT_EQ(controller->operation().saveV2Metrics->density.decodedKeys, 0u);
    ASSERT_NO_FATAL_FAILURE(open(manifest()));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, a));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()), std::bit_cast<std::uint64_t>(cell));
    for (const auto id : {a, b})
        ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, id, {257, 257},
            {{0, 0, 2}, {255, 0, 1}, {256, 0, 1}, {256, 1, 1}, {0, 256, 1}}, 3));
}

TEST_F(DensityControllerPersistence, RelocatedPartialCatalogRechecksAndKeepsAvailabilityIndependent)
{
    ASSERT_NO_FATAL_FAILURE(import(fourPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(2));
    const auto b = lastMap();
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject({manifest()}), OperationKind::Save));
    const auto oldRoot = QFileInfo(manifest()).absolutePath();
    const auto movedRoot = area.filePath(QStringLiteral("перенесённый каталог"));
    const auto movedManifest = QDir(movedRoot).filePath(QFileInfo(manifest()).fileName());
    const auto relativeCache = QDir(oldRoot).relativeFilePath(cachePath());
    const auto relativeB = QDir(oldRoot).relativeFilePath(mapPath(b));
    restart();
    ASSERT_TRUE(QDir().rename(oldRoot, movedRoot));
    const auto movedCache = QDir(movedRoot).filePath(relativeCache);
    const auto movedB = QDir(movedRoot).filePath(relativeB);
    const auto heldCache = movedCache + QStringLiteral(".original");
    const auto heldB = movedB + QStringLiteral(".original");
    ASSERT_TRUE(QFile::rename(movedCache, heldCache));
    ASSERT_TRUE(QFile::rename(movedB, heldB));

    ASSERT_NO_FATAL_FAILURE(open(movedManifest));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    ASSERT_NE(controller->pointCacheAvailability(), nullptr);
    ASSERT_NE(controller->densityAvailability(a), nullptr);
    ASSERT_NE(controller->densityAvailability(b), nullptr);
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::Missing);
    EXPECT_EQ(controller->densityAvailability(a)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->densityAvailability(b)->access, CacheAccess::Missing);
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, a, {3, 2}, {{0, 0, 2}, {1, 0, 1}, {2, 1, 1}}, 1));
    EXPECT_EQ(controller->startDensityBuild().outcome, CommandOutcome::Rejected);
    ASSERT_EQ(controller->selectDensityMap(a).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->redo().outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject(), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());

    ASSERT_TRUE(QFile::rename(heldCache, movedCache));
    ASSERT_TRUE(QFile::rename(heldB, movedB));
    const auto revision = controller->project()->operationStamp();
    const auto working = controller->project()->workingInputStamp();
    ASSERT_NO_FATAL_FAILURE(complete(controller->recheckPointCache(), OperationKind::RecheckCache));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->pointCacheAvailability()->reads.pointPages, 0u);
    EXPECT_EQ(controller->densityAvailability(b)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->densityAvailability(b)->reads.payloadBytes, 0u);
    EXPECT_EQ(controller->project()->operationStamp(), revision);
    EXPECT_EQ(controller->project()->workingInputStamp(), working);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
}

TEST_F(DensityControllerPersistence, GuardedReadRejectsReplacementAndDistinguishesDamageFromAbsentTile)
{
    ASSERT_NO_FATAL_FAILURE(import(sixPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_EQ(controller->selectDensityMap(a).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProject({manifest()}), OperationKind::Save));
    ASSERT_NO_FATAL_FAILURE(open(manifest()));
    const auto path = mapPath(a);
    const auto bytes = readFile(path);
    const auto original = path + QStringLiteral(".original");
    auto makeReplacement = [&] {
        auto opened = density::TileReader::open(original, tileBudgets);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<density::TileReader>>(opened));
        auto &reader = std::get<std::unique_ptr<density::TileReader>>(opened);
        auto started = density::TileWriter::create(path, {257, 257}, tileBudgets);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<density::TileWriter>>(started));
        auto &writer = std::get<std::unique_ptr<density::TileWriter>>(started);
        for (const auto key : {density::TileKey{0, 0}, density::TileKey{1, 0}, density::TileKey{0, 1}}) {
            auto result = reader->read(key);
            ASSERT_TRUE(std::holds_alternative<density::TileCounts>(result));
            auto counts = std::get<density::TileCounts>(std::move(result)).counts;
            if (key == density::TileKey{1, 0}) {
                counts[0] = 0;
                counts[1] = 2;
            }
            ASSERT_FALSE(writer->append(key, counts));
        }
        auto published = writer->finish();
        ASSERT_TRUE(std::holds_alternative<cache::PublishedFile>(published));
        EXPECT_EQ(std::get<cache::PublishedFile>(published).releaseToOwner(), path);
    };
    ASSERT_TRUE(QFile::rename(path, original));
    ASSERT_NO_FATAL_FAILURE(makeReplacement());
    ASSERT_EQ(QFileInfo(path).size(), bytes.size());
    ASSERT_NE(sha(path), sha(original));
    {
        auto direct = density::TileReader::open(path, tileBudgets);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<density::TileReader>>(direct));
        ASSERT_TRUE(std::holds_alternative<density::TileCounts>(
            std::get<std::unique_ptr<density::TileReader>>(direct)->read({1, 0})));
    }
    auto rejected = controller->openDensityMapReader(a, tileBudgets);
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected.value().availability.access, CacheAccess::Corrupt);
    EXPECT_FALSE(rejected.value().reader);
    ASSERT_TRUE(QFile::remove(path));

    QByteArray damaged = bytes;
    ASSERT_GT(damaged.size(), 80);
    damaged[80] = 0;  // Damage the first zlib header, leaving the index fingerprint intact.
    ASSERT_TRUE(writeNew(path, damaged));
    ASSERT_NO_FATAL_FAILURE(complete(controller->recheckPointCache(), OperationKind::RecheckCache));
    EXPECT_EQ(controller->densityAvailability(a)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->densityAvailability(a)->reads.payloadBytes, 0u);
    {
        auto guarded = controller->openDensityMapReader(a, tileBudgets);
        ASSERT_TRUE(guarded && guarded.value().reader);
        auto &reader = guarded.value().reader;
        const auto invalid = reader->read({0, 0});
        ASSERT_TRUE(std::holds_alternative<density::Error>(invalid));
        EXPECT_EQ(std::get<density::Error>(invalid).code, density::ErrorCode::Corrupt);
        const auto before = reader->metrics().payloadBytes;
        const auto absent = reader->read({1, 1});
        ASSERT_TRUE(std::holds_alternative<density::TileCounts>(absent));
        EXPECT_EQ(std::get<density::TileCounts>(absent).counts, (std::vector<std::uint64_t>{0}));
        EXPECT_EQ(reader->metrics().payloadBytes, before);
    }
    ASSERT_TRUE(QFile::remove(path));
    ASSERT_TRUE(QFile::rename(original, path));
    ASSERT_NO_FATAL_FAILURE(complete(controller->recheckPointCache(), OperationKind::RecheckCache));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, a, {257, 257},
        {{0, 0, 2}, {255, 0, 1}, {256, 0, 1}, {256, 1, 1}, {0, 256, 1}}, 3));
}

TEST_F(DensityControllerPersistence, LoopbackUncRoundTripCopiesAndReadsCatalog)
{
    const auto localRoot = QFileInfo(area.path()).canonicalFilePath();
    if (localRoot.size() < 3 || localRoot.at(1) != u':' || localRoot.at(2) != u'/')
        GTEST_SKIP() << "The fixture root has no local drive path";
    const auto remote = QStringLiteral("//localhost/%1$%2").arg(localRoot.at(0)).arg(localRoot.mid(2));
    if (!QFileInfo(remote).isDir())
        GTEST_SKIP() << "The current token cannot use the loopback drive share";
    ASSERT_NO_FATAL_FAILURE(import(fourPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(2));
    const auto b = lastMap();
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    const auto uncManifest = QDir(remote).filePath(QStringLiteral("копия/деталь.pc2dproj"));
    ASSERT_NO_FATAL_FAILURE(complete(controller->saveProjectAs({uncManifest}), OperationKind::Save));
    ASSERT_NO_FATAL_FAILURE(open(uncManifest));
    ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
    ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
}

TEST_F(DensityControllerPersistence, CrossVolumeRoundTripPreservesAllPhysicalContent)
{
    const auto secondVolume = qEnvironmentVariable("CADCONTOUR_DENSITY_TEST_SECOND_VOLUME");
    if (secondVolume.isEmpty())
        GTEST_SKIP() << "Set CADCONTOUR_DENSITY_TEST_SECOND_VOLUME to a disposable root on another volume";
    QTemporaryDir other(QDir(secondVolume).filePath(QStringLiteral("density-flow-XXXXXX")));
    ASSERT_TRUE(other.isValid());
    ASSERT_NE(QStorageInfo(area.path()).device(), QStorageInfo(other.path()).device());
    ASSERT_NO_FATAL_FAILURE(import(fourPoints));
    ASSERT_NO_FATAL_FAILURE(build(1));
    const auto a = lastMap();
    ASSERT_NO_FATAL_FAILURE(build(2));
    const auto b = lastMap();
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    const auto cacheDigest = sha(cachePath());
    const auto aDigest = sha(mapPath(a));
    const auto bDigest = sha(mapPath(b));
    for (const auto &path : {other.filePath(QStringLiteral("деталь.pc2dproj")), manifest()}) {
        ASSERT_NO_FATAL_FAILURE(complete(controller->saveProjectAs({path}), OperationKind::Save));
        ASSERT_TRUE(controller->operation().saveV2Metrics);
        EXPECT_EQ(controller->operation().saveV2Metrics->pointCache.copies, 1u);
        EXPECT_EQ(controller->operation().saveV2Metrics->density.copies, 2u);
        ASSERT_NO_FATAL_FAILURE(open(path));
        ASSERT_NO_FATAL_FAILURE(expectCatalog({a, b}, b));
        EXPECT_EQ(sha(cachePath()), cacheDigest);
        EXPECT_EQ(sha(mapPath(a)), aDigest);
        EXPECT_EQ(sha(mapPath(b)), bDigest);
        ASSERT_NO_FATAL_FAILURE(expectCounts(*controller, b, {2, 1}, {{0, 0, 3}, {1, 0, 1}}, 1));
    }
}

} // namespace

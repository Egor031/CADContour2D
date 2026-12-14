#include "application/density_build_operation.h"
#include "cache/cache_reader.h"
#include "cache/point_cache_format.h"
#include "operation_test_support.h"
#include "project_test_access.h"
#include "recovery_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <array>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using namespace cadcontour::test;

constexpr cache::ResourceLimits importLimits{8ULL << 20, 64ULL << 20, 8};
constexpr TileBudgets readBudgets{8ULL << 20, 8ULL << 20, 64ULL << 20};

struct Barrier {
    Event reached;
    Event proceed;
};

struct BlockThreadExit {
    explicit BlockThreadExit(std::shared_ptr<Barrier> state) : barrier(std::move(state)) {}
    std::shared_ptr<Barrier> barrier;
    ~BlockThreadExit() noexcept
    {
        barrier->reached.set();
        try { barrier->proceed.wait(); }
        catch (...) { ADD_FAILURE() << "native exit barrier deadline"; }
    }
};

bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        && file.write(contents) == contents.size() && file.flush();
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

QString mapPath(const DensityMapEntry &entry)
{
    return QString::fromStdWString(entry.description->path.native());
}

void expectFixtureCounts(const QString &path, TileDimensions dimensions = {3, 2},
                         const std::vector<std::uint64_t> &expected = {2, 1, 0, 0, 0, 1})
{
    auto opened = TileReader::open(path, readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    EXPECT_EQ((*reader)->dimensions(), dimensions);
    EXPECT_EQ((*reader)->storedTileCount(), 1u);
    auto read = (*reader)->read({0, 0});
    const auto *tile = std::get_if<TileCounts>(&read);
    ASSERT_NE(tile, nullptr);
    EXPECT_EQ(tile->shape, dimensions);
    EXPECT_EQ(tile->counts, expected);
}

void expectRejected(const CommandResult &result, CommandError category,
                    std::optional<ErrorDetail> detail = {})
{
    EXPECT_EQ(result.outcome, CommandOutcome::Rejected);
    ASSERT_TRUE(result.failure);
    EXPECT_EQ(result.failure->category, category);
    if (detail) EXPECT_EQ(result.failure->detail, detail);
}

class DensityControllerLifecycle : public testing::Test {
protected:
    QTemporaryDir area;
    QString root = area.filePath(QStringLiteral("storage"));
    QString source = area.filePath(QStringLiteral("input.xyz"));
    QString manifest = area.filePath(QStringLiteral("saved/project.pc2dproj"));
    ProjectController controller{root};
    QByteArray cacheHash;
    std::shared_ptr<const DensityMapDescription> firstDescription;
    QString firstMap;
    QByteArray firstMapHash;

    void SetUp() override
    {
        ASSERT_TRUE(area.isValid());
        ASSERT_TRUE(writeFile(source, "0 0 0\n0 0 0\n1 0 0\n2.5 1.5 0\n"));
    }

    OperationRunner &runner() { return OperationTestAccess::runner(controller); }

    QString cachePath() const
    { return QString::fromStdWString(controller.project()->dataset()->cachePath().wstring()); }

    QStringList attempts() const
    {
        return QDir(root).entryList({QStringLiteral("density-*")},
                                    QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
    }

    void importInitial()
    {
        ASSERT_EQ(controller.importAscXyz({source, importLimits}).outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(controller));
        ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
        ASSERT_NE(controller.project(), nullptr);
        RecoveryTestAccess::timers(controller);
        cacheHash = digest(cachePath());
        ASSERT_EQ(cacheHash.size(), 32);
    }

    void buildFirst()
    {
        ASSERT_NO_FATAL_FAILURE(importInitial());
        ASSERT_NO_FATAL_FAILURE(accept());
        const auto &entry = controller.densityMaps().front();
        firstDescription = entry.description;
        firstMap = mapPath(entry);
        ASSERT_FALSE(firstDescription->id.isNull());
        firstMapHash = digest(firstMap);
        ASSERT_EQ(firstMapHash.size(), 32);
        expectFixtureCounts(firstMap);
    }

    void buildPair()
    {
        ASSERT_NO_FATAL_FAILURE(buildFirst());
        EXPECT_FALSE(controller.activeDensityMap());
        ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(accept());
        EXPECT_FALSE(controller.activeDensityMap());
        ASSERT_NO_FATAL_FAILURE(expectFixtureCounts(mapPath(controller.densityMaps().back()), {2, 1}, {3, 1}));
    }

    void accept()
    {
        const auto count = controller.densityMaps().size();
        ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(controller));
        EXPECT_EQ(controller.operation().kind, OperationKind::BuildDensity);
        EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
        EXPECT_FALSE(runner().busy());
        ASSERT_EQ(controller.densityMaps().size(), count + 1);
        const auto &entry = controller.densityMaps().back();
        ASSERT_TRUE(entry.description);
        EXPECT_NE(mapPath(entry), firstMap);
        if (firstDescription) EXPECT_NE(entry.description->id, firstDescription->id);
    }

    void preserved() const
    {
        EXPECT_EQ(digest(cachePath()), cacheHash);
        ASSERT_EQ(controller.densityMaps().size(), 1u);
        const auto &entry = controller.densityMaps().front();
        ASSERT_EQ(entry.description, firstDescription);
        EXPECT_EQ(mapPath(entry), firstMap);
        EXPECT_EQ(digest(firstMap), firstMapHash);
        EXPECT_EQ(attempts(), QStringList{QFileInfo(firstMap).dir().dirName()});
        expectFixtureCounts(firstMap);
    }

    void beginReady(std::optional<DensityReadyProduct> &product)
    {
        ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
        const auto context = OperationRunnerTestAccess::context(runner());
        ASSERT_TRUE(context);
        ASSERT_TRUE(waitContext(context, false));
        std::lock_guard lock(context->mutex);
        ASSERT_EQ(context->outcome.status, WorkerStatus::Succeeded);
        ASSERT_EQ(context->decision, PublicationDecision::Pending);
        ASSERT_TRUE(context->outcome.density);
        product = context->outcome.density;
    }

    void discarded(const DensityReadyProduct &product, OperationStatus status)
    {
        ASSERT_TRUE(finish(controller));
        EXPECT_FALSE(runner().busy());
        EXPECT_EQ(controller.operation().status, status);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
        EXPECT_FALSE(QFileInfo::exists(product.path));
        EXPECT_FALSE(QFileInfo::exists(product.directory));
    }
};

TEST_F(DensityControllerLifecycle, AdmissionRejectsNoProjectWrongThreadAndUnavailableCache)
{
    expectRejected(controller.startDensityBuild(), CommandError::NoProject);
    EXPECT_EQ(controller.operation().id, 0u);
    ASSERT_NO_FATAL_FAILURE(importInitial());
    const auto importId = controller.operation().id;
    auto wrongThread = CommandResult::noChange();
    std::thread wrong([&] { wrongThread = controller.startDensityBuild(); });
    wrong.join();
    expectRejected(wrongThread, CommandError::UnsafeState, ErrorDetail::WrongThread);
    EXPECT_EQ(controller.operation().id, importId);

    expectRejected(controller.openProject({manifest}), CommandError::UnsafeState,
                   ErrorDetail::ReplacementNotConfirmed);
    ASSERT_EQ(controller.saveProject({manifest}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(controller);
    ASSERT_TRUE(QFile::rename(cachePath(), cachePath() + QStringLiteral(".hidden")));
    OpenRequest open{manifest};
    open.replacementConfirmed = true;
    ASSERT_EQ(controller.openProject(open).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    ASSERT_TRUE(controller.pointCacheAvailability());
    EXPECT_EQ(controller.pointCacheAvailability()->access, persistence::CacheAccess::Missing);
    const auto openId = controller.operation().id;
    expectRejected(controller.startDensityBuild(), CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    EXPECT_EQ(controller.operation().id, openId);
    EXPECT_TRUE(controller.densityMaps().empty());
    EXPECT_TRUE(attempts().isEmpty());
}

TEST_F(DensityControllerLifecycle, UserBuildPreemptsPendingAutosaveAndRetriesAfterJoin)
{
    ASSERT_NO_FATAL_FAILURE(importInitial());
    ASSERT_EQ(controller.autosave().outcome, CommandOutcome::Applied);
    const auto context = OperationRunnerTestAccess::context(runner());
    ASSERT_TRUE(context);
    ASSERT_TRUE(waitContext(context, false));
    const auto autoId = controller.operation().id;
    expectRejected(controller.startDensityBuild(), CommandError::Busy);
    EXPECT_EQ(controller.operation().id, autoId);
    EXPECT_EQ(controller.operation().kind, OperationKind::Autosave);
    EXPECT_TRUE(controller.operation().cancellationRequested);
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().id, autoId);
    EXPECT_EQ(controller.operation().status, OperationStatus::Cancelled);
    EXPECT_FALSE(controller.recoveryRecord());
    EXPECT_TRUE(attempts().isEmpty());
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, ResourceAndSourceSharingFailuresPreservePriorMapAndHistory)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    const auto revision = controller.project()->inputRevision();
    auto limits = applicationDensityBuildLimits();
    limits.memoryBytes = 1;
    ASSERT_EQ(controller.startDensityBuild(limits).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Failed);
    ASSERT_TRUE(controller.operation().failure);
    const auto &budget = *controller.operation().failure;
    EXPECT_EQ(budget.category, FailureCategory::ResourceUnavailable);
    EXPECT_EQ(budget.reason, FailureReason::DensityBuildFailed);
    ASSERT_TRUE(budget.densityError);
    EXPECT_EQ(budget.densityError->code, BuildErrorCode::BudgetExceeded);
    EXPECT_EQ(budget.densityError->phase, BuildPhase::Prepare);
    EXPECT_EQ(budget.densityError->resource, BuildResource::Memory);
    preserved();

    {
        const auto path = QDir::toNativeSeparators(cachePath()).toStdWString();
        const auto handle = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([&] { CloseHandle(handle); });
        ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(controller));
        EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
        ASSERT_TRUE(controller.operation().failure);
        const auto &sharing = *controller.operation().failure;
        EXPECT_EQ(sharing.phase, OperationPhase::Preparing);
        EXPECT_EQ(sharing.systemCode, ERROR_SHARING_VIOLATION);
        ASSERT_TRUE(sharing.densityPathError);
        EXPECT_EQ(sharing.densityPathError->code, persistence::ErrorCode::FileIO);
    }
    preserved();
    EXPECT_EQ(controller.project()->inputRevision(), revision);
    EXPECT_EQ(controller.project()->cell(), 1);
    EXPECT_TRUE(controller.canRedo());
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
    EXPECT_TRUE(controller.canRedo());
}

TEST_F(DensityControllerLifecycle, ReaderScanErrorKeepsStructuredCauseAndAllowsExactRetry)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    const auto path = cachePath();
    constexpr auto offset = static_cast<qint64>(cache::format::headerSize) + 80;
    const auto changeByte = [&](std::optional<char> replacement = {}) -> std::optional<char> {
        QFile file(path);
        if (!file.open(QIODevice::ReadWrite) || !file.seek(offset)) return {};
        const auto previous = file.read(1);
        if (previous.size() != 1 || !file.seek(offset)) return {};
        const char original = previous.at(0);
        const char value = replacement.value_or(static_cast<char>(original ^ 1));
        if (file.write(&value, 1) != 1 || !file.flush()) return {};
        return original;
    };
    const auto original = changeByte();
    ASSERT_TRUE(original);
    const auto corrupted = digest(path);
    EXPECT_NE(corrupted, cacheHash);
    ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    ASSERT_TRUE(controller.operation().failure);
    const auto &failure = *controller.operation().failure;
    EXPECT_EQ(failure.reason, FailureReason::DensityBuildFailed);
    EXPECT_EQ(failure.phase, OperationPhase::DensityScan);
    ASSERT_TRUE(failure.densityError);
    EXPECT_EQ(failure.densityError->code, BuildErrorCode::CacheIo);
    EXPECT_EQ(failure.densityError->phase, BuildPhase::Scan);
    ASSERT_TRUE(failure.densityError->cacheError);
    EXPECT_EQ(failure.densityError->cacheError->code, cache::ErrorCode::CorruptCache);
    EXPECT_EQ(failure.densityError->cacheError->phase, cache::Phase::Codec);
    EXPECT_EQ(failure.densityError->cacheError->operation, cache::Operation::Decode);
    EXPECT_TRUE(failure.densityError->cacheError->detail.contains(QStringLiteral("SHA-256 mismatch")));
    EXPECT_EQ(digest(path), corrupted);
    ASSERT_TRUE(changeByte(original));
    preserved();
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, InternallyValidForeignCacheAndBuildProfileCannotPassOwnerGate)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    ProjectController other{area.filePath(QStringLiteral("other"))};
    ASSERT_EQ(other.importAscXyz({source, importLimits}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(other));
    ASSERT_EQ(other.operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(other);
    ASSERT_NE(other.project(), nullptr);
    const auto &otherCache = *other.project()->dataset();
    EXPECT_NE(otherCache.cacheId, controller.project()->dataset()->cacheId);
    EXPECT_EQ(otherCache.pointCount, controller.project()->dataset()->pointCount);
    const auto work = [&](const ImportedDataset &dataset, BuildLimits limits) {
        const auto path = QString::fromStdWString(dataset.cachePath().wstring());
        auto opened = cache::CacheReader::open(path, importLimits);
        if (!opened) {
            ADD_FAILURE() << "test setup could not open the fixture cache";
            return OperationWork{};
        }
        return densityBuildWork(dataset.location, opened.value()->metadata(), {}, root, limits);
    };
    auto otherLimits = applicationDensityBuildLimits();
    otherLimits.chunkRecords /= 2;
    const std::array<OperationWork, 2> substitutions{
        work(otherCache, applicationDensityBuildLimits()),
        work(*controller.project()->dataset(), otherLimits),
    };
    for (const auto &substitute : substitutions) {
        ASSERT_TRUE(substitute);
        const auto clear = qScopeGuard([&] { OperationTestAccess::densityWork(controller, {}); });
        OperationTestAccess::densityWork(controller, [substitute](auto &outcome, const auto &snapshot, const auto &control) {
            outcome = substitute(snapshot, control);
            EXPECT_EQ(outcome.status, WorkerStatus::Succeeded);
        });
        std::optional<DensityReadyProduct> ready;
        ASSERT_NO_FATAL_FAILURE(beginReady(ready));
        ASSERT_TRUE(ready); // the runner has already accepted the transport
        ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Failed));
        ASSERT_TRUE(controller.operation().failure);
        EXPECT_EQ(controller.operation().failure->phase, OperationPhase::Finalizing);
        preserved();
    }
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, RunnerRejectsMixedProductAndControllerRejectsFalliblePreparation)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    const auto revision = controller.project()->inputRevision();
    OperationTestAccess::densityWork(controller, [](auto &outcome, const auto &, const auto &) {
        ASSERT_TRUE(outcome.density);
        outcome.product = std::make_unique<VerificationProduct>();
    });
    ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    OperationTestAccess::densityWork(controller, {});
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    ASSERT_TRUE(controller.operation().failure);
    EXPECT_EQ(controller.operation().failure->reason, FailureReason::InvalidProduct);
    preserved();

    OperationTestAccess::densityPreparation(controller, [](const auto &) { throw std::bad_alloc(); });
    ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    OperationTestAccess::densityPreparation(controller, {});
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    ASSERT_TRUE(controller.operation().failure);
    EXPECT_EQ(controller.operation().failure->reason, FailureReason::OutOfMemory);
    EXPECT_EQ(controller.operation().failure->phase, OperationPhase::Finalizing);
    EXPECT_EQ(controller.project()->inputRevision(), revision);
    EXPECT_TRUE(controller.canRedo());
    preserved();
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, RunnerRejectsMismatchedFingerprintAndDiscardsFiles)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    OperationTestAccess::densityWork(controller, [](auto &outcome, const auto &, const auto &) {
        ASSERT_TRUE(outcome.density);
        outcome.density->ready.fingerprint.envelopeSha256.front() ^= std::byte{1};
    });
    ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    OperationTestAccess::densityWork(controller, {});
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    ASSERT_TRUE(controller.operation().failure);
    EXPECT_EQ(controller.operation().failure->reason, FailureReason::InvalidProduct);
    preserved();
    ASSERT_NO_FATAL_FAILURE(accept());
}

TEST_F(DensityControllerLifecycle, DirectoryCleanupDiagnosticsPreserveGateFailureCancelledAndDiscarded)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    const auto stamp = controller.project()->operationStamp();
    int observations = 0;
    QObject observer;
    QObject::connect(&controller, &ProjectController::stateChanged, &observer,
                     [&] { ++observations; });
    for (const auto status : {OperationStatus::Failed, OperationStatus::Cancelled, OperationStatus::Discarded}) {
        SCOPED_TRACE(static_cast<int>(status));
        std::optional<DensityReadyProduct> ready;
        ASSERT_NO_FATAL_FAILURE(beginReady(ready));
        ASSERT_TRUE(ready);
        const auto sentinel = QDir(ready->directory).filePath(QStringLiteral("foreign.keep"));
        ASSERT_TRUE(writeFile(sentinel, "foreign"));
        const auto clear = qScopeGuard([&] { OperationTestAccess::densityPreparation(controller, {}); });
        if (status == OperationStatus::Failed) {
            OperationTestAccess::densityPreparation(controller, [](const auto &) { throw std::bad_alloc(); });
        } else if (status == OperationStatus::Cancelled) {
            EXPECT_EQ(controller.cancelOperation().outcome, CommandOutcome::Applied);
        } else {
            RecoveryTestAccess::epoch(controller);
        }
        ASSERT_TRUE(finish(controller));
        EXPECT_FALSE(runner().busy());
        EXPECT_EQ(controller.operation().status, status);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
        EXPECT_EQ(observations, 0);
        EXPECT_EQ(controller.project()->operationStamp(), stamp);
        EXPECT_EQ(controller.project()->cell(), 1);
        EXPECT_FALSE(controller.canUndo());
        EXPECT_TRUE(controller.canRedo());
        if (status == OperationStatus::Failed) {
            ASSERT_TRUE(controller.operation().failure);
            EXPECT_EQ(controller.operation().failure->reason, FailureReason::OutOfMemory);
            EXPECT_EQ(controller.operation().failure->phase, OperationPhase::Finalizing);
        } else {
            EXPECT_FALSE(controller.operation().failure);
        }
        EXPECT_TRUE(controller.operation().cleanupWarning);
        ASSERT_TRUE(controller.operation().cleanupFailure);
        EXPECT_EQ(controller.operation().cleanupFailure->phase, OperationPhase::Cleanup);
        ASSERT_TRUE(controller.operation().cleanupFailure->densityDirectoryCleanupError);
        const auto &cleanup = *controller.operation().cleanupFailure->densityDirectoryCleanupError;
        EXPECT_EQ(cleanup.path, ready->directory);
        EXPECT_EQ(cleanup.error.code, cache::ErrorCode::CleanupFailed);
        EXPECT_EQ(cleanup.error.deviceCode, static_cast<int>(ERROR_DIR_NOT_EMPTY));
        EXPECT_FALSE(QFileInfo::exists(ready->path));
        {
            QFile file(sentinel);
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            EXPECT_EQ(file.readAll(), "foreign");
        }
        ASSERT_TRUE(QFile::remove(sentinel));
        ASSERT_TRUE(QDir().rmdir(ready->directory));
        preserved();
    }
    ASSERT_NO_FATAL_FAILURE(accept());
    EXPECT_EQ(observations, 1);
    EXPECT_EQ(controller.project()->operationStamp(), stamp);
    EXPECT_TRUE(controller.canRedo());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, ScanCancellationReportsPhaseAndAllowsExactRetry)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    auto barrier = std::make_shared<Barrier>();
    const auto unblock = qScopeGuard([&] { barrier->proceed.set(); });
    OperationRunnerTestAccess::afterProgress(runner(), [barrier](const OperationProgress &progress) {
        if (progress.phase != OperationPhase::DensityScan || progress.completed != 0) return;
        barrier->reached.set();
        barrier->proceed.wait();
    });
    ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
    barrier->reached.wait();
    OperationTestAccess::poll(controller);
    EXPECT_EQ(controller.operation().progress.phase, OperationPhase::DensityScan);
    EXPECT_EQ(controller.cancelOperation().outcome, CommandOutcome::Applied);
    barrier->proceed.set();
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().status, OperationStatus::Cancelled);
    EXPECT_EQ(controller.operation().workerStatus, WorkerStatus::Cancelled);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    EXPECT_FALSE(controller.operation().cleanupWarning);
    preserved();
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, InputAbaAndContextChangesRevokeAlreadyReadyResult)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    for (const bool undoFirst : {false, true}) {
        SCOPED_TRACE(undoFirst);
        if (undoFirst) ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
        const auto revision = controller.project()->inputRevision();
        const auto cell = controller.project()->cell();
        std::optional<DensityReadyProduct> ready;
        ASSERT_NO_FATAL_FAILURE(beginReady(ready));
        ASSERT_TRUE(ready);
        if (undoFirst) {
            ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
            ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
        } else {
            ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
            ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        }
        EXPECT_EQ(controller.project()->cell(), cell);
        EXPECT_GT(controller.project()->inputRevision(), revision);
        EXPECT_TRUE(controller.operation().publicationRevoked);
        ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Discarded));
        preserved();
    }
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    const auto clear = qScopeGuard([&] { OperationTestAccess::densityPreparation(controller, {}); });
    OperationTestAccess::densityPreparation(controller, [&](const auto &) { RecoveryTestAccess::epoch(controller); });
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Discarded));
    EXPECT_FALSE(controller.operation().publicationRevoked);
    preserved();
    OperationTestAccess::densityPreparation(controller, {});
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, CancelInPreparationKeepsBorrowedProductAliveAndDiscards)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    auto seen = false;
    const auto clear = qScopeGuard([&] { OperationTestAccess::densityPreparation(controller, {}); });
    OperationTestAccess::densityPreparation(controller, [&](const auto &borrowed) {
        seen = true;
        EXPECT_EQ(controller.cancelOperation().outcome, CommandOutcome::Applied);
        ASSERT_EQ(controller.densityMaps().size(), 1u);
        EXPECT_EQ(controller.densityMaps().front().description, firstDescription);
        EXPECT_EQ(borrowed.path, ready->path);
        EXPECT_EQ(borrowed.source.id, ready->source.id);
        EXPECT_EQ(borrowed.grid.width(), 3u);
        EXPECT_TRUE(QFileInfo::exists(borrowed.path));
    });
    ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Cancelled));
    EXPECT_TRUE(seen);
    preserved();
}

TEST_F(DensityControllerLifecycle, ShutdownInPreparationDiscardsOnlyAfterBorrowedLeaseRelease)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    auto seen = false;
    const auto clear = qScopeGuard([&] { OperationTestAccess::densityPreparation(controller, {}); });
    OperationTestAccess::densityPreparation(controller, [&](const auto &borrowed) {
        seen = true;
        EXPECT_EQ(controller.requestShutdown().outcome, CommandOutcome::Applied);
        EXPECT_EQ(controller.shutdownState(), ShutdownState::Closing);
        expectRejected(controller.startDensityBuild(), CommandError::UnsafeState, ErrorDetail::ShuttingDown);
        const auto context = OperationRunnerTestAccess::context(runner());
        ASSERT_TRUE(context);
        std::lock_guard lock(context->mutex);
        EXPECT_TRUE(context->leased);
        EXPECT_EQ(context->decision, PublicationDecision::Discard);
        EXPECT_EQ(borrowed.path, ready->path);
        EXPECT_EQ(borrowed.source.id, ready->source.id);
        EXPECT_EQ(borrowed.grid.height(), 2u);
        EXPECT_TRUE(QFileInfo::exists(borrowed.path));
        EXPECT_EQ(controller.densityMaps().size(), 1u);
    });
    ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Cancelled));
    EXPECT_TRUE(seen);
    EXPECT_EQ(controller.shutdownState(), ShutdownState::Ready);
    preserved();
}

TEST_F(DensityControllerLifecycle, CloseWhilePendingDiscardsThenReplacementStartsWithoutOldMaps)
{
    ASSERT_NO_FATAL_FAILURE(buildFirst());
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    expectRejected(controller.importAscXyz({source, importLimits, true}), CommandError::Busy);
    OpenRequest open{manifest};
    open.replacementConfirmed = true;
    expectRejected(controller.openProject(open), CommandError::Busy);
    EXPECT_EQ(controller.closeProject().outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller.project());
    EXPECT_TRUE(controller.densityMaps().empty());
    ASSERT_NO_FATAL_FAILURE(discarded(*ready, OperationStatus::Discarded));
    EXPECT_EQ(digest(firstMap), firstMapHash);
    expectFixtureCounts(firstMap);
    ASSERT_NO_FATAL_FAILURE(importInitial());
    EXPECT_TRUE(controller.densityMaps().empty());
    ASSERT_NO_FATAL_FAILURE(accept());
    expectFixtureCounts(mapPath(controller.densityMaps().back()));
}

TEST_F(DensityControllerLifecycle, AcceptedFileSurvivesCloseAndShutdownBeforeWorkerFinalization)
{
    ASSERT_NO_FATAL_FAILURE(importInitial());
    auto barrier = std::make_shared<Barrier>();
    const auto unblock = qScopeGuard([&] { barrier->proceed.set(); });
    OperationRunnerTestAccess::beforeOwnershipFinalization(runner(), [barrier](PublicationDecision decision) {
        EXPECT_EQ(decision, PublicationDecision::Accept);
        barrier->reached.set();
        barrier->proceed.wait();
    });
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    OperationTestAccess::ready(controller, controller.operation().id);
    barrier->reached.wait();
    ASSERT_EQ(controller.densityMaps().size(), 1u);
    const auto description = controller.densityMaps().front().description;
    ASSERT_TRUE(description);
    EXPECT_EQ(mapPath(controller.densityMaps().front()), ready->path);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_EQ(controller.closeProject().outcome, CommandOutcome::Applied);
    EXPECT_TRUE(controller.densityMaps().empty());
    EXPECT_EQ(controller.requestShutdown().outcome, CommandOutcome::Applied);
    OperationTestAccess::poll(controller);
    EXPECT_EQ(controller.shutdownState(), ShutdownState::Closing);
    EXPECT_TRUE(controller.operation().active);
    EXPECT_TRUE(QFileInfo::exists(ready->path));
    barrier->proceed.set();
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.shutdownState(), ShutdownState::Ready);
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_EQ(QString::fromStdWString(description->path.native()), ready->path);
    EXPECT_FALSE(description->id.isNull());
    expectFixtureCounts(QString::fromStdWString(description->path.native()));
}

TEST_F(DensityControllerLifecycle, ObserversSeeSingleAtomicAcceptAndBusyUntilNativeExit)
{
    ASSERT_NO_FATAL_FAILURE(importInitial());
    auto exit = std::make_shared<Barrier>();
    const auto unblock = qScopeGuard([&] { exit->proceed.set(); });
    OperationTestAccess::densityWork(controller, [exit](auto &, const auto &, const auto &) {
        thread_local std::unique_ptr<BlockThreadExit> barrier;
        barrier = std::make_unique<BlockThreadExit>(exit);
    });
    ASSERT_TRUE(controller.densityMaps().empty());
    const auto revision = controller.project()->inputRevision();
    int observations = 0;
    int terminal = 0;
    QObject observer;
    QObject::connect(&controller, &ProjectController::stateChanged, &observer, [&] {
        ++observations;
        ASSERT_EQ(controller.densityMaps().size(), static_cast<std::size_t>(observations));
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
        const auto &entry = controller.densityMaps().back();
        ASSERT_TRUE(entry.description);
        EXPECT_FALSE(entry.description->id.isNull());
        EXPECT_EQ(entry.description->grid.width(), 3u);
        EXPECT_EQ(entry.description->grid.height(), 2u);
        EXPECT_EQ(entry.description->source.location, controller.project()->dataset()->location);
        EXPECT_EQ(entry.rough.outerContour, ResultStatus::Missing);
        EXPECT_EQ(entry.rough.holes, ResultStatus::Missing);
        EXPECT_EQ(entry.rough.holeGroups, ResultStatus::Missing);
        EXPECT_EQ(controller.project()->inputRevision(), revision);
        EXPECT_FALSE(controller.canUndo());
        EXPECT_FALSE(controller.canRedo());
        expectRejected(controller.startDensityBuild(), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
        expectRejected(controller.closeProject(), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
    });
    QObject::connect(&controller, &ProjectController::operationChanged, &observer, [&] {
        if (controller.operation().kind == OperationKind::BuildDensity && !controller.operation().active) {
            ++terminal;
            expectRejected(controller.startDensityBuild(), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
        }
    });

    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_TRUE(ready);
    OperationTestAccess::densityWork(controller, {});
    EXPECT_EQ(controller.setCell(1).outcome, CommandOutcome::NoChange);
    expectRejected(controller.setCell(-1), CommandError::InvalidValue, ErrorDetail::CellMustBeFiniteAndPositive);
    EXPECT_EQ(controller.undo().outcome, CommandOutcome::NoChange);
    EXPECT_EQ(controller.redo().outcome, CommandOutcome::NoChange);
    expectRejected(controller.newProject(), CommandError::UnsafeState, ErrorDetail::ImportRequired);
    expectRejected(controller.startDensityBuild(), CommandError::Busy);
    EXPECT_FALSE(controller.operation().publicationRevoked);
    const auto firstId = controller.operation().id;
    OperationTestAccess::ready(controller, firstId);
    OperationTestAccess::ready(controller, firstId);
    ASSERT_EQ(observations, 1);
    const auto accepted = controller.densityMaps().front().description;
    ASSERT_TRUE(accepted);
    EXPECT_EQ(mapPath(controller.densityMaps().front()), ready->path);
    exit->reached.wait();
    const auto context = OperationRunnerTestAccess::context(runner());
    ASSERT_TRUE(context);
    EXPECT_FALSE(context->nativeCompletion.finished());
    OperationTestAccess::poll(controller);
    EXPECT_TRUE(controller.operation().active);
    EXPECT_EQ(terminal, 0);
    expectRejected(controller.startDensityBuild(), CommandError::Busy);
    EXPECT_EQ(controller.operation().id, firstId);
    exit->proceed.set();
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(terminal, 1);
    EXPECT_EQ(observations, 1);
    expectFixtureCounts(ready->path);

    std::optional<DensityReadyProduct> next;
    ASSERT_NO_FATAL_FAILURE(beginReady(next));
    ASSERT_TRUE(next);
    const auto nextId = controller.operation().id;
    EXPECT_GT(nextId, firstId);
    OperationTestAccess::ready(controller, firstId);
    runner().released(firstId, WorkerStatus::Failed,
                      OperationFailure::make(FailureReason::InvalidProduct, OperationPhase::Finalizing), true);
    EXPECT_EQ(controller.operation().id, nextId);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Pending);
    EXPECT_TRUE(controller.operation().active);
    EXPECT_EQ(observations, 1);
    EXPECT_EQ(terminal, 1);
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(observations, 2);
    EXPECT_EQ(terminal, 2);
    ASSERT_EQ(controller.densityMaps().size(), 2u);
    EXPECT_EQ(controller.densityMaps().front().description, accepted);
    EXPECT_NE(controller.densityMaps().back().description->id, accepted->id);
    EXPECT_NE(mapPath(controller.densityMaps()[0]), mapPath(controller.densityMaps()[1]));
    expectFixtureCounts(next->path);
}

enum class PendingSelection { Switch, Aba, History, ConfirmBeforeAccept, ConfirmAfterAccept };

class DensityControllerPendingSelection : public DensityControllerLifecycle,
                                          public testing::WithParamInterface<PendingSelection> {};

TEST_P(DensityControllerPendingSelection, AcceptPreservesSelectionHistoryAndReadyMetrics)
{
    ASSERT_NO_FATAL_FAILURE(buildPair());
    const auto a = firstDescription;
    const auto b = controller.densityMaps().back().description;
    const auto bPath = mapPath(controller.densityMaps().back());
    const auto bHash = digest(bPath);
    ASSERT_EQ(bHash.size(), 32);
    ASSERT_EQ(controller.setCell(0.5).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    if (GetParam() == PendingSelection::History)
        ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);

    const auto finalize = std::make_shared<Barrier>();
    const auto unblock = qScopeGuard([&] { finalize->proceed.set(); });
    OperationRunnerTestAccess::beforeOwnershipFinalization(runner(), [finalize](PublicationDecision decision) {
        EXPECT_EQ(decision, PublicationDecision::Accept);
        finalize->reached.set();
        finalize->proceed.wait();
    });
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    const auto cHash = digest(ready->path);
    ASSERT_EQ(cHash.size(), 32);
    const std::vector<std::uint64_t> cCounts{2, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    ASSERT_NO_FATAL_FAILURE(expectFixtureCounts(ready->path, {5, 3}, cCounts));
    EXPECT_EQ(digest(cachePath()), cacheHash);
    EXPECT_EQ(controller.densityMaps().size(), 2u);
    EXPECT_FALSE(controller.operation().densityBuildMetrics);

    auto active = b;
    std::optional<PreciseResetRequest> confirmation;
    switch (GetParam()) {
    case PendingSelection::Switch:
        ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
        break;
    case PendingSelection::Aba:
        ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
        ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
        active = a;
        break;
    case PendingSelection::History:
        ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        EXPECT_EQ(controller.activeDensityMap(), a);
        ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
        EXPECT_EQ(controller.activeDensityMap(), b);
        ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        active = a;
        break;
    case PendingSelection::ConfirmBeforeAccept:
    case PendingSelection::ConfirmAfterAccept: {
        ProjectControllerTestAccess::beginPrecise(controller);
        const auto request = controller.selectDensityMap(b->id);
        ASSERT_EQ(request.outcome, CommandOutcome::ConfirmationRequired);
        ASSERT_TRUE(request.confirmation);
        EXPECT_EQ(controller.activeDensityMap(), a);
        EXPECT_TRUE(ProjectControllerTestAccess::preciseStarted(controller));
        if (GetParam() == PendingSelection::ConfirmBeforeAccept) {
            ASSERT_EQ(controller.answerPreciseReset(*request.confirmation, true).outcome, CommandOutcome::Applied);
            EXPECT_FALSE(ProjectControllerTestAccess::preciseStarted(controller));
        } else {
            confirmation = request.confirmation;
            active = a;
        }
        break;
    }
    }
    EXPECT_EQ(controller.activeDensityMap(), active);
    EXPECT_FALSE(controller.operation().publicationRevoked);
    ASSERT_EQ(controller.densityMaps().size(), 2u);

    const auto index = ProjectControllerTestAccess::index(controller);
    const auto count = ProjectControllerTestAccess::count(controller);
    const auto stamp = controller.project()->operationStamp();
    const auto id = controller.operation().id;
    QObject observer;
    int observations = 0;
    const auto observe = QObject::connect(&controller, &ProjectController::stateChanged, &observer, [&] {
        ++observations;
        ASSERT_EQ(controller.densityMaps().size(), 3u);
        EXPECT_EQ(mapPath(controller.densityMaps().back()), ready->path);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
        EXPECT_EQ(controller.operation().densityBuildMetrics, ready->metrics);
        EXPECT_EQ(controller.activeDensityMap(), active);
        EXPECT_EQ(controller.project()->operationStamp(), stamp);
        EXPECT_DOUBLE_EQ(controller.project()->cell(), 0.5);
        EXPECT_EQ(ProjectControllerTestAccess::index(controller), index);
        EXPECT_EQ(ProjectControllerTestAccess::count(controller), count);
    });
    OperationTestAccess::ready(controller, id);
    finalize->reached.wait();
    OperationTestAccess::ready(controller, id);
    EXPECT_TRUE(runner().busy());
    expectRejected(controller.startDensityBuild(), CommandError::Busy);
    EXPECT_EQ(observations, 1);
    finalize->proceed.set();
    ASSERT_TRUE(finish(controller));
    OperationTestAccess::ready(controller, id);
    EXPECT_EQ(observations, 1);
    QObject::disconnect(observe);
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_FALSE(runner().busy());
    ASSERT_EQ(controller.densityMaps().size(), 3u);
    EXPECT_EQ(controller.densityMaps()[0].description, a);
    EXPECT_EQ(controller.densityMaps()[1].description, b);
    EXPECT_EQ(digest(firstMap), firstMapHash);
    EXPECT_EQ(digest(bPath), bHash);
    EXPECT_EQ(digest(ready->path), cHash);
    EXPECT_EQ(digest(cachePath()), cacheHash);
    ASSERT_NO_FATAL_FAILURE(expectFixtureCounts(ready->path, {5, 3}, cCounts));
    if (confirmation) {
        ASSERT_EQ(controller.answerPreciseReset(*confirmation, true).outcome, CommandOutcome::Applied);
        EXPECT_EQ(controller.activeDensityMap(), b);
        EXPECT_FALSE(ProjectControllerTestAccess::preciseStarted(controller));
        EXPECT_EQ(controller.densityMaps().size(), 3u);
    }
}

INSTANTIATE_TEST_SUITE_P(DensityControllerBuildReady, DensityControllerPendingSelection,
    testing::Values(PendingSelection::Switch, PendingSelection::Aba, PendingSelection::History,
                    PendingSelection::ConfirmBeforeAccept, PendingSelection::ConfirmAfterAccept),
    ([](const testing::TestParamInfo<PendingSelection> &info) {
        constexpr std::array names{"Switch", "Aba", "History", "ConfirmBeforeAccept", "ConfirmAfterAccept"};
        return names[info.index];
    }));

enum class PendingInvalidation { Cancel, CellAba, Close, Shutdown };

class DensityControllerPendingInvalidation : public DensityControllerLifecycle,
                                             public testing::WithParamInterface<PendingInvalidation> {};

TEST_P(DensityControllerPendingInvalidation, ExistingRevocationStillDiscardsAfterSelection)
{
    ASSERT_NO_FATAL_FAILURE(buildPair());
    const auto b = controller.densityMaps().back().description;
    const auto bPath = mapPath(controller.densityMaps().back());
    const auto bHash = digest(bPath);
    const auto sourceCache = cachePath();
    ASSERT_EQ(controller.setCell(0.5).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.selectDensityMap(firstDescription->id).outcome, CommandOutcome::Applied);
    std::optional<DensityReadyProduct> ready;
    ASSERT_NO_FATAL_FAILURE(beginReady(ready));
    ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller.operation().publicationRevoked);

    auto expected = OperationStatus::Discarded;
    switch (GetParam()) {
    case PendingInvalidation::Cancel:
        ASSERT_EQ(controller.cancelOperation().outcome, CommandOutcome::Applied);
        expected = OperationStatus::Cancelled;
        break;
    case PendingInvalidation::CellAba:
        ASSERT_EQ(controller.setCell(1).outcome, CommandOutcome::Applied);
        ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        EXPECT_DOUBLE_EQ(controller.project()->cell(), 0.5);
        EXPECT_TRUE(controller.operation().publicationRevoked);
        break;
    case PendingInvalidation::Close:
        ASSERT_EQ(controller.closeProject().outcome, CommandOutcome::Applied);
        EXPECT_FALSE(controller.activeDensityMap());
        expectRejected(controller.importAscXyz({source, importLimits, true}), CommandError::Busy);
        break;
    case PendingInvalidation::Shutdown:
        ASSERT_EQ(controller.requestShutdown().outcome, CommandOutcome::Applied);
        expected = OperationStatus::Cancelled;
        break;
    }
    ASSERT_NO_FATAL_FAILURE(discarded(*ready, expected));
    EXPECT_FALSE(controller.operation().densityBuildMetrics);
    EXPECT_EQ(digest(firstMap), firstMapHash);
    EXPECT_EQ(digest(bPath), bHash);
    EXPECT_EQ(digest(sourceCache), cacheHash);
    EXPECT_EQ(attempts().size(), 2);
    if (GetParam() == PendingInvalidation::Close) {
        ASSERT_NO_FATAL_FAILURE(importInitial());
        EXPECT_FALSE(controller.activeDensityMap());
        EXPECT_TRUE(controller.densityMaps().empty());
    } else {
        EXPECT_EQ(controller.activeDensityMap(), b);
        EXPECT_EQ(controller.densityMaps().size(), 2u);
    }
}

INSTANTIATE_TEST_SUITE_P(DensityControllerAfterSelection, DensityControllerPendingInvalidation,
    testing::Values(PendingInvalidation::Cancel, PendingInvalidation::CellAba,
                    PendingInvalidation::Close, PendingInvalidation::Shutdown),
    ([](const testing::TestParamInfo<PendingInvalidation> &info) {
        constexpr std::array names{"Cancel", "CellAba", "Close", "Shutdown"};
        return names[info.index];
    }));

TEST_F(DensityControllerLifecycle, DestructiveFileIntentIsStaleAfterSelectionAndAba)
{
    ASSERT_NO_FATAL_FAILURE(buildPair());
    ASSERT_EQ(controller.saveProject({manifest}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(controller);
    const auto a = controller.densityMaps().front().description;
    const auto b = controller.densityMaps().back().description;
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    for (const bool aba : {false, true}) {
        SCOPED_TRACE(aba);
        ASSERT_EQ(controller.activeDensityMap(), a);
        ASSERT_FALSE(runner().busy());
        const auto command = controller.operation().id;
        const auto project = controller.project();
        OpenRequest request{.manifestPath = manifest, .replacementConfirmed = true,
                            .expectedContext = controller.fileCommandContext()};
        ASSERT_TRUE(request.expectedContext);
        ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
        if (aba)
            ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        expectRejected(controller.openProject(request), CommandError::UnsafeState, ErrorDetail::ReplacementNotConfirmed);
        EXPECT_NE(controller.fileCommandContext(), request.expectedContext);
        EXPECT_EQ(controller.operation().id, command);
        EXPECT_FALSE(runner().busy());
        ASSERT_EQ(controller.project(), project);
        EXPECT_EQ(controller.activeDensityMap(), aba ? a : b);
        if (!aba)
            ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    }
}

} // namespace

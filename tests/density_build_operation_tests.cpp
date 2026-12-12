#include "application/density_build_operation.h"
#include "cache/cache_writer.h"
#include "operation_test_support.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <array>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using namespace cadcontour::test;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr cache::ResourceLimits cacheLimits{8 * mib, 64 * mib, 4};
constexpr TileBudgets readBudgets{8 * mib, 8 * mib, 64 * mib};
constexpr std::array<cache::Measurement, 6> points{{
    {-1.5, -3.25}, {-1.5, -3.25}, {255, -3.25},
    {-1.5, 253.25}, {254.5, -2.25}, {254.25, -2.5}
}};
constexpr auto neighborName = "neighbor";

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

QStringList entries(const QString &path)
{
    return QDir(path).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
}

QString attemptName(const QString &mapPath)
{
    return QFileInfo(mapPath).dir().dirName();
}

void expectFixtureCounts(const QString &path)
{
    constexpr std::array<TileKey, 3> written{{{0, 0}, {1, 0}, {0, 1}}};
    auto opened = TileReader::open(path, readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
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
            auto tile = (*reader)->read({x, y});
            const auto *stored = std::get_if<TileCounts>(&tile);
            ASSERT_NE(stored, nullptr);
            EXPECT_EQ(stored->shape, shape);
            std::vector<std::uint64_t> expected(shape.width * shape.height);
            if (x == 0 && y == 0) { expected[0] = 2; expected[255] = 1; }
            if (x == 1 && y == 0) { expected[0] = 1; expected[1] = 1; }
            if (x == 0 && y == 1) expected[0] = 1;
            EXPECT_EQ(stored->counts, expected);
            sum += std::accumulate(stored->counts.begin(), stored->counts.end(), std::uint64_t{0});
        }
    }
    EXPECT_EQ(sum, points.size());
}

struct Terminal {
    OperationId id;
    WorkerStatus status;
    OperationFailure failure;
    bool cleanupWarning;
};

class DensityBuildOperation : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(area_.isValid());
        ASSERT_TRUE(QDir().mkpath(QDir(project()).filePath(QStringLiteral("data"))));
        ASSERT_TRUE(QDir().mkpath(QDir(root()).filePath(QString::fromLatin1(neighborName))));
        ASSERT_TRUE(writeFile(sentinel(), "neighbor"));
        ASSERT_TRUE(writeFile(area_.filePath(QStringLiteral("outside.keep")), "outside"));
        const auto written = saveCache(cachePath(), points);
        ASSERT_TRUE(written);
        metadata_ = *written;
        QByteArray fingerprint = digest(cachePath());
        ASSERT_EQ(fingerprint.size(), 32);
        sourceDigest_ = std::move(fingerprint);

        connectSignals();
    }

    void connectSignals()
    {
        QObject::connect(&runner_, &OperationRunner::ready, &runner_, [&](OperationId id) {
            EXPECT_EQ(QThread::currentThread(), runner_.thread());
            EXPECT_EQ(id, id_);
            ++readySignals_;
        });
        QObject::connect(&runner_, &OperationRunner::released, &runner_,
            [&](OperationId id, WorkerStatus status, const OperationFailure &failure, bool cleanupWarning) {
                EXPECT_EQ(QThread::currentThread(), runner_.thread());
                terminal_ = Terminal{id, status, failure, cleanupWarning};
                ++releaseSignals_;
            });
    }

    QString project() const { return area_.filePath(QStringLiteral("project")); }
    QString root() const { return area_.filePath(QStringLiteral("application")); }
    QString relativePath() const { return QStringLiteral("data/points.pc2dcache"); }
    QString cachePath() const { return QDir(project()).filePath(relativePath()); }
    QString sentinel() const { return QDir(root()).filePath(QStringLiteral("neighbor/sentinel.keep")); }

    std::optional<cache::CacheMetadata> saveCache(
        const QString &path, std::span<const cache::Measurement> measurements) const
    {
        auto writer = cache::CacheWriter::create(path, cacheLimits, area_.path());
        if (!writer) { ADD_FAILURE() << writer.error().detail.toStdString(); return {}; }
        const auto appended = writer.value()->append(measurements);
        if (!appended) { ADD_FAILURE() << appended.error().detail.toStdString(); return {}; }
        auto completed = writer.value()->finish();
        if (!completed) { ADD_FAILURE() << completed.error().detail.toStdString(); return {}; }
        auto &pending = completed.value();
        const auto metadata = pending.metadata();
        EXPECT_EQ(pending.releaseToOwner(), QFileInfo(path).absoluteFilePath());
        return metadata;
    }

    OperationWork build(std::optional<persistence::DatasetFileIdentity> identity = {},
                        BuildLimits limits = applicationDensityBuildLimits(),
                        std::optional<cache::CacheMetadata> expected = {}) const
    {
        auto location = std::make_shared<const DatasetLocation>(DatasetLocation{
            "density-operation-test", project().toStdWString(), relativePath().toStdWString()});
        return densityBuildWork(std::move(location), expected.value_or(metadata_), identity, root(), limits);
    }

    bool begin(OperationWork work, double cell = 1, OperationKind kind = OperationKind::BuildDensity)
    {
        OperationSnapshot snapshot;
        snapshot.cell = cell;
        snapshot.kind = kind;
        ++id_;
        terminal_.reset();
        readySignals_ = releaseSignals_ = 0;
        const auto failure = runner_.start(id_, snapshot, std::move(work));
        if (failure) ADD_FAILURE() << failure->detail.data();
        return !failure;
    }

    bool awaitReady()
    {
        const auto context = OperationRunnerTestAccess::context(runner_);
        if (!context || !waitContext(context, true)) return false;
        runner_.poll();
        return readySignals_ >= 1;
    }

    bool finish()
    {
        const bool released = spinUntil([&] { runner_.poll(); return !runner_.busy(); });
        if (released) {
            EXPECT_EQ(releaseSignals_, 1);
            EXPECT_TRUE(terminal_);
            if (terminal_) EXPECT_EQ(terminal_->id, id_);
        }
        return released;
    }

    QString acceptFixture(OperationWork work)
    {
        if (!begin(std::move(work)) || !awaitReady()) {
            ADD_FAILURE() << "Cannot prepare the fixture density map";
            return {};
        }
        QString path;
        {
            auto lease = runner_.leaseReady(id_);
            if (!lease || lease.outcome().status != WorkerStatus::Succeeded || !lease.outcome().density) {
                ADD_FAILURE() << "Build did not supply a density product";
                runner_.shutdown();
                return {};
            }
            const auto &ready = *lease.outcome().density;
            path = ready.path;
            EXPECT_EQ(ready.directory, QFileInfo(path).absolutePath());
            EXPECT_EQ(entries(ready.directory), QStringList{QFileInfo(path).fileName()});
            EXPECT_EQ(ready.source.id, metadata_.id);
            EXPECT_EQ(ready.source.pointCount, points.size());
            EXPECT_FALSE(ready.source.hasNonZeroZ);
            EXPECT_EQ(ready.source.bounds.minX, -1.5);
            EXPECT_EQ(ready.source.bounds.minY, -3.25);
            EXPECT_EQ(ready.source.bounds.maxX, 255);
            EXPECT_EQ(ready.source.bounds.maxY, 253.25);
            EXPECT_EQ(ready.grid.origin().x, -1.5);
            EXPECT_EQ(ready.grid.origin().y, -3.25);
            EXPECT_EQ(ready.grid.maximum().x, 255);
            EXPECT_EQ(ready.grid.maximum().y, 253.25);
            EXPECT_EQ(ready.grid.cell(), 1);
            EXPECT_EQ(ready.grid.width(), 257u);
            EXPECT_EQ(ready.grid.height(), 257u);
            EXPECT_EQ(ready.metrics.acceptedRecords, points.size());
            EXPECT_EQ(ready.metrics.replayedRecords, points.size());
            EXPECT_EQ(ready.metrics.storedCount, points.size());
            EXPECT_EQ(ready.metrics.occupiedGroups, 1u);
            EXPECT_EQ(ready.metrics.writer.storedTiles, 3u);
            EXPECT_EQ(ready.limits.maxBoundaryComparisons, applicationDensityBuildLimits().maxBoundaryComparisons);
            unsigned decisions = 0;
            const auto commit = [](void *count) noexcept { ++*static_cast<unsigned *>(count); };
            EXPECT_TRUE(lease.accept(&decisions, commit));
            EXPECT_FALSE(lease.accept(&decisions, commit));
            EXPECT_EQ(decisions, 1u);
        }
        EXPECT_TRUE(finish());
        if (terminal_) {
            EXPECT_EQ(terminal_->status, WorkerStatus::Succeeded);
            EXPECT_FALSE(terminal_->cleanupWarning);
        }
        return path;
    }

    std::optional<OperationFailure> rejected(
        OperationWork work, OperationKind kind = OperationKind::BuildDensity)
    {
        if (!begin(std::move(work), 1, kind) || !awaitReady()) {
            ADD_FAILURE() << "Failed build did not reach Ready";
            return {};
        }
        {
            auto lease = runner_.leaseReady(id_);
            if (!lease) { ADD_FAILURE() << "Failed build has no Ready lease"; return {}; }
            EXPECT_EQ(lease.outcome().status, WorkerStatus::Failed);
            EXPECT_FALSE(lease.outcome().density);
            EXPECT_FALSE(lease.outcome().product);
            EXPECT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
        }
        if (!finish() || !terminal_) return {};
        EXPECT_EQ(terminal_->status, WorkerStatus::Failed);
        EXPECT_FALSE(terminal_->cleanupWarning);
        return terminal_->failure;
    }

    void expectPreserved(const QStringList &retained = {}) const
    {
        EXPECT_EQ(digest(cachePath()), sourceDigest_);
        auto expected = retained;
        expected.append(QString::fromLatin1(neighborName));
        expected.sort();
        EXPECT_EQ(entries(root()), expected);
        QFile neighbor(sentinel());
        ASSERT_TRUE(neighbor.open(QIODevice::ReadOnly));
        EXPECT_EQ(neighbor.readAll(), "neighbor");
        QFile outside(area_.filePath(QStringLiteral("outside.keep")));
        ASSERT_TRUE(outside.open(QIODevice::ReadOnly));
        EXPECT_EQ(outside.readAll(), "outside");
    }

    QTemporaryDir area_;
    cache::CacheMetadata metadata_;
    QByteArray sourceDigest_;
    OperationId id_ = 0;
    int readySignals_ = 0;
    int releaseSignals_ = 0;
    std::optional<Terminal> terminal_;
    OperationRunner runner_;
};

TEST_F(DensityBuildOperation, AcceptsTwoIndependentExactMapsAndReportsRealProgress)
{
    // One callback per report is available to this probe only. The GUI receives
    // the latest mailbox entry through poll(), without per-report queued events.
    using ProgressByStage = std::array<std::optional<OperationProgress>, 5>;
    auto workerProgress = std::make_shared<ProgressByStage>();
    static constexpr std::array phases{OperationPhase::Preparing, OperationPhase::DensityScan,
        OperationPhase::DensityReplay, OperationPhase::Finalizing, OperationPhase::DensityHandoff};
    OperationRunnerTestAccess::afterProgress(runner_, [workerProgress](const OperationProgress &progress) noexcept {
        for (std::size_t i = 0; i < phases.size(); ++i)
            if (progress.phase == phases[i]) (*workerProgress)[i] = progress;
    });
    const auto first = acceptFixture(build());
    ASSERT_FALSE(first.isEmpty());
    const auto second = acceptFixture(build());
    ASSERT_FALSE(second.isEmpty());
    EXPECT_NE(first, second);
    for (const auto &path : {first, second}) expectFixtureCounts(path);
    expectPreserved({attemptName(first), attemptName(second)});

    for (const auto &phase : *workerProgress) ASSERT_TRUE(phase);
    EXPECT_EQ((*workerProgress)[0]->total, std::nullopt);
    EXPECT_EQ((*workerProgress)[1]->completed, points.size());
    EXPECT_EQ((*workerProgress)[1]->total, points.size());
    EXPECT_EQ((*workerProgress)[2]->completed, 1u);
    EXPECT_EQ((*workerProgress)[2]->total, 1u);
    EXPECT_EQ((*workerProgress)[3]->total, 1u);
    EXPECT_EQ((*workerProgress)[4]->completed, 1u);
    EXPECT_EQ((*workerProgress)[4]->total, 1u);
}

TEST_F(DensityBuildOperation, AbsentLeafAndDifferentCacheAreDistinctAndPreservePriorMap)
{
    const auto retained = acceptFixture(build());
    ASSERT_FALSE(retained.isEmpty());
    const auto original = area_.filePath(QStringLiteral("original.pc2dcache"));
    ASSERT_TRUE(QFile::rename(cachePath(), original));

    const auto missing = rejected(build());
    ASSERT_TRUE(missing);
    ASSERT_TRUE(missing->densityError);
    EXPECT_EQ(missing->densityError->code, BuildErrorCode::MissingCache);
    EXPECT_EQ(digest(original), sourceDigest_);
    EXPECT_FALSE(QFileInfo::exists(cachePath()));

    const auto replacement = saveCache(cachePath(), points);
    ASSERT_TRUE(replacement);
    ASSERT_NE(replacement->id, metadata_.id);
    const auto replacementDigest = digest(cachePath());
    const auto changed = rejected(build());
    ASSERT_TRUE(changed);
    ASSERT_TRUE(changed->densityError);
    EXPECT_EQ(changed->densityError->code, BuildErrorCode::SnapshotMismatch);
    EXPECT_EQ(digest(cachePath()), replacementDigest);
    EXPECT_EQ(digest(original), sourceDigest_);

    ASSERT_TRUE(QFile::remove(cachePath()));
    ASSERT_TRUE(QFile::rename(original, cachePath()));
    expectFixtureCounts(retained);
    expectPreserved({attemptName(retained)});
}

TEST_F(DensityBuildOperation, ObservedBindingRejectsByteIdenticalReplacement)
{
    persistence::ProjectSnapshot snapshot;
    snapshot.storageId = QUuid::createUuid();
    snapshot.pointCacheId = metadata_.id;
    snapshot.datasets.push_back({relativePath(), metadata_});
    auto bound = persistence::bindProjectSnapshot(std::move(snapshot), project());
    ASSERT_TRUE(bound);
    auto observed = persistence::recheckPointCache(*bound.value(), cacheLimits);
    ASSERT_TRUE(observed);
    ASSERT_EQ(observed.value().availability->access, persistence::CacheAccess::AvailableLimited);
    const auto identity = observed.value().saved->datasetIdentity;
    ASSERT_TRUE(identity);
    const auto accepted = acceptFixture(build(identity));
    ASSERT_FALSE(accepted.isEmpty());

    const auto original = area_.filePath(QStringLiteral("original.pc2dcache"));
    ASSERT_TRUE(QFile::rename(cachePath(), original));
    ASSERT_TRUE(QFile::copy(original, cachePath()));
    ASSERT_EQ(digest(cachePath()), sourceDigest_);

    const auto failure = rejected(build(identity));
    ASSERT_TRUE(failure);
    ASSERT_TRUE(failure->densityError);
    EXPECT_EQ(failure->densityError->code, BuildErrorCode::SnapshotMismatch);
    EXPECT_EQ(digest(original), sourceDigest_);
    expectFixtureCounts(accepted);
    expectPreserved({attemptName(accepted)});
}

TEST_F(DensityBuildOperation, DescendantJunctionIsRejectedBeforeReadingTheCache)
{
    const auto inside = QDir(project()).filePath(QStringLiteral("data"));
    const auto outside = area_.filePath(QStringLiteral("outside-dataset"));
    ASSERT_TRUE(QDir().rename(inside, outside));
    QProcess command;
    command.start(QStringLiteral("cmd.exe"), {QStringLiteral("/d"), QStringLiteral("/c"),
        QStringLiteral("mklink"), QStringLiteral("/J"),
        QDir::toNativeSeparators(inside), QDir::toNativeSeparators(outside)});
    ASSERT_TRUE(command.waitForFinished());
    ASSERT_EQ(command.exitCode(), 0) << command.readAllStandardError().toStdString();
    const auto removeJunction = qScopeGuard([&] {
        EXPECT_TRUE(RemoveDirectoryW(QDir::toNativeSeparators(inside).toStdWString().c_str()));
    });
    const auto failure = rejected(build());
    ASSERT_TRUE(failure);
    ASSERT_TRUE(failure->densityPathError);
    EXPECT_EQ(failure->densityPathError->code, persistence::ErrorCode::InvalidReference);
    EXPECT_EQ(digest(QDir(outside).filePath(QStringLiteral("points.pc2dcache"))), sourceDigest_);
    EXPECT_EQ(entries(root()), QStringList{QString::fromLatin1(neighborName)});
}

TEST_F(DensityBuildOperation, ReportsSharingErrorAndBuildBudgetWithoutChangingCache)
{
    {
        const auto path = QDir::toNativeSeparators(cachePath()).toStdWString();
        const auto handle = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([&] { CloseHandle(handle); });
        const auto failure = rejected(build());
        ASSERT_TRUE(failure);
        ASSERT_TRUE(failure->densityPathError);
        EXPECT_EQ(failure->densityPathError->code, persistence::ErrorCode::FileIO);
        EXPECT_EQ(failure->systemCode, ERROR_SHARING_VIOLATION);
    }
    expectPreserved();

    auto limits = applicationDensityBuildLimits();
    limits.memoryBytes = 1;
    const auto failure = rejected(build({}, limits));
    ASSERT_TRUE(failure);
    ASSERT_TRUE(failure->densityError);
    EXPECT_EQ(failure->densityError->code, BuildErrorCode::BudgetExceeded);
    EXPECT_EQ(failure->densityError->resource, BuildResource::Memory);
    expectPreserved();
    EXPECT_FALSE(acceptFixture(build()).isEmpty());
}

TEST_F(DensityBuildOperation, ApplicationProfileAdmitsNearUlpGrid)
{
    // At 2^53 the ULP is two. A cell of exactly two takes the exact
    // adjacent-boundary validation path while keeping the grid nonsingular.
    constexpr double origin = 0x1p53;
    const std::array<cache::Measurement, 3> close{{{origin, 0}, {origin + 2, 0}, {origin + 8, 0}}};
    ASSERT_TRUE(QFile::remove(cachePath()));
    const auto expected = saveCache(cachePath(), close);
    ASSERT_TRUE(expected);
    const auto fingerprint = digest(cachePath());

    auto limits = applicationDensityBuildLimits();
    limits.maxBoundaryComparisons = 0;
    ASSERT_TRUE(begin(build({}, limits, *expected), 2));
    ASSERT_TRUE(awaitReady());
    {
        auto ready = runner_.leaseReady(id_);
        ASSERT_TRUE(ready);
        ASSERT_EQ(ready.outcome().status, WorkerStatus::Failed);
        ASSERT_TRUE(ready.outcome().failure.densityError);
        EXPECT_EQ(ready.outcome().failure.densityError->resource, BuildResource::BoundaryComparisons);
        ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
    }
    ASSERT_TRUE(finish());
    EXPECT_EQ(entries(root()), QStringList{QString::fromLatin1(neighborName)});

    ASSERT_TRUE(begin(build({}, applicationDensityBuildLimits(), *expected), 2));
    ASSERT_TRUE(awaitReady());
    QString path;
    {
        auto ready = runner_.leaseReady(id_);
        ASSERT_TRUE(ready);
        ASSERT_EQ(ready.outcome().status, WorkerStatus::Succeeded);
        ASSERT_TRUE(ready.outcome().density);
        const auto &product = *ready.outcome().density;
        EXPECT_EQ(product.grid.origin().x, origin);
        EXPECT_EQ(product.grid.cell(), 2);
        EXPECT_EQ(product.grid.width(), 4u);
        EXPECT_EQ(product.grid.height(), 1u);
        path = product.path;
        ASSERT_TRUE(ready.accept(nullptr, [](void *) noexcept {}));
    }
    ASSERT_TRUE(finish());
    auto opened = TileReader::open(path, readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    auto tile = (*reader)->read({0, 0});
    const auto *counts = std::get_if<TileCounts>(&tile);
    ASSERT_NE(counts, nullptr);
    EXPECT_EQ(counts->counts, (std::vector<std::uint64_t>{1, 1, 0, 1}));
    EXPECT_EQ(digest(cachePath()), fingerprint);
}

struct Barrier {
    Event reached;
    Event proceed;
};

TEST_F(DensityBuildOperation, CancelsAtScanCheckpointAndCanRestartAfterCleanup)
{
    auto barrier = std::make_shared<Barrier>();
    const auto unblock = qScopeGuard([&] { barrier->proceed.set(); });
    OperationRunnerTestAccess::afterProgress(runner_, [barrier](const OperationProgress &progress) noexcept {
        if (progress.phase != OperationPhase::DensityScan || progress.completed != 0) return;
        barrier->reached.set();
        try { barrier->proceed.wait(); } catch (...) { ADD_FAILURE() << "Scan barrier deadline"; }
    });
    const auto lastProgress = std::make_shared<std::optional<OperationProgress>>();
    const auto connection = QObject::connect(&runner_, &OperationRunner::progressAvailable, &runner_,
        [lastProgress](OperationId, OperationProgress progress) { *lastProgress = progress; });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    ASSERT_TRUE(begin(build()));
    barrier->reached.wait();
    runner_.poll();
    ASSERT_TRUE(*lastProgress);
    EXPECT_EQ((*lastProgress)->phase, OperationPhase::DensityScan);
    EXPECT_EQ((*lastProgress)->completed, 0u);
    EXPECT_EQ((*lastProgress)->total, points.size());

    runner_.cancel();
    barrier->proceed.set();
    ASSERT_TRUE(awaitReady());
    {
        auto ready = runner_.leaseReady(id_);
        ASSERT_TRUE(ready);
        EXPECT_EQ(ready.outcome().status, WorkerStatus::Cancelled);
        EXPECT_FALSE(ready.outcome().density);
        ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
    }
    ASSERT_TRUE(finish());
    ASSERT_TRUE(terminal_);
    EXPECT_EQ(terminal_->status, WorkerStatus::Cancelled);
    ASSERT_TRUE(terminal_->failure.densityError);
    EXPECT_EQ(terminal_->failure.densityError->code, BuildErrorCode::Cancelled);
    EXPECT_EQ(terminal_->failure.densityError->phase, BuildPhase::Scan);
    EXPECT_FALSE(terminal_->cleanupWarning);
    expectPreserved();
    EXPECT_FALSE(acceptFixture(build()).isEmpty());
}

TEST_F(DensityBuildOperation, InvalidProductKindsAndMetadataAreRejectedAndCleaned)
{
    const auto missing = rejected([](const auto &, const auto &) { return WorkerOutcome::success(nullptr); });
    ASSERT_TRUE(missing);
    EXPECT_EQ(missing->reason, FailureReason::InvalidProduct);
    const auto foreign = rejected([](const auto &snapshot, const auto &) { return success(snapshot); });
    ASSERT_TRUE(foreign);
    EXPECT_EQ(foreign->reason, FailureReason::InvalidProduct);

    for (const bool mixed : {false, true}) {
        auto real = build();
        const auto failure = rejected([real = std::move(real), mixed](const auto &snapshot, const auto &control) {
            auto result = real(snapshot, control);
            EXPECT_TRUE(result.density);
            if (!result.density) return result;
            EXPECT_TRUE(QFileInfo::exists(result.density->ready.path));
            if (mixed) result.product = std::make_unique<VerificationProduct>();
            else ++result.density->ready.source.pointCount;
            return result;
        });
        ASSERT_TRUE(failure);
        EXPECT_EQ(failure->reason, FailureReason::InvalidProduct);
        expectPreserved();
    }
    const auto wrong = rejected([real = build()](auto snapshot, const auto &control) {
        snapshot.kind = OperationKind::BuildDensity;
        return real(snapshot, control);
    }, OperationKind::Verification);
    ASSERT_TRUE(wrong);
    EXPECT_EQ(wrong->reason, FailureReason::InvalidProduct);
    expectPreserved();
}

TEST_F(DensityBuildOperation, BorrowedReadySurvivesDiscardUntilLeaseRelease)
{
    for (const bool shutdown : {false, true}) {
        SCOPED_TRACE(shutdown);
        ASSERT_TRUE(begin(build()));
        ASSERT_TRUE(awaitReady());
        QString path, directory;
        {
            auto ready = runner_.leaseReady(id_);
            ASSERT_TRUE(ready);
            ASSERT_TRUE(ready.outcome().density);
            const auto &borrowed = *ready.outcome().density;
            path = borrowed.path;
            directory = borrowed.directory;
            if (shutdown) runner_.shutdown();
            else ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
            runner_.poll();
            EXPECT_TRUE(runner_.busy());
            EXPECT_EQ(releaseSignals_, 0);
            EXPECT_FALSE(runner_.leaseReady(id_));
            EXPECT_FALSE(ready.accept(nullptr, [](void *) noexcept {}));
            EXPECT_EQ(borrowed.path, path);
            EXPECT_EQ(borrowed.source.id, metadata_.id);
            EXPECT_EQ(borrowed.grid.width(), 257u);
            EXPECT_TRUE(QFileInfo::exists(path));
        }
        ASSERT_TRUE(finish());
        EXPECT_FALSE(QFileInfo::exists(path));
        EXPECT_FALSE(QFileInfo::exists(directory));
        expectPreserved();
    }
}

TEST_F(DensityBuildOperation, ShutdownCannotUndoAcceptBeforeWorkerFinalization)
{
    auto barrier = std::make_shared<Barrier>();
    auto finalizations = std::make_shared<int>(0);
    const auto unblock = qScopeGuard([&] { barrier->proceed.set(); });
    OperationRunnerTestAccess::beforeOwnershipFinalization(runner_,
        [barrier, finalizations, owner = runner_.thread()](PublicationDecision decision) {
            EXPECT_NE(QThread::currentThread(), owner);
            EXPECT_EQ(decision, PublicationDecision::Accept);
            ++*finalizations;
            barrier->reached.set();
            barrier->proceed.wait();
        });
    ASSERT_TRUE(begin(build()));
    ASSERT_TRUE(awaitReady());
    QString path, directory;
    {
        auto ready = runner_.leaseReady(id_);
        ASSERT_TRUE(ready);
        ASSERT_TRUE(ready.outcome().density);
        path = ready.outcome().density->path;
        directory = ready.outcome().density->directory;
        ASSERT_TRUE(ready.accept(nullptr, [](void *) noexcept {}));
    }
    barrier->reached.wait();
    runner_.shutdown();
    EXPECT_TRUE(runner_.busy());
    EXPECT_FALSE(runner_.decide(id_, PublicationDecision::Discard));
    EXPECT_TRUE(QFileInfo::exists(path));
    barrier->proceed.set();
    ASSERT_TRUE(finish());
    ASSERT_TRUE(terminal_);
    EXPECT_EQ(terminal_->status, WorkerStatus::Succeeded);
    EXPECT_FALSE(terminal_->cleanupWarning);
    EXPECT_EQ(*finalizations, 1);
    EXPECT_EQ(entries(directory), QStringList{QFileInfo(path).fileName()});
    expectFixtureCounts(path);
    expectPreserved({QFileInfo(directory).fileName()});
}

TEST_F(DensityBuildOperation, DiscardPreservesForeignFileAndReportsDirectoryCleanupFailure)
{
    ASSERT_TRUE(begin(build()));
    ASSERT_TRUE(awaitReady());
    QString path, directory, foreign;
    {
        auto ready = runner_.leaseReady(id_);
        ASSERT_TRUE(ready);
        ASSERT_TRUE(ready.outcome().density);
        path = ready.outcome().density->path;
        directory = ready.outcome().density->directory;
        foreign = QDir(directory).filePath(QStringLiteral("foreign.keep"));
        ASSERT_TRUE(writeFile(foreign, "foreign"));
        ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
        EXPECT_TRUE(QFileInfo::exists(path));
    }
    ASSERT_TRUE(finish());
    ASSERT_TRUE(terminal_);
    EXPECT_EQ(terminal_->status, WorkerStatus::Succeeded);
    EXPECT_TRUE(terminal_->cleanupWarning);
    EXPECT_TRUE(terminal_->failure.densityDirectoryCleanupError);
    EXPECT_FALSE(QFileInfo::exists(path));
    EXPECT_EQ(entries(directory), QStringList{QStringLiteral("foreign.keep")});
    QFile file(foreign);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), "foreign");
    expectPreserved({QFileInfo(directory).fileName()});
}

} // namespace

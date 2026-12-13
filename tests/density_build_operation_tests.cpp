#include "application/density_build_operation.h"
#include "cache/cache_writer.h"
#include "operation_test_support.h"
#include "persistence/project_open.h"
#include "persistence/project_storage.h"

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
#include <exception>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

extern "C" decltype(&GetFileAttributesW) __imp_GetFileAttributesW;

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

testing::AssertionResult createDirectoryJunction(const QString &path, const QString &target)
{
    QProcess command;
    command.start(QStringLiteral("cmd.exe"), {QStringLiteral("/d"), QStringLiteral("/c"),
        QStringLiteral("mklink"), QStringLiteral("/J"),
        QDir::toNativeSeparators(path), QDir::toNativeSeparators(target)});
    if (command.waitForFinished() && command.exitStatus() == QProcess::NormalExit && command.exitCode() == 0)
        return testing::AssertionSuccess();
    return testing::AssertionFailure() << command.errorString().toStdString() << ": "
        << command.readAllStandardError().toStdString();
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

    void expectSecondResolverFailures(const QString &sourceRoot);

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

class RepeatedResolverFault {
public:
    enum class Mode { ReparsePoint, AccessDenied, MissingLeaf };

    RepeatedResolverFault(OperationRunner &runner, const QString &path, Mode mode)
        : runner_(runner), path_(QDir::toNativeSeparators(path).toStdWString()), mode_(mode),
          original_(__imp_GetFileAttributesW)
    {
        OperationRunnerTestAccess::afterProgress(runner_, [this](const OperationProgress &progress) {
            if (progress.phase == OperationPhase::DensityScan) sawScan = true;
            if (progress.phase != OperationPhase::Preparing || ++prepareReports != 2) return;
            // This report precedes opening CacheReader, so only the read lease can deny writes.
            const auto handle = CreateFileW(path_.c_str(), GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (handle == INVALID_HANDLE_VALUE) leaseHeld = GetLastError() == ERROR_SHARING_VIOLATION;
            else CloseHandle(handle);
        });
        active_ = this;
        replace(getAttributes);
    }

    ~RepeatedResolverFault()
    {
        if (runner_.busy()) runner_.drain();
        replace(original_);
        active_ = nullptr;
    }

    unsigned observations = 0;
    unsigned prepareReports = 0;
    bool leaseHeld = false;
    bool sawScan = false;

private:
    static void replace(decltype(&GetFileAttributesW) function) noexcept
    {
        // The import belongs to this test executable. The worker is joined before restoration.
        auto &slot = __imp_GetFileAttributesW;
        DWORD protection = 0, ignored = 0;
        if (!VirtualProtect(&slot, sizeof(slot), PAGE_READWRITE, &protection)) std::terminate();
        slot = function;
        if (!VirtualProtect(&slot, sizeof(slot), protection, &ignored)) std::terminate();
    }

    static DWORD WINAPI getAttributes(LPCWSTR path)
    {
        auto &self = *active_;
        if (_wcsicmp(path, self.path_.c_str()) != 0 || ++self.observations != 2)
            return self.original_(path);
        if (self.mode_ == Mode::ReparsePoint) return FILE_ATTRIBUTE_REPARSE_POINT;
        SetLastError(self.mode_ == Mode::AccessDenied ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND);
        return INVALID_FILE_ATTRIBUTES;
    }

    static inline RepeatedResolverFault *active_ = nullptr;
    OperationRunner &runner_;
    std::wstring path_;
    Mode mode_;
    decltype(&GetFileAttributesW) original_;
};

void DensityBuildOperation::expectSecondResolverFailures(const QString &sourceRoot)
{
    const auto sourcePath = QDir(sourceRoot).filePath(relativePath());
    const auto nativePath = QDir::toNativeSeparators(sourcePath).toStdWString();
    const auto observeIdentity = [&]() -> std::optional<persistence::DatasetFileIdentity> {
        const auto handle = CreateFileW(nativePath.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return {};
        const auto close = qScopeGuard([handle] { CloseHandle(handle); });
        const auto observed = persistence::observeDatasetFileIdentity(handle);
        if (!observed) return {};
        return observed.value();
    };
    const auto identity = observeIdentity();
    ASSERT_TRUE(identity);
    ASSERT_EQ(digest(sourcePath), sourceDigest_);
    const auto location = std::make_shared<const DatasetLocation>(DatasetLocation{
        "density-operation-test", sourceRoot.toStdWString(), relativePath().toStdWString()});
    const auto work = [&] {
        return densityBuildWork(location, metadata_, identity, root(), applicationDensityBuildLimits());
    };
    const auto retained = acceptFixture(work());
    ASSERT_FALSE(retained.isEmpty());
    const auto retainedDigest = digest(retained);
    ASSERT_EQ(retainedDigest.size(), 32);

    using Mode = RepeatedResolverFault::Mode;
    using PathError = persistence::ErrorCode;
    struct Scenario {
        Mode mode;
        FailureCategory category;
        BuildErrorCode buildCode;
        std::optional<PathError> pathCode;
        QString cause;
    };
    const Scenario scenarios[]{
        {Mode::ReparsePoint, FailureCategory::InvalidInput, BuildErrorCode::CacheIo,
            PathError::InvalidReference, QStringLiteral("Dataset path crosses a reparse point")},
        {Mode::AccessDenied, FailureCategory::ResourceUnavailable, BuildErrorCode::CacheIo,
            PathError::FileIO, QStringLiteral("Cannot inspect dataset path (Win32 5)")},
        {Mode::MissingLeaf, FailureCategory::ResourceUnavailable, BuildErrorCode::MissingCache,
            {}, QStringLiteral("Point Cache is missing")}
    };
    QStringList retainedAttempts{attemptName(retained)};
    for (const auto &scenario : scenarios) {
        SCOPED_TRACE(scenario.cause.toStdString());
        const auto checkDetail = [&](const QString &detail) {
            auto reason = QDir::fromNativeSeparators(detail);
            EXPECT_TRUE(reason.contains(sourcePath, Qt::CaseInsensitive)) << detail.toStdString();
            reason.remove(sourcePath, Qt::CaseInsensitive);
            EXPECT_TRUE(reason.contains(scenario.cause, Qt::CaseInsensitive)) << detail.toStdString();
        };
        const auto checkDiagnostics = [&](const OperationFailure &failure) {
            EXPECT_EQ(failure.reason, FailureReason::DensityBuildFailed);
            EXPECT_EQ(failure.category, scenario.category);
            EXPECT_EQ(failure.phase, OperationPhase::Preparing);
            EXPECT_FALSE(failure.densityDirectoryCleanupError);
            EXPECT_FALSE(failure.densityCleanupError);
            ASSERT_TRUE(failure.densityError);
            const auto &buildError = *failure.densityError;
            EXPECT_EQ(buildError.phase, BuildPhase::Prepare);
            EXPECT_EQ(buildError.code, scenario.buildCode);
            {
                SCOPED_TRACE("Build detail");
                checkDetail(buildError.detail);
            }
            ASSERT_TRUE(buildError.cacheError);
            const auto &readerError = *buildError.cacheError;
            EXPECT_EQ(readerError.code, cache::ErrorCode::OpenFailed);
            EXPECT_EQ(readerError.phase, cache::Phase::CacheRead);
            EXPECT_EQ(readerError.operation, cache::Operation::Open);
            EXPECT_EQ(readerError.deviceCode, QFileDevice::NoError);
            EXPECT_FALSE(readerError.offset);
            {
                SCOPED_TRACE("Reader detail");
                checkDetail(readerError.detail);
            }
            ASSERT_EQ(bool(failure.densityPathError), bool(scenario.pathCode));
            if (scenario.pathCode) {
                EXPECT_EQ(failure.densityPathError->code, *scenario.pathCode);
                EXPECT_EQ(failure.densityPathError->field, QStringLiteral("path"));
                EXPECT_TRUE(failure.densityPathError->detail.contains(scenario.cause, Qt::CaseInsensitive));
            }
        };

        {
            RepeatedResolverFault fault(runner_, sourcePath, scenario.mode);
            ASSERT_TRUE(begin(work()));
            ASSERT_TRUE(awaitReady());
            {
                SCOPED_TRACE("Ready");
                const auto lease = runner_.leaseReady(id_);
                ASSERT_TRUE(lease);
                EXPECT_EQ(lease.outcome().status, WorkerStatus::Failed);
                EXPECT_FALSE(lease.outcome().density);
                EXPECT_FALSE(lease.outcome().product);
                checkDiagnostics(lease.outcome().failure);
                ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
            }
            ASSERT_TRUE(finish());
            ASSERT_TRUE(terminal_);
            {
                SCOPED_TRACE("released");
                EXPECT_EQ(terminal_->status, WorkerStatus::Failed);
                EXPECT_FALSE(terminal_->cleanupWarning);
                checkDiagnostics(terminal_->failure);
            }
            EXPECT_EQ(fault.observations, 2u);
            EXPECT_EQ(fault.prepareReports, 2u);
            EXPECT_TRUE(fault.leaseHeld);
            EXPECT_FALSE(fault.sawScan);
        }
        expectPreserved(retainedAttempts);
        EXPECT_EQ(digest(retained), retainedDigest);
        EXPECT_EQ(observeIdentity(), identity);
        EXPECT_EQ(digest(sourcePath), sourceDigest_);
        const auto retried = acceptFixture(work());
        ASSERT_FALSE(retried.isEmpty());
        EXPECT_FALSE(retainedAttempts.contains(attemptName(retried)));
        expectFixtureCounts(retried);
        retainedAttempts.append(attemptName(retried));
        expectPreserved(retainedAttempts);
    }
    expectFixtureCounts(retained);
}

TEST_F(DensityBuildOperation, SecondResolverFailuresIdentifyDatasetBeforeScanAndAllowRetry)
{
    const auto sourceRoot = QFileInfo(project()).canonicalFilePath();
    ASSERT_FALSE(sourceRoot.isEmpty());
    expectSecondResolverFailures(sourceRoot);
}

TEST_F(DensityBuildOperation, SecondResolverFailuresPreserveFullLongPathAndCause)
{
    constexpr qsizetype bindingLength = 244;
    const auto areaRoot = QFileInfo(area_.path()).canonicalFilePath();
    ASSERT_FALSE(areaRoot.isEmpty());
    const auto padding = bindingLength - areaRoot.size() - relativePath().size() - 2;
    ASSERT_GT(padding, 0);
    const auto sourceRoot = QDir(areaRoot).filePath(QString(padding, QLatin1Char('r')));
    const auto sourcePath = QDir(sourceRoot).filePath(relativePath());
    ASSERT_EQ(sourcePath.size(), bindingLength);
    ASSERT_TRUE(QDir().mkpath(QFileInfo(sourcePath).absolutePath()));
    ASSERT_TRUE(QFile::copy(cachePath(), sourcePath));
    expectSecondResolverFailures(sourceRoot);
}

TEST_F(DensityBuildOperation, RetargetedProjectRootReportsMissingCacheAfterLease)
{
    // The full path fits Win32, but the path and diagnostic text exceed 256 code units.
    constexpr qsizetype bindingLength = 244;
    const auto aliasLength = bindingLength - area_.path().size() - relativePath().size() - 2;
    ASSERT_GT(aliasLength, 0);
    const auto alias = area_.filePath(QString(aliasLength, QLatin1Char('a')));
    const auto otherRoot = area_.filePath(QStringLiteral("retarget"));
    const auto bindingPath = QDir(alias).filePath(relativePath());
    const auto missingPath = QDir(otherRoot).filePath(relativePath());
    ASSERT_TRUE(QDir().mkpath(QFileInfo(missingPath).absolutePath()));
    const auto nativeAlias = QDir::toNativeSeparators(alias).toStdWString();
    const auto physicalCache = cachePath();
    const auto nativeCache = QDir::toNativeSeparators(physicalCache).toStdWString();
    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const auto openPhysicalCache = [&](DWORD access) {
        return CreateFileW(nativeCache.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr);
    };
    const auto observeIdentity = [&]() -> std::optional<persistence::DatasetFileIdentity> {
        const auto handle = openPhysicalCache(GENERIC_READ);
        if (handle == INVALID_HANDLE_VALUE) return {};
        const auto close = qScopeGuard([handle] { CloseHandle(handle); });
        const auto observed = persistence::observeDatasetFileIdentity(handle);
        if (!observed) return {};
        return observed.value();
    };
    const auto identity = observeIdentity();
    ASSERT_TRUE(identity);
    const auto location = std::make_shared<const DatasetLocation>(DatasetLocation{
        "density-operation-test", alias.toStdWString(), relativePath().toStdWString()});
    const auto work = [&] {
        return densityBuildWork(location, metadata_, identity, root(), applicationDensityBuildLimits());
    };
    unsigned prepares = 0;
    bool sawScan = false;
    QString attempt;
    QString openCause;
    int deviceCode = QFileDevice::NoError;
    QString retained;
    const auto restoreFixture = qScopeGuard([&] {
        if (runner_.busy()) runner_.drain();
        if (!RemoveDirectoryW(nativeAlias.c_str())) {
            const auto code = GetLastError();
            EXPECT_TRUE(code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) << code;
        }
    });
    ASSERT_TRUE(createDirectoryJunction(alias, project()));
    retained = acceptFixture(work());
    ASSERT_FALSE(retained.isEmpty());
    const auto retainedDigest = digest(retained);
    ASSERT_EQ(retainedDigest.size(), 32);

    OperationRunnerTestAccess::afterProgress(runner_, [&](const OperationProgress &progress) {
        if (progress.phase == OperationPhase::DensityScan) sawScan = true;
        if (progress.phase != OperationPhase::Preparing || ++prepares != 2) return;
        auto current = entries(root());
        current.removeAll(QString::fromLatin1(neighborName));
        current.removeAll(attemptName(retained));
        ASSERT_EQ(current.size(), 1);
        attempt = QDir(root()).filePath(current.front());
        EXPECT_TRUE(QFileInfo(attempt).isDir());
        ASSERT_TRUE(RemoveDirectoryW(nativeAlias.c_str()));
        ASSERT_TRUE(createDirectoryJunction(alias, otherRoot));

        const auto writable = openPhysicalCache(GENERIC_WRITE);
        if (writable == INVALID_HANDLE_VALUE) EXPECT_EQ(GetLastError(), ERROR_SHARING_VIOLATION);
        else {
            CloseHandle(writable);
            ADD_FAILURE() << "The original cache is writable during preparation";
        }
        EXPECT_EQ(observeIdentity(), identity);
        const auto resolved = persistence::resolveDatasetPath(alias, relativePath());
        ASSERT_TRUE(resolved);
        EXPECT_FALSE(resolved.value().exists);
        QFile unavailable(bindingPath);
        ASSERT_FALSE(unavailable.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
        openCause = QDir::fromNativeSeparators(unavailable.errorString());
        deviceCode = unavailable.error();
    });
    const auto checkDetail = [&](const QString &detail) {
        auto reason = QDir::fromNativeSeparators(detail);
        EXPECT_TRUE(reason.contains(bindingPath, Qt::CaseInsensitive)
            || reason.contains(missingPath, Qt::CaseInsensitive)) << detail.toStdString();
        for (const auto &path : {physicalCache, bindingPath, missingPath})
            reason.remove(path, Qt::CaseInsensitive);
        EXPECT_FALSE(openCause.isEmpty());
        EXPECT_TRUE(reason.contains(openCause)) << detail.toStdString();
    };
    const auto checkFailure = [&](const OperationFailure &failure) {
        EXPECT_EQ(failure.reason, FailureReason::DensityBuildFailed);
        EXPECT_EQ(failure.category, FailureCategory::ResourceUnavailable);
        EXPECT_EQ(failure.phase, OperationPhase::Preparing);
        EXPECT_FALSE(failure.densityPathError);
        EXPECT_FALSE(failure.densityDirectoryCleanupError);
        EXPECT_FALSE(failure.densityCleanupError);
        ASSERT_TRUE(failure.densityError);
        const auto &buildError = *failure.densityError;
        EXPECT_EQ(buildError.phase, BuildPhase::Prepare);
        EXPECT_EQ(buildError.code, BuildErrorCode::MissingCache);
        {
            SCOPED_TRACE("Build detail");
            checkDetail(buildError.detail);
        }
        ASSERT_TRUE(buildError.cacheError);
        const auto &readerError = *buildError.cacheError;
        EXPECT_EQ(readerError.phase, cache::Phase::CacheRead);
        EXPECT_EQ(readerError.operation, cache::Operation::Open);
        EXPECT_EQ(readerError.code, cache::ErrorCode::OpenFailed);
        EXPECT_NE(deviceCode, QFileDevice::NoError);
        EXPECT_EQ(readerError.deviceCode, deviceCode);
        {
            SCOPED_TRACE("Reader detail");
            checkDetail(readerError.detail);
        }
    };

    ASSERT_TRUE(begin(work()));
    ASSERT_TRUE(awaitReady());
    {
        SCOPED_TRACE("Ready");
        const auto lease = runner_.leaseReady(id_);
        ASSERT_TRUE(lease);
        EXPECT_EQ(lease.outcome().status, WorkerStatus::Failed);
        EXPECT_FALSE(lease.outcome().density);
        EXPECT_FALSE(lease.outcome().product);
        checkFailure(lease.outcome().failure);
        ASSERT_TRUE(runner_.decide(id_, PublicationDecision::Discard));
    }
    ASSERT_TRUE(finish());
    ASSERT_TRUE(terminal_);
    {
        SCOPED_TRACE("released");
        EXPECT_EQ(terminal_->status, WorkerStatus::Failed);
        EXPECT_FALSE(terminal_->cleanupWarning);
        checkFailure(terminal_->failure);
    }
    EXPECT_EQ(prepares, 2u);
    EXPECT_FALSE(sawScan);
    EXPECT_FALSE(attempt.isEmpty());
    EXPECT_FALSE(QFileInfo::exists(attempt));
    EXPECT_FALSE(QFileInfo::exists(missingPath));
    EXPECT_EQ(observeIdentity(), identity);
    EXPECT_EQ(digest(retained), retainedDigest);
    expectFixtureCounts(retained);
    expectPreserved({attemptName(retained)});

    ASSERT_TRUE(RemoveDirectoryW(nativeAlias.c_str()));
    ASSERT_TRUE(createDirectoryJunction(alias, project()));
    const auto retried = acceptFixture(work());
    ASSERT_FALSE(retried.isEmpty());
    EXPECT_NE(retried, retained);
    expectFixtureCounts(retried);
    expectFixtureCounts(retained);
    EXPECT_EQ(digest(retained), retainedDigest);
    EXPECT_EQ(observeIdentity(), identity);
    expectPreserved({attemptName(retained), attemptName(retried)});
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
    ASSERT_TRUE(createDirectoryJunction(inside, outside));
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

#include "cache/windows_file_name.h"
#include "density/density_build.h"
#include "io/asc_xyz_importer.h"
#include "persistence/save_transaction_v2.h"
#include "persistence/save_transaction_v2_test_access.h"
#include "project_state_test_access.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QtEndian>
#include <gtest/gtest.h>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {

using namespace cadcontour;
using namespace cadcontour::persistence;
using Ready = std::unique_ptr<SaveTransactionV2>;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr ManifestLimits manifestLimits{mib, 4096, 32};
constexpr density::TileBudgets tileLimits{4 * mib, 4 * mib, 64 * mib};
constexpr OpenV2Limits openLimits{manifestLimits, {4 * mib, 0, 2}, tileLimits, 0};
constexpr SaveV2Limits saveLimits{{manifestLimits, {8 * mib, 0, 32}, tileLimits, 0}, 32 * mib, 128 * mib, 32};
constexpr density::BuildLimits buildLimits{32 * mib, 4 * mib, 4 * mib, 4 * mib,
    8 * mib, 64 * mib, 128 * mib, 128 * mib, 0, 2, 3, 32};
constexpr double futureCell = 0x1.999999999999bp-4;
constexpr auto points = "-1.5 -3.25 0\n-1.5 -3.25 0\n255 -3.25 0\n-1.5 253.25 0\n"
                        "254.5 -2.25 0\n254.25 -2.5 0\n";

template<class Id> Id newId()
{
    const auto bytes = QUuid::createUuid().toRfc4122();
    Id id;
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return id;
}

bool writeBytes(const QString &path, QByteArrayView data)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        && file.write(data.data(), data.size()) == data.size() && file.flush();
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

QByteArray sha256(QByteArrayView data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha256); }

QString pathOf(const std::filesystem::path &path) { return QString::fromStdWString(path.wstring()); }
QString densityPath(const DensityBinding &binding) { return QDir(binding.root).filePath(binding.relativePath); }

template<class T> testing::AssertionResult manifestSuccess(const Result<T> &result)
{
    if (result) return testing::AssertionSuccess();
    return testing::AssertionFailure() << result.error().field.toStdString() << ": "
                                      << result.error().detail.toStdString();
}

template<class Outcome> Ready takeReady(Outcome &outcome)
{
    if (auto *transaction = std::get_if<Ready>(&outcome)) return std::move(*transaction);
    if (const auto *failure = std::get_if<SaveErrorV2>(&outcome)) {
        ADD_FAILURE() << "Save phase " << int(failure->error.phase) << " code " << int(failure->error.code)
                      << " native " << failure->error.systemCode << ": " << failure->error.detail.data();
    } else {
        ADD_FAILURE() << "Unexpected partial Save As proposal";
    }
    return {};
}

HANDLE openNative(const QString &path, DWORD access, DWORD share)
{
    return CreateFileW(cache::file::nativeWindowsPath(path).c_str(), access, share,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void observeReadDeniedIdentity(const QString &path, DatasetFileIdentity &identity)
{
    const auto read = openNative(path, GENERIC_READ, FILE_SHARE_READ);
    const auto readError = GetLastError();
    const auto closeRead = qScopeGuard([&] { if (read != INVALID_HANDLE_VALUE) CloseHandle(read); });
    ASSERT_EQ(read, INVALID_HANDLE_VALUE);
    ASSERT_EQ(readError, ERROR_SHARING_VIOLATION);
    const auto attributes = openNative(path, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    const auto attributeError = GetLastError();
    ASSERT_NE(attributes, INVALID_HANDLE_VALUE) << attributeError;
    const auto closeAttributes = qScopeGuard([&] { CloseHandle(attributes); });
    const auto observed = observeDatasetFileIdentity(attributes);
    ASSERT_TRUE(manifestSuccess(observed));
    identity = observed.value();
}

void expectWriteAndDeleteDenied(const QString &path)
{
    for (const DWORD access : {DWORD(GENERIC_WRITE), DWORD(DELETE)}) {
        const auto handle = openNative(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        const auto code = GetLastError();
        EXPECT_EQ(handle, INVALID_HANDLE_VALUE) << path.toStdString();
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        EXPECT_EQ(code, ERROR_SHARING_VIOLATION);
    }
}

void expectUnleased(const QString &path)
{
    const auto handle = openNative(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0);
    const auto code = GetLastError();
    ASSERT_NE(handle, INVALID_HANDLE_VALUE) << path.toStdString() << " Win32 " << code;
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

class SaveV2 : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(area_.isValid());
        ASSERT_TRUE(QDir().mkpath(area_.filePath(QStringLiteral("исходный кэш"))));
        cacheRoot_ = area_.filePath(QStringLiteral("исходный кэш"));
        source_ = QDir(cacheRoot_).filePath(QStringLiteral("исходные точки.xyz"));
        cachePath_ = QDir(cacheRoot_).filePath(QStringLiteral("imported.pc2dcache"));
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

    void addMap(double cell)
    {
        const auto root = area_.filePath(QStringLiteral("попытка Build %1").arg(entries_.size()));
        ASSERT_TRUE(QDir().mkpath(root));
        const auto relative = QStringLiteral("active.pc2ddensity");
        const auto path = QDir(root).filePath(relative);
        auto built = density::buildDensityMap({cachePath_, metadata_, cell, root, path, buildLimits});
        const auto *error = std::get_if<density::BuildError>(&built);
        ASSERT_EQ(error, nullptr) << (error ? error->detail.toStdString() : "");
        auto &product = std::get<density::BuildProduct>(built);
        const auto id = newId<DensityMapId>();
        entries_.push_back({std::make_shared<DensityMapDescription>(DensityMapDescription{id,
            path.toStdWString(), product.grid, dataset_, DensityBuildMethod::C1, density::tileFormatVersion,
            density::tileSide, density::constructionGroupSide, product.fingerprint}), {}});
        sources_.push_back({id, {QFileInfo(root).canonicalFilePath(), relative, density::tileFormatVersion,
            density::tileSide, {product.grid.width(), product.grid.height()}, product.fingerprint}, {}});
        product.file.releaseToOwner();
    }

    QString target(const QString &directory = QStringLiteral("сохранённый проект")) const
    { return area_.filePath(directory + QStringLiteral("/деталь.pc2dproj")); }

    SaveInputV2 input(const QString &path, std::optional<std::size_t> active = {},
                      double cell = futureCell) const
    {
        ProjectState state(1, projectId_, dataset_, cell);
        ProjectStateTestAccess::setDensityMaps(state, entries_);
        auto captured = captureSnapshotV2(state, capturedStorage_, capturedSnapshot_, manifestLimits);
        if (!captured) {
            ADD_FAILURE() << captured.error().detail.toStdString();
            return {};
        }
        if (active) captured.value().activeDensityMapId = entries_.at(*active).description->id;
        return {std::move(captured.value()), dataset_, {}, sources_, path, {}, false, contextId_, {}, saveLimits};
    }

    SaveInputV2 repeat(const std::shared_ptr<const SavedProjectV2> &prior,
                       std::optional<std::size_t> active = {}, double cell = futureCell) const
    {
        auto next = input(prior->manifestPath, active, cell);
        next.previous = prior;
        next.pointCache = prior->pointCache;
        next.pointCacheIdentity = prior->pointCacheIdentity;
        for (std::size_t i = 0; i < prior->density.size(); ++i) next.density.at(i) = prior->density.at(i);
        return next;
    }

    SaveInputV2 repeatFromOtherRoot(const std::shared_ptr<const SavedProjectV2> &prior,
                                    const SavedProjectV2 &working, double cell) const
    {
        auto next = input(prior->manifestPath, 0, cell);
        next.previous = prior;
        next.pointCache = working.pointCache;
        next.pointCacheIdentity = working.pointCacheIdentity;
        next.density = working.density;
        next.usePublishedBindings = true;
        return next;
    }

    SaveCommitResultV2 publish(SaveInputV2 request) const
    {
        auto outcome = SaveTransactionV2::prepare(std::move(request));
        auto ready = takeReady(outcome);
        if (!ready) return {};
        return ready->commit(true);
    }

    QString mapSource(std::size_t index) const { return densityPath(sources_.at(index).binding); }

    void verifyAllOmittedDataConflict(bool createFileAtCommit);

    void verifyC1PrepareCancellation(const QString &action, bool saveAs)
    {
        ASSERT_NO_FATAL_FAILURE(addMap(1));
        auto outcome = SaveTransactionV2::prepare(input(target(), 0));
        auto first = takeReady(outcome);
        ASSERT_TRUE(first);
        const auto initial = first->prepared();
        ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
        first.reset();

        const auto path = saveAs ? target(QStringLiteral("C1 cancellation Save As")) : initial->manifestPath;
        QProcess child;
        child.start(QString::fromUtf8(SAVE_V2_CRASH_PROBE_EXE), {action, initial->manifestPath, path});
        ASSERT_TRUE(child.waitForStarted()) << child.errorString().toStdString();
        ASSERT_TRUE(child.waitForFinished(8000)) << child.errorString().toStdString();
        const auto diagnostics = child.readAllStandardError();
        SCOPED_TRACE(diagnostics.toStdString());
        ASSERT_TRUE(diagnostics.contains("C1 lease checkpoint: native=32"));
        ASSERT_EQ(child.exitStatus(), QProcess::NormalExit);
        ASSERT_EQ(child.exitCode(), 0);

        const auto loaded = loadProjectV2(path, openLimits);
        ASSERT_TRUE(manifestSuccess(loaded));
        EXPECT_EQ(loaded.value().snapshot.project.cell, 0.875);
        EXPECT_EQ(loaded.value().pointCache.cacheId, metadata_.id);
        EXPECT_NE(loaded.value().snapshot.project.snapshotId, initial->snapshot.project.snapshotId);
    }

    QTemporaryDir area_;
    QString cacheRoot_, source_, cachePath_;
    cache::CacheMetadata metadata_;
    ImportedDataset dataset_;
    std::vector<DensityMapEntry> entries_;
    std::vector<SaveDensitySource> sources_;
    ProjectId projectId_ = newId<ProjectId>();
    QUuid capturedStorage_ = QUuid::createUuid(), capturedSnapshot_ = QUuid::createUuid();
    QUuid contextId_ = QUuid::createUuid();
};

void expect257Counts(const DensityBinding &binding)
{
    auto opened = openDensityReader(binding, tileLimits);
    ASSERT_TRUE(manifestSuccess(opened));
    ASSERT_TRUE(opened.value().reader);
    auto &reader = *opened.value().reader;
    EXPECT_EQ(reader.dimensions(), (density::TileDimensions{257, 257}));
    const std::array keys{density::TileKey{0, 0}, density::TileKey{1, 0}, density::TileKey{0, 1}};
    ASSERT_EQ(reader.storedTileCount(), keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) EXPECT_EQ(reader.storedKey(i), keys[i]);

    std::vector<std::uint64_t> expected(density::tileSide * density::tileSide);
    expected[0] = 2;
    expected[255] = 1;
    const auto interior = reader.read(keys[0]);
    ASSERT_TRUE(std::holds_alternative<density::TileCounts>(interior));
    EXPECT_EQ(std::get<density::TileCounts>(interior).counts, expected);
    for (std::size_t i = 1; i < keys.size(); ++i) {
        auto edge = reader.read(keys[i]);
        ASSERT_TRUE(std::holds_alternative<density::TileCounts>(edge));
        std::vector<std::uint64_t> edgeExpected(density::tileSide);
        edgeExpected[0] = 1;
        if (i == 1) edgeExpected[1] = 1;
        EXPECT_EQ(std::get<density::TileCounts>(edge).counts, edgeExpected);
    }
    const auto readCalls = reader.metrics().payloadCalls;
    auto absent = reader.read({1, 1});
    ASSERT_TRUE(std::holds_alternative<density::TileCounts>(absent));
    EXPECT_EQ(std::get<density::TileCounts>(absent).counts, std::vector<std::uint64_t>{0});
    EXPECT_EQ(reader.metrics().payloadCalls, readCalls);
}

constexpr qsizetype manifestReadbackChunk = 4096;

QStringList saveDirectoryInventory(const QString &manifest)
{
    const QDir root(QFileInfo(manifest).absolutePath());
    QDirIterator entries(root.path(), QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
        QDirIterator::Subdirectories);
    QStringList names;
    while (entries.hasNext()) names.push_back(root.relativeFilePath(entries.next()));
    names.sort();
    return names;
}

qint64 expectManifestWriteFault(SaveInputV2 request, QByteArrayView token, QByteArrayView alteredToken,
                               bool lastPartialChunk = false)
{
    EXPECT_EQ(token.size(), alteredToken.size());
    SavePhase phase = SavePhase::Target;
    int manifestWrites = 0;
    qsizetype tokenOffset = -1;
    qint64 requestedBytes = 0;
    qint64 writtenBytes = 0;
    SaveTransactionV2TestAccess::Hooks hooks;
    hooks.phase = [&](SavePhase next) { phase = next; };
    hooks.write = [&](QIODevice &device, const char *data, qint64 size) {
        if (phase != SavePhase::ManifestWrite) return device.write(data, size);
        ++manifestWrites;
        requestedBytes = size;
        QByteArray altered(data, size);
        tokenOffset = altered.indexOf(token);
        EXPECT_GE(tokenOffset, 0);
        if (tokenOffset >= 0) {
            EXPECT_EQ(altered.lastIndexOf(token), tokenOffset);
            std::copy(alteredToken.begin(), alteredToken.end(), altered.begin() + tokenOffset);
        }
        writtenBytes = device.write(altered);
        return writtenBytes;
    };
    auto outcome = SaveTransactionV2TestAccess::prepare(std::move(request), {}, std::move(hooks));
    EXPECT_EQ(manifestWrites, 1);
    EXPECT_GT(requestedBytes, 0);
    EXPECT_EQ(writtenBytes, requestedBytes);
    if (lastPartialChunk) {
        EXPECT_GE(tokenOffset, manifestReadbackChunk);
        EXPECT_NE(requestedBytes % manifestReadbackChunk, 0);
        EXPECT_EQ(tokenOffset / manifestReadbackChunk, (requestedBytes - 1) / manifestReadbackChunk);
    }
    const auto *failed = std::get_if<SaveErrorV2>(&outcome);
    EXPECT_NE(failed, nullptr) << "Inexact staging bytes must prevent Ready";
    if (failed) {
        EXPECT_EQ(failed->error.code, SaveErrorCode::FileIO);
        EXPECT_EQ(failed->error.phase, SavePhase::ManifestWrite);
        EXPECT_TRUE(QByteArray(failed->error.detail.data()).contains("stag"));
        EXPECT_FALSE(failed->dataset);
        EXPECT_FALSE(failed->unavailable);
    }
    return writtenBytes;
}

TEST_F(SaveV2, FirstSaveCopiesMixedRootsAndOpensTheMovedProject)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    const auto expected = input(target(), 1);
    const std::array sources{cachePath_, mapSource(0), mapSource(1), mapSource(2)};
    std::array<bool, sources.size()> checkedLeases{};
    SaveTransactionV2TestAccess::Hooks hooks;
    hooks.phase = [&](SavePhase phase) {
        if (phase != SavePhase::CopyRead) return;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (checkedLeases[i]) continue;
            const auto handle = openNative(sources[i], GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            const auto code = GetLastError();
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
                continue;
            }
            EXPECT_EQ(code, ERROR_SHARING_VIOLATION);
            ASSERT_NO_FATAL_FAILURE(expectWriteAndDeleteDenied(sources[i]));
            checkedLeases[i] = true;
        }
    };
    auto outcome = SaveTransactionV2TestAccess::prepare(expected, {}, std::move(hooks));
    auto transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    EXPECT_TRUE(std::ranges::all_of(checkedLeases, [](bool held) { return held; }));
    const auto capture = transaction->prepared();
    EXPECT_FALSE(QFileInfo::exists(capture->manifestPath));
    EXPECT_NE(capture->snapshot.project.storageId, expected.snapshot.project.storageId);
    EXPECT_NE(capture->snapshot.project.snapshotId, expected.snapshot.project.snapshotId);
    ASSERT_EQ(capture->density.size(), 3u);
    EXPECT_EQ(readBytes(densityPath(capture->density[0].binding)), readBytes(densityPath(capture->density[1].binding)));
    EXPECT_NE(capture->density[0].id, capture->density[1].id);
    expectWriteAndDeleteDenied(pathOf(capture->pointCache.cachePath()));
    for (const auto &map : capture->density) expectWriteAndDeleteDenied(densityPath(map.binding));

    auto concurrent = SaveTransactionV2::prepare(expected);
    const auto *blocked = std::get_if<SaveErrorV2>(&concurrent);
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(blocked->error.code, SaveErrorCode::Locked);

    const auto receipt = transaction->commit(true);
    EXPECT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_FALSE(receipt.error);
    EXPECT_FALSE(receipt.cleanupWarning);
    EXPECT_EQ(receipt.evidence, capture);
    transaction.reset();
    EXPECT_EQ(sha256(readBytes(capture->manifestPath)), capture->manifestDigest);
    EXPECT_EQ(sha256(readBytes(pathOf(capture->pointCache.cachePath()))), sha256(readBytes(cachePath_)));
    for (std::size_t i = 0; i < capture->density.size(); ++i) {
        EXPECT_EQ(sha256(readBytes(densityPath(capture->density[i].binding))), sha256(readBytes(mapSource(i))));
        expectUnleased(densityPath(capture->density[i].binding));
    }
    expectUnleased(pathOf(capture->pointCache.cachePath()));
    const auto originalDirectory = QFileInfo(capture->manifestPath).absolutePath();
    const auto moved = target(QStringLiteral("перенесённый проект"));
    ASSERT_TRUE(QDir().rename(originalDirectory, QFileInfo(moved).absolutePath()));
    const auto reopened = loadProjectV2(moved, openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    const auto &actual = reopened.value();
    EXPECT_EQ(actual.snapshot.project.projectId, projectId_);
    EXPECT_EQ(actual.snapshot.project.pointCacheId, metadata_.id);
    EXPECT_EQ(actual.snapshot.project.snapshotId, capture->snapshot.project.snapshotId);
    EXPECT_EQ(actual.snapshot.activeDensityMapId, entries_[1].description->id);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(actual.snapshot.project.cell), std::bit_cast<std::uint64_t>(futureCell));
    EXPECT_EQ(actual.pointCache.sourcePath, dataset_.sourcePath);
    EXPECT_EQ(actual.pointCache.sourceBytes, dataset_.sourceBytes);
    EXPECT_EQ(actual.pointCache.sourceLines, dataset_.sourceLines);
    EXPECT_EQ(actual.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_EQ(actual.densityMaps.size(), entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        EXPECT_EQ(actual.densityMaps[i].id, entries_[i].description->id);
        EXPECT_EQ(actual.densityMaps[i].grid.cell(), entries_[i].description->grid.cell());
        EXPECT_EQ(actual.densityMaps[i].availability.access, DatasetAccess::AvailableLimited);
        EXPECT_EQ(actual.densityMaps[i].binding.fingerprint, sources_[i].binding.fingerprint);
        EXPECT_TRUE(densityPath(actual.densityMaps[i].binding).startsWith(QFileInfo(moved).absolutePath()));
    }
    EXPECT_FALSE(QFileInfo::exists(source_));
    ASSERT_NO_FATAL_FAILURE(expect257Counts(actual.densityMaps[0].binding));
    ASSERT_NO_FATAL_FAILURE(expect257Counts(actual.densityMaps[1].binding));
    const auto legacy = loadProject(moved, manifestLimits, openLimits.pointCache);
    ASSERT_FALSE(legacy);
    EXPECT_EQ(legacy.error().code, ErrorCode::UnsupportedVersion);
}

TEST_F(SaveV2, MetadataRepeatReusesBothDatasetKindsAndAppendCopiesOnlyTheNewMap)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    auto outcome = SaveTransactionV2::prepare(input(target(), 1));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();

    auto next = repeat(initial, 1, 0x1.0000000000001p-1);
    next.saveAs = true;
    next.targetPath = QFileInfo(next.targetPath).absolutePath() + QStringLiteral("/./деталь.pc2dproj");
    outcome = SaveTransactionV2::prepare(next);
    auto metadata = takeReady(outcome);
    ASSERT_TRUE(metadata);
    const auto current = metadata->prepared();
    EXPECT_EQ(current->snapshot.project.storageId, initial->snapshot.project.storageId);
    EXPECT_NE(current->snapshot.project.snapshotId, initial->snapshot.project.snapshotId);
    EXPECT_EQ(current->snapshot.activeDensityMapId, initial->snapshot.activeDensityMapId);
    EXPECT_EQ(current->pointCacheIdentity, initial->pointCacheIdentity);
    for (std::size_t i = 0; i < current->density.size(); ++i)
        EXPECT_EQ(current->density[i].identity, initial->density[i].identity);
    const auto repeatReceipt = metadata->commit(true);
    ASSERT_EQ(repeatReceipt.publication, SavePublication::Persisted);
    EXPECT_GT(repeatReceipt.metrics.pointCache.probeReadBytes, 0u);
    EXPECT_GT(repeatReceipt.metrics.density.probeReadBytes, 0u);
    for (const auto &metrics : {repeatReceipt.metrics.pointCache, repeatReceipt.metrics.density}) {
        EXPECT_EQ(metrics.copies, 0u);
        EXPECT_EQ(metrics.copyReadBytes, 0u);
        EXPECT_EQ(metrics.copyWriteBytes, 0u);
        EXPECT_EQ(metrics.verifyReadBytes, 0u);
        EXPECT_EQ(metrics.decodedKeys, 0u);
        EXPECT_EQ(metrics.pointPages, 0u);
    }
    metadata.reset();

    auto alias = repeat(current, 1);
    alias.saveAs = true;
    alias.targetPath = QFileInfo(alias.targetPath).absolutePath() + QStringLiteral("/another.pc2dproj");
    outcome = SaveTransactionV2::prepare(alias);
    const auto *collision = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(collision, nullptr);
    EXPECT_EQ(collision->error.code, SaveErrorCode::Conflict);

    ASSERT_NO_FATAL_FAILURE(addMap(0.5));
    outcome = SaveTransactionV2::prepare(repeat(current, 1));
    auto append = takeReady(outcome);
    ASSERT_TRUE(append);
    const auto last = append->prepared();
    ASSERT_EQ(last->density.size(), 3u);
    EXPECT_EQ(last->density[0].identity, current->density[0].identity);
    EXPECT_EQ(last->density[1].identity, current->density[1].identity);
    EXPECT_EQ(last->snapshot.activeDensityMapId, current->snapshot.activeDensityMapId);
    const auto appended = append->commit(true);
    ASSERT_EQ(appended.publication, SavePublication::Persisted);
    EXPECT_EQ(appended.metrics.pointCache.copyWriteBytes, 0u);
    EXPECT_EQ(appended.metrics.density.copies, 1u);
    EXPECT_EQ(appended.metrics.density.copyWriteBytes, sources_[2].binding.fingerprint.fileSize);
    EXPECT_GT(appended.metrics.density.decodedKeys, 0u);
    append.reset();
    const auto reopened = loadProjectV2(last->manifestPath, openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    ASSERT_EQ(reopened.value().densityMaps.size(), 3u);
    EXPECT_EQ(readBytes(densityPath(reopened.value().densityMaps[2].binding)), readBytes(mapSource(2)));
}

TEST_F(SaveV2, ReplacementManifestRejectsInexactReadbackAndRetries)
{
    // Source provenance is metadata. Pad it to exercise the final partial readback chunk.
    std::wstring paddedSource = L"C:\\";
    const std::wstring directory(128, L'a');
    for (int i = 0; i < 32; ++i) paddedSource.append(directory).push_back(L'\\');
    dataset_.sourcePath = paddedSource.append(L"readback-tail.xyz");
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto outcome = SaveTransactionV2::prepare(input(target(), 0, 0.25));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    const auto initialReceipt = first->commit(true);
    ASSERT_EQ(initialReceipt.publication, SavePublication::Persisted);
    ASSERT_EQ(initialReceipt.evidence, initial);
    first.reset();

    const auto previousManifest = readBytes(initial->manifestPath);
    ASSERT_EQ(sha256(previousManifest), initial->manifestDigest);
    const auto inventory = saveDirectoryInventory(initial->manifestPath);
    ASSERT_FALSE(inventory.empty());
    ASSERT_EQ(initial->density.size(), 1u);
    const std::array datasets{cachePath_, mapSource(0), pathOf(initial->pointCache.cachePath()),
        densityPath(initial->density[0].binding)};
    std::array<QByteArray, datasets.size()> originalBytes;
    std::ranges::transform(datasets, originalBytes.begin(), readBytes);
    const auto expectOriginal = [&] {
        EXPECT_EQ(readBytes(initial->manifestPath), previousManifest);
        EXPECT_EQ(saveDirectoryInventory(initial->manifestPath), inventory);
        for (std::size_t i = 0; i < datasets.size(); ++i) {
            EXPECT_EQ(readBytes(datasets[i]), originalBytes[i]);
            expectUnleased(datasets[i]);
        }
    };

    const auto readbackBytes = expectManifestWriteFault(repeat(initial, 0, 0.5), R"("cell": "0.5")", R"("cell": "0.6")");
    ASSERT_GT(readbackBytes, manifestReadbackChunk);
    expectOriginal();
    EXPECT_EQ(expectManifestWriteFault(repeat(initial, 0, 0.5), "readback-tail.xyz", "readback-tale.xyz", true),
        readbackBytes);
    expectOriginal();

    bool manifestWritten = false;
    int afterWritePolls = 0;
    SaveTransactionV2TestAccess::Hooks hooks;
    SavePhase phase = SavePhase::Target;
    hooks.phase = [&](SavePhase next) { phase = next; };
    hooks.write = [&](QIODevice &device, const char *data, qint64 bytes) {
        const auto written = device.write(data, bytes);
        if (phase == SavePhase::ManifestWrite) manifestWritten = written == bytes;
        return written;
    };
    {
        auto cancelled = SaveTransactionV2TestAccess::prepare(repeat(initial, 0, 0.5),
            {[&] { return manifestWritten && ++afterWritePolls == 2; }, {}}, std::move(hooks));
        EXPECT_TRUE(manifestWritten);
        EXPECT_EQ(afterWritePolls, 2);
        const auto *error = std::get_if<SaveErrorV2>(&cancelled);
        EXPECT_NE(error, nullptr) << "Cancellation between readback chunks must prevent Ready";
        if (error) {
            EXPECT_EQ(error->error.code, SaveErrorCode::Cancelled);
            EXPECT_EQ(error->error.phase, SavePhase::ManifestWrite);
            EXPECT_FALSE(error->dataset);
            EXPECT_FALSE(error->unavailable);
        }
    }
    expectOriginal();

    const auto retry = repeat(initial, 0, 0.5);
    outcome = SaveTransactionV2::prepare(retry);
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    EXPECT_EQ(readBytes(initial->manifestPath), previousManifest);
    const auto prepared = ready->prepared();
    const auto receipt = ready->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    ASSERT_EQ(receipt.evidence, prepared);
    EXPECT_FALSE(receipt.error);
    EXPECT_FALSE(receipt.cleanupWarning);
    ready.reset();

    const auto disk = readBytes(receipt.evidence->manifestPath);
    EXPECT_EQ(disk.size(), readbackBytes);
    EXPECT_EQ(sha256(disk), prepared->manifestDigest);
    EXPECT_EQ(receipt.metrics.manifestReadBytes, static_cast<std::uint64_t>(2 * previousManifest.size() + disk.size()));
    EXPECT_EQ(receipt.metrics.manifestWriteBytes, static_cast<std::uint64_t>(disk.size()));
    EXPECT_GE(receipt.metrics.peakWorkingBytes, static_cast<std::uint64_t>(readbackBytes + manifestReadbackChunk));
    EXPECT_LE(receipt.metrics.peakWorkingBytes, retry.limits.maxWorkingBytes);
    EXPECT_LE(receipt.metrics.peakOpenFiles, retry.limits.maxOpenFiles);
    RecordProperty("old_manifest_bytes", std::to_string(previousManifest.size()));
    RecordProperty("staged_manifest_bytes", std::to_string(disk.size()));
    RecordProperty("manifest_read_bytes", std::to_string(receipt.metrics.manifestReadBytes));
    RecordProperty("manifest_write_bytes", std::to_string(receipt.metrics.manifestWriteBytes));
    RecordProperty("peak_working_bytes", std::to_string(receipt.metrics.peakWorkingBytes));
    RecordProperty("peak_open_files", std::to_string(receipt.metrics.peakOpenFiles));
    for (const auto &metrics : {receipt.metrics.pointCache, receipt.metrics.density}) {
        EXPECT_GT(metrics.probeReadBytes, 0u);
        EXPECT_EQ(metrics.copies, 0u);
        EXPECT_EQ(metrics.copyReadBytes, 0u);
        EXPECT_EQ(metrics.copyWriteBytes, 0u);
        EXPECT_EQ(metrics.verifyReadBytes, 0u);
        EXPECT_EQ(metrics.decodedKeys, 0u);
        EXPECT_EQ(metrics.pointPages, 0u);
    }
    const auto opened = loadProjectV2(receipt.evidence->manifestPath, openLimits);
    ASSERT_TRUE(manifestSuccess(opened));
    const auto &loaded = opened.value();
    EXPECT_EQ(loaded.manifestDigest, sha256(disk));
    EXPECT_EQ(loaded.snapshot.project.cell, 0.5);
    EXPECT_EQ(loaded.snapshot.project.storageId, initial->snapshot.project.storageId);
    EXPECT_EQ(loaded.snapshot.project.projectId, projectId_);
    EXPECT_EQ(loaded.snapshot.project.snapshotId, prepared->snapshot.project.snapshotId);
    EXPECT_NE(loaded.snapshot.project.snapshotId, initial->snapshot.project.snapshotId);
    EXPECT_EQ(loaded.snapshot.activeDensityMapId, initial->snapshot.activeDensityMapId);
    EXPECT_EQ(loaded.pointCache.cacheId, metadata_.id);
    EXPECT_EQ(loaded.pointCacheIdentity, initial->pointCacheIdentity);
    ASSERT_EQ(loaded.densityMaps.size(), 1u);
    EXPECT_EQ(loaded.densityMaps.front().id, initial->density.front().id);
    EXPECT_EQ(loaded.densityMaps.front().availability.identity, initial->density.front().identity);
    EXPECT_EQ(saveDirectoryInventory(prepared->manifestPath), inventory);
    for (std::size_t i = 0; i < datasets.size(); ++i) EXPECT_EQ(readBytes(datasets[i]), originalBytes[i]);

    outcome = SaveTransactionV2::prepare(repeat(receipt.evidence, 0, 0.75));
    auto again = takeReady(outcome);
    ASSERT_TRUE(again);
    EXPECT_EQ(readBytes(prepared->manifestPath), disk);
    EXPECT_EQ(again->commit(true).publication, SavePublication::Persisted);
}

TEST_F(SaveV2, FirstSaveRejectsInexactManifestReadback)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto cache = readBytes(cachePath_);
    const auto map = readBytes(mapSource(0));
    EXPECT_GT(expectManifestWriteFault(input(target(), 0, 0.5), R"("cell": "0.5")", R"("cell": "0.6")"), 0);
    EXPECT_FALSE(QFileInfo::exists(target()));
    EXPECT_EQ(readBytes(cachePath_), cache);
    EXPECT_EQ(readBytes(mapSource(0)), map);
    expectUnleased(cachePath_);
    expectUnleased(mapSource(0));
}

TEST_F(SaveV2, ReplacementManifestReadbackRespectsWorkingBudget)
{
    auto outcome = SaveTransactionV2::prepare(input(target(), {}, 0.25));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    // A repeat may carry a missing saved cache. Avoid its reader budget dominating this boundary.
    ASSERT_TRUE(QFile::rename(pathOf(initial->pointCache.cachePath()), area_.filePath(QStringLiteral("moved.pc2dcache"))));
    const auto previousManifest = readBytes(initial->manifestPath);
    const auto workingBytes = static_cast<std::uint64_t>(previousManifest.size() + manifestReadbackChunk);
    auto retry = repeat(initial, {}, 0.25);
    retry.limits.maxWorkingBytes = workingBytes - 1;
    {
        auto constrained = SaveTransactionV2::prepare(retry);
        const auto *error = std::get_if<SaveErrorV2>(&constrained);
        EXPECT_NE(error, nullptr) << "The encoded manifest and live readback buffer must both fit";
        if (error) {
            EXPECT_EQ(error->error.code, SaveErrorCode::ResourceUnavailable);
            EXPECT_EQ(error->error.phase, SavePhase::ManifestPrepare);
        }
    }
    EXPECT_EQ(readBytes(initial->manifestPath), previousManifest);
    retry.limits.maxWorkingBytes = workingBytes;
    outcome = SaveTransactionV2::prepare(retry);
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    const auto receipt = ready->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_EQ(receipt.metrics.pointCache.probeReadBytes, 0u);
    EXPECT_EQ(receipt.metrics.manifestWriteBytes, static_cast<std::uint64_t>(previousManifest.size()));
    EXPECT_EQ(receipt.metrics.peakWorkingBytes, workingBytes);
}

TEST_F(SaveV2, EmptyCatalogAndNoActiveChoiceRoundTrip)
{
    auto outcome = SaveTransactionV2::prepare(input(target()));
    auto transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    EXPECT_TRUE(transaction->prepared()->density.empty());
    const auto receipt = transaction->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_EQ(receipt.metrics.density.copies, 0u);
    EXPECT_EQ(receipt.metrics.density.probeReadBytes, 0u);
    const auto reopened = loadProjectV2(target(), openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    EXPECT_TRUE(reopened.value().snapshot.densityMaps.empty());
    EXPECT_TRUE(reopened.value().snapshot.densityDatasets.empty());
    EXPECT_FALSE(reopened.value().snapshot.activeDensityMapId);
}

TEST_F(SaveV2, RepeatCarriesUnavailableSavedSlotsButRejectsAnUnavailableNewMap)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    auto outcome = SaveTransactionV2::prepare(input(target(), 0));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    const auto savedCache = pathOf(initial->pointCache.cachePath());
    const auto savedMap = densityPath(initial->density[0].binding);
    const auto displacedCache = savedCache + QStringLiteral(".away");
    const auto displacedMap = savedMap + QStringLiteral(".away");
    ASSERT_TRUE(QFile::rename(savedCache, displacedCache));
    ASSERT_TRUE(QFile::rename(savedMap, displacedMap));

    outcome = SaveTransactionV2::prepare(repeat(initial, 0, 0.25));
    auto metadata = takeReady(outcome);
    ASSERT_TRUE(metadata);
    const auto current = metadata->prepared();
    EXPECT_FALSE(current->pointCacheIdentity);
    EXPECT_FALSE(current->density[0].identity);
    auto receipt = metadata->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_EQ(receipt.metrics.pointCache.copies, 0u);
    EXPECT_EQ(receipt.metrics.density.copies, 0u);
    metadata.reset();

    auto reopened = loadProjectV2(current->manifestPath, openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    EXPECT_EQ(reopened.value().snapshot.activeDensityMapId, entries_[0].description->id);
    EXPECT_FALSE(reopened.value().snapshot.pointCacheOmission);
    EXPECT_FALSE(reopened.value().snapshot.densityDatasets[0].omission);
    EXPECT_EQ(reopened.value().pointCacheAvailability.access, CacheAccess::Missing);
    EXPECT_EQ(reopened.value().densityMaps[0].availability.access, DatasetAccess::Missing);
    EXPECT_EQ(reopened.value().densityMaps[1].availability.access, DatasetAccess::AvailableLimited);

    ASSERT_TRUE(QFile::rename(displacedMap, savedMap));
    ASSERT_TRUE(QFile::rename(displacedCache, savedCache));
    outcome = SaveTransactionV2::prepare(repeat(current, 0));
    auto restored = takeReady(outcome);
    ASSERT_TRUE(restored);
    const auto restoredBaseline = restored->prepared();
    EXPECT_TRUE(restoredBaseline->pointCacheIdentity);
    EXPECT_TRUE(restoredBaseline->density[0].identity);
    receipt = restored->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_EQ(receipt.metrics.pointCache.copies, 0u);
    EXPECT_EQ(receipt.metrics.density.copies, 0u);
    restored.reset();

    ASSERT_NO_FATAL_FAILURE(addMap(0.5));
    ASSERT_TRUE(QFile::remove(mapSource(2)));
    const auto before = readBytes(restoredBaseline->manifestPath);
    outcome = SaveTransactionV2::prepare(repeat(restoredBaseline, 0));
    const auto *unavailable = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(unavailable, nullptr);
    EXPECT_EQ(unavailable->dataset, SaveDatasetId{entries_[2].description->id});
    EXPECT_EQ(unavailable->unavailable, DatasetOmission::Missing);
    EXPECT_EQ(readBytes(restoredBaseline->manifestPath), before);
}

TEST_F(SaveV2, RepeatRejectsADifferentFileIdentityInAReadDeniedSavedMapSlot)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto outcome = SaveTransactionV2::prepare(input(target(), 1));
    auto transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    const auto first = transaction->commit(true);
    ASSERT_EQ(first.publication, SavePublication::Persisted);
    transaction.reset();
    const auto initial = first.evidence;
    ASSERT_TRUE(initial);
    ASSERT_EQ(initial->density.size(), 2u);
    ASSERT_TRUE(initial->density[0].identity);
    const auto expected = *initial->density[0].identity;
    const auto manifest = initial->manifestPath;
    const auto cache = pathOf(initial->pointCache.cachePath());
    const auto slot = densityPath(initial->density[0].binding);
    const auto secondMap = densityPath(initial->density[1].binding);
    const auto displaced = slot + QStringLiteral(".away");
    const auto manifestBefore = readBytes(manifest);
    const auto cacheBefore = readBytes(cache);
    const auto mapBefore = readBytes(slot);
    const auto secondBefore = readBytes(secondMap);
    const auto inventoryBefore = saveDirectoryInventory(manifest);
    ASSERT_TRUE(QFile::rename(slot, displaced));
    ASSERT_TRUE(QFile::copy(displaced, slot));
    ASSERT_EQ(sha256(readBytes(slot)), sha256(mapBefore));
    const auto substitutedInventory = saveDirectoryInventory(manifest);

    auto next = repeat(initial, 1, 0.25);
    const auto expectChanged = [&](const SavePreparationV2 &result) {
        const auto *error = std::get_if<SaveErrorV2>(&result);
        ASSERT_NE(error, nullptr) << "A substituted saved map reached Ready or consent";
        EXPECT_EQ(error->error.code, SaveErrorCode::ChangedDataset);
        EXPECT_EQ(error->error.phase, SavePhase::Source);
        EXPECT_EQ(error->dataset, SaveDatasetId{initial->density[0].id});
        EXPECT_FALSE(error->unavailable);
        EXPECT_NE(std::string_view(error->error.detail.data()).find("identity"), std::string_view::npos);
    };
    outcome = SaveTransactionV2::prepare(next);
    ASSERT_NO_FATAL_FAILURE(expectChanged(outcome));
    {
        const auto lock = openNative(slot, GENERIC_READ, 0);
        const auto lockError = GetLastError();
        ASSERT_NE(lock, INVALID_HANDLE_VALUE) << lockError;
        const auto unlock = qScopeGuard([&] { CloseHandle(lock); });
        DatasetFileIdentity observed;
        ASSERT_NO_FATAL_FAILURE(observeReadDeniedIdentity(slot, observed));
        ASSERT_EQ(observed.volume, expected.volume);
        ASSERT_NE(observed.file, expected.file);
        RecordProperty("expected_file_id", std::to_string(expected.file));
        RecordProperty("observed_file_id", std::to_string(observed.file));

        for (const bool captureIdentity : {true, false}) {
            SCOPED_TRACE(captureIdentity ? "captured and saved identity" : "saved identity only");
            if (!captureIdentity) next.density[0].identity.reset();
            bool manifestWrite = false;
            SaveTransactionV2TestAccess::Hooks hooks;
            hooks.phase = [&](SavePhase phase) { manifestWrite |= phase == SavePhase::ManifestWrite; };
            const auto result = SaveTransactionV2TestAccess::prepare(next, {}, std::move(hooks));
            EXPECT_NO_FATAL_FAILURE(expectChanged(result));
            EXPECT_FALSE(manifestWrite);
        }
    }

    EXPECT_EQ(readBytes(manifest), manifestBefore);
    EXPECT_EQ(readBytes(cache), cacheBefore);
    EXPECT_EQ(readBytes(secondMap), secondBefore);
    EXPECT_EQ(readBytes(displaced), mapBefore);
    EXPECT_EQ(readBytes(slot), mapBefore);
    EXPECT_EQ(saveDirectoryInventory(manifest), substitutedInventory);
    ASSERT_NO_FATAL_FAILURE(expectUnleased(cache));
    ASSERT_NO_FATAL_FAILURE(expectUnleased(secondMap));
    ASSERT_NO_FATAL_FAILURE(expectUnleased(slot));
    ASSERT_TRUE(QFile::remove(slot));
    ASSERT_TRUE(QFile::rename(displaced, slot));
    EXPECT_EQ(saveDirectoryInventory(manifest), inventoryBefore);

    const auto restored = loadProjectV2(manifest, openLimits);
    ASSERT_TRUE(manifestSuccess(restored));
    ASSERT_EQ(restored.value().manifestDigest, initial->manifestDigest);
    const auto &restoredMap = restored.value().densityMaps.at(0);
    ASSERT_TRUE(restoredMap.availability.identity);
    ASSERT_EQ(restoredMap.availability.identity->file, expected.file);
    auto baseline = initial;
    if (*restoredMap.availability.identity != expected) {
        RecordProperty("restored_change_time", std::to_string(restoredMap.availability.identity->changed));
        auto refreshed = std::make_shared<SavedProjectV2>(*initial);
        refreshed->density[0] = {restoredMap.id, restoredMap.binding, restoredMap.availability.identity};
        baseline = std::move(refreshed);
    }
    outcome = SaveTransactionV2::prepare(repeat(baseline, 1, 0.25));
    transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    const auto saved = transaction->commit(true);
    ASSERT_EQ(saved.publication, SavePublication::Persisted);
    ASSERT_TRUE(saved.evidence);
    transaction.reset();

    const auto reopened = loadProjectV2(manifest, openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    const auto &actual = reopened.value();
    EXPECT_EQ(actual.manifestDigest, saved.evidence->manifestDigest);
    EXPECT_EQ(actual.snapshot.project.cell, 0.25);
    EXPECT_EQ(actual.snapshot.activeDensityMapId, initial->density[1].id);
    EXPECT_EQ(actual.pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_EQ(actual.densityMaps.size(), initial->density.size());
    for (std::size_t i = 0; i < actual.densityMaps.size(); ++i) {
        EXPECT_EQ(actual.densityMaps[i].id, initial->density[i].id);
        EXPECT_EQ(actual.densityMaps[i].availability.access, DatasetAccess::AvailableLimited);
        ASSERT_NO_FATAL_FAILURE(expect257Counts(actual.densityMaps[i].binding));
    }
}

TEST_F(SaveV2, RepeatAllowsAReadDeniedSavedMapWithMatchingOrUnknownIdentity)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto outcome = SaveTransactionV2::prepare(input(target(), 0));
    auto transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    const auto first = transaction->commit(true);
    ASSERT_EQ(first.publication, SavePublication::Persisted);
    transaction.reset();
    const auto initial = first.evidence;
    ASSERT_TRUE(initial);
    ASSERT_TRUE(initial->density[0].identity);
    const auto expected = *initial->density[0].identity;
    const auto manifest = initial->manifestPath;
    const auto slot = densityPath(initial->density[0].binding);
    const auto relative = initial->snapshot.densityDatasets[0].relativePath;
    const auto omission = initial->snapshot.densityDatasets[0].omission;
    const auto mapBefore = readBytes(slot);

    auto baseline = initial;
    const auto saveWhileReadDenied = [&](double cell) {
        const auto lock = openNative(slot, GENERIC_READ, 0);
        const auto lockError = GetLastError();
        ASSERT_NE(lock, INVALID_HANDLE_VALUE) << lockError;
        const auto unlock = qScopeGuard([&] { CloseHandle(lock); });
        DatasetFileIdentity observed;
        ASSERT_NO_FATAL_FAILURE(observeReadDeniedIdentity(slot, observed));
        ASSERT_EQ(observed.file, expected.file);
        auto next = repeat(baseline, 0, cell);
        ASSERT_EQ(next.density[0].identity, baseline->density[0].identity);
        if (next.density[0].identity) {
            ASSERT_EQ(observed, *next.density[0].identity);
        }
        auto prepared = SaveTransactionV2::prepare(std::move(next));
        auto save = takeReady(prepared);
        ASSERT_TRUE(save);
        const auto receipt = save->commit(true);
        ASSERT_EQ(receipt.publication, SavePublication::Persisted);
        ASSERT_TRUE(receipt.evidence);
        const auto &map = receipt.evidence->density[0];
        EXPECT_EQ(map.observation.unavailable, DatasetOmission::Inaccessible);
        ASSERT_TRUE(map.observation.diagnostic);
        EXPECT_EQ(map.observation.diagnostic->systemCode, ERROR_SHARING_VIOLATION);
        EXPECT_FALSE(map.identity);
        EXPECT_EQ(map.binding.relativePath, relative);
        EXPECT_EQ(receipt.evidence->snapshot.densityDatasets[0].omission, omission);
        EXPECT_EQ(receipt.evidence->snapshot.project.cell, cell);
        for (const auto &metrics : {receipt.metrics.pointCache, receipt.metrics.density}) {
            EXPECT_EQ(metrics.copies, 0u);
            EXPECT_EQ(metrics.copyReadBytes, 0u);
            EXPECT_EQ(metrics.copyWriteBytes, 0u);
            EXPECT_EQ(metrics.verifyReadBytes, 0u);
            EXPECT_EQ(metrics.decodedKeys, 0u);
            EXPECT_EQ(metrics.pointPages, 0u);
        }
        baseline = receipt.evidence;
    };

    const auto saveAndOpenRestored = [&](double cell) {
        auto prepared = SaveTransactionV2::prepare(repeat(baseline, 0, cell));
        auto save = takeReady(prepared);
        ASSERT_TRUE(save);
        const auto receipt = save->commit(true);
        ASSERT_EQ(receipt.publication, SavePublication::Persisted);
        ASSERT_TRUE(receipt.evidence);
        save.reset();
        baseline = receipt.evidence;
        EXPECT_TRUE(baseline->density[0].identity);
        EXPECT_FALSE(baseline->density[0].observation.unavailable);
        const auto reopened = loadProjectV2(manifest, openLimits);
        ASSERT_TRUE(manifestSuccess(reopened));
        EXPECT_EQ(reopened.value().manifestDigest, baseline->manifestDigest);
        EXPECT_EQ(reopened.value().snapshot.project.cell, cell);
        EXPECT_EQ(reopened.value().densityMaps[0].id, initial->density[0].id);
        EXPECT_EQ(reopened.value().densityMaps[0].availability.access, DatasetAccess::AvailableLimited);
    };

    ASSERT_NO_FATAL_FAILURE(saveWhileReadDenied(0.25));
    ASSERT_NO_FATAL_FAILURE(saveAndOpenRestored(0.125));
    EXPECT_EQ(baseline->density[0].identity, initial->density[0].identity);

    const auto displaced = slot + QStringLiteral(".away");
    ASSERT_TRUE(QFile::rename(slot, displaced));
    outcome = SaveTransactionV2::prepare(repeat(baseline, 0, 0.5));
    transaction = takeReady(outcome);
    ASSERT_TRUE(transaction);
    const auto missing = transaction->commit(true);
    ASSERT_EQ(missing.publication, SavePublication::Persisted);
    transaction.reset();
    baseline = missing.evidence;
    ASSERT_TRUE(baseline);
    EXPECT_EQ(baseline->density[0].observation.unavailable, DatasetOmission::Missing);
    ASSERT_FALSE(baseline->density[0].identity);
    ASSERT_TRUE(QFile::rename(displaced, slot));
    ASSERT_NO_FATAL_FAILURE(saveWhileReadDenied(0.375));
    EXPECT_EQ(readBytes(slot), mapBefore);
    ASSERT_NO_FATAL_FAILURE(saveAndOpenRestored(0.625));
}

void expectMetadataOnly(const SaveV2Metrics &metrics)
{
    for (const auto &dataset : {metrics.pointCache, metrics.density}) {
        EXPECT_EQ(dataset.copies, 0u);
        EXPECT_EQ(dataset.copyReadBytes, 0u);
        EXPECT_EQ(dataset.copyWriteBytes, 0u);
        EXPECT_EQ(dataset.verifyReadBytes, 0u);
        EXPECT_EQ(dataset.pointPages, 0u);
        EXPECT_EQ(dataset.decodedKeys, 0u);
    }
}

void expectChangedIdentity(const SavePreparationV2 &outcome, const SaveDatasetId &id)
{
    const auto *error = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->error.code, SaveErrorCode::ChangedDataset);
    EXPECT_EQ(error->error.phase, SavePhase::Source);
    EXPECT_EQ(error->dataset, id);
    EXPECT_FALSE(error->unavailable);
    EXPECT_TRUE(QByteArray(error->error.detail.data()).contains("identity"));
}

TEST_F(SaveV2, PublishedBindingsKeepIndependentFileGuardsAcrossRoots)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto initial = publish(input(target(), 0));
    const auto working = publish(input(target(QStringLiteral("рабочая копия")), 0));
    ASSERT_EQ(initial.publication, SavePublication::Persisted);
    ASSERT_EQ(working.publication, SavePublication::Persisted);
    ASSERT_TRUE(initial.evidence);
    ASSERT_TRUE(working.evidence);
    ASSERT_TRUE(initial.evidence->pointCacheIdentity);
    ASSERT_TRUE(initial.evidence->density[0].identity);
    ASSERT_TRUE(working.evidence->pointCacheIdentity);
    ASSERT_TRUE(working.evidence->density[0].identity);
    ASSERT_NE(initial.evidence->pointCacheIdentity->file, working.evidence->pointCacheIdentity->file);
    ASSERT_NE(initial.evidence->density[0].identity->file, working.evidence->density[0].identity->file);

    const auto saved = publish(repeatFromOtherRoot(initial.evidence, *working.evidence, 0.25));
    ASSERT_EQ(saved.publication, SavePublication::Persisted);
    ASSERT_TRUE(saved.evidence);
    EXPECT_EQ(saved.evidence->pointCache.cachePath(), initial.evidence->pointCache.cachePath());
    EXPECT_EQ(saved.evidence->pointCacheIdentity, initial.evidence->pointCacheIdentity);
    EXPECT_EQ(densityPath(saved.evidence->density[0].binding), densityPath(initial.evidence->density[0].binding));
    EXPECT_EQ(saved.evidence->density[0].identity, initial.evidence->density[0].identity);
    EXPECT_GT(saved.metrics.pointCache.probeReadBytes, 0u);
    EXPECT_GT(saved.metrics.density.probeReadBytes, 0u);
    expectMetadataOnly(saved.metrics);

    const auto &prior = saved.evidence;
    const auto before = readBytes(prior->manifestPath);
    // In the second attempt C1 is the first slot checked, before the substituted D.
    for (const bool cache : {false, true}) {
        SCOPED_TRACE(cache ? "C1" : "D");
        const auto id = cache ? SaveDatasetId{prior->pointCache.cacheId} : SaveDatasetId{prior->density[0].id};
        const auto slot = cache ? pathOf(prior->pointCache.cachePath()) : densityPath(prior->density[0].binding);
        const auto displaced = slot + QStringLiteral(".away");
        ASSERT_TRUE(QFile::rename(slot, displaced));
        ASSERT_TRUE(QFile::copy(displaced, slot));
        EXPECT_EQ(sha256(readBytes(slot)), sha256(readBytes(displaced)));
        const auto next = repeatFromOtherRoot(prior, *working.evidence, 0.125);
        ASSERT_NO_FATAL_FAILURE(expectChangedIdentity(SaveTransactionV2::prepare(next), id));

        const auto lock = openNative(slot, GENERIC_READ, 0);
        const auto lockError = GetLastError();
        ASSERT_NE(lock, INVALID_HANDLE_VALUE) << lockError;
        const auto unlock = qScopeGuard([&] { CloseHandle(lock); });
        DatasetFileIdentity observed;
        ASSERT_NO_FATAL_FAILURE(observeReadDeniedIdentity(slot, observed));
        const auto expected = cache ? prior->pointCacheIdentity : prior->density[0].identity;
        ASSERT_TRUE(expected);
        ASSERT_NE(observed.file, expected->file);
        ASSERT_NO_FATAL_FAILURE(expectChangedIdentity(SaveTransactionV2::prepare(next), id));
        EXPECT_EQ(readBytes(prior->manifestPath), before);
    }
}

TEST_F(SaveV2, PublishedBindingsProbeDescriptorsAcrossRootsWithoutKnownGuards)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    const auto initial = publish(input(target(), 0));
    const auto working = publish(input(target(QStringLiteral("рабочая копия")), 0));
    ASSERT_EQ(initial.publication, SavePublication::Persisted);
    ASSERT_EQ(working.publication, SavePublication::Persisted);
    ASSERT_TRUE(initial.evidence);
    ASSERT_TRUE(working.evidence);
    const auto withoutGuards = [](const SavedProjectV2 &project) {
        auto baseline = std::make_shared<SavedProjectV2>(project);
        baseline->pointCacheIdentity.reset();
        for (auto &map : baseline->density) map.identity.reset();
        return baseline;
    };

    const auto saved = publish(repeatFromOtherRoot(withoutGuards(*initial.evidence), *working.evidence, 0.25));
    ASSERT_EQ(saved.publication, SavePublication::Persisted);
    ASSERT_TRUE(saved.evidence);
    EXPECT_EQ(saved.evidence->pointCacheIdentity, initial.evidence->pointCacheIdentity);
    EXPECT_EQ(saved.evidence->density[0].identity, initial.evidence->density[0].identity);
    EXPECT_GT(saved.metrics.pointCache.probeReadBytes, 0u);
    EXPECT_GT(saved.metrics.density.probeReadBytes, 0u);
    expectMetadataOnly(saved.metrics);

    const auto cacheSlot = pathOf(saved.evidence->pointCache.cachePath());
    auto corruptCache = readBytes(cacheSlot);
    ASSERT_FALSE(corruptCache.isEmpty());
    corruptCache[0] ^= 0x02;
    ASSERT_TRUE(writeBytes(cacheSlot, corruptCache));
    const auto mapSlot = densityPath(saved.evidence->density[0].binding);
    const auto otherMap = densityPath(saved.evidence->density[1].binding);
    ASSERT_NE(saved.evidence->density[0].binding.fingerprint, saved.evidence->density[1].binding.fingerprint);
    ASSERT_TRUE(writeBytes(mapSlot, readBytes(otherMap)));

    const auto partial = publish(repeatFromOtherRoot(withoutGuards(*saved.evidence), *working.evidence, 0.125));
    ASSERT_EQ(partial.publication, SavePublication::Persisted);
    ASSERT_TRUE(partial.evidence);
    EXPECT_FALSE(partial.evidence->pointCacheIdentity);
    EXPECT_FALSE(partial.evidence->density[0].identity);
    for (const auto &observation : {partial.evidence->pointCacheObservation, partial.evidence->density[0].observation}) {
        EXPECT_EQ(observation.unavailable, DatasetOmission::Corrupt);
        ASSERT_TRUE(observation.diagnostic);
        EXPECT_EQ(observation.diagnostic->code, SaveErrorCode::ChangedDataset);
        EXPECT_EQ(observation.diagnostic->phase, SavePhase::Source);
    }
    expectMetadataOnly(partial.metrics);
    const auto reopened = loadProjectV2(partial.evidence->manifestPath, openLimits);
    ASSERT_TRUE(manifestSuccess(reopened));
    EXPECT_EQ(reopened.value().manifestDigest, partial.evidence->manifestDigest);
    EXPECT_EQ(reopened.value().pointCacheAvailability.access, CacheAccess::Corrupt);
    EXPECT_EQ(reopened.value().densityMaps[0].availability.access, DatasetAccess::Corrupt);
    EXPECT_EQ(reopened.value().densityMaps[1].availability.access, DatasetAccess::AvailableLimited);
}

TEST_F(SaveV2, RepeatRetainsBaselineGuardWithoutAnApplicableCapturedIdentity)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    for (const bool cache : {true, false}) {
        SCOPED_TRACE(cache ? "C1" : "D");
        const auto initial = publish(input(target(cache ? QStringLiteral("C1 guard") : QStringLiteral("D guard")), 0));
        ASSERT_EQ(initial.publication, SavePublication::Persisted);
        ASSERT_TRUE(initial.evidence);
        const auto &prior = initial.evidence;
        const auto id = cache ? SaveDatasetId{prior->pointCache.cacheId} : SaveDatasetId{prior->density[0].id};
        const auto slot = cache ? pathOf(prior->pointCache.cachePath()) : densityPath(prior->density[0].binding);
        const auto before = readBytes(prior->manifestPath);
        const auto displaced = slot + QStringLiteral(".away");
        ASSERT_TRUE(QFile::rename(slot, displaced));
        ASSERT_TRUE(QFile::copy(displaced, slot));
        const auto observed = loadProjectV2(prior->manifestPath, openLimits);
        ASSERT_TRUE(manifestSuccess(observed));
        const auto current = cache ? observed.value().pointCacheIdentity : observed.value().densityMaps[0].availability.identity;
        const auto expected = cache ? prior->pointCacheIdentity : prior->density[0].identity;
        ASSERT_TRUE(current);
        ASSERT_TRUE(expected);
        ASSERT_NE(current->file, expected->file);

        auto next = repeat(prior, 0, 0.25);
        auto &guard = cache ? next.pointCacheIdentity : next.density[0].identity;
        guard = current;
        ASSERT_NO_FATAL_FAILURE(expectChangedIdentity(SaveTransactionV2::prepare(next), id));

        next.usePublishedBindings = true;
        guard.reset();
        ASSERT_NO_FATAL_FAILURE(expectChangedIdentity(SaveTransactionV2::prepare(next), id));
        EXPECT_EQ(readBytes(prior->manifestPath), before);
    }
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

TEST_F(SaveV2, PartialSaveAsRequiresExactScopeAndRetainsHistoricalOmissions)
{
    for (const double cell : {1.0, 1.0, 1.0, 1.0, 1.0}) ASSERT_NO_FATAL_FAILURE(addMap(cell));
    const auto originalCache = readBytes(cachePath_);
    const auto missingMap = readBytes(mapSource(1));
    ASSERT_TRUE(QFile::remove(cachePath_));
    ASSERT_TRUE(QFile::remove(mapSource(1)));
    auto flippedPayload = readBytes(mapSource(0));
    ASSERT_GT(flippedPayload.size(), 80);
    flippedPayload[80] = '\0'; // The valid fingerprint covers header and index, so only readback detects this.
    ASSERT_TRUE(writeBytes(mapSource(0), flippedPayload));
    auto limited = probeDensity(sources_[0].binding, tileLimits);
    ASSERT_TRUE(manifestSuccess(limited));
    EXPECT_EQ(limited.value().access, DatasetAccess::AvailableLimited);

    auto unsupported = readBytes(mapSource(2));
    ASSERT_GT(unsupported.size(), 80);
    qToLittleEndian<std::uint32_t>(2, unsupported.data() + 8);
    qToLittleEndian(referenceCrc32(QByteArrayView(unsupported).first(76)), unsupported.data() + 76);
    ASSERT_TRUE(writeBytes(mapSource(2), unsupported));
    const auto lock = openNative(mapSource(3), GENERIC_READ, 0);
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    const auto closeLock = qScopeGuard([&] { CloseHandle(lock); });

    auto request = input(target(), 1);
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *ordinary = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(ordinary, nullptr);
    EXPECT_EQ(ordinary->dataset, SaveDatasetId{metadata_.id});
    EXPECT_EQ(ordinary->unavailable, DatasetOmission::Missing);

    request.saveAs = true;
    outcome = SaveTransactionV2::prepare(request);
    const auto *pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    const auto consent = *pending;
    const std::vector<SaveOmissionV2> omissions{{metadata_.id, DatasetOmission::Missing},
        {entries_[0].description->id, DatasetOmission::Corrupt}, {entries_[1].description->id, DatasetOmission::Missing},
        {entries_[2].description->id, DatasetOmission::UnsupportedVersion},
        {entries_[3].description->id, DatasetOmission::Inaccessible}};
    EXPECT_TRUE(std::ranges::is_permutation(consent.omissions, omissions));
    const auto noFinalFiles = [](const QString &path) {
        EXPECT_FALSE(QFileInfo::exists(path));
        EXPECT_FALSE(QDir(QFileInfo(path).absolutePath()).exists(QStringLiteral("data")));
    };
    noFinalFiles(request.targetPath);

    auto changed = request;
    changed.consent = consent;
    changed.targetPath = target(QStringLiteral("другое назначение"));
    outcome = SaveTransactionV2::prepare(changed);
    pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    EXPECT_NE(pending->canonicalTarget, consent.canonicalTarget);
    noFinalFiles(changed.targetPath);

    changed = request;
    changed.consent = consent;
    changed.contextId = QUuid::createUuid();
    outcome = SaveTransactionV2::prepare(changed);
    pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    EXPECT_NE(pending->contextId, consent.contextId);
    noFinalFiles(changed.targetPath);

    changed = request;
    changed.consent = consent;
    changed.snapshot.project.cell = 0.125;
    outcome = SaveTransactionV2::prepare(changed);
    pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    EXPECT_NE(pending->captureDigest, consent.captureDigest);
    noFinalFiles(changed.targetPath);

    changed = request;
    changed.consent = consent;
    ASSERT_TRUE(writeBytes(mapSource(1), missingMap));
    outcome = SaveTransactionV2::prepare(changed);
    pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    EXPECT_EQ(pending->omissions.size(), omissions.size() - 1);
    noFinalFiles(changed.targetPath);
    ASSERT_TRUE(QFile::remove(mapSource(1)));

    changed = request;
    changed.consent = consent;
    const auto healthy = readBytes(mapSource(4));
    ASSERT_TRUE(QFile::remove(mapSource(4)));
    outcome = SaveTransactionV2::prepare(changed);
    pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    EXPECT_EQ(pending->omissions.size(), omissions.size() + 1);
    noFinalFiles(changed.targetPath);
    ASSERT_TRUE(writeBytes(mapSource(4), healthy));

    request.consent = consent;
    outcome = SaveTransactionV2::prepare(request);
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    const auto published = ready->prepared();
    ASSERT_EQ(ready->commit(true).publication, SavePublication::Persisted);
    ready.reset();
    auto loaded = loadProjectV2(request.targetPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    const auto &snapshot = loaded.value().snapshot;
    ASSERT_EQ(snapshot.densityMaps.size(), entries_.size());
    EXPECT_EQ(snapshot.activeDensityMapId, entries_[1].description->id);
    EXPECT_EQ(snapshot.pointCacheOmission, DatasetOmission::Missing);
    EXPECT_EQ(loaded.value().pointCacheAvailability.access, CacheAccess::Missing);
    EXPECT_FALSE(QFileInfo::exists(pathOf(published->pointCache.cachePath())));
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(snapshot.densityMaps[i].id, entries_[i].description->id);
        EXPECT_EQ(snapshot.densityDatasets[i].omission, omissions[i + 1].reason);
        EXPECT_EQ(loaded.value().densityMaps[i].availability.access, DatasetAccess::Missing);
        EXPECT_EQ(loaded.value().densityMaps[i].binding.fingerprint, sources_[i].binding.fingerprint);
        EXPECT_FALSE(QFileInfo::exists(densityPath(published->density[i].binding)));
    }
    EXPECT_FALSE(snapshot.densityDatasets[4].omission);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[4].binding));
    EXPECT_EQ(sha256(readBytes(densityPath(published->density[4].binding))), sha256(healthy));

    ASSERT_TRUE(writeBytes(densityPath(published->density[1].binding), missingMap));
    ASSERT_TRUE(writeBytes(pathOf(published->pointCache.cachePath()), originalCache));
    loaded = loadProjectV2(request.targetPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.densityDatasets[1].omission, DatasetOmission::Missing);
    EXPECT_EQ(loaded.value().snapshot.pointCacheOmission, DatasetOmission::Missing);
    EXPECT_EQ(loaded.value().densityMaps[1].availability.access, DatasetAccess::AvailableLimited);
    EXPECT_EQ(loaded.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[1].binding));
}

void SaveV2::verifyAllOmittedDataConflict(bool createFileAtCommit)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto sourceManifest = target();
    auto outcome = SaveTransactionV2::prepare(input(sourceManifest, 0));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto previous = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    const auto sourceDigest = sha256(readBytes(sourceManifest));
    const auto sourceCache = pathOf(previous->pointCache.cachePath());
    const auto sourceMap = densityPath(previous->density.front().binding);
    ASSERT_TRUE(QFile::remove(sourceCache));
    ASSERT_TRUE(QFile::remove(sourceMap));

    auto request = repeat(previous, 0);
    request.targetPath = target(QStringLiteral("новый проект"));
    request.saveAs = true;
    const QDir root(QFileInfo(request.targetPath).absolutePath());
    const auto data = root.filePath(QStringLiteral("data"));
    const auto foreignDir = QDir(data).filePath(QStringLiteral("other-storage"));
    const auto foreign = createFileAtCommit ? data : QDir(foreignDir).filePath(QStringLiteral("sentinel.bin"));
    const QByteArray marker("foreign data entry");
    const auto markerDigest = sha256(marker);
    const auto visibleEntries = QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;

    outcome = SaveTransactionV2::prepare(request);
    const auto *offered = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(offered, nullptr);
    const auto mapId = entries_.front().description->id;
    EXPECT_EQ(offered->omissions, (std::vector<SaveOmissionV2>{{metadata_.id, DatasetOmission::Missing},
        {mapId, DatasetOmission::Missing}}));
    request.consent = *offered;

    unsigned commitCheckpoints = 0;
    bool wroteMarker = false;
    SaveTransactionV2TestAccess::Hooks hooks;
    hooks.phase = [&](SavePhase phase) {
        if (phase != SavePhase::ManifestCommit) return;
        ++commitCheckpoints;
        if (createFileAtCommit) wroteMarker = writeBytes(foreign, marker);
    };
    outcome = SaveTransactionV2TestAccess::prepare(request, {}, std::move(hooks));
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    ASSERT_FALSE(QFileInfo::exists(request.targetPath));
    ASSERT_FALSE(QFileInfo::exists(data));
    EXPECT_EQ(commitCheckpoints, 0u);
    if (!createFileAtCommit) {
        ASSERT_TRUE(QDir().mkpath(foreignDir));
        ASSERT_TRUE(writeBytes(foreign, marker));
    }
    const auto checkSlotsEmpty = [](const SavedProjectV2 &project) {
        EXPECT_FALSE(QFileInfo::exists(pathOf(project.pointCache.cachePath())));
        EXPECT_FALSE(QFileInfo::exists(densityPath(project.density.front().binding)));
    };
    checkSlotsEmpty(*ready->prepared());

    const auto rejected = ready->commit(true);
    EXPECT_EQ(commitCheckpoints, 1u);
    if (createFileAtCommit) EXPECT_TRUE(wroteMarker);
    EXPECT_EQ(rejected.publication, SavePublication::NotPublished);
    EXPECT_FALSE(rejected.evidence);
    EXPECT_FALSE(rejected.cleanupWarning);
    EXPECT_TRUE(rejected.error);
    if (rejected.error) {
        EXPECT_EQ(rejected.error->error.code, SaveErrorCode::Conflict);
        EXPECT_EQ(rejected.error->error.phase, SavePhase::ManifestCommit);
        EXPECT_FALSE(rejected.error->dataset);
        EXPECT_FALSE(rejected.error->unavailable);
    }
    EXPECT_EQ(sha256(readBytes(foreign)), markerDigest);
    EXPECT_EQ(sha256(readBytes(sourceManifest)), sourceDigest);
    EXPECT_FALSE(QFileInfo::exists(sourceCache));
    EXPECT_FALSE(QFileInfo::exists(sourceMap));
    checkSlotsEmpty(*ready->prepared());
    EXPECT_EQ(root.entryList(visibleEntries), QStringList{QStringLiteral("data")});
    ASSERT_FALSE(QFileInfo::exists(request.targetPath));

    outcome = SaveTransactionV2::prepare(request);
    const auto *blocked = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(blocked->error.code, SaveErrorCode::Conflict);
    EXPECT_EQ(blocked->error.phase, SavePhase::Target);
    EXPECT_EQ(sha256(readBytes(foreign)), markerDigest);
    ASSERT_TRUE(QFile::remove(foreign));
    if (!createFileAtCommit) {
        ASSERT_TRUE(QDir(data).rmdir(QStringLiteral("other-storage")));
        ASSERT_TRUE(root.rmdir(QStringLiteral("data")));
    }

    outcome = SaveTransactionV2::prepare(request);
    auto retry = takeReady(outcome);
    ASSERT_TRUE(retry);
    const auto receipt = retry->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    ASSERT_TRUE(receipt.evidence);
    EXPECT_EQ(receipt.evidence->manifestDigest, sha256(readBytes(request.targetPath)));
    EXPECT_EQ(root.entryList(visibleEntries), QStringList{QFileInfo(request.targetPath).fileName()});
    checkSlotsEmpty(*receipt.evidence);
    const auto loaded = loadProjectV2(request.targetPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    const auto &project = loaded.value();
    EXPECT_EQ(project.manifestDigest, receipt.evidence->manifestDigest);
    EXPECT_EQ(project.snapshot.project.pointCacheId, metadata_.id);
    EXPECT_EQ(project.snapshot.activeDensityMapId, mapId);
    EXPECT_EQ(project.snapshot.pointCacheOmission, DatasetOmission::Missing);
    EXPECT_EQ(project.pointCacheAvailability.access, CacheAccess::Missing);
    EXPECT_EQ(project.pointCache.cachePath(), receipt.evidence->pointCache.cachePath());
    ASSERT_EQ(project.densityMaps.size(), 1u);
    EXPECT_EQ(project.densityMaps.front().id, mapId);
    EXPECT_EQ(project.snapshot.densityDatasets.front().omission, DatasetOmission::Missing);
    EXPECT_EQ(project.densityMaps.front().availability.access, DatasetAccess::Missing);
    EXPECT_EQ(densityPath(project.densityMaps.front().binding), densityPath(receipt.evidence->density.front().binding));
    EXPECT_EQ(sha256(readBytes(sourceManifest)), sourceDigest);

    EXPECT_EQ(rejected.metrics.manifestReadBytes, receipt.metrics.manifestReadBytes);
    EXPECT_EQ(rejected.metrics.manifestWriteBytes, receipt.metrics.manifestWriteBytes);
    EXPECT_LE(rejected.metrics.peakOpenFiles, receipt.metrics.peakOpenFiles);
    EXPECT_EQ(rejected.metrics.peakWorkingBytes, receipt.metrics.peakWorkingBytes);
    for (const auto &metrics : {rejected.metrics, receipt.metrics}) {
        for (const auto &dataset : {metrics.pointCache, metrics.density}) {
            EXPECT_EQ(dataset.probeReadBytes, 0u);
            EXPECT_EQ(dataset.copies, 0u);
            EXPECT_EQ(dataset.copyReadBytes, 0u);
            EXPECT_EQ(dataset.copyWriteBytes, 0u);
            EXPECT_EQ(dataset.verifyReadBytes, 0u);
            EXPECT_EQ(dataset.decodedKeys, 0u);
            EXPECT_EQ(dataset.pointPages, 0u);
        }
    }
}

TEST_F(SaveV2, AllOmittedSaveAsRejectsDataDirectoryCreatedAfterReady)
{
    ASSERT_NO_FATAL_FAILURE(verifyAllOmittedDataConflict(false));
}

TEST_F(SaveV2, AllOmittedSaveAsRejectsDataFileCreatedAtManifestCommit)
{
    ASSERT_NO_FATAL_FAILURE(verifyAllOmittedDataConflict(true));
}

TEST_F(SaveV2, PermissionRejectsForeignObjectInAnOmittedSlot)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    ASSERT_TRUE(QFile::remove(mapSource(0)));
    auto request = input(target(), 0);
    request.saveAs = true;
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *pending = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(pending, nullptr);
    request.consent = *pending;
    outcome = SaveTransactionV2::prepare(request);
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    const auto foreign = densityPath(ready->prepared()->density[0].binding);
    const auto retained = densityPath(ready->prepared()->density[1].binding);
    const auto marker = QByteArray("foreign dataset slot");
    ASSERT_TRUE(writeBytes(foreign, marker));
    const auto rejected = ready->commit(true);
    ASSERT_EQ(rejected.publication, SavePublication::NotPublished);
    ASSERT_TRUE(rejected.error);
    EXPECT_FALSE(QFileInfo::exists(request.targetPath));
    EXPECT_EQ(readBytes(foreign), marker);
    EXPECT_EQ(readBytes(retained), readBytes(mapSource(1)));
}

TEST_F(SaveV2, V1TransitionChecksExactLegacyDigestAndReusesTheCache)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    auto captured = input(target(), 1);
    auto v1 = SaveTransaction::prepare({captured.snapshot.project, captured.pointCache, target(), {}, false, manifestLimits}, {});
    ASSERT_TRUE(v1) << v1.error().detail.data();
    const auto previous = v1.value()->prepared();
    ASSERT_EQ(v1.value()->commit().publication, SavePublication::Persisted);
    v1.value().reset();
    const auto originalManifest = readBytes(target());
    const auto strictV1 = loadProject(target(), manifestLimits, openLimits.pointCache);
    ASSERT_TRUE(manifestSuccess(strictV1));
    const auto strictV2 = loadProjectV2(target(), openLimits);
    ASSERT_FALSE(strictV2);
    EXPECT_EQ(strictV2.error().code, ErrorCode::UnsupportedVersion);

    captured.previous = previous;
    captured.pointCache = previous->content;
    captured.pointCacheIdentity = previous->datasetIdentity;
    auto changed = previous->snapshot;
    changed.cell = 0x1.0000000000001p-1;
    const auto changedBytes = encodeManifest(changed, manifestLimits);
    ASSERT_TRUE(manifestSuccess(changedBytes));
    ASSERT_TRUE(writeBytes(target(), changedBytes.value()));
    auto outcome = SaveTransactionV2::prepare(captured);
    const auto *rejected = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(rejected, nullptr);
    EXPECT_EQ(rejected->error.code, SaveErrorCode::Conflict);
    EXPECT_EQ(readBytes(target()), changedBytes.value());

    ASSERT_TRUE(writeBytes(target(), originalManifest));
    outcome = SaveTransactionV2::prepare(captured);
    auto upgrade = takeReady(outcome);
    ASSERT_TRUE(upgrade);
    EXPECT_EQ(upgrade->prepared()->snapshot.project.storageId, previous->snapshot.storageId);
    EXPECT_NE(upgrade->prepared()->snapshot.project.snapshotId, previous->snapshot.snapshotId);
    EXPECT_EQ(upgrade->prepared()->pointCacheIdentity, previous->datasetIdentity);
    const auto upgraded = upgrade->commit(true);
    ASSERT_EQ(upgraded.publication, SavePublication::Persisted);
    EXPECT_EQ(upgraded.metrics.pointCache.copies, 0u);
    EXPECT_EQ(upgraded.metrics.density.copies, 2u);
    const auto loaded = loadProjectV2(target(), openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.activeDensityMapId, entries_[1].description->id);
    EXPECT_EQ(loaded.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_EQ(loaded.value().densityMaps.size(), 2u);
    EXPECT_EQ(loaded.value().densityMaps[0].availability.access, DatasetAccess::AvailableLimited);
    EXPECT_EQ(loaded.value().densityMaps[1].availability.access, DatasetAccess::AvailableLimited);
}

TEST_F(SaveV2, RefusedAppendRetainsOnlyTheCompletedOrphanAndAdoptsItsProvenCopy)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto outcome = SaveTransactionV2::prepare(input(target(), 0));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    const auto oldManifest = readBytes(target());

    ASSERT_NO_FATAL_FAILURE(addMap(2));
    outcome = SaveTransactionV2::prepare(repeat(initial, 0));
    auto append = takeReady(outcome);
    ASSERT_TRUE(append);
    const auto staged = append->prepared();
    const auto orphan = densityPath(staged->density[1].binding);
    EXPECT_EQ(append->commit(false).publication, SavePublication::NotPublished);
    append.reset();
    EXPECT_EQ(readBytes(target()), oldManifest);
    EXPECT_EQ(readBytes(orphan), readBytes(mapSource(1)));
    expectUnleased(orphan);

    auto foreign = readBytes(orphan);
    ASSERT_GT(foreign.size(), 80);
    foreign[80] = '\0';
    ASSERT_TRUE(writeBytes(orphan, foreign));
    outcome = SaveTransactionV2::prepare(repeat(initial, 0));
    const auto *collision = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(collision, nullptr);
    EXPECT_EQ(collision->error.code, SaveErrorCode::Conflict);
    EXPECT_EQ(readBytes(orphan), foreign);
    EXPECT_EQ(readBytes(target()), oldManifest);

    ASSERT_TRUE(writeBytes(orphan, readBytes(mapSource(1))));
    outcome = SaveTransactionV2::prepare(repeat(initial, 0));
    auto retry = takeReady(outcome);
    ASSERT_TRUE(retry);
    const auto accepted = retry->commit(true);
    ASSERT_EQ(accepted.publication, SavePublication::Persisted);
    EXPECT_EQ(accepted.metrics.density.copyWriteBytes, 0u);
    EXPECT_GT(accepted.metrics.density.verifyReadBytes, 0u);
    const auto loaded = loadProjectV2(target(), openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    ASSERT_EQ(loaded.value().densityMaps.size(), 2u);
    EXPECT_EQ(loaded.value().densityMaps[1].availability.access, DatasetAccess::AvailableLimited);
}

TEST_F(SaveV2, ResourceAndCancellationFailuresLeaveNoPublishedManifest)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto request = input(target(), 0);
    const auto original = readBytes(cachePath_);
    request.limits.maxStagingBytes = static_cast<std::uint64_t>(original.size()) - 1;
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *failed = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->error.code, SaveErrorCode::ResourceUnavailable);
    EXPECT_FALSE(failed->unavailable);
    EXPECT_FALSE(QFileInfo::exists(request.targetPath));
    expectUnleased(cachePath_);

    request = input(target(QStringLiteral("ограничение handles")), 0);
    request.saveAs = true;
    request.limits.maxOpenFiles = 1;
    outcome = SaveTransactionV2::prepare(request);
    failed = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->error.code, SaveErrorCode::ResourceUnavailable);
    EXPECT_FALSE(failed->unavailable);
    EXPECT_FALSE(QFileInfo::exists(request.targetPath));

    request = input(target(QStringLiteral("отмена копирования")), 0);
    bool cancelled = false;
    const SaveCallbacks callbacks{[&] { return cancelled; }, [&](std::uint64_t done, std::uint64_t) {
        if (done) cancelled = true;
    }};
    outcome = SaveTransactionV2::prepare(request, callbacks);
    failed = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(failed, nullptr);
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(failed->error.code, SaveErrorCode::Cancelled);
    EXPECT_FALSE(QFileInfo::exists(request.targetPath));
    EXPECT_EQ(readBytes(cachePath_), original);
    expectUnleased(cachePath_);
    expectUnleased(mapSource(0));

    request = input(target(QStringLiteral("поздняя отмена")), 0);
    cancelled = false;
    outcome = SaveTransactionV2::prepare(request, {[&] { return cancelled; }, {}});
    auto permitted = takeReady(outcome);
    ASSERT_TRUE(permitted);
    cancelled = true;
    ASSERT_EQ(permitted->commit(true).publication, SavePublication::Persisted);
    EXPECT_TRUE(QFileInfo::exists(request.targetPath));
}

TEST_F(SaveV2, TargetCopyFailureIsFatalEvenWhenAnotherDatasetCouldBeOmitted)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    ASSERT_TRUE(QFile::remove(mapSource(0)));
    auto request = input(target(), 0);
    request.saveAs = true;
    using Hooks = SaveTransactionV2TestAccess::Hooks;
    const auto originalCache = readBytes(cachePath_);
    const auto originalDensity = readBytes(mapSource(1));
    const auto cacheSize = static_cast<std::uint64_t>(originalCache.size());
    const auto root = QFileInfo(request.targetPath).absolutePath();
    const auto reject = [&](Hooks hooks, SavePhase phase, SaveErrorCode code,
                            SaveDatasetId dataset, std::uint32_t native = 0) {
        auto outcome = SaveTransactionV2TestAccess::prepare(request, {}, std::move(hooks));
        const auto *stopped = std::get_if<SaveErrorV2>(&outcome);
        ASSERT_NE(stopped, nullptr);
        EXPECT_EQ(stopped->error.phase, phase);
        EXPECT_EQ(stopped->error.code, code);
        EXPECT_EQ(stopped->error.systemCode, native);
        EXPECT_EQ(stopped->dataset, dataset);
        EXPECT_FALSE(stopped->unavailable);
        EXPECT_FALSE(QFileInfo::exists(request.targetPath));
        EXPECT_TRUE(QDir(root).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot).empty());
        EXPECT_EQ(readBytes(cachePath_), originalCache);
        EXPECT_EQ(readBytes(mapSource(1)), originalDensity);
        expectUnleased(cachePath_);
        expectUnleased(mapSource(1));
    };

    bool spaceChecked = false;
    Hooks hooks;
    hooks.availableBytes = [&](std::uint64_t) {
        spaceChecked = true;
        return std::uint64_t{0};
    };
    ASSERT_NO_FATAL_FAILURE(reject(std::move(hooks), SavePhase::Staging,
        SaveErrorCode::ResourceUnavailable, metadata_.id, ERROR_DISK_FULL));
    EXPECT_TRUE(spaceChecked);

    for (const auto failedRead : {SavePhase::CopyRead, SavePhase::CopyVerify}) {
        bool readShort = false;
        hooks = {};
        hooks.read = [&](SavePhase phase, QIODevice &device, char *bytes, qint64 length) {
            if (phase != failedRead) return device.read(bytes, length);
            readShort = true;
            return device.read(bytes, length - 1);
        };
        ASSERT_NO_FATAL_FAILURE(reject(std::move(hooks), failedRead, SaveErrorCode::FileIO, metadata_.id));
        EXPECT_TRUE(readShort);
    }

    std::uint64_t cacheWritten = 0;
    hooks = {};
    hooks.write = [&](QIODevice &device, const char *bytes, qint64 length) {
        if (cacheWritten == cacheSize) return device.write(bytes, length - 1);
        auto written = device.write(bytes, length);
        if (written >= 0) cacheWritten += static_cast<std::uint64_t>(written);
        return written;
    };
    ASSERT_NO_FATAL_FAILURE(reject(std::move(hooks), SavePhase::CopyWrite,
        SaveErrorCode::FileIO, entries_[1].description->id));
    EXPECT_EQ(cacheWritten, cacheSize);

    cacheWritten = 0;
    bool changedPayload = false;
    hooks = {};
    hooks.write = [&](QIODevice &device, const char *bytes, qint64 length) {
        constexpr qsizetype firstPayloadByte = 80;
        if (cacheWritten == cacheSize && !changedPayload && length > firstPayloadByte) {
            QByteArray modified(bytes, length);
            modified[firstPayloadByte] ^= 0x01;
            changedPayload = true;
            return device.write(modified);
        }
        const auto written = device.write(bytes, length);
        if (cacheWritten < cacheSize && written >= 0) cacheWritten += static_cast<std::uint64_t>(written);
        return written;
    };
    ASSERT_NO_FATAL_FAILURE(reject(std::move(hooks), SavePhase::CopyVerify,
        SaveErrorCode::ChangedDataset, entries_[1].description->id));
    EXPECT_TRUE(changedPayload);

    const auto outcome = SaveTransactionV2::prepare(request);
    EXPECT_TRUE(std::holds_alternative<SaveAsConsentV2>(outcome));
}

TEST_F(SaveV2, C1PointPayloadCorruptionIsDetectedAfterTheLimitedProbe)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto damaged = readBytes(cachePath_);
    constexpr auto offset = static_cast<qsizetype>(cache::format::headerSize + cache::format::pageHeaderSize + 8);
    ASSERT_GT(damaged.size(), offset);
    damaged[offset] ^= 0x02;
    ASSERT_TRUE(writeBytes(cachePath_, damaged));
    auto cacheReader = cache::CacheReader::open(cachePath_, openLimits.pointCache);
    ASSERT_TRUE(cacheReader);
    EXPECT_EQ(cacheReader.value()->statistics().pointPages, 0u);
    cacheReader.value().reset();

    auto request = input(target(), 0);
    request.saveAs = true;
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *offered = std::get_if<SaveAsConsentV2>(&outcome);
    ASSERT_NE(offered, nullptr);
    EXPECT_EQ(offered->omissions, (std::vector<SaveOmissionV2>{{metadata_.id, DatasetOmission::Corrupt}}));
    EXPECT_FALSE(QFileInfo::exists(target()));
    EXPECT_FALSE(QDir(QFileInfo(target()).absolutePath()).exists(QStringLiteral("data")));
    EXPECT_EQ(readBytes(cachePath_), damaged);
    request.consent = *offered;
    outcome = SaveTransactionV2::prepare(request);
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    const auto receipt = ready->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_GT(receipt.metrics.pointCache.pointPages, 0u);
    EXPECT_EQ(receipt.metrics.pointCache.copies, 0u);
    EXPECT_EQ(receipt.metrics.density.copies, 1u);
    const auto loaded = loadProjectV2(target(), openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.pointCacheOmission, DatasetOmission::Corrupt);
    EXPECT_EQ(loaded.value().pointCacheAvailability.access, CacheAccess::Missing);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));
}

TEST_F(SaveV2, LateManifestConflictPreservesForeignBytesAndAReplacementFailureKeepsEvidence)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto destination = target(QStringLiteral("конфликт"));
    auto outcome = SaveTransactionV2::prepare(input(destination, 0));
    auto ready = takeReady(outcome);
    ASSERT_TRUE(ready);
    const auto marker = QByteArray("non-cooperating creator");
    const auto retained = densityPath(ready->prepared()->density[0].binding);
    ASSERT_TRUE(writeBytes(destination, marker));
    const auto conflict = ready->commit(true);
    EXPECT_EQ(conflict.publication, SavePublication::NotPublished);
    ASSERT_TRUE(conflict.error);
    EXPECT_EQ(conflict.error->error.code, SaveErrorCode::Conflict);
    EXPECT_EQ(readBytes(destination), marker);
    EXPECT_EQ(readBytes(retained), readBytes(mapSource(0)));
    ready.reset();
    ASSERT_TRUE(QFile::remove(destination));
    outcome = SaveTransactionV2::prepare(input(destination, 0));
    EXPECT_TRUE(std::holds_alternative<SaveErrorV2>(outcome)); // completed data remain in a new target

    outcome = SaveTransactionV2::prepare(input(target(), 0));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    const auto oldManifest = readBytes(target());

    auto staleReady = SaveTransactionV2::prepare(repeat(initial, 0, 0.25));
    auto stale = takeReady(staleReady);
    ASSERT_TRUE(stale);
    auto external = initial->snapshot;
    external.project.cell = 0.75;
    const auto externalBytes = encodeManifestV2(external, manifestLimits);
    ASSERT_TRUE(manifestSuccess(externalBytes));
    ASSERT_TRUE(writeBytes(target(), externalBytes.value()));
    const auto lateDigestConflict = stale->commit(true);
    EXPECT_EQ(lateDigestConflict.publication, SavePublication::NotPublished);
    ASSERT_TRUE(lateDigestConflict.error);
    EXPECT_EQ(lateDigestConflict.error->error.code, SaveErrorCode::Conflict);
    EXPECT_EQ(readBytes(target()), externalBytes.value());
    stale.reset();
    ASSERT_TRUE(writeBytes(target(), oldManifest));

    for (const bool throws : {false, true}) {
        SaveTransactionV2TestAccess::Hooks hooks;
        hooks.commit = [throws](QSaveFile &) {
            if (throws) throw std::runtime_error("injected replacement exception");
            return false;
        };
        outcome = SaveTransactionV2TestAccess::prepare(repeat(initial, 0, 0.125), {}, std::move(hooks));
        auto attempt = takeReady(outcome);
        ASSERT_TRUE(attempt);
        const auto evidence = attempt->prepared();
        const auto receipt = attempt->commit(true);
        EXPECT_EQ(receipt.publication, SavePublication::Uncertain);
        ASSERT_TRUE(receipt.error);
        EXPECT_EQ(receipt.error->error.code, SaveErrorCode::PublicationUncertain);
        EXPECT_EQ(receipt.evidence, evidence);
        ASSERT_TRUE(receipt.evidence);
        EXPECT_NE(receipt.evidence->manifestDigest, initial->manifestDigest);
        EXPECT_EQ(readBytes(target()), oldManifest);
    }

    SaveTransactionV2TestAccess::Hooks hooks;
    hooks.phase = [](SavePhase phase) {
        if (phase == SavePhase::Cleanup) throw std::runtime_error("injected cleanup exception");
    };
    outcome = SaveTransactionV2TestAccess::prepare(repeat(initial, 0, 0.125), {}, std::move(hooks));
    auto attempt = takeReady(outcome);
    ASSERT_TRUE(attempt);
    const auto receipt = attempt->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    EXPECT_TRUE(receipt.cleanupWarning);
    ASSERT_TRUE(receipt.evidence);
    EXPECT_EQ(sha256(readBytes(target())), receipt.evidence->manifestDigest);
}

TEST_F(SaveV2, WindowsLongUnicodePaths)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto directory = QString(130, u'Я') + u'/' + QString(130, u'Д');
    const auto longPath = target(directory);
    ASSERT_GT(longPath.size(), 260);
    auto outcome = SaveTransactionV2::prepare(input(longPath, 0));
    auto longSave = takeReady(outcome);
    ASSERT_TRUE(longSave);
    const auto longBaseline = longSave->prepared();
    ASSERT_EQ(longSave->commit(true).publication, SavePublication::Persisted);
    longSave.reset();
    auto loaded = loadProjectV2(longPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));
    outcome = SaveTransactionV2::prepare(repeat(longBaseline, 0, 0.125));
    auto replacement = takeReady(outcome);
    ASSERT_TRUE(replacement);
    ASSERT_EQ(replacement->commit(true).publication, SavePublication::Persisted);
    replacement.reset();
    loaded = loadProjectV2(longPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.project.cell, 0.125);
}

TEST_F(SaveV2, LoopbackUncCopiesAndPublishesUsingProtectedFiles)
{
    const auto localRoot = QFileInfo(area_.path()).canonicalFilePath();
    if (localRoot.size() < 3 || localRoot.at(1) != u':' || localRoot.at(2) != u'/')
        GTEST_SKIP() << "The fixture root has no local drive path";
    const auto remote = QStringLiteral("//localhost/%1$%2").arg(localRoot.at(0)).arg(localRoot.mid(2));
    if (!QFileInfo(remote).isDir()) GTEST_SKIP() << "The current token cannot use the loopback drive share";
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto remoteInput = input(QDir(remote).filePath(QStringLiteral("копия/деталь.pc2dproj")), 0);
    remoteInput.saveAs = true;
    remoteInput.density[0].binding.root = remote + u'/' + QFileInfo(sources_[0].binding.root).fileName();
    auto outcome = SaveTransactionV2::prepare(remoteInput);
    auto remoteSave = takeReady(outcome);
    ASSERT_TRUE(remoteSave);
    const auto receipt = remoteSave->commit(true);
    ASSERT_EQ(receipt.publication, SavePublication::Persisted);
    remoteSave.reset();
    EXPECT_EQ(receipt.metrics.density.copies, 1u);
    EXPECT_EQ(receipt.metrics.density.decodedKeys, 3u);
    const auto loaded = loadProjectV2(remoteInput.targetPath, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().pointCacheAvailability.access, CacheAccess::AvailableLimited);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));
}

TEST_F(SaveV2, CrossVolumeSaveAsCopiesCacheAndMapsInBothDirections)
{
    QTemporaryDir other(QString::fromUtf8(OPEN_V2_TEST_WORKSPACE) + QStringLiteral("/save-v2-volume-XXXXXX"));
    ASSERT_TRUE(other.isValid());
    if (QStorageInfo(area_.path()).device() == QStorageInfo(other.path()).device())
        GTEST_SKIP() << "TEMP and build are on the same volume; rerun with TEMP on another volume";
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    ASSERT_NO_FATAL_FAILURE(addMap(2));
    auto outcome = SaveTransactionV2::prepare(input(target(), 1));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    auto baseline = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();

    for (const auto &path : {other.filePath(QStringLiteral("проект/деталь.pc2dproj")), target(QStringLiteral("возврат"))}) {
        auto transfer = repeat(baseline, 1);
        transfer.targetPath = path;
        transfer.saveAs = true;
        outcome = SaveTransactionV2::prepare(transfer);
        auto copy = takeReady(outcome);
        ASSERT_TRUE(copy);
        const auto rebound = copy->prepared();
        EXPECT_NE(rebound->snapshot.project.storageId, baseline->snapshot.project.storageId);
        ASSERT_TRUE(baseline->pointCacheIdentity);
        ASSERT_TRUE(rebound->pointCacheIdentity);
        EXPECT_NE(rebound->pointCacheIdentity->volume, baseline->pointCacheIdentity->volume);
        for (std::size_t i = 0; i < rebound->density.size(); ++i) {
            ASSERT_TRUE(rebound->density[i].identity);
            ASSERT_TRUE(baseline->density[i].identity);
            EXPECT_NE(rebound->density[i].identity->volume, baseline->density[i].identity->volume);
        }
        const auto receipt = copy->commit(true);
        ASSERT_EQ(receipt.publication, SavePublication::Persisted);
        EXPECT_EQ(receipt.metrics.pointCache.copies, 1u);
        EXPECT_EQ(receipt.metrics.density.copies, 2u);
        copy.reset();
        const auto loaded = loadProjectV2(path, openLimits);
        ASSERT_TRUE(manifestSuccess(loaded));
        EXPECT_EQ(loaded.value().snapshot.activeDensityMapId, entries_[1].description->id);
        ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));
        baseline = rebound;
    }
}

TEST_F(SaveV2, JunctionDataPathIsFatalWithoutTouchingTheOutsideDirectory)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto requestPath = target();
    const auto root = QFileInfo(requestPath).absolutePath();
    const auto outside = area_.filePath(QStringLiteral("внешние данные"));
    ASSERT_TRUE(QDir().mkpath(root));
    ASSERT_TRUE(QDir().mkpath(outside));
    const auto marker = QDir(outside).filePath(QStringLiteral("keep.txt"));
    ASSERT_TRUE(writeBytes(marker, "keep"));
    const auto junction = QDir(root).filePath(QStringLiteral("data"));
    ASSERT_NO_FATAL_FAILURE(createJunction(junction, outside));
    const auto unlink = qScopeGuard([&] { RemoveDirectoryW(cache::file::nativeWindowsPath(junction).c_str()); });
    auto request = input(requestPath, 0);
    request.saveAs = true;
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *failure = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(failure, nullptr);
    EXPECT_FALSE(failure->unavailable);
    EXPECT_FALSE(QFileInfo::exists(requestPath));
    EXPECT_EQ(QDir(outside).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot),
              QStringList{QStringLiteral("keep.txt")});
    EXPECT_EQ(readBytes(marker), QByteArray("keep"));
}

TEST_F(SaveV2, RedirectedSourceAncestorWithAMissingLeafIsFatal)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    const auto sourceParent = area_.filePath(QStringLiteral("captured-parent"));
    const auto sourceRoot = QDir(sourceParent).filePath(QStringLiteral("root"));
    const auto outside = area_.filePath(QStringLiteral("redirected-parent"));
    ASSERT_TRUE(QDir().mkpath(sourceRoot));
    ASSERT_TRUE(QDir().mkpath(QDir(outside).filePath(QStringLiteral("root"))));
    auto request = input(target(), 0);
    request.saveAs = true;
    request.density[0].binding.root = QFileInfo(sourceRoot).canonicalFilePath();
    const auto relative = request.density[0].binding.relativePath;
    ASSERT_TRUE(QFile::copy(mapSource(0), QDir(sourceRoot).filePath(relative)));
    const auto movedParent = sourceParent + QStringLiteral("-owned");
    ASSERT_TRUE(QDir().rename(sourceParent, movedParent));
    ASSERT_NO_FATAL_FAILURE(createJunction(sourceParent, outside));
    const auto unlink = qScopeGuard([&] { RemoveDirectoryW(cache::file::nativeWindowsPath(sourceParent).c_str()); });
    auto outcome = SaveTransactionV2::prepare(request);
    const auto *failure = std::get_if<SaveErrorV2>(&outcome);
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error.code, SaveErrorCode::InvalidTarget);
    EXPECT_EQ(failure->dataset, SaveDatasetId{entries_[0].description->id});
    EXPECT_FALSE(failure->unavailable);
    EXPECT_FALSE(QFileInfo::exists(request.targetPath));
    EXPECT_EQ(readBytes(QDir(movedParent).filePath(QStringLiteral("root/") + relative)), readBytes(mapSource(0)));
}

TEST_F(SaveV2, ProcessLossBeforeAndAfterNewAndReplacementManifestCommit)
{
    ASSERT_NO_FATAL_FAILURE(addMap(1));
    auto outcome = SaveTransactionV2::prepare(input(target(), 0));
    auto first = takeReady(outcome);
    ASSERT_TRUE(first);
    const auto initial = first->prepared();
    ASSERT_EQ(first->commit(true).publication, SavePublication::Persisted);
    first.reset();
    const auto originalManifest = readBytes(target());
    const auto crash = [&](const QString &phase, const QString &path) {
        QProcess child;
        child.start(QString::fromUtf8(SAVE_V2_CRASH_PROBE_EXE), {phase, initial->manifestPath, path});
        ASSERT_TRUE(child.waitForStarted()) << child.errorString().toStdString();
        ASSERT_TRUE(child.waitForFinished(8000)) << child.errorString().toStdString();
        ASSERT_EQ(child.exitCode(), 73) << child.readAllStandardError().toStdString();
    };

    const auto incomplete = target(QStringLiteral("crash before new"));
    ASSERT_NO_FATAL_FAILURE(crash(QStringLiteral("before"), incomplete));
    EXPECT_FALSE(QFileInfo::exists(incomplete));
    EXPECT_TRUE(QDir(QFileInfo(incomplete).absolutePath()).exists(QStringLiteral("data")));
    EXPECT_EQ(readBytes(target()), originalManifest);

    const auto completed = target(QStringLiteral("crash after new"));
    ASSERT_NO_FATAL_FAILURE(crash(QStringLiteral("after"), completed));
    auto loaded = loadProjectV2(completed, openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.project.cell, 0.875);
    EXPECT_NE(loaded.value().snapshot.project.storageId, initial->snapshot.project.storageId);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));

    ASSERT_NO_FATAL_FAILURE(crash(QStringLiteral("before"), target()));
    EXPECT_EQ(readBytes(target()), originalManifest);
    ASSERT_NO_FATAL_FAILURE(crash(QStringLiteral("after"), target()));
    loaded = loadProjectV2(target(), openLimits);
    ASSERT_TRUE(manifestSuccess(loaded));
    EXPECT_EQ(loaded.value().snapshot.project.cell, 0.875);
    EXPECT_EQ(loaded.value().snapshot.project.storageId, initial->snapshot.project.storageId);
    EXPECT_NE(loaded.value().snapshot.project.snapshotId, initial->snapshot.project.snapshotId);
    ASSERT_NO_FATAL_FAILURE(expect257Counts(loaded.value().densityMaps[0].binding));
}

TEST_F(SaveV2, SaveAsC1PrepareCallbackException)
{
    verifyC1PrepareCancellation(QStringLiteral("throw-c1"), true);
}

TEST_F(SaveV2, InPlaceC1PrepareCallbackException)
{
    verifyC1PrepareCancellation(QStringLiteral("throw-c1"), false);
}

TEST_F(SaveV2, SaveAsC1PrepareCallbackCancellation)
{
    verifyC1PrepareCancellation(QStringLiteral("cancel-c1"), true);
}

TEST_F(SaveV2, InPlaceC1PrepareCallbackCancellation)
{
    verifyC1PrepareCancellation(QStringLiteral("cancel-c1"), false);
}

TEST_F(SaveV2, C1PrepareCallbackAllocationFailure)
{
    verifyC1PrepareCancellation(QStringLiteral("bad-alloc-c1"), true);
}

TEST_F(SaveV2, C1PrepareCallbackNonStandardException)
{
    verifyC1PrepareCancellation(QStringLiteral("throw-other-c1"), true);
}

} // namespace

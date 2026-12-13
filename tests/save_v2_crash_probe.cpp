#include "cache/windows_file_name.h"
#include "persistence/save_transaction_v2_test_access.h"

#include <QCoreApplication>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>

#define NOMINMAX
#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <stdexcept>
#include <string_view>

using namespace cadcontour::persistence;

namespace {

enum class CancellationAction { ReturnTrue, ThrowRuntimeError, ThrowBadAlloc, ThrowOther };

DWORD tryWriteCache(const std::wstring &path, DWORD sharing)
{
    const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, sharing, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    return CloseHandle(handle) ? ERROR_SUCCESS : GetLastError();
}

using DirectoryContents = QMap<QString, std::optional<QByteArray>>;

std::optional<DirectoryContents> readFixtureDirectory(const QString &path)
{
    const QDir root(path);
    QDirIterator entries(path, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
        QDirIterator::Subdirectories);
    DirectoryContents contents;
    while (entries.hasNext()) {
        const auto absolute = entries.next();
        const auto relative = root.relativeFilePath(absolute);
        if (entries.fileInfo().isDir()) {
            contents.insert(relative, std::nullopt);
            continue;
        }
        QFile file(absolute);
        constexpr qint64 maxFixtureFileBytes = 4 << 20;
        if (!file.open(QIODevice::ReadOnly) || file.size() > maxFixtureFileBytes) return {};
        const auto bytes = file.readAll();
        if (file.error() != QFileDevice::NoError) return {};
        contents.insert(relative, bytes);
    }
    return contents;
}

int cancellationFailure(const char *detail)
{
    std::fprintf(stderr, "%s\n", detail);
    return 7;
}

int checkCancellation(SaveInputV2 input, const QString &sourceRoot, CancellationAction action)
{
    std::set_terminate([] {
        std::fputs("Unexpected std::terminate during Save v2 Prepare\n", stderr);
        std::fflush(stderr);
        std::_Exit(86);
    });
    constexpr auto sentinel = "C1 preparation callback sentinel";
    const auto cachePath = cadcontour::cache::file::nativeWindowsPath(
        QString::fromStdWString(input.pointCache.cachePath().wstring()));
    const auto targetRoot = QFileInfo(input.targetPath).absolutePath();
    const auto sourceBefore = readFixtureDirectory(sourceRoot);
    if (!sourceBefore || sourceBefore->empty()) return cancellationFailure("Cannot read the persisted fixture");
    if (input.saveAs && readFixtureDirectory(targetRoot) != DirectoryContents{})
        return cancellationFailure("Save As target is not empty before Prepare");
    if (tryWriteCache(cachePath, 0) != ERROR_SUCCESS)
        return cancellationFailure("Cannot open C1 for writing before Prepare");

    DWORD checkpointError = ERROR_SUCCESS;
    SaveCallbacks callbacks;
    callbacks.cancelled = [&] {
        checkpointError = tryWriteCache(cachePath, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        if (checkpointError == ERROR_SUCCESS) return false;
        std::fprintf(stderr, "C1 lease checkpoint: native=%lu\n", checkpointError);
        std::fflush(stderr);
        if (checkpointError == ERROR_SHARING_VIOLATION) {
            switch (action) {
            case CancellationAction::ReturnTrue: return true;
            case CancellationAction::ThrowRuntimeError: throw std::runtime_error(sentinel);
            case CancellationAction::ThrowBadAlloc: throw std::bad_alloc();
            case CancellationAction::ThrowOther: throw 1;
            }
        }
        return true;
    };
    const auto stopped = SaveTransactionV2::prepare(input, std::move(callbacks));
    if (checkpointError != ERROR_SHARING_VIOLATION)
        return cancellationFailure("C1 Prepare did not reach a protected reader checkpoint");
    const auto *failure = std::get_if<SaveErrorV2>(&stopped);
    if (!failure) return cancellationFailure("Expected an error instead of Ready or partial-copy consent");
    std::fprintf(stderr, "Prepare error: code=%d phase=%d native=%u detail=%s\n",
        int(failure->error.code), int(failure->error.phase), failure->error.systemCode, failure->error.detail.data());
    if (failure->error.phase != SavePhase::Source || failure->error.systemCode != 0
        || failure->dataset != SaveDatasetId{input.pointCache.cacheId} || failure->unavailable)
        return cancellationFailure("Incorrect structured C1 error context");

    SaveErrorCode expectedCode = SaveErrorCode::FileIO;
    std::string_view expectedDetail;
    switch (action) {
    case CancellationAction::ReturnTrue:
        expectedCode = SaveErrorCode::Cancelled;
        expectedDetail = "Cache reading cancelled";
        break;
    case CancellationAction::ThrowRuntimeError:
        expectedDetail = sentinel;
        break;
    case CancellationAction::ThrowBadAlloc:
        expectedCode = SaveErrorCode::ResourceUnavailable;
        expectedDetail = "Save allocation failed";
        break;
    case CancellationAction::ThrowOther:
        expectedDetail = "Unexpected Save v2 preparation failure";
        break;
    }
    if (failure->error.code != expectedCode || failure->error.detail.data() != expectedDetail)
        return cancellationFailure("Incorrect C1 cancellation or exception classification");
    if (tryWriteCache(cachePath, 0) != ERROR_SUCCESS)
        return cancellationFailure("C1 is still leased after Prepare");
    if (readFixtureDirectory(sourceRoot) != sourceBefore)
        return cancellationFailure("Prepare changed the prior manifest, datasets or directory entries");
    if (input.saveAs && readFixtureDirectory(targetRoot) != DirectoryContents{})
        return cancellationFailure("Prepare left entries in the fresh Save As target");

    auto retried = SaveTransactionV2::prepare(std::move(input));
    auto *ready = std::get_if<std::unique_ptr<SaveTransactionV2>>(&retried);
    if (!ready || !*ready) return cancellationFailure("Same-target retry did not reach Ready");
    if ((*ready)->commit(true).publication != SavePublication::Persisted)
        return cancellationFailure("Same-target retry did not commit");
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    const QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 4) return 2;
    std::optional<CancellationAction> cancellation;
    if (args[1] == u"cancel-c1") cancellation = CancellationAction::ReturnTrue;
    else if (args[1] == u"throw-c1") cancellation = CancellationAction::ThrowRuntimeError;
    else if (args[1] == u"bad-alloc-c1") cancellation = CancellationAction::ThrowBadAlloc;
    else if (args[1] == u"throw-other-c1") cancellation = CancellationAction::ThrowOther;
    else if (args[1] != u"before" && args[1] != u"after") return 2;
    const OpenV2Limits validation{{4ULL << 20, 16384, 32}, {4ULL << 20, 0, 4},
        {4ULL << 20, 8ULL << 20, 64ULL << 20}, 1048576};
    auto loaded = loadProjectV2(args[2], validation);
    if (!loaded) return 3;
    auto &source = loaded.value();
    auto saved = std::make_shared<SavedProjectV2>();
    saved->snapshot = source.snapshot;
    saved->manifestPath = source.manifestPath;
    saved->manifestDigest = source.manifestDigest;
    saved->pointCache = source.pointCache;
    saved->pointCacheIdentity = source.pointCacheIdentity;
    for (const auto &map : source.densityMaps)
        saved->density.push_back({map.id, map.binding, map.availability.identity});

    SaveInputV2 input;
    input.snapshot = saved->snapshot;
    input.snapshot.project.cell = 0.875;
    input.pointCache = saved->pointCache;
    input.pointCacheIdentity = saved->pointCacheIdentity;
    input.density = saved->density;
    input.targetPath = args[3];
    input.previous = std::shared_ptr<const SavedProjectV2>(saved);
    input.saveAs = QFileInfo(args[2]).absoluteFilePath() != QFileInfo(args[3]).absoluteFilePath();
    input.contextId = QUuid::createUuid();
    input.limits = {validation, 16ULL << 20, 96ULL << 20, 32};

    if (cancellation) return checkCancellation(std::move(input), source.root, *cancellation);

    const auto crashPhase = args[1] == u"before" ? SavePhase::ManifestCommit : SavePhase::Receipt;
    auto result = SaveTransactionV2TestAccess::prepare(std::move(input), {}, {
        [crashPhase](SavePhase phase) {
            if (phase == crashPhase) TerminateProcess(GetCurrentProcess(), 73);
        }, {}, {}});
    auto *transaction = std::get_if<std::unique_ptr<SaveTransactionV2>>(&result);
    if (!transaction || !*transaction) return 4;
    const auto receipt = (*transaction)->commit(true);
    return receipt.publication == SavePublication::Persisted ? 5 : 6;
}

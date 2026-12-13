#include "density_build_operation.h"

#include "cache/windows_file_name.h"

#include <QDir>
#include <QFileInfo>

#define NOMINMAX
#include <Windows.h>
#include <winternl.h>

#include <utility>
#include <variant>

namespace cadcontour {
namespace {

using density::BuildError;
using density::BuildErrorCode;
using density::BuildPhase;

struct CloseHandleOnExit {
    void operator()(void *handle) const noexcept { CloseHandle(handle); }
};
using NativeHandle = std::unique_ptr<void, CloseHandleOnExit>;

OperationPhase operationPhase(BuildPhase phase) noexcept
{
    switch (phase) {
    case BuildPhase::Prepare: return OperationPhase::Preparing;
    case BuildPhase::Scan: return OperationPhase::DensityScan;
    case BuildPhase::Replay: return OperationPhase::DensityReplay;
    case BuildPhase::Finalize: return OperationPhase::Finalizing;
    case BuildPhase::Handoff: return OperationPhase::DensityHandoff;
    }
    return OperationPhase::Preparing;
}

OperationFailure buildFailure(BuildError error)
{
    auto failure = OperationFailure::make(FailureReason::DensityBuildFailed, operationPhase(error.phase));
    switch (error.code) {
    case BuildErrorCode::InvalidInput:
    case BuildErrorCode::SnapshotMismatch:
    case BuildErrorCode::EmptyCache:
    case BuildErrorCode::Grid:
    case BuildErrorCode::Address:
        failure.category = FailureCategory::InvalidInput;
        break;
    case BuildErrorCode::MissingCache:
    case BuildErrorCode::BudgetExceeded:
    case BuildErrorCode::ResourceExhausted:
    case BuildErrorCode::VolumeIo:
        failure.category = FailureCategory::ResourceUnavailable;
        break;
    default:
        break;
    }
    failure.densityError = std::move(error);
    return failure;
}

OperationFailure prepareFailure(BuildErrorCode code, QString detail)
{
    return buildFailure(BuildError{code, BuildPhase::Prepare, std::move(detail), {}, {}, {}, {}, {}, {}, {}});
}

OperationFailure pathFailure(persistence::Error error, DWORD systemCode = ERROR_SUCCESS)
{
    const auto pathCode = error.code;
    auto failure = prepareFailure(pathCode == persistence::ErrorCode::ResourceExhausted
        ? BuildErrorCode::ResourceExhausted : BuildErrorCode::CacheIo, error.detail);
    failure.category = pathCode == persistence::ErrorCode::InvalidReference
        ? FailureCategory::InvalidInput : FailureCategory::ResourceUnavailable;
    failure.densityPathError = std::move(error);
    if (systemCode) failure.systemCode = systemCode;
    return failure;
}

struct SourceLease {
    QString root;
    QString relative;
    QString path;
    NativeHandle handle;
    persistence::DatasetFileIdentity identity;
};

std::variant<SourceLease, OperationFailure> leaseSource(const DatasetLocation &location,
    const std::optional<persistence::DatasetFileIdentity> &expected)
{
    const auto root = QString::fromStdWString(location.storageDirectory.wstring());
    const auto relative = QString::fromStdWString(location.relativeCachePath.generic_wstring());
    const auto resolved = persistence::resolveDatasetPath(root, relative);
    if (!resolved) return pathFailure(resolved.error());
    if (!resolved.value().exists)
        return prepareFailure(BuildErrorCode::MissingCache, QStringLiteral("Point Cache is missing"));
    const auto &path = resolved.value().absolutePath;
    const auto native = cache::file::nativeWindowsPath(path);
    const auto opened = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return prepareFailure(BuildErrorCode::MissingCache, QStringLiteral("Point Cache is missing"));
        return pathFailure({persistence::ErrorCode::FileIO, QStringLiteral("path"),
            QStringLiteral("Cannot lease Point Cache at %1 (Win32 %2)").arg(path).arg(code)}, code);
    }
    NativeHandle handle(opened);
    std::uint32_t systemCode = 0;
    const auto identity = persistence::observeDatasetFileIdentity(handle.get(), &systemCode);
    if (!identity) return pathFailure(identity.error(), systemCode);
    if (expected && identity.value() != *expected)
        return prepareFailure(BuildErrorCode::SnapshotMismatch,
            QStringLiteral("Point Cache file identity differs from the observed binding"));
    return SourceLease{root, relative, path, std::move(handle), identity.value()};
}

cache::FileCleanupError directoryCleanupError(QString path, DWORD code) noexcept
{
    return {std::move(path), {cache::ErrorCode::CleanupFailed, cache::Phase::Cleanup,
        cache::Operation::Remove, {}, static_cast<int>(code),
        QStringLiteral("Cannot remove the Density Map attempt directory by handle"), {}}};
}

std::variant<DensityAttemptDirectory, OperationFailure> createAttempt(const QString &storageRoot)
{
    if (!QDir::isAbsolutePath(storageRoot))
        return prepareFailure(BuildErrorCode::InvalidInput,
            QStringLiteral("Density Map storage root must be absolute"));
    if (!QDir().mkpath(storageRoot))
        return prepareFailure(BuildErrorCode::ScratchIo,
            QStringLiteral("Cannot create Density Map storage root: %1").arg(storageRoot));
    const auto root = QFileInfo(storageRoot).canonicalFilePath();
    if (root.isEmpty())
        return prepareFailure(BuildErrorCode::ScratchIo,
            QStringLiteral("Cannot resolve Density Map storage root: %1").arg(storageRoot));
    const auto name = QStringLiteral("density-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto path = QDir(root).filePath(name);
    const auto cannotCreate = [&path](DWORD code) {
        auto failure = prepareFailure(BuildErrorCode::ScratchIo,
            QStringLiteral("Cannot create Density Map attempt directory: %1").arg(path));
        failure.systemCode = code;
        return failure;
    };
    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const auto nativeRoot = cache::file::nativeWindowsPath(root);
    const auto opened = CreateFileW(nativeRoot.c_str(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
        share, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (opened == INVALID_HANDLE_VALUE) return cannotCreate(GetLastError());
    const NativeHandle parent(opened);
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(parent.get(), FileAttributeTagInfo, &info, sizeof(info)))
        return cannotCreate(GetLastError());
    if (!(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return cannotCreate(ERROR_INVALID_DATA);

    // Create a new directory and get its cleanup handle in one operation.
    // No path can be replaced between creation and taking ownership.
    const auto nativeName = name.toStdWString();
    UNICODE_STRING leaf{};
    RtlInitUnicodeString(&leaf, nativeName.c_str());
    OBJECT_ATTRIBUTES attributes{};
    InitializeObjectAttributes(&attributes, &leaf, OBJ_CASE_INSENSITIVE, parent.get(), nullptr);
    IO_STATUS_BLOCK io{};
    HANDLE handle = nullptr;
    const auto status = NtCreateFile(&handle, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes,
        &io, nullptr, FILE_ATTRIBUTE_NORMAL, share, FILE_CREATE,
        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (status < 0) return cannotCreate(RtlNtStatusToDosError(status));
    return DensityAttemptDirectory(handle, std::move(path));
}

} // namespace

DensityAttemptDirectory::DensityAttemptDirectory(void *handle, QString path) noexcept
    : handle_(handle), path_(std::move(path)) {}

DensityAttemptDirectory::DensityAttemptDirectory(DensityAttemptDirectory &&other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), path_(std::move(other.path_)) {}

DensityAttemptDirectory::~DensityAttemptDirectory()
{
    discard();
}

void DensityAttemptDirectory::releaseToOwner() noexcept
{
    if (auto *handle = std::exchange(handle_, nullptr))
        CloseHandle(handle);
}

std::optional<cache::FileCleanupError> DensityAttemptDirectory::discard() noexcept
{
    NativeHandle handle(std::exchange(handle_, nullptr));
    if (!handle) return {};
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (SetFileInformationByHandle(handle.get(), FileDispositionInfo, &disposition, sizeof(disposition)))
        return {};
    const auto code = GetLastError();
    return directoryCleanupError(path_, code);
}

density::BuildLimits applicationDensityBuildLimits() noexcept
{
    constexpr auto MiB = std::uint64_t{1} << 20;
    constexpr auto GiB = std::uint64_t{1} << 30;
    return {
        .memoryBytes = 256 * MiB,
        .readerBytes = 16 * MiB,
        .writerIndexBytes = 64 * MiB,
        .writerCodecBytes = 8 * MiB,
        .scratchBytes = 48 * GiB,
        .outputBytes = 64 * GiB,
        // C1 checks actual free space and the joint scratch+D bill on the attempt volume.
        .scratchVolumeBytes = 64 * GiB,
        .outputVolumeBytes = 64 * GiB,
        .maxBoundaryComparisons = 1ULL << 20,
        .maxTemporaryFiles = 2,
        .maxOpenFiles = 2,
        .chunkRecords = 65'536
    };
}

OperationWork densityBuildWork(std::shared_ptr<const DatasetLocation> location,
    cache::CacheMetadata expected, std::optional<persistence::DatasetFileIdentity> identity,
    QString storageRoot, density::BuildLimits limits)
{
    return [location = std::move(location), expected, identity, root = std::move(storageRoot), limits]
        (const OperationSnapshot &snapshot, const WorkerControl &control) -> WorkerOutcome {
        if (control.cancelled()) return WorkerOutcome::cancelled();
        control.report({OperationPhase::Preparing, 0, std::nullopt});
        if (!location)
            return WorkerOutcome::failed(prepareFailure(BuildErrorCode::InvalidInput,
                QStringLiteral("Missing Point Cache binding")));
        const auto source = leaseSource(*location, identity);
        if (const auto *failure = std::get_if<OperationFailure>(&source))
            return WorkerOutcome::failed(*failure);
        const auto &leased = std::get<SourceLease>(source);
        auto attempt = createAttempt(root);
        if (auto *failure = std::get_if<OperationFailure>(&attempt))
            return WorkerOutcome::failed(std::move(*failure));
        auto &directory = std::get<DensityAttemptDirectory>(attempt);
        const auto output = QDir(directory.path()).filePath(QStringLiteral("density.d"));

        std::optional<OperationFailure> sourceFailure;
        const auto rejectSource = [&sourceFailure](OperationFailure failure, cache::ErrorCode code,
                                      const QString &path = {}) {
            auto error = cache::makeError(code, cache::Phase::CacheRead, cache::Operation::Open,
                                          failure.densityError->detail);
            if (!path.isEmpty()) {
                // Add the path after makeError limits the reason.
                error.detail = QStringLiteral("Cannot resolve Point Cache at %1: %2").arg(path, error.detail);
                failure.densityError->detail = error.detail;
            }
            sourceFailure = std::move(failure);
            return error;
        };
        auto result = density::buildDensityMap({leased.path, expected, snapshot.cell, directory.path(), output, limits},
            {
                [&control](const density::BuildProgress &progress) {
                    control.report({operationPhase(progress.phase), progress.completed,
                        progress.total ? std::optional{progress.total} : std::nullopt});
                },
                [&control] { return control.cancelled(); },
                [&](void *opened) -> cache::Status {
                    // The resolver is a path observation. Verify the actual reader
                    // object before reading its header, while the lease denies writes/deletes.
                    auto repeated = persistence::resolveDatasetPath(leased.root, leased.relative);
                    if (!repeated)
                        return rejectSource(pathFailure(repeated.error()), cache::ErrorCode::OpenFailed, leased.path);
                    if (!repeated.value().exists)
                        return rejectSource(prepareFailure(BuildErrorCode::MissingCache,
                            QStringLiteral("Point Cache is missing")), cache::ErrorCode::OpenFailed, leased.path);
                    std::uint32_t systemCode = 0;
                    const auto actual = persistence::observeDatasetFileIdentity(opened, &systemCode);
                    if (!actual)
                        return rejectSource(pathFailure(actual.error(), systemCode), cache::ErrorCode::OpenFailed);
                    if (actual.value() != leased.identity || repeated.value().absolutePath != leased.path)
                        return rejectSource(prepareFailure(BuildErrorCode::SnapshotMismatch,
                            QStringLiteral("Point Cache no longer matches the leased binding")),
                            cache::ErrorCode::SourceChanged);
                    return cache::success();
                }
            });
        if (auto *error = std::get_if<BuildError>(&result)) {
            const auto status = error->code == BuildErrorCode::Cancelled ? WorkerStatus::Cancelled : WorkerStatus::Failed;
            auto failure = sourceFailure ? std::move(*sourceFailure) : buildFailure(std::move(*error));
            if (sourceFailure)
                failure.densityError->cacheError = std::move(error->cacheError);
            failure.densityDirectoryCleanupError = directory.discard();
            return status == WorkerStatus::Cancelled ? WorkerOutcome::cancelled(std::move(failure))
                : WorkerOutcome::failed(std::move(failure));
        }
        auto &product = std::get<density::BuildProduct>(result);
        DensityReadyProduct ready{product.file.path(), directory.path(), product.fingerprint,
                                  expected, product.grid, limits, product.metrics};
        return WorkerOutcome::success(std::make_unique<WorkerDensityProduct>(
            WorkerDensityProduct{std::move(directory), std::move(product), std::move(ready), expected, limits}));
    };
}

} // namespace cadcontour

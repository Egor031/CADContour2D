#include "project_open_v2_test_access.h"

#include "project_open_details.h"
#include "cache/windows_file_name.h"

#include <QFileInfo>
#include <QHash>

#define NOMINMAX
#include <Windows.h>
#include <fcntl.h>
#include <io.h>

#include <cerrno>
#include <cstring>

namespace cadcontour::persistence {
namespace {

using Hook = ProjectOpenV2TestAccess::Hook;

struct NativeLease {
    HANDLE handle;
    ~NativeLease() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    NativeLease(const NativeLease &) = delete;
    NativeLease &operator=(const NativeLease &) = delete;
    explicit NativeLease(HANDLE value) : handle(value) {}
};

Error cancelled()
{
    return {ErrorCode::Cancelled, {}, QStringLiteral("Project or Density Map preparation cancelled")};
}

Error resource()
{
    return {ErrorCode::ResourceExhausted, {}, QStringLiteral("Cannot allocate project or Density Map metadata")};
}

Error unsafePath(const QString &detail)
{
    return {ErrorCode::InvalidReference, QStringLiteral("path"), detail};
}

Error missingPath()
{
    return filesystemError(QStringLiteral("Dataset is missing"), ERROR_FILE_NOT_FOUND, QStringLiteral("path"));
}

} // namespace

namespace detail {

Result<QString> finalPath(HANDLE handle)
{
    constexpr DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    const auto capacity = GetFinalPathNameByHandleW(handle, nullptr, 0, flags);
    if (!capacity) {
        const auto code = GetLastError();
        return filesystemError(QStringLiteral("Cannot determine opened file path"), code, QStringLiteral("path"));
    }
    std::wstring name(capacity, L'\0');
    const auto length = GetFinalPathNameByHandleW(handle, name.data(), capacity, flags);
    if (!length) {
        const auto code = GetLastError();
        return filesystemError(QStringLiteral("Cannot read opened file path"), code, QStringLiteral("path"));
    }
    if (length >= capacity)
        return unsafePath(QStringLiteral("Opened file path changed during observation"));
    auto path = QDir::fromNativeSeparators(QString::fromWCharArray(name.data(), length));
    if (path.startsWith(u"//?/UNC/", Qt::CaseInsensitive))
        return QStringLiteral("//") + path.sliced(8);
    if (path.startsWith(u"//?/"))
        path.remove(0, 4);
    return path;
}

Result<QString> canonicalDirectory(const QString &path)
{
    const auto name = cache::file::nativeWindowsPath(path);
    const NativeLease lease(CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (lease.handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return filesystemError(QStringLiteral("Cannot open manifest directory"), code, QStringLiteral("path"));
    }
    auto final = finalPath(lease.handle);
    if (!final) return final.error();
    return QDir::cleanPath(final.value());
}

Result<std::unique_ptr<QFile>> openLeasedFile(const QString &path)
{
    const auto nativePath = cache::file::nativeWindowsPath(path);
    NativeLease lease(CreateFileW(nativePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (lease.handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return filesystemError(QStringLiteral("Cannot lease file for read"), code, QStringLiteral("path"));
    }
    auto device = std::make_unique<QFile>(path);
    const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(lease.handle),
        _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (descriptor == -1) {
        const auto code = errno;
        return Error{code == EMFILE || code == ENOMEM ? ErrorCode::ResourceExhausted : ErrorCode::FileIO,
            QStringLiteral("path"), QStringLiteral("Cannot create read descriptor (CRT %1)").arg(code)};
    }
    lease.handle = INVALID_HANDLE_VALUE; // the CRT descriptor now owns the original Win32 handle
    if (!device->open(descriptor, QIODevice::ReadOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
        _close(descriptor);
        return Error{ErrorCode::FileIO, QStringLiteral("path"), device->errorString().left(256)};
    }
    return device;
}

Result<DatasetFileIdentity> verifyBinding(HANDLE handle, const QString &root,
    const QString &relative, const QString &expectedAbsolute, QString *canonicalPath, std::uint32_t *peakOpenFiles)
{
    const auto identity = observeDatasetFileIdentity(handle);
    if (!identity) return identity.error();
    SetLastError(ERROR_SUCCESS);
    const auto type = GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN) {
        const auto code = GetLastError();
        if (code != ERROR_SUCCESS)
            return filesystemError(QStringLiteral("Cannot determine dataset file type"), code, QStringLiteral("path"));
    }
    if (type != FILE_TYPE_DISK)
        return unsafePath(QStringLiteral("Read lease does not refer to a disk file"));
    auto resolved = resolveDatasetPathAtCanonicalRoot(root, relative);
    if (!resolved) return resolved.error();
    if (!resolved.value().exists) return missingPath();
    const auto nativePath = cache::file::nativeWindowsPath(resolved.value().absolutePath);
    const NativeLease named(CreateFileW(nativePath.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (named.handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return filesystemError(QStringLiteral("Cannot observe the dataset at its expected name"), code, QStringLiteral("path"));
    }
    if (peakOpenFiles) *peakOpenFiles = 2;
    const auto namedIdentity = observeDatasetFileIdentity(named.handle);
    if (!namedIdentity) return namedIdentity.error();
    if (identity.value() != namedIdentity.value())
        return unsafePath(QStringLiteral("Expected dataset path refers to a different file"));
    auto path = finalPath(handle);
    if (!path) return path.error();
    if (CompareStringOrdinal(reinterpret_cast<LPCWCH>(path.value().utf16()), static_cast<int>(path.value().size()),
            reinterpret_cast<LPCWCH>(expectedAbsolute.utf16()), static_cast<int>(expectedAbsolute.size()),
            TRUE) != CSTR_EQUAL)
        return unsafePath(QStringLiteral("Read lease resolves outside the expected dataset path"));
    if (canonicalPath) *canonicalPath = std::move(path.value());
    return identity.value();
}

} // namespace detail

namespace {

using detail::canonicalDirectory;
using detail::openLeasedFile;
using detail::verifyBinding;

Result<ResolvedDatasetPath> resolvePhysicalLocation(const QString &root, const QString &relative)
{
    if (auto valid = validateDatasetRoot(root); !valid) return valid.error();
    const auto separator = root.endsWith(u'/') ? 0 : 1;
    if (relative.size() > 32767 - root.size() - separator)
        return unsafePath(QStringLiteral("Dataset path exceeds the Windows path length limit"));
    if (auto valid = validateDatasetPath(relative); !valid) return valid.error();

    // A formerly canonical directory can acquire a junction at any parent.
    // Start below the drive or share root; SMB share roots have no usable attributes.
    qsizetype start = 3;
    if (root.startsWith(u"//")) {
        const auto shareEnd = root.indexOf(u'/', root.indexOf(u'/', 2) + 1);
        start = shareEnd < 0 ? root.size() : shareEnd + 1;
    }
    for (auto end = root.indexOf(u'/', start); end >= 0; end = root.indexOf(u'/', end + 1)) {
        const auto name = cache::file::nativeWindowsPath(root.first(end));
        const auto attributes = GetFileAttributesW(name.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto code = GetLastError();
            return filesystemError(QStringLiteral("Cannot inspect dataset root parent"), code, QStringLiteral("path"));
        }
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return unsafePath(QStringLiteral("Dataset root crosses a reparse point or non-directory"));
    }
    return resolveDatasetPathAtCanonicalRoot(root, relative);
}

DensityReaderOpen unavailable(DensityReaderOpen outcome, Error error)
{
    outcome.availability.access = missingFileError(error.systemCode) ? DatasetAccess::Missing
        : error.code == ErrorCode::InvalidReference ? DatasetAccess::UnsafePath : DatasetAccess::FileIO;
    outcome.availability.pathError = std::move(error);
    return outcome;
}

DensityReaderOpen unreadable(DensityReaderOpen outcome, density::Error error, DatasetAccess access)
{
    outcome.availability.access = access;
    outcome.availability.readError = std::move(error);
    return outcome;
}

Result<DensityReaderOpen> openDensity(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel, const Hook &hook, std::uint32_t *peakOpenFiles = nullptr)
try {
    if (cancel && cancel()) return cancelled();
    DensityReaderOpen outcome;
    const auto path = resolvePhysicalLocation(binding.root, binding.relativePath);
    auto pathFailure = [&](Error error) -> Result<DensityReaderOpen> {
        if (error.code == ErrorCode::ResourceExhausted) return error;
        return unavailable(std::move(outcome), std::move(error));
    };
    if (!path) return pathFailure(path.error());
    if (!path.value().exists) {
        outcome.availability.access = DatasetAccess::Missing;
        return outcome;
    }
    const auto &absolute = path.value().absolutePath;
    auto injected = [&](DensityCheckPoint checkpoint) -> std::optional<Error> {
        const auto code = hook ? hook(checkpoint, absolute) : 0;
        if (!code) return {};
        return filesystemError(QStringLiteral("Cannot observe Density Map binding"), code, QStringLiteral("path"));
    };
    if (auto failure = injected(DensityCheckPoint::BeforeOpen))
        return pathFailure(std::move(*failure));
    auto device = openLeasedFile(absolute);
    if (!device) return pathFailure(device.error());
    if (peakOpenFiles && !*peakOpenFiles) *peakOpenFiles = 1;
    const auto handle = cache::file::nativeHandle(*device.value());
    if (auto failure = injected(DensityCheckPoint::BeforeIdentity))
        return pathFailure(std::move(*failure));
    const auto observed = verifyBinding(handle, binding.root, binding.relativePath, absolute, nullptr, peakOpenFiles);
    if (!observed) return pathFailure(observed.error());
    if (binding.formatVersion != density::tileFormatVersion || binding.tileSide != density::tileSide)
        return unreadable(std::move(outcome), {density::ErrorCode::UnsupportedVersion, density::Phase::Header,
            QStringLiteral("Unsupported Density Map binding profile")}, DatasetAccess::Unsupported);
    if (observed.value().size != binding.fingerprint.fileSize)
        return unreadable(std::move(outcome), {density::ErrorCode::Corrupt, density::Phase::Header,
            QStringLiteral("Density Map file size differs from the binding")}, DatasetAccess::Corrupt);

    auto opened = density::TileReader::openProtected(std::move(device.value()), budgets, cancel,
        &outcome.availability.reads);
    if (auto *error = std::get_if<density::Error>(&opened)) {
        switch (error->code) {
        case density::ErrorCode::Cancelled: return cancelled();
        case density::ErrorCode::BudgetExceeded:
            return Error{ErrorCode::BudgetExceeded, {}, error->detail};
        case density::ErrorCode::ResourceExhausted:
            return Error{ErrorCode::ResourceExhausted, {}, error->detail};
        case density::ErrorCode::UnsupportedVersion:
            return unreadable(std::move(outcome), std::move(*error), DatasetAccess::Unsupported);
        case density::ErrorCode::Io:
            return unreadable(std::move(outcome), std::move(*error), DatasetAccess::FileIO);
        default:
            return unreadable(std::move(outcome), std::move(*error), DatasetAccess::Corrupt);
        }
    }
    auto reader = std::move(std::get<std::unique_ptr<density::TileReader>>(opened));
    if (reader->dimensions() != binding.dimensions || reader->fingerprint() != binding.fingerprint)
        return unreadable(std::move(outcome), {density::ErrorCode::Corrupt, density::Phase::Header,
            QStringLiteral("Density Map dimensions or envelope fingerprint differ from the binding")}, DatasetAccess::Corrupt);
    if (auto failure = injected(DensityCheckPoint::BeforeRecheck))
        return pathFailure(std::move(*failure));
    const auto repeated = verifyBinding(handle, binding.root, binding.relativePath, absolute);
    if (!repeated) return pathFailure(repeated.error());
    if (observed.value() != repeated.value())
        return unreadable(std::move(outcome), {density::ErrorCode::Corrupt, density::Phase::Header,
            QStringLiteral("Density Map file identity changed during validation")}, DatasetAccess::Corrupt);
    if (cancel && cancel()) return cancelled();
    outcome.availability.identity = repeated.value();
    outcome.reader = std::move(reader);
    return outcome;
} catch (const std::bad_alloc &) { return resource(); }

QUuid uuid(DensityMapId id)
{
    return QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), id.bytes.size()));
}

Result<CacheAvailability> probePointCache(const DatasetLocationV2 &binding, const cache::CacheMetadata &metadata,
    cache::ResourceLimits limits, const density::Cancel &cancel, std::optional<DatasetFileIdentity> &observed,
    std::uint32_t &peakOpenFiles)
{
    CacheAvailability availability;
    auto unavailableCache = [&](Error error) -> Result<CacheAvailability> {
        if (error.code == ErrorCode::ResourceExhausted) return error;
        availability.access = missingFileError(error.systemCode) ? CacheAccess::Missing
            : error.code == ErrorCode::InvalidReference ? CacheAccess::UnsafePath : CacheAccess::FileIO;
        availability.pathError = std::move(error);
        return availability;
    };
    const auto path = resolvePhysicalLocation(binding.root, binding.relativePath);
    if (!path) return unavailableCache(path.error());
    if (!path.value().exists) {
        availability.access = CacheAccess::Missing;
        return availability;
    }
    const auto &absolute = path.value().absolutePath;
    auto device = openLeasedFile(absolute);
    if (!device) return unavailableCache(device.error());
    if (!peakOpenFiles) peakOpenFiles = 1;
    const auto handle = cache::file::nativeHandle(*device.value());
    const auto identity = verifyBinding(handle, binding.root, binding.relativePath, absolute, nullptr, &peakOpenFiles);
    if (!identity) return unavailableCache(identity.error());
    auto callback = &cancel;
    const auto pathLengthUtf16 = static_cast<std::uint64_t>(absolute.size());
    auto reader = cache::CacheReader::openProtected(
        std::move(device.value()), pathLengthUtf16, limits, [](void *context) noexcept {
            const auto &check = **static_cast<const density::Cancel **>(context);
            return check && check();
        }, &callback);
    if (!reader) {
        const auto &error = reader.error();
        if (error.code == cache::ErrorCode::Cancelled) return cancelled();
        if (error.code == cache::ErrorCode::ResourceExhausted)
            return Error{error.operation == cache::Operation::Open ? ErrorCode::BudgetExceeded
                : ErrorCode::ResourceExhausted, {}, error.detail};
        availability.cacheError = error;
        availability.access = error.code == cache::ErrorCode::UnsupportedFormat ? CacheAccess::Unsupported
            : error.code == cache::ErrorCode::CorruptCache || error.code == cache::ErrorCode::IncompleteCache
                ? CacheAccess::Corrupt : CacheAccess::FileIO;
        return availability;
    }
    availability.reads = reader.value()->statistics();
    const auto repeated = verifyBinding(handle, binding.root, binding.relativePath, absolute);
    if (!repeated) return unavailableCache(repeated.error());
    if (identity.value() != repeated.value() || !detail::pointCacheMetadataMatches(reader.value()->metadata(), metadata)) {
        availability.cacheError = cache::makeError(cache::ErrorCode::CorruptCache, cache::Phase::CacheRead,
            cache::Operation::Decode, QStringLiteral("Point Cache identity or metadata differs from the binding"));
        availability.access = CacheAccess::Corrupt;
        return availability;
    }
    observed = repeated.value();
    return availability;
}

QString mapField(DensityMapId id, RasterGridAxis axis = RasterGridAxis::None)
{
    auto field = QStringLiteral("densityMaps[%1]").arg(uuid(id).toString(QUuid::WithoutBraces));
    if (axis != RasterGridAxis::None) field += axis == RasterGridAxis::X ? u".grid.x" : u".grid.y";
    return field;
}

template<class Snapshot>
Result<Snapshot> readSnapshot(const QString &root, const QString &name, QString &path,
    ManifestLimits limits, QByteArray &digest, Result<Snapshot> (*read)(QIODevice &, ManifestLimits, QByteArray *))
{
    auto device = openLeasedFile(path);
    if (!device) return device.error();
    const auto handle = cache::file::nativeHandle(*device.value());
    const auto identity = verifyBinding(handle, root, name, path);
    if (!identity) return identity.error();
    auto snapshot = read(*device.value(), limits, &digest);
    if (!snapshot) return snapshot.error();
    const auto repeated = verifyBinding(handle, root, name, path, &path);
    if (!repeated) return repeated.error();
    if (identity.value() != repeated.value())
        return Error{ErrorCode::FileIO, {}, QStringLiteral("Manifest identity changed while reading")};
    return snapshot;
}

bool hasDatasetBudget(const OpenV2Limits &limits)
{
    return limits.pointCache.maxOpenFiles >= 2 && limits.pointCache.memoryBytes;
}

Error datasetBudgetExceeded()
{
    return {ErrorCode::BudgetExceeded, {}, QStringLiteral("Project preparation requires a reader budget and two file handles")};
}

Result<LoadedProjectV2> prepareDatasets(LoadedProjectV2 loaded, const DatasetLocationV2 &pointCacheLocation,
    std::span<const DatasetLocationV2> densityLocations, OpenV2Limits limits, const density::Cancel &cancel,
    const Hook &hook)
{
    if (cancel && cancel()) return cancelled();
    loaded.pointCache = detail::bindPointCache(loaded.snapshot.project, pointCacheLocation.root,
        pointCacheLocation.relativePath);
    auto pointCache = probePointCache(pointCacheLocation, loaded.snapshot.project.datasets.front().metadata,
        limits.pointCache, cancel, loaded.pointCacheIdentity, loaded.peakOpenFiles);
    if (!pointCache) return pointCache.error();
    loaded.pointCacheAvailability = std::move(pointCache.value());
    if (cancel && cancel()) return cancelled();

    QHash<QUuid, const DensityDatasetDescriptor *> descriptors;
    descriptors.reserve(static_cast<qsizetype>(loaded.snapshot.densityDatasets.size()));
    for (const auto &descriptor : loaded.snapshot.densityDatasets)
        descriptors.insert(uuid(descriptor.id), &descriptor);
    loaded.densityMaps.reserve(loaded.snapshot.densityMaps.size());
    for (std::size_t n = 0; n < loaded.snapshot.densityMaps.size(); ++n) {
        if (cancel && cancel()) return cancelled();
        const auto &map = loaded.snapshot.densityMaps[n];
        const auto *descriptor = descriptors.value(uuid(map.id));
        if (!descriptor || descriptor->fingerprint.envelopeSha256.size() != 32)
            return Error{ErrorCode::InconsistentState, mapField(map.id),
                QStringLiteral("Expected a Density Map descriptor with a complete fingerprint")};
        std::uint64_t spent = 0;
        auto grid = RasterGrid::create({map.bounds.minX, map.bounds.minY}, {map.bounds.maxX, map.bounds.maxY},
            map.cell, {limits.maxBoundaryComparisons - loaded.boundaryComparisons, cancel}, &spent);
        if (const auto *error = std::get_if<RasterGridError>(&grid)) {
            if (error->code == RasterGridErrorCode::Cancelled) return cancelled();
            if (error->code == RasterGridErrorCode::ValidationBudgetExceeded)
                return Error{ErrorCode::BudgetExceeded, mapField(map.id, error->axis),
                    QStringLiteral("Catalog RasterGrid boundary-comparison budget exhausted")};
            return Error{ErrorCode::InvalidValue, mapField(map.id, error->axis),
                QStringLiteral("Density Map RasterGrid cannot represent its boundaries")};
        }
        loaded.boundaryComparisons += spent; // create checked both axes against the remaining budget
        const auto &raster = std::get<RasterGrid>(grid);
        if (raster.width() != map.width || raster.height() != map.height)
            return Error{ErrorCode::InconsistentState, mapField(map.id),
                QStringLiteral("Derived RasterGrid dimensions differ from the manifest")};

        const auto location = densityLocations.empty() ? DatasetLocationV2{loaded.root, descriptor->relativePath}
                                                       : densityLocations[n];
        DensityBinding binding{location.root, location.relativePath, descriptor->formatVersion, map.tileSide,
            {map.width, map.height}, {descriptor->fingerprint.fileSize}};
        std::memcpy(binding.fingerprint.envelopeSha256.data(), descriptor->fingerprint.envelopeSha256.constData(),
            binding.fingerprint.envelopeSha256.size());
        auto opened = openDensity(binding, limits.density, cancel, hook, &loaded.peakOpenFiles);
        if (!opened) {
            auto error = opened.error();
            if (error.code != ErrorCode::Cancelled) error.field = mapField(map.id);
            return error;
        }
        opened.value().reader.reset(); // no handles or indexes survive this map's probe
        loaded.densityMaps.push_back({map.id, raster, {}, std::move(binding),
            std::move(opened.value().availability)});
    }
    if (cancel && cancel()) return cancelled();
    return loaded;
}

template<class Snapshot>
Result<Snapshot> readOpenSnapshot(const QString &path, ManifestLimits limits, LoadedProjectV2 &location,
    Result<Snapshot> (*read)(QIODevice &, ManifestLimits, QByteArray *))
{
    const QFileInfo selected(path);
    if (!selected.isAbsolute() || selected.suffix().compare(u"pc2dproj", Qt::CaseInsensitive) != 0
        || !validateDatasetPath(selected.fileName()))
        return unsafePath(QStringLiteral("Expected an absolute .pc2dproj path"));
    auto root = canonicalDirectory(selected.absolutePath());
    if (!root) return root.error();
    auto manifest = resolveDatasetPathAtCanonicalRoot(root.value(), selected.fileName());
    if (!manifest) return manifest.error();
    if (!manifest.value().exists) return missingPath();
    location.root = std::move(root.value());
    location.manifestPath = manifest.value().absolutePath;
    return readSnapshot(location.root, selected.fileName(), location.manifestPath, limits,
        location.manifestDigest, read);
}

Result<LoadedProjectV2> prepareOpen(const QString &path, OpenV2Limits limits,
    const density::Cancel &cancel, const Hook &hook)
try {
    if (cancel && cancel()) return cancelled();
    if (!hasDatasetBudget(limits)) return datasetBudgetExceeded();
    LoadedProjectV2 loaded;
    loaded.peakOpenFiles = 2; // manifest lease and one temporary observation of its current name
    auto snapshot = readOpenSnapshot(path, limits.manifest, loaded, readManifestV2);
    if (!snapshot && snapshot.error().admissionBudgetExceeded)
        return Error{ErrorCode::BudgetExceeded, snapshot.error().field, snapshot.error().detail};
    if (!snapshot) return snapshot.error();
    loaded.snapshot = std::move(snapshot.value());
    const DatasetLocationV2 pointCache{loaded.root, loaded.snapshot.project.datasets.front().relativePath};
    return prepareDatasets(std::move(loaded), pointCache, {}, limits, cancel, hook);
} catch (const std::bad_alloc &) { return resource(); }

} // namespace

Result<DensityAvailability> probeDensity(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel)
{
    auto opened = openDensityReader(binding, budgets, cancel);
    if (!opened) return opened.error();
    return std::move(opened.value().availability);
}

Result<DensityReaderOpen> openDensityReader(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel)
{
    return openDensity(binding, budgets, cancel, {});
}

Result<LoadedProjectV2> prepareProjectV2(ProjectSnapshotV2 snapshot, const DatasetLocationV2 &pointCache,
    std::span<const DatasetLocationV2> densityMaps, OpenV2Limits limits, const density::Cancel &cancel)
try {
    if (cancel && cancel()) return cancelled();
    if (!hasDatasetBudget(limits)) return datasetBudgetExceeded();
    if (snapshot.project.datasets.size() != 1 || snapshot.densityMaps.size() != densityMaps.size())
        return Error{ErrorCode::InconsistentState, {}, QStringLiteral("Physical bindings do not match the project catalog")};
    LoadedProjectV2 loaded;
    loaded.snapshot = std::move(snapshot);
    return prepareDatasets(std::move(loaded), pointCache, densityMaps, limits, cancel, {});
} catch (const std::bad_alloc &) { return resource(); }

Result<LoadedProjectV2> loadProjectV2(const QString &manifestPath, OpenV2Limits limits, const density::Cancel &cancel)
{
    return prepareOpen(manifestPath, limits, cancel, {});
}

Result<VersionedLoadedProject> loadVersionedProject(const QString &path, OpenV2Limits limits,
    const density::Cancel &cancel)
try {
    if (cancel && cancel()) return cancelled();
    if (!hasDatasetBudget(limits)) return datasetBudgetExceeded();
    LoadedProjectV2 loaded;
    auto snapshot = readOpenSnapshot(path, limits.manifest, loaded, readVersionedManifest);
    if (!snapshot) return snapshot.error();
    if (cancel && cancel()) return cancelled();
    if (auto *legacy = std::get_if<ProjectSnapshot>(&snapshot.value())) {
        auto currentCancel = &cancel;
        auto project = detail::prepareLegacyProject(std::move(*legacy), std::move(loaded.root),
            std::move(loaded.manifestPath), std::move(loaded.manifestDigest), limits.pointCache,
            [](void *context) noexcept {
                const auto &check = **static_cast<const density::Cancel **>(context);
                return check && check();
            }, &currentCancel);
        if (!project) return project.error();
        return VersionedLoadedProject{std::move(project.value())};
    }
    loaded.peakOpenFiles = 2;
    loaded.snapshot = std::get<ProjectSnapshotV2>(std::move(snapshot.value()));
    const DatasetLocationV2 pointCache{loaded.root, loaded.snapshot.project.datasets.front().relativePath};
    auto project = prepareDatasets(std::move(loaded), pointCache, {}, limits, cancel, {});
    if (!project) return project.error();
    return VersionedLoadedProject{std::move(project.value())};
} catch (const std::bad_alloc &) { return resource(); }

Result<LoadedProjectV2> ProjectOpenV2TestAccess::loadProject(const QString &path, OpenV2Limits limits,
    const density::Cancel &cancel, const Hook &hook)
{
    return prepareOpen(path, limits, cancel, hook);
}

Result<DensityReaderOpen> ProjectOpenV2TestAccess::openReader(const DensityBinding &binding, density::TileBudgets budgets,
    const density::Cancel &cancel, const Hook &hook)
{
    return openDensity(binding, budgets, cancel, hook);
}

} // namespace cadcontour::persistence

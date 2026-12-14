#include "save_transaction_v2_test_access.h"

#include "project_open_details.h"
#include "save_datasets_v2.h"
#include "save_file_protocol.h"
#include "cache/windows_file_name.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <exception>
#include <limits>

namespace cadcontour::persistence {
namespace {

template<class Id> QUuid uuid(const Id &id)
{
    return QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), id.bytes.size()));
}

bool samePath(QStringView left, QStringView right)
{
    if (left.size() != right.size() || left.size() > std::numeric_limits<int>::max()) return false;
    return CompareStringOrdinal(reinterpret_cast<LPCWCH>(left.utf16()), static_cast<int>(left.size()),
        reinterpret_cast<LPCWCH>(right.utf16()), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

struct CloseHandleOnce {
    void operator()(void *handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleOnce>;

struct DirectoryGuard {
    QString path;
    Handle handle;
    std::uint64_t volume;
    std::uint64_t id;
};

struct DatasetWork {
    SaveDatasetId id;
    detail::SaveDatasetSpec source;
    detail::SaveDatasetSpec target;
    DensityDatasetDescriptor *descriptor = nullptr;
    bool publishedSlot = false;
    bool emptySlot = false;
    std::optional<DatasetOmission> historicalOmission;
    std::optional<DatasetFileIdentity> unavailableIdentity;
    std::optional<std::uint32_t> unavailablePathError;
    detail::DatasetAttempt attempt;
};

SaveError fixedError(SaveErrorCode code, SavePhase phase, const char *description, std::uint32_t native = 0) noexcept
{
    SaveError error{code, phase, native};
    if (description) {
        std::size_t count = 0;
        while (count + 1 < error.detail.size() && description[count]) ++count;
        std::memcpy(error.detail.data(), description, count);
    }
    return error;
}

void hashValue(QCryptographicHash &hash, std::uint64_t value)
{
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(&value), sizeof(value)));
}

void hashText(QCryptographicHash &hash, QStringView text)
{
    hashValue(hash, static_cast<std::uint64_t>(text.size()));
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(text.utf16()), text.size() * sizeof(char16_t)));
}

bool sameProposal(const SaveAsConsentV2 &left, const SaveAsConsentV2 &right)
{
    return left.contextId == right.contextId && samePath(left.canonicalTarget, right.canonicalTarget)
        && left.captureDigest == right.captureDigest && left.targetVolume == right.targetVolume
        && left.targetDirectory == right.targetDirectory && left.omissions == right.omissions;
}

bool sameDensityMetadata(const DensityMapMetadata &previous, const DensityMapMetadata &current)
{
    return previous.cacheId == current.cacheId
        && std::bit_cast<std::uint64_t>(previous.cell) == std::bit_cast<std::uint64_t>(current.cell)
        && previous.width == current.width && previous.height == current.height && previous.method == current.method
        && previous.tileSide == current.tileSide && previous.constructionGroupSide == current.constructionGroupSide;
}

SaveErrorCode storageErrorCode(const Error &error, SaveErrorCode fallback)
{
    if (error.code == ErrorCode::ResourceExhausted || error.code == ErrorCode::BudgetExceeded)
        return SaveErrorCode::ResourceUnavailable;
    if (error.code == ErrorCode::Cancelled) return SaveErrorCode::Cancelled;
    return fallback;
}

} // namespace

struct SaveTransactionV2::TestHooks : SaveTransactionV2TestAccess::Hooks {};

struct SaveTransactionV2::Impl {
    SaveInputV2 input;
    SaveCallbacks callbacks;
    std::shared_ptr<TestHooks> hooks;
    SavePhase phase = SavePhase::Target;
    std::optional<SaveDatasetId> currentDataset;
    SaveV2Metrics metrics;
    detail::DatasetTransferContext transfer;
    QString root;
    QString target;
    QString leaf;
    std::vector<DirectoryGuard> directories;
    std::unique_ptr<QLockFile> lock;
    const SavedProject *previousV1 = nullptr;
    const SavedProjectV2 *previousV2 = nullptr;
    QString previousPath;
    QByteArray previousDigest;
    const ProjectSnapshot *previousIds = nullptr;
    std::optional<ProjectSnapshot> verifiedV1;
    std::optional<ProjectSnapshotV2> verifiedV2;
    bool reuse = false;
    bool terminal = false;
    bool replacementStarted = false;
    std::vector<DatasetWork> datasets;
    std::uint64_t retainedDatasetHandles = 0;
    std::unique_ptr<QSaveFile> replacement;
    std::optional<cache::PublishedFile> newManifest;
    std::shared_ptr<const SavedProjectV2> result;

    Impl(SaveInputV2 input, SaveCallbacks callbacks, std::shared_ptr<TestHooks> hooks)
        : input(std::move(input)), callbacks(std::move(callbacks)), hooks(std::move(hooks)),
          transfer{this->input.limits, metrics, this->callbacks, [this](SavePhase p) { step(p); }}
    {
        if (this->hooks) {
            transfer.write = this->hooks->write;
            transfer.read = this->hooks->read;
            transfer.availableBytes = this->hooks->availableBytes;
        }
    }

    [[noreturn]] void fail(SaveErrorCode code, const char *description, std::uint32_t native = 0) const
    {
        throw SaveErrorV2{fixedError(code, phase, description, native), currentDataset, {}};
    }

    [[noreturn]] void fail(const Error &error, SaveErrorCode fallback) const
    {
        const auto text = error.detail.toUtf8();
        fail(storageErrorCode(error, fallback), text.constData(), error.systemCode);
    }

    [[noreturn]] void failWindows(SaveErrorCode fallback, const char *description, DWORD code) const
    {
        fail(storageErrorCode(filesystemError(QString::fromLatin1(description), code), fallback), description, code);
    }

    [[noreturn]] void fail(const SaveError &error, std::optional<DatasetOmission> reason = {}) const
    {
        throw SaveErrorV2{error, currentDataset, reason};
    }

    void step(SavePhase next, bool cancellable = true)
    {
        phase = next;
        if (hooks && hooks->phase) hooks->phase(next);
        if (cancellable && callbacks.cancelled && callbacks.cancelled())
            fail(SaveErrorCode::Cancelled, "Save cancelled before publication permission");
    }

    void observeHandles(std::uint32_t extra)
    {
        const auto current = retainedDatasetHandles + directories.size() + (lock ? 1U : 0U)
            + ((replacement || newManifest) ? 1U : 0U);
        if (current > input.limits.maxOpenFiles || extra > input.limits.maxOpenFiles - current)
            fail(SaveErrorCode::ResourceUnavailable, "Save open-file budget exhausted");
        transfer.liveHandles = static_cast<std::uint32_t>(current);
        metrics.peakOpenFiles = std::max(metrics.peakOpenFiles, static_cast<std::uint32_t>(current + extra));
    }

    void observeWorking(std::uint64_t bytes)
    {
        if (bytes > input.limits.maxWorkingBytes)
            fail(SaveErrorCode::ResourceUnavailable, "Save working-buffer budget exhausted");
        metrics.peakWorkingBytes = std::max(metrics.peakWorkingBytes, bytes);
    }

    ManifestLimits manifestLimits() const
    {
        auto limits = input.limits.validation.manifest;
        limits.maxBytes = std::min(limits.maxBytes, input.limits.maxWorkingBytes);
        return limits;
    }

    void addManifestRead(std::uint64_t bytes)
    {
        if (bytes > std::numeric_limits<std::uint64_t>::max() - metrics.manifestReadBytes)
            fail(SaveErrorCode::ResourceUnavailable, "Save manifest counter overflow");
        metrics.manifestReadBytes += bytes;
    }

    DirectoryGuard pinDirectory(const QString &path)
    {
        const auto name = cache::file::nativeWindowsPath(path);
        const auto opened = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (opened == INVALID_HANDLE_VALUE) failWindows(SaveErrorCode::InvalidTarget, "Cannot retain directory", GetLastError());
        Handle handle(opened);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(opened, &info))
            failWindows(SaveErrorCode::FileIO, "Cannot observe retained directory", GetLastError());
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            fail(SaveErrorCode::InvalidTarget, "Expected a physical directory without reparsing");
        const auto actual = detail::finalPath(opened);
        if (!actual) fail(actual.error(), SaveErrorCode::InvalidTarget);
        if (!samePath(QDir::cleanPath(actual.value()), path))
            fail(SaveErrorCode::InvalidTarget, "Directory identity resolves outside its expected path");
        return {path, std::move(handle), info.dwVolumeSerialNumber,
            (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
    }

    void checkDirectories()
    {
        observeHandles(1);
        for (const auto &current : directories) {
            const auto checked = pinDirectory(current.path);
            if (checked.volume != current.volume || checked.id != current.id)
                fail(SaveErrorCode::Conflict, "Directory identity changed during save");
        }
    }

    ResolvedDatasetPath resolve(const QString &relative)
    {
        auto resolved = resolveDatasetPathAtCanonicalRoot(root, relative);
        if (!resolved) fail(resolved.error(), SaveErrorCode::InvalidTarget);
        return std::move(resolved.value());
    }

    void resolveBaseline()
    {
        if (const auto *v1 = std::get_if<std::shared_ptr<const SavedProject>>(&input.previous)) {
            if (!*v1) fail(SaveErrorCode::InvalidSnapshot, "Missing v1 save baseline");
            previousV1 = v1->get();
            previousPath = previousV1->manifestPath;
            previousDigest = previousV1->manifestDigest;
            previousIds = &previousV1->snapshot;
        }
        if (const auto *v2 = std::get_if<std::shared_ptr<const SavedProjectV2>>(&input.previous)) {
            if (!*v2) fail(SaveErrorCode::InvalidSnapshot, "Missing v2 save baseline");
            previousV2 = v2->get();
            previousPath = previousV2->manifestPath;
            previousDigest = previousV2->manifestDigest;
            previousIds = &previousV2->snapshot.project;
        }
        if (previousIds && (previousIds->projectId != input.snapshot.project.projectId || previousDigest.size() != 32
            || !QFileInfo(previousPath).isAbsolute()))
            fail(SaveErrorCode::InvalidSnapshot, "Save baseline is incomplete or belongs to another project");
        if (input.targetPath.isEmpty() && previousIds && !input.saveAs) input.targetPath = previousPath;
    }

    void resolveTarget()
    {
        resolveBaseline();
        const QFileInfo requested(input.targetPath);
        if (!requested.isAbsolute() || requested.suffix().compare(u"pc2dproj", Qt::CaseInsensitive) != 0
            || !validateDatasetPath(requested.fileName()))
            fail(SaveErrorCode::InvalidTarget, "Expected an absolute .pc2dproj target");
        const auto parent = requested.absolutePath();
        observeHandles(1);
        auto canonical = detail::canonicalDirectory(parent);
        if (!canonical && missingFileError(canonical.error().systemCode) && (!previousIds || input.saveAs)) {
            if (!QDir().mkpath(parent)) fail(SaveErrorCode::FileIO, "Cannot create project directory");
            canonical = detail::canonicalDirectory(parent);
        }
        if (!canonical) fail(canonical.error(), SaveErrorCode::InvalidTarget);
        root = std::move(canonical.value());
        directories.push_back(pinDirectory(root));
        leaf = requested.fileName();
        target = QDir(root).filePath(leaf);
        if (previousIds) {
            const QFileInfo previous(previousPath);
            observeHandles(1);
            const auto prior = detail::canonicalDirectory(previous.absolutePath());
            reuse = prior ? samePath(root, prior.value()) : samePath(root, QDir::cleanPath(previous.absolutePath()));
            if (reuse && !samePath(leaf, previous.fileName()))
                fail(SaveErrorCode::Conflict, "Save As within the current directory requires the current manifest name");
            if (!reuse && !input.saveAs) fail(SaveErrorCode::InvalidTarget, "Use Save As to change the destination");
        }
        if (input.consent && (!input.saveAs || reuse))
            fail(SaveErrorCode::InvalidTarget, "Partial publication requires Save As into a new directory");
        resolve(QStringLiteral(".pc2d-save.lock"));
        observeHandles(1);
        lock = detail::lockSaveDirectory(root, true);
        if (!lock) fail(SaveErrorCode::Locked, "The project directory is locked");
    }

    void checkBaseline(const ResolvedDatasetPath &path, bool firstCheck)
    {
        if (!path.exists) fail(SaveErrorCode::Conflict, "The published manifest disappeared");
        observeHandles(2);
        auto file = detail::openLeasedFile(path.absolutePath);
        if (!file) fail(file.error(), SaveErrorCode::Conflict);
        const auto handle = cache::file::nativeHandle(*file.value());
        const auto identity = detail::verifyBinding(handle, root, leaf, path.absolutePath);
        if (!identity) fail(identity.error(), SaveErrorCode::Conflict);
        observeWorking(identity.value().size);

        QByteArray digest;
        const auto checkIds = [&](const ProjectSnapshot &observed) {
            if (observed.projectId != previousIds->projectId || observed.storageId != previousIds->storageId
                || observed.snapshotId != previousIds->snapshotId || digest != previousDigest)
                fail(SaveErrorCode::Conflict, "Published manifest differs from the saved baseline");
        };
        if (previousV1) {
            auto snapshot = readManifest(*file.value(), manifestLimits(), &digest);
            if (!snapshot) fail(snapshot.error(), SaveErrorCode::Conflict);
            checkIds(snapshot.value());
            if (firstCheck) verifiedV1 = std::move(snapshot.value());
        } else {
            auto snapshot = readManifestV2(*file.value(), manifestLimits(), &digest);
            if (!snapshot) fail(snapshot.error(), SaveErrorCode::Conflict);
            checkIds(snapshot.value().project);
            if (firstCheck) verifiedV2 = std::move(snapshot.value());
        }
        addManifestRead(identity.value().size);
        const auto confirmed = detail::verifyBinding(handle, root, leaf, path.absolutePath);
        if (!confirmed) fail(confirmed.error(), SaveErrorCode::Conflict);
        if (confirmed.value() != identity.value()) fail(SaveErrorCode::Conflict, "Manifest changed while reading");
    }

    void checkTarget(bool firstCheck = false)
    {
        checkDirectories();
        const auto selected = resolve(leaf);
        if (!reuse && selected.exists) fail(SaveErrorCode::Conflict, "Destination manifest already exists");
        {
            observeHandles(1);
            QDirIterator entries(root, {QStringLiteral("*.pc2dproj")}, QDir::Files | QDir::Hidden | QDir::System);
            while (entries.hasNext()) {
                entries.next();
                if (!reuse || !samePath(entries.fileName(), leaf))
                    fail(SaveErrorCode::Conflict, "Directory contains another project manifest");
            }
        }
        if (reuse) checkBaseline(selected, firstCheck);
    }

    void checkNewData()
    {
        const auto dataPath = cache::file::nativeWindowsPath(QDir(root).filePath(QStringLiteral("data")));
        if (GetFileAttributesW(dataPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            fail(SaveErrorCode::Conflict, "New destination already contains a data entry");
        const auto code = GetLastError();
        if (!missingFileError(code)) failWindows(SaveErrorCode::FileIO, "Cannot inspect destination data entry", code);
    }

    void validateGrid(const DensityMapMetadata &map)
    {
        const auto allowance = input.limits.validation.maxBoundaryComparisons - metrics.boundaryComparisons;
        std::uint64_t spent = 0;
        auto raster = RasterGrid::create({map.bounds.minX, map.bounds.minY}, {map.bounds.maxX, map.bounds.maxY},
            map.cell, {allowance, callbacks.cancelled}, &spent);
        if (const auto *error = std::get_if<RasterGridError>(&raster)) {
            if (error->code == RasterGridErrorCode::Cancelled) fail(SaveErrorCode::Cancelled, "RasterGrid validation cancelled");
            if (error->code == RasterGridErrorCode::ValidationBudgetExceeded)
                fail(SaveErrorCode::ResourceUnavailable, "Catalog RasterGrid boundary-comparison budget exhausted");
            fail(SaveErrorCode::InvalidSnapshot, "Density Map RasterGrid cannot represent its boundaries");
        }
        metrics.boundaryComparisons += spent;
        const auto &grid = std::get<RasterGrid>(raster);
        if (grid.width() != map.width || grid.height() != map.height)
            fail(SaveErrorCode::InvalidSnapshot, "Density Map dimensions differ from its verified RasterGrid");
    }

    bool bindingUsesSlot(const detail::SaveDatasetSpec &source, const detail::SaveDatasetSpec &destination)
    {
        return samePath(source.relativePath, destination.relativePath) && samePath(source.root, root);
    }

    void selectPublishedBindings()
    {
        const auto &publishedCache = previousV2 ? previousV2->pointCache : previousV1->content;
        if (!input.pointCache.location || !publishedCache.location)
            fail(SaveErrorCode::InvalidSnapshot, "Missing Point Cache binding");
        const auto &working = *input.pointCache.location;
        const auto &published = *publishedCache.location;
        if (working.storageDirectory != published.storageDirectory
            || working.relativeCachePath != published.relativeCachePath) {
            input.pointCache.location = publishedCache.location;
            input.pointCacheIdentity = previousV2 ? previousV2->pointCacheIdentity : previousV1->datasetIdentity;
        }
        if (!previousV2) return;

        QHash<QUuid, SaveDensitySource *> byId;
        byId.reserve(static_cast<qsizetype>(input.density.size()));
        for (auto &item : input.density) byId.insert(uuid(item.id), &item);
        for (const auto &slot : previousV2->density) {
            auto *source = byId.value(uuid(slot.id));
            if (!source)
                throw SaveErrorV2{fixedError(SaveErrorCode::Conflict, SavePhase::Source,
                    "The saved catalog contains a map absent from working state. Use Save As in a new directory."), slot.id, {}};
            if (source->binding.root != slot.binding.root || source->binding.relativePath != slot.binding.relativePath) {
                source->binding.root = slot.binding.root;
                source->binding.relativePath = slot.binding.relativePath;
                source->identity = slot.identity;
            }
        }
    }

    std::optional<DatasetFileIdentity> publishedGuard(const std::optional<DatasetFileIdentity> &selected,
        const std::optional<DatasetFileIdentity> &baseline) const
    {
        // After selecting published bindings, the captured observation belongs to this slot.
        if (selected && (input.usePublishedBindings || !baseline)) return selected;
        return baseline;
    }

    void planDatasets(QUuid storage)
    {
        auto &snapshot = input.snapshot;
        auto &cacheDescriptor = snapshot.project.datasets.front();
        const auto &cacheMetadata = cacheDescriptor.metadata;
        currentDataset = cacheMetadata.id;
        const auto &pointCache = input.pointCache;
        const auto imported = detail::bindPointCache(snapshot.project, root);
        const cache::CacheMetadata actual{pointCache.cacheId, pointCache.pointCount,
            {pointCache.minimum.x, pointCache.minimum.y, pointCache.maximum.x, pointCache.maximum.y}, pointCache.hasNonZeroZ};
        if (!pointCache.location || !detail::pointCacheMetadataMatches(actual, cacheMetadata)
            || pointCache.sourcePath != imported.sourcePath || pointCache.sourceBytes != imported.sourceBytes
            || pointCache.sourceLines != imported.sourceLines)
            fail(SaveErrorCode::InvalidSnapshot, "Point Cache provenance or binding does not match the captured snapshot");
        cacheDescriptor.relativePath = pointCacheRelativePath(storage, cacheMetadata.id);
        DatasetWork cacheWork{cacheMetadata.id,
            {QDir::fromNativeSeparators(QString::fromStdWString(pointCache.location->storageDirectory.wstring())),
                QString::fromStdWString(pointCache.location->relativeCachePath.generic_wstring()),
                cacheMetadata, input.pointCacheIdentity},
            {root, cacheDescriptor.relativePath, cacheMetadata, {}}};
        if (reuse) {
            const auto &old = verifiedV2 ? verifiedV2->project : *verifiedV1;
            if (!detail::pointCacheMetadataMatches(cacheMetadata, old.datasets.front().metadata)
                || !bindingUsesSlot(cacheWork.source, cacheWork.target))
                fail(SaveErrorCode::ChangedDataset, "The saved Point Cache does not match the captured binding");
            cacheWork.publishedSlot = true;
            cacheWork.target.identity = publishedGuard(cacheWork.source.identity,
                previousV2 ? previousV2->pointCacheIdentity : previousV1->datasetIdentity);
            cacheWork.historicalOmission = verifiedV2 ? verifiedV2->pointCacheOmission : std::nullopt;
        }
        // The codec has admitted the catalog size, validating every descriptor and logical ID.
        datasets.reserve(snapshot.densityMaps.size() + 1);
        datasets.push_back(std::move(cacheWork));

        if (input.density.size() != snapshot.densityMaps.size())
            fail(SaveErrorCode::InvalidSnapshot, "Expected one source binding per captured Density Map");
        QHash<QUuid, DensityDatasetDescriptor *> descriptors;
        for (auto &item : snapshot.densityDatasets) descriptors.insert(uuid(item.id), &item);
        QHash<QUuid, const SaveDensitySource *> sources;
        for (const auto &source : input.density) sources.insert(uuid(source.id), &source);
        if (sources.size() != static_cast<qsizetype>(input.density.size()))
            fail(SaveErrorCode::InvalidSnapshot, "Duplicate Density Map source binding");

        QHash<QUuid, const DensityMapMetadata *> oldMaps;
        QHash<QUuid, const DensityDatasetDescriptor *> oldDescriptors;
        QHash<QUuid, const SaveDensitySource *> oldSources;
        if (verifiedV2) {
            for (const auto &map : verifiedV2->densityMaps) oldMaps.insert(uuid(map.id), &map);
            for (const auto &item : verifiedV2->densityDatasets) oldDescriptors.insert(uuid(item.id), &item);
            for (const auto &source : previousV2->density) oldSources.insert(uuid(source.id), &source);
        }

        for (const auto &map : snapshot.densityMaps) {
            currentDataset = map.id;
            validateGrid(map);
            const auto key = uuid(map.id);
            auto &descriptor = *descriptors.value(key);
            const auto *source = sources.value(key);
            DensityFileFingerprint fingerprint{descriptor.fingerprint.fileSize};
            std::memcpy(fingerprint.envelopeSha256.data(), descriptor.fingerprint.envelopeSha256.constData(),
                fingerprint.envelopeSha256.size());
            const density::TileDimensions dimensions{map.width, map.height};
            if (!source || source->binding.formatVersion != descriptor.formatVersion || source->binding.tileSide != map.tileSide
                || source->binding.dimensions != dimensions || source->binding.fingerprint != fingerprint)
                fail(SaveErrorCode::InvalidSnapshot, "Density source binding does not match the captured descriptor");
            descriptor.relativePath = densityRelativePath(storage, descriptor.id);
            DensityBinding destination{root, descriptor.relativePath, descriptor.formatVersion, map.tileSide, dimensions, fingerprint};
            DatasetWork work{map.id, {source->binding.root, source->binding.relativePath, source->binding, source->identity},
                {root, descriptor.relativePath, std::move(destination), {}}, &descriptor};
            if (const auto *old = oldDescriptors.value(key)) {
                if (old->formatVersion != descriptor.formatVersion || old->fingerprint.fileSize != fingerprint.fileSize
                    || old->fingerprint.envelopeSha256 != descriptor.fingerprint.envelopeSha256
                    || !sameDensityMetadata(*oldMaps.value(key), map) || !bindingUsesSlot(work.source, work.target))
                    fail(SaveErrorCode::ChangedDataset, "Saved Density Map does not match the captured binding");
                work.publishedSlot = true;
                const auto *oldSource = oldSources.value(key);
                work.target.identity = publishedGuard(work.source.identity,
                    oldSource ? oldSource->identity : std::nullopt);
                work.historicalOmission = old->omission;
            }
            datasets.push_back(std::move(work));
        }
        currentDataset.reset();
    }

    SaveAsConsentV2 proposalFor(const QByteArray &capture)
    {
        QCryptographicHash digest(QCryptographicHash::Sha256);
        hashValue(digest, static_cast<std::uint64_t>(capture.size()));
        digest.addData(capture);
        hashText(digest, QString::fromStdString(input.pointCache.location->storageId));
        for (const auto &work : datasets) {
            hashText(digest, work.source.root);
            hashText(digest, work.source.relativePath);
            const auto &identity = work.source.identity;
            hashValue(digest, identity.has_value() ? 1 : 0);
            if (identity) {
                hashValue(digest, identity->volume);
                hashValue(digest, identity->file);
                hashValue(digest, identity->size);
                hashValue(digest, identity->modified);
                hashValue(digest, identity->changed);
            }
        }
        return {input.contextId, target, digest.result(), directories.front().volume, directories.front().id, {}};
    }

    std::optional<DatasetFileIdentity> observeUnavailable(const ResolvedDatasetPath &path, const QString &relative)
    {
        if (!path.exists) return {};
        observeHandles(2);
        const auto name = cache::file::nativeWindowsPath(path.absolutePath);
        const auto opened = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (opened == INVALID_HANDLE_VALUE) {
            const auto code = GetLastError();
            if (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION
                || code == ERROR_NETWORK_ACCESS_DENIED) return {};
            failWindows(SaveErrorCode::ChangedDataset, "Cannot re-observe unavailable dataset", code);
        }
        Handle handle(opened);
        auto identity = detail::verifyBinding(opened, root, relative, path.absolutePath);
        if (!identity) fail(identity.error(), SaveErrorCode::ChangedDataset);
        return identity.value();
    }

    void prepareDataset(DatasetWork &work, SaveAsConsentV2 *proposal)
    {
        currentDataset = work.id;
        step(SavePhase::Source);
        observeHandles(0);
        if (work.publishedSlot) {
            const auto slot = resolveDatasetPathAtCanonicalRoot(root, work.target.relativePath);
            auto attempted = detail::probeSaveDataset(work.target, transfer);
            if (!attempted) fail(attempted.error());
            work.attempt = std::move(attempted.value());
            if (work.attempt.unavailable) {
                if (!verifiedV2) failUnavailable(work.attempt);
                if (!slot) {
                    if (slot.error().code != ErrorCode::FileIO || work.attempt.unavailable != DatasetOmission::Inaccessible
                        || !work.attempt.unavailableError || work.attempt.unavailableError->systemCode != slot.error().systemCode)
                        fail(slot.error(), SaveErrorCode::InvalidTarget);
                    work.unavailablePathError = slot.error().systemCode;
                } else {
                    work.emptySlot = !slot.value().exists;
                    const auto identity = observeUnavailable(slot.value(), work.target.relativePath);
                    if (identity && work.target.identity && *identity != *work.target.identity)
                        fail(SaveErrorCode::ChangedDataset, "Unavailable dataset differs from its retained file identity");
                    work.unavailableIdentity = identity;
                }
            } else if (!slot || !slot.value().exists) {
                fail(SaveErrorCode::ChangedDataset, "Dataset slot changed during its availability probe");
            }
        } else {
            const auto slot = resolve(work.target.relativePath);
            if (slot.exists && !reuse) fail(SaveErrorCode::Conflict, "A foreign file occupies a new dataset slot");
            const auto stagePath = QDir(root).filePath(QStringLiteral(".save-dataset"));
            auto attempted = slot.exists ? detail::adoptSaveDataset(work.source, work.target, transfer)
                : detail::stageSaveDataset(work.source, stagePath, transfer);
            if (!attempted) fail(attempted.error());
            work.attempt = std::move(attempted.value());
            if (work.attempt.unavailable) {
                if (slot.exists) fail(SaveErrorCode::Conflict, "Cannot prove the existing slot contains the captured dataset");
                if (!proposal) failUnavailable(work.attempt);
                work.emptySlot = true;
                proposal->omissions.push_back({work.id, *work.attempt.unavailable});
            }
        }
        retainedDatasetHandles += work.attempt.retainedHandles();
        if (work.attempt.lease) retainDatasetDirectories(work.target.relativePath, false);
        if (callbacks.cancelled && callbacks.cancelled()) fail(SaveErrorCode::Cancelled, "Save cancelled before Ready");
    }

    [[noreturn]] void failUnavailable(const detail::DatasetAttempt &attempt) const
    {
        fail(attempt.unavailableError.value_or(fixedError(SaveErrorCode::MissingDataset, phase,
            "Captured dataset is unavailable. Use Save As to review omissions.")), attempt.unavailable);
    }

    void retainDatasetDirectories(const QString &relative, bool create)
    {
        // The canonical layout has the same parent chain for every dataset in this storage.
        // One guard per directory suffices even for a large catalog.
        const auto parts = relative.split(u'/');
        auto path = root;
        for (qsizetype index = 0; index + 1 < parts.size(); ++index) {
            path = QDir(path).filePath(parts[index]);
            const auto existing = std::ranges::find_if(directories, [&](const auto &directory) {
                return samePath(directory.path, path);
            });
            if (existing != directories.end()) continue;
            observeHandles(1);
            const auto name = cache::file::nativeWindowsPath(path);
            if (create && !CreateDirectoryW(name.c_str(), nullptr)) {
                const auto code = GetLastError();
                if (code != ERROR_ALREADY_EXISTS || !reuse)
                    failWindows(code == ERROR_ALREADY_EXISTS ? SaveErrorCode::Conflict : SaveErrorCode::FileIO,
                        "Cannot create exclusive storage directory", code);
            }
            auto guard = pinDirectory(path);
            if (guard.volume != directories.front().volume)
                fail(SaveErrorCode::InvalidTarget, "Storage directory is not on the guarded volume");
            directories.push_back(std::move(guard));
        }
    }

    void setOmissions()
    {
        for (auto &work : datasets) {
            auto omission = work.historicalOmission;
            if (!work.publishedSlot) omission = work.attempt.unavailable;
            if (work.descriptor) work.descriptor->omission = omission;
            else input.snapshot.pointCacheOmission = omission;
        }
    }

    void publishDatasets()
    {
        for (auto &work : datasets) {
            if (!work.attempt.staged) continue;
            currentDataset = work.id;
            retainDatasetDirectories(work.target.relativePath, true);
            observeHandles(0);
            const auto priorCount = work.attempt.retainedHandles();
            auto published = detail::publishSaveDataset(work.attempt, work.target, transfer);
            if (!published) fail(published.error());
            retainedDatasetHandles = retainedDatasetHandles - priorCount + work.attempt.retainedHandles();
        }
        currentDataset.reset();
    }

    std::shared_ptr<SavedProjectV2> bindCandidate(const QByteArray &encoded)
    {
        auto saved = std::make_shared<SavedProjectV2>();
        saved->snapshot = std::move(input.snapshot);
        saved->manifestPath = target;
        saved->manifestDigest = QCryptographicHash::hash(encoded, QCryptographicHash::Sha256);
        saved->pointCache = detail::bindPointCache(saved->snapshot.project, root);
        const auto &cacheWork = datasets.front();
        if (!cacheWork.attempt.unavailable) saved->pointCacheIdentity = cacheWork.attempt.identity;
        saved->pointCacheObservation = {cacheWork.attempt.unavailable, cacheWork.attempt.unavailableError};
        saved->density.reserve(datasets.size() - 1);
        for (std::size_t index = 1; index < datasets.size(); ++index) {
            const auto &work = datasets[index];
            saved->density.push_back({std::get<DensityMapId>(work.id), std::get<DensityBinding>(work.target.expected),
                work.attempt.unavailable ? std::nullopt : work.attempt.identity,
                {work.attempt.unavailable, work.attempt.unavailableError}});
        }
        return saved;
    }

    void verifyReplacementManifest(HANDLE handle, const QByteArray &encoded)
    {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle, &size))
            fail(SaveErrorCode::FileIO, "Cannot determine the staged replacement manifest size", GetLastError());
        if (size.QuadPart != encoded.size())
            fail(SaveErrorCode::FileIO, "The staged replacement manifest size differs from encoded bytes");

        // QSaveFile has no read mode. Borrow its native handle and restore the position before commit.
        LARGE_INTEGER position{};
        const LARGE_INTEGER start{};
        if (!SetFilePointerEx(handle, start, &position, FILE_CURRENT)
            || !SetFilePointerEx(handle, start, nullptr, FILE_BEGIN))
            fail(SaveErrorCode::FileIO, "Cannot seek the staged replacement manifest", GetLastError());

        std::array<char, readbackBufferBytes> buffer;
        for (qsizetype offset = 0; offset < encoded.size();) {
            if (callbacks.cancelled && callbacks.cancelled())
                fail(SaveErrorCode::Cancelled, "Staged replacement manifest readback cancelled");
            const auto count = static_cast<DWORD>(std::min<qsizetype>(encoded.size() - offset, buffer.size()));
            DWORD received = 0;
            if (!ReadFile(handle, buffer.data(), count, &received, nullptr))
                fail(SaveErrorCode::FileIO, "Cannot read the staged replacement manifest", GetLastError());
            addManifestRead(received);
            if (received != count)
                fail(SaveErrorCode::FileIO, "Short read of the staged replacement manifest", ERROR_HANDLE_EOF);
            if (std::memcmp(buffer.data(), encoded.constData() + offset, count) != 0)
                fail(SaveErrorCode::FileIO, "The staged replacement manifest differs from encoded bytes");
            offset += received;
        }
        if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN))
            fail(SaveErrorCode::FileIO, "Cannot restore the staged replacement manifest position", GetLastError());
    }

    void stageManifest(const QByteArray &encoded)
    {
        step(SavePhase::ManifestWrite);
        checkDirectories();
        if (resolve(leaf).exists != reuse)
            fail(SaveErrorCode::Conflict, "Manifest presence changed before staging");
        const auto bytes = static_cast<std::uint64_t>(encoded.size());
        auto write = [this](QIODevice &device, const char *data, qint64 size) {
            return hooks && hooks->write ? hooks->write(device, data, size) : device.write(data, size);
        };
        if (reuse) {
            observeHandles(1);
            replacement = detail::stageManifestReplacement(target);
            if (!replacement) fail(SaveErrorCode::FileIO, "Cannot open the atomic manifest replacement staging file");
            const auto handle = cache::file::nativeHandle(*replacement);
            checkManifestVolume(handle, bytes);
            if (write(*replacement, encoded.constData(), encoded.size()) != encoded.size() || !replacement->flush())
                fail(SaveErrorCode::FileIO, "Cannot stage the atomic manifest replacement");
            verifyReplacementManifest(handle, encoded);
        } else {
            observeHandles(2); // sealing replaces the writer with a read guard via a transient handle
            auto staged = cache::StagedFile::createProtected(target);
            if (!staged) fail(SaveErrorCode::FileIO, "Cannot create owned manifest staging file");
            checkManifestVolume(staged.value()->nativeHandle(), bytes);
            const auto raw = cache::Bytes{reinterpret_cast<const std::byte *>(encoded.constData()),
                static_cast<std::size_t>(bytes)};
            if (auto written = staged.value()->write(raw, write); !written)
                fail(SaveErrorCode::FileIO, "Short or failed manifest write");
            struct ReadbackContext { Impl *self; const QByteArray *expected; } context{this, &encoded};
            auto sealed = staged.value()->sealProtected(bytes, [](QIODevice &device, std::uint64_t size, void *opaque) {
                auto &ctx = *static_cast<ReadbackContext *>(opaque);
                std::array<char, readbackBufferBytes> buffer{};
                for (std::uint64_t offset = 0; offset < size;) {
                    if (ctx.self->callbacks.cancelled && ctx.self->callbacks.cancelled())
                        return cache::Status{cache::makeError(cache::ErrorCode::Cancelled, cache::Phase::Publication,
                            cache::Operation::Read, QStringLiteral("Manifest readback cancelled"))};
                    const auto count = static_cast<qint64>(std::min<std::uint64_t>(size - offset, buffer.size()));
                    const auto got = device.read(buffer.data(), count);
                    if (got > 0) ctx.self->addManifestRead(static_cast<std::uint64_t>(got));
                    if (got != count || std::memcmp(buffer.data(), ctx.expected->constData() + offset,
                            static_cast<std::size_t>(count)) != 0)
                        return cache::Status{cache::makeError(cache::ErrorCode::ReadFailed, cache::Phase::Publication,
                            cache::Operation::Read, QStringLiteral("Manifest readback differs from staged bytes"))};
                    offset += static_cast<std::uint64_t>(count);
                }
                return cache::success();
            }, &context);
            if (!sealed) fail(sealed.error().code == cache::ErrorCode::Cancelled ? SaveErrorCode::Cancelled : SaveErrorCode::FileIO,
                "Cannot verify staged manifest bytes");
            newManifest.emplace(std::move(sealed.value()));
        }
        metrics.manifestWriteBytes = bytes;
        if (callbacks.cancelled && callbacks.cancelled()) fail(SaveErrorCode::Cancelled, "Save cancelled before Ready");
    }

    static constexpr std::uint64_t readbackBufferBytes = 4096;

    void checkManifestBudget(std::uint64_t bytes)
    {
        if (transfer.stagedBytes > input.limits.maxStagingBytes || bytes > input.limits.maxStagingBytes - transfer.stagedBytes)
            fail(SaveErrorCode::ResourceUnavailable, "Manifest exceeds the remaining staging byte budget");
        if (bytes > std::numeric_limits<std::uint64_t>::max() - readbackBufferBytes)
            fail(SaveErrorCode::ResourceUnavailable, "Manifest readback buffer size overflow");
        observeWorking(bytes + readbackBufferBytes);
    }

    void checkManifestVolume(void *handle, std::uint64_t bytes)
    {
        const auto actual = detail::finalPath(handle);
        if (!actual) fail(actual.error(), SaveErrorCode::InvalidTarget);
        if (!samePath(QFileInfo(actual.value()).absolutePath(), root))
            fail(SaveErrorCode::InvalidTarget, "Manifest staging file is outside the guarded target directory");
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info))
            failWindows(SaveErrorCode::FileIO, "Cannot identify the manifest staging volume", GetLastError());
        if (info.dwVolumeSerialNumber != directories.front().volume)
            fail(SaveErrorCode::InvalidTarget, "Manifest staging file is on a different volume");
        auto native = cache::file::nativeWindowsPath(root);
        if (!native.ends_with(L'\\')) native.push_back(L'\\');
        ULARGE_INTEGER available{};
        if (!GetDiskFreeSpaceExW(native.c_str(), &available, nullptr, nullptr))
            failWindows(SaveErrorCode::FileIO, "Cannot query free space for manifest staging", GetLastError());
        if (bytes > available.QuadPart)
            fail(SaveErrorCode::ResourceUnavailable, "Insufficient space for manifest staging", ERROR_DISK_FULL);
    }

    std::optional<SaveAsConsentV2> prepare()
    {
        step(SavePhase::Target);
        resolveTarget();
        checkTarget(true);
        if (!reuse) checkNewData();
        else if (input.usePublishedBindings) selectPublishedBindings();
        step(SavePhase::ManifestPrepare);
        const auto storage = reuse ? previousIds->storageId : QUuid::createUuid();
        std::optional<SaveAsConsentV2> proposal;
        {
            auto capture = encodeManifestV2(input.snapshot, manifestLimits());
            if (!capture) fail(capture.error(), SaveErrorCode::InvalidSnapshot);
            const auto capturedBytes = static_cast<std::uint64_t>(capture.value().size());
            observeWorking(capturedBytes);
            planDatasets(storage);
            if (input.saveAs && !reuse) proposal = proposalFor(capture.value());
        }
        for (auto &work : datasets) prepareDataset(work, proposal ? &*proposal : nullptr);
        currentDataset.reset();
        if (proposal && (input.consent || !proposal->omissions.empty())) {
            if (input.contextId.isNull()) fail(SaveErrorCode::InvalidSnapshot, "A partial Save As requires a capture context ID");
            if (!input.consent || !sameProposal(*input.consent, *proposal)) return proposal;
        }

        std::vector<std::byte>().swap(transfer.copyBuffer);
        step(SavePhase::ManifestPrepare);
        setOmissions();
        input.snapshot.project.storageId = storage;
        input.snapshot.project.snapshotId = QUuid::createUuid();
        auto encoded = encodeManifestV2(input.snapshot, manifestLimits());
        if (!encoded) fail(encoded.error(), SaveErrorCode::InvalidSnapshot);
        checkManifestBudget(static_cast<std::uint64_t>(encoded.value().size()));
        publishDatasets();
        auto candidate = bindCandidate(encoded.value());
        stageManifest(encoded.value());
        result = std::move(candidate);
        callbacks = {};
        return {};
    }

    void checkSlots()
    {
        for (const auto &work : datasets) {
            currentDataset = work.id;
            if (work.unavailablePathError) {
                const auto slot = resolveDatasetPathAtCanonicalRoot(root, work.target.relativePath);
                if (slot || slot.error().code != ErrorCode::FileIO || slot.error().systemCode != *work.unavailablePathError)
                    fail(SaveErrorCode::ChangedDataset, "Inaccessible dataset path observation changed before commit");
                recheckUnavailable(work);
                continue;
            }
            const auto slot = resolve(work.target.relativePath);
            if (work.emptySlot) {
                if (slot.exists) fail(SaveErrorCode::Conflict, "A previously empty dataset slot acquired a foreign file");
                continue;
            }
            if (!slot.exists) fail(SaveErrorCode::ChangedDataset, "A prepared dataset slot disappeared");
            if (work.attempt.unavailable) {
                const auto current = observeUnavailable(slot, work.target.relativePath);
                if (current != work.unavailableIdentity)
                    fail(SaveErrorCode::ChangedDataset, "Unavailable dataset identity changed before commit");
                recheckUnavailable(work);
                continue;
            }
            observeHandles(0);
            auto checked = detail::checkSaveDataset(work.attempt, work.target, transfer);
            if (!checked) fail(checked.error());
        }
        currentDataset.reset();
    }

    void recheckUnavailable(const DatasetWork &work)
    {
        observeHandles(0);
        auto checked = detail::probeSaveDataset(work.target, transfer);
        if (!checked) fail(checked.error());
        if (checked.value().unavailable != work.attempt.unavailable
            || !checked.value().unavailableError || !work.attempt.unavailableError
            || checked.value().unavailableError->systemCode != work.attempt.unavailableError->systemCode)
            fail(SaveErrorCode::ChangedDataset, "Unavailable dataset status changed before commit");
    }

    void release() noexcept
    {
        datasets.clear();
        retainedDatasetHandles = 0;
        newManifest.reset();
        replacement.reset();
        lock.reset();
        directories.clear();
    }
};

SaveTransactionV2::SaveTransactionV2(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SaveTransactionV2::~SaveTransactionV2() = default;
const std::shared_ptr<const SavedProjectV2> &SaveTransactionV2::prepared() const noexcept { return impl_->result; }
const SaveV2Metrics &SaveTransactionV2::metrics() const noexcept { return impl_->metrics; }

SavePreparationV2 SaveTransactionV2::prepare(SaveInputV2 input, SaveCallbacks callbacks)
{
    return prepareImpl(std::move(input), std::move(callbacks), {});
}

SavePreparationV2 SaveTransactionV2::prepareImpl(SaveInputV2 input, SaveCallbacks callbacks, std::shared_ptr<TestHooks> hooks)
{
    std::unique_ptr<Impl> worker;
    const auto error = [&](SaveErrorCode code, const char *description) {
        return SaveErrorV2{fixedError(code, worker ? worker->phase : SavePhase::Target, description),
            worker ? worker->currentDataset : std::nullopt, {}};
    };
    try {
        worker = std::make_unique<Impl>(std::move(input), std::move(callbacks), std::move(hooks));
        if (auto proposal = worker->prepare()) return std::move(*proposal);
        return std::unique_ptr<SaveTransactionV2>(new SaveTransactionV2(std::move(worker)));
    } catch (const SaveErrorV2 &e) { return e; }
    catch (const std::bad_alloc &) { return error(SaveErrorCode::ResourceUnavailable, "Save allocation failed"); }
    catch (const std::exception &e) { return error(SaveErrorCode::FileIO, e.what()); }
    catch (...) { return error(SaveErrorCode::FileIO, "Unexpected Save v2 preparation failure"); }
}

SaveCommitResultV2 SaveTransactionV2::commit(bool permission) noexcept
{
    auto &worker = *impl_;
    SaveCommitResultV2 receipt;
    if (worker.terminal) {
        receipt.error = SaveErrorV2{fixedError(SaveErrorCode::Conflict, SavePhase::BeforeCommit,
            "Save permission was already resolved"), {}, {}};
        receipt.metrics = worker.metrics;
        return receipt;
    }
    worker.terminal = true;
    worker.phase = SavePhase::BeforeCommit;
    try {
        if (!permission) worker.fail(SaveErrorCode::Cancelled, "Save permission was denied");
        worker.step(SavePhase::BeforeCommit, false);
        worker.step(SavePhase::ManifestCommit, false);
        // A new target has only its root guard until publication creates the data hierarchy.
        if (!worker.reuse && worker.directories.size() == 1) worker.checkNewData();
        worker.checkSlots();
        worker.checkTarget();
        if (worker.replacement) {
            worker.replacementStarted = true;
            const auto committed = worker.hooks && worker.hooks->commit
                ? worker.hooks->commit(*worker.replacement) : worker.replacement->commit();
            if (!committed) worker.fail(SaveErrorCode::PublicationUncertain, "Replacement commit did not confirm publication");
        } else {
            worker.observeHandles(1);
            const auto renamed = worker.newManifest->renameProtectedTo(worker.target);
            if (!renamed) {
                const auto code = static_cast<std::uint32_t>(renamed.error().deviceCode);
                const auto category = code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                    ? SaveErrorCode::Conflict : SaveErrorCode::FileIO;
                worker.failWindows(category, "Cannot publish the new manifest without overwrite", code);
            }
            worker.newManifest->releaseToOwner();
        }
        receipt.publication = SavePublication::Persisted;
    } catch (const SaveErrorV2 &e) { receipt.error = e; }
    catch (const std::bad_alloc &) {
        receipt.error = SaveErrorV2{fixedError(SaveErrorCode::ResourceUnavailable, worker.phase,
            "Cannot allocate final Save verification resources"), worker.currentDataset, {}};
    } catch (const std::exception &e) {
        receipt.error = SaveErrorV2{fixedError(SaveErrorCode::FileIO, worker.phase, e.what()), worker.currentDataset, {}};
    } catch (...) {
        receipt.error = SaveErrorV2{fixedError(SaveErrorCode::FileIO, worker.phase, "Unexpected manifest commit failure"),
            worker.currentDataset, {}};
    }
    if (worker.replacementStarted && receipt.publication != SavePublication::Persisted) {
        receipt.publication = SavePublication::Uncertain;
        receipt.error->error.code = SaveErrorCode::PublicationUncertain;
    }
    if (receipt.publication == SavePublication::Persisted) {
        try { worker.step(SavePhase::Receipt, false); } catch (...) { receipt.cleanupWarning = true; }
        try { worker.step(SavePhase::Cleanup, false); } catch (...) { receipt.cleanupWarning = true; }
    }
    if (receipt.publication != SavePublication::NotPublished) receipt.evidence = worker.result;
    worker.release();
    receipt.metrics = worker.metrics;
    return receipt;
}

SavePreparationV2 SaveTransactionV2TestAccess::prepare(SaveInputV2 input, SaveCallbacks callbacks, Hooks hooks)
{
    auto internal = std::make_shared<SaveTransactionV2::TestHooks>();
    static_cast<Hooks &>(*internal) = std::move(hooks);
    return SaveTransactionV2::prepareImpl(std::move(input), std::move(callbacks), std::move(internal));
}

} // namespace cadcontour::persistence

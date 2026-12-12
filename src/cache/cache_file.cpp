#include "cache_file.h"
#include "windows_file_name.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>

#define NOMINMAX
#include <Windows.h>
#include <fcntl.h>
#include <io.h>

#include <cerrno>
#include <cstring>
#include <new>
#include <string>

namespace cadcontour::cache {
namespace {
std::optional<std::uint64_t> position(QIODevice &device)
{
    const auto p = device.pos();
    return p < 0 ? std::nullopt : std::optional{static_cast<std::uint64_t>(p)};
}
Error ioError(QIODevice &device, ErrorCode code, Operation operation,
              std::optional<std::uint64_t> offset = std::nullopt)
{
    const auto file = qobject_cast<QFileDevice *>(&device);
    return makeError(code, Phase::FileIO, operation, device.errorString(), offset,
                     file ? static_cast<int>(file->error()) : 0);
}
Status checkTransfer(QIODevice &device, std::size_t size, bool writing)
{
    if (!device.isOpen() || (writing ? !device.isWritable() : !device.isReadable()))
        return makeError(ErrorCode::InvalidInput, Phase::FileIO, writing ? Operation::Write : Operation::Read,
                         QStringLiteral("Device is not open in the required mode"), position(device));
    if (device.isTextModeEnabled())
        return makeError(ErrorCode::InvalidInput, Phase::FileIO, writing ? Operation::Write : Operation::Read,
                         QStringLiteral("Binary transfer requires text mode to be disabled"), position(device));
    const auto start = position(device);
    const auto end = checked::add(start.value_or(0), size);
    if (!end || !checked::fileOffset(*end))
        return makeError(ErrorCode::InvalidInput, Phase::FileIO, writing ? Operation::Write : Operation::Read,
                         QStringLiteral("Transfer exceeds file offset range"), start);
    return success();
}
Error stateError()
{
    return makeError(ErrorCode::InvalidInput, Phase::Publication, Operation::Publish,
                     QStringLiteral("Publication attempt is terminal"));
}

std::optional<FileCleanupError> discardTemporary(std::unique_ptr<QTemporaryFile> file)
{
    if (!file)
        return {};
    const auto path = file->fileName();
    file->setAutoRemove(false);
    if (file->remove())
        return {};
    auto error = makeError(ErrorCode::CleanupFailed, Phase::Cleanup, Operation::Remove,
                           file->errorString(), {}, static_cast<int>(file->error()));
    return FileCleanupError{path, std::move(error)};
}

constexpr DWORD shareFile = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

Error publicationError(QString action, const QString &path, DWORD failure)
{
    return makeError(ErrorCode::PublishFailed, Phase::Publication, Operation::Publish,
                     QStringLiteral("%1 (Windows error %2): %3").arg(action).arg(failure).arg(path),
                     {}, static_cast<int>(failure));
}

Result<HANDLE> retainStagedFile(QTemporaryFile &device)
{
    const auto descriptor = device.handle();
    const auto nativeHandle = descriptor >= 0
        ? reinterpret_cast<HANDLE>(_get_osfhandle(descriptor)) : INVALID_HANDLE_VALUE;
    const auto identity = nativeHandle != INVALID_HANDLE_VALUE
        ? ReOpenFile(nativeHandle, FILE_READ_ATTRIBUTES, shareFile, 0) : INVALID_HANDLE_VALUE;
    if (identity == INVALID_HANDLE_VALUE) {
        const auto failure = nativeHandle != INVALID_HANDLE_VALUE ? GetLastError() : ERROR_INVALID_HANDLE;
        return publicationError(QStringLiteral("Cannot retain the file for publication"), device.fileName(), failure);
    }
    return identity;
}

Status validateStagedFile(QFileDevice &device, std::uint64_t expected,
                          StagedFile::ContextValidator validator, void *context)
{
    auto length = file::size(device);
    if (!length) return length.error();
    if (length.value() != expected)
        return makeError(ErrorCode::IncompleteCache, Phase::Publication, Operation::Size,
                         QStringLiteral("Unexpected file size"));
    if (auto s = file::seek(device, 0); !s) return s;
    return validator(device, expected, context);
}

Status validateProtectedFile(HANDLE handle, const QString &path, std::uint64_t expected,
                             StagedFile::ContextValidator validator, void *context)
{
    HANDLE duplicate = nullptr;
    const auto process = GetCurrentProcess();
    if (!DuplicateHandle(process, handle, process, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return publicationError(QStringLiteral("Cannot duplicate the protected file handle"), path, GetLastError());
    const auto descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(duplicate), _O_RDONLY | _O_BINARY);
    if (descriptor == -1) {
        const auto failure = errno;
        CloseHandle(duplicate);
        return makeError(ErrorCode::OpenFailed, Phase::Publication, Operation::Open,
                         QStringLiteral("Cannot create a descriptor for the protected file: %1").arg(path),
                         {}, failure);
    }
    const auto closeDescriptor = qScopeGuard([&] { _close(descriptor); });
    QFile device;
    if (!device.open(descriptor, QIODevice::ReadOnly, QFileDevice::DontCloseHandle))
        return ioError(device, ErrorCode::OpenFailed, Operation::Open);
    return validateStagedFile(device, expected, validator, context);
}

Status renameProtectedFile(HANDLE handle, const QString &path)
{
    const auto name = file::nativeWindowsPath(path);
    if (name.size() >= 32767)
        return publicationError(QStringLiteral("Cannot rename the protected file"), path, ERROR_FILENAME_EXCED_RANGE);
    FILE_RENAME_INFO info{};
    info.FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    QByteArray buffer(sizeof(info) + info.FileNameLength, '\0');
    std::memcpy(buffer.data(), &info, offsetof(FILE_RENAME_INFO, FileName));
    std::memcpy(buffer.data() + offsetof(FILE_RENAME_INFO, FileName), name.data(), info.FileNameLength);

    const auto renameHandle = ReOpenFile(handle, DELETE, shareFile, 0);
    if (renameHandle == INVALID_HANDLE_VALUE)
        return publicationError(QStringLiteral("Cannot open the protected file for rename"), path, GetLastError());
    const auto closeHandle = qScopeGuard([&] { CloseHandle(renameHandle); });
    if (!SetFileInformationByHandle(renameHandle, FileRenameInfo, buffer.data(), static_cast<DWORD>(buffer.size())))
        return publicationError(QStringLiteral("Cannot rename the protected file"), path, GetLastError());
    return success();
}

DWORD removePublishedFile(HANDLE handle) noexcept
{
    const auto removal = ReOpenFile(handle, DELETE, shareFile, 0);
    if (removal == INVALID_HANDLE_VALUE)
        return GetLastError();
    FILE_DISPOSITION_INFO disposition{TRUE};
    const auto error = SetFileInformationByHandle(removal, FileDispositionInfo, &disposition, sizeof(disposition))
        ? ERROR_SUCCESS : GetLastError();
    CloseHandle(removal);
    return error;
}

QString currentFilePath(HANDLE handle)
{
    constexpr DWORD flags = FILE_NAME_OPENED | VOLUME_NAME_DOS;
    const auto capacity = GetFinalPathNameByHandleW(handle, nullptr, 0, flags);
    if (!capacity)
        return {};
    std::wstring name(capacity, L'\0');
    const auto length = GetFinalPathNameByHandleW(handle, name.data(), capacity, flags);
    if (!length || length >= capacity)
        return {};
    auto path = QDir::fromNativeSeparators(QString::fromWCharArray(name.data(), length));
    if (path.startsWith(u"//?/UNC/", Qt::CaseInsensitive))
        return QStringLiteral("//") + path.sliced(8);
    if (path.startsWith(u"//?/"))
        path.remove(0, 4);
    return path;
}
} // namespace

namespace file {
Status readExact(QIODevice &device, MutableBytes bytes)
{
    if (auto s = checkTransfer(device, bytes.size(), false); !s) return s;
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto offset = position(device);
        const auto requested = static_cast<qint64>(bytes.size() - done);
        const auto n = device.read(reinterpret_cast<char *>(bytes.data() + done), requested);
        if (n < 0 || n > requested) return ioError(device, ErrorCode::ReadFailed, Operation::Read, offset);
        if (n == 0)
            return ioError(device, device.atEnd() ? ErrorCode::IncompleteCache : ErrorCode::ReadFailed,
                           Operation::Read, offset);
        done += static_cast<std::size_t>(n);
    }
    return success();
}
Status writeExact(QIODevice &device, Bytes bytes)
{
    if (auto s = checkTransfer(device, bytes.size(), true); !s) return s;
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto offset = position(device);
        const auto requested = static_cast<qint64>(bytes.size() - done);
        const auto n = device.write(reinterpret_cast<const char *>(bytes.data() + done), requested);
        if (n <= 0 || n > requested) return ioError(device, ErrorCode::WriteFailed, Operation::Write, offset);
        done += static_cast<std::size_t>(n);
    }
    return success();
}
Status seek(QIODevice &device, std::uint64_t offset)
{
    const auto signedOffset = checked::fileOffset(offset);
    if (!signedOffset)
        return makeError(ErrorCode::InvalidInput, Phase::FileIO, Operation::Seek,
                         QStringLiteral("Offset exceeds qint64"), offset);
    if (!device.isOpen() || device.isSequential() || !device.seek(*signedOffset))
        return ioError(device, ErrorCode::SeekFailed, Operation::Seek, offset);
    return success();
}
Result<std::uint64_t> size(QFileDevice &device)
{
    if (!device.isOpen()) return ioError(device, ErrorCode::ReadFailed, Operation::Size);
    const auto size = device.size();
    if (size < 0 || device.error() != QFileDevice::NoError)
        return ioError(device, ErrorCode::ReadFailed, Operation::Size);
    return static_cast<std::uint64_t>(size);
}
Status flush(QFileDevice &device)
{
    if (!device.isOpen() || !device.flush())
        return ioError(device, ErrorCode::FlushFailed, Operation::Flush, position(device));
    return success();
}
} // namespace file

void PublishedFile::CloseNativeHandle::operator()(void *handle) const noexcept { CloseHandle(handle); }

PublishedFile::PublishedFile(std::unique_ptr<QTemporaryFile> file, QString path, NativeHandle handle) noexcept
    : file_(std::move(file)), path_(std::move(path)), handle_(std::move(handle)) {}

PublishedFile::~PublishedFile()
{
    pathGuard_.reset();
    if (handle_)
        removePublishedFile(handle_.get());
}

PublishedFile &PublishedFile::operator=(PublishedFile &&other) noexcept
{
    if (this != &other) {
        PublishedFile old(std::move(*this));
        file_ = std::move(other.file_);
        path_ = std::move(other.path_);
        handle_ = std::move(other.handle_);
        pathGuard_ = std::move(other.pathGuard_);
    }
    return *this;
}

QString PublishedFile::path() const noexcept { return handle_ ? path_ : QString{}; }
Status PublishedFile::protectContents()
{
    if (!handle_ || !file_)
        return stateError();
    file_.reset();
    const auto readGuard = ReOpenFile(handle_.get(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0);
    if (readGuard == INVALID_HANDLE_VALUE)
        return publicationError(QStringLiteral("Cannot protect staged contents"), path_, GetLastError());
    handle_.reset(readGuard);
    return success();
}

Status PublishedFile::verifyAndProtectPath()
{
    if (!handle_ || pathGuard_)
        return stateError();
    const auto nativePath = file::nativeWindowsPath(path_);
    file_.reset();
    const auto failure = [this](DWORD code) {
        return makeError(ErrorCode::PublishFailed, Phase::Publication, Operation::Publish,
                         QStringLiteral("Cannot verify the published file (Windows error %1): %2")
                             .arg(code).arg(path_));
    };
    const auto named = CreateFileW(nativePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (named == INVALID_HANDLE_VALUE)
        return failure(GetLastError());
    NativeHandle guard(named);
    FILE_ID_INFO ownedInfo{}, namedInfo{};
    if (!GetFileInformationByHandleEx(handle_.get(), FileIdInfo, &ownedInfo, sizeof(ownedInfo))
        || !GetFileInformationByHandleEx(guard.get(), FileIdInfo, &namedInfo, sizeof(namedInfo)))
        return failure(GetLastError());
    if (ownedInfo.VolumeSerialNumber != namedInfo.VolumeSerialNumber
        || std::memcmp(ownedInfo.FileId.Identifier, namedInfo.FileId.Identifier,
                       sizeof(ownedInfo.FileId.Identifier)) != 0)
        return makeError(ErrorCode::PublishFailed, Phase::Publication, Operation::Publish,
                         QStringLiteral("Published path refers to a different file: %1").arg(path_));
    pathGuard_ = std::move(guard);
    return success();
}

QString PublishedFile::releaseToOwner() noexcept
{
    const auto name = path();
    handle_.reset();
    file_.reset();
    pathGuard_.reset();
    return name;
}

std::optional<FileCleanupError> PublishedFile::discard()
{
    if (!handle_)
        return {};
    pathGuard_.reset();
    auto handle = std::move(handle_);
    file_.reset();
    const auto failure = removePublishedFile(handle.get());
    if (!failure)
        return {};
    const auto currentPath = currentFilePath(handle.get());
    return FileCleanupError{currentPath.isEmpty() ? path_ : currentPath,
        makeError(ErrorCode::CleanupFailed, Phase::Cleanup, Operation::Remove,
                  QStringLiteral("Cannot remove the published file by handle (Windows error %1)").arg(failure),
                  {}, static_cast<int>(failure))};
}

StagedFile::StagedFile(std::unique_ptr<QTemporaryFile> file, QString finalPath)
    : file_(std::move(file)), finalPath_(std::move(finalPath)) {}

Result<std::unique_ptr<StagedFile>> StagedFile::create(const QString &path)
{
    const QFileInfo destination(path);
    if (path.isEmpty() || destination.fileName().isEmpty() || destination.fileName() == QStringLiteral(".")
        || destination.fileName() == QStringLiteral("..") || !destination.dir().exists())
        return makeError(ErrorCode::InvalidInput, Phase::FileIO, Operation::Open,
                         QStringLiteral("Destination requires an existing directory and a file name"));
    try {
        auto file = std::make_unique<QTemporaryFile>(destination.absoluteDir().filePath(QStringLiteral(".pc2d-XXXXXX.tmp")));
        auto stage = std::unique_ptr<StagedFile>(new StagedFile(std::move(file), destination.absoluteFilePath()));
        if (!stage->file_->open()) return ioError(*stage->file_, ErrorCode::OpenFailed, Operation::Open);
        return stage;
    } catch (const std::bad_alloc &) {
        return makeError(ErrorCode::ResourceExhausted, Phase::FileIO, Operation::Open,
                         QStringLiteral("Cannot allocate temporary file owner"));
    }
}
QString StagedFile::temporaryPath() const { return file_ ? file_->fileName() : QString{}; }
std::optional<FileCleanupError> StagedFile::discard()
{
    terminal_ = true;
    if (retained_)
        return retained_->discard();
    return discardTemporary(std::move(file_));
}

Status StagedFile::writableState() const
{
    if (firstError_) return *firstError_;
    if (terminal_) return stateError();
    return success();
}
Status StagedFile::remember(Status result)
{
    if (!result && !firstError_) firstError_ = result.error();
    return firstError_ ? Status{*firstError_} : result;
}
Status StagedFile::write(Bytes bytes)
{
    if (auto s = writableState(); !s) return s;
    return remember(file::writeExact(*file_, bytes));
}
Status StagedFile::read(MutableBytes bytes)
{
    if (auto s = writableState(); !s) return s;
    return remember(file::readExact(*file_, bytes));
}
Status StagedFile::seek(std::uint64_t offset)
{
    if (auto s = writableState(); !s) return s;
    return remember(file::seek(*file_, offset));
}
Result<std::uint64_t> StagedFile::size()
{
    if (auto s = writableState(); !s) return s.error();
    auto result = file::size(*file_);
    if (!result) remember(result.error());
    return result;
}
Status StagedFile::flush()
{
    if (auto s = writableState(); !s) return s;
    return remember(flush_(*file_));
}
Result<PublishedFile> StagedFile::publish(std::uint64_t expected, Validator validator)
{
    auto call = [](QIODevice &device, std::uint64_t size, void *context) -> Status {
        return (*static_cast<Validator *>(context))(device, size);
    };
    return publish(expected, validator ? +call : nullptr, &validator);
}
Result<PublishedFile> StagedFile::publish(std::uint64_t expected, ContextValidator validator, void *context)
{
    if (auto s = beginPublication(expected, validator); !s) return s.error();
    if (auto s = validateStagedFile(*file_, expected, validator, context); !s)
        return failPublication(s.error());
    // Retain the staged object across rename, with sharing compatible with Qt readers.
    // DELETE access is acquired only during discard.
    auto identity = retainStagedFile(*file_);
    if (!identity) return failPublication(identity.error());
    PublishedFile::NativeHandle guard(identity.value());
    if (!file_->rename(finalPath_)) {
        auto e = ioError(*file_, ErrorCode::PublishFailed, Operation::Publish);
        e.phase = Phase::Publication;
        return failPublication(std::move(e));
    }
    file_->setAutoRemove(false);
    return PublishedFile{std::move(file_), finalPath_, std::move(guard)};
}

Result<PublishedFile> StagedFile::publishProtected(std::uint64_t expected, ContextValidator validator, void *context)
{
    if (auto s = beginPublication(expected, validator); !s) return s.error();
    const auto stagedPath = file_->fileName();
    auto identity = retainStagedFile(*file_);
    if (!identity) return failPublication(identity.error());
    file_->setAutoRemove(false);
    retained_.emplace(PublishedFile{std::move(file_), stagedPath, PublishedFile::NativeHandle(identity.value())});

    // Closing the writer and reopening by identity establishes the protection
    // before readback. A writer that slipped in before the reopen makes it fail.
    if (auto s = retained_->protectContents(); !s) return failPublication(s.error());
    if (auto s = validateProtectedFile(retained_->handle_.get(), stagedPath, expected, validator, context); !s)
        return failPublication(s.error());
    if (auto s = renameProtectedFile(retained_->handle_.get(), finalPath_); !s)
        return failPublication(s.error());
    retained_->path_ = finalPath_;
    return std::move(*retained_);
}

Status StagedFile::beginPublication(std::uint64_t expected, ContextValidator validator)
{
    if (auto s = writableState(); !s) return s;
    terminal_ = true;
    if (!validator || !checked::fileOffset(expected))
        return remember(makeError(ErrorCode::InvalidInput, Phase::Publication, Operation::Publish,
                                  QStringLiteral("Publication requires validator and representable size")));
    return remember(flush_(*file_));
}

Result<PublishedFile> StagedFile::failPublication(Error error)
{
    remember(std::move(error));
    return *firstError_;
}

} // namespace cadcontour::cache

#pragma once

#include "binary_codec.h"

#include <QFileDevice>
#include <QIODevice>
#include <QTemporaryFile>

#include <memory>

namespace cadcontour::cache {

namespace file {
Status readExact(QIODevice &device, MutableBytes bytes);
Status writeExact(QIODevice &device, Bytes bytes);
Status seek(QIODevice &device, std::uint64_t offset);
Result<std::uint64_t> size(QFileDevice &device);
Status flush(QFileDevice &device);
} // namespace file

class StagedFile;
class CacheFileTestAccess;

struct FileCleanupError {
    QString path;
    Error error;
};

// Owns cleanup after rename, until the application explicitly takes the file.
// This is a file guard, not a PendingCache or a domain dataset.
class PublishedFile {
public:
    PublishedFile(PublishedFile &&) noexcept = default;
    PublishedFile &operator=(PublishedFile &&other) noexcept;
    ~PublishedFile();
    PublishedFile(const PublishedFile &) = delete;
    PublishedFile &operator=(const PublishedFile &) = delete;
    QString path() const noexcept;
    // Close the writing device and deny writes through a new handle to the same
    // file. The file remains movable until its final path is verified.
    Status protectContents();
    // One successful call per owned file. Verify that the name still refers to this file
    // and deny new write and delete access while allowing reads until transfer or cleanup.
    Status verifyAndProtectPath();
    // Caller becomes responsible for the persistent file. No deletion on destruction.
    QString releaseToOwner() noexcept;
    // Remove the owned file by its native handle, even if it has been renamed.
    // Report failure and relinquish ownership so destruction does not retry.
    std::optional<FileCleanupError> discard();
private:
    friend class StagedFile;
    friend class CacheFileTestAccess;
    struct CloseNativeHandle {
        void operator()(void *handle) const noexcept;
    };
    using NativeHandle = std::unique_ptr<void, CloseNativeHandle>;
    PublishedFile(std::unique_ptr<QTemporaryFile> file, QString path, NativeHandle handle) noexcept;
    std::unique_ptr<QTemporaryFile> file_;
    QString path_;
    NativeHandle handle_;
    NativeHandle pathGuard_;
};

class StagedFile {
public:
    using Validator = Status (*)(QIODevice &, std::uint64_t expectedSize);
    using ContextValidator = Status (*)(QIODevice &, std::uint64_t expectedSize, void *context);
    static Result<std::unique_ptr<StagedFile>> create(const QString &finalPath);
    StagedFile(const StagedFile &) = delete;
    StagedFile &operator=(const StagedFile &) = delete;
    ~StagedFile() = default;

    QString temporaryPath() const;
    Status write(Bytes bytes);
    Status read(MutableBytes bytes);
    Status seek(std::uint64_t offset);
    Result<std::uint64_t> size();
    Status flush();
    // Terminal attempt (also on validation failure). Validator must only read the staged device,
    // returns structured failure and must check the caller's required structure.
    Result<PublishedFile> publish(std::uint64_t expectedSize, Validator validator);
    // Context is borrowed only for this synchronous call (e.g. buffers and cancellation).
    Result<PublishedFile> publish(std::uint64_t expectedSize, ContextValidator validator, void *context);
    // Validate the same file object with writes denied, then keep it protected across rename.
    Result<PublishedFile> publishProtected(std::uint64_t expectedSize, ContextValidator validator, void *context);
    const std::optional<Error> &firstError() const noexcept { return firstError_; }
    // Terminal explicit cleanup with the same ownership contract as PublishedFile.
    std::optional<FileCleanupError> discard();
private:
    friend class CacheFileTestAccess;
    StagedFile(std::unique_ptr<QTemporaryFile> file, QString finalPath);
    Status remember(Status result);
    Status writableState() const;
    Status beginPublication(std::uint64_t expectedSize, ContextValidator validator);
    Result<PublishedFile> failPublication(Error error);

    std::unique_ptr<QTemporaryFile> file_;
    std::optional<PublishedFile> retained_;
    QString finalPath_;
    std::optional<Error> firstError_;
    bool terminal_ = false;
    Status (*flush_)(QFileDevice &) = file::flush;
};

} // namespace cadcontour::cache

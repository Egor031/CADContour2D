#pragma once

#include "binary_codec.h"

#include <QFile>
#include <QIODevice>
#include <QTemporaryFile>

#include <functional>
#include <memory>

namespace cadcontour::cache {

namespace file {
Status readExact(QIODevice &device, MutableBytes bytes);
Status writeExact(QIODevice &device, Bytes bytes);
Status seek(QIODevice &device, std::uint64_t offset);
Result<std::uint64_t> size(QFileDevice &device);
Status flush(QFileDevice &device);
// Borrows the native handle for the lifetime of the open device.
void *nativeHandle(const QFileDevice &device);
} // namespace file

class StagedFile;
class CacheFileTestAccess;

struct FileCleanupError {
    QString path;
    Error error;
};

// A new temporary file with delete access on its writing handle. Cleanup still
// targets that object if a parent path has been redirected since creation.
class OwnedTemporaryFile final : public QFile {
public:
    static Result<std::unique_ptr<OwnedTemporaryFile>> create(
        const QString &directory, const QString &prefix, const QString &suffix = {});
    ~OwnedTemporaryFile() override;
    QString fileName() const override { return path_; }
    std::optional<FileCleanupError> discard();
    // Transfer cleanup responsibility to the caller.
    void release() noexcept { owned_ = false; }
private:
    explicit OwnedTemporaryFile(const QString &path) : path_(path) {}
    void closeDescriptor();
    QString path_;
    int descriptor_ = -1;
    bool owned_ = false;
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
    // A validated staged object can be published later (for example after
    // checking all datasets in a Save As). Renames without replacing a target.
    Status renameProtectedTo(const QString &path);
    // Relinquish cleanup after rename without dropping the read lease. Once the
    // stronger final guard exists, it replaces the original read handle.
    void retainPublished() noexcept;
    void *readHandle() const noexcept { return pathGuard_ ? pathGuard_.get() : handle_.get(); }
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
    PublishedFile(std::unique_ptr<QFile> file, QString path, NativeHandle handle) noexcept;
    std::unique_ptr<QFile> file_;
    QString path_;
    NativeHandle handle_;
    NativeHandle pathGuard_;
    bool owned_ = true;
};

class StagedFile {
public:
    using Validator = Status (*)(QIODevice &, std::uint64_t expectedSize);
    using ContextValidator = Status (*)(QIODevice &, std::uint64_t expectedSize, void *context);
    static Result<std::unique_ptr<StagedFile>> create(const QString &finalPath);
    static Result<std::unique_ptr<StagedFile>> createProtected(const QString &finalPath);
    StagedFile(const StagedFile &) = delete;
    StagedFile &operator=(const StagedFile &) = delete;
    ~StagedFile() = default;

    QString temporaryPath() const;
    void *nativeHandle() const;
    Status write(Bytes bytes);
    using Write = std::function<qint64(QIODevice &, const char *, qint64)>;
    Status write(Bytes bytes, const Write &write);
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
    // End the write, protect and validate the temporary object, keeping its
    // cleanup owner and read guard without publishing a final name.
    Result<PublishedFile> sealProtected(std::uint64_t expectedSize, ContextValidator validator, void *context);
    const std::optional<Error> &firstError() const noexcept { return firstError_; }
    // Terminal explicit cleanup with the same ownership contract as PublishedFile.
    std::optional<FileCleanupError> discard();
private:
    friend class CacheFileTestAccess;
    StagedFile(QString finalPath, bool ownedByHandle);
    static Result<std::unique_ptr<StagedFile>> create(const QString &path, bool ownedByHandle);
    Status remember(Status result);
    Status writableState() const;
    Status beginPublication(std::uint64_t expectedSize, ContextValidator validator);
    Result<PublishedFile> failPublication(Error error);

    std::unique_ptr<QFile> file_;
    std::optional<PublishedFile> retained_;
    QString finalPath_;
    std::optional<Error> firstError_;
    bool ownedByHandle_;
    bool terminal_ = false;
    Status (*flush_)(QFileDevice &) = file::flush;
};

} // namespace cadcontour::cache

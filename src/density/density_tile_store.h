#pragma once

#include "cache/cache_file.h"
#include "core/density_file_fingerprint.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace cadcontour::density {

struct TileKey {
    std::uint64_t x;
    std::uint64_t y;
    bool operator==(const TileKey &) const = default;
};

struct TileDimensions {
    std::uint64_t width;
    std::uint64_t height;
    bool operator==(const TileDimensions &) const = default;
};

inline constexpr std::uint64_t tileSide = 256;
inline constexpr std::uint32_t tileFormatVersion = 1;

struct TileCounts {
    TileDimensions shape;
    std::vector<std::uint64_t> counts;
};

// Caller-chosen limits for one storage operation. Zero is a literal limit.
// Index and codec limits may overlap in time. Reserve fixed owners, Qt I/O
// overhead, paths and caller buffers separately.
struct TileBudgets {
    std::uint64_t indexBytes = 0;
    std::uint64_t codecBytes = 0;
    std::uint64_t fileBytes = 0;
};

// Successful logical transfers. Peaks cover the buffers owned by this operation.
struct IoMetrics {
    std::uint64_t envelopeBytes = 0;
    std::uint64_t indexBytes = 0;
    std::uint64_t payloadBytes = 0;
    std::uint64_t envelopeCalls = 0;
    std::uint64_t indexCalls = 0;
    std::uint64_t payloadCalls = 0;
    std::uint64_t peakIndexBytes = 0;
    std::uint64_t peakCodecBytes = 0;
    // Writer/staged readback only, without fixed/path costs. Counts the buffers
    // simultaneously live at each measured peak rather than summing independent maxima.
    std::uint64_t peakBufferBytes = 0;
    // Writer, using the selected width for each stored tile. Nullopt on overflow.
    std::optional<std::uint64_t> rawPayloadBytes = 0;
    std::uint64_t storedTiles = 0;
    bool operator==(const IoMetrics &) const = default;
};

enum class ErrorCode {
    InvalidInput, InvalidKey, UnsupportedVersion, Incomplete, Corrupt, Io,
    BudgetExceeded, Cancelled, ResourceExhausted
};
enum class Phase { Create, Append, Header, Index, Payload, Publish };
enum class TileBudgetResource { Index, Codec, File };

struct Error {
    ErrorCode code;
    Phase phase;
    QString detail;
    std::optional<TileKey> key = std::nullopt;
    std::optional<std::uint64_t> offset = std::nullopt;
    std::optional<TileBudgetResource> budget = std::nullopt;
    std::optional<cache::Error> io = std::nullopt;
    std::optional<cache::FileCleanupError> cleanup = std::nullopt;
};

template<typename T>
using Result = std::variant<T, Error>;
using Status = std::optional<Error>;
// Checkpoints call this synchronously. The callback must not throw or reenter the store.
using Cancel = std::function<bool()>;

class TileWriterTestAccess;

// Calls on a store instance require external serialization.
class TileWriter {
public:
    // Pass the dimensions of the validated RasterGrid.
    static Result<std::unique_ptr<TileWriter>> create(
        const QString &path, TileDimensions dimensions, TileBudgets budgets);
    // Consume an open, empty staging file after the caller has admitted its placement.
    static Result<std::unique_ptr<TileWriter>> createFromStaging(
        std::unique_ptr<cache::StagedFile> staged, TileDimensions dimensions, TileBudgets budgets);
    ~TileWriter();

    // Input is consumed synchronously in row-major order. Local Y grows upwards.
    // Any failure is terminal and abandons the staging file.
    Status append(TileKey key, std::span<const std::uint64_t> counts, const Cancel &cancel = {});
    Result<cache::PublishedFile> finish(const Cancel &cancel = {});
    // Terminal cleanup when the caller fails or stops outside append/finish.
    std::optional<cache::FileCleanupError> discard();

    const IoMetrics &metrics() const noexcept;
    const IoMetrics &readbackMetrics() const noexcept;
    // Available after successful protected readback and publication.
    std::optional<DensityFileFingerprint> fingerprint() const noexcept;

private:
    friend class TileWriterTestAccess;
    cache::StagedFile *stagedFile() noexcept;
    struct Impl;
    explicit TileWriter(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Calls on a store instance require external serialization.
class TileReader {
public:
    // Open validates the complete header and index. Read each stored key for full validation.
    static Result<std::unique_ptr<TileReader>> open(
        const QString &path, TileBudgets budgets, const Cancel &cancel = {});
    // Takes the caller's verified read guard as an owning, read-only unbuffered
    // file. Validation and tile reads use that same file object.
    static Result<std::unique_ptr<TileReader>> openProtected(
        std::unique_ptr<QFile> file, TileBudgets budgets, const Cancel &cancel = {},
        IoMetrics *openMetrics = nullptr);
    // Validate a caller-protected object without reopening its name. The
    // aggregate budget covers index and codec buffers that overlap in time.
    static Status validateContents(QIODevice &device, std::uint64_t size,
        TileDimensions dimensions, const DensityFileFingerprint &fingerprint,
        TileBudgets budgets, std::uint64_t workingBytes, bool readPayloads, const Cancel &cancel,
        IoMetrics &metrics, std::uint64_t &decodedKeys);
    ~TileReader();

    TileDimensions dimensions() const noexcept;
    DensityFileFingerprint fingerprint() const noexcept;
    const IoMetrics &metrics() const noexcept;
    std::size_t storedTileCount() const noexcept;
    // Keys are ordered by (Y, X). An ordinal outside the stored index has no key.
    std::optional<TileKey> storedKey(std::size_t ordinal) const noexcept;
    Result<TileCounts> read(TileKey key, const Cancel &cancel = {});

private:
    static Result<std::unique_ptr<TileReader>> openFile(
        std::unique_ptr<QFile> file, TileBudgets budgets, const Cancel &cancel, IoMetrics &metrics);
    static Result<std::unique_ptr<TileReader>> openDevice(QIODevice &device, std::uint64_t size,
        TileBudgets budgets, const Cancel &cancel, IoMetrics &metrics);
    Result<TileCounts> read(TileKey key, std::optional<std::size_t> ordinal, const Cancel &cancel);
    struct Impl;
    explicit TileReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace cadcontour::density

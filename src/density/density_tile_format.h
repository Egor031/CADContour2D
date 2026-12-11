#pragma once

#include "density_tile_store.h"
#include "cache/cache_file.h"

#include <array>
#include <span>

namespace cadcontour::density::detail {

inline constexpr std::array magic{
    std::byte{'P'}, std::byte{'C'}, std::byte{'2'}, std::byte{'D'},
    std::byte{'D'}, std::byte{'E'}, std::byte{'N'}, std::byte{'S'},
};
inline constexpr std::size_t headerBytes = 80;
inline constexpr std::size_t entryBytes = 32;
inline constexpr std::uint32_t version = 1;
inline constexpr std::uint32_t completed = 1;

using HeaderBytes = std::array<std::byte, headerBytes>;

struct Header {
    TileDimensions dimensions;
    std::uint64_t count;
    std::uint64_t indexOffset;
    std::uint64_t fileSize;
    std::uint32_t indexCrc;
};

struct Entry {
    TileKey key;
    std::uint64_t offset; // derived from the serialized physical order
    std::uint64_t length;
    std::uint32_t rawCrc;
    std::uint32_t countBytes;
};

struct Envelope {
    Header header;
    std::unique_ptr<Entry[]> entries;
    std::size_t size;
};

std::optional<TileDimensions> shape(TileDimensions dimensions, TileKey key) noexcept;
constexpr std::uint64_t compressedBound(std::uint64_t rawBytes) noexcept
{
    // v1 bound for a single valid tile (4 to 524288 raw bytes).
    return rawBytes + rawBytes / 256 + 64;
}
std::uint32_t crc32(cache::Bytes bytes, std::uint32_t initial = 0) noexcept;
HeaderBytes encodeHeader(const Header &header) noexcept;
void encodeEntry(std::span<std::byte, entryBytes> bytes, const Entry &entry) noexcept;
bool keyLess(const TileKey &a, const TileKey &b) noexcept;

Error fromIo(const cache::Error &error, Phase phase, std::optional<TileKey> key = {});
Result<Envelope> validateEnvelope(QIODevice &device, std::uint64_t fileSize, TileBudgets budgets,
                                  IoMetrics &metrics, const Cancel &cancel);

} // namespace cadcontour::density::detail

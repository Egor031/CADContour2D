#pragma once

#include <array>
#include <cstddef>

namespace cadcontour {

struct DensityMapId {
    std::array<std::byte, 16> bytes{}; // UUID in RFC 4122 byte order
    bool isNull() const noexcept { return bytes == decltype(bytes){}; }
    bool operator==(const DensityMapId &) const = default;
};

} // namespace cadcontour

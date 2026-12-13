#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace cadcontour {

struct DensityFileFingerprint {
    std::uint64_t fileSize = 0;
    std::array<std::byte, 32> envelopeSha256{};
    bool operator==(const DensityFileFingerprint &) const = default;
};

} // namespace cadcontour

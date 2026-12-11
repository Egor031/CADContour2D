#pragma once

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>

namespace cadcontour::density::detail {

// Charges each live zlib allocation and its bookkeeping together with the caller's buffers.
class ZlibBudget {
public:
    ZlibBudget(std::uint64_t limitBytes, std::uint64_t baseBytes, std::uint64_t &peak) noexcept
        : limit_(limitBytes), live_(baseBytes), peak_(peak)
    {
        peak_ = std::max(peak_, live_);
    }

    void install(z_stream &stream) noexcept
    {
        stream.zalloc = &allocate;
        stream.zfree = &release;
        stream.opaque = this;
    }

    bool limitExceeded() const noexcept { return limitExceeded_; }

private:
    struct alignas(std::max_align_t) Allocation {
        std::size_t bytes;
    };

    static void *allocate(void *context, unsigned items, unsigned itemBytes) noexcept
    {
        auto &self = *static_cast<ZlibBudget *>(context);
        const auto size = static_cast<std::uint64_t>(items) * itemBytes;
        if (size > std::numeric_limits<std::size_t>::max() - sizeof(Allocation)
            || self.live_ > self.limit_ || size > self.limit_ - self.live_
            || sizeof(Allocation) > self.limit_ - self.live_ - size) {
            self.limitExceeded_ = true;
            return nullptr;
        }
        const auto bytes = static_cast<std::size_t>(size) + sizeof(Allocation);
        auto *allocation = static_cast<Allocation *>(std::calloc(1, bytes));
        if (!allocation)
            return nullptr;
        allocation->bytes = bytes;
        self.live_ += bytes;
        self.peak_ = std::max(self.peak_, self.live_);
        return allocation + 1;
    }

    static void release(void *context, void *memory) noexcept
    {
        if (!memory)
            return;
        auto &self = *static_cast<ZlibBudget *>(context);
        const auto allocation = static_cast<Allocation *>(memory) - 1;
        self.live_ -= allocation->bytes;
        std::free(allocation);
    }

    std::uint64_t limit_;
    std::uint64_t live_;
    std::uint64_t &peak_;
    bool limitExceeded_ = false;
};

} // namespace cadcontour::density::detail

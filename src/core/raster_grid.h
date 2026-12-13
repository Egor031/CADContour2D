#pragma once

#include "coordinates.h"

#include <cstdint>
#include <functional>
#include <variant>

namespace cadcontour {

struct RasterCellIndex {
    std::uint64_t x;
    std::uint64_t y;
};

struct RasterCellBounds {
    ModelPoint minimum;
    ModelPoint maximum;
};

enum class RasterGridErrorCode {
    InvalidInput, InvalidIndex, Unrepresentable, ValidationBudgetExceeded, Cancelled
};
enum class RasterGridAxis { None, X, Y };

struct RasterGridError {
    RasterGridErrorCode code;
    RasterGridAxis axis;
};

struct RasterGridValidation {
    // Total number of adjacent-boundary comparisons allowed on the exact validation path.
    std::uint64_t maxBoundaryComparisons = 0;
    std::function<bool()> isCancelled;
};

class RasterGrid {
public:
    static constexpr std::uint64_t maxAxisSize = std::uint64_t{1} << 53;

    // Checks a stored axis size in constant time. create() also validates that all
    // rounded boundaries are strictly increasing, potentially using the exact fallback.
    static bool matchesAxisSize(double minimum, double maximum, double cell, std::uint64_t size) noexcept;

    // Uses binary64 round-to-nearest, ties-to-even, with subnormals enabled.
    // On success, reports the exact work spent by both axes, including zero on the fast path.
    static std::variant<RasterGrid, RasterGridError> create(
        ModelPoint minimum, ModelPoint maximum, double cell, const RasterGridValidation &validation,
        std::uint64_t *boundaryComparisons = nullptr);

    ModelPoint origin() const noexcept { return minimum_; }
    ModelPoint minimum() const noexcept { return minimum_; }
    ModelPoint maximum() const noexcept { return maximum_; }
    double cell() const noexcept { return cell_; }
    std::uint64_t width() const noexcept { return width_; }
    std::uint64_t height() const noexcept { return height_; }

    // Accepts the closed data bounds. Internal boundaries belong to the higher index.
    std::variant<RasterCellIndex, RasterGridError> cellIndex(ModelPoint point) const noexcept;
    // Nominal bounds can extend beyond maximum() on a partial or degenerate edge.
    std::variant<RasterCellBounds, RasterGridError> cellBounds(RasterCellIndex index) const noexcept;

private:
    RasterGrid(ModelPoint minimum, ModelPoint maximum, double cell,
               std::uint64_t width, std::uint64_t height) noexcept;

    ModelPoint minimum_;
    ModelPoint maximum_;
    double cell_;
    std::uint64_t width_;
    std::uint64_t height_;
};

using RasterGridResult = std::variant<RasterGrid, RasterGridError>;

} // namespace cadcontour

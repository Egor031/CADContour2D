#include "raster_grid.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace cadcontour {
namespace {

static_assert(std::numeric_limits<double>::is_iec559
              && std::numeric_limits<double>::digits == 53
              && std::numeric_limits<double>::max_exponent == 1024);
constexpr std::uint64_t cancellationInterval = 1024;
constexpr double infinity = std::numeric_limits<double>::infinity();

double boundary(double origin, double cell, std::uint64_t index) noexcept
{
    return index == 0 ? origin : std::fma(static_cast<double>(index), cell, origin);
}

bool validRange(double minimum, double maximum) noexcept
{
    return std::isfinite(minimum) && std::isfinite(maximum) && minimum <= maximum;
}

struct AxisValidation {
    std::uint64_t size;
    std::uint64_t comparisons;
};

std::optional<AxisValidation> planAxisValidation(double minimum, double maximum, double cell) noexcept
{
    std::uint64_t lower = 0;
    std::uint64_t upper = 1;
    double last = boundary(minimum, cell, upper);
    if (minimum < maximum) {
        while (last < maximum) {
            if (upper == RasterGrid::maxAxisSize)
                return std::nullopt;
            lower = upper;
            upper *= 2;
            last = boundary(minimum, cell, upper);
        }
        while (upper - lower > 1) {
            const auto middle = lower + (upper - lower) / 2;
            const double value = boundary(minimum, cell, middle);
            if (value < maximum) {
                lower = middle;
            } else {
                upper = middle;
                last = value;
            }
        }
    }

    if (!std::isfinite(last) || last <= minimum)
        return std::nullopt;

    // Adjacent exact coordinates farther apart than the largest rounding interval
    // in the axis cannot round to the same binary64 value.
    const double magnitude = std::max(std::abs(minimum), std::abs(last));
    const double next = std::nextafter(magnitude, infinity);
    const bool strictlyIncreasing = std::isfinite(next) && cell > next - magnitude;
    return AxisValidation{upper, strictlyIncreasing ? 0 : upper};
}

bool cancellationRequested(const RasterGridValidation &validation)
{
    return validation.isCancelled && validation.isCancelled();
}

std::optional<RasterGridError> validateAdjacentBoundaries(
    double minimum, double cell, std::uint64_t comparisons, std::uint64_t previousComparisons,
    RasterGridAxis axis,
    const RasterGridValidation &validation)
{
    double previous = minimum;
    for (std::uint64_t i = 1; i <= comparisons; ++i) {
        if ((previousComparisons + i) % cancellationInterval == 0
            && cancellationRequested(validation))
            return RasterGridError{RasterGridErrorCode::Cancelled, axis};
        const double current = boundary(minimum, cell, i);
        if (current <= previous)
            return RasterGridError{RasterGridErrorCode::Unrepresentable, axis};
        previous = current;
    }
    return std::nullopt;
}

bool contains(double value, double minimum, double maximum) noexcept
{
    return std::isfinite(value) && minimum <= value && value <= maximum;
}

std::uint64_t indexFor(double point, double minimum, double maximum,
                       double cell, std::uint64_t size) noexcept
{
    if (point == maximum)
        return size - 1;

    std::uint64_t lower = 0;
    std::uint64_t upper = size;
    while (upper - lower > 1) {
        const auto middle = lower + (upper - lower) / 2;
        if (point < boundary(minimum, cell, middle))
            upper = middle;
        else
            lower = middle;
    }
    return lower;
}

} // namespace

RasterGrid::RasterGrid(ModelPoint minimum, ModelPoint maximum, double cell,
                       std::uint64_t width, std::uint64_t height) noexcept
    : minimum_(minimum), maximum_(maximum), cell_(cell), width_(width), height_(height)
{
}

bool RasterGrid::matchesAxisSize(double minimum, double maximum, double cell, std::uint64_t size) noexcept
{
    if (!validRange(minimum, maximum) || !std::isfinite(cell) || cell <= 0.0 || !size || size > maxAxisSize)
        return false;
    const auto last = boundary(minimum, cell, size);
    if (!std::isfinite(last) || last <= minimum)
        return false;
    if (minimum == maximum)
        return size == 1;
    return boundary(minimum, cell, size - 1) < maximum && last >= maximum;
}

RasterGridResult RasterGrid::create(ModelPoint minimum, ModelPoint maximum, double cell,
                                    const RasterGridValidation &validation, std::uint64_t *boundaryComparisons)
{
    if (cancellationRequested(validation))
        return RasterGridError{RasterGridErrorCode::Cancelled, RasterGridAxis::None};
    if (!std::isfinite(cell) || cell <= 0.0)
        return RasterGridError{RasterGridErrorCode::InvalidInput, RasterGridAxis::None};
    if (!validRange(minimum.x, maximum.x))
        return RasterGridError{RasterGridErrorCode::InvalidInput, RasterGridAxis::X};
    if (!validRange(minimum.y, maximum.y))
        return RasterGridError{RasterGridErrorCode::InvalidInput, RasterGridAxis::Y};

    const auto x = planAxisValidation(minimum.x, maximum.x, cell);
    if (!x)
        return RasterGridError{RasterGridErrorCode::Unrepresentable, RasterGridAxis::X};
    const auto y = planAxisValidation(minimum.y, maximum.y, cell);
    if (!y)
        return RasterGridError{RasterGridErrorCode::Unrepresentable, RasterGridAxis::Y};
    if (x->comparisons > validation.maxBoundaryComparisons)
        return RasterGridError{RasterGridErrorCode::ValidationBudgetExceeded, RasterGridAxis::X};
    if (y->comparisons > validation.maxBoundaryComparisons - x->comparisons)
        return RasterGridError{RasterGridErrorCode::ValidationBudgetExceeded, RasterGridAxis::Y};

    if (const auto error = validateAdjacentBoundaries(
            minimum.x, cell, x->comparisons, 0, RasterGridAxis::X, validation))
        return *error;
    if (const auto error = validateAdjacentBoundaries(
            minimum.y, cell, y->comparisons, x->comparisons, RasterGridAxis::Y, validation))
        return *error;
    if (cancellationRequested(validation))
        return RasterGridError{RasterGridErrorCode::Cancelled, RasterGridAxis::None};
    if (boundaryComparisons)
        *boundaryComparisons = x->comparisons + y->comparisons; // already checked against the shared budget
    return RasterGrid(minimum, maximum, cell, x->size, y->size);
}

std::variant<RasterCellIndex, RasterGridError> RasterGrid::cellIndex(ModelPoint point) const noexcept
{
    if (!contains(point.x, minimum_.x, maximum_.x))
        return RasterGridError{RasterGridErrorCode::InvalidInput, RasterGridAxis::X};
    if (!contains(point.y, minimum_.y, maximum_.y))
        return RasterGridError{RasterGridErrorCode::InvalidInput, RasterGridAxis::Y};
    return RasterCellIndex{indexFor(point.x, minimum_.x, maximum_.x, cell_, width_),
                           indexFor(point.y, minimum_.y, maximum_.y, cell_, height_)};
}

std::variant<RasterCellBounds, RasterGridError> RasterGrid::cellBounds(RasterCellIndex index) const noexcept
{
    if (index.x >= width_)
        return RasterGridError{RasterGridErrorCode::InvalidIndex, RasterGridAxis::X};
    if (index.y >= height_)
        return RasterGridError{RasterGridErrorCode::InvalidIndex, RasterGridAxis::Y};
    return RasterCellBounds{{boundary(minimum_.x, cell_, index.x),
                             boundary(minimum_.y, cell_, index.y)},
                            {boundary(minimum_.x, cell_, index.x + 1),
                             boundary(minimum_.y, cell_, index.y + 1)}};
}

} // namespace cadcontour

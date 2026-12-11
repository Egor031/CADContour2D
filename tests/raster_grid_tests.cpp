#include "core/raster_grid.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <variant>

using namespace cadcontour;

namespace {

constexpr double infinity = std::numeric_limits<double>::infinity();
constexpr double notANumber = std::numeric_limits<double>::quiet_NaN();

void expectPoint(ModelPoint actual, ModelPoint expected)
{
    EXPECT_EQ(actual.x, expected.x);
    EXPECT_EQ(actual.y, expected.y);
}

void expectIndex(const RasterGrid &grid, ModelPoint point, RasterCellIndex expected)
{
    SCOPED_TRACE(::testing::Message() << "point=" << point.x << ", " << point.y);
    const auto mapped = grid.cellIndex(point);
    const auto *index = std::get_if<RasterCellIndex>(&mapped);
    ASSERT_NE(index, nullptr);
    EXPECT_EQ(index->x, expected.x);
    EXPECT_EQ(index->y, expected.y);
}

void expectBounds(const RasterGrid &grid, RasterCellIndex index,
                  ModelPoint minimum, ModelPoint maximum)
{
    SCOPED_TRACE(::testing::Message() << "index=" << index.x << ", " << index.y);
    const auto mapped = grid.cellBounds(index);
    const auto *bounds = std::get_if<RasterCellBounds>(&mapped);
    ASSERT_NE(bounds, nullptr);
    expectPoint(bounds->minimum, minimum);
    expectPoint(bounds->maximum, maximum);
}

template<class Value>
void expectError(const std::variant<Value, RasterGridError> &result, RasterGridErrorCode code)
{
    const auto *error = std::get_if<RasterGridError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code);
}

} // namespace

TEST(RasterGrid, MapsFromNegativeOriginWithYUpAndPartialEdges)
{
    const auto created = RasterGrid::create({-2, -1}, {1.5, 1.25}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    expectPoint(grid->origin(), {-2, -1});
    expectPoint(grid->minimum(), {-2, -1});
    expectPoint(grid->maximum(), {1.5, 1.25});
    EXPECT_EQ(grid->cell(), 1);
    EXPECT_EQ(grid->width(), 4u);
    EXPECT_EQ(grid->height(), 3u);

    expectIndex(*grid, {-2, -1}, {0, 0});
    expectIndex(*grid, {-1, -0.5}, {1, 0});
    expectIndex(*grid, {-1.5, 0}, {0, 1});
    expectIndex(*grid, {0, 1}, {2, 2});
    expectIndex(*grid, {1.5, 1.25}, {3, 2});
    expectBounds(*grid, {0, 0}, {-2, -1}, {-1, 0});
    expectBounds(*grid, {2, 1}, {0, 0}, {1, 1});
    expectBounds(*grid, {3, 2}, {1, 1}, {2, 2});

    for (std::uint64_t y = 0; y < 3; ++y) {
        for (std::uint64_t x = 0; x < 4; ++x) {
            const auto mapped = grid->cellBounds({x, y});
            const auto *bounds = std::get_if<RasterCellBounds>(&mapped);
            ASSERT_NE(bounds, nullptr);
            expectIndex(*grid, bounds->minimum, {x, y});
        }
    }
}

TEST(RasterGrid, AssignsInternalBoundariesExactlyAndClosesExactMaximum)
{
    const auto created = RasterGrid::create({-4, -2}, {0, 2}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    expectIndex(*grid, {std::nextafter(-2.0, -infinity), std::nextafter(1.0, -infinity)}, {1, 2});
    expectIndex(*grid, {-2, 1}, {2, 3});
    expectIndex(*grid, {std::nextafter(-2.0, infinity), std::nextafter(1.0, infinity)}, {2, 3});
    expectIndex(*grid, {std::nextafter(0.0, -infinity), std::nextafter(2.0, -infinity)}, {3, 3});
    expectIndex(*grid, {0, 2}, {3, 3});
    expectBounds(*grid, {3, 3}, {-1, 1}, {0, 2});
}

TEST(RasterGrid, AcceptsBothSignsOfZeroAndKeepsDegenerateIntervals)
{
    const auto created = RasterGrid::create({-0.0, -1}, {+0.0, 1.25}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_TRUE(std::signbit(grid->origin().x));
    EXPECT_EQ(grid->width(), 1u);
    EXPECT_EQ(grid->height(), 3u);
    for (double zero : {-0.0, +0.0}) {
        expectIndex(*grid, {zero, -1}, {0, 0});
        expectIndex(*grid, {zero, 1.25}, {0, 2});
    }
    expectBounds(*grid, {0, 2}, {0, 1}, {1, 2});
    expectError(grid->cellIndex({std::nextafter(0.0, infinity), 0}),
                RasterGridErrorCode::InvalidInput);

    const auto point = RasterGrid::create({2, +0.0}, {2, -0.0}, 0.5, {0, {}});
    const auto *pointGrid = std::get_if<RasterGrid>(&point);
    ASSERT_NE(pointGrid, nullptr);
    EXPECT_EQ(pointGrid->width(), 1u);
    EXPECT_EQ(pointGrid->height(), 1u);
    expectIndex(*pointGrid, {2, -0.0}, {0, 0});
    expectIndex(*pointGrid, {2, +0.0}, {0, 0});
    expectBounds(*pointGrid, {0, 0}, {2, 0}, {2.5, 0.5});
}

TEST(RasterGrid, UsesRoundedBoundariesForDecimalSizeAndFusedArithmetic)
{
    constexpr double exactMaximum = 0.30000000000000004;
    constexpr double boundary = 0x1p-54;
    const auto created = RasterGrid::create({0, -1}, {exactMaximum, 0.5}, 0.1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), 3u);
    EXPECT_EQ(grid->height(), 15u);

    expectIndex(*grid, {exactMaximum, std::nextafter(boundary, -infinity)}, {2, 9});
    expectIndex(*grid, {exactMaximum, boundary}, {2, 10});
    expectIndex(*grid, {exactMaximum, std::nextafter(boundary, infinity)}, {2, 10});
    expectBounds(*grid, {2, 9}, {0.2, -0x1.9999999999996p-4}, {exactMaximum, boundary});
}

TEST(RasterGrid, ExtendsPastMerelyRoundedSpan)
{
    const double high = std::nextafter(1.0, infinity);
    const auto created = RasterGrid::create({-1, 0}, {high, 0.5}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), 3u);
    expectIndex(*grid, {std::nextafter(1.0, -infinity), 0}, {1, 0});
    expectIndex(*grid, {1, 0}, {2, 0});
    expectIndex(*grid, {high, 0.5}, {2, 0});
    expectBounds(*grid, {2, 0}, {1, 0}, {2, 1});
}

TEST(RasterGrid, RejectsInvalidInput)
{
    constexpr auto invalid = RasterGridErrorCode::InvalidInput;
    for (double value : {-0.0, 0.0, -1.0, -infinity, infinity, notANumber}) {
        expectError(RasterGrid::create({0, 0}, {1, 1}, value, {0, {}}), invalid);
    }
    for (double value : {-infinity, infinity, notANumber}) {
        expectError(RasterGrid::create({value, 0}, {1, 1}, 1, {0, {}}), invalid);
        expectError(RasterGrid::create({0, value}, {1, 1}, 1, {0, {}}), invalid);
        expectError(RasterGrid::create({0, 0}, {value, 1}, 1, {0, {}}), invalid);
        expectError(RasterGrid::create({0, 0}, {1, value}, 1, {0, {}}), invalid);
    }
    expectError(RasterGrid::create({2, 0}, {1, 1}, 1, {0, {}}), invalid);
    expectError(RasterGrid::create({0, 2}, {1, 1}, 1, {0, {}}), invalid);
}

TEST(RasterGrid, RejectsNonFiniteAndOutOfBoundsQueries)
{
    const auto created = RasterGrid::create({-2, -1}, {1.5, 1.25}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    constexpr auto invalid = RasterGridErrorCode::InvalidInput;
    for (double value : {-infinity, infinity, notANumber}) {
        expectError(grid->cellIndex({value, 0}), invalid);
        expectError(grid->cellIndex({0, value}), invalid);
    }
    expectError(grid->cellIndex({std::nextafter(-2.0, -infinity), 0}), invalid);
    expectError(grid->cellIndex({std::nextafter(1.5, infinity), 0}), invalid);
    expectError(grid->cellIndex({0, std::nextafter(-1.0, -infinity)}), invalid);
    expectError(grid->cellIndex({0, std::nextafter(1.25, infinity)}), invalid);
    expectError(grid->cellBounds({4, 0}), RasterGridErrorCode::InvalidIndex);
    expectError(grid->cellBounds({0, 3}), RasterGridErrorCode::InvalidIndex);
    expectError(grid->cellBounds({std::numeric_limits<std::uint64_t>::max(), 0}),
                RasterGridErrorCode::InvalidIndex);
}

TEST(RasterGrid, RejectsAxisBeyondConsecutivelyRepresentableIndices)
{
    const double high = std::nextafter(0x1p53, infinity);
    expectError(RasterGrid::create({0, 0}, {high, 1}, 1, {0, {}}),
                RasterGridErrorCode::Unrepresentable);
    expectError(RasterGrid::create({0, 0}, {1, high}, 1, {0, {}}),
                RasterGridErrorCode::Unrepresentable);
}

TEST(RasterGrid, AcceptsTheLastConsecutivelyRepresentableBoundaryIndex)
{
    constexpr double endpoint = 0x1.8p52;
    constexpr std::uint64_t size = std::uint64_t{1} << 53;
    const auto created = RasterGrid::create({-endpoint, 0}, {endpoint, 1}, 1.5, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), size);
    expectIndex(*grid, {endpoint - 1, 0}, {size - 1, 0});
    expectIndex(*grid, {endpoint, 1}, {size - 1, 0});
    expectBounds(*grid, {size - 1, 0}, {endpoint - 2, 0}, {endpoint, 1.5});
}

TEST(RasterGrid, RejectsCollapsedBoundariesEvenAtEqualSpacing)
{
    constexpr double origin = 0x1p53;
    constexpr auto unrepresentable = RasterGridErrorCode::Unrepresentable;
    expectError(RasterGrid::create({origin, 0}, {origin + 2, 1}, 1, {2, {}}), unrepresentable);
    expectError(RasterGrid::create({0, origin}, {1, origin}, 1, {1, {}}), unrepresentable);

    const double low = std::nextafter(1.0, 0.0);
    constexpr double cell = 0x1p-52;
    // At k=2 and k=3 the exact coordinates tie on either side of 1+2*cell.
    expectError(RasterGrid::create({0, low}, {0, 1 + 4 * cell}, cell, {5, {}}), unrepresentable);
}

TEST(RasterGrid, AcceptsFiniteBoundariesDespiteSeparateSpanOrProductOverflow)
{
    constexpr double max = std::numeric_limits<double>::max();
    const auto created = RasterGrid::create({-max, 0}, {max, 1}, max, {3, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), 2u);
    EXPECT_EQ(grid->height(), 1u);
    expectIndex(*grid, {-max, 0}, {0, 0});
    expectIndex(*grid, {std::nextafter(0.0, -infinity), 0}, {0, 0});
    expectIndex(*grid, {0, 1}, {1, 0});
    expectIndex(*grid, {max, 1}, {1, 0});
    expectBounds(*grid, {0, 0}, {-max, 0}, {0, max});
    expectBounds(*grid, {1, 0}, {0, 0}, {max, max});
}

TEST(RasterGrid, RejectsOverflowOfFinalBoundary)
{
    constexpr double max = std::numeric_limits<double>::max();
    expectError(RasterGrid::create({0, max / 2}, {1, max}, max, {3, {}}),
                RasterGridErrorCode::Unrepresentable);
}

TEST(RasterGrid, NarrowsSizeSearchAfterAnInfiniteProbe)
{
    constexpr double cell = 0x1p1022;
    constexpr double high = 0x1.4p1023;
    const auto created = RasterGrid::create({0, 0}, {high, 0}, cell, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), 3u);
    expectIndex(*grid, {high, 0}, {2, 0});
    expectBounds(*grid, {2, 0}, {0x1p1023, 0}, {0x1.8p1023, cell});
}

TEST(RasterGrid, AcceptsRepresentableSubnormalBoundaries)
{
    constexpr double tiny = std::numeric_limits<double>::denorm_min();
    const auto created = RasterGrid::create({-tiny, 0}, {tiny, 2 * tiny}, tiny, {4, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), 2u);
    EXPECT_EQ(grid->height(), 2u);
    expectIndex(*grid, {-tiny, tiny}, {0, 1});
    expectIndex(*grid, {0, 0}, {1, 0});
    expectIndex(*grid, {tiny, 2 * tiny}, {1, 1});
    expectBounds(*grid, {1, 1}, {0, tiny}, {tiny, 2 * tiny});
}

TEST(RasterGrid, SharesExactValidationBudgetBetweenAxes)
{
    constexpr double origin = 0x1p52;
    const ModelPoint minimum{origin, origin + 10};
    const ModelPoint maximum{origin + 3, origin + 12};
    const auto created = RasterGrid::create(minimum, maximum, 1, {5, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    expectIndex(*grid, maximum, {2, 1});
    expectBounds(*grid, {2, 1}, {origin + 2, origin + 11}, maximum);

    constexpr auto exceeded = RasterGridErrorCode::ValidationBudgetExceeded;
    const auto single = RasterGrid::create(minimum, maximum, 1, {2, {}});
    const auto *singleError = std::get_if<RasterGridError>(&single);
    ASSERT_NE(singleError, nullptr);
    EXPECT_EQ(singleError->code, exceeded);
    EXPECT_EQ(singleError->axis, RasterGridAxis::X);

    const auto combined = RasterGrid::create(minimum, maximum, 1, {4, {}});
    const auto *combinedError = std::get_if<RasterGridError>(&combined);
    ASSERT_NE(combinedError, nullptr);
    EXPECT_EQ(combinedError->code, exceeded);
    EXPECT_EQ(combinedError->axis, RasterGridAxis::Y);
}

TEST(RasterGrid, RejectsCombinedBudgetBeforeScanningFirstAxis)
{
    constexpr double origin = 0x1p52;
    int polls = 0;
    const auto created = RasterGrid::create({origin, origin}, {origin + 1024, origin + 2}, 1,
                                           {1025, [&polls] { return ++polls >= 2; }});
    const auto *error = std::get_if<RasterGridError>(&created);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, RasterGridErrorCode::ValidationBudgetExceeded);
    EXPECT_EQ(error->axis, RasterGridAxis::Y);
    EXPECT_EQ(polls, 1);
}

TEST(RasterGrid, CancelsOnEntryAndDuringExactValidation)
{
    expectError(RasterGrid::create({0, 0}, {1, 1}, 1, {0, [] { return true; }}),
                RasterGridErrorCode::Cancelled);

    constexpr double origin = 0x1p52;
    int polls = 0;
    const auto created = RasterGrid::create({origin, 0}, {origin + 4096, 1}, 1,
                                           {4096, [&polls] { return ++polls >= 2; }});
    const auto *error = std::get_if<RasterGridError>(&created);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, RasterGridErrorCode::Cancelled);
    EXPECT_EQ(error->axis, RasterGridAxis::X);
    EXPECT_EQ(polls, 2);
}

TEST(RasterGrid, PollsAfterCombinedValidationWorkAcrossAxisBoundary)
{
    constexpr double origin = 0x1p52;
    int polls = 0;
    const auto created = RasterGrid::create({origin, origin}, {origin + 1023, origin + 2}, 1,
                                           {1025, [&polls] { return ++polls >= 2; }});
    const auto *error = std::get_if<RasterGridError>(&created);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, RasterGridErrorCode::Cancelled);
    EXPECT_EQ(error->axis, RasterGridAxis::Y);
    EXPECT_EQ(polls, 2);
}

TEST(RasterGrid, MapsHugeLogicalGridWithZeroComparisonBudget)
{
    constexpr double span = 0x1p40;
    constexpr std::uint64_t size = std::uint64_t{1} << 40;
    const auto created = RasterGrid::create({0, 0}, {span, span}, 1, {0, {}});
    const auto *grid = std::get_if<RasterGrid>(&created);
    ASSERT_NE(grid, nullptr);
    EXPECT_EQ(grid->width(), size);
    EXPECT_EQ(grid->height(), size);
    expectIndex(*grid, {0, 0}, {0, 0});
    expectIndex(*grid, {span / 2, span - 0.5}, {size / 2, size - 1});
    expectIndex(*grid, {span, span}, {size - 1, size - 1});
    expectBounds(*grid, {size - 1, size - 1}, {span - 1, span - 1}, {span, span});
}

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/analysis.h>
#include <aowis/hydrology/waterways.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <vector>

using namespace Aowis::Hydrology;

namespace
{
constexpr std::uint32_t Columns = 173;
constexpr std::uint32_t Rows = 211;
constexpr double Step = 1.0 / 3600.0;

AnalysisResult analysis(bool utm)
{
    ElevationGrid grid;
    grid.columns = Columns;
    grid.rows = Rows;
    if (utm)
    {
        grid.geometry.horizontal_crs = HorizontalCrs::Wgs84Utm;
        grid.geometry.utm_zone = 32;
        grid.geometry.origin_x = 500000.0;
        grid.geometry.origin_y = 5500000.0;
        grid.geometry.pixel_width = grid.geometry.pixel_height = 30.0;
    }
    else
    {
        grid.geometry.origin_x = 8.0;
        grid.geometry.origin_y = 50.0;
        grid.geometry.pixel_width = grid.geometry.pixel_height = Step;
    }
    grid.geometry.vertical_datum = VerticalDatum::Egm2008;
    for (std::uint32_t y = 0; y < Rows; ++y)
        for (std::uint32_t x = 0; x < Columns; ++x)
            grid.elevations_m.push_back(float(500.0 - y * 0.4 +
                20.0 * std::sin(x * 0.05) * std::cos(y * 0.031) + 4.0 * std::sin(x * 0.31 + y * 0.17) +
                double((x * 7919U + y * 104729U) % 101U) * 0.01));
    return analyze(grid);
}

Waterways extract(const AnalysisResult &result, const WaterwayRequest &request)
{
    return extractWaterways(result.source.geometry, Columns, Rows,
        [&result](std::uint64_t cell) { return result.downstream[std::size_t(cell)]; },
        [&result](std::uint64_t cell) { return result.upstream_area_m2[std::size_t(cell)]; }, request);
}

template <typename Exception, typename Action>
bool throws(const Action &action)
{
    try { action(); }
    catch (const Exception &) { return true; }
    return false;
}
}

int main()
{
    const AnalysisResult result = analysis(false);
    WaterwayRequest request;
    request.window = {7.0, 49.0, 9.0, 51.0};
    request.minimum_area_m2 = 50000.0;

    // One line per stream without a stream above it.
    std::set<std::int64_t> continued;
    std::size_t selected = 0;
    const auto stream = [&](std::size_t cell) { return result.upstream_area_m2[cell] >= request.minimum_area_m2; };
    for (std::size_t cell = 0; cell < result.downstream.size(); ++cell)
        if (stream(cell))
        {
            ++selected;
            continued.insert(result.downstream[cell]);
        }
    std::size_t sources = 0;
    for (std::size_t cell = 0; cell < result.downstream.size(); ++cell)
        if (stream(cell) && !continued.contains(std::int64_t(cell)) && result.downstream[cell] >= 0) ++sources;
    const Waterways all = extract(result, request);
    assert(selected > 500 && sources > 5 && all.lines.size() == sources);
    assert(all.minimum_area_m2 == request.minimum_area_m2);

    // Areas grow downstream, the largest stream comes first and ends at the
    // edge of the terrain with the largest area of all.
    std::size_t points = 0;
    for (const Waterway &line : all.lines)
    {
        assert(line.size() >= 2);
        points += line.size();
        for (std::size_t i = 1; i < line.size(); ++i)
            assert(line[i].upstream_area_m2 >= line[i - 1].upstream_area_m2);
        assert(line.back().upstream_area_m2 <= all.lines.front().back().upstream_area_m2);
        // The staircase is gone, but the line stays with its cells.
        for (const WaterwayPoint &point : line)
        {
            const int column = int((point.position.x - 8.0) / Step);
            const int row = int((50.0 - point.position.y) / Step);
            bool close = false;
            for (int y = std::max(0, row - 1); y <= std::min(int(Rows) - 1, row + 1); ++y)
                for (int x = std::max(0, column - 1); x <= std::min(int(Columns) - 1, column + 1); ++x)
                    close = close || stream(std::size_t(y) * Columns + std::size_t(x));
            assert(close);
        }
    }
    assert(all.lines.front().back().upstream_area_m2 ==
           *std::max_element(result.upstream_area_m2.begin(), result.upstream_area_m2.end()));
    assert(points < selected);

    // From further away: shorter lines, the same streams.
    request.tolerance_m = 200.0;
    const Waterways rough = extract(result, request);
    std::size_t rough_points = 0;
    for (const Waterway &line : rough.lines) rough_points += line.size();
    assert(rough.lines.size() == all.lines.size() && rough_points < points);
    for (std::size_t i = 0; i < all.lines.size(); ++i)
        assert(rough.lines[i].back().position.x == all.lines[i].back().position.x &&
               rough.lines[i].back().position.y == all.lines[i].back().position.y);

    // Too many cells: the smaller streams are left out.
    request.maximum_cells = selected / 3;
    const Waterways fewer = extract(result, request);
    assert(fewer.minimum_area_m2 > request.minimum_area_m2 && !fewer.lines.empty() &&
           fewer.lines.size() < all.lines.size());
    request.maximum_cells = 2000000;

    // A window shows its part, with the areas of the whole basin.
    request.tolerance_m = 0.0;
    request.window = {8.01, 49.96, 8.03, 49.98};
    const Waterways part = extract(result, request);
    assert(!part.lines.empty() && part.lines.size() < all.lines.size());
    for (const Waterway &line : part.lines)
        for (const WaterwayPoint &point : line)
            assert(point.position.x >= 8.01 && point.position.x <= 8.03 &&
                   point.position.y >= 49.96 && point.position.y <= 49.98);
    request.window = {9.5, 49.0, 9.6, 50.0};
    assert(extract(result, request).lines.empty());

    // UTM grids are answered in longitude and latitude as well.
    const AnalysisResult projected = analysis(true);
    request.window = {8.0, 49.0, 10.0, 50.0};
    const Waterways utm = extract(projected, request);
    assert(!utm.lines.empty());
    for (const Waterway &line : utm.lines)
        assert(line.front().position.x >= 9.0 && line.front().position.x < 9.1 &&
               line.front().position.y > 49.5 && line.front().position.y < 49.7);

    request.minimum_area_m2 = 0.0;
    assert(throws<std::invalid_argument>([&] { extract(result, request); }));
    request.minimum_area_m2 = 1.0;
    request.window = {8.0, 50.0, 8.0, 51.0};
    assert(throws<std::invalid_argument>([&] { extract(result, request); }));
    return 0;
}

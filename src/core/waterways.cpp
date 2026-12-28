#include <aowis/hydrology/waterways.h>

#include "parallel.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology
{
namespace
{
constexpr std::size_t None = std::size_t(-1);

struct Range
{
    std::uint32_t first = 0;
    std::uint32_t end = 0;
};

// Part of an axis whose cell centres can lie between two coordinates.
Range cellRange(double from, double to, std::uint32_t count)
{
    return {std::uint32_t(std::clamp(std::ceil(from - 0.5), 0.0, double(count))),
            std::uint32_t(std::clamp(std::floor(to - 0.5) + 1.0, 0.0, double(count)))};
}

// Cells of all waterways in ascending order.
struct Selection
{
    std::vector<std::uint64_t> cells;
    std::vector<double> areas;

    std::size_t find(std::int64_t cell) const
    {
        if (cell < 0) return None;
        const std::vector<std::uint64_t>::const_iterator found =
            std::lower_bound(this->cells.cbegin(), this->cells.cend(), std::uint64_t(cell));
        return found != this->cells.cend() && *found == std::uint64_t(cell)
            ? std::size_t(found - this->cells.cbegin()) : None;
    }
};

struct GridPoint
{
    double x = 0.0; // in cells, whole numbers are cell centres
    double y = 0.0;
    double area = 0.0;
};

// Mean of the neighbours along the line, fewer of them towards its ends, which
// stay where they are. A straight line does not move.
std::vector<GridPoint> smoothed(const std::vector<GridPoint> &line, std::size_t reach)
{
    std::vector<GridPoint> sums(line.size() + 1);
    for (std::size_t i = 0; i < line.size(); ++i)
        sums[i + 1] = {sums[i].x + line[i].x, sums[i].y + line[i].y, 0.0};
    std::vector<GridPoint> result(line.size());
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        const std::size_t half = std::min({reach, i, line.size() - 1 - i});
        const double count = double(2 * half + 1);
        result[i] = {(sums[i + half + 1].x - sums[i - half].x) / count,
                     (sums[i + half + 1].y - sums[i - half].y) / count, line[i].area};
    }
    return result;
}

double distanceToSegment(const GridPoint &point, const GridPoint &a, const GridPoint &b)
{
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double length = dx * dx + dy * dy;
    const double t = length > 0.0
        ? std::clamp(((point.x - a.x) * dx + (point.y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
    return std::hypot(point.x - a.x - t * dx, point.y - a.y - t * dy);
}

// Douglas-Peucker without recursion, for lines of any length.
std::vector<GridPoint> simplified(const std::vector<GridPoint> &line, double tolerance)
{
    std::vector<std::uint8_t> kept(line.size(), 0);
    kept.front() = kept.back() = 1;
    std::vector<std::pair<std::size_t, std::size_t>> open{{0, line.size() - 1}};
    while (!open.empty())
    {
        const auto [first, last] = open.back();
        open.pop_back();
        double farthest = tolerance;
        std::size_t split = 0;
        for (std::size_t i = first + 1; i < last; ++i)
        {
            const double distance = distanceToSegment(line[i], line[first], line[last]);
            if (distance <= farthest) continue;
            farthest = distance;
            split = i;
        }
        if (split == 0) continue;
        kept[split] = 1;
        open.push_back({first, split});
        open.push_back({split, last});
    }
    std::vector<GridPoint> result;
    for (std::size_t i = 0; i < line.size(); ++i)
        if (kept[i] != 0) result.push_back(line[i]);
    return result;
}
} // namespace

Waterways extractWaterways(const RasterGeometry &geometry,
                           std::uint32_t columns, std::uint32_t rows,
                           const DownstreamReader &downstream,
                           const UpstreamAreaReader &upstream_area,
                           const WaterwayRequest &request,
                           const std::atomic<bool> *cancel_requested)
{
    validateRasterGeometry(geometry, columns, rows);
    const DrainageWindow &window = request.window;
    if (!downstream || !upstream_area || !std::isfinite(window.west) || !std::isfinite(window.east) ||
        !std::isfinite(window.south) || !std::isfinite(window.north) ||
        window.west >= window.east || window.south >= window.north ||
        !std::isfinite(request.minimum_area_m2) || request.minimum_area_m2 <= 0.0 ||
        !std::isfinite(request.tolerance_m) || request.tolerance_m < 0.0 || request.maximum_cells == 0)
        throw std::invalid_argument("Invalid waterway request");

    const bool geographic = geometry.horizontal_crs == HorizontalCrs::Wgs84Geographic;
    Range across{0, columns};
    Range along{0, rows};
    if (geographic)
    {
        across = cellRange((window.west - geometry.origin_x) / geometry.pixel_width,
                           (window.east - geometry.origin_x) / geometry.pixel_width, columns);
        along = cellRange((geometry.origin_y - window.north) / geometry.pixel_height,
                          (geometry.origin_y - window.south) / geometry.pixel_height, rows);
    }
    const auto inside = [&](std::uint32_t column, std::uint32_t row)
    {
        if (geographic) return true; // the ranges are exact
        const MapCoordinate point = pixelCentreWgs84(geometry, column, row);
        return point.x >= window.west && point.x <= window.east &&
            point.y >= window.south && point.y <= window.north;
    };

    Waterways result;
    result.minimum_area_m2 = request.minimum_area_m2;
    if (across.first >= across.end || along.first >= along.end) return result;
    const std::uint32_t height = along.end - along.first;
    const std::uint32_t bands = Internal::bandCount(0, across.end - across.first, height);

    Selection streams;
    while (true)
    {
        std::vector<Selection> found(bands);
        std::atomic<std::uint64_t> total = 0;
        Internal::inParallel(bands, [&](std::uint32_t band)
        {
            const std::uint32_t last = along.first + Internal::bandStart(band + 1, bands, height);
            for (std::uint32_t row = along.first + Internal::bandStart(band, bands, height); row < last; ++row)
            {
                if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
                    throw std::runtime_error("Waterway extraction canceled");
                if (total.load(std::memory_order_relaxed) > request.maximum_cells) return;
                const std::size_t before = found[band].cells.size();
                for (std::uint32_t column = across.first; column < across.end; ++column)
                {
                    const std::uint64_t cell = std::uint64_t(row) * columns + column;
                    const double area = upstream_area(cell);
                    if (!(area >= result.minimum_area_m2) || !inside(column, row)) continue;
                    found[band].cells.push_back(cell);
                    found[band].areas.push_back(area);
                }
                total += found[band].cells.size() - before;
            }
        });
        if (total.load() <= request.maximum_cells)
        {
            for (const Selection &part : found)
            {
                streams.cells.insert(streams.cells.end(), part.cells.cbegin(), part.cells.cend());
                streams.areas.insert(streams.areas.end(), part.areas.cbegin(), part.areas.cend());
            }
            break;
        }
        // Twice the area leaves out about a third of the cells.
        result.minimum_area_m2 *= 2.0;
    }

    // Of the streams that meet in a cell, the largest one goes on.
    const std::size_t count = streams.cells.size();
    std::vector<std::size_t> next(count, None);
    std::vector<std::size_t> main(count, None);
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::int64_t target = downstream(streams.cells[i]);
        if (target < -1 || target >= std::int64_t(std::uint64_t(columns) * rows))
            throw std::runtime_error("Invalid downstream link in flow graph");
        next[i] = streams.find(target);
        if (next[i] == None) continue;
        std::size_t &largest = main[next[i]];
        if (largest == None || streams.areas[i] > streams.areas[largest]) largest = i;
    }

    // The height of a cell, as the measure for all distances.
    const std::uint32_t middle = along.first + height / 2;
    const double cell_m = rasterRowNeighborDistanceM(geometry, columns, middle, 0,
                                                     middle + 1 < rows ? 1 : -1);
    const double tolerance = request.tolerance_m / cell_m;
    const std::size_t reach = std::size_t(std::clamp(std::ceil(tolerance), 2.0, 1.0e6));
    const auto position = [&](const GridPoint &point)
    {
        const double x = geometry.origin_x + (point.x + 0.5) * geometry.pixel_width;
        const double y = geometry.origin_y - (point.y + 0.5) * geometry.pixel_height;
        return geographic ? MapCoordinate{x, y}
            : utmToWgs84({geometry.utm_zone, geometry.northern_hemisphere, x, y});
    };
    std::vector<GridPoint> line;
    for (std::size_t source = 0; source < count; ++source)
    {
        if (main[source] != None) continue;
        line.clear();
        std::size_t at = source;
        for (std::size_t steps = 0;; ++steps)
        {
            if (steps > count) throw std::runtime_error("Flow graph contains a cycle");
            line.push_back({double(streams.cells[at] % columns), double(streams.cells[at] / columns),
                            streams.areas[at]});
            const std::size_t following = next[at];
            if (following == None) break;
            if (main[following] != at)
            {
                // Up to the larger stream, with the size of its own.
                line.push_back({double(streams.cells[following] % columns),
                                double(streams.cells[following] / columns), streams.areas[at]});
                break;
            }
            at = following;
        }
        if (line.size() < 2) continue;
        Waterway waterway;
        for (const GridPoint &point : simplified(smoothed(line, reach), std::max(0.1, tolerance * 0.5)))
            waterway.push_back({position(point), point.area});
        result.lines.push_back(std::move(waterway));
    }
    std::stable_sort(result.lines.begin(), result.lines.end(),
        [](const Waterway &a, const Waterway &b)
        { return a.back().upstream_area_m2 > b.back().upstream_area_m2; });
    return result;
}

} // namespace Aowis::Hydrology

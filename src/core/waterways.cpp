#include <aowis/hydrology/waterway_index.h>
#include <aowis/hydrology/waterways.h>

#include "parallel.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <iterator>
#include <numeric>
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

// The part of a grid that a request looks at.
struct WindowCells
{
    Range across;
    Range along;
    // Whether a cell of the ranges is in the window; empty where all are.
    std::function<bool(std::uint32_t, std::uint32_t)> inside;

    bool empty() const
    {
        return this->across.first >= this->across.end || this->along.first >= this->along.end;
    }
    std::uint32_t height() const { return this->along.end - this->along.first; }
    std::uint32_t width() const { return this->across.end - this->across.first; }
};

// Cells of all waterways in ascending order, with their links.
struct Selection
{
    std::vector<std::uint64_t> cells;
    std::vector<double> areas;
    std::vector<std::int64_t> targets;
};

// Finds the cells that others drain to, for one cell after the other in ascending
// order. Links lead to a neighbour, so three positions that only move forward
// replace a search: in the row above, in the same and in the one below.
class DownstreamFinder
{
public:
    DownstreamFinder(const std::vector<std::uint64_t> &cells, std::uint32_t columns)
        : cells(cells), columns(columns) {}

    // Where the target is among the cells, or None.
    std::size_t find(std::uint64_t cell, std::int64_t target)
    {
        if (target < 0) return None;
        const std::uint64_t wanted = std::uint64_t(target);
        for (std::size_t row = 0; row < this->positions.size(); ++row)
        {
            // The first of three cells in that row.
            const std::uint64_t behind = row == 0 ? this->columns + 1ULL : row == 1 ? 1ULL : 0ULL;
            const std::uint64_t first = row == 2 ? cell + this->columns - 1 : cell - std::min(cell, behind);
            if (wanted < first || wanted > first + 2) continue;
            std::size_t &position = this->positions[row];
            while (position < this->cells.size() && this->cells[position] < first) ++position;
            for (std::size_t at = position; at < this->cells.size() && this->cells[at] <= wanted; ++at)
                if (this->cells[at] == wanted) return at;
            return None;
        }
        // No neighbour.
        const std::vector<std::uint64_t>::const_iterator found =
            std::lower_bound(this->cells.cbegin(), this->cells.cend(), wanted);
        return found != this->cells.cend() && *found == wanted
            ? std::size_t(found - this->cells.cbegin()) : None;
    }

private:
    const std::vector<std::uint64_t> &cells;
    std::uint32_t columns;
    std::array<std::size_t, 3> positions{};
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

WindowCells windowCells(const RasterGeometry &geometry, std::uint32_t columns, std::uint32_t rows,
                        const WaterwayRequest &request)
{
    validateRasterGeometry(geometry, columns, rows);
    const DrainageWindow &window = request.window;
    if (!std::isfinite(window.west) || !std::isfinite(window.east) ||
        !std::isfinite(window.south) || !std::isfinite(window.north) ||
        window.west >= window.east || window.south >= window.north ||
        !std::isfinite(request.minimum_area_m2) || request.minimum_area_m2 <= 0.0 ||
        !std::isfinite(request.tolerance_m) || request.tolerance_m < 0.0 || request.maximum_cells == 0)
        throw std::invalid_argument("Invalid waterway request");
    if (geometry.horizontal_crs == HorizontalCrs::Wgs84Geographic)
        // The ranges are exact.
        return {cellRange((window.west - geometry.origin_x) / geometry.pixel_width,
                          (window.east - geometry.origin_x) / geometry.pixel_width, columns),
                cellRange((geometry.origin_y - window.north) / geometry.pixel_height,
                          (geometry.origin_y - window.south) / geometry.pixel_height, rows), {}};
    return {{0, columns}, {0, rows}, [geometry, window](std::uint32_t column, std::uint32_t row)
    {
        const MapCoordinate point = pixelCentreWgs84(geometry, column, row);
        return point.x >= window.west && point.x <= window.east &&
            point.y >= window.south && point.y <= window.north;
    }};
}

// Collects the cells with at least minimum_area_m2 and raises that until there
// are at most maximum_cells. find(first row, end row, minimum, found, more)
// looks for them in some rows. It tells more() now and then how many it has
// added, and stops when that returns false.
template <typename Find>
Selection selectStreams(const WindowCells &window, std::uint64_t maximum_cells, double &minimum_area_m2,
                 const std::atomic<bool> *cancel_requested, const Find &find)
{
    const std::uint32_t height = window.height();
    const std::uint32_t bands = Internal::bandCount(0, window.width(), height);
    while (true)
    {
        std::vector<Selection> found(bands);
        std::atomic<std::uint64_t> total = 0;
        Internal::inParallel(bands, [&](std::uint32_t band)
        {
            find(window.along.first + Internal::bandStart(band, bands, height),
                 window.along.first + Internal::bandStart(band + 1, bands, height),
                 minimum_area_m2, found[band], [&](std::size_t added)
            {
                if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
                    throw std::runtime_error("Waterway extraction canceled");
                return (total += added) <= maximum_cells;
            });
        });
        if (total.load() <= maximum_cells)
        {
            Selection streams;
            for (const Selection &part : found)
            {
                streams.cells.insert(streams.cells.end(), part.cells.cbegin(), part.cells.cend());
                streams.areas.insert(streams.areas.end(), part.areas.cbegin(), part.areas.cend());
                streams.targets.insert(streams.targets.end(), part.targets.cbegin(), part.targets.cend());
            }
            return streams;
        }
        // Twice the area leaves out about a third of the cells.
        minimum_area_m2 *= 2.0;
    }
}

struct WaterwayCell
{
    std::uint64_t cell = 0;
    double area = 0.0;
    std::uint8_t direction = NoDownstream;
};

// The lowest four bits of the first number hold the direction.
constexpr std::uint64_t StoredNoDownstream = 15;

void storeNumber(std::uint64_t number, std::uint8_t *bytes)
{
    for (int i = 0; i < 8; ++i) bytes[i] = std::uint8_t(number >> (8 * i));
}

std::uint64_t storedNumber(const std::uint8_t *bytes)
{
    std::uint64_t number = 0;
    for (int i = 0; i < 8; ++i) number |= std::uint64_t(bytes[i]) << (8 * i);
    return number;
}

StoredWaterwayCell stored(const WaterwayCell &cell)
{
    StoredWaterwayCell bytes{};
    storeNumber(cell.cell << 4 | (cell.direction == NoDownstream ? StoredNoDownstream : cell.direction),
                bytes.data());
    storeNumber(std::bit_cast<std::uint64_t>(cell.area), bytes.data() + 8);
    return bytes;
}

std::uint8_t directionOf(std::uint32_t columns, std::uint64_t cell, std::int64_t target)
{
    if (target == -1) return NoDownstream;
    for (std::uint8_t direction = 0; direction < 8; ++direction)
        if (downstreamCell(columns, cell, direction) == target) return direction;
    throw std::runtime_error("Invalid downstream link in flow graph");
}

// One level of a stored index.
class StoredLevel
{
public:
    StoredLevel(const std::uint8_t *bytes, std::uint64_t cells) : bytes(bytes), count(cells) {}

    std::uint64_t size() const { return this->count; }
    std::uint64_t cell(std::uint64_t at) const { return storedNumber(entry(at)) >> 4; }
    double area(std::uint64_t at) const { return std::bit_cast<double>(storedNumber(entry(at) + 8)); }
    std::uint8_t direction(std::uint64_t at) const
    {
        const std::uint64_t direction = storedNumber(entry(at)) & 15;
        if (direction > 7 && direction != StoredNoDownstream)
            throw std::runtime_error("Corrupt waterway index");
        return direction == StoredNoDownstream ? NoDownstream : std::uint8_t(direction);
    }
    // The first position from there on with at least this cell. Quick when it
    // is close, which it mostly is.
    std::uint64_t seek(std::uint64_t from, std::uint64_t wanted) const
    {
        std::uint64_t step = 1;
        std::uint64_t end = from;
        while (end < this->count && cell(end) < wanted)
        {
            from = end + 1;
            end += step;
            step *= 2;
        }
        end = std::min(end, this->count);
        while (from < end)
        {
            const std::uint64_t middle = from + (end - from) / 2;
            if (cell(middle) < wanted) from = middle + 1;
            else end = middle;
        }
        return from;
    }

private:
    const std::uint8_t *entry(std::uint64_t at) const
    {
        return this->bytes + at * sizeof(StoredWaterwayCell);
    }

    const std::uint8_t *bytes;
    std::uint64_t count;
};

// Joins the cells to lines.
Waterways waterwaysOf(const RasterGeometry &geometry, std::uint32_t columns, std::uint32_t rows,
                      const WindowCells &window, const WaterwayRequest &request,
                      double minimum_area_m2, const Selection &streams)
{
    const bool geographic = geometry.horizontal_crs == HorizontalCrs::Wgs84Geographic;
    Waterways result;
    result.minimum_area_m2 = minimum_area_m2;

    // Of the streams that meet in a cell, the largest one goes on.
    const std::size_t count = streams.cells.size();
    std::vector<std::size_t> next(count, None);
    std::vector<std::size_t> main(count, None);
    DownstreamFinder finder(streams.cells, columns);
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::int64_t target = streams.targets[i];
        if (target < -1 || target >= std::int64_t(std::uint64_t(columns) * rows))
            throw std::runtime_error("Invalid downstream link in flow graph");
        next[i] = finder.find(streams.cells[i], target);
        if (next[i] == None) continue;
        std::size_t &largest = main[next[i]];
        if (largest == None || streams.areas[i] > streams.areas[largest]) largest = i;
    }

    // The height of a cell, as the measure for all distances.
    const std::uint32_t middle = window.along.first + window.height() / 2;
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
    const std::uint32_t bands = Internal::bandCount(0, 1, std::uint32_t(count));
    std::vector<std::vector<Waterway>> lines(bands);
    Internal::inParallel(bands, [&](std::uint32_t band)
    {
        std::vector<GridPoint> line;
        const std::size_t end = Internal::bandStart(band + 1, bands, std::uint32_t(count));
        for (std::size_t source = Internal::bandStart(band, bands, std::uint32_t(count)); source < end; ++source)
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
            lines[band].push_back(std::move(waterway));
        }
    });
    for (std::vector<Waterway> &part : lines)
        std::move(part.begin(), part.end(), std::back_inserter(result.lines));
    std::stable_sort(result.lines.begin(), result.lines.end(),
        [](const Waterway &a, const Waterway &b)
        { return a.back().upstream_area_m2 > b.back().upstream_area_m2; });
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
    if (!downstream || !upstream_area) throw std::invalid_argument("Invalid waterway request");
    const WindowCells window = windowCells(geometry, columns, rows, request);
    double minimum_area_m2 = request.minimum_area_m2;
    if (window.empty()) return {minimum_area_m2, {}};
    Selection streams = selectStreams(window, request.maximum_cells, minimum_area_m2, cancel_requested,
        [&](std::uint32_t first, std::uint32_t end, double minimum, Selection &found, const auto &more)
        {
            for (std::uint32_t row = first; row < end; ++row)
            {
                const std::size_t before = found.cells.size();
                for (std::uint32_t column = window.across.first; column < window.across.end; ++column)
                {
                    const std::uint64_t cell = std::uint64_t(row) * columns + column;
                    const double area = upstream_area(cell);
                    if (!(area >= minimum) || (window.inside && !window.inside(column, row))) continue;
                    found.cells.push_back(cell);
                    found.areas.push_back(area);
                }
                if (!more(found.cells.size() - before)) return;
            }
        });
    streams.targets.reserve(streams.cells.size());
    for (const std::uint64_t cell : streams.cells) streams.targets.push_back(downstream(cell));
    return waterwaysOf(geometry, columns, rows, window, request, minimum_area_m2, streams);
}

std::uint64_t WaterwayIndexLayout::cells() const
{
    return std::accumulate(this->level_cells.cbegin(), this->level_cells.cend(), std::uint64_t(0));
}

double waterwayIndexMinimumArea(const RasterGeometry &geometry,
                                std::uint32_t columns, std::uint32_t rows)
{
    validateRasterGeometry(geometry, columns, rows);
    return 400.0 * rasterRowCellAreaM2(geometry, columns, rows / 2);
}

WaterwayIndexData buildWaterwayIndex(const RasterGeometry &geometry,
                                     std::uint32_t columns, std::uint32_t rows,
                                     const DownstreamReader &downstream,
                                     const UpstreamAreaReader &upstream_area,
                                     const std::function<void(double)> &progress,
                                     const std::atomic<bool> *cancel_requested,
                                     const CellStoragePointer &storage)
{
    if (!downstream || !upstream_area) throw std::invalid_argument("Invalid waterway index input");
    // Enough for every area on earth.
    constexpr std::uint32_t levels = 32;
    const double minimum = waterwayIndexMinimumArea(geometry, columns, rows);
    const std::uint32_t bands = Internal::bandCount(0, columns, rows);
    WaterwayIndexData data;
    data.layout.minimum_area_m2 = minimum;
    data.layout.level_cells.assign(levels, 0);
    data.blocks.assign(std::size_t(levels) * bands, CellVector<StoredWaterwayCell>(storage));
    std::atomic<std::uint32_t> finished_rows = 0;
    Internal::inParallel(bands, [&](std::uint32_t band)
    {
        const std::uint32_t end = Internal::bandStart(band + 1, bands, rows);
        for (std::uint32_t row = Internal::bandStart(band, bands, rows); row < end; ++row)
        {
            if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
                throw std::runtime_error("Waterway index canceled");
            for (std::uint32_t column = 0; column < columns; ++column)
            {
                const std::uint64_t cell = std::uint64_t(row) * columns + column;
                const double area = upstream_area(cell);
                if (!(area >= minimum)) continue;
                const std::int64_t target = downstream(cell);
                const std::uint8_t direction = directionOf(columns, cell, target);
                const std::uint32_t level = std::min(std::uint32_t(std::ilogb(area / minimum)), levels - 1);
                data.blocks[std::size_t(level) * bands + band].push_back(stored({cell, area, direction}));
            }
            const std::uint32_t done = ++finished_rows;
            if (progress) progress(double(done) / rows);
        }
    });
    for (std::uint32_t level = 0; level < levels; ++level)
        for (std::uint32_t band = 0; band < bands; ++band)
            data.layout.level_cells[level] += data.blocks[std::size_t(level) * bands + band].size();
    return data;
}

Waterways extractWaterways(const RasterGeometry &geometry,
                           std::uint32_t columns, std::uint32_t rows,
                           const WaterwayIndex &index,
                           const WaterwayRequest &request,
                           const std::atomic<bool> *cancel_requested)
{
    const WindowCells window = windowCells(geometry, columns, rows, request);
    const WaterwayIndexLayout &layout = index.layout;
    if (!(layout.minimum_area_m2 > 0.0) || request.minimum_area_m2 < layout.minimum_area_m2 ||
        (index.bytes == nullptr && layout.cells() != 0))
        throw std::invalid_argument("Invalid waterway index for this request");
    double minimum_area_m2 = request.minimum_area_m2;
    if (window.empty()) return {minimum_area_m2, {}};
    const std::uint64_t grid_cells = std::uint64_t(columns) * rows;
    const Selection streams = selectStreams(window, request.maximum_cells, minimum_area_m2, cancel_requested,
        [&](std::uint32_t first, std::uint32_t end, double minimum, Selection &found, const auto &more)
        {
            std::vector<WaterwayCell> cells;
            // Where the cells of each level begin.
            std::vector<std::size_t> runs;
            std::uint64_t start = 0;
            for (std::size_t number = 0; number < layout.level_cells.size(); ++number)
            {
                const StoredLevel level(index.bytes + start * sizeof(StoredWaterwayCell),
                                        layout.level_cells[number]);
                start += level.size();
                // Nothing in here is large enough.
                if (number + 1 < layout.level_cells.size() &&
                    minimum >= std::ldexp(layout.minimum_area_m2, int(number) + 1)) continue;
                std::uint64_t at = level.seek(0, std::uint64_t(first) * columns + window.across.first);
                std::size_t reported = cells.size();
                runs.push_back(reported);
                while (at < level.size())
                {
                    const std::uint64_t cell = level.cell(at);
                    if (cell >= grid_cells) throw std::runtime_error("Corrupt waterway index");
                    const std::uint32_t row = std::uint32_t(cell / columns);
                    const std::uint32_t column = std::uint32_t(cell % columns);
                    if (row >= end) break;
                    if (column < window.across.first || column >= window.across.end)
                    {
                        const std::uint32_t next = column < window.across.first ? row : row + 1;
                        at = level.seek(at, std::uint64_t(next) * columns + window.across.first);
                        continue;
                    }
                    const double area = level.area(at);
                    if (area >= minimum && (!window.inside || window.inside(column, row)))
                        cells.push_back({cell, area, level.direction(at)});
                    ++at;
                    if ((at & 4095) == 0)
                    {
                        if (!more(cells.size() - reported)) return;
                        reported = cells.size();
                    }
                }
                if (!more(cells.size() - reported)) return;
            }
            // Every level is in order already.
            const auto position = [&](std::size_t run)
            { return cells.begin() + std::ptrdiff_t(run < runs.size() ? runs[run] : cells.size()); };
            for (std::size_t width = 1; width < runs.size(); width *= 2)
                for (std::size_t run = 0; run + width < runs.size(); run += 2 * width)
                    std::inplace_merge(position(run), position(run + width), position(run + 2 * width),
                        [](const WaterwayCell &a, const WaterwayCell &b) { return a.cell < b.cell; });
            found.cells.reserve(cells.size());
            found.areas.reserve(cells.size());
            found.targets.reserve(cells.size());
            for (const WaterwayCell &cell : cells)
            {
                found.cells.push_back(cell.cell);
                found.areas.push_back(cell.area);
                found.targets.push_back(downstreamCell(columns, cell.cell, cell.direction));
            }
        });
    return waterwaysOf(geometry, columns, rows, window, request, minimum_area_m2, streams);
}

} // namespace Aowis::Hydrology

#include <aowis/hydrology/depression_hierarchy.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology
{
namespace
{
constexpr int Dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
constexpr int Dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

bool adjacent(const ElevationGrid &grid, std::uint64_t index, int direction,
              std::uint64_t *target)
{
    const std::int64_t x = std::int64_t(index % grid.columns) + Dx[direction];
    const std::int64_t y = std::int64_t(index / grid.columns) + Dy[direction];
    if (x < 0 || y < 0 || x >= grid.columns || y >= grid.rows)
        return false;
    *target = std::uint64_t(y) * grid.columns + std::uint64_t(x);
    return true;
}

void checkCancelled(const std::atomic<bool> *cancel)
{
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
        throw std::runtime_error("Job canceled");
}

bool isBoundary(const ElevationGrid &grid, std::uint64_t index,
                bool treat_nodata_as_open)
{
    const std::uint64_t x = index % grid.columns;
    const std::uint64_t y = index / grid.columns;
    if (x == 0 || y == 0 || x + 1 == grid.columns || y + 1 == grid.rows)
        return true;
    if (treat_nodata_as_open)
    {
        for (int direction = 0; direction < 8; ++direction)
        {
            std::uint64_t other = 0;
            if (adjacent(grid, index, direction, &other) &&
                !std::isfinite(grid.elevations_m[std::size_t(other)]))
                return true;
        }
    }
    return false;
}

// A cell with its elevation as an integer that sorts like the elevation.
struct SortedCell
{
    std::uint32_t key;
    std::uint32_t index;
};

std::uint32_t elevationKey(float elevation)
{
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(elevation + 0.0f); // -0 becomes +0
    return (bits & 0x80000000U) != 0 ? ~bits : bits | 0x80000000U;
}

float keyElevation(std::uint32_t key)
{
    return std::bit_cast<float>((key & 0x80000000U) != 0 ? key & 0x7FFFFFFFU : ~key);
}

// Cells by ascending elevation, equal ones by index. A stable radix sort reads
// memory in order, which a comparison sort of indices would not.
std::vector<SortedCell> cellsByElevation(const ElevationGrid &source, bool reject_interior_nodata,
                                         const std::atomic<bool> *cancel_requested)
{
    constexpr int bits = 11;
    constexpr std::uint32_t buckets = 1U << bits;
    std::array<std::vector<std::uint64_t>, 3> starts;
    for (std::vector<std::uint64_t> &counts : starts) counts.assign(buckets, 0);
    std::vector<SortedCell> cells;
    cells.reserve(source.elevations_m.size());
    std::uint64_t index = 0;
    for (std::uint32_t row = 0; row < source.rows; ++row)
    {
        checkCancelled(cancel_requested);
        for (std::uint32_t column = 0; column < source.columns; ++column, ++index)
        {
            const float height = source.elevations_m[std::size_t(index)];
            if (!std::isfinite(height))
            {
                if (reject_interior_nodata && row > 0 && row + 1 < source.rows &&
                    column > 0 && column + 1 < source.columns)
                    throw std::invalid_argument("Interior NoData in depression analysis domain");
                continue;
            }
            const std::uint32_t key = elevationKey(height);
            cells.push_back({key, std::uint32_t(index)});
            for (std::size_t pass = 0; pass < starts.size(); ++pass)
                ++starts[pass][(key >> (bits * int(pass))) & (buckets - 1)];
        }
    }
    std::vector<SortedCell> sorted(cells.size());
    for (std::size_t pass = 0; pass < starts.size(); ++pass)
    {
        std::uint64_t start = 0;
        for (std::uint64_t &bucket : starts[pass]) start += std::exchange(bucket, start);
        std::uint64_t steps = 0;
        for (const SortedCell &cell : cells)
        {
            if ((++steps & 0xFFFFFU) == 0) checkCancelled(cancel_requested);
            sorted[std::size_t(starts[pass][(cell.key >> (bits * int(pass))) & (buckets - 1)]++)] = cell;
        }
        cells.swap(sorted);
    }
    return cells;
}

// The connected ponds while the water level rises. Every flooded cell stores
// the number of a component; only cells that start a new pond create one, so
// this takes four bytes per cell plus a record per local minimum.
class Ponds
{
public:
    struct Component
    {
        std::uint32_t root = 0;
        bool open = false;
        std::int64_t basin = -1;
        std::uint64_t cells = 0;
        double area = 0.0;
        // The datum is the component minimum, avoiding cancellation of two
        // enormous absolute-height*area values for shallow basins.
        double minimum_height = 0.0;
        double relative_height_area = 0.0;
    };

    std::uint32_t create(double height)
    {
        const std::uint32_t id = std::uint32_t(this->components.size());
        Component component;
        component.root = id;
        component.minimum_height = height;
        this->components.push_back(component);
        return id;
    }

    Component &at(std::uint32_t id) { return this->components[std::size_t(id)]; }

    std::uint32_t find(std::uint32_t id)
    {
        std::uint32_t root = id;
        while (at(root).root != root) root = at(root).root;
        while (id != root) id = std::exchange(at(id).root, root);
        return root;
    }

    void addCells(std::uint32_t root, double height, std::uint64_t cells, double area)
    {
        Component &component = at(root);
        component.cells += cells;
        component.area += area;
        component.relative_height_area += (height - component.minimum_height) * area;
    }

    std::uint32_t unite(std::uint32_t left, std::uint32_t right)
    {
        if (left == right) return left;
        if (at(left).cells < at(right).cells ||
            (at(left).cells == at(right).cells && right < left))
            std::swap(left, right);
        Component &into = at(left);
        Component &from = at(right);
        const double reference = std::min(into.minimum_height, from.minimum_height);
        into.relative_height_area += from.relative_height_area +
            (into.minimum_height - reference) * into.area +
            (from.minimum_height - reference) * from.area;
        into.area += from.area;
        into.cells += from.cells;
        into.minimum_height = reference;
        into.open = into.open || from.open;
        from.root = left;
        return left;
    }

private:
    std::vector<Component> components;
};

// When the component first reaches its saddle, only cells BELOW the saddle
// have accumulated water. The new saddle cells themselves contribute zero.
void finishBasin(DepressionHierarchy &result, const Ponds::Component &pond,
                 double saddle, std::uint64_t saddle_cell,
                 bool to_boundary, std::int64_t parent)
{
    if (pond.basin < 0) return;
    DepressionBasin &basin = result.basins[std::size_t(pond.basin)];
    if (std::isfinite(basin.spill_elevation_m))
        throw std::runtime_error("Depression hierarchy attempted to finalize a basin twice");
    basin.spill_elevation_m = saddle;
    basin.spill_cell = saddle_cell;
    basin.spills_to_domain_boundary = to_boundary;
    basin.parent_index = parent;
    basin.capacity_at_spill_m3 = std::max(0.0,
        (saddle - pond.minimum_height) * pond.area - pond.relative_height_area);
    basin.area_below_spill_m2 = pond.area;
    basin.cells_below_spill = pond.cells;
}

} // namespace

DepressionHierarchy buildDepressionHierarchy(
    const ElevationGrid &source, bool reject_interior_nodata,
    const std::atomic<bool> *cancel_requested)
{
    checkCancelled(cancel_requested);
    if (source.columns < 2 || source.rows < 2 ||
        std::uint64_t(source.columns) * source.rows != source.elevations_m.size())
        throw std::invalid_argument("Invalid source elevation raster for depression hierarchy");
    validateRasterGeometry(source.geometry, source.columns, source.rows);
    const std::uint64_t cell_count = std::uint64_t(source.columns) * source.rows;
    if (cell_count > MaximumGridCells)
        throw std::invalid_argument("Depression hierarchy raster too large");
    const std::vector<SortedCell> sorted =
        cellsByElevation(source, reject_interior_nodata, cancel_requested);

    // A raster row has one metric cell area under the current raster
    // geometry contract. GeographicLib polygon evaluation is expensive;
    // calculating it once per cell was the dominant work on real DEMs.
    // Retain the identical geodesic calculation, just reuse its result.
    std::vector<double> row_cell_areas(std::size_t(source.rows), 0.0);
    for (std::uint32_t row = 0; row < source.rows; ++row)
    {
        if ((row & 255U) == 0) checkCancelled(cancel_requested);
        row_cell_areas[std::size_t(row)] =
            rasterRowCellAreaM2(source.geometry, source.columns, row);
    }

    DepressionHierarchy result;
    result.valid_cells = sorted.size();
    result.columns = source.columns;
    result.rows = source.rows;

    // Component numbers of flooded cells, or one of these.
    constexpr std::uint32_t dry = 0xFFFFFFFFU;     // above the water, or no data
    constexpr std::uint32_t rising = 0xFFFFFFFEU;  // at the current level, not handled yet
    constexpr std::uint32_t current = 0xFFFFFFFDU; // in the plateau being handled
    Ponds ponds;
    std::vector<std::uint32_t> pond_of(std::size_t(cell_count), dry);
    // Reused across plateaus. Equal-elevation cells are handled together, which
    // avoids inventing a basin for every pixel in a flat depression floor.
    std::vector<std::uint32_t> plateau;
    std::vector<std::uint32_t> neighbours;
    std::vector<std::uint32_t> closed;

    const auto floodPlateau = [&](std::uint32_t first_cell, double height)
    {
        plateau.assign(1, first_cell);
        neighbours.clear();
        pond_of[std::size_t(first_cell)] = current;
        bool open = false;
        double area = 0.0;
        for (std::size_t at = 0; at < plateau.size(); ++at)
        {
            if ((at & 0xFFFFU) == 0xFFFFU) checkCancelled(cancel_requested);
            const std::uint64_t index = plateau[at];
            area += row_cell_areas[std::size_t(index / source.columns)];
            open = open || isBoundary(source, index, !reject_interior_nodata);
            for (int direction = 0; direction < 8; ++direction)
            {
                std::uint64_t other = 0;
                if (!adjacent(source, index, direction, &other)) continue;
                std::uint32_t &pond = pond_of[std::size_t(other)];
                if (pond == rising)
                {
                    pond = current;
                    plateau.push_back(std::uint32_t(other));
                }
                else if (pond < current)
                {
                    pond = ponds.find(pond);
                    if (neighbours.empty() || neighbours.back() != pond) neighbours.push_back(pond);
                }
            }
        }
        if (open) result.has_open_boundary = true;
        std::sort(neighbours.begin(), neighbours.end());
        neighbours.erase(std::unique(neighbours.begin(), neighbours.end()), neighbours.end());
        closed.clear();
        for (const std::uint32_t pond : neighbours)
        {
            if (ponds.at(pond).open) open = true;
            else if (ponds.at(pond).basin >= 0) closed.push_back(pond);
        }

        std::int64_t next_basin = -1;
        if (open)
        {
            for (const std::uint32_t pond : closed)
                finishBasin(result, ponds.at(pond), height, first_cell, true, -1);
        }
        else if (closed.size() >= 2)
        {
            // Children in ascending order, like in a decoded archive.
            std::sort(closed.begin(), closed.end(), [&ponds](std::uint32_t left, std::uint32_t right)
            {
                return ponds.at(left).basin < ponds.at(right).basin;
            });
            next_basin = std::int64_t(result.basins.size());
            DepressionBasin parent;
            parent.index = std::uint64_t(next_basin);
            parent.spill_cell = first_cell;
            parent.formation_elevation_m = height;
            parent.minimum_elevation_m = std::numeric_limits<double>::infinity();
            for (const std::uint32_t pond : closed)
            {
                const std::uint64_t child_id = std::uint64_t(ponds.at(pond).basin);
                const DepressionBasin &child = result.basins[std::size_t(child_id)];
                if (child.minimum_elevation_m < parent.minimum_elevation_m)
                {
                    parent.minimum_elevation_m = child.minimum_elevation_m;
                    parent.minimum_cell = child.minimum_cell;
                }
                parent.child_indices.push_back(child_id);
                finishBasin(result, ponds.at(pond), height, first_cell, false, next_basin);
            }
            result.basins.push_back(std::move(parent));
        }
        else if (closed.size() == 1)
            next_basin = ponds.at(closed.front()).basin;
        else
        {
            // Newly appearing isolated flat plateau: local minimum.
            next_basin = std::int64_t(result.basins.size());
            DepressionBasin leaf;
            leaf.index = std::uint64_t(next_basin);
            leaf.minimum_cell = first_cell;
            leaf.minimum_elevation_m = height;
            leaf.formation_elevation_m = height;
            leaf.spill_cell = first_cell;
            result.basins.push_back(std::move(leaf));
        }

        std::uint32_t pond = neighbours.empty() ? ponds.create(height) : neighbours.front();
        for (const std::uint32_t other : neighbours) pond = ponds.unite(pond, other);
        ponds.addCells(pond, height, plateau.size(), area);
        ponds.at(pond).basin = next_basin;
        ponds.at(pond).open = open;
        for (const std::uint32_t cell : plateau) pond_of[std::size_t(cell)] = pond;
    };

    std::uint64_t steps = 0;
    for (std::size_t first = 0; first < sorted.size();)
    {
        const std::uint32_t key = sorted[first].key;
        std::size_t end = first;
        for (; end < sorted.size() && sorted[end].key == key; ++end)
        {
            if ((++steps & 4095U) == 0) checkCancelled(cancel_requested);
            pond_of[std::size_t(sorted[end].index)] = rising;
        }
        const double height = keyElevation(key);
        for (; first < end; ++first)
        {
            if ((++steps & 4095U) == 0) checkCancelled(cancel_requested);
            if (pond_of[std::size_t(sorted[first].index)] == rising)
                floodPlateau(sorted[first].index, height);
        }
    }
    return result;
}

BasinStorageState basinStorageAtLevel(
    const RasterGeometry &geometry, std::uint32_t columns, std::uint32_t rows,
    const std::function<float(std::uint64_t)> &elevation,
    const DepressionHierarchy &hierarchy,
    std::uint64_t basin_index, double water_level_m,
    std::uint64_t max_visited_cells,
    const std::atomic<bool> *cancel_requested)
{
    if (basin_index >= hierarchy.basins.size() || !elevation ||
        columns != hierarchy.columns || rows != hierarchy.rows ||
        !std::isfinite(water_level_m) || max_visited_cells == 0)
        throw std::invalid_argument("Invalid basin storage query");
    const DepressionBasin &basin = hierarchy.basins[std::size_t(basin_index)];
    if (!std::isfinite(basin.spill_elevation_m))
        throw std::invalid_argument("Basin does not have a known outlet within this terrain domain");
    if (water_level_m < basin.formation_elevation_m ||
        water_level_m > basin.spill_elevation_m)
        throw std::invalid_argument("Water level outside basin minimum/spill interval");
    if (water_level_m == basin.spill_elevation_m)
    {
        BasinStorageState result;
        result.water_level_m = water_level_m;
        result.water_volume_m3 = basin.capacity_at_spill_m3;
        result.inundated_cell_area_m2 = basin.area_below_spill_m2;
        result.inundated_cells = basin.cells_below_spill;
        return result;
    }
    const std::uint64_t count = std::uint64_t(columns) * rows;
    if (basin.minimum_cell >= count)
        throw std::invalid_argument("Basin minimum lies outside DEM");
    // Storage queries visit cells in arbitrary BFS order. Lazily calculate
    // each encountered row area once, so even a large connected lake doesn't
    // repeat ellipsoidal-polygon evaluation for every cell.
    std::vector<double> row_cell_areas(std::size_t(rows),
                                       std::numeric_limits<double>::quiet_NaN());
    // One bit per cell (1/32 of a float DEM).
    std::vector<std::uint64_t> visited(std::size_t((count + 63) / 64), 0);
    const auto test_and_set = [&visited](std::uint64_t cell)
    {
        std::uint64_t &word = visited[std::size_t(cell / 64)];
        const std::uint64_t bit = std::uint64_t(1) << (cell % 64);
        const bool already = (word & bit) != 0;
        word |= bit;
        return already;
    };
    std::queue<std::uint64_t> ready;
    test_and_set(basin.minimum_cell);
    ready.push(basin.minimum_cell);
    BasinStorageState result;
    result.water_level_m = water_level_m;
    while (!ready.empty())
    {
        if ((result.inundated_cells & 4095U) == 0) checkCancelled(cancel_requested);
        const std::uint64_t index = ready.front();
        ready.pop();
        if (++result.inundated_cells > max_visited_cells)
            throw std::runtime_error("Basin storage query cell limit exceeded");
        const double cell_elevation = elevation(index);
        const std::size_t row = std::size_t(index / columns);
        double &area = row_cell_areas[row];
        if (std::isnan(area))
            area = rasterRowCellAreaM2(geometry, columns, std::uint32_t(row));
        result.inundated_cell_area_m2 += area;
        result.water_volume_m3 += std::max(0.0, water_level_m - cell_elevation) * area;
        const std::int64_t x = std::int64_t(index % columns);
        const std::int64_t y = std::int64_t(index / columns);
        for (int direction = 0; direction < 8; ++direction)
        {
            const std::int64_t nx = x + Dx[direction];
            const std::int64_t ny = y + Dy[direction];
            if (nx < 0 || ny < 0 || nx >= columns || ny >= rows)
                continue;
            const std::uint64_t other = std::uint64_t(ny) * columns + std::uint64_t(nx);
            if ((visited[std::size_t(other / 64)] >> (other % 64)) & 1U)
                continue;
            const float other_elevation = elevation(other);
            if (!std::isfinite(other_elevation) || other_elevation > water_level_m)
                continue;
            test_and_set(other);
            ready.push(other);
        }
    }
    return result;
}

BasinStorageState basinStorageAtLevel(
    const ElevationGrid &source, const DepressionHierarchy &hierarchy,
    std::uint64_t basin_index, double water_level_m,
    std::uint64_t max_visited_cells,
    const std::atomic<bool> *cancel_requested)
{
    if (std::uint64_t(source.columns) * source.rows != source.elevations_m.size())
        throw std::invalid_argument("Invalid basin storage query");
    return basinStorageAtLevel(source.geometry, source.columns, source.rows,
        [&source](std::uint64_t cell) { return source.elevations_m[std::size_t(cell)]; },
        hierarchy, basin_index, water_level_m, max_visited_cells, cancel_requested);
}

} // namespace Aowis::Hydrology

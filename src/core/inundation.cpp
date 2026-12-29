#include <aowis/hydrology/inundation.h>

#include <aowis/hydrology/geometry.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology
{
namespace
{
constexpr int Dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
constexpr int Dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

void checkCancellation(const std::atomic<bool> *cancel_requested)
{
    if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
        throw std::runtime_error("Static inundation reconstruction canceled");
}

bool nearVolume(double left, double right)
{
    return std::abs(left - right) <= 1e-7 * std::max({1.0, std::abs(left), std::abs(right)});
}

// The elevation raster holds floats and rows share a cell area, so twelve bytes
// per cell are enough even for a lake basin of a hundred million cells.
struct Cell
{
    Cell(std::uint64_t index, float height) :
        index_low(std::uint32_t(index)), index_high(std::uint32_t(index >> 32)), height(height) {}
    std::uint64_t index() const { return std::uint64_t(this->index_high) << 32 | this->index_low; }

    std::uint32_t index_low;
    std::uint32_t index_high;
    float height;
};

// Enumerate the pre-spill connected basin ONCE. This includes both sides of
// any already formed saddle, but not the spill saddle itself or an exterior
// cell. Do not use conditioned (possibly breached) elevations here.
// Basins below their spill elevations never overlap, so all share "visited".
void connectedBelowSpill(
    const ElevationGrid &dem, const DepressionBasin &basin,
    CellVector<std::uint8_t> &visited, std::vector<double> &row_areas,
    CellVector<Cell> &result,
    std::uint64_t *budget, const std::atomic<bool> *cancel_requested)
{
    const std::uint64_t count = std::uint64_t(dem.columns) * dem.rows;
    if (basin.minimum_cell >= count ||
        !(double(dem.elevations_m[std::size_t(basin.minimum_cell)]) < basin.spill_elevation_m))
        throw std::invalid_argument("Basin minimum is not below its spill elevation");
    result.clear();
    result.reserve(std::size_t(std::min(basin.cells_below_spill, count)));
    result.push_back({basin.minimum_cell, dem.elevations_m[std::size_t(basin.minimum_cell)]});
    visited[std::size_t(basin.minimum_cell)] = 1;
    for (std::size_t at = 0; at < result.size(); ++at)
    {
        if (at % 4096 == 0) checkCancellation(cancel_requested);
        if (*budget == 0)
            throw std::runtime_error("Static inundation cell budget exceeded");
        --*budget;
        const std::uint64_t index = result[at].index();
        const std::int64_t x = std::int64_t(index % dem.columns);
        const std::int64_t y = std::int64_t(index / dem.columns);
        // Geodesic cell areas are constant along a row and expensive
        // (~2 us each); evaluate each row once for the whole reconstruction.
        double &area = row_areas[std::size_t(y)];
        if (std::isnan(area))
            area = rasterRowCellAreaM2(dem.geometry, dem.columns, std::uint32_t(y));
        for (int direction = 0; direction < 8; ++direction)
        {
            const std::int64_t nx = x + Dx[direction];
            const std::int64_t ny = y + Dy[direction];
            if (nx < 0 || ny < 0 || nx >= dem.columns || ny >= dem.rows)
                continue;
            const std::uint64_t next = std::uint64_t(ny) * dem.columns + std::uint64_t(nx);
            const float height = dem.elevations_m[std::size_t(next)];
            if (visited[std::size_t(next)] != 0 || !(double(height) < basin.spill_elevation_m))
                continue;
            visited[std::size_t(next)] = 1;
            result.push_back({next, height});
        }
    }
}

// Exact piecewise-linear inversion of V(h) = sum(area_i * max(0,h-z_i)).
// No iterative basin flood or floating-point cancellation of absolute level
// times total area. Height groups are deterministic for identical DEM input.
double levelForVolume(CellVector<Cell> &cells, std::uint32_t columns,
                      const std::vector<double> &row_areas, double volume, double spill,
                      const std::atomic<bool> *cancel_requested)
{
    std::uint32_t comparisons = 0;
    std::sort(cells.begin(), cells.end(), [&](const Cell &left, const Cell &right)
    {
        if ((++comparisons & 0xFFFFFU) == 0) checkCancellation(cancel_requested);
        return left.height == right.height ? left.index() < right.index() :
            left.height < right.height;
    });
    double level = cells.front().height;
    double cumulative_area = 0.0;
    double cumulative_volume = 0.0;
    std::size_t index = 0;
    while (index < cells.size())
    {
        const double next_height = cells[index].height;
        const double additional = cumulative_area * (next_height - level);
        if (volume <= cumulative_volume + additional && cumulative_area > 0.0)
            return level + std::max(0.0, (volume - cumulative_volume) / cumulative_area);
        cumulative_volume += additional;
        level = next_height;
        while (index < cells.size() && cells[index].height == next_height)
            cumulative_area += row_areas[std::size_t(cells[index++].index() / columns)];
    }
    if (cumulative_area <= 0.0)
        throw std::runtime_error("Invalid basin area");
    const double upper_volume = cumulative_volume + cumulative_area * (spill - level);
    if (!nearVolume(upper_volume, volume) && volume > upper_volume)
        throw std::invalid_argument("Stored volume exceeds basin topographic capacity");
    return std::min(spill, level + std::max(0.0, volume - cumulative_volume) / cumulative_area);
}

} // namespace

StaticInundation reconstructStaticInundation(
    const ElevationGrid &original_dem,
    const DepressionHierarchy &hierarchy,
    const RunoffRedistribution &redistribution,
    std::uint64_t maximum_visited_cells,
    const std::atomic<bool> *cancel_requested)
{
    checkCancellation(cancel_requested);
    const std::uint64_t count = std::uint64_t(original_dem.columns) * original_dem.rows;
    if (count == 0 || original_dem.columns < 2 || original_dem.rows < 2 ||
        maximum_visited_cells == 0 || original_dem.elevations_m.size() != count ||
        hierarchy.columns != original_dem.columns || hierarchy.rows != original_dem.rows ||
        hierarchy.valid_cells != count ||
        redistribution.basins.size() != hierarchy.basins.size())
        throw std::invalid_argument("Mismatched static inundation input grids and basin states");
    validateRasterGeometry(original_dem.geometry, original_dem.columns, original_dem.rows);
    for (std::uint64_t cell = 0; cell < count; ++cell)
        if (!std::isfinite(original_dem.elevations_m[std::size_t(cell)]))
            throw std::invalid_argument("Static inundation requires complete original DEM coverage");
    // The merge tree is a topographic connectivity tree, not one globally
    // connected pond. Until all children reach a merge saddle, their water
    // remains in separate sub-basins and each has its own hydrostatic level.
    // Walk the tree iteratively; select the HIGHEST connected node whose
    // children have reached the saddle, or descend into pre-merge children.
    // Redistribution's deterministic allocation is a modeling assumption,
    // not a unique steady-state hydraulic solution.
    const CellStoragePointer storage = original_dem.elevations_m.storage();
    CellVector<std::uint64_t> active_basins(storage);
    CellVector<std::uint64_t> pending(storage);
    double all_roots_storage = 0.0;
    bool unresolved = false;
    StaticInundation result;
    for (std::size_t i = 0; i < hierarchy.basins.size(); ++i)
    {
        const DepressionBasin &basin = hierarchy.basins[i];
        const BasinRedistributionState &state = redistribution.basins[i];
        if (basin.index != i || state.basin_index != i ||
            basin.minimum_cell >= count || basin.spill_cell >= count ||
            double(original_dem.elevations_m[std::size_t(basin.minimum_cell)]) !=
                basin.minimum_elevation_m ||
            double(original_dem.elevations_m[std::size_t(basin.spill_cell)]) !=
                basin.spill_elevation_m ||
            !std::isfinite(state.stored_in_subtree_m3) ||
            state.stored_in_subtree_m3 < 0.0 ||
            !std::isfinite(basin.capacity_at_spill_m3) ||
            !std::isfinite(basin.spill_elevation_m) ||
            basin.capacity_at_spill_m3 < 0.0 ||
            state.stored_in_subtree_m3 > basin.capacity_at_spill_m3 +
                1e-7 * std::max(1.0, basin.capacity_at_spill_m3))
            throw std::invalid_argument("Invalid basin storage state for static inundation");
        for (const std::uint64_t child : basin.child_indices)
            if (child >= i ||
                hierarchy.basins[std::size_t(child)].parent_index != std::int64_t(i))
                throw std::invalid_argument("Invalid basin child relationship");
        if (basin.parent_index < 0)
        {
            all_roots_storage += state.stored_in_subtree_m3;
            pending.push_back(std::uint64_t(i));
        }
    }
    if (!nearVolume(all_roots_storage, redistribution.basin_storage_m3))
        throw std::invalid_argument("Static inundation does not match retained basin volume");
    std::uint64_t traversals = 0;
    double selected_storage = 0.0;
    while (!pending.empty())
    {
        if ((++traversals & 4095U) == 0) checkCancellation(cancel_requested);
        if (traversals > hierarchy.basins.size())
            throw std::invalid_argument("Cyclic or duplicated basin hierarchy");
        const std::uint64_t index = pending.back();
        pending.pop_back();
        const DepressionBasin &basin = hierarchy.basins[std::size_t(index)];
        const BasinRedistributionState &state = redistribution.basins[std::size_t(index)];
        if (state.stored_in_subtree_m3 <= 0.0) continue;
        if (basin.child_indices.empty())
        {
            active_basins.push_back(index);
            selected_storage += state.stored_in_subtree_m3;
            continue;
        }
        double child_volume = 0.0;
        double saddle_capacity = 0.0;
        bool children_full = true;
        for (const std::uint64_t child : basin.child_indices)
        {
            const DepressionBasin &subbasin = hierarchy.basins[std::size_t(child)];
            const BasinRedistributionState &substate = redistribution.basins[std::size_t(child)];
            saddle_capacity += subbasin.capacity_at_spill_m3;
            child_volume += substate.stored_in_subtree_m3;
            if (!nearVolume(substate.stored_in_subtree_m3, subbasin.capacity_at_spill_m3))
                children_full = false;
        }
        // Two separate saddles of the same elevation leave a parent between
        // them without any depth of its own; its ponds touch at a single level
        // and are not connected below it, so they are reconstructed one by one.
        const bool has_depth = basin.spill_elevation_m > basin.formation_elevation_m;
        if (has_depth && children_full && state.stored_in_subtree_m3 +
            1e-7 * std::max(1.0, saddle_capacity) >= saddle_capacity)
        {
            active_basins.push_back(index);
            selected_storage += state.stored_in_subtree_m3;
        }
        else if (nearVolume(child_volume, state.stored_in_subtree_m3))
        {
            // The merge saddle was not reached: reconstruct each wet child
            // independently. The specific distribution among them is inherited
            // from the deterministic, non-hydrodynamic runoff allocation.
            if (!children_full) result.allocation_assumed = true;
            for (const std::uint64_t child : basin.child_indices)
                pending.push_back(child);
        }
        else
            unresolved = true; // Water cannot be assigned to connected ponds.
    }
    if (unresolved || !nearVolume(selected_storage, redistribution.basin_storage_m3))
    {
        result.status = InundationStatus::UnresolvedPartialMerge;
        result.allocation_assumed = false;
        return result; // No depth image for an unaccounted parent storage volume.
    }
    if (count > maximum_visited_cells)
        throw std::runtime_error("Static inundation raster exceeds cell budget");
    result.depth_m = CellVector<float>(storage);
    result.depth_m.resize(std::size_t(count));
    result.surfaces = CellVector<BasinWaterSurface>(storage);
    CellVector<std::uint8_t> visited(storage);
    visited.resize(std::size_t(count));
    std::vector<double> row_areas(std::size_t(original_dem.rows),
                                  std::numeric_limits<double>::quiet_NaN());
    CellVector<Cell> cells(storage);
    std::uint64_t budget = maximum_visited_cells;
    for (const std::uint64_t root_index : active_basins)
    {
        checkCancellation(cancel_requested);
        const DepressionBasin &basin = hierarchy.basins[std::size_t(root_index)];
        const BasinRedistributionState &state = redistribution.basins[std::size_t(root_index)];
        connectedBelowSpill(original_dem, basin, visited, row_areas, cells,
            &budget, cancel_requested);
        double capacity = 0.0;
        for (const Cell &cell : cells)
            capacity += (basin.spill_elevation_m - cell.height) *
                row_areas[std::size_t(cell.index() / original_dem.columns)];
        if (!nearVolume(capacity, basin.capacity_at_spill_m3))
            throw std::invalid_argument("Connected DEM basin volume disagrees with hierarchy");
        const double level = levelForVolume(cells, original_dem.columns, row_areas,
            state.stored_in_subtree_m3, basin.spill_elevation_m, cancel_requested);
        if (!basin.child_indices.empty() &&
            level + 1e-6 < basin.formation_elevation_m)
            throw std::invalid_argument("Merged basin water surface is below its formation saddle");
        BasinWaterSurface surface;
        surface.basin_index = root_index;
        surface.stored_volume_m3 = state.stored_in_subtree_m3;
        surface.water_level_m = level;
        double physically_stored_m3 = 0.0;
        double raster_stored_m3 = 0.0;
        for (const Cell &cell : cells)
        {
            const double depth = std::max(0.0, level - cell.height);
            if (depth <= 0.0) continue;
            if (result.depth_m[std::size_t(cell.index())] > 0.0f)
                throw std::runtime_error("Distinct active basins have overlapping inundation");
            if (depth > std::numeric_limits<float>::max())
                throw std::runtime_error("Inundation depth exceeds float32 range");
            result.depth_m[std::size_t(cell.index())] = float(depth);
            const double area = row_areas[std::size_t(cell.index() / original_dem.columns)];
            physically_stored_m3 += depth * area;
            raster_stored_m3 += double(result.depth_m[std::size_t(cell.index())]) * area;
            surface.inundated_area_m2 += area;
            ++surface.inundated_cells;
        }
        if (!nearVolume(physically_stored_m3, state.stored_in_subtree_m3) ||
            std::abs(raster_stored_m3 - state.stored_in_subtree_m3) >
                5e-6 * std::max(1.0, state.stored_in_subtree_m3))
            throw std::runtime_error("Static inundation depth raster fails volume balance");
        result.reconstructed_volume_m3 += physically_stored_m3;
        result.inundated_area_m2 += surface.inundated_area_m2;
        result.inundated_cells += surface.inundated_cells;
        result.surfaces.push_back(surface);
    }
    if (!nearVolume(result.reconstructed_volume_m3, redistribution.basin_storage_m3))
        throw std::runtime_error("Reconstructed inundation volume does not match stored runoff");
    return result;
}

} // namespace Aowis::Hydrology

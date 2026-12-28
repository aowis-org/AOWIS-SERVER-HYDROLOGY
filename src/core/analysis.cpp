#include <aowis/hydrology/analysis.h>

#include <algorithm>
#include <array>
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
constexpr int NeighborDx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
constexpr int NeighborDy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

constexpr std::uint8_t Unassigned = 254; // flat cell without a route yet

struct FloodCell
{
    float elevation_m;
    std::uint32_t index;
};

struct GreaterFloodCell
{
    bool operator()(const FloodCell &left, const FloodCell &right) const
    {
        if (left.elevation_m != right.elevation_m)
            return left.elevation_m > right.elevation_m;
        return left.index > right.index;
    }
};

bool validCell(const ElevationGrid &grid, std::uint64_t index)
{
    return std::isfinite(grid.elevations_m[std::size_t(index)]);
}

bool neighbor(const ElevationGrid &grid, std::uint64_t index, int direction,
              std::uint64_t *out_index)
{
    const std::int64_t x = std::int64_t(index % grid.columns) + NeighborDx[direction];
    const std::int64_t y = std::int64_t(index / grid.columns) + NeighborDy[direction];
    if (x < 0 || y < 0 || x >= grid.columns || y >= grid.rows)
        return false;
    *out_index = std::uint64_t(y) * grid.columns + std::uint64_t(x);
    return true;
}

void validateGrid(const ElevationGrid &grid)
{
    if (std::uint64_t(grid.columns) * grid.rows != grid.elevations_m.size())
        throw std::invalid_argument("Elevation array size differs from raster geometry");
    validateRasterGeometry(grid.geometry, grid.columns, grid.rows);
    if (grid.elevations_m.size() > MaximumGridCells)
        throw std::invalid_argument("Raster exceeds the 32-bit cell index range");
}

// Priority-Flood with a plain queue for cells inside depressions (Barnes et
// al. 2014): only cells above the current water level need the ordered queue.
std::vector<float> priorityFlood(const ElevationGrid &grid,
                                 const std::vector<float> &source,
                                 bool allow_holes,
                                 const std::function<void()> &checkCancellation)
{
    const std::uint64_t count = std::uint64_t(grid.columns) * grid.rows;
    std::vector<float> filled = source;
    std::vector<std::uint8_t> visited(std::size_t(count), 0);
    std::priority_queue<FloodCell, std::vector<FloodCell>, GreaterFloodCell> frontier;
    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (!std::isfinite(source[std::size_t(index)]))
            continue;
        const std::uint64_t x = index % grid.columns;
        const std::uint64_t y = index / grid.columns;
        bool boundary = x == 0 || y == 0 || x + 1 == grid.columns || y + 1 == grid.rows;
        if (!boundary && allow_holes)
        {
            for (int direction = 0; direction < 8; ++direction)
            {
                std::uint64_t adjacent = 0;
                if (neighbor(grid, index, direction, &adjacent) &&
                    !std::isfinite(source[std::size_t(adjacent)]))
                    boundary = true;
            }
        }
        if (boundary)
        {
            visited[std::size_t(index)] = 1;
            frontier.push({filled[std::size_t(index)], std::uint32_t(index)});
        }
    }
    std::queue<FloodCell> below_water;
    std::uint64_t steps = 0;
    while (!frontier.empty() || !below_water.empty())
    {
        if ((++steps & 4095U) == 0) checkCancellation();
        FloodCell current{};
        if (!below_water.empty())
        {
            current = below_water.front();
            below_water.pop();
        }
        else
        {
            current = frontier.top();
            frontier.pop();
        }
        for (int direction = 0; direction < 8; ++direction)
        {
            std::uint64_t adjacent = 0;
            if (!neighbor(grid, current.index, direction, &adjacent) ||
                visited[std::size_t(adjacent)] ||
                !std::isfinite(source[std::size_t(adjacent)]))
                continue;
            visited[std::size_t(adjacent)] = 1;
            const float level = std::max(source[std::size_t(adjacent)], current.elevation_m);
            filled[std::size_t(adjacent)] = level;
            if (level > current.elevation_m)
                frontier.push({level, std::uint32_t(adjacent)});
            else
                below_water.push({level, std::uint32_t(adjacent)});
        }
    }
    return filled;
}

// Steepest-descent D8 links on the given routing surface. Seeds flat
// routing from each cell that already has a strictly lower neighbor or an open
// domain boundary; multi-source BFS then propagates routes through
// same-height plateaus without changing the elevations. A closed flat
// depression keeps one deterministic sink per connected flat component.
// Shared by analyze() and dryD8Downstream() so both produce identical links.
void routeD8(const ElevationGrid &grid, const std::vector<float> &surface,
             bool reject_interior_nodata,
             const std::function<void()> &checkCancellation,
             std::vector<std::uint8_t> &directions)
{
    const std::uint64_t count = std::uint64_t(grid.columns) * grid.rows;
    directions.assign(std::size_t(count), NoDownstream);
    std::array<double, 8> row_distances = {};
    std::uint64_t cached_row = std::numeric_limits<std::uint64_t>::max();
    std::vector<std::uint32_t> flat_seeds;
    std::queue<std::uint64_t> flat_ready;
    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (!validCell(grid, index))
            continue;
        const std::uint64_t row = index / grid.columns;
        const std::uint64_t column = index % grid.columns;
        if (row != cached_row)
        {
            cached_row = row;
            for (int direction = 0; direction < 8; ++direction)
                row_distances[std::size_t(direction)] = rasterRowNeighborDistanceM(
                    grid.geometry, grid.columns, std::uint32_t(row),
                    NeighborDx[direction], NeighborDy[direction]);
        }
        const double elevation = surface[std::size_t(index)];
        double highest_gradient = 0.0;
        std::uint8_t best = NoDownstream;
        bool touches_open_boundary = column == 0 || row == 0 ||
            column + 1 == grid.columns || row + 1 == grid.rows;
        for (int direction = 0; direction < 8; ++direction)
        {
            std::uint64_t adjacent = 0;
            if (!neighbor(grid, index, direction, &adjacent))
                continue;
            if (!validCell(grid, adjacent))
            {
                if (!reject_interior_nodata)
                    touches_open_boundary = true;
                continue;
            }
            const double gradient = (elevation - surface[std::size_t(adjacent)]) /
                row_distances[std::size_t(direction)];
            if (gradient > highest_gradient)
            {
                highest_gradient = gradient;
                best = std::uint8_t(direction);
            }
        }
        directions[std::size_t(index)] =
            best == NoDownstream && !touches_open_boundary ? Unassigned : best;
    }
    // Only cells beside an unrouted cell of their own height can start a route.
    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (directions[std::size_t(index)] != Unassigned) continue;
        for (int direction = 0; direction < 8; ++direction)
        {
            std::uint64_t adjacent = 0;
            if (neighbor(grid, index, direction, &adjacent) && validCell(grid, adjacent) &&
                directions[std::size_t(adjacent)] != Unassigned &&
                surface[std::size_t(index)] == surface[std::size_t(adjacent)])
                flat_seeds.push_back(std::uint32_t(adjacent));
        }
    }
    std::sort(flat_seeds.begin(), flat_seeds.end());
    flat_seeds.erase(std::unique(flat_seeds.begin(), flat_seeds.end()), flat_seeds.end());
    for (const std::uint32_t seed : flat_seeds) flat_ready.push(seed);
    std::vector<std::uint32_t>().swap(flat_seeds);
    const std::function<void()> routeFlats = [&]()
    {
        std::uint64_t steps = 0;
        while (!flat_ready.empty())
        {
            if ((++steps & 4095U) == 0) checkCancellation();
            const std::uint64_t current = flat_ready.front();
            flat_ready.pop();
            for (int direction = 0; direction < 8; ++direction)
            {
                std::uint64_t adjacent = 0;
                if (!neighbor(grid, current, direction, &adjacent) ||
                    directions[std::size_t(adjacent)] != Unassigned ||
                    surface[std::size_t(current)] != surface[std::size_t(adjacent)])
                    continue;
                directions[std::size_t(adjacent)] = std::uint8_t((direction + 4) % 8);
                flat_ready.push(adjacent);
            }
        }
    };
    routeFlats();
    // A remaining equal-height component cannot reach any strictly lower
    // cell or any boundary: preserve one true internal sink at its first
    // (row-major) cell, and route the rest of that component to the sink.
    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (directions[std::size_t(index)] != Unassigned)
            continue;
        directions[std::size_t(index)] = NoDownstream;
        flat_ready.push(index);
        routeFlats();
    }
}

void rejectInteriorNoData(const ElevationGrid &grid,
                          const std::function<void()> &checkCancellation)
{
    for (std::uint32_t row = 1; row + 1 < grid.rows; ++row)
    {
        if ((row & 63U) == 0) checkCancellation();
        for (std::uint32_t column = 1; column + 1 < grid.columns; ++column)
        {
            const std::uint64_t index = std::uint64_t(row) * grid.columns + column;
            if (!validCell(grid, index))
                throw std::invalid_argument("Missing interior DEM cell; fix source coverage before analysis");
        }
    }
}

std::function<void()> cancellationCheck(const std::atomic<bool> *cancel_requested)
{
    return [cancel_requested]()
    {
        if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
            throw std::runtime_error("Job canceled");
    };
}

struct BreachStep
{
    double cost_m3 = 0.0;
    std::uint64_t index = 0;
    std::uint32_t steps = 0;
};

struct GreaterBreachStep
{
    bool operator()(const BreachStep &left, const BreachStep &right) const
    {
        if (left.cost_m3 != right.cost_m3)
            return left.cost_m3 > right.cost_m3;
        if (left.steps != right.steps)
            return left.steps > right.steps;
        return left.index > right.index;
    }
};

// Deliberately bounded local, least-excavation search for closed pits. A route
// must finish on terrain lower than the pit that already drains without a
// further fill above the pit's elevation. All cuts stay at or above pit level,
// so no invented epsilon gradient affects physical storage. Flat propagation
// in the flow graph handles the resulting zero-gradient trench.
void carveConstrainedBreaches(const ElevationGrid &grid,
                             const std::vector<float> &original_fill,
                             const AnalysisOptions &options,
                             CompactAnalysis &result,
                             const std::vector<double> &row_areas,
                             const std::function<void()> &checkCancellation)
{
    // Only the dry D8 links of the source DEM are needed to find closed pits.
    // The interior NoData policy was already validated by analyze().
    std::vector<std::uint8_t> unfilled_directions;
    routeD8(grid, grid.elevations_m, options.reject_interior_nodata,
            checkCancellation, unfilled_directions);
    const std::uint32_t max_steps = options.maximum_breach_path_cells;
    const std::uint64_t count = std::uint64_t(grid.columns) * grid.rows;
    // Per-search state is localized to the configured maximum path radius,
    // not allocated once per whole region times the number of steps.
    const std::uint32_t side = 2 * max_steps + 1;
    const std::size_t stride = std::size_t(side) * side;
    std::vector<double> best(stride * (max_steps + 1),
                             std::numeric_limits<double>::infinity());
    std::vector<std::int64_t> parent(best.size(), -1);
    std::uint32_t candidates = 0;
    for (std::uint64_t sink = 0; sink < count; ++sink)
    {
        if ((sink & 4095U) == 0) checkCancellation();
        if (unfilled_directions[std::size_t(sink)] != NoDownstream ||
            !std::isfinite(grid.elevations_m[std::size_t(sink)]) ||
            original_fill[std::size_t(sink)] <= grid.elevations_m[std::size_t(sink)])
            continue;
        if (++candidates > options.maximum_breach_candidates)
            throw std::runtime_error("Constrained breach candidate limit exceeded; increase limit or use fill/preserve");
        const double sink_height = grid.elevations_m[std::size_t(sink)];
        const std::int64_t sink_x = std::int64_t(sink % grid.columns);
        const std::int64_t sink_y = std::int64_t(sink / grid.columns);
        std::fill(best.begin(), best.end(), std::numeric_limits<double>::infinity());
        std::fill(parent.begin(), parent.end(), -1);
        const std::function<std::size_t(std::uint64_t, std::uint32_t)> stateIndex =
            [&](std::uint64_t index, std::uint32_t steps)
        {
            const std::int64_t x = std::int64_t(index % grid.columns) - sink_x + max_steps;
            const std::int64_t y = std::int64_t(index / grid.columns) - sink_y + max_steps;
            return std::size_t(steps) * stride + std::size_t(y) * side + std::size_t(x);
        };
        best[stateIndex(sink, 0)] = 0.0;
        std::priority_queue<BreachStep, std::vector<BreachStep>, GreaterBreachStep> pending;
        pending.push({0.0, sink, 0});
        std::size_t exit_state = best.size();
        std::uint64_t iterations = 0;
        while (!pending.empty())
        {
            if ((++iterations & 4095U) == 0) checkCancellation();
            const BreachStep current = pending.top();
            pending.pop();
            const std::size_t current_state = stateIndex(current.index, current.steps);
            if (current.cost_m3 != best[current_state])
                continue;
            // Require an actual lower, boundary-connected outflow. Starting
            // cell cannot qualify; a zero-excavation path is not a breach.
            if (current.steps > 0 &&
                grid.elevations_m[std::size_t(current.index)] < sink_height &&
                original_fill[std::size_t(current.index)] <= sink_height)
            {
                exit_state = current_state;
                break;
            }
            if (current.steps == max_steps)
                continue;
            for (int direction = 0; direction < 8; ++direction)
            {
                std::uint64_t next = 0;
                if (!neighbor(grid, current.index, direction, &next) || !validCell(grid, next))
                    continue;
                if (std::abs(std::int64_t(next % grid.columns) - sink_x) > max_steps ||
                    std::abs(std::int64_t(next / grid.columns) - sink_y) > max_steps)
                    continue;
                const double height = result.conditioned_elevations_m[std::size_t(next)];
                const double cut = std::max(0.0, height - sink_height);
                // Enforce maximum *cumulative* cut depth from the immutable
                // source DEM, including previously accepted local trenches.
                const double total_cut = std::max(0.0,
                    double(grid.elevations_m[std::size_t(next)]) - sink_height);
                if (total_cut > options.maximum_breach_cut_depth_m)
                    continue;
                const double area = row_areas[std::size_t(next / grid.columns)];
                // Tiny preference for shorter paths among equal excavation
                // volumes. It is too small to affect metre-scale cut choices.
                const double cost = current.cost_m3 + cut * area + 0.000001;
                if (cost > options.maximum_breach_excavation_m3)
                    continue;
                const std::size_t next_state = stateIndex(next, current.steps + 1);
                if (cost >= best[next_state])
                    continue;
                best[next_state] = cost;
                parent[next_state] = std::int64_t(current_state);
                pending.push({cost, next, current.steps + 1});
            }
        }
        if (exit_state == best.size())
        {
            ++result.rejected_breach_candidates;
            continue;
        }
        // Backtrack to collect path cells; stateIndex encodes their local
        // row/column and hop count. Only accept a path with actual cuts.
        std::vector<std::uint64_t> path;
        std::size_t state = exit_state;
        while (parent[state] >= 0)
        {
            const std::size_t tile = state % stride;
            const std::int64_t x = sink_x + std::int64_t(tile % side) - max_steps;
            const std::int64_t y = sink_y + std::int64_t(tile / side) - max_steps;
            path.push_back(std::uint64_t(y) * grid.columns + std::uint64_t(x));
            state = std::size_t(parent[state]);
        }
        bool modified = false;
        for (std::uint64_t index : path)
        {
            const float original = result.conditioned_elevations_m[std::size_t(index)];
            if (original <= sink_height)
                continue;
            result.conditioned_elevations_m[std::size_t(index)] = float(sink_height);
            modified = true;
        }
        if (modified)
            ++result.accepted_breach_paths;
        else
            ++result.rejected_breach_candidates;
    }
}

}

CompactAnalysis analyzeCompact(ElevationGrid source, const AnalysisOptions &options,
                               const std::atomic<bool> *cancel_requested)
{
    const std::function<void()> checkCancellation = cancellationCheck(cancel_requested);
    checkCancellation();
    validateGrid(source);
    CompactAnalysis result;
    result.source = std::move(source);
    const ElevationGrid &grid = result.source;
    const std::uint64_t count = std::uint64_t(grid.columns) * grid.rows;
    // Geodesic cell areas are constant along a row and expensive (~2 us
    // each): evaluate once per row for accumulation and breach costs.
    std::vector<double> row_areas(std::size_t(grid.rows), 0.0);
    for (std::uint32_t row = 0; row < grid.rows; ++row)
    {
        if ((row & 255U) == 0) checkCancellation();
        row_areas[std::size_t(row)] = rasterRowCellAreaM2(grid.geometry, grid.columns, row);
    }
    if (options.reject_interior_nodata)
        rejectInteriorNoData(grid, checkCancellation);
    if (options.breach_depressions &&
        (!std::isfinite(options.maximum_breach_cut_depth_m) ||
         options.maximum_breach_cut_depth_m <= 0.0 ||
         !std::isfinite(options.maximum_breach_excavation_m3) ||
         options.maximum_breach_excavation_m3 <= 0.0 ||
         options.maximum_breach_path_cells < 2 ||
         options.maximum_breach_path_cells > 32 ||
         options.maximum_breach_candidates == 0))
        throw std::invalid_argument("Invalid constrained breach limits");

    // The diagnostic fill is always calculated from source elevation, never
    // from a breached or routed surface. That keeps physical storage metrics
    // comparable across all conditioning modes.
    std::vector<float> filled = priorityFlood(grid, grid.elevations_m,
                                              !options.reject_interior_nodata,
                                              checkCancellation);
    if (options.fill_depressions && !options.breach_depressions)
        result.conditioned_elevations_m = std::move(filled); // one surface serves both
    else
    {
        result.conditioned_elevations_m = grid.elevations_m;
        if (options.breach_depressions)
            carveConstrainedBreaches(grid, filled, options, result, row_areas, checkCancellation);
        if (options.fill_depressions)
            result.conditioned_elevations_m = priorityFlood(
                grid, result.conditioned_elevations_m, !options.reject_interior_nodata,
                checkCancellation);
        result.separate_filled_elevations_m = std::move(filled);
    }

    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (!validCell(grid, index))
            continue;
        const double row_area = row_areas[std::size_t(index / grid.columns)];
        const float depth = result.potentialFillDepth(index);
        result.potential_fill_volume_m3 += double(depth) * row_area;
        if (depth > 0.0f)
        {
            ++result.potential_fill_cell_count;
            result.maximum_potential_fill_m = std::max(result.maximum_potential_fill_m, depth);
        }
        const float elevation = grid.elevations_m[std::size_t(index)];
        const float conditioned = result.conditioned_elevations_m[std::size_t(index)];
        if (conditioned > elevation)
        {
            ++result.conditioned_cell_count;
            result.maximum_fill_m = std::max(result.maximum_fill_m, conditioned - elevation);
        }
        if (conditioned < elevation)
        {
            ++result.breached_cell_count;
            const float cut = elevation - conditioned;
            result.maximum_breach_cut_m = std::max(result.maximum_breach_cut_m, cut);
            result.breach_excavation_m3 += double(cut) * row_area;
        }
    }

    routeD8(grid, result.conditioned_elevations_m, options.reject_interior_nodata,
            checkCancellation, result.directions);

    result.upstream_cell_count.assign(std::size_t(count), 0);
    result.upstream_area_m2.assign(std::size_t(count), 0.0);
    std::vector<std::uint8_t> inbound_count(std::size_t(count), 0);
    std::uint64_t valid_count = 0;
    for (std::uint64_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        if (!validCell(grid, index))
            continue;
        ++valid_count;
        result.upstream_cell_count[std::size_t(index)] = 1;
        result.upstream_area_m2[std::size_t(index)] = row_areas[std::size_t(index / grid.columns)];
        const std::int64_t next = result.downstreamCell(index);
        if (next >= 0)
            ++inbound_count[std::size_t(next)];
    }
    // From every source walk down until a confluence still waits for another
    // tributary. This visits each cell once and needs no queue of cells.
    constexpr std::uint8_t accumulated = 255;
    std::uint64_t processed_count = 0;
    for (std::uint64_t source_cell = 0; source_cell < count; ++source_cell)
    {
        if ((source_cell & 4095U) == 0) checkCancellation();
        if (inbound_count[std::size_t(source_cell)] != 0 || !validCell(grid, source_cell))
            continue;
        std::uint64_t index = source_cell;
        while (true)
        {
            if ((++processed_count & 0xFFFFFU) == 0) checkCancellation();
            inbound_count[std::size_t(index)] = accumulated;
            const std::int64_t next = result.downstreamCell(index);
            if (next < 0)
                break;
            result.upstream_cell_count[std::size_t(next)] +=
                result.upstream_cell_count[std::size_t(index)];
            result.upstream_area_m2[std::size_t(next)] +=
                result.upstream_area_m2[std::size_t(index)];
            if (--inbound_count[std::size_t(next)] != 0)
                break;
            index = std::uint64_t(next);
        }
    }
    if (processed_count != valid_count)
        throw std::runtime_error("Flow graph has a cycle (unexpected terrain-conditioning error)");
    return result;
}

AnalysisResult analyze(const ElevationGrid &grid, const AnalysisOptions &options,
                       const std::atomic<bool> *cancel_requested)
{
    CompactAnalysis compact = analyzeCompact(grid, options, cancel_requested);
    AnalysisResult result;
    static_cast<AnalysisStatistics &>(result) = compact;
    const std::size_t count = compact.source.elevations_m.size();
    result.potential_fill_depth_m.resize(count);
    result.breach_cut_depth_m.resize(count);
    result.downstream.resize(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        result.potential_fill_depth_m[index] = compact.potentialFillDepth(index);
        result.breach_cut_depth_m[index] = compact.breachCutDepth(index);
        result.downstream[index] = compact.downstreamCell(index);
    }
    result.upstream_cell_count.assign(compact.upstream_cell_count.begin(),
                                      compact.upstream_cell_count.end());
    result.upstream_area_m2 = std::move(compact.upstream_area_m2);
    result.conditioned_elevations_m = std::move(compact.conditioned_elevations_m);
    result.source = std::move(compact.source);
    return result;
}

std::vector<std::uint8_t> dryD8Directions(const ElevationGrid &grid,
                                          bool reject_interior_nodata,
                                          const std::atomic<bool> *cancel_requested)
{
    const std::function<void()> checkCancellation = cancellationCheck(cancel_requested);
    checkCancellation();
    validateGrid(grid);
    if (reject_interior_nodata)
        rejectInteriorNoData(grid, checkCancellation);
    std::vector<std::uint8_t> directions;
    routeD8(grid, grid.elevations_m, reject_interior_nodata, checkCancellation, directions);
    return directions;
}

std::vector<std::int64_t> dryD8Downstream(const ElevationGrid &grid,
                                          bool reject_interior_nodata,
                                          const std::atomic<bool> *cancel_requested)
{
    const std::vector<std::uint8_t> directions =
        dryD8Directions(grid, reject_interior_nodata, cancel_requested);
    std::vector<std::int64_t> downstream(directions.size());
    for (std::size_t index = 0; index < directions.size(); ++index)
        downstream[index] = downstreamCell(grid.columns, index, directions[index]);
    return downstream;
}

std::vector<std::uint8_t> delineateCatchmentWithReader(
    std::uint32_t columns, std::uint32_t rows, std::uint64_t outlet_index,
    bool outlet_valid, const std::function<std::int64_t(std::uint64_t)> &downstream_at,
    const std::atomic<bool> *cancel_requested)
{
    const std::uint64_t count = std::uint64_t(columns) * rows;
    if (columns < 2 || rows < 2 || outlet_index >= count || !outlet_valid ||
        !downstream_at)
        throw std::invalid_argument("Catchment outlet lies outside the valid DEM");
    if (cancel_requested && cancel_requested->load())
        throw std::runtime_error("Catchment task canceled");
    std::vector<std::uint8_t> mask(std::size_t(count), 0);
    std::queue<std::uint64_t> frontier;
    mask[std::size_t(outlet_index)] = 1;
    frontier.push(outlet_index);
    std::uint64_t processed = 0;
    while (!frontier.empty())
    {
        if ((++processed & 8191u) == 0 && cancel_requested && cancel_requested->load())
            throw std::runtime_error("Catchment task canceled");
        const std::uint64_t current = frontier.front();
        frontier.pop();
        const std::int64_t x = std::int64_t(current % columns);
        const std::int64_t y = std::int64_t(current / columns);
        for (int direction = 0; direction < 8; ++direction)
        {
            const std::int64_t ax = x + NeighborDx[direction];
            const std::int64_t ay = y + NeighborDy[direction];
            if (ax < 0 || ay < 0 || ax >= columns || ay >= rows) continue;
            const std::uint64_t adjacent = std::uint64_t(ay) * columns + std::uint64_t(ax);
            if (mask[std::size_t(adjacent)] ||
                downstream_at(adjacent) != std::int64_t(current)) continue;
            mask[std::size_t(adjacent)] = 1;
            frontier.push(adjacent);
        }
    }
    return mask;
}

std::vector<std::uint8_t> delineateCatchment(const AnalysisResult &result,
                                             std::uint64_t outlet_index,
                                             const std::atomic<bool> *cancel_requested)
{
    const std::uint64_t count = std::uint64_t(result.source.columns) * result.source.rows;
    if (result.downstream.size() != count || result.upstream_cell_count.size() != count)
        throw std::invalid_argument("Catchment flow graph dimensions mismatch");
    return delineateCatchmentWithReader(result.source.columns, result.source.rows,
        outlet_index, outlet_index < count &&
            result.upstream_cell_count[std::size_t(outlet_index)] != 0,
        [&result](std::uint64_t index) { return result.downstream[std::size_t(index)]; },
        cancel_requested);
}

void cellCoordinate(const ElevationGrid &grid, std::uint64_t index,
                    double *x, double *y)
{
    if (index >= std::uint64_t(grid.columns) * grid.rows ||
        x == nullptr || y == nullptr)
        throw std::invalid_argument("Invalid cell index or coordinate output pointer");
    const MapCoordinate point = pixelCentre(grid.geometry,
        std::uint32_t(index % grid.columns), std::uint32_t(index / grid.columns));
    *x = point.x;
    *y = point.y;
}

} // namespace Aowis::Hydrology

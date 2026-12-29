#include <aowis/hydrology/redistribution.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Aowis::Hydrology
{
namespace
{
constexpr int Dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
constexpr int Dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

void checkCancellation(const std::atomic<bool> *cancel)
{
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
        throw std::runtime_error("Runoff redistribution cancelled");
}

constexpr std::uint32_t NoOwner = 0xFFFFFFFFU;

// Neumaier summation: the rounding error does not grow with the number of
// cells, which the mass balance check of a large grid depends on.
class PreciseSum
{
public:
    void add(double value)
    {
        const double next = this->sum + value;
        this->lost += std::abs(this->sum) >= std::abs(value) ? (this->sum - next) + value
                                                             : (value - next) + this->sum;
        this->sum = next;
    }
    double value() const { return this->sum + this->lost; }

private:
    double sum = 0.0;
    double lost = 0.0;
};

bool boundaryCell(const ElevationGrid &grid, std::uint64_t cell)
{
    const std::uint64_t x = cell % grid.columns;
    const std::uint64_t y = cell / grid.columns;
    return x == 0 || y == 0 || x + 1 == grid.columns || y + 1 == grid.rows;
}

double unusedCapacity(const DepressionBasin &basin, const BasinRedistributionState &state)
{
    return std::max(0.0, basin.capacity_at_spill_m3 - state.stored_in_subtree_m3);
}

// Hands water that a merge node has accepted on to its children: they are
// filled before water stands above the saddle between them. Sibling allocation
// is deterministic, NOT a simulation of velocities through individual spillways.
class SubtreeFilling
{
public:
    SubtreeFilling(const DepressionHierarchy &hierarchy, CellVector<BasinRedistributionState> &states,
                   CellVector<double> &accepted, SiblingAllocationOrder order, bool weighted)
        : hierarchy(hierarchy), states(states), accepted(accepted), order(order), weighted(weighted)
    {
    }

    // Water arrives at a basin, which takes what still fits.
    double add(std::uint64_t index, double water)
    {
        if (water <= 0.0)
            return 0.0;
        BasinRedistributionState &state = this->states[std::size_t(index)];
        const double taken = std::min(water,
            unusedCapacity(this->hierarchy.basins[std::size_t(index)], state));
        state.stored_in_subtree_m3 += taken;
        this->accepted[std::size_t(index)] += taken;
        // Reached by water; whether it is full follows once all has arrived.
        state.at_spill = true;
        return taken;
    }

    // Once nothing more arrives at the basin.
    void finish(std::uint64_t index)
    {
        const DepressionBasin &basin = this->hierarchy.basins[std::size_t(index)];
        BasinRedistributionState &state = this->states[std::size_t(index)];
        state.at_spill = state.at_spill && basin.capacity_at_spill_m3 - state.stored_in_subtree_m3 <=
            1e-10 * std::max(1.0, basin.capacity_at_spill_m3);
        const double water = this->accepted[std::size_t(index)];
        if (basin.child_indices.empty() || water <= 0.0)
            return;
        if (this->weighted)
            fillWeighted(basin, water);
        else
            fillInOrder(basin, water);
    }

private:
    void fillInOrder(const DepressionBasin &basin, double water)
    {
        const std::size_t count = basin.child_indices.size();
        for (std::size_t ordinal = 0; ordinal < count && water > 0.0; ++ordinal)
        {
            const std::size_t position = this->order == SiblingAllocationOrder::BasinIndexDescending
                ? count - ordinal - 1 : ordinal;
            water = std::max(0.0, water - add(basin.child_indices[position], water));
        }
    }

    void fillWeighted(const DepressionBasin &basin, double water)
    {
        // By stable basin index, not the hierarchy's child order.
        this->children.assign(basin.child_indices.begin(), basin.child_indices.end());
        std::sort(this->children.begin(), this->children.end());
        double remaining_deficit = 0.0;
        for (const std::uint64_t child : this->children)
            remaining_deficit += deficit(child);
        if (!std::isfinite(remaining_deficit))
            throw std::invalid_argument("Nonfinite sibling storage capacity");
        // Progressive normalized shares avoid a large final correction and
        // assign the exact remaining budget to the final eligible child,
        // within its physical deficit.
        double remaining_budget = std::min(water, remaining_deficit);
        for (const std::uint64_t child : this->children)
        {
            const double child_deficit = deficit(child);
            if (child_deficit <= 0.0)
                continue;
            const double quota = child_deficit >= remaining_deficit
                ? remaining_budget : remaining_budget * (child_deficit / remaining_deficit);
            remaining_budget = std::max(0.0, remaining_budget - add(child, quota));
            remaining_deficit = std::max(0.0, remaining_deficit - child_deficit);
        }
    }

    double deficit(std::uint64_t index) const
    {
        return unusedCapacity(this->hierarchy.basins[std::size_t(index)], this->states[std::size_t(index)]);
    }

    const DepressionHierarchy &hierarchy;
    CellVector<BasinRedistributionState> &states;
    CellVector<double> &accepted;
    SiblingAllocationOrder order;
    bool weighted;
    std::vector<std::uint64_t> children;
};
}

namespace
{
RunoffRedistribution redistributeWithAllocation(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    CellVector<double> moving, SiblingAllocationOrder order,
    bool weighted, const std::atomic<bool> *cancel_requested)
{
    if (order != SiblingAllocationOrder::BasinIndexAscending &&
        order != SiblingAllocationOrder::BasinIndexDescending)
        throw std::invalid_argument("Invalid sibling allocation order");
    checkCancellation(cancel_requested);
    const std::uint64_t cells = std::uint64_t(original_dem.columns) * original_dem.rows;
    if (original_dem.columns < 2 || original_dem.rows < 2 ||
        cells != original_dem.elevations_m.size() ||
        cells != moving.size() ||
        hierarchy.columns != original_dem.columns ||
        hierarchy.rows != original_dem.rows || hierarchy.valid_cells != cells ||
        hierarchy.basins.size() >= NoOwner)
        throw std::invalid_argument("Runoff, elevation and depression grids do not match");
    for (std::uint64_t cell = 0; cell < cells; ++cell)
    {
        if ((cell & 4095U) == 0) checkCancellation(cancel_requested);
        if (!std::isfinite(original_dem.elevations_m[std::size_t(cell)]) ||
            !std::isfinite(moving[std::size_t(cell)]) ||
            moving[std::size_t(cell)] < 0.0)
            throw std::invalid_argument("Invalid elevation coverage or runoff volume");
    }
    const std::size_t basin_count = hierarchy.basins.size();
    const CellStoragePointer storage = moving.storage();
    CellVector<std::uint8_t> seen(storage);
    seen.resize(basin_count);
    for (std::size_t i = 0; i < basin_count; ++i)
    {
        const DepressionBasin &basin = hierarchy.basins[i];
        if (basin.index != i || basin.minimum_cell >= cells ||
            !std::isfinite(basin.capacity_at_spill_m3) ||
            basin.capacity_at_spill_m3 < 0.0 ||
            !std::isfinite(basin.spill_elevation_m) ||
            (basin.parent_index >= 0 && std::uint64_t(basin.parent_index) <= i) ||
            (basin.parent_index < 0 && !basin.spills_to_domain_boundary))
            throw std::invalid_argument("Invalid or unresolved depression hierarchy");
        if (basin.spill_cell >= cells ||
            double(original_dem.elevations_m[std::size_t(basin.minimum_cell)]) !=
                basin.minimum_elevation_m ||
            double(original_dem.elevations_m[std::size_t(basin.spill_cell)]) !=
                basin.spill_elevation_m)
            throw std::invalid_argument("Depression hierarchy does not match the source DEM");
        if (basin.parent_index >= 0 &&
            std::uint64_t(basin.parent_index) >= basin_count)
            throw std::invalid_argument("Depression parent index is outside the hierarchy");
        for (const std::uint64_t child : basin.child_indices)
        {
            if (child >= i || ++seen[std::size_t(child)] != 1 ||
                hierarchy.basins[std::size_t(child)].parent_index != std::int64_t(i))
                throw std::invalid_argument("Invalid depression child relationship");
        }
    }
    for (std::size_t i = 0; i < basin_count; ++i)
        if ((hierarchy.basins[i].parent_index >= 0 && seen[i] != 1) ||
            (hierarchy.basins[i].parent_index < 0 && seen[i] != 0))
            throw std::invalid_argument("Invalid depression hierarchy linkage");

    // Identify the connected minimum plateau for every leaf. Flat routing
    // chooses a deterministic sink which need not equal the hierarchy's
    // minimum_cell, so match the entire equal-elevation plateau.
    CellVector<std::uint32_t> minimum_owner(storage);
    minimum_owner.assign(std::size_t(cells), NoOwner);
    std::queue<std::uint64_t> frontier;
    for (std::size_t i = 0; i < basin_count; ++i)
    {
        if ((i & 4095U) == 0) checkCancellation(cancel_requested);
        const DepressionBasin &basin = hierarchy.basins[i];
        if (!basin.child_indices.empty()) continue;
        const std::uint64_t minimum = basin.minimum_cell;
        if (minimum_owner[std::size_t(minimum)] != NoOwner)
            throw std::invalid_argument("Overlapping basin minimum plateaus");
        minimum_owner[std::size_t(minimum)] = std::uint32_t(i);
        frontier.push(minimum);
        while (!frontier.empty())
        {
            const std::uint64_t current = frontier.front();
            frontier.pop();
            const std::int64_t x = std::int64_t(current % original_dem.columns);
            const std::int64_t y = std::int64_t(current / original_dem.columns);
            for (int direction = 0; direction < 8; ++direction)
            {
                const std::int64_t nx = x + Dx[direction];
                const std::int64_t ny = y + Dy[direction];
                if (nx < 0 || ny < 0 || nx >= original_dem.columns || ny >= original_dem.rows)
                    continue;
                const std::uint64_t next = std::uint64_t(ny) * original_dem.columns + std::uint64_t(nx);
                if (minimum_owner[std::size_t(next)] != NoOwner ||
                    original_dem.elevations_m[std::size_t(next)] !=
                        original_dem.elevations_m[std::size_t(minimum)]) continue;
                minimum_owner[std::size_t(next)] = std::uint32_t(i);
                frontier.push(next);
            }
        }
    }

    // Only the dry D8 links are needed; avoid analyze()'s priority flood and
    // its additional per-cell rasters.
    const CellVector<std::uint8_t> dry_directions =
        dryD8Directions(original_dem, true, cancel_requested, storage);
    const auto downstream = [&](std::uint64_t cell)
    {
        return downstreamCell(original_dem.columns, cell, dry_directions[std::size_t(cell)]);
    };
    CellVector<std::uint8_t> incoming(storage);
    incoming.resize(std::size_t(cells));
    RunoffRedistribution result;
    result.basins = CellVector<BasinRedistributionState>(storage);
    result.basins.resize(basin_count);
    for (std::size_t i = 0; i < basin_count; ++i)
        result.basins[i].basin_index = std::uint64_t(i);
    PreciseSum generated;
    for (std::uint64_t cell = 0; cell < cells; ++cell)
    {
        if ((cell & 4095U) == 0) checkCancellation(cancel_requested);
        generated.add(moving[std::size_t(cell)]);
        const std::int64_t next = downstream(cell);
        if (next >= 0) ++incoming[std::size_t(next)];
    }
    result.generated_runoff_m3 = generated.value();
    // From every source follow the water until a confluence still waits for
    // another tributary; each cell is visited once.
    constexpr std::uint8_t routed = 255;
    PreciseSum direct_outflow;
    std::uint64_t visited = 0;
    for (std::uint64_t source = 0; source < cells; ++source)
    {
        if ((source & 4095U) == 0) checkCancellation(cancel_requested);
        if (incoming[std::size_t(source)] != 0) continue;
        std::uint64_t cell = source;
        while (true)
        {
            if ((++visited & 0xFFFFFU) == 0) checkCancellation(cancel_requested);
            incoming[std::size_t(cell)] = routed;
            const double water = moving[std::size_t(cell)];
            const std::int64_t next = downstream(cell);
            if (next >= 0)
            {
                moving[std::size_t(next)] += water;
                if (--incoming[std::size_t(next)] != 0) break;
                cell = std::uint64_t(next);
                continue;
            }
            if (boundaryCell(original_dem, cell))
                direct_outflow.add(water);
            else
            {
                const std::uint32_t owner = minimum_owner[std::size_t(cell)];
                if (owner == NoOwner)
                    throw std::runtime_error("Internal D8 sink is not a depression minimum");
                result.basins[std::size_t(owner)].direct_inflow_m3 += water;
            }
            break;
        }
    }
    result.direct_boundary_outflow_m3 = direct_outflow.value();
    if (visited != cells)
        throw std::runtime_error("Dry D8 flow graph contains a cycle");

    // Basin indices are topological (children precede parents). A child
    // retains its capacity and passes excess to the next merge node, which
    // may fill sibling deficits before rising above the saddle itself. How much
    // a node takes does not depend on where in its subtree the water goes, and
    // only its ancestors add more later. So all of it is handed down at once,
    // in a second pass, instead of walking down again for every addition.
    PreciseSum stored;
    PreciseSum basin_outflow;
    CellVector<double> accepted(storage);
    accepted.resize(basin_count);
    SubtreeFilling filling(hierarchy, result.basins, accepted, order, weighted);
    for (std::size_t i = 0; i < basin_count; ++i)
    {
        if ((i & 4095U) == 0) checkCancellation(cancel_requested);
        const DepressionBasin &basin = hierarchy.basins[i];
        BasinRedistributionState &state = result.basins[i];
        double available = state.direct_inflow_m3;
        // The parent already includes water held in its descendants.
        for (const std::uint64_t child : basin.child_indices)
        {
            available += result.basins[std::size_t(child)].overflow_m3;
            state.stored_in_subtree_m3 += result.basins[std::size_t(child)].stored_in_subtree_m3;
        }
        state.overflow_m3 = std::max(0.0, available - filling.add(i, available));
        if (basin.parent_index < 0)
        {
            stored.add(state.stored_in_subtree_m3);
            basin_outflow.add(state.overflow_m3);
        }
    }
    for (std::size_t i = basin_count; i-- > 0;)
    {
        if ((i & 4095U) == 0) checkCancellation(cancel_requested);
        filling.finish(i);
    }
    result.basin_storage_m3 = stored.value();
    result.basin_boundary_outflow_m3 = basin_outflow.value();
    result.total_boundary_outflow_m3 = result.direct_boundary_outflow_m3 +
        result.basin_boundary_outflow_m3;
    result.mass_balance_error_m3 = result.generated_runoff_m3 -
        result.basin_storage_m3 - result.total_boundary_outflow_m3;
    const double magnitude = std::max(1.0, result.generated_runoff_m3);
    if (!std::isfinite(result.mass_balance_error_m3) ||
        std::abs(result.mass_balance_error_m3) > 1e-8 * magnitude)
        throw std::runtime_error("Runoff redistribution mass balance failure");
    return result;
}
} // namespace

RunoffRedistribution redistributeRunoffWithSiblingOrder(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const CellVector<double> &runoff_volume_m3, SiblingAllocationOrder order,
    const std::atomic<bool> *cancel_requested)
{
    return redistributeWithAllocation(original_dem, hierarchy, runoff_volume_m3,
        order, false, cancel_requested);
}

RunoffRedistribution redistributeRunoffWithSiblingPolicy(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const CellVector<double> &runoff_volume_m3, SiblingAllocationPolicy policy,
    const std::atomic<bool> *cancel_requested)
{
    if (policy != SiblingAllocationPolicy::IndexAscending &&
        policy != SiblingAllocationPolicy::RemainingCapacityWeighted)
        throw std::invalid_argument("Invalid sibling allocation policy");
    return redistributeWithAllocation(original_dem, hierarchy, runoff_volume_m3,
        SiblingAllocationOrder::BasinIndexAscending,
        policy == SiblingAllocationPolicy::RemainingCapacityWeighted,
        cancel_requested);
}

RunoffRedistribution redistributeRunoff(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const CellVector<double> &runoff_volume_m3,
    const std::atomic<bool> *cancel_requested)
{
    return redistributeRunoffWithSiblingOrder(original_dem, hierarchy, runoff_volume_m3,
        SiblingAllocationOrder::BasinIndexAscending, cancel_requested);
}

RunoffRedistribution redistributeRunoff(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    CellVector<double> &&runoff_volume_m3, const std::atomic<bool> *cancel_requested)
{
    return redistributeWithAllocation(original_dem, hierarchy, std::move(runoff_volume_m3),
        SiblingAllocationOrder::BasinIndexAscending, false, cancel_requested);
}

SiblingAllocationSensitivity assessSiblingAllocationSensitivity(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const CellVector<double> &runoff_volume_m3,
    const std::atomic<bool> *cancel_requested)
{
    const RunoffRedistribution ascending = redistributeRunoffWithSiblingOrder(
        original_dem, hierarchy, runoff_volume_m3,
        SiblingAllocationOrder::BasinIndexAscending, cancel_requested);
    checkCancellation(cancel_requested);
    const RunoffRedistribution descending = redistributeRunoffWithSiblingOrder(
        original_dem, hierarchy, runoff_volume_m3,
        SiblingAllocationOrder::BasinIndexDescending, cancel_requested);
    // Child visitation order may alter only the allocation within a root,
    // never generated volume, root storage, or out-of-domain runoff.
    const double scale = std::max(1.0, ascending.generated_runoff_m3);
    if (std::abs(ascending.generated_runoff_m3 - descending.generated_runoff_m3) > 1e-8 * scale ||
        std::abs(ascending.basin_storage_m3 - descending.basin_storage_m3) > 1e-8 * scale ||
        std::abs(ascending.total_boundary_outflow_m3 - descending.total_boundary_outflow_m3) >
            1e-8 * scale)
        throw std::runtime_error("Sibling-order change altered global water balance");

    SiblingAllocationSensitivity sensitivity;
    sensitivity.generated_runoff_m3 = ascending.generated_runoff_m3;
    sensitivity.retained_storage_m3 = ascending.basin_storage_m3;
    sensitivity.boundary_outflow_m3 = ascending.total_boundary_outflow_m3;
    for (std::size_t index = 0; index < hierarchy.basins.size(); ++index)
    {
        if ((index & 4095U) == 0) checkCancellation(cancel_requested);
        if (!hierarchy.basins[index].child_indices.empty()) continue;
        const double first = ascending.basins[index].stored_in_subtree_m3;
        const double second = descending.basins[index].stored_in_subtree_m3;
        const double difference = std::abs(first - second);
        // A leaf's own volume is the relevant numerical scale. Global storm
        // volume can dwarf a locally important, but small, ponding difference.
        if (difference <= 1e-9 * std::max({1.0, std::abs(first), std::abs(second)}))
            continue;
        sensitivity.differing_leaf_basins.push_back({std::uint64_t(index), first, second});
        sensitivity.maximum_leaf_difference_m3 = std::max(
            sensitivity.maximum_leaf_difference_m3, difference);
    }
    sensitivity.allocation_sensitive = !sensitivity.differing_leaf_basins.empty();
    return sensitivity;
}

} // namespace Aowis::Hydrology

#include <aowis/hydrology/redistribution.h>

#include <algorithm>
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

// Put incremental water into a subtree. Iterative traversal avoids call-stack
// exhaustion for deeply nested terrain; children are filled before their
// parent accumulates the volume above the saddle. Sibling allocation is
// deterministic, NOT a simulation of velocities through individual spillways.
double addToSubtree(std::uint64_t index, double water,
                    const DepressionHierarchy &hierarchy,
                    std::vector<BasinRedistributionState> &states,
                    std::uint64_t *visit_budget,
                    SiblingAllocationOrder order, bool weighted)
{
    if (water <= 0.0) return 0.0;
    struct Frame
    {
        std::uint64_t basin;
        double accepted;
        double remaining_for_children;
        std::size_t next_child = 0;
        // Only populated for the optional symmetric allocation. Both arrays
        // are sorted by stable basin index, not the hierarchy's child order.
        std::vector<std::uint64_t> weighted_children;
        std::vector<double> weighted_quotas;
    };
    const std::size_t count = hierarchy.basins.size();
    std::vector<Frame> stack;
    const std::function<void(std::uint64_t, double)> push =
        [&](std::uint64_t basin_index, double available)
    {
        if (*visit_budget == 0 || basin_index >= count)
            throw std::runtime_error("Invalid or cyclic depression hierarchy");
        --*visit_budget;
        const DepressionBasin &basin = hierarchy.basins[std::size_t(basin_index)];
        const double cap = basin.capacity_at_spill_m3;
        if (!std::isfinite(cap) || cap < 0.0)
            throw std::invalid_argument("Runoff reached a basin without finite spill capacity");
        const double remaining = std::max(0.0,
            cap - states[std::size_t(basin_index)].stored_in_subtree_m3);
        const double accepted = std::min(available, remaining);
        Frame frame{basin_index, accepted, accepted, 0, {}, {}};
        if (weighted && !basin.child_indices.empty() && accepted > 0.0)
        {
            frame.weighted_children = basin.child_indices;
            std::sort(frame.weighted_children.begin(), frame.weighted_children.end());
            std::vector<double> deficits;
            deficits.reserve(frame.weighted_children.size());
            double total_deficit = 0.0;
            for (const std::uint64_t child_index : frame.weighted_children)
            {
                if (child_index >= count)
                    throw std::invalid_argument("Invalid depression child index");
                const double child_cap = hierarchy.basins[std::size_t(child_index)].capacity_at_spill_m3;
                const double child_stored = states[std::size_t(child_index)].stored_in_subtree_m3;
                if (!std::isfinite(child_cap) || !std::isfinite(child_stored) ||
                    child_cap < 0.0 || child_stored < 0.0 || child_stored > child_cap +
                        1e-8 * std::max(1.0, child_cap))
                    throw std::invalid_argument("Invalid child storage capacity");
                const double deficit = std::max(0.0, child_cap - child_stored);
                deficits.push_back(deficit);
                total_deficit += deficit;
            }
            if (!std::isfinite(total_deficit))
                throw std::invalid_argument("Nonfinite sibling storage capacity");
            const double distributable = std::min(accepted, total_deficit);
            frame.weighted_quotas.resize(deficits.size(), 0.0);
            if (total_deficit > 0.0 && distributable > 0.0)
            {
                // Progressive normalized shares avoid a large final
                // correction and assign the exact remaining budget to the
                // final eligible child, within its physical deficit.
                double remaining_budget = distributable;
                double remaining_deficit = total_deficit;
                for (std::size_t i = 0; i < deficits.size(); ++i)
                {
                    const double deficit = deficits[i];
                    if (deficit <= 0.0) continue;
                    const double quota = deficit >= remaining_deficit ?
                        remaining_budget :
                        remaining_budget * (deficit / remaining_deficit);
                    frame.weighted_quotas[i] = std::min(deficit,
                        std::max(0.0, quota));
                    remaining_budget = std::max(0.0,
                        remaining_budget - frame.weighted_quotas[i]);
                    remaining_deficit = std::max(0.0,
                        remaining_deficit - deficit);
                }
            }
        }
        stack.push_back(std::move(frame));
    };
    push(index, water);
    double finished = 0.0;
    while (!stack.empty())
    {
        Frame &top = stack.back();
        const DepressionBasin &basin = hierarchy.basins[std::size_t(top.basin)];
        if (weighted && top.next_child < top.weighted_children.size())
        {
            const std::size_t position = top.next_child++;
            const double quota = top.weighted_quotas[position];
            if (quota > 0.0)
                push(top.weighted_children[position], quota);
            continue;
        }
        if (!weighted && top.remaining_for_children > 0.0 &&
            top.next_child < basin.child_indices.size())
        {
            const std::size_t ordinal = top.next_child++;
            const std::size_t position = order == SiblingAllocationOrder::BasinIndexDescending ?
                basin.child_indices.size() - ordinal - 1 : ordinal;
            const std::uint64_t child = basin.child_indices[position];
            push(child, top.remaining_for_children);
            continue;
        }
        BasinRedistributionState &state = states[std::size_t(top.basin)];
        state.stored_in_subtree_m3 += top.accepted;
        const double cap = basin.capacity_at_spill_m3;
        state.at_spill = cap - state.stored_in_subtree_m3 <=
            1e-10 * std::max(1.0, cap);
        finished = top.accepted;
        stack.pop_back();
        if (!stack.empty())
            stack.back().remaining_for_children = std::max(
                0.0, stack.back().remaining_for_children - finished);
    }
    return finished;
}
}

namespace
{
RunoffRedistribution redistributeWithAllocation(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    std::vector<double> moving, SiblingAllocationOrder order,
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
    std::vector<std::uint8_t> seen(basin_count, 0);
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
    std::vector<std::uint32_t> minimum_owner(std::size_t(cells), NoOwner);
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
    const std::vector<std::uint8_t> dry_directions =
        dryD8Directions(original_dem, true, cancel_requested);
    const auto downstream = [&](std::uint64_t cell)
    {
        return downstreamCell(original_dem.columns, cell, dry_directions[std::size_t(cell)]);
    };
    std::vector<std::uint8_t> incoming(std::size_t(cells), 0);
    RunoffRedistribution result;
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
    // may fill sibling deficits before rising above the saddle itself.
    PreciseSum storage;
    PreciseSum basin_outflow;
    for (std::size_t i = 0; i < basin_count; ++i)
    {
        if ((i & 4095U) == 0) checkCancellation(cancel_requested);
        const DepressionBasin &basin = hierarchy.basins[i];
        BasinRedistributionState &state = result.basins[i];
        double available = state.direct_inflow_m3;
        for (const std::uint64_t child : basin.child_indices)
            available += result.basins[std::size_t(child)].overflow_m3;
        // The parent already includes water held in its descendants.
        for (const std::uint64_t child : basin.child_indices)
            state.stored_in_subtree_m3 += result.basins[std::size_t(child)].stored_in_subtree_m3;
        std::uint64_t budget = basin_count + 1;
        const double added = addToSubtree(std::uint64_t(i), available, hierarchy,
                                          result.basins, &budget, order, weighted);
        state.overflow_m3 = std::max(0.0, available - added);
        if (basin.parent_index < 0)
        {
            storage.add(state.stored_in_subtree_m3);
            basin_outflow.add(state.overflow_m3);
        }
    }
    result.basin_storage_m3 = storage.value();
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
    const std::vector<double> &runoff_volume_m3, SiblingAllocationOrder order,
    const std::atomic<bool> *cancel_requested)
{
    return redistributeWithAllocation(original_dem, hierarchy, runoff_volume_m3,
        order, false, cancel_requested);
}

RunoffRedistribution redistributeRunoffWithSiblingPolicy(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const std::vector<double> &runoff_volume_m3, SiblingAllocationPolicy policy,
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
    const std::vector<double> &runoff_volume_m3,
    const std::atomic<bool> *cancel_requested)
{
    return redistributeRunoffWithSiblingOrder(original_dem, hierarchy, runoff_volume_m3,
        SiblingAllocationOrder::BasinIndexAscending, cancel_requested);
}

RunoffRedistribution redistributeRunoff(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    std::vector<double> &&runoff_volume_m3, const std::atomic<bool> *cancel_requested)
{
    return redistributeWithAllocation(original_dem, hierarchy, std::move(runoff_volume_m3),
        SiblingAllocationOrder::BasinIndexAscending, false, cancel_requested);
}

SiblingAllocationSensitivity assessSiblingAllocationSensitivity(
    const ElevationGrid &original_dem, const DepressionHierarchy &hierarchy,
    const std::vector<double> &runoff_volume_m3,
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

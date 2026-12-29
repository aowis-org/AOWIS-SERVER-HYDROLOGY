#include "priority_flood.h"

#include "parallel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <utility>

// Priority-Flood with a plain queue for cells inside depressions (Barnes et
// al. 2014), and its parallel form (Barnes 2016): every band of rows is flooded
// on its own as if water could leave through all of its edges. Each cell then
// knows its level and its exit. The lowest passes between the exits give the
// level at which water really gets from each exit to the edge of the grid, and
// a cell stands at the higher one of the two levels.
//
// The level of a cell is a property of the terrain, not of the order in which
// cells are visited. That is why bands do not change the result.
namespace Aowis::Hydrology::Internal
{
namespace
{
constexpr int Dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
constexpr int Dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};
constexpr std::uint32_t Outside = 0;            // the exit through the edge of the grid
constexpr std::uint32_t Unvisited = 0xFFFFFFFFU;

// A cell, numbered within its band, or an exit.
struct FloodCell
{
    float level;
    std::uint32_t index;
};

struct Higher
{
    bool operator()(const FloodCell &left, const FloodCell &right) const
    {
        return left.level != right.level ? left.level > right.level : left.index > right.index;
    }
};

// Water gets from one exit to the other at this level.
struct Pass
{
    std::uint32_t first;
    std::uint32_t second;
    float level;
};

struct Terrain
{
    const CellVector<float> &elevations;
    std::uint32_t columns;
    std::uint32_t rows;
    bool allow_holes;

    bool atEdge(std::uint64_t index) const
    {
        const std::uint32_t x = std::uint32_t(index % this->columns);
        const std::uint32_t y = std::uint32_t(index / this->columns);
        if (x == 0 || y == 0 || x + 1 == this->columns || y + 1 == this->rows) return true;
        if (!this->allow_holes) return false;
        for (int direction = 0; direction < 8; ++direction)
            if (!std::isfinite(this->elevations[std::size_t(
                    std::int64_t(index) + std::int64_t(Dy[direction]) * this->columns + Dx[direction])]))
                return true;
        return false;
    }
};

class ExitGroups
{
public:
    explicit ExitGroups(std::uint32_t count) : parents(count)
    {
        std::iota(this->parents.begin(), this->parents.end(), 0U);
    }

    std::uint32_t find(std::uint32_t exit)
    {
        while (this->parents[exit] != exit)
            exit = this->parents[exit] = this->parents[this->parents[exit]];
        return exit;
    }

    // Whether the two were not connected before.
    bool unite(std::uint32_t first, std::uint32_t second)
    {
        first = find(first);
        second = find(second);
        if (first == second) return false;
        this->parents[std::max(first, second)] = std::min(first, second);
        return true;
    }

private:
    std::vector<std::uint32_t> parents;
};

// Exits of a band: the outside, then the cells of its first row if there is a
// band above, then those of its last row if there is one below.
struct Band
{
    std::uint32_t first_row = 0;
    std::uint32_t end_row = 0;
    std::uint32_t first_exit = 0; // number of its first own exit in the whole grid
    std::uint32_t exits = 0;      // without the outside
    CellVector<Pass> passes;     // exits numbered over the whole grid

    std::uint32_t wholeGrid(std::uint32_t exit) const
    {
        return exit == Outside ? Outside : this->first_exit + exit - 1;
    }
};

// Fills levels and exits (numbered within the band) of the rows of the band.
void floodBand(const Terrain &terrain, Band &band, CellVector<float> &all_levels,
               CellVector<std::uint32_t> &all_exits, const std::function<void()> &checkCancellation)
{
    const std::uint32_t columns = terrain.columns;
    const std::uint32_t rows = band.end_row - band.first_row;
    if (std::uint64_t(rows) * columns >= Unvisited) throw std::length_error("Band of rows too large");
    const std::uint32_t count = rows * columns;
    const std::uint64_t begin = std::uint64_t(band.first_row) * columns;
    const float *const elevations = terrain.elevations.data() + begin;
    float *const levels = all_levels.data() + begin;
    std::uint32_t *const exits = all_exits.data() + begin;
    const bool above = band.first_row > 0;
    const bool below = band.end_row < terrain.rows;
    std::priority_queue<FloodCell, std::vector<FloodCell>, Higher> frontier;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if ((index & 4095U) == 0) checkCancellation();
        const float elevation = elevations[index];
        levels[index] = elevation;
        exits[index] = Unvisited;
        if (!std::isfinite(elevation)) continue;
        if (terrain.atEdge(begin + index)) exits[index] = Outside;
        else if (above && index < columns) exits[index] = 1 + index;
        else if (below && count - index <= columns)
            exits[index] = 1 + (above ? columns : 0) + (columns - (count - index));
        else continue;
        frontier.push({elevation, index});
    }
    ExitGroups connected(band.exits + 1);
    std::queue<FloodCell> below_water;
    std::uint64_t steps = 0;
    while (!frontier.empty() || !below_water.empty())
    {
        if ((++steps & 4095U) == 0) checkCancellation();
        FloodCell cell{};
        if (!below_water.empty())
        {
            cell = below_water.front();
            below_water.pop();
        }
        else
        {
            cell = frontier.top();
            frontier.pop();
        }
        const std::uint32_t exit = exits[cell.index];
        const std::uint32_t x = cell.index % columns;
        const std::uint32_t y = cell.index / columns;
        for (int direction = 0; direction < 8; ++direction)
        {
            const std::int64_t other_x = std::int64_t(x) + Dx[direction];
            const std::int64_t other_y = std::int64_t(y) + Dy[direction];
            if (other_x < 0 || other_x >= columns || other_y < 0 || other_y >= rows)
                continue;
            const std::uint32_t other = std::uint32_t(other_y * columns + other_x);
            if (exits[other] == Unvisited)
            {
                const float elevation = elevations[other];
                if (!std::isfinite(elevation)) continue;
                exits[other] = exit;
                const float level = std::max(elevation, cell.level);
                levels[other] = level;
                if (level > cell.level) frontier.push({level, other});
                else below_water.push({level, other});
            }
            // Cells come in ascending order. So the first pass that connects two
            // groups of exits is the lowest one, and later ones do not matter.
            else if (exits[other] != exit && levels[other] <= cell.level &&
                     connected.unite(exit, exits[other]))
                band.passes.push_back({band.wholeGrid(exit), band.wholeGrid(exits[other]), cell.level});
        }
    }
}

// The level at which water gets from each exit to the outside.
CellVector<float> exitLevels(std::uint32_t count, const CellVector<Pass> &passes,
                              const std::function<void()> &checkCancellation)
{
    const CellStoragePointer storage = passes.storage();
    CellVector<std::uint64_t> starts(storage);
    starts.resize(std::size_t(count) + 1);
    for (const Pass &pass : passes)
    {
        ++starts[std::size_t(pass.first) + 1];
        ++starts[std::size_t(pass.second) + 1];
    }
    std::partial_sum(starts.begin(), starts.end(), starts.begin());
    CellVector<FloodCell> neighbours(storage); // index is the other exit
    neighbours.resize(passes.size() * 2);
    CellVector<std::uint64_t> next(storage);
    next.assign(starts.begin(), starts.end() - 1);
    for (const Pass &pass : passes)
    {
        neighbours[next[pass.first]++] = {pass.level, pass.second};
        neighbours[next[pass.second]++] = {pass.level, pass.first};
    }
    constexpr float unknown = std::numeric_limits<float>::infinity();
    CellVector<float> levels(storage);
    levels.assign(count, unknown);
    std::priority_queue<FloodCell, std::vector<FloodCell>, Higher> frontier;
    levels[Outside] = -unknown;
    frontier.push({-unknown, Outside});
    std::uint64_t steps = 0;
    while (!frontier.empty())
    {
        if ((++steps & 4095U) == 0) checkCancellation();
        const FloodCell exit = frontier.top();
        frontier.pop();
        if (exit.level > levels[exit.index]) continue;
        for (std::uint64_t at = starts[exit.index]; at < starts[std::size_t(exit.index) + 1]; ++at)
        {
            const FloodCell &other = neighbours[at];
            const float level = std::max(exit.level, other.level);
            if (!(level < levels[other.index])) continue;
            levels[other.index] = level;
            frontier.push({level, other.index});
        }
    }
    return levels;
}
} // namespace

CellVector<float> priorityFlood(const CellVector<float> &source,
                                 std::uint32_t columns, std::uint32_t rows,
                                 bool allow_holes, std::uint32_t band_count, std::uint32_t at_once,
                                 const CellStoragePointer &storage,
                                 const std::function<void()> &checkCancellation)
{
    const Terrain terrain{source, columns, rows, allow_holes};
    std::vector<Band> bands(band_count);
    if (2ULL * columns * band_count >= Unvisited) throw std::length_error("Too many bands of rows");
    std::uint32_t exit_count = 1;
    for (std::uint32_t index = 0; index < band_count; ++index)
    {
        Band &band = bands[index];
        band.first_row = bandStart(index, band_count, rows);
        band.end_row = bandStart(index + 1, band_count, rows);
        band.first_exit = exit_count;
        band.exits = columns * ((index > 0 ? 1U : 0U) + (index + 1 < band_count ? 1U : 0U));
        exit_count += band.exits;
        band.passes = CellVector<Pass>(storage);
    }
    CellVector<float> levels(storage);
    levels.resize(source.size());
    CellVector<std::uint32_t> exits(storage);
    exits.resize(source.size());
    inParallel(band_count, at_once, [&](std::uint32_t index)
    {
        floodBand(terrain, bands[index], levels, exits, checkCancellation);
    });
    if (band_count == 1) return levels;

    CellVector<Pass> passes(storage);
    for (Band &band : bands)
    {
        passes.insert(passes.end(), band.passes.begin(), band.passes.end());
        band.passes = CellVector<Pass>();
    }
    // Between the last row of a band and the first row of the next one.
    for (std::uint32_t index = 0; index + 1 < band_count; ++index)
    {
        const Band &upper = bands[index];
        const Band &lower = bands[index + 1];
        const std::size_t upper_row = std::size_t(upper.end_row - 1) * columns;
        const std::size_t lower_row = upper_row + columns;
        for (std::uint32_t x = 0; x < columns; ++x)
        {
            const std::uint32_t exit = exits[upper_row + x];
            if (exit == Unvisited) continue;
            for (std::uint32_t other_x = x > 0 ? x - 1 : 0; other_x <= std::min(x + 1, columns - 1); ++other_x)
            {
                const std::uint32_t other = exits[lower_row + other_x];
                if (other == Unvisited || (exit == Outside && other == Outside)) continue;
                passes.push_back({upper.wholeGrid(exit), lower.wholeGrid(other),
                                  std::max(levels[upper_row + x], levels[lower_row + other_x])});
            }
        }
    }
    const CellVector<float> exit_levels = exitLevels(exit_count, passes, checkCancellation);
    inParallel(band_count, at_once, [&](std::uint32_t index)
    {
        const Band &band = bands[index];
        const std::size_t end = std::size_t(band.end_row) * columns;
        for (std::size_t cell = std::size_t(band.first_row) * columns; cell < end; ++cell)
        {
            if ((cell & 0xFFFFU) == 0) checkCancellation();
            if (exits[cell] == Unvisited || exits[cell] == Outside) continue;
            const float level = exit_levels[band.wholeGrid(exits[cell])];
            // Without a way out the terrain stays as it is.
            levels[cell] = std::isfinite(level) ? std::max(levels[cell], level) : source[cell];
        }
    });
    return levels;
}
} // namespace Aowis::Hydrology::Internal

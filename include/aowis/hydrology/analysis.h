#ifndef AOWIS_HYDROLOGY_ANALYSIS_H
#define AOWIS_HYDROLOGY_ANALYSIS_H

#include <aowis/hydrology/cell_storage.h>
#include <aowis/hydrology/geometry.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Aowis::Hydrology
{

// Terrain is stored separately from georeferencing. Both WGS84 geographic
// and WGS84 UTM grids can be processed without resampling the elevations.
struct ElevationGrid
{
    std::uint32_t columns = 0;
    std::uint32_t rows = 0;
    RasterGeometry geometry;
    CellVector<float> elevations_m;
};

struct AnalysisOptions
{
    // Filled terrain establishes potential boundary-connected drainage.
    // When false, true closed basins remain sinks; natural flat plateaus
    // can still route toward a lower neighboring cell.
    bool fill_depressions = true;
    bool reject_interior_nodata = true;

    // Optional conservative preconditioning: try local, bounded cuts through
    // short barriers draining closed pits. Independent of whether remaining
    // depressions are subsequently filled. Disabled by default for GLO-30.
    bool breach_depressions = false;
    double maximum_breach_cut_depth_m = 3.0;
    std::uint32_t maximum_breach_path_cells = 8;
    double maximum_breach_excavation_m3 = 100000.0;
    std::uint32_t maximum_breach_candidates = 2000;

    // Rows are divided into this many bands that are calculated at the same
    // time; 0 chooses by processor and grid size. Never changes the result.
    std::uint32_t bands = 0;
    // Keeps the working arrays and the result on the disk. Then the bands are
    // as small as its memory asks for. Never changes the result.
    CellStoragePointer storage;
};

// In memory, cells are numbered with 32 bits. Not a limit with a CellStorage.
inline constexpr std::uint64_t MaximumGridCells = 0xFFFFFFF0ULL;
// With one, far more than all land on earth in the finest terrain has.
inline constexpr std::uint64_t MaximumLargeGridCells = 1ULL << 52;

struct AnalysisStatistics
{
    std::uint64_t conditioned_cell_count = 0;
    float maximum_fill_m = 0.0f;
    std::uint64_t breached_cell_count = 0;
    std::uint32_t accepted_breach_paths = 0;
    std::uint32_t rejected_breach_candidates = 0;
    double breach_excavation_m3 = 0.0;
    float maximum_breach_cut_m = 0.0f;
    std::uint64_t potential_fill_cell_count = 0;
    double potential_fill_volume_m3 = 0.0;
    float maximum_potential_fill_m = 0.0f;
};

// Downstream is a linear cell index, or -1 for boundary outlets, true sinks,
// and no-data cells. Arrays contain one entry per input cell.
struct AnalysisResult : AnalysisStatistics
{
    ElevationGrid source;
    // Routing terrain: physical fill level if enabled, otherwise source DEM.
    // Never includes synthetic epsilon slopes (flat routing is topological).
    CellVector<float> conditioned_elevations_m;
    // Potential fill depth for every cell, regardless of routing policy.
    // NaN at missing cells. Derived from *unmodified* terrain; not a
    // prediction of actual flooding or basin water level.
    std::vector<float> potential_fill_depth_m;
    std::vector<std::int64_t> downstream;
    std::vector<std::uint64_t> upstream_cell_count;
    CellVector<double> upstream_area_m2;
    // Cut-depth diagnostics only for accepted constrained breaches. Cuts are
    // negative elevation changes, and are not inferred rainfall volumes.
    std::vector<float> breach_cut_depth_m;
};

// A D8 link as one byte: 0 to 7 are E, SE, S, SW, W, NW, N, NE.
inline constexpr std::uint8_t NoDownstream = 255;

inline std::int64_t downstreamCell(std::uint32_t columns, std::uint64_t cell,
                                   std::uint8_t direction)
{
    if (direction == NoDownstream) return -1;
    constexpr int dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
    constexpr int dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    return std::int64_t(cell) + std::int64_t(dy[direction]) * std::int64_t(columns) + dx[direction];
}

// The same result as AnalysisResult in about a third of the memory, for large
// grids: links take one byte, and what follows from other arrays is calculated
// on access.
struct CompactAnalysis : AnalysisStatistics
{
    ElevationGrid source;
    CellVector<float> conditioned_elevations_m;
    // Empty when it equals the conditioned terrain.
    CellVector<float> separate_filled_elevations_m;
    CellVector<std::uint8_t> directions;
    // Without what is above 32 bits, see upstreamCellCount().
    CellVector<std::uint32_t> upstream_cell_count;
    // The upper 32 bits of the few cells that have some.
    std::map<std::uint64_t, std::uint32_t> upstream_cell_count_high;
    CellVector<double> upstream_area_m2;

    std::int64_t downstreamCell(std::uint64_t cell) const
    {
        return Hydrology::downstreamCell(this->source.columns, cell,
                                         this->directions[std::size_t(cell)]);
    }
    std::uint64_t upstreamCellCount(std::uint64_t cell) const
    {
        const std::uint64_t low = this->upstream_cell_count[std::size_t(cell)];
        if (this->upstream_cell_count_high.empty()) return low;
        const std::map<std::uint64_t, std::uint32_t>::const_iterator high =
            this->upstream_cell_count_high.find(cell);
        return high == this->upstream_cell_count_high.end()
            ? low : low | std::uint64_t(high->second) << 32;
    }
    // The terrain with all depressions filled.
    const CellVector<float> &filledElevations() const
    {
        return this->separate_filled_elevations_m.empty()
            ? this->conditioned_elevations_m : this->separate_filled_elevations_m;
    }
    float potentialFillDepth(std::uint64_t cell) const
    {
        const CellVector<float> &filled = filledElevations();
        return filled[std::size_t(cell)] - this->source.elevations_m[std::size_t(cell)];
    }
    float breachCutDepth(std::uint64_t cell) const
    {
        const float cut = this->source.elevations_m[std::size_t(cell)] -
            this->conditioned_elevations_m[std::size_t(cell)];
        return cut < 0.0f ? 0.0f : cut; // keeps NaN at missing cells
    }
};

// Throws std::invalid_argument on malformed data and std::runtime_error on
// internal graph errors. Immutable input, deterministic result.
AnalysisResult analyze(const ElevationGrid &grid,
                       const AnalysisOptions &options = {},
                       const std::atomic<bool> *cancel_requested = nullptr);

// Takes the terrain over instead of copying it; pass std::move(grid).
CompactAnalysis analyzeCompact(ElevationGrid source,
                               const AnalysisOptions &options = {},
                               const std::atomic<bool> *cancel_requested = nullptr);

// Analyzes result.source in place. The source is only read, so other threads
// may read it at the same time, and it stays there if this throws.
void analyzeCompact(CompactAnalysis &result, const AnalysisOptions &options = {},
                    const std::atomic<bool> *cancel_requested = nullptr);

// dryD8Downstream() with one byte per cell; see downstreamCell().
CellVector<std::uint8_t> dryD8Directions(const ElevationGrid &grid,
                                         bool reject_interior_nodata = true,
                                         const std::atomic<bool> *cancel_requested = nullptr,
                                         const CellStoragePointer &storage = nullptr);

// Dry D8 links of the UNMODIFIED DEM (no fill, no breach), identical to
// analyze(grid, {fill_depressions=false, breach_depressions=false,
// reject_interior_nodata}).downstream, but without the priority flood and the
// seven additional per-cell rasters analyze() allocates. Used by static
// redistribution, travel-time forcing and breach candidate detection.
std::vector<std::int64_t> dryD8Downstream(const ElevationGrid &grid,
                                          bool reject_interior_nodata = true,
                                          const std::atomic<bool> *cancel_requested = nullptr);

// Returns one byte per cell; 1 for contributing upstream cells (including the
// selected outlet), zero otherwise. This operates on the complete analysis
// domain, not only the viewport or the user's visible polygon.
std::vector<std::uint8_t> delineateCatchment(const AnalysisResult &result,
                                             std::uint64_t outlet_index,
                                             const std::atomic<bool> *cancel_requested = nullptr);

// Catchment delineation from an immutable random-access D8 graph. The reader
// returns the downstream cell index (-1 for an outlet) for the given cell.
// This permits service callers to traverse memory-mapped persistent flow
// rasters without reconstructing two entire in-memory 64-bit graph arrays.
// outlet_valid must be derived from the saved contributing-cell count.
CellVector<std::uint8_t> delineateCatchmentWithReader(
    std::uint32_t columns, std::uint32_t rows, std::uint64_t outlet_index,
    bool outlet_valid, const std::function<std::int64_t(std::uint64_t)> &downstream_at,
    const std::atomic<bool> *cancel_requested = nullptr,
    const CellStoragePointer &storage = nullptr);

// Centre-of-cell for an index in the grid, in the grid's native CRS.
void cellCoordinate(const ElevationGrid &grid, std::uint64_t index,
                    double *x, double *y);

} // namespace Aowis::Hydrology
#endif

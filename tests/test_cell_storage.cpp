#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/analysis.h>
#include <aowis/hydrology/cell_storage.h>
#include <aowis/hydrology/depression_archive.h>
#include <aowis/hydrology/depression_hierarchy.h>
#include <aowis/hydrology/inundation.h>
#include <aowis/hydrology/rainfall.h>
#include <aowis/hydrology/redistribution.h>
#include <aowis/hydrology/storm_flow.h>
#include <aowis/hydrology/waterway_index.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace Aowis::Hydrology;

namespace
{
ElevationGrid grid(std::uint32_t columns, std::uint32_t rows, const CellStoragePointer &storage = nullptr)
{
    ElevationGrid result;
    result.columns = columns;
    result.rows = rows;
    result.geometry.origin_x = 8.0;
    result.geometry.origin_y = 50.0;
    result.geometry.pixel_width = 0.001;
    result.geometry.pixel_height = 0.001;
    result.geometry.vertical_datum = VerticalDatum::Egm2008;
    result.elevations_m = CellVector<float>(storage);
    result.elevations_m.resize(std::size_t(columns) * rows);
    return result;
}

// Hills with noise on them. A small number of steps gives many flats and
// hollows that meet at the same height.
ElevationGrid hills(std::uint32_t columns, std::uint32_t rows, std::uint32_t seed, double steps,
                    const CellStoragePointer &storage = nullptr)
{
    std::mt19937 random(seed);
    std::uniform_real_distribution<double> noise(0.0, 1.0);
    ElevationGrid result = grid(columns, rows, storage);
    const double wave = 0.03 + 0.4 * noise(random);
    const double roughness = noise(random);
    for (std::uint32_t y = 0; y < rows; ++y)
        for (std::uint32_t x = 0; x < columns; ++x)
        {
            const double height = 0.5 + 0.25 * std::sin(x * wave) + 0.25 * std::cos(y * wave * 0.8) +
                roughness * (noise(random) - 0.5);
            result.elevations_m[std::size_t(y) * columns + x] = float(std::round(height * steps) - steps / 2.0);
        }
    return result;
}

bool near(double left, double right)
{
    return std::abs(left - right) <= 1e-9 * std::max({1.0, std::abs(left), std::abs(right)});
}

// Both ways of building find the same basins, only with other numbers.
void compare(const DepressionHierarchy &normal, const DepressionHierarchy &large)
{
    assert(normal.basins.size() == large.basins.size());
    assert(normal.valid_cells == large.valid_cells);
    assert(normal.has_open_boundary == large.has_open_boundary);
    // A basin is known by its lowest place and the height at which it forms.
    using Key = std::pair<double, std::uint64_t>;
    const auto keyOf = [](const DepressionHierarchy &hierarchy, const DepressionBasin &basin)
    {
        return Key{basin.formation_elevation_m, basin.child_indices.empty() ? basin.minimum_cell
            : hierarchy.basins[std::size_t(basin.child_indices.front())].spill_cell};
    };
    std::map<Key, std::uint64_t> places;
    for (const DepressionBasin &basin : large.basins)
        assert(places.emplace(keyOf(large, basin), basin.index).second);
    for (const DepressionBasin &basin : normal.basins)
    {
        const DepressionBasin &other = large.basins[std::size_t(places.at(keyOf(normal, basin)))];
        assert(basin.minimum_cell == other.minimum_cell);
        assert(basin.minimum_elevation_m == other.minimum_elevation_m);
        assert(basin.spill_cell == other.spill_cell);
        assert(basin.spill_elevation_m == other.spill_elevation_m);
        assert(basin.spills_to_domain_boundary == other.spills_to_domain_boundary);
        assert(basin.cells_below_spill == other.cells_below_spill);
        assert(near(basin.area_below_spill_m2, other.area_below_spill_m2));
        assert(near(basin.capacity_at_spill_m3, other.capacity_at_spill_m3));
        assert((basin.parent_index < 0) == (other.parent_index < 0));
        if (basin.parent_index >= 0)
            assert(keyOf(normal, normal.basins[std::size_t(basin.parent_index)]) ==
                   keyOf(large, large.basins[std::size_t(other.parent_index)]));
        assert(basin.child_indices.size() == other.child_indices.size());
        for (std::size_t child = 0; child < basin.child_indices.size(); ++child)
            assert(keyOf(normal, normal.basins[std::size_t(basin.child_indices[child])]) ==
                   keyOf(large, large.basins[std::size_t(other.child_indices[child])]));
    }
}

void compareCalculations(std::uint32_t columns, std::uint32_t rows, std::uint32_t seed, double steps,
                         const CellStoragePointer &storage, bool fill)
{
    AnalysisOptions options;
    options.fill_depressions = fill;
    const CompactAnalysis normal = analyzeCompact(hills(columns, rows, seed, steps), options);
    options.storage = storage;
    const CompactAnalysis large = analyzeCompact(hills(columns, rows, seed, steps, storage), options);
    assert(normal.source.elevations_m == large.source.elevations_m);
    assert(normal.conditioned_elevations_m == large.conditioned_elevations_m);
    assert(normal.filledElevations() == large.filledElevations());
    assert(normal.directions == large.directions);
    assert(normal.upstream_cell_count == large.upstream_cell_count);
    assert(normal.upstream_area_m2 == large.upstream_area_m2);
    assert(normal.potential_fill_volume_m3 == large.potential_fill_volume_m3);

    const DepressionHierarchy basins = buildDepressionHierarchy(normal.source);
    const DepressionHierarchy large_basins =
        buildLargeDepressionHierarchy(large.source, large.filledElevations(), storage);
    compare(basins, large_basins);
    const DepressionHierarchy stored = decodeDepressionHierarchy(
        encodeDepressionHierarchy(large_basins, storage), columns, rows, storage);
    compare(basins, stored);

    RainfallScenario rain;
    const double east = 8.0 + columns * 0.0007;
    const double south = 50.0 - rows * 0.0008;
    rain.polygons.push_back({{{8.0002, 49.9998}, {east, 49.9998}, {east, south}, {8.0002, south},
                              {8.0002, 49.9998}}, {}});
    rain.depth_mm = 120.0;
    rain.duration_seconds = 7200.0;
    const RainfallRunoff runoff = calculateRainfallRunoff(normal.source, rain);
    const RainfallRunoff large_runoff = calculateRainfallRunoff(large.source, rain);
    assert(runoff.runoff_volume_m3 == large_runoff.runoff_volume_m3);
    assert(runoff.covered_fraction == large_runoff.covered_fraction);

    const RunoffRedistribution water = redistributeRunoff(normal.source, basins, runoff.runoff_volume_m3);
    const RunoffRedistribution large_water =
        redistributeRunoff(large.source, stored, large_runoff.runoff_volume_m3);
    assert(near(water.basin_storage_m3, large_water.basin_storage_m3));
    assert(near(water.total_boundary_outflow_m3, large_water.total_boundary_outflow_m3));
    const StaticInundation ponds = reconstructStaticInundation(normal.source, basins, water);
    const StaticInundation large_ponds = reconstructStaticInundation(large.source, stored, large_water);
    assert(ponds.status == large_ponds.status);
    assert(ponds.depth_m.size() == large_ponds.depth_m.size());
    for (std::size_t cell = 0; cell < ponds.depth_m.size(); ++cell)
        assert(std::abs(ponds.depth_m[cell] - large_ponds.depth_m[cell]) <= 1e-4f);

    const auto flowOf = [&rain](const CompactAnalysis &analysis, const RainfallRunoff &rainfall,
                               const CellStoragePointer &where)
    {
        StormFlowInput input;
        input.geometry = analysis.source.geometry;
        input.columns = analysis.source.columns;
        input.rows = analysis.source.rows;
        input.downstream = [&](std::uint64_t cell) { return analysis.downstreamCell(cell); };
        input.upstream_area_m2 = [&](std::uint64_t cell)
        { return analysis.upstream_area_m2[std::size_t(cell)]; };
        input.conditioned_elevation_m = [&](std::uint64_t cell)
        { return analysis.conditioned_elevations_m[std::size_t(cell)]; };
        input.runoff_m3 = [&](std::uint64_t cell) { return rainfall.runoff_volume_m3[std::size_t(cell)]; };
        input.duration_seconds = rain.duration_seconds;
        input.storage = where;
        return calculateStormFlow(input);
    };
    const StormFlow flow = flowOf(normal, runoff, nullptr);
    const StormFlow large_flow = flowOf(large, large_runoff, storage);
    assert(flow.volume_m3 == large_flow.volume_m3);
    assert(flow.speed_m_s == large_flow.speed_m_s);
}

void testStorage(const std::filesystem::path &folder)
{
    const CellStoragePointer storage = std::make_shared<CellStorage>(folder, 1);
    const std::size_t large = 3 * CellStorage::SmallestFileBytes;
    {
        CellVector<std::uint32_t> numbers(storage);
        numbers.resize(large);
        assert(std::all_of(numbers.begin(), numbers.end(), [](std::uint32_t value) { return value == 0; }));
        assert(storage->peakBytes() == large * sizeof(std::uint32_t));
        for (std::size_t index = 0; index < large; ++index) numbers[index] = std::uint32_t(index);
        const CellVector<std::uint32_t> copy = numbers;
        assert(copy.storage() == storage && copy == numbers);
        CellVector<std::uint32_t> moved = std::move(numbers);
        moved.push_back(7);
        assert(moved.size() == large + 1 && moved[large - 1] == large - 1 && moved.back() == 7);
        // Nothing is left behind, not even if the process ends now.
        assert(std::filesystem::is_empty(folder));
        CellVector<std::uint32_t> small(storage);
        small.resize(5);
        assert(small == std::vector<std::uint32_t>(5, 0));
    }
    bool refused = false;
    try
    {
        CellVector<std::uint8_t> impossible(storage);
        impossible.resize(std::size_t(1) << 46);
    }
    catch (const std::runtime_error &) { refused = true; }
    assert(refused);
    assert(std::filesystem::is_empty(folder));
}
} // namespace

int main()
{
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
        ("aowis-cell-storage-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directory(folder);
    testStorage(folder);
    // Plans for so little memory that the terrain is split as far as possible.
    const CellStoragePointer storage = std::make_shared<CellStorage>(folder, 1);
    for (std::uint32_t seed = 1; seed <= 400; ++seed)
        compareCalculations(3 + seed * 7 % 40, 3 + seed * 13 % 50, seed,
            seed % 4 == 0 ? 1.0e6 : seed % 4 * 6.0 - 3.0, storage, seed % 3 != 0);
    assert(storage->peakBytes() == 0);
    // Large enough to be kept in files.
    compareCalculations(700, 900, 1, 1.0e6, storage, true);
    compareCalculations(900, 700, 2, 25.0, storage, false);
    assert(storage->peakBytes() > 0);
    assert(std::filesystem::is_empty(folder));
    std::filesystem::remove(folder);
}

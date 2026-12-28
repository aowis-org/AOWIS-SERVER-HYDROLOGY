#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/analysis.h>
#include <aowis/hydrology/storm_flow.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

using namespace Aowis::Hydrology;

namespace
{
ElevationGrid grid(std::uint32_t columns, std::uint32_t rows)
{
    ElevationGrid result;
    result.columns = columns;
    result.rows = rows;
    result.geometry.origin_x = 8.0;
    result.geometry.origin_y = 0.5;
    result.geometry.pixel_width = 1.0 / 3600.0;
    result.geometry.pixel_height = 1.0 / 3600.0;
    result.geometry.vertical_datum = VerticalDatum::Egm2008;
    result.elevations_m.resize(std::size_t(columns) * rows);
    return result;
}

// Hills of several sizes on a slope to the south, with hollows.
ElevationGrid hills(std::uint32_t columns, std::uint32_t rows)
{
    ElevationGrid result = grid(columns, rows);
    for (std::uint32_t y = 0; y < rows; ++y)
        for (std::uint32_t x = 0; x < columns; ++x)
            result.elevations_m[std::size_t(y) * columns + x] = float(500.0 - y * 0.4 +
                20.0 * std::sin(x * 0.05) * std::cos(y * 0.031) + 4.0 * std::sin(x * 0.31 + y * 0.17) +
                double((x * 7919U + y * 104729U) % 101U) * 0.01);
    return result;
}

// A straight valley to the south that falls by drop metres per cell.
ElevationGrid valley(std::uint32_t columns, std::uint32_t rows, double drop)
{
    ElevationGrid result = grid(columns, rows);
    for (std::uint32_t y = 0; y < rows; ++y)
        for (std::uint32_t x = 0; x < columns; ++x)
            result.elevations_m[std::size_t(y) * columns + x] = float(1000.0 - y * drop +
                2.0 * std::abs(double(x) - columns / 2));
    return result;
}

StormFlowInput inputFor(const AnalysisResult &analysis, const std::vector<double> &runoff, double seconds)
{
    StormFlowInput input;
    input.geometry = analysis.source.geometry;
    input.columns = analysis.source.columns;
    input.rows = analysis.source.rows;
    input.downstream = [&analysis](std::uint64_t cell) { return analysis.downstream[std::size_t(cell)]; };
    input.upstream_area_m2 = [&analysis](std::uint64_t cell) { return analysis.upstream_area_m2[std::size_t(cell)]; };
    input.conditioned_elevation_m = [&analysis](std::uint64_t cell)
    { return analysis.conditioned_elevations_m[std::size_t(cell)]; };
    input.runoff_m3 = [&runoff](std::uint64_t cell) { return runoff[std::size_t(cell)]; };
    input.duration_seconds = seconds;
    return input;
}

template <typename Exception, typename Action>
bool throws(const Action &action)
{
    try { action(); }
    catch (const Exception &) { return true; }
    return false;
}

bool near(double left, double right, double tolerance = 1.0e-9)
{
    return std::abs(left - right) <= tolerance * std::max({1.0, std::abs(left), std::abs(right)});
}
}

int main()
{
    // --- Volume: the runoff of every cell passes all cells below it --------------
    const AnalysisResult analysis = analyze(hills(173, 211));
    const std::size_t cells = analysis.downstream.size();
    std::vector<double> runoff(cells);
    for (std::size_t cell = 0; cell < cells; ++cell)
        runoff[cell] = cell % 173 < 90 ? 10.0 + double(cell % 7) : 0.0;
    std::vector<double> expected(cells, 0.0);
    double total = 0.0;
    for (std::size_t cell = 0; cell < cells; ++cell)
    {
        total += runoff[cell];
        for (std::int64_t at = std::int64_t(cell); at >= 0; at = analysis.downstream[std::size_t(at)])
            expected[std::size_t(at)] += runoff[cell];
    }
    StormFlowInput input = inputFor(analysis, runoff, 3600.0);
    const StormFlow flow = calculateStormFlow(input);
    double leaving = 0.0;
    std::size_t streams = 0;
    for (std::size_t cell = 0; cell < cells; ++cell)
    {
        assert(near(flow.volume_m3[cell], expected[cell]));
        if (analysis.downstream[cell] < 0) leaving += flow.volume_m3[cell];
        const float speed = flow.speed_m_s[cell];
        assert(std::isfinite(speed) && speed >= 0.0f);
        // Only streams with water have a speed.
        if (analysis.upstream_area_m2[cell] < flow.stream_area_m2 || expected[cell] == 0.0) assert(speed == 0.0f);
        if (speed > 0.0f) ++streams;
    }
    assert(near(leaving, total) && streams > 100);

    // The number of bands changes nothing.
    input.bands = 7;
    const StormFlow banded = calculateStormFlow(input);
    input.bands = 1;
    const StormFlow single = calculateStormFlow(input);
    assert(banded.volume_m3 == single.volume_m3 && banded.speed_m_s == single.speed_m_s &&
           single.speed_m_s == flow.speed_m_s);

    // --- Speed --------------------------------------------------------------------
    // Reference: Q = 100 m3/s, S = 0.001. w = 47.5 m, q = 2.105 m2/s,
    // h = (q n / sqrt(S))^0.6 = 1.662 m, v = q / h = 1.267 m/s.
    assert(near(streamSpeed(100.0, 0.001), 1.267, 0.001));
    // Steep: critical flow, v = (g q)^(1/3).
    assert(near(streamSpeed(100.0, 0.1), std::cbrt(9.80665 * 10.0 / 4.75), 1.0e-6));
    assert(streamSpeed(0.0, 0.01) == 0.0 && streamSpeed(10.0, 0.0) == 0.0);

    // Two valleys that only differ in their slope, 30.7 m per cell.
    const auto outlet = [](double drop, double seconds)
    {
        const AnalysisResult straight = analyze(valley(41, 400, drop));
        const std::vector<double> rain(straight.downstream.size(), 20.0);
        const StormFlow result = calculateStormFlow(inputFor(straight, rain, seconds));
        const std::size_t cell = 300 * 41 + 20;
        return std::pair<double, double>(result.volume_m3[cell], result.speed_m_s[cell]);
    };
    const std::pair<double, double> flat = outlet(0.03, 86400.0 * 10.0);
    // All the water arrives while it rains, so the discharge is volume / duration
    // and the slope that of the valley.
    assert(near(flat.second, streamSpeed(flat.first / 864000.0, 0.03 / 30.715), 0.01));
    assert(outlet(0.3, 86400.0).second > 1.5 * outlet(0.03, 86400.0).second);
    // A shorter storm brings the same water faster, but not without limit: the
    // water of a large basin arrives one part after the other.
    const double day = outlet(0.03, 86400.0).second;
    const double minute = outlet(0.03, 60.0).second;
    const double second = outlet(0.03, 1.0).second;
    assert(minute > 1.5 * day && near(second, minute, 0.03));

    // No slope, no speed; the volume is still there.
    AnalysisResult level = analyze(valley(41, 400, 0.03));
    std::fill(level.conditioned_elevations_m.begin(), level.conditioned_elevations_m.end(), 5.0f);
    const std::vector<double> rain(level.downstream.size(), 1.0);
    const StormFlow still = calculateStormFlow(inputFor(level, rain, 3600.0));
    assert(*std::max_element(still.speed_m_s.begin(), still.speed_m_s.end()) == 0.0f);
    assert(*std::max_element(still.volume_m3.begin(), still.volume_m3.end()) > 1000.0);

    // --- Refusals -------------------------------------------------------------------
    AnalysisResult broken = level;
    broken.downstream[50] = 51;
    broken.downstream[51] = 50;
    assert(throws<std::runtime_error>([&] { calculateStormFlow(inputFor(broken, rain, 3600.0)); }));
    broken = level;
    broken.downstream[50] = 5000;
    assert(throws<std::runtime_error>([&] { calculateStormFlow(inputFor(broken, rain, 3600.0)); }));
    assert(throws<std::invalid_argument>([&] { calculateStormFlow(inputFor(level, rain, 0.0)); }));
    const std::atomic<bool> canceled = true;
    assert(throws<std::runtime_error>([&] { calculateStormFlow(inputFor(level, rain, 60.0), &canceled); }));
    return 0;
}

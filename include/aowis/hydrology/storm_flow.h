#ifndef AOWIS_HYDROLOGY_STORM_FLOW_H
#define AOWIS_HYDROLOGY_STORM_FLOW_H

#include <aowis/hydrology/flow_network.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace Aowis::Hydrology
{

// The assumptions behind the estimated speed. The terrain model shows neither
// the bed of a stream nor what it is made of, so these stand in for them; see
// docs/STORM_FLOW.md for their origin and what they do to the result.
namespace StormFlowAssumptions
{
// A stream begins where this much land drains together.
inline constexpr double StreamAreaM2 = 1.0e5;
inline constexpr double StreamCells = 10.0;
// Lacey's regime width of a stream in its own sediment, w = 4.75 * sqrt(Q).
inline constexpr double WidthCoefficient = 4.75;
// Manning's roughness of a natural bed.
inline constexpr double Roughness = 0.035;
// The slope is measured over the reach in which the stream drops this far,
// clearly more than neighbouring heights of the terrain model err.
inline constexpr double ReachDropM = 5.0;
inline constexpr double MaximumReachM = 20000.0;
// Water on its way to a stream, v = 4.918 * sqrt(slope) (NRCS, unpaved).
inline constexpr double HillslopeCoefficient = 4.918;
inline constexpr double MinimumHillslopeSlope = 0.001;
// Only for travel times, where a stream has no measurable slope.
inline constexpr double MinimumStreamSlope = 1.0e-5;
} // namespace StormFlowAssumptions

// The stored flow graph with one rainfall scenario on it. Readers are called
// from several threads at once.
struct StormFlowInput
{
    RasterGeometry geometry;
    std::uint32_t columns = 0;
    std::uint32_t rows = 0;
    DownstreamReader downstream;
    UpstreamAreaReader upstream_area_m2;
    ElevationReader conditioned_elevation_m;
    // Runoff generated in each cell during the whole storm.
    std::function<double(std::uint64_t)> runoff_m3;
    double duration_seconds = 0.0;
    // Bands calculated at the same time; 0 chooses. Never changes the result.
    std::uint32_t bands = 0;
    // Keeps the working arrays and the result on the disk.
    CellStoragePointer storage;
};

struct StormFlow
{
    // Runoff of the storm that passes each cell in total, including its own.
    // Nothing is held back in ponds or lost on the way: an upper value.
    CellVector<double> volume_m3;
    // Rough estimate of the mean speed in the cross-section at the peak. Zero
    // where there is no stream, no water or no measurable slope.
    CellVector<float> speed_m_s;
    double stream_area_m2 = 0.0;
};

// Speed of a stream carrying this much water: Manning in a wide bed of the
// assumed width and roughness, at most critical flow. Zero without slope.
double streamSpeed(double discharge_m3_s, double slope);

// Memory while it runs, for admission control.
inline constexpr double StormFlowMemoryBytesPerCell = 19.0;

// Throws std::invalid_argument for bad input and std::runtime_error for a
// damaged flow graph or when canceled.
StormFlow calculateStormFlow(const StormFlowInput &input,
                             const std::atomic<bool> *cancel_requested = nullptr);

} // namespace Aowis::Hydrology
#endif

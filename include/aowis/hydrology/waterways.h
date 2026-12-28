#ifndef AOWIS_HYDROLOGY_WATERWAYS_H
#define AOWIS_HYDROLOGY_WATERWAYS_H

#include <aowis/hydrology/spatial_queries.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace Aowis::Hydrology
{

// What a map needs to draw streams with their flow direction at one scale.
struct WaterwayRequest
{
    // Only cells whose centre lies in here.
    DrainageWindow window;
    // A cell belongs to a waterway when at least this much land drains to it.
    double minimum_area_m2 = 0.0;
    // How far a line may be from the cells of its stream, for a smooth and
    // short line. The staircase of the grid is smoothed in any case.
    double tolerance_m = 0.0;
    // With more cells than this the minimum area is raised until they fit.
    std::uint64_t maximum_cells = 2000000;
};

struct WaterwayPoint
{
    MapCoordinate position; // WGS84 longitude and latitude
    double upstream_area_m2 = 0.0;
};

// One stream from its source, or where it enters the window, down to where it
// joins a larger one or leaves the window. Points follow the flow.
using Waterway = std::vector<WaterwayPoint>;

struct Waterways
{
    // The minimum area that was applied, at least the requested one.
    double minimum_area_m2 = 0.0;
    // Largest first.
    std::vector<Waterway> lines;
};

// Reads the areas inside the window and the links of the selected cells; the
// readers are called from several threads at once. Unlike a channel network
// this is meant for drawing: rivers stay whole across their confluences, and
// there is no limit to the size of the grid.
Waterways extractWaterways(const RasterGeometry &geometry,
                           std::uint32_t columns, std::uint32_t rows,
                           const DownstreamReader &downstream,
                           const UpstreamAreaReader &upstream_area,
                           const WaterwayRequest &request,
                           const std::atomic<bool> *cancel_requested = nullptr);

} // namespace Aowis::Hydrology
#endif

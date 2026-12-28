#ifndef AOWIS_HYDROLOGY_TERRAIN_SOURCE_H
#define AOWIS_HYDROLOGY_TERRAIN_SOURCE_H

#include <aowis/hydrology/analysis.h>
#include <QByteArray>
#include <QString>
#include <QUrl>
#include <atomic>
#include <cstdint>

namespace Aowis::Map { class TerrainData; }

namespace Aowis::Hydrology
{

struct SourceConfig
{
    // Map is the sole production source of terrain. In standalone builds the
    // embedding application supplies its existing Map TerrainData instance.
    QUrl map_url = QUrl(QStringLiteral("http://127.0.0.1:8122/"));
    QByteArray map_read_api_key; // optional existing Map read credential
    int request_timeout_ms = 180000;
    int patch_size = 256;
    int max_concurrent_requests = 4; // REST only; standalone Map remains sequential
#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
    Aowis::Map::TerrainData *local_map = nullptr;
#endif
};

// Optional, fixed-size per-terrain-job diagnostics. Timings are monotonic wall
// times; map_request_ms includes Map computation, network transport and reply
// handling, not just TCP overhead. raster_copy_ms covers placing/decompressing
// float samples into the analysis raster. There is no unbounded per-patch log.
struct TerrainFetchMetrics
{
    QString transport; // "map_http" or "map_in_process"
    std::uint64_t patch_count = 0;
    std::uint64_t response_bytes = 0;
    double map_request_ms = 0.0; // summed lifetimes; can exceed elapsed fetch time
    double map_request_wall_ms = 0.0; // first request dispatch to last completion
    int peak_in_flight = 0;
    double raster_copy_ms = 0.0;
    double first_request_ms = 0.0;
    double fastest_request_ms = 0.0;
    double slowest_request_ms = 0.0;
    std::uint64_t retried_requests = 0;
    // Native patches in a zone with another sample spacing than the grid
    // (GLO-30 widens its longitude spacing at 50, 60, 70, 80 and 85 degrees):
    // Map sampled them at the cell centres instead.
    std::uint64_t resampled_patches = 0;
};

struct TerrainBounds
{
    double west = 0.0, south = 0.0, east = 0.0, north = 0.0;
};

inline constexpr std::uint32_t MaximumCoarsening = 64;

// The longitude spacing of GLO-30 samples at a latitude, in degrees; the
// latitude spacing is one arc second everywhere.
double glo30LongitudeStep(double latitude);

// Probe Map's authoritative native grid, then include the original source vertices covering the analysis.
// Returns geometry only; never allocates a full DEM. Worker-thread operation.
// coarsening > 1 joins that many source samples per axis into one cell. The grid
// then keeps to the source lattice and grows to whole cells, which are the same
// ones for every request.
ElevationGrid resolveNativeTerrainGeometry(const SourceConfig &source,
    const TerrainBounds &bounds, const QString &dataset, std::uint64_t maximum_cells,
    const std::atomic<bool> &cancel_requested, std::uint32_t coarsening = 1);

// Uses Map's bounded source-precision raster contract for either transport.
// Native mode returns the unchanged original elevation at each source sample,
// or with coarsening > 1 the mean of the samples of each cell.
// Requests that fail for a passing reason are repeated a few times.
// No direct Copernicus requests and no second DEM provider implementation.
// The grid can come with elevations that are known already, NaN where not: then
// Map is asked only for patches with missing cells. finished_fraction counts
// those patches. Without elevations everything is fetched.
// The optional metrics are local to this invocation; they are not thread-shared.
ElevationGrid readTerrain(const SourceConfig &source, ElevationGrid grid,
                          const QString &dataset, const std::atomic<bool> &cancel_requested,
                          TerrainFetchMetrics *metrics = nullptr,
                          bool native_aligned = false, std::uint32_t coarsening = 1,
                          std::atomic<double> *finished_fraction = nullptr);

}
#endif

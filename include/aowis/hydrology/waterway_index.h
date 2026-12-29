#ifndef AOWIS_HYDROLOGY_WATERWAY_INDEX_H
#define AOWIS_HYDROLOGY_WATERWAY_INDEX_H

#include <aowis/hydrology/cell_storage.h>
#include <aowis/hydrology/waterways.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace Aowis::Hydrology
{

// The cells of all waterways of a terrain, except for the smallest brooks, each
// with its contributing area and its link. A terrain never changes once it is
// analyzed, so they are collected once, and requests no longer read all the land
// in between.

// One cell as it is stored, in 16 little-endian bytes.
using StoredWaterwayCell = std::array<std::uint8_t, 16>;

// Cells are grouped by contributing area, the smallest streams first: level n
// holds areas from minimum_area_m2 * 2^n to twice that, and the last level also
// everything above. Within a level they are in ascending order, so that a
// request for large rivers skips the many small ones.
struct WaterwayIndexLayout
{
    // Smaller streams are not in the index.
    double minimum_area_m2 = 0.0;
    std::vector<std::uint64_t> level_cells;
    std::uint64_t cells() const;
};

struct WaterwayIndexData
{
    WaterwayIndexLayout layout;
    // To be stored one after the other.
    std::vector<CellVector<StoredWaterwayCell>> blocks;
};

// A stored index: its layout and layout.cells() * 16 bytes.
struct WaterwayIndex
{
    WaterwayIndexLayout layout;
    const std::uint8_t *bytes = nullptr;
};

// The land of 400 cells. Most stream cells have less, so leaving them out keeps
// the index small. Maps show such brooks only close up, where a request reads
// few cells anyway.
double waterwayIndexMinimumArea(const RasterGeometry &geometry,
                                std::uint32_t columns, std::uint32_t rows);

// The readers and progress, which is told how much is done, 0 to 1, are called
// from several threads at once.
WaterwayIndexData buildWaterwayIndex(const RasterGeometry &geometry,
                                     std::uint32_t columns, std::uint32_t rows,
                                     const DownstreamReader &downstream,
                                     const UpstreamAreaReader &upstream_area,
                                     const std::function<void(double)> &progress = {},
                                     const std::atomic<bool> *cancel_requested = nullptr,
                                     const CellStoragePointer &storage = nullptr);

// The same result as from the whole terrain. The request must not ask for
// smaller streams than the index has.
Waterways extractWaterways(const RasterGeometry &geometry,
                           std::uint32_t columns, std::uint32_t rows,
                           const WaterwayIndex &index,
                           const WaterwayRequest &request,
                           const std::atomic<bool> *cancel_requested = nullptr);

} // namespace Aowis::Hydrology
#endif

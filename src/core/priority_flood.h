#ifndef AOWIS_HYDROLOGY_PRIORITY_FLOOD_H
#define AOWIS_HYDROLOGY_PRIORITY_FLOOD_H

#include <aowis/hydrology/cell_storage.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace Aowis::Hydrology::Internal
{
// Raises every cell to the lowest level at which its water reaches the edge of
// the grid, or with allow_holes a missing cell. Cells without a way out keep
// their elevation. The rows are divided into bands, of which so many are worked
// on at the same time; the result is the same for every number. Only these have
// to fit into memory. The result is stored like the source, unless there is
// another storage for it.
CellVector<float> priorityFlood(const CellVector<float> &source,
                                 std::uint32_t columns, std::uint32_t rows,
                                 bool allow_holes, std::uint32_t bands, std::uint32_t at_once,
                                 const CellStoragePointer &storage,
                                 const std::function<void()> &checkCancellation);
} // namespace Aowis::Hydrology::Internal

#endif

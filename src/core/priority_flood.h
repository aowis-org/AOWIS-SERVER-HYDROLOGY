#ifndef AOWIS_HYDROLOGY_PRIORITY_FLOOD_H
#define AOWIS_HYDROLOGY_PRIORITY_FLOOD_H

#include <cstdint>
#include <functional>
#include <vector>

namespace Aowis::Hydrology::Internal
{
// Raises every cell to the lowest level at which its water reaches the edge of
// the grid, or with allow_holes a missing cell. Cells without a way out keep
// their elevation. bands > 1 calculates that many bands of rows at the same
// time; the result is the same for every number.
std::vector<float> priorityFlood(const std::vector<float> &source,
                                 std::uint32_t columns, std::uint32_t rows,
                                 bool allow_holes, std::uint32_t bands,
                                 const std::function<void()> &checkCancellation);
} // namespace Aowis::Hydrology::Internal

#endif

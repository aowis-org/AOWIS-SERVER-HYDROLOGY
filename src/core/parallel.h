#ifndef AOWIS_HYDROLOGY_PARALLEL_H
#define AOWIS_HYDROLOGY_PARALLEL_H

// Splitting work on a grid into bands of rows. Internal, not installed.
#include <algorithm>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

namespace Aowis::Hydrology::Internal
{
// Bands to split a grid into: as many as asked for, or for zero what suits the
// computer and the size of the grid. Results never depend on the number.
inline std::uint32_t bandCount(std::uint32_t requested, std::uint32_t columns, std::uint32_t rows)
{
    constexpr std::uint64_t worthwhile_cells = 65536;
    constexpr std::uint32_t maximum = 32;
    std::uint64_t bands = requested;
    if (bands == 0)
        bands = std::min<std::uint64_t>(std::thread::hardware_concurrency(),
            std::uint64_t(columns) * rows / worthwhile_cells);
    return std::uint32_t(std::clamp<std::uint64_t>(bands, 1, std::clamp(rows / 2, 1U, maximum)));
}

inline std::uint32_t bandStart(std::uint32_t band, std::uint32_t bands, std::uint32_t rows)
{
    return std::uint32_t(std::uint64_t(rows) * band / bands);
}

// Runs work(0) to work(count - 1) at the same time. Returns or throws only
// after all of them have ended.
template <typename Work>
void inParallel(std::uint32_t count, const Work &work)
{
    std::vector<std::future<void>> others; // waits for each one when destroyed
    others.reserve(count);
    for (std::uint32_t index = 1; index < count; ++index)
        others.push_back(std::async(std::launch::async, [&work, index]() { work(index); }));
    work(0U);
    for (std::future<void> &other : others) other.get();
}
} // namespace Aowis::Hydrology::Internal

#endif

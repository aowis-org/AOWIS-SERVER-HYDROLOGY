#ifndef AOWIS_HYDROLOGY_NATIVE_CELL_ELEVATIONS_H
#define AOWIS_HYDROLOGY_NATIVE_CELL_ELEVATIONS_H

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace Aowis::Hydrology::Detail
{
// Compact the (columns+1) x (rows+1) original DEM vertices to cell
// elevations. Match the renderer's NW,SW,NE and NE,SW,SE triangles.
// The mean of their two linear surfaces in raster coordinates is
// (NW + 2 NE + 2 SW + SE)/6. Never invent heights across no-data.
inline void nativeCellElevations(std::vector<float> &vertices,
    std::uint32_t columns, std::uint32_t rows, const std::atomic<bool> &cancelled)
{
    const std::uint64_t stride = std::uint64_t(columns) + 1;
    const std::uint64_t height = std::uint64_t(rows) + 1;
    if (columns == 0 || rows == 0 ||
        stride > std::numeric_limits<std::uint64_t>::max() / height ||
        stride * height != vertices.size())
        throw std::invalid_argument("Invalid native DEM vertex dimensions");
    for (std::size_t row = 0; row < rows; ++row)
    {
        if (cancelled.load()) throw std::runtime_error("Job canceled");
        for (std::size_t col = 0; col < columns; ++col)
        {
            const std::size_t i = row * std::size_t(stride) + col;
            const double nw = vertices[i], ne = vertices[i+1];
            const double sw = vertices[i+std::size_t(stride)], se = vertices[i+std::size_t(stride)+1];
            // Destination is at or before NW; no later quad needs an
            // overwritten sample when processing in row-major order.
            vertices[row * columns + col] =
                std::isfinite(nw) && std::isfinite(ne) && std::isfinite(sw) && std::isfinite(se)
                ? float((nw + 2.0*ne + 2.0*sw + se) / 6.0)
                : std::numeric_limits<float>::quiet_NaN();
        }
    }
    vertices.resize(std::size_t(columns) * rows);
}
}
#endif

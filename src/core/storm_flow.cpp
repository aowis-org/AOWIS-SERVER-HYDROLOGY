#include <aowis/hydrology/storm_flow.h>

#include "parallel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace Aowis::Hydrology
{
namespace
{
constexpr double Gravity = 9.80665;

void checkCanceled(const std::atomic<bool> *cancel_requested)
{
    if (cancel_requested != nullptr && cancel_requested->load(std::memory_order_relaxed))
        throw std::runtime_error("Storm flow calculation canceled");
}

// Centre-to-centre distances depend on the row only.
struct RowDistances
{
    double across = 0.0;
    double along = 0.0;
    double diagonal = 0.0;
};

class FlowGraph
{
public:
    FlowGraph(const StormFlowInput &input, std::uint32_t bands,
              const std::atomic<bool> *cancel_requested)
        : input(input), distances(input.rows),
          directions(input.storage)
    {
        this->directions.resize(std::size_t(std::uint64_t(input.columns) * input.rows));
        for (std::uint32_t row = 0; row < input.rows; ++row)
        {
            const int step = row + 1 < input.rows ? 1 : -1;
            this->distances[row] = {
                rasterRowNeighborDistanceM(input.geometry, input.columns, row, 1, 0),
                rasterRowNeighborDistanceM(input.geometry, input.columns, row, 0, step),
                rasterRowNeighborDistanceM(input.geometry, input.columns, row, 1, step)};
        }
        Internal::inParallel(bands, [&](std::uint32_t band)
        {
            const std::uint32_t last = Internal::bandStart(band + 1, bands, input.rows);
            for (std::uint32_t row = Internal::bandStart(band, bands, input.rows); row < last; ++row)
            {
                checkCanceled(cancel_requested);
                for (std::uint32_t column = 0; column < input.columns; ++column)
                {
                    const std::uint64_t cell = std::uint64_t(row) * input.columns + column;
                    this->directions[std::size_t(cell)] = direction(cell, input.downstream(cell));
                }
            }
        });
    }

    std::int64_t downstream(std::uint64_t cell) const
    {
        return downstreamCell(this->input.columns, cell, this->directions[std::size_t(cell)]);
    }
    double linkLength(std::uint64_t cell) const
    {
        const RowDistances &row = this->distances[std::size_t(cell / this->input.columns)];
        const std::uint8_t direction = this->directions[std::size_t(cell)];
        return direction % 2 != 0 ? row.diagonal : direction % 4 == 0 ? row.across : row.along;
    }
    // Calls visit(neighbour) for every cell that drains straight into this one.
    template <typename Visit>
    void visitUpstream(std::uint64_t cell, const Visit &visit) const
    {
        const std::int64_t column = std::int64_t(cell % this->input.columns);
        const std::int64_t row = std::int64_t(cell / this->input.columns);
        for (std::int64_t y = std::max<std::int64_t>(0, row - 1);
             y <= std::min<std::int64_t>(this->input.rows - 1, row + 1); ++y)
            for (std::int64_t x = std::max<std::int64_t>(0, column - 1);
                 x <= std::min<std::int64_t>(this->input.columns - 1, column + 1); ++x)
            {
                const std::uint64_t neighbour = std::uint64_t(y) * this->input.columns + std::uint64_t(x);
                if (neighbour != cell && downstream(neighbour) == std::int64_t(cell)) visit(neighbour);
            }
    }

private:
    std::uint8_t direction(std::uint64_t cell, std::int64_t next) const
    {
        if (next == -1) return NoDownstream;
        const std::uint64_t cells = this->directions.size();
        if (next >= 0 && std::uint64_t(next) < cells)
        {
            const std::int64_t columns = this->input.columns;
            const std::int64_t dx = next % columns - std::int64_t(cell) % columns;
            for (std::uint8_t direction = 0; direction < 8; ++direction)
                if (downstreamCell(this->input.columns, cell, direction) == next && std::abs(dx) <= 1)
                    return direction;
        }
        throw std::runtime_error("Invalid downstream link in flow graph");
    }

    const StormFlowInput &input;
    std::vector<RowDistances> distances;
    CellVector<std::uint8_t> directions;
};

// The slope along every stream, measured over a whole reach around each cell.
// Single links are useless for that: their heights differ by less than they err.
class StreamSlopes
{
public:
    StreamSlopes(const StormFlowInput &input, const FlowGraph &graph, double stream_area_m2,
                 CellVector<float> &slopes)
        : input(input), graph(graph), stream_area_m2(stream_area_m2), slopes(slopes)
    {
    }

    bool isStream(std::uint64_t cell) const
    {
        return this->input.upstream_area_m2(cell) >= this->stream_area_m2;
    }
    // The largest stream that flows into a cell carries on its name; -1 at a source.
    std::int64_t mainUpstream(std::uint64_t cell) const
    {
        std::int64_t found = -1;
        double largest = 0.0;
        this->graph.visitUpstream(cell, [&](std::uint64_t neighbour)
        {
            const double area = this->input.upstream_area_m2(neighbour);
            if (area < this->stream_area_m2 || area <= largest) return;
            largest = area;
            found = std::int64_t(neighbour);
        });
        return found;
    }

    // Measures the stream from its source to where it joins a larger one. No
    // two streams share a cell, so several can be measured at the same time.
    void measureFrom(std::uint64_t source, const std::atomic<bool> *cancel_requested)
    {
        this->path.clear();
        this->path.push_back({0.0, this->input.conditioned_elevation_m(source)});
        this->cells.assign(1, source);
        std::uint64_t end = source; // the last cell of path
        bool own = true;            // the stream has not joined a larger one yet
        const auto extend = [&]()
        {
            const std::int64_t next = this->graph.downstream(end);
            if (next < 0) return false;
            if (this->path.size() % 65536 == 0) checkCanceled(cancel_requested);
            if (this->path.size() > this->slopes.size())
                throw std::runtime_error("Flow graph contains a cycle");
            this->path.push_back({this->path.back().distance + this->graph.linkLength(end),
                                  this->input.conditioned_elevation_m(std::uint64_t(next))});
            own = own && mainUpstream(std::uint64_t(next)) == std::int64_t(end);
            if (own) this->cells.push_back(std::uint64_t(next));
            end = std::uint64_t(next);
            return true;
        };
        using namespace StormFlowAssumptions;
        const auto enough = [this](std::size_t upper, std::size_t lower)
        {
            return double(this->path[upper].elevation) - this->path[lower].elevation >= ReachDropM / 2.0 ||
                this->path[lower].distance - this->path[upper].distance >= MaximumReachM / 2.0;
        };
        std::size_t upper = 0;
        std::size_t lower = 0;
        for (std::size_t at = 0; at < this->cells.size(); ++at)
        {
            lower = std::max(lower, at);
            while (!enough(at, lower) && (lower + 1 < this->path.size() || extend())) ++lower;
            while (upper + 1 <= at && enough(upper + 1, at)) ++upper;
            const double length = this->path[lower].distance - this->path[upper].distance;
            const double drop = double(this->path[upper].elevation) - this->path[lower].elevation;
            this->slopes[std::size_t(this->cells[at])] =
                length > 0.0 && drop > 0.0 ? float(drop / length) : 0.0f;
        }
    }

private:
    struct Point
    {
        double distance = 0.0;
        float elevation = 0.0f;
    };
    const StormFlowInput &input;
    const FlowGraph &graph;
    const double stream_area_m2;
    CellVector<float> &slopes;
    std::vector<Point> path;
    std::vector<std::uint64_t> cells;
};
} // namespace

double streamSpeed(double discharge_m3_s, double slope)
{
    using namespace StormFlowAssumptions;
    if (!(discharge_m3_s > 0.0) || !(slope > 0.0)) return 0.0;
    const double per_metre = std::sqrt(discharge_m3_s) / WidthCoefficient;
    const double manning = std::pow(per_metre, 0.4) * std::pow(std::sqrt(slope) / Roughness, 0.6);
    // Steep natural streams hardly stay faster than critical flow.
    return std::min(manning, std::cbrt(Gravity * per_metre));
}

StormFlow calculateStormFlow(const StormFlowInput &input, const std::atomic<bool> *cancel_requested)
{
    using namespace StormFlowAssumptions;
    validateRasterGeometry(input.geometry, input.columns, input.rows);
    if (!input.downstream || !input.upstream_area_m2 || !input.conditioned_elevation_m ||
        !input.runoff_m3 || !std::isfinite(input.duration_seconds) || input.duration_seconds <= 0.0)
        throw std::invalid_argument("Invalid storm flow input");
    const std::uint64_t cells = std::uint64_t(input.columns) * input.rows;
    const std::uint32_t bands = Internal::bandCount(input.bands, input.columns, input.rows);
    const FlowGraph graph(input, bands, cancel_requested);
    StormFlow flow;
    flow.stream_area_m2 = std::max(StreamAreaM2, StreamCells *
        rasterRowCellAreaM2(input.geometry, input.columns, input.rows / 2));
    flow.volume_m3 = CellVector<double>(input.storage);
    flow.volume_m3.resize(std::size_t(cells));
    // First the slopes of the streams, then their speeds.
    flow.speed_m_s = CellVector<float>(input.storage);
    flow.speed_m_s.resize(std::size_t(cells));
    CellVector<std::uint8_t> waiting(input.storage); // cells that still drain into this one
    waiting.resize(std::size_t(cells));
    // Streams leave the row they start in, so some rows below it stay in use.
    // Fewer at a time are faster than reading those from the disk again and again.
    constexpr double rows_in_use = 500.0;
    constexpr double bytes_per_cell = 41.0; // of all arrays together
    const std::uint32_t at_once = input.storage == nullptr ? bands : std::uint32_t(std::clamp(
        double(input.storage->memoryBytes()) / (rows_in_use * bytes_per_cell * input.columns), 1.0, double(bands)));
    Internal::inParallel(bands, at_once, [&](std::uint32_t band)
    {
        StreamSlopes slopes(input, graph, flow.stream_area_m2, flow.speed_m_s);
        const std::uint32_t last = Internal::bandStart(band + 1, bands, input.rows);
        for (std::uint32_t row = Internal::bandStart(band, bands, input.rows); row < last; ++row)
        {
            checkCanceled(cancel_requested);
            for (std::uint32_t column = 0; column < input.columns; ++column)
            {
                const std::uint64_t cell = std::uint64_t(row) * input.columns + column;
                const double runoff = input.runoff_m3(cell);
                if (!std::isfinite(runoff) || runoff < 0.0)
                    throw std::runtime_error("Invalid runoff in storm flow input");
                flow.volume_m3[std::size_t(cell)] = runoff;
                graph.visitUpstream(cell, [&](std::uint64_t) { ++waiting[std::size_t(cell)]; });
                if (slopes.isStream(cell) && slopes.mainUpstream(cell) < 0)
                    slopes.measureFrom(cell, cancel_requested);
            }
        }
    });

    // Downstream, each cell after everything that drains into it. The latest
    // arrival tells over which time the water is spread: that of a large basin
    // does not arrive within the duration of the storm.
    CellVector<float> latest_arrival(input.storage);
    latest_arrival.resize(std::size_t(cells));
    std::uint64_t finished = 0;
    for (std::uint64_t source = 0; source < cells; ++source)
    {
        if ((source & 0xFFFFFU) == 0) checkCanceled(cancel_requested);
        if (waiting[std::size_t(source)] != 0) continue;
        std::uint64_t cell = source;
        while (true)
        {
            ++finished;
            // Not to be started from again when the scan gets there.
            waiting[std::size_t(cell)] = 255;
            const double volume = flow.volume_m3[std::size_t(cell)];
            const double arrival = latest_arrival[std::size_t(cell)];
            const bool stream = volume > 0.0 && input.upstream_area_m2(cell) >= flow.stream_area_m2;
            const double slope = flow.speed_m_s[std::size_t(cell)];
            const double discharge = volume / std::max(input.duration_seconds, arrival);
            flow.speed_m_s[std::size_t(cell)] = stream ? float(streamSpeed(discharge, slope)) : 0.0f;
            const std::int64_t next = graph.downstream(cell);
            if (next < 0) break;
            const std::size_t target = std::size_t(next);
            if (volume > 0.0)
            {
                const double length = graph.linkLength(cell);
                const double drop = double(input.conditioned_elevation_m(cell)) -
                    input.conditioned_elevation_m(std::uint64_t(next));
                const double speed = stream
                    ? streamSpeed(discharge, std::max(slope, MinimumStreamSlope))
                    : HillslopeCoefficient * std::sqrt(std::max(drop / length, MinimumHillslopeSlope));
                flow.volume_m3[target] += volume;
                latest_arrival[target] = std::max(latest_arrival[target], float(arrival + length / speed));
            }
            if (--waiting[target] != 0) break;
            cell = std::uint64_t(next);
        }
    }
    if (finished != cells) throw std::runtime_error("Flow graph contains a cycle");
    return flow;
}

} // namespace Aowis::Hydrology

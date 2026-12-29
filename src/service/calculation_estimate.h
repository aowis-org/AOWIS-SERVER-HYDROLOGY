#ifndef AOWIS_HYDROLOGY_CALCULATION_ESTIMATE_H
#define AOWIS_HYDROLOGY_CALCULATION_ESTIMATE_H

// What a storm calculation will need. Internal to the service, not installed.
#include <QMutex>
#include <QString>

#include <array>
#include <cstddef>
#include <cstdint>

namespace Aowis::Hydrology::Internal
{
// The steps of a storm calculation in their order.
enum class Step : std::size_t
{
    FetchTerrain, AnalyzeTerrain, SaveTerrain, AnalyzeBasins, Rainfall, Redistribution, Inundation
};
inline constexpr std::size_t StepCount = 7;
using StepSeconds = std::array<double, StepCount>;

struct CalculationSize
{
    std::uint64_t columns = 0;
    std::uint64_t rows = 0;
    // Source samples joined into one cell, per axis.
    std::uint32_t coarsening = 1;
    // How much of the samples Map has to deliver, 0 to 1.
    double fetched_share = 1.0;
    std::uint64_t cells() const { return this->columns * this->rows; }
    std::uint64_t sourceSamples() const
    {
        return cells() * this->coarsening * this->coarsening;
    }
};

// Peak of the terrain analysis, the most demanding step, with a reserve.
inline constexpr double MemoryBytesPerCell = 26.0;
// The same for the later steps; the basins are counted as two bytes per cell or
// more, depending on the step.
inline constexpr double RainfallMemoryBytesPerCell = 16.0;
inline constexpr double RedistributionMemoryBytesPerCell = 22.0;
inline constexpr double InundationMemoryBytesPerCell = 25.0;
// What finding the basins at the same time adds to it.
inline constexpr double BasinMemoryBytesPerCell = 20.0;
// All rasters of a terrain analysis, its waterway index and one rainfall scenario.
inline constexpr double DiskBytesPerCell = 58.0;
// A calculation in chunks keeps its large arrays there as well. They are deleted
// as soon as they are not needed any more, so this is less than all of them.
inline constexpr double ChunksDiskBytesPerCell = 84.0;
inline constexpr double FixedMemoryBytes = 64.0 * 1024 * 1024;

double requiredMemoryBytes(std::uint64_t cells);
double requiredDiskBytes(std::uint64_t cells, bool in_chunks);
// Memory the process can still take without swapping; 0 if unknown.
double availableMemoryBytes();
double availableDiskBytes(const QString &folder);

// Typical nanoseconds per cell of the steps, for a grid in memory and in chunks.
inline constexpr StepSeconds TypicalSpeed {400.0, 110.0, 80.0, 110.0, 70.0, 80.0, 50.0};
inline constexpr StepSeconds TypicalChunksSpeed {400.0, 330.0, 240.0, 400.0, 140.0, 240.0, 150.0};

// How fast this computer and its Map server are. Starts with typical values
// and learns from every finished calculation; kept in a small file.
class CalculationSpeed
{
public:
    explicit CalculationSpeed(const StepSeconds &typical) : rates(typical) {}
    void load(const QString &file_path);
    // Whether a calculation has been measured on this computer yet.
    bool measured() const;
    StepSeconds estimate(const CalculationSize &size) const;
    // Zero seconds: the step did not run and teaches nothing.
    void learn(const CalculationSize &size, const StepSeconds &seconds);

private:
    void save() const;

    mutable QMutex mutex;
    QString path;
    bool learned = false;
    // Nanoseconds per cell of a grid with ReferenceCells; for fetching, per
    // source sample.
    StepSeconds rates;
};
} // namespace Aowis::Hydrology::Internal

#endif

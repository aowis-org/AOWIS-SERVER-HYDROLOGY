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
// What finding the basins at the same time adds to it.
inline constexpr double BasinMemoryBytesPerCell = 20.0;
// All rasters of a terrain analysis, its waterway index and one rainfall scenario.
inline constexpr double DiskBytesPerCell = 58.0;
inline constexpr double FixedMemoryBytes = 64.0 * 1024 * 1024;

double requiredMemoryBytes(std::uint64_t cells);
double requiredDiskBytes(std::uint64_t cells);
// Memory the process can still take without swapping; 0 if unknown.
double availableMemoryBytes();
double availableDiskBytes(const QString &folder);

// How fast this computer and its Map server are. Starts with typical values
// and learns from every finished calculation; kept in a small file.
class CalculationSpeed
{
public:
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
    StepSeconds rates {400.0, 110.0, 80.0, 110.0, 70.0, 80.0, 50.0};
};
} // namespace Aowis::Hydrology::Internal

#endif

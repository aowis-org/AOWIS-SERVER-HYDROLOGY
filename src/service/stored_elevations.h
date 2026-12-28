#ifndef AOWIS_HYDROLOGY_STORED_ELEVATIONS_H
#define AOWIS_HYDROLOGY_STORED_ELEVATIONS_H

// Elevations of earlier analyses, for not asking Map for them again. Internal
// to the service, not installed.
#include <aowis/hydrology/terrain_source.h>

#include <QMutex>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace Aowis::Hydrology::Internal
{
// An elevation.f32 of an analysis on the native grid.
struct StoredElevations
{
    QString path;
    QString sha256;
    QString dataset;
    ElevationGrid grid; // geometry only
    std::uint32_t coarsening = 1;
    // Missing cells at sea were set to 0, so a 0 may not come from Map.
    bool has_filled_sea = false;
    // Keeps the file from being deleted while it is used.
    std::shared_ptr<const void> owner;

    std::uint64_t cells() const { return std::uint64_t(this->grid.columns) * this->grid.rows; }
    std::uint64_t bytes() const { return cells() * sizeof(float); }
};

// Whether the cells of both grids are the same places, as far as they overlap.
bool sameLattice(const StoredElevations &stored, const QString &dataset,
                 std::uint32_t coarsening, const ElevationGrid &grid);
// Whether the stored elevations have the same cells and more.
bool covers(const StoredElevations &stored, const StoredElevations &other);

// Copies elevations of the same places into the missing cells of a grid.
// intact() is asked before a file is read, and only if it has something to add.
// Unreadable files are passed over. Returns the number of copied cells.
std::uint64_t copyStoredElevations(std::vector<StoredElevations> sources, const QString &dataset,
                                   std::uint32_t coarsening, ElevationGrid &grid,
                                   const std::function<bool(const StoredElevations &)> &intact,
                                   const std::atomic<bool> &cancel_requested);

// Elevations no analysis needs any more, up to a limit on the disk. Those used
// longest ago go first.
class ElevationCache
{
public:
    ElevationCache(const QString &folder, std::uint64_t maximum_bytes);

    // Moves the file into the cache, unless it is there already or too large.
    void adopt(const StoredElevations &elevations);
    // Removes what these elevations contain as well.
    void removeCoveredBy(const StoredElevations &elevations);
    std::vector<StoredElevations> all() const;
    void markUsed(const QString &path);
    std::uint64_t bytes() const;
    // Removes entries until the cache is not larger than this.
    void shrinkTo(std::uint64_t maximum);

private:
    struct Entry;
    void removeCoveredByLocked(const StoredElevations &elevations);
    void shrinkLocked(std::uint64_t maximum);

    mutable QMutex mutex;
    QString folder;
    std::uint64_t maximum_bytes = 0;
    std::vector<std::shared_ptr<Entry>> entries; // least recently used first
};
} // namespace Aowis::Hydrology::Internal

#endif

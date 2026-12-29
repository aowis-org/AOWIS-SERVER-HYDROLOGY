#include "stored_elevations.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QSaveFile>
#include <QUuid>
#include <QtEndian>

#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology::Internal
{
namespace
{
// Where the first cell of the other grid lies, in cells of this one. Empty if
// their cells do not coincide.
struct Offset
{
    std::int64_t column = 0;
    std::int64_t row = 0;
};

std::optional<Offset> offsetOf(const ElevationGrid &other, const ElevationGrid &grid)
{
    const RasterGeometry &a = grid.geometry;
    const RasterGeometry &b = other.geometry;
    // Rounding may differ between requests; half a thousandth of a cell over
    // the whole grid cannot be another sample.
    constexpr double tolerance = 0.0005;
    if (a.horizontal_crs != b.horizontal_crs || a.vertical_datum != b.vertical_datum ||
        std::abs(a.pixel_width - b.pixel_width) * std::max(grid.columns, other.columns) >
            tolerance * a.pixel_width ||
        std::abs(a.pixel_height - b.pixel_height) * std::max(grid.rows, other.rows) >
            tolerance * a.pixel_height)
        return std::nullopt;
    const double column = (b.origin_x - a.origin_x) / a.pixel_width;
    const double row = (a.origin_y - b.origin_y) / a.pixel_height;
    if (!(std::abs(column - std::round(column)) <= tolerance &&
          std::abs(row - std::round(row)) <= tolerance))
        return std::nullopt;
    return Offset{std::int64_t(std::llround(column)), std::int64_t(std::llround(row))};
}

// The common cells of two grids, in cells of the grid.
struct Overlap
{
    std::int64_t first_column = 0, end_column = 0, first_row = 0, end_row = 0;
    std::int64_t columns() const { return std::max<std::int64_t>(0, this->end_column - this->first_column); }
    std::int64_t rows() const { return std::max<std::int64_t>(0, this->end_row - this->first_row); }
    std::int64_t cells() const { return columns() * rows(); }
};

Overlap overlapOf(const ElevationGrid &other, const Offset &offset, const ElevationGrid &grid)
{
    return {std::max<std::int64_t>(0, offset.column),
            std::min<std::int64_t>(grid.columns, offset.column + other.columns),
            std::max<std::int64_t>(0, offset.row),
            std::min<std::int64_t>(grid.rows, offset.row + other.rows)};
}

void checkStopped(const std::atomic<bool> &cancel_requested)
{
    if (cancel_requested.load()) throw std::runtime_error("Job canceled");
}

std::uint64_t copyOverlap(const StoredElevations &source, const Offset &offset,
                          const Overlap &overlap, ElevationGrid &grid,
                          const std::atomic<bool> &cancel_requested)
{
    QFile file(source.path);
    if (!file.open(QIODevice::ReadOnly) || std::uint64_t(file.size()) != source.bytes()) return 0;
    std::vector<quint32> line(std::size_t(overlap.columns()));
    const qint64 line_bytes = qint64(line.size() * sizeof(quint32));
    std::uint64_t copied = 0;
    for (std::int64_t row = overlap.first_row; row < overlap.end_row; ++row)
    {
        checkStopped(cancel_requested);
        const std::int64_t position = (row - offset.row) * source.grid.columns +
            overlap.first_column - offset.column;
        // What has been copied so far is right; the rest comes from Map.
        if (!file.seek(position * qint64(sizeof(quint32))) ||
            file.read(reinterpret_cast<char *>(line.data()), line_bytes) != line_bytes)
            return copied;
        float *target = grid.elevations_m.data() + row * grid.columns + overlap.first_column;
        for (std::size_t column = 0; column < line.size(); ++column)
        {
            const float elevation = std::bit_cast<float>(qFromLittleEndian(line[column]));
            if (std::isfinite(target[column]) || !std::isfinite(elevation) ||
                (source.has_filled_sea && elevation == 0.0f))
                continue;
            target[column] = elevation;
            ++copied;
        }
    }
    return copied;
}

bool somethingMissing(const ElevationGrid &grid, const Overlap &overlap)
{
    for (std::int64_t row = overlap.first_row; row < overlap.end_row; ++row)
    {
        const float *line = grid.elevations_m.data() + row * grid.columns;
        for (std::int64_t column = overlap.first_column; column < overlap.end_column; ++column)
            if (!std::isfinite(line[column])) return true;
    }
    return false;
}
} // namespace

bool sameLattice(const StoredElevations &stored, const QString &dataset,
                 std::uint32_t coarsening, const ElevationGrid &grid)
{
    return stored.dataset == dataset && stored.coarsening == coarsening &&
        offsetOf(stored.grid, grid).has_value();
}

bool covers(const StoredElevations &stored, const StoredElevations &other)
{
    if (stored.dataset != other.dataset || stored.coarsening != other.coarsening) return false;
    const std::optional<Offset> offset = offsetOf(stored.grid, other.grid);
    return offset && std::uint64_t(overlapOf(stored.grid, *offset, other.grid).cells()) == other.cells();
}

std::uint64_t copyStoredElevations(std::vector<StoredElevations> sources, const QString &dataset,
                                   std::uint32_t coarsening, ElevationGrid &grid,
                                   const std::function<bool(const StoredElevations &)> &intact,
                                   const std::atomic<bool> &cancel_requested)
{
    std::erase_if(sources, [&](const StoredElevations &source)
    {
        return !sameLattice(source, dataset, coarsening, grid);
    });
    const auto shared = [&grid](const StoredElevations &source)
    {
        return overlapOf(source.grid, *offsetOf(source.grid, grid), grid).cells();
    };
    std::stable_sort(sources.begin(), sources.end(),
        [&shared](const StoredElevations &left, const StoredElevations &right)
        { return shared(left) > shared(right); });
    std::uint64_t copied = 0;
    for (const StoredElevations &source : sources)
    {
        checkStopped(cancel_requested);
        const Offset offset = *offsetOf(source.grid, grid);
        const Overlap overlap = overlapOf(source.grid, offset, grid);
        if (overlap.cells() == 0 || !somethingMissing(grid, overlap) || !intact(source)) continue;
        copied += copyOverlap(source, offset, overlap, grid, cancel_requested);
    }
    return copied;
}

struct ElevationCache::Entry
{
    StoredElevations elevations;
    QString description; // path of the JSON file next to the raster
    std::atomic<bool> dropped {false};

    ~Entry()
    {
        if (!this->dropped.load()) return;
        QFile::remove(this->description);
        QFile::remove(this->elevations.path);
    }
};

ElevationCache::ElevationCache(const QString &folder, std::uint64_t maximum_bytes)
    : folder(folder), maximum_bytes(maximum_bytes)
{
    const QDir directory(folder);
    QStringList rasters = directory.entryList({QStringLiteral("*.f32")}, QDir::Files);
    for (const QString &name : directory.entryList({QStringLiteral("*.json")}, QDir::Files,
                                                   QDir::Time | QDir::Reversed))
    {
        const std::shared_ptr<Entry> entry = std::make_shared<Entry>();
        entry->description = directory.filePath(name);
        const QString raster = QFileInfo(name).completeBaseName() + QStringLiteral(".f32");
        StoredElevations &elevations = entry->elevations;
        elevations.path = directory.filePath(raster);
        QFile file(entry->description);
        const QJsonObject saved = file.open(QIODevice::ReadOnly) && file.size() < 65536
            ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
        file.close();
        const auto number = [&saved](const char *key)
        {
            return saved.value(QLatin1String(key)).toDouble();
        };
        elevations.dataset = saved.value(QStringLiteral("dataset")).toString();
        elevations.sha256 = saved.value(QStringLiteral("sha256")).toString();
        elevations.has_filled_sea = saved.value(QStringLiteral("has_filled_sea")).toBool(true);
        elevations.coarsening = std::uint32_t(number("grid_coarsening"));
        elevations.grid.columns = std::uint32_t(number("columns"));
        elevations.grid.rows = std::uint32_t(number("rows"));
        RasterGeometry &geometry = elevations.grid.geometry;
        geometry.origin_x = number("west");
        geometry.origin_y = number("north");
        geometry.pixel_width = number("step_lon_deg");
        geometry.pixel_height = number("step_lat_deg");
        geometry.vertical_datum = saved.value(QStringLiteral("vertical_datum")).toString() ==
            QStringLiteral("EGM2008") ? VerticalDatum::Egm2008 : VerticalDatum::Unknown;
        if (saved.value(QStringLiteral("format_version")).toInt() != 1 || elevations.cells() == 0 ||
            elevations.sha256.size() != 64 || !(geometry.pixel_width > 0.0) ||
            !(geometry.pixel_height > 0.0) ||
            QFileInfo(elevations.path).size() != qint64(elevations.bytes()))
        {
            entry->dropped = true;
            rasters.removeOne(raster);
            continue;
        }
        rasters.removeOne(raster);
        this->entries.push_back(entry);
    }
    // Moved here, but the server was stopped before it was described.
    for (const QString &raster : std::as_const(rasters)) QFile::remove(directory.filePath(raster));
    shrinkLocked(maximum_bytes);
}

void ElevationCache::adopt(const StoredElevations &elevations)
{
    // Without the file its drive is gone; do not create folders in its place.
    if (elevations.bytes() > this->maximum_bytes || elevations.sha256.isEmpty() ||
        !QFile::exists(elevations.path)) return;
    QMutexLocker locker(&this->mutex);
    for (const std::shared_ptr<Entry> &entry : this->entries)
        if (covers(entry->elevations, elevations)) return;
    const std::shared_ptr<Entry> added = std::make_shared<Entry>();
    const QString name = QUuid::createUuid().toString(QUuid::WithoutBraces);
    added->elevations = elevations;
    added->elevations.owner.reset();
    added->elevations.path = QDir(this->folder).filePath(name + QStringLiteral(".f32"));
    added->description = QDir(this->folder).filePath(name + QStringLiteral(".json"));
    if (!QDir().mkpath(this->folder) || !QFile::rename(elevations.path, added->elevations.path)) return;
    const RasterGeometry &geometry = elevations.grid.geometry;
    const QByteArray data = QJsonDocument(QJsonObject{
        {QStringLiteral("format_version"), 1},
        {QStringLiteral("dataset"), elevations.dataset},
        {QStringLiteral("sha256"), elevations.sha256},
        {QStringLiteral("has_filled_sea"), elevations.has_filled_sea},
        {QStringLiteral("grid_coarsening"), double(elevations.coarsening)},
        {QStringLiteral("columns"), double(elevations.grid.columns)},
        {QStringLiteral("rows"), double(elevations.grid.rows)},
        {QStringLiteral("west"), geometry.origin_x},
        {QStringLiteral("north"), geometry.origin_y},
        {QStringLiteral("step_lon_deg"), geometry.pixel_width},
        {QStringLiteral("step_lat_deg"), geometry.pixel_height},
        {QStringLiteral("vertical_datum"), geometry.vertical_datum == VerticalDatum::Egm2008
            ? QStringLiteral("EGM2008") : QStringLiteral("unknown")}
    }).toJson(QJsonDocument::Compact);
    QSaveFile file(added->description);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
    {
        added->dropped = true;
        return;
    }
    removeCoveredByLocked(added->elevations);
    this->entries.push_back(added);
    shrinkLocked(this->maximum_bytes);
}

void ElevationCache::removeCoveredBy(const StoredElevations &elevations)
{
    QMutexLocker locker(&this->mutex);
    removeCoveredByLocked(elevations);
}

void ElevationCache::removeCoveredByLocked(const StoredElevations &elevations)
{
    std::erase_if(this->entries, [&elevations](const std::shared_ptr<Entry> &entry)
    {
        if (!covers(elevations, entry->elevations)) return false;
        entry->dropped = true;
        return true;
    });
}

std::vector<StoredElevations> ElevationCache::all() const
{
    QMutexLocker locker(&this->mutex);
    std::vector<StoredElevations> result;
    for (const std::shared_ptr<Entry> &entry : this->entries)
    {
        result.push_back(entry->elevations);
        result.back().owner = entry;
    }
    return result;
}

void ElevationCache::markUsed(const QString &path)
{
    QMutexLocker locker(&this->mutex);
    const auto used = std::find_if(this->entries.begin(), this->entries.end(),
        [&path](const std::shared_ptr<Entry> &entry) { return entry->elevations.path == path; });
    if (used == this->entries.end()) return;
    // The time of the description gives the order after a restart.
    QFile file((*used)->description);
    if (file.open(QIODevice::ReadWrite))
        file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
    std::rotate(used, used + 1, this->entries.end());
}

std::uint64_t ElevationCache::bytes() const
{
    QMutexLocker locker(&this->mutex);
    std::uint64_t sum = 0;
    for (const std::shared_ptr<Entry> &entry : this->entries) sum += entry->elevations.bytes();
    return sum;
}

void ElevationCache::shrinkTo(std::uint64_t maximum)
{
    QMutexLocker locker(&this->mutex);
    shrinkLocked(maximum);
}

void ElevationCache::shrinkLocked(std::uint64_t maximum)
{
    std::uint64_t sum = 0;
    for (const std::shared_ptr<Entry> &entry : this->entries) sum += entry->elevations.bytes();
    std::size_t removed = 0;
    for (; removed < this->entries.size() && sum > maximum; ++removed)
    {
        sum -= this->entries[removed]->elevations.bytes();
        this->entries[removed]->dropped = true;
    }
    this->entries.erase(this->entries.begin(), this->entries.begin() + std::ptrdiff_t(removed));
}
} // namespace Aowis::Hydrology::Internal

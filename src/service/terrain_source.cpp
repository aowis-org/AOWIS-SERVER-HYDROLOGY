#include <aowis/hydrology/terrain_source.h>
#include "native_cell_elevations.h"

#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
#include <aowis/map/terrain_data.h>
#endif

#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrlQuery>
#include <QtEndian>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <vector>

namespace Aowis::Hydrology
{
namespace
{
using Clock = std::chrono::steady_clock;

QString precise(double value)
{
    return QString::number(value, 'g', 17);
}

double elapsedMs(const Clock::time_point &start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct TerrainPatch
{
    std::uint32_t row = 0;
    std::uint32_t column = 0;
    int rows = 0;
    int columns = 0;
};

TerrainPatch patchAt(const ElevationGrid &geometry, const int patch_size,
                     const std::uint32_t row, const std::uint32_t column)
{
    return {row, column,
            int(std::min<std::uint32_t>(std::uint32_t(patch_size), geometry.rows - row)),
            int(std::min<std::uint32_t>(std::uint32_t(patch_size), geometry.columns - column))};
}

void recordRequest(TerrainFetchMetrics *metrics, const double duration_ms,
                   const std::uint64_t response_bytes, const QString &transport,
                   const std::uint64_t issue_number)
{
    if (metrics == nullptr) return;
    if (metrics->patch_count == 0)
    {
        metrics->transport = transport;
        metrics->fastest_request_ms = duration_ms;
        metrics->slowest_request_ms = duration_ms;
    }
    else
    {
        metrics->fastest_request_ms = std::min(metrics->fastest_request_ms, duration_ms);
        metrics->slowest_request_ms = std::max(metrics->slowest_request_ms, duration_ms);
    }
    if (issue_number == 0)
        metrics->first_request_ms = duration_ms;
    ++metrics->patch_count;
    metrics->response_bytes += response_bytes;
    // Sum of individual request lifetimes. With concurrency this is not
    // elapsed wall time: several requests may overlap.
    metrics->map_request_ms += duration_ms;
}

// Native wire geometry reports sample centres. Hydrology's RasterGeometry
// stores outer cell edges. Keep this conversion at the Map boundary.
struct NativeWindow
{
    int columns = 0, rows = 0;
    double first_lon = 0.0, first_lat = 0.0, dx = 0.0, dy = 0.0;
    VerticalDatum datum = VerticalDatum::Unknown;
};

struct NativeReply
{
    NativeWindow window;
    qsizetype payload_offset = 0;
};

bool validNativeWindow(const NativeWindow &g)
{
    return g.columns >= 1 && g.columns <= 512 && g.rows >= 1 && g.rows <= 512 &&
        std::isfinite(g.first_lon) && std::isfinite(g.first_lat) &&
        g.first_lon >= -180.0 && g.first_lon <= 180.0 &&
        g.first_lat >= -90.0 && g.first_lat <= 90.0 &&
        std::isfinite(g.dx) && std::isfinite(g.dy) && g.dx > 0.0 && g.dy > 0.0 &&
        g.dx <= 1.0 && g.dy <= 1.0 &&
        g.first_lon + (g.columns - 1) * g.dx <= 180.0 &&
        g.first_lat - (g.rows - 1) * g.dy >= -90.0;
}

NativeReply parseNativeReply(const QByteArray &bytes, const QString &dataset)
{
    if (bytes.size() < 4)
        throw std::runtime_error("Map native DEM response has no metadata length");
    const quint32 header_size = qFromLittleEndian<quint32>(bytes.constData());
    if (header_size == 0 || header_size > 4096 || bytes.size() < 4 + qsizetype(header_size))
        throw std::runtime_error("Map native DEM response has invalid metadata length");
    const QJsonDocument document = QJsonDocument::fromJson(bytes.mid(4, header_size));
    const QJsonObject metadata = document.object();
    const auto number = [&](const char *key) {
        return metadata.value(QString::fromLatin1(key)).toDouble(
            std::numeric_limits<double>::quiet_NaN());
    };
    const double columns = number("columns"), rows = number("rows");
    if (!document.isObject() || metadata.value(QStringLiteral("dataset")).toString() != dataset ||
        metadata.value(QStringLiteral("horizontal_crs")).toString() != QStringLiteral("EPSG:4326") ||
        metadata.value(QStringLiteral("nodata")).toString() != QStringLiteral("NaN") ||
        !(columns >= 1 && columns <= 512 && columns == std::floor(columns)) ||
        !(rows >= 1 && rows <= 512 && rows == std::floor(rows)))
        throw std::runtime_error("Map native DEM response has invalid grid metadata");
    const QString datum = metadata.value(QStringLiteral("vertical_datum")).toString();
    if ((datum != QStringLiteral("egm2008") && datum != QStringLiteral("unknown")) ||
        (dataset == QStringLiteral("copernicus-glo30") && datum != QStringLiteral("egm2008")))
        throw std::runtime_error("Map native DEM response has unsupported vertical datum");
    const NativeWindow window{int(columns), int(rows), number("first_longitude_deg"),
        number("first_latitude_deg"), number("step_lon_deg"), number("step_lat_deg"),
        datum == QStringLiteral("egm2008") ? VerticalDatum::Egm2008 : VerticalDatum::Unknown};
    const qsizetype offset = 4 + qsizetype(header_size);
    if (!validNativeWindow(window) ||
        bytes.size() != offset + qsizetype(window.columns) * window.rows * 4)
        throw std::runtime_error("Map native DEM window has invalid geometry or payload size");
    return {window, offset};
}

bool matchingNativePatch(const NativeWindow &g, const ElevationGrid &grid,
                         const TerrainPatch &patch)
{
    const auto centre = pixelCentre(grid.geometry, patch.column, patch.row);
    // Allow only floating point coordinate roundoff, not a phase shift.
    const auto close = [](double a, double b, double step) {
        return std::abs(a - b) <= step * 1e-7;
    };
    return validNativeWindow(g) && g.columns == patch.columns && g.rows == patch.rows &&
        g.datum == grid.geometry.vertical_datum &&
        close(g.dx, grid.geometry.pixel_width, grid.geometry.pixel_width) &&
        close(g.dy, grid.geometry.pixel_height, grid.geometry.pixel_height) &&
        close(g.first_lon, centre.x, grid.geometry.pixel_width) &&
        close(g.first_lat, centre.y, grid.geometry.pixel_height);
}

TerrainBounds patchBounds(const ElevationGrid &geometry, const TerrainPatch &patch, bool native)
{
    const double dx = geometry.geometry.pixel_width, dy = geometry.geometry.pixel_height;
    const double west = geometry.geometry.origin_x + patch.column * dx;
    const double north = geometry.geometry.origin_y - patch.row * dy;
    // In native mode request strictly inside the outermost sample footprints;
    // Map snaps them outward. This avoids duplicate cells at patch boundaries
    // caused by floating point roundoff.
    const double inset_x = native ? 0.25 * dx : 0.0;
    const double inset_y = native ? 0.25 * dy : 0.0;
    return {west + inset_x, north - patch.rows * dy + inset_y,
        west + patch.columns * dx - inset_x, north - inset_y};
}

#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
Aowis::Map::TerrainAnalysisGridResult localNativeWindow(const SourceConfig &source,
    const TerrainBounds &bounds, const QString &dataset)
{
    Aowis::Map::TerrainAnalysisGridRequest request;
    request.dataset = dataset;
    request.bounds = {bounds.west, bounds.south, bounds.east, bounds.north};
    request.columns = request.rows = 512;
    request.native_aligned = true;
    auto result = source.local_map->analysisGrid(request);
    if (result.status != Aowis::Map::TerrainProviderFetchStatus::Ready ||
        !result.native_geometry.has_value())
        throw std::runtime_error(QStringLiteral("Map native DEM request failed: %1")
            .arg(result.error_message).toStdString());
    if (dataset == QStringLiteral("copernicus-glo30") &&
        result.vertical_datum != Aowis::Map::TerrainVerticalDatum::Egm2008)
        throw std::runtime_error("Map native DEM response has unsupported vertical datum");
    return result;
}

NativeWindow localNativeGeometry(const Aowis::Map::TerrainAnalysisGridResult &result)
{
    const auto &g = *result.native_geometry;
    if (result.vertical_datum != Aowis::Map::TerrainVerticalDatum::Egm2008 &&
        result.vertical_datum != Aowis::Map::TerrainVerticalDatum::Unknown)
        throw std::runtime_error("Map native DEM response has unsupported vertical datum");
    const auto datum = result.vertical_datum == Aowis::Map::TerrainVerticalDatum::Egm2008
        ? VerticalDatum::Egm2008 : VerticalDatum::Unknown;
    NativeWindow native{g.columns, g.rows, g.first_longitude_deg, g.first_latitude_deg,
        g.step_lon_deg, g.step_lat_deg, datum};
    if (!validNativeWindow(native) || result.elevations_m.size() != g.columns * g.rows)
        throw std::runtime_error("Map native DEM window has invalid geometry or payload size");
    return native;
}
#endif

void copyRemotePatch(ElevationGrid &grid, const TerrainPatch &patch, const QByteArray &bytes,
                     qsizetype payload_offset = 0)
{
    for (int local_row = 0; local_row < patch.rows; ++local_row)
    {
        const std::size_t target = std::size_t(patch.row + std::uint32_t(local_row)) *
            grid.columns + patch.column;
        for (int local_col = 0; local_col < patch.columns; ++local_col)
        {
            const qsizetype offset =
                payload_offset + (qsizetype(local_row) * patch.columns + local_col) * 4;
            const quint32 bits = qFromLittleEndian<quint32>(bytes.constData() + offset);
            float elevation = 0.0f;
            static_assert(sizeof(bits) == sizeof(elevation));
            std::memcpy(&elevation, &bits, sizeof(bits));
            grid.elevations_m[target + std::size_t(local_col)] = elevation;
        }
    }
}

QNetworkRequest makeRemoteRequest(const SourceConfig &source, const QString &dataset,
                                  const TerrainBounds &bounds, int columns, int rows, bool native)
{
    // QUrl::resolved() replaces the last path segment of a base without a
    // trailing slash ("http://host/map" -> "http://host/terrain/..."), which
    // silently drops a reverse-proxy mount prefix. Treat the base as a folder.
    QUrl base = source.map_url;
    if (!base.path().endsWith(QLatin1Char('/')))
        base.setPath(base.path() + QLatin1Char('/'));
    QUrl endpoint = base.resolved(QUrl(native ? QStringLiteral("terrain/v1/native/grid")
                                               : QStringLiteral("terrain/v1/analysis/grid")));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("dataset"), dataset);
    query.addQueryItem(QStringLiteral("west"), precise(bounds.west));
    query.addQueryItem(QStringLiteral("south"), precise(bounds.south));
    query.addQueryItem(QStringLiteral("east"), precise(bounds.east));
    query.addQueryItem(QStringLiteral("north"), precise(bounds.north));
    if (!native)
    {
        query.addQueryItem(QStringLiteral("columns"), QString::number(columns));
        query.addQueryItem(QStringLiteral("rows"), QString::number(rows));
    }
    endpoint.setQuery(query);

    QNetworkRequest request(endpoint);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    request.setTransferTimeout(source.request_timeout_ms);
    if (!source.map_read_api_key.isEmpty())
        request.setRawHeader("X-API-Key", source.map_read_api_key);
    return request;
}

void readRemoteTerrain(const SourceConfig &source, ElevationGrid &grid,
                       const QString &dataset, const std::atomic<bool> &cancel_requested,
                       TerrainFetchMetrics *metrics, bool native)
{
    // All replies, the event loop, and the network manager remain in the same
    // Hydrology worker thread. No Qt object is shared between jobs.
    QNetworkAccessManager manager;
    QEventLoop wait;
    QTimer cancellation_timer;
    cancellation_timer.setInterval(20);
    QString failure;
    std::vector<QNetworkReply *> active;
    active.reserve(std::size_t(source.max_concurrent_requests));
    std::uint32_t next_row = 0;
    std::uint32_t next_column = 0;
    std::uint64_t issued = 0;
    Clock::time_point first_issued{};
    Clock::time_point last_finished{};

    const auto hasMore = [&]() { return next_row < grid.rows; };
    const auto nextPatch = [&]()
    {
        const TerrainPatch patch = patchAt(grid, source.patch_size, next_row, next_column);
        next_column += std::uint32_t(source.patch_size);
        if (next_column >= grid.columns)
        {
            next_column = 0;
            next_row += std::uint32_t(source.patch_size);
        }
        return patch;
    };
    std::function<void()> dispatch;
    dispatch = [&]()
    {
        while (failure.isEmpty() && !cancel_requested.load() && hasMore() &&
               active.size() < std::size_t(source.max_concurrent_requests))
        {
            const TerrainPatch patch = nextPatch();
            const QNetworkRequest request = makeRemoteRequest(source, dataset, patchBounds(grid, patch, native),
                patch.columns, patch.rows, native);
            const Clock::time_point started = Clock::now();
            QNetworkReply *reply = manager.get(request);
            // A hard deadline is required in addition to Qt's transfer
            // timeout (which may reset when data continues arriving).
            QTimer *hard_timeout = new QTimer(reply);
            hard_timeout->setSingleShot(true);
            QObject::connect(hard_timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
            hard_timeout->start(source.request_timeout_ms);
            const std::uint64_t issue_number = issued++;
            if (issue_number == 0)
                first_issued = started;
            active.push_back(reply);
            if (metrics != nullptr)
                metrics->peak_in_flight = std::max(metrics->peak_in_flight,
                                                  int(active.size()));
            const auto finish = [&, reply, hard_timeout, started, patch, issue_number]()
            {
                if (std::find(active.begin(), active.end(), reply) == active.end())
                    return;
                hard_timeout->stop();
                const double request_ms = elapsedMs(started);
                last_finished = Clock::now();
                active.erase(std::remove(active.begin(), active.end(), reply), active.end());
                if (failure.isEmpty() && !cancel_requested.load())
                {
                    const int status = reply->attribute(
                        QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    const QString mime = reply->header(
                        QNetworkRequest::ContentTypeHeader).toString();
                    const QNetworkReply::NetworkError error = reply->error();
                    const QString error_message = reply->errorString();
                    const QByteArray bytes = reply->readAll();
                    if (error != QNetworkReply::NoError || status != 200)
                        failure = QStringLiteral("Map terrain grid request failed (HTTP %1): %2 %3")
                            .arg(status).arg(error_message)
                            .arg(QString::fromUtf8(bytes.left(400)));
                    else if (!mime.startsWith(native ? QStringLiteral("application/vnd.aowis.native-dem-v1")
                                                      : QStringLiteral("application/vnd.aowis.dem-f32le")))
                        failure = QStringLiteral("Map returned an unexpected DEM response content type");
                    else
                    {
                        try
                        {
                            qsizetype offset = 0;
                            if (native)
                            {
                                const NativeReply result = parseNativeReply(bytes, dataset);
                                if (!matchingNativePatch(result.window, grid, patch))
                                    throw std::runtime_error("Map native DEM patch does not match the analysis grid (different spacing or alignment)");
                                offset = result.payload_offset;
                            }
                            else if (bytes.size() != qsizetype(patch.columns) * patch.rows * 4)
                                throw std::runtime_error("Map returned a truncated or oversized DEM patch");
                            recordRequest(metrics, request_ms, std::uint64_t(bytes.size()),
                                          QStringLiteral("map_http"), issue_number);
                            const Clock::time_point copy_started = Clock::now();
                            copyRemotePatch(grid, patch, bytes, offset);
                            if (metrics != nullptr)
                                metrics->raster_copy_ms += elapsedMs(copy_started);
                        }
                        catch (const std::exception &error)
                        {
                            failure = QString::fromUtf8(error.what());
                        }
                    }
                }
                reply->deleteLater();
                if (failure.isEmpty() && !cancel_requested.load())
                {
                    dispatch();
                    if (active.empty() && !hasMore())
                        wait.quit();
                }
                else
                    wait.quit();
            };
            QObject::connect(reply, &QNetworkReply::finished, &wait, finish);
            // Qt HTTP replies are normally asynchronous. Handle a reply that
            // was already completed (e.g. by a synchronous network backend).
            if (reply->isFinished())
                QTimer::singleShot(0, &wait, finish);
        }
    };

    QObject::connect(&cancellation_timer, &QTimer::timeout, &wait, [&]()
    {
        if (cancel_requested.load())
            wait.quit();
    });
    if (cancel_requested.load())
        throw std::runtime_error("Job canceled");
    dispatch();
    if (!active.empty() && failure.isEmpty() && !cancel_requested.load())
    {
        cancellation_timer.start();
        wait.exec();
        cancellation_timer.stop();
    }
    // Abort any outstanding operations before the manager or its replies are
    // destroyed; late completion slots must not issue additional patches.
    if (cancel_requested.load())
        failure = QStringLiteral("Job canceled");
    if (!failure.isEmpty())
    {
        // Prevent synchronous abort() completions from running the scheduler.
        const QString saved_failure = failure;
        for (QNetworkReply *reply : active)
            QObject::disconnect(reply, nullptr, &wait, nullptr);
        for (QNetworkReply *reply : active)
            reply->abort();
        throw std::runtime_error(saved_failure.toStdString());
    }
    if (metrics != nullptr && issued > 0)
        metrics->map_request_wall_ms = std::chrono::duration<double, std::milli>(
            last_finished - first_issued).count();
}
}

ElevationGrid resolveNativeTerrainGeometry(const SourceConfig &source,
    const TerrainBounds &bounds, const QString &dataset, std::uint64_t maximum_cells,
    const std::atomic<bool> &cancel_requested)
{
    if (cancel_requested.load())
        throw std::runtime_error("Job canceled");
    if (!std::isfinite(bounds.west) || !std::isfinite(bounds.east) ||
        !std::isfinite(bounds.south) || !std::isfinite(bounds.north) ||
        bounds.west < -180.0 || bounds.east > 180.0 || bounds.west >= bounds.east ||
        bounds.south < -85.0 || bounds.north > 85.0 || bounds.south >= bounds.north)
        throw std::invalid_argument("Invalid native DEM bounds");
    // A small request near the centre is sufficient to discover the source
    // spacing and phase. Every subsequent patch validates that same lattice.
    const double lon = (bounds.west + bounds.east) * 0.5;
    const double lat = (bounds.south + bounds.north) * 0.5;
    const double hx = std::min(1e-6, (bounds.east - bounds.west) * 0.25);
    const double hy = std::min(1e-6, (bounds.north - bounds.south) * 0.25);
    const TerrainBounds probe{lon - hx, lat - hy, lon + hx, lat + hy};
    NativeWindow native;
#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
    if (source.local_map != nullptr)
        native = localNativeGeometry(localNativeWindow(source, probe, dataset));
    else
#endif
    {
        QNetworkAccessManager manager;
        QNetworkReply *reply = manager.get(makeRemoteRequest(source, dataset, probe, 0, 0, true));
        QEventLoop wait;
        QTimer hard_timeout;
        hard_timeout.setSingleShot(true);
        QObject::connect(&hard_timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
        hard_timeout.start(source.request_timeout_ms);
        QTimer cancellation_timer;
        cancellation_timer.setInterval(20);
        QObject::connect(&cancellation_timer, &QTimer::timeout, reply, [&]() {
            if (cancel_requested.load()) reply->abort();
        });
        QObject::connect(reply, &QNetworkReply::finished, &wait, &QEventLoop::quit);
        cancellation_timer.start();
        if (!reply->isFinished()) wait.exec();
        cancellation_timer.stop();
        hard_timeout.stop();
        if (cancel_requested.load()) throw std::runtime_error("Job canceled");
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray bytes = reply->readAll();
        if (reply->error() != QNetworkReply::NoError || status != 200)
            throw std::runtime_error(QStringLiteral("Map native geometry request failed (HTTP %1): %2 %3")
                .arg(status).arg(reply->errorString()).arg(QString::fromUtf8(bytes.left(400))).toStdString());
        if (!reply->header(QNetworkRequest::ContentTypeHeader).toString().startsWith(
            QStringLiteral("application/vnd.aowis.native-dem-v1")))
            throw std::runtime_error("Map native geometry request returned unexpected content type");
        native = parseNativeReply(bytes, dataset).window;
    }
    if (cancel_requested.load()) throw std::runtime_error("Job canceled");

    // Grid indices relative to the authoritative probe centre. The native
    // sample vertices are the corners of the overlapping terrain quads.
    const auto first = [](double value) { return std::floor(value + 1e-8); };
    const auto end = [](double value) { return std::ceil(value - 1e-8); };
    const double x0 = first((bounds.west - native.first_lon) / native.dx);
    const double x1 = end((bounds.east - native.first_lon) / native.dx);
    const double y0 = first((native.first_lat - bounds.north) / native.dy);
    const double y1 = end((native.first_lat - bounds.south) / native.dy);
    const double cols = x1 - x0, rows = y1 - y0;
    if (!(cols >= 2 && cols <= 100000 && rows >= 2 && rows <= 100000) ||
        cols * rows > double(maximum_cells))
        throw std::runtime_error("Native analysis exceeds configured cell limit or is too small");
    ElevationGrid grid;
    grid.columns = std::uint32_t(cols);
    grid.rows = std::uint32_t(rows);
    grid.geometry.horizontal_crs = HorizontalCrs::Wgs84Geographic;
    grid.geometry.vertical_datum = native.datum;
    grid.geometry.pixel_width = native.dx;
    grid.geometry.pixel_height = native.dy;
    grid.geometry.origin_x = native.first_lon + x0 * native.dx;
    grid.geometry.origin_y = native.first_lat - y0 * native.dy;
    validateRasterGeometry(grid.geometry, grid.columns, grid.rows);
    return grid;
}

static ElevationGrid readTerrainSamples(const SourceConfig &source, const ElevationGrid &geometry,
                          const QString &dataset, const std::atomic<bool> &cancel_requested,
                          TerrainFetchMetrics *metrics, bool native_aligned)
{
    if (metrics != nullptr)
        *metrics = TerrainFetchMetrics{};
    if (geometry.geometry.horizontal_crs != HorizontalCrs::Wgs84Geographic)
        throw std::invalid_argument("Map terrain patch interface currently requires EPSG:4326");
    if (source.patch_size < 1 || source.patch_size > 512)
        throw std::invalid_argument("Source patch size must be in range 1..512");
    if (source.max_concurrent_requests < 1 || source.max_concurrent_requests > 4)
        throw std::invalid_argument("Map maximum concurrent requests must be in range 1..4");
    const std::uint64_t cells = std::uint64_t(geometry.columns) * geometry.rows;
    if (cells == 0 || cells > std::uint64_t(std::numeric_limits<int>::max()))
        throw std::invalid_argument("DEM grid too large for this job");
    ElevationGrid grid = geometry;
    grid.elevations_m.assign(std::size_t(cells), std::numeric_limits<float>::quiet_NaN());

#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
    if (source.local_map != nullptr)
    {
        // The borrowed Map instance may have its own thread-affinity and
        // synchronization constraints. Keep its existing sequential contract.
        std::uint64_t issued = 0;
        for (std::uint32_t row = 0; row < geometry.rows;
             row += std::uint32_t(source.patch_size))
            for (std::uint32_t column = 0; column < geometry.columns;
                 column += std::uint32_t(source.patch_size))
            {
                if (cancel_requested.load())
                    throw std::runtime_error("Job canceled");
                const TerrainPatch patch = patchAt(geometry, source.patch_size, row, column);
                const TerrainBounds bounds = patchBounds(geometry, patch, native_aligned);
                const Clock::time_point request_started = Clock::now();
                Aowis::Map::TerrainAnalysisGridResult result;
                if (native_aligned)
                {
                    result = localNativeWindow(source, bounds, dataset);
                    if (!matchingNativePatch(localNativeGeometry(result), geometry, patch))
                        throw std::runtime_error("Map native DEM patch does not match the analysis grid");
                }
                else
                {
                    Aowis::Map::TerrainAnalysisGridRequest request;
                    request.dataset = dataset;
                    request.bounds = {bounds.west, bounds.south, bounds.east, bounds.north};
                    request.columns = patch.columns;
                    request.rows = patch.rows;
                    result = source.local_map->analysisGrid(request);
                    if (result.status != Aowis::Map::TerrainProviderFetchStatus::Ready ||
                        result.elevations_m.size() != patch.columns * patch.rows)
                        throw std::runtime_error(result.error_message.toStdString());
                }
                const double request_ms = elapsedMs(request_started);
                recordRequest(metrics, request_ms,
                    std::uint64_t(patch.columns) * std::uint64_t(patch.rows) * sizeof(float),
                    QStringLiteral("map_in_process"), issued++);
                const Clock::time_point copy_started = Clock::now();
                for (int local_row = 0; local_row < patch.rows; ++local_row)
                {
                    const std::size_t start = std::size_t(row + std::uint32_t(local_row)) *
                        geometry.columns + column;
                    for (int local_col = 0; local_col < patch.columns; ++local_col)
                        grid.elevations_m[start + std::size_t(local_col)] =
                            result.elevations_m[local_row * patch.columns + local_col];
                }
                if (metrics != nullptr)
                {
                    metrics->raster_copy_ms += elapsedMs(copy_started);
                    metrics->map_request_wall_ms += request_ms;
                    metrics->peak_in_flight = 1;
                }
            }
        return grid;
    }
#endif
    readRemoteTerrain(source, grid, dataset, cancel_requested, metrics, native_aligned);
    return grid;
}

ElevationGrid readTerrain(const SourceConfig &source, const ElevationGrid &geometry,
                          const QString &dataset, const std::atomic<bool> &cancel_requested,
                          TerrainFetchMetrics *metrics, bool native_aligned)
{
    if (!native_aligned)
        return readTerrainSamples(source, geometry, dataset, cancel_requested, metrics, false);

    // Fetch the original corner samples, including the eastern and southern
    // vertex edges. The Map transport still addresses source sample centres;
    // only this temporary acquisition geometry uses half-step footprints.
    if (geometry.columns == 0 || geometry.rows == 0 ||
        geometry.columns >= std::uint32_t(std::numeric_limits<int>::max()) ||
        geometry.rows >= std::uint32_t(std::numeric_limits<int>::max()))
        throw std::invalid_argument("Invalid native DEM cell dimensions");
    ElevationGrid vertices;
    vertices.columns = geometry.columns + 1;
    vertices.rows = geometry.rows + 1;
    vertices.geometry = geometry.geometry;
    vertices.geometry.origin_x -= vertices.geometry.pixel_width * 0.5;
    vertices.geometry.origin_y += vertices.geometry.pixel_height * 0.5;
    auto grid = readTerrainSamples(source, vertices, dataset, cancel_requested, metrics, true);
    Detail::nativeCellElevations(grid.elevations_m, geometry.columns, geometry.rows, cancel_requested);
    grid.columns = geometry.columns;
    grid.rows = geometry.rows;
    grid.geometry = geometry.geometry;
    return grid;
}

} // namespace Aowis::Hydrology

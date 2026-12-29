#include <aowis/hydrology/geometry.h>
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
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

namespace Aowis::Hydrology
{
namespace
{
using Clock = std::chrono::steady_clock;

constexpr int MaximumPatchAttempts = 4;

QString precise(double value)
{
    return QString::number(value, 'g', 17);
}

double elapsedMs(const Clock::time_point &start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// The source samples to fetch and, for a coarser analysis, the grid they are
// averaged into. Without coarsening both have the same geometry.
struct FetchPlan
{
    ElevationGrid source; // geometry only
    std::uint32_t coarsening = 1;
    std::uint32_t patch_size = 0; // a multiple of coarsening
};

FetchPlan fetchPlan(const ElevationGrid &grid, int patch_size, std::uint32_t coarsening)
{
    FetchPlan plan;
    plan.source.geometry = grid.geometry;
    plan.source.geometry.pixel_width /= coarsening;
    plan.source.geometry.pixel_height /= coarsening;
    plan.source.columns = grid.columns * coarsening;
    plan.source.rows = grid.rows * coarsening;
    plan.coarsening = coarsening;
    plan.patch_size = std::max(1U, std::uint32_t(patch_size) / coarsening) * coarsening;
    return plan;
}

struct TerrainPatch
{
    std::uint32_t row = 0;
    std::uint32_t column = 0;
    int rows = 0;
    int columns = 0;
};

TerrainPatch patchAt(const ElevationGrid &geometry, const std::uint32_t patch_size,
                     const std::uint32_t row, const std::uint32_t column)
{
    return {row, column,
            int(std::min(patch_size, geometry.rows - row)),
            int(std::min(patch_size, geometry.columns - column))};
}

// Numbers of the patches, row by row, that have a missing cell.
std::vector<std::uint64_t> missingPatches(const ElevationGrid &grid, const FetchPlan &plan)
{
    const std::uint32_t side = plan.patch_size / plan.coarsening; // in cells
    const std::uint32_t patch_rows = (grid.rows - 1) / side + 1;
    const std::uint32_t patch_columns = (grid.columns - 1) / side + 1;
    std::vector<std::uint64_t> missing;
    const auto complete = [&](std::uint32_t patch_row, std::uint32_t patch_column)
    {
        const std::uint32_t end_row = std::min(grid.rows, (patch_row + 1) * side);
        const std::uint32_t first_column = patch_column * side;
        const std::uint32_t end_column = std::min(grid.columns, first_column + side);
        for (std::uint32_t row = patch_row * side; row < end_row; ++row)
        {
            const float *cells = grid.elevations_m.data() + std::size_t(row) * grid.columns;
            if (!std::all_of(cells + first_column, cells + end_column,
                             [](float elevation) { return std::isfinite(elevation); }))
                return false;
        }
        return true;
    };
    for (std::uint32_t row = 0; row < patch_rows; ++row)
        for (std::uint32_t column = 0; column < patch_columns; ++column)
            if (!complete(row, column))
                missing.push_back(std::uint64_t(row) * patch_columns + column);
    return missing;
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

bool otherSpacing(const NativeWindow &g, const ElevationGrid &grid)
{
    const auto differs = [](double a, double b) { return std::abs(a - b) > b * 1e-6; };
    return differs(g.dx, grid.geometry.pixel_width) || differs(g.dy, grid.geometry.pixel_height);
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
using MapStatus = Aowis::Map::TerrainProviderFetchStatus;

// Downloads what Map does not have yet, which can be canceled, and reads the
// window. Downloads that fail for a passing reason are repeated a few times.
Aowis::Map::TerrainAnalysisGridResult localWindow(const SourceConfig &source,
    const Aowis::Map::TerrainAnalysisGridRequest &request, const std::atomic<bool> &cancel_requested,
    std::mutex &downloads)
{
    // One at a time: neighbouring windows need the same large source files.
    std::unique_lock<std::mutex> downloading(downloads);
    // Map only reads the flag, and only until the call returns.
    const std::shared_ptr<std::atomic_bool> cancel(
        const_cast<std::atomic<bool> *>(&cancel_requested), [](std::atomic_bool *) {});
    Aowis::Map::TerrainProviderFetchResult acquired;
    for (int attempt = 1; ; ++attempt)
    {
        acquired = source.local_map->acquireGridSources(request, cancel);
        if (cancel_requested.load())
            throw std::runtime_error("Job canceled");
        // Map cancels by itself when its settings change.
        const bool passing = acquired.status == MapStatus::NetworkError ||
            acquired.status == MapStatus::Cancelled;
        if (!passing || attempt == MaximumPatchAttempts)
            break;
        const Clock::time_point retry = Clock::now() + std::chrono::milliseconds(250 << attempt);
        while (Clock::now() < retry && !cancel_requested.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (acquired.status == MapStatus::Ready)
    {
        downloading.unlock();
        return source.local_map->analysisGrid(request, false);
    }
    Aowis::Map::TerrainAnalysisGridResult failed;
    failed.status = acquired.status;
    failed.error_message = acquired.error_message;
    return failed;
}

[[noreturn]] void localFailure(const SourceConfig &source,
    const Aowis::Map::TerrainAnalysisGridResult &result)
{
    if (result.status == MapStatus::SourceUnavailable &&
        !source.local_map->cascadeConfig().allow_direct_fetch)
        throw std::runtime_error("The elevation data of this area is not stored here, and "
                                 "downloading it is turned off in the map settings");
    throw std::runtime_error(QStringLiteral("Map terrain grid request failed: %1")
        .arg(result.error_message).toStdString());
}

Aowis::Map::TerrainAnalysisGridResult localNativeWindow(const SourceConfig &source,
    const TerrainBounds &bounds, const QString &dataset, const std::atomic<bool> &cancel_requested,
    std::mutex &downloads)
{
    Aowis::Map::TerrainAnalysisGridRequest request;
    request.dataset = dataset;
    request.bounds = {bounds.west, bounds.south, bounds.east, bounds.north};
    request.columns = request.rows = 512;
    request.native_aligned = true;
    return localWindow(source, request, cancel_requested, downloads);
}

NativeWindow localNativeGeometry(const SourceConfig &source,
    const Aowis::Map::TerrainAnalysisGridResult &result)
{
    if (result.status != MapStatus::Ready || !result.native_geometry.has_value())
        localFailure(source, result);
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

// sample(row, column) returns an elevation of the patch.
template <typename Sample>
void storePatch(ElevationGrid &grid, const TerrainPatch &patch, std::uint32_t coarsening,
                const Sample &sample)
{
    const int step = int(coarsening);
    for (int row = 0; row < patch.rows; row += step)
    {
        float *target = grid.elevations_m.data() +
            std::size_t((patch.row + std::uint32_t(row)) / coarsening) * grid.columns +
            patch.column / coarsening;
        if (step == 1)
        {
            for (int column = 0; column < patch.columns; ++column)
                target[column] = sample(row, column);
            continue;
        }
        for (int column = 0; column < patch.columns; column += step)
        {
            // Missing samples do not count; without any the cell is missing.
            double sum = 0.0;
            int count = 0;
            for (int y = row; y < row + step; ++y)
                for (int x = column; x < column + step; ++x)
                {
                    const float elevation = sample(y, x);
                    if (!std::isfinite(elevation)) continue;
                    sum += elevation;
                    ++count;
                }
            target[column / step] = count > 0 ? float(sum / count)
                                              : std::numeric_limits<float>::quiet_NaN();
        }
    }
}

void storeRemotePatch(ElevationGrid &grid, const TerrainPatch &patch, std::uint32_t coarsening,
                      const QByteArray &bytes, qsizetype payload_offset)
{
    const char *payload = bytes.constData() + payload_offset;
    storePatch(grid, patch, coarsening, [payload, &patch](int row, int column)
    {
        const quint32 bits = qFromLittleEndian<quint32>(
            payload + (qsizetype(row) * patch.columns + column) * 4);
        float elevation = 0.0f;
        static_assert(sizeof(bits) == sizeof(elevation));
        std::memcpy(&elevation, &bits, sizeof(bits));
        return elevation;
    });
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

// A patch together with how it was asked for so far.
struct PatchRequest
{
    TerrainPatch patch;
    bool native = false;
    int attempts = 0;
};

// Nothing wrong with the request itself: worth asking again.
bool passingFailure(int status, QNetworkReply::NetworkError error)
{
    if (status != 0) return status == 429 || status == 502 || status == 503 || status == 504;
    return error == QNetworkReply::RemoteHostClosedError ||
        error == QNetworkReply::TemporaryNetworkFailureError;
}

void readRemoteTerrain(const SourceConfig &source, ElevationGrid &grid,
                       const QString &dataset, const std::atomic<bool> &cancel_requested,
                       TerrainFetchMetrics *metrics, bool native, std::uint32_t coarsening,
                       std::atomic<double> *finished_fraction)
{
    // All replies, the event loop, and the network manager remain in the same
    // Hydrology worker thread. No Qt object is shared between jobs.
    QNetworkAccessManager manager;
    QEventLoop wait;
    QTimer cancellation_timer;
    cancellation_timer.setInterval(20);
    const FetchPlan plan = fetchPlan(grid, source.patch_size, coarsening);
    const std::uint32_t patch_rows = (plan.source.rows - 1) / plan.patch_size + 1;
    const std::uint32_t patch_columns = (plan.source.columns - 1) / plan.patch_size + 1;
    const std::vector<std::uint64_t> wanted = missingPatches(grid, plan);
    const std::uint64_t patch_count = wanted.size();
    std::uint64_t next_patch = 0; // position in wanted
    std::uint64_t finished = 0;
    // Rows of patches known to have another sample spacing.
    std::vector<bool> other_spacing(patch_rows, false);
    std::vector<PatchRequest> repeats;
    int waiting_repeats = 0;
    QString failure;
    std::vector<QNetworkReply *> active;
    active.reserve(std::size_t(source.max_concurrent_requests));
    std::uint64_t issued = 0;
    Clock::time_point first_issued{};
    Clock::time_point last_finished{};

    const auto nextRequest = [&]()
    {
        if (!repeats.empty())
        {
            const PatchRequest repeat = repeats.back();
            repeats.pop_back();
            return repeat;
        }
        const std::uint64_t patch = wanted[std::size_t(next_patch++)];
        const std::uint32_t row = std::uint32_t(patch / patch_columns);
        const std::uint32_t column = std::uint32_t(patch % patch_columns);
        return PatchRequest{patchAt(plan.source, plan.patch_size, row * plan.patch_size,
                                    column * plan.patch_size),
                            native && !other_spacing[row]};
    };
    std::function<void()> dispatch;
    // Stores a patch, schedules another request for it, or throws.
    const auto useReply = [&](QNetworkReply *reply, PatchRequest request,
                              double request_ms, std::uint64_t issue_number)
    {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString mime = reply->header(QNetworkRequest::ContentTypeHeader).toString();
        const QByteArray bytes = reply->readAll();
        const auto sampleCentres = [&]()
        {
            other_spacing[request.patch.row / plan.patch_size] = true;
            request.native = false;
            request.attempts = 0;
            repeats.push_back(request);
        };
        if (reply->error() != QNetworkReply::NoError || status != 200)
        {
            if (passingFailure(status, reply->error()) && request.attempts < MaximumPatchAttempts)
            {
                if (metrics != nullptr) ++metrics->retried_requests;
                ++waiting_repeats;
                QTimer::singleShot(500 << request.attempts, &wait, [&, request]()
                {
                    --waiting_repeats;
                    repeats.push_back(request);
                    dispatch();
                });
                return;
            }
            // Map has no single native lattice for a patch across a change of spacing.
            if (request.native && (status == 400 || status == 404 || status == 409 || status == 422))
                return sampleCentres();
            throw std::runtime_error(QStringLiteral("Map terrain grid request failed (HTTP %1): %2 %3")
                .arg(status).arg(reply->errorString())
                .arg(QString::fromUtf8(bytes.left(400))).toStdString());
        }
        if (!mime.startsWith(request.native ? QStringLiteral("application/vnd.aowis.native-dem-v1")
                                            : QStringLiteral("application/vnd.aowis.dem-f32le")))
            throw std::runtime_error("Map returned an unexpected DEM response content type");
        qsizetype offset = 0;
        if (request.native)
        {
            const NativeReply result = parseNativeReply(bytes, dataset);
            if (!matchingNativePatch(result.window, plan.source, request.patch))
            {
                if (!otherSpacing(result.window, plan.source))
                    throw std::runtime_error("Map native DEM patch does not match the analysis grid (different alignment)");
                return sampleCentres();
            }
            offset = result.payload_offset;
        }
        else if (bytes.size() != qsizetype(request.patch.columns) * request.patch.rows * 4)
            throw std::runtime_error("Map returned a truncated or oversized DEM patch");
        recordRequest(metrics, request_ms, std::uint64_t(bytes.size()),
                      QStringLiteral("map_http"), issue_number);
        if (metrics != nullptr && native && !request.native) ++metrics->resampled_patches;
        const Clock::time_point copy_started = Clock::now();
        storeRemotePatch(grid, request.patch, coarsening, bytes, offset);
        if (metrics != nullptr) metrics->raster_copy_ms += elapsedMs(copy_started);
        ++finished;
        if (finished_fraction != nullptr)
            finished_fraction->store(double(finished) / double(patch_count));
    };
    dispatch = [&]()
    {
        while (failure.isEmpty() && !cancel_requested.load() &&
               (next_patch < patch_count || !repeats.empty()) &&
               active.size() < std::size_t(source.max_concurrent_requests))
        {
            PatchRequest patch_request = nextRequest();
            ++patch_request.attempts;
            const TerrainPatch &patch = patch_request.patch;
            const QNetworkRequest request = makeRemoteRequest(source, dataset,
                patchBounds(plan.source, patch, patch_request.native),
                patch.columns, patch.rows, patch_request.native);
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
            const auto finish = [&, reply, hard_timeout, started, patch_request, issue_number]()
            {
                if (std::find(active.begin(), active.end(), reply) == active.end())
                    return;
                hard_timeout->stop();
                const double request_ms = elapsedMs(started);
                last_finished = Clock::now();
                active.erase(std::remove(active.begin(), active.end(), reply), active.end());
                if (failure.isEmpty() && !cancel_requested.load())
                {
                    try { useReply(reply, patch_request, request_ms, issue_number); }
                    catch (const std::exception &error) { failure = QString::fromUtf8(error.what()); }
                }
                reply->deleteLater();
                if (failure.isEmpty() && !cancel_requested.load())
                {
                    dispatch();
                    if (finished == patch_count)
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
    if ((!active.empty() || waiting_repeats > 0) && failure.isEmpty() && !cancel_requested.load())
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

#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
// Reads the patches on up to max_concurrent_requests threads: decoding the
// source files takes most of the time.
void readLocalTerrain(const SourceConfig &source, ElevationGrid &grid,
                      const QString &dataset, const std::atomic<bool> &cancel_requested,
                      TerrainFetchMetrics *metrics, bool native, std::uint32_t coarsening,
                      std::atomic<double> *finished_fraction)
{
    const FetchPlan plan = fetchPlan(grid, source.patch_size, coarsening);
    const std::uint32_t patch_columns = (plan.source.columns - 1) / plan.patch_size + 1;
    const std::vector<std::uint64_t> wanted = missingPatches(grid, plan);
    if (wanted.empty()) return;
    const std::size_t worker_count = std::min(wanted.size(), std::size_t(source.max_concurrent_requests));
    const Clock::time_point started = Clock::now();

    std::mutex downloads;
    std::mutex mutex; // for everything below, and the metrics
    std::size_t next = 0;
    std::uint64_t finished = 0;
    // Rows of patches known to have another sample spacing.
    std::vector<bool> other_spacing((plan.source.rows - 1) / plan.patch_size + 1, false);
    std::exception_ptr failure;

    const auto readPatch = [&](std::uint64_t issue_number)
    {
        const std::uint64_t number = wanted[std::size_t(issue_number)];
        const std::uint32_t patch_row = std::uint32_t(number / patch_columns);
        const TerrainPatch patch = patchAt(plan.source, plan.patch_size, patch_row * plan.patch_size,
                                           std::uint32_t(number % patch_columns) * plan.patch_size);
        bool native_patch = native;
        if (native)
        {
            const std::lock_guard<std::mutex> lock(mutex);
            native_patch = !other_spacing[patch_row];
        }
        const Clock::time_point request_started = Clock::now();
        Aowis::Map::TerrainAnalysisGridResult result;
        if (native_patch)
        {
            result = localNativeWindow(source, patchBounds(plan.source, patch, true), dataset,
                                       cancel_requested, downloads);
            // Map has no single native lattice for a patch across a change of
            // spacing or with sea without samples.
            native_patch = result.status != MapStatus::UnsupportedAddress &&
                result.status != MapStatus::SourceUnavailable;
            if (native_patch)
            {
                const NativeWindow window = localNativeGeometry(source, result);
                native_patch = matchingNativePatch(window, plan.source, patch);
                if (!native_patch && !otherSpacing(window, plan.source))
                    throw std::runtime_error("Map native DEM patch does not match the analysis grid");
            }
            if (!native_patch)
            {
                const std::lock_guard<std::mutex> lock(mutex);
                other_spacing[patch_row] = true;
            }
        }
        if (!native_patch)
        {
            const TerrainBounds bounds = patchBounds(plan.source, patch, false);
            Aowis::Map::TerrainAnalysisGridRequest request;
            request.dataset = dataset;
            request.bounds = {bounds.west, bounds.south, bounds.east, bounds.north};
            request.columns = patch.columns;
            request.rows = patch.rows;
            result = localWindow(source, request, cancel_requested, downloads);
            if (result.status != MapStatus::Ready ||
                result.elevations_m.size() != patch.columns * patch.rows)
                localFailure(source, result);
        }
        const double request_ms = elapsedMs(request_started);
        const Clock::time_point copy_started = Clock::now();
        // Patches have no cell in common, so this needs no lock.
        storePatch(grid, patch, coarsening, [&result, &patch](int y, int x)
        {
            return result.elevations_m.at(y * patch.columns + x);
        });
        const double copy_ms = elapsedMs(copy_started);
        const std::lock_guard<std::mutex> lock(mutex);
        recordRequest(metrics, request_ms,
            std::uint64_t(patch.columns) * std::uint64_t(patch.rows) * sizeof(float),
            QStringLiteral("map_in_process"), issue_number);
        if (metrics != nullptr)
        {
            if (native && !native_patch) ++metrics->resampled_patches;
            metrics->raster_copy_ms += copy_ms;
        }
        ++finished;
        if (finished_fraction != nullptr)
            finished_fraction->store(double(finished) / double(wanted.size()));
    };
    const auto work = [&]()
    {
        while (true)
        {
            std::size_t issue_number = 0;
            {
                const std::lock_guard<std::mutex> lock(mutex);
                if (failure || next == wanted.size() || cancel_requested.load()) return;
                issue_number = next++;
            }
            try { readPatch(issue_number); }
            catch (...)
            {
                const std::lock_guard<std::mutex> lock(mutex);
                if (!failure) failure = std::current_exception();
            }
        }
    };
    {
        std::vector<std::thread> workers;
        workers.reserve(worker_count - 1);
        for (std::size_t index = 1; index < worker_count; ++index)
        {
            // With fewer threads than wanted it only takes longer.
            try { workers.emplace_back(work); }
            catch (const std::system_error &) { break; }
        }
        work();
        for (std::thread &worker : workers) worker.join();
    }
    if (cancel_requested.load())
        throw std::runtime_error("Job canceled");
    if (failure) std::rethrow_exception(failure);
    if (metrics != nullptr)
    {
        metrics->peak_in_flight = int(worker_count);
        metrics->map_request_wall_ms = elapsedMs(started);
    }
}
#endif

// Where to look for the source lattice: at the centre, or, if GLO-30 has a
// wider longitude spacing there, at the edge with the finest samples.
double probeLatitude(const TerrainBounds &bounds, const QString &dataset)
{
    const double centre = (bounds.south + bounds.north) * 0.5;
    if (dataset != QStringLiteral("copernicus-glo30")) return centre;
    const double finest = bounds.south <= 0.0 && bounds.north >= 0.0 ? 0.0
        : std::abs(bounds.south) < std::abs(bounds.north) ? bounds.south : bounds.north;
    return glo30LongitudeStep(finest) < glo30LongitudeStep(centre) ? finest : centre;
}
}

double glo30LongitudeStep(double latitude)
{
    const double distance = std::abs(latitude);
    const double seconds = distance < 50.0 ? 1.0 : distance < 60.0 ? 1.5 : distance < 70.0 ? 2.0
        : distance < 80.0 ? 3.0 : distance < 85.0 ? 5.0 : 10.0;
    return seconds / 3600.0;
}

ElevationGrid resolveNativeTerrainGeometry(const SourceConfig &source,
    const TerrainBounds &bounds, const QString &dataset, std::uint64_t maximum_cells,
    const std::atomic<bool> &cancel_requested, std::uint32_t coarsening)
{
    if (cancel_requested.load())
        throw std::runtime_error("Job canceled");
    if (coarsening < 1 || coarsening > MaximumCoarsening)
        throw std::invalid_argument("Invalid native DEM coarsening");
    if (!std::isfinite(bounds.west) || !std::isfinite(bounds.east) ||
        !std::isfinite(bounds.south) || !std::isfinite(bounds.north) ||
        bounds.west < -180.0 || bounds.east > 180.0 || bounds.west >= bounds.east ||
        bounds.south < -85.0 || bounds.north > 85.0 || bounds.south >= bounds.north)
        throw std::invalid_argument("Invalid native DEM bounds");
    // A small request near the centre is sufficient to discover the source
    // spacing and phase. Every subsequent patch validates that same lattice.
    const double lon = (bounds.west + bounds.east) * 0.5;
    const double hx = std::min(1e-6, (bounds.east - bounds.west) * 0.25);
    const double hy = std::min(1e-6, (bounds.north - bounds.south) * 0.25);
    const double lat = std::clamp(probeLatitude(bounds, dataset), bounds.south + hy, bounds.north - hy);
    const TerrainBounds probe{lon - hx, lat - hy, lon + hx, lat + hy};
    NativeWindow native;
#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
    if (source.local_map != nullptr)
    {
        std::mutex downloads;
        native = localNativeGeometry(source,
            localNativeWindow(source, probe, dataset, cancel_requested, downloads));
    }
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

    // Include every original sample vertex bracketing the requested domain.
    // Hydrology's existing control-volume raster is centred on these
    // samples; its outer edges lie half a step beyond the corner vertices.
    const auto x=Detail::nativeSampleRange((bounds.west-native.first_lon)/native.dx,
                                          (bounds.east-native.first_lon)/native.dx);
    const auto y=Detail::nativeSampleRange((native.first_lat-bounds.north)/native.dy,
                                          (native.first_lat-bounds.south)/native.dy);
    const double step = coarsening;
    // Joined cells begin at multiples of their size, counted from the equator
    // and the prime meridian. So requests for overlapping areas have the same
    // cells there. The quarter keeps the rounding away from whole and half steps.
    const auto cellStart = [step](double sample) // samples from the start of its cell
    {
        const double index = std::floor(sample + 0.25);
        return index - std::floor(index / step) * step;
    };
    double first_x = x.first - cellStart(native.first_lon / native.dx + x.first);
    if (native.first_lon + (first_x - 0.5) * native.dx < -180.0) first_x = x.first;
    double first_y = y.first - cellStart(y.first - native.first_lat / native.dy);
    if (native.first_lat - (first_y - 0.5) * native.dy > 85.0) first_y = y.first;
    const double cols = std::ceil((x.last - first_x + 1.0) / step);
    const double rows = std::ceil((y.last - first_y + 1.0) / step);
    if (!(cols >= 2 && rows >= 2))
        throw std::runtime_error("Native analysis is too small");
    if (cols * step > double(MaximumGridSide) || rows * step > double(MaximumGridSide) ||
        cols * rows > double(maximum_cells))
        throw std::runtime_error(QStringLiteral("Native analysis of %1 cells exceeds the cell limit of %2")
            .arg(cols * rows, 0, 'f', 0).arg(qulonglong(maximum_cells)).toStdString());
    ElevationGrid grid;
    grid.columns = std::uint32_t(cols);
    grid.rows = std::uint32_t(rows);
    grid.geometry.horizontal_crs = HorizontalCrs::Wgs84Geographic;
    grid.geometry.vertical_datum = native.datum;
    grid.geometry.pixel_width = native.dx * step;
    grid.geometry.pixel_height = native.dy * step;
    // Whole cells can reach beyond the bounds; stay east of the antimeridian.
    const double excess = std::max(0.0,
        std::ceil((native.first_lon + (first_x + cols * step - 1.0) * native.dx - 180.0) / native.dx - 1e-8));
    grid.geometry.origin_x = native.first_lon + (first_x - excess - 0.5) * native.dx;
    grid.geometry.origin_y = native.first_lat - (first_y - 0.5) * native.dy;
    validateRasterGeometry(grid.geometry, grid.columns, grid.rows);
    return grid;
}

ElevationGrid readTerrain(const SourceConfig &source, ElevationGrid grid,
                          const QString &dataset, const std::atomic<bool> &cancel_requested,
                          TerrainFetchMetrics *metrics, bool native_aligned,
                          std::uint32_t coarsening, std::atomic<double> *finished_fraction)
{
    if (metrics != nullptr)
        *metrics = TerrainFetchMetrics{};
    if (grid.geometry.horizontal_crs != HorizontalCrs::Wgs84Geographic)
        throw std::invalid_argument("Map terrain patch interface currently requires EPSG:4326");
    if (source.patch_size < 1 || source.patch_size > 512)
        throw std::invalid_argument("Source patch size must be in range 1..512");
    if (source.max_concurrent_requests < 1 || source.max_concurrent_requests > 4)
        throw std::invalid_argument("Map maximum concurrent requests must be in range 1..4");
    const std::uint64_t cells = std::uint64_t(grid.columns) * grid.rows;
    if (cells == 0 || cells > MaximumLargeGridCells)
        throw std::invalid_argument("DEM grid too large for this job");
    if (coarsening < 1 || coarsening > MaximumCoarsening || (coarsening > 1 && !native_aligned) ||
        std::uint64_t(coarsening) * std::max(grid.columns, grid.rows) > MaximumGridSide)
        throw std::invalid_argument("Invalid native DEM coarsening");
    if (grid.elevations_m.size() != cells)
        grid.elevations_m.assign(std::size_t(cells), std::numeric_limits<float>::quiet_NaN());

#ifdef AOWIS_HYDROLOGY_LOCAL_MAP
    if (source.local_map != nullptr)
    {
        readLocalTerrain(source, grid, dataset, cancel_requested, metrics, native_aligned,
                         coarsening, finished_fraction);
        return grid;
    }
#endif
    readRemoteTerrain(source, grid, dataset, cancel_requested, metrics, native_aligned,
                      coarsening, finished_fraction);
    return grid;
}

} // namespace Aowis::Hydrology

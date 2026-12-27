#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/terrain_source.h>
#include <aowis/hydrology/service.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QHostAddress>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace Aowis::Hydrology;

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    QTcpServer server;
    assert(server.listen(QHostAddress::LocalHost, 0));

    ElevationGrid geometry;
    geometry.columns = 7;
    geometry.rows = 5;
    geometry.geometry.horizontal_crs = HorizontalCrs::Wgs84Geographic;
    geometry.geometry.vertical_datum = VerticalDatum::Egm2008;
    geometry.geometry.origin_x = 8.5;
    geometry.geometry.origin_y = 50.25;
    geometry.geometry.pixel_width = 0.0001;
    geometry.geometry.pixel_height = 0.0001;

    int requests = 0;
    int connections = 0;
    int pending_responses = 0;
    int maximum_pending_responses = 0;
    bool delay_responses = false;
    bool fail_responses = false;
    bool native_mismatch = false;
    bool malformed_native = false;
    QString expected_path = QStringLiteral("/terrain/v1/analysis/grid");
    std::vector<QString> patch_coordinates;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket *socket = server.nextPendingConnection();
            ++connections;
            assert(socket != nullptr);
            const QSharedPointer<QByteArray> pending(new QByteArray);
            QObject::connect(socket, &QTcpSocket::readyRead, socket,
                [&, socket, pending]()
            {
                pending->append(socket->readAll());
                for (;;)
                {
                    const qsizetype end = pending->indexOf("\r\n\r\n");
                    if (end < 0) break;
                    const QByteArray header = pending->left(end + 4);
                    pending->remove(0, end + 4);
                    const QList<QByteArray> line = header.split('\n').first().trimmed().split(' ');
                    assert(line.size() >= 2);
                    assert(line.first() == "GET");
                    const QUrl requested(QString::fromUtf8(line[1]));
                    assert(requested.path() == expected_path);
                    const QUrlQuery query(requested);
                    assert(query.queryItemValue(QStringLiteral("dataset")) == QStringLiteral("copernicus-glo30"));
                    const bool native = requested.path().endsWith(QStringLiteral("/native/grid"));
                    const double west = query.queryItemValue(QStringLiteral("west")).toDouble();
                    const double north = query.queryItemValue(QStringLiteral("north")).toDouble();
                    const double dx = geometry.geometry.pixel_width;
                    const double dy = geometry.geometry.pixel_height;
                    const double x = (west - geometry.geometry.origin_x) / dx;
                    const double y = (geometry.geometry.origin_y - north) / dy;
                    int width = query.queryItemValue(QStringLiteral("columns")).toInt();
                    int height = query.queryItemValue(QStringLiteral("rows")).toInt();
                    const int x0 = native ? int(std::floor(x + 1e-8)) : int(std::lround(x));
                    const int y0 = native ? int(std::floor(y + 1e-8)) : int(std::lround(y));
                    if (native)
                    {
                        assert(!query.hasQueryItem(QStringLiteral("columns")));
                        assert(!query.hasQueryItem(QStringLiteral("rows")));
                        const double east = query.queryItemValue(QStringLiteral("east")).toDouble();
                        const double south = query.queryItemValue(QStringLiteral("south")).toDouble();
                        width = int(std::ceil((east - geometry.geometry.origin_x) / dx - 1e-8)) - x0;
                        height = int(std::ceil((geometry.geometry.origin_y - south) / dy - 1e-8)) - y0;
                    }
                    assert(width >= 1 && width <= 3);
                    assert(height >= 1 && height <= 3);
                    assert(x0 >= 0 && y0 >= 0);
                    assert(x0 + width <= int(geometry.columns));
                    assert(y0 + height <= int(geometry.rows));
                    patch_coordinates.push_back(QStringLiteral("%1,%2:%3x%4")
                        .arg(x0).arg(y0).arg(width).arg(height));
                    ++requests;

                    QByteArray body(width * height * 4, '\0');
                    for (int row = 0; row < height; ++row)
                        for (int column = 0; column < width; ++column)
                        {
                            const float elevation = float(1000 + (y0 + row) * 100 + x0 + column);
                            std::uint32_t bits = 0;
                            std::memcpy(&bits, &elevation, sizeof(bits));
                            qToLittleEndian<quint32>(bits, body.data() +
                                (row * width + column) * 4);
                        }
                    if (native)
                    {
                        const QJsonObject metadata{
                            {QStringLiteral("dataset"), QStringLiteral("copernicus-glo30")},
                            {QStringLiteral("horizontal_crs"), QStringLiteral("EPSG:4326")},
                            {QStringLiteral("vertical_datum"), QStringLiteral("egm2008")},
                            {QStringLiteral("first_longitude_deg"),
                                geometry.geometry.origin_x + (x0 + 0.5 + (native_mismatch ? 0.25 : 0)) * dx},
                            {QStringLiteral("first_latitude_deg"), geometry.geometry.origin_y - (y0 + 0.5) * dy},
                            {QStringLiteral("step_lon_deg"), dx},
                            {QStringLiteral("step_lat_deg"), dy},
                            {QStringLiteral("columns"), width},
                            {QStringLiteral("rows"), height},
                            {QStringLiteral("nodata"), QStringLiteral("NaN")}
                        };
                        const QByteArray json = QJsonDocument(metadata).toJson(QJsonDocument::Compact);
                        QByteArray framed(4, '\0');
                        qToLittleEndian<quint32>(malformed_native ? 99999 : quint32(json.size()), framed.data());
                        framed.append(json);
                        framed.append(body);
                        body = framed;
                    }
                    const QByteArray response = fail_responses
                        ? QByteArray("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n")
                        : QByteArray("HTTP/1.1 200 OK\r\n") +
                            (native ? "Content-Type: application/vnd.aowis.native-dem-v1\r\n"
                                    : "Content-Type: application/vnd.aowis.dem-f32le\r\n") +
                            "Content-Length: " + QByteArray::number(body.size()) + "\r\n" +
                            "Connection: keep-alive\r\n\r\n" + body;
                    ++pending_responses;
                    maximum_pending_responses = std::max(maximum_pending_responses, pending_responses);
                    const auto respond = [socket, response, &pending_responses]()
                    {
                        socket->write(response);
                        socket->flush();
                        --pending_responses;
                    };
                    if (delay_responses)
                        QTimer::singleShot(40, socket, respond);
                    else
                        respond();
                }
            });
            QObject::connect(socket, &QTcpSocket::disconnected,
                socket, &QObject::deleteLater);
        }
    });

    SourceConfig source;
    source.map_url = QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));
    source.patch_size = 3;
    source.max_concurrent_requests = 1;
    source.request_timeout_ms = 5000;
    const std::atomic<bool> running{false};
    TerrainFetchMetrics metrics;
    const ElevationGrid loaded = readTerrain(source, geometry,
        QStringLiteral("copernicus-glo30"), running, &metrics);
    assert(metrics.transport == QStringLiteral("map_http"));
    assert(metrics.patch_count == 6);
    assert(metrics.response_bytes == 7ULL * 5ULL * sizeof(float));
    assert(metrics.peak_in_flight == 1);
    assert(metrics.map_request_wall_ms >= 0.0);
    assert(std::isfinite(metrics.map_request_ms) && metrics.map_request_ms >= 0.0);
    assert(std::isfinite(metrics.raster_copy_ms) && metrics.raster_copy_ms >= 0.0);
    assert(metrics.fastest_request_ms <= metrics.first_request_ms);
    assert(metrics.first_request_ms <= metrics.slowest_request_ms);
    assert(metrics.slowest_request_ms <= metrics.map_request_ms + 0.001);
    assert(requests == 6); // 7x5 cells acquired in 3x3 source patches.
    // A persistent HTTP/1.1 server should see connections reused rather than
    // a new TCP connection for each of the six patches. Normally exactly one
    // is used; on a heavily loaded host Qt sometimes opens another channel
    // before the previous one is back in its keep-alive pool.
    assert(connections >= 1 && connections < requests);
    assert(patch_coordinates.size() == 6);
    assert(patch_coordinates[0] == QStringLiteral("0,0:3x3"));
    assert(patch_coordinates[1] == QStringLiteral("3,0:3x3"));
    assert(patch_coordinates[2] == QStringLiteral("6,0:1x3"));
    assert(patch_coordinates[3] == QStringLiteral("0,3:3x2"));
    assert(patch_coordinates[4] == QStringLiteral("3,3:3x2"));
    assert(patch_coordinates[5] == QStringLiteral("6,3:1x2"));
    assert(loaded.columns == geometry.columns && loaded.rows == geometry.rows);
    for (int row = 0; row < int(loaded.rows); ++row)
        for (int column = 0; column < int(loaded.columns); ++column)
            assert(loaded.elevations_m[std::size_t(row) * loaded.columns + column] ==
                float(1000 + row * 100 + column));

    // Concurrent acquisition must place every patch identically even when
    // several replies are outstanding. The mock delays replies to enforce
    // overlap, and the scheduler may not exceed the requested cap.
    delay_responses = true;
    maximum_pending_responses = 0;
    source.max_concurrent_requests = 4;
    TerrainFetchMetrics parallel_metrics;
    const ElevationGrid parallel = readTerrain(source, geometry,
        QStringLiteral("copernicus-glo30"), running, &parallel_metrics);
    assert(requests == 12);
    assert(maximum_pending_responses >= 2);
    assert(maximum_pending_responses <= 4);
    assert(parallel_metrics.peak_in_flight >= 2 && parallel_metrics.peak_in_flight <= 4);
    assert(parallel_metrics.patch_count == 6);
    assert(parallel_metrics.response_bytes == 7ULL * 5ULL * sizeof(float));
    assert(parallel_metrics.first_request_ms >= parallel_metrics.fastest_request_ms);
    assert(parallel_metrics.first_request_ms <= parallel_metrics.slowest_request_ms);
    assert(parallel_metrics.map_request_ms > parallel_metrics.map_request_wall_ms);
    assert(parallel.elevations_m == loaded.elevations_m);
    assert(pending_responses == 0);

    // A remote failure aborts outstanding requests without delivering a
    // partial raster or starting additional patches.
    fail_responses = true;
    bool failure_caught = false;
    try
    {
        (void)readTerrain(source, geometry, QStringLiteral("copernicus-glo30"), running);
    }
    catch (const std::runtime_error &error)
    {
        failure_caught = QString::fromUtf8(error.what()).contains(QStringLiteral("HTTP 503"));
    }
    assert(failure_caught);
    fail_responses = false;

    // A cancellation during outstanding requests is also bounded and must
    // terminate before a delayed reply arrives.
    std::atomic<bool> cancellation_flag{false};
    const int before_cancel = requests;
    QTimer::singleShot(10, &server, [&]() { cancellation_flag.store(true); });
    bool in_flight_cancellation = false;
    try
    {
        (void)readTerrain(source, geometry,
            QStringLiteral("copernicus-glo30"), cancellation_flag);
    }
    catch (const std::runtime_error &error)
    {
        in_flight_cancellation = std::strcmp(error.what(), "Job canceled") == 0;
    }
    assert(in_flight_cancellation);
    // On a loaded host the 10 ms cancellation can fire before the first
    // request reaches the mock; the bound on issued requests is what matters.
    assert(requests >= before_cancel && requests <= before_cancel + 4);

    // Cancellation remains effective before issuing the next network patch.
    const std::atomic<bool> cancelled{true};
    bool cancellation_caught = false;
    try
    {
        (void)readTerrain(source, geometry, QStringLiteral("copernicus-glo30"), cancelled);
    }
    catch (const std::runtime_error &error)
    {
        cancellation_caught = std::strcmp(error.what(), "Job canceled") == 0;
    }
    assert(cancellation_caught);
    assert(requests <= before_cancel + 4);
    // A Map base URL with a path prefix but no trailing slash (reverse proxy
    // mount) must keep its prefix instead of being resolved away by QUrl.
    source.max_concurrent_requests = 1;
    delay_responses = false;
    for (const QString &prefix : {QStringLiteral("map"), QStringLiteral("map/")})
    {
        source.map_url = QUrl(QStringLiteral("http://127.0.0.1:%1/%2")
            .arg(server.serverPort()).arg(prefix));
        expected_path = QStringLiteral("/map/terrain/v1/analysis/grid");
        const ElevationGrid prefixed = readTerrain(source, geometry,
            QStringLiteral("copernicus-glo30"), running);
        assert(prefixed.elevations_m == loaded.elevations_m);
    }
    // Native mode: a single probe discovers the Map lattice; irregular
    // requested bounds yield original vertex quads and exact corner samples.
    expected_path = QStringLiteral("/map/terrain/v1/native/grid");
    source.max_concurrent_requests = 4;
    const auto &g = geometry.geometry;
    const auto bounds = TerrainBounds{g.origin_x + 0.6 * g.pixel_width,
        g.origin_y - 4.4 * g.pixel_height, g.origin_x + 6.4 * g.pixel_width,
        g.origin_y - 0.6 * g.pixel_height};
    const QString dataset = QStringLiteral("copernicus-glo30");
    const auto discovered = resolveNativeTerrainGeometry(source, bounds, dataset, 100, running);
    assert(discovered.columns == 6 && discovered.rows == 4);
    assert(std::abs(discovered.geometry.origin_x - (g.origin_x + 0.5 * g.pixel_width)) < 1e-12);
    assert(std::abs(discovered.geometry.origin_y - (g.origin_y - 0.5 * g.pixel_height)) < 1e-12);
    assert(discovered.geometry.pixel_width == g.pixel_width);
    assert(discovered.geometry.pixel_height == g.pixel_height);
    assert(discovered.geometry.vertical_datum == VerticalDatum::Egm2008);
    assert(discovered.elevations_m.empty());
    const auto shifted = resolveNativeTerrainGeometry(source,
        {bounds.west + 0.1 * g.pixel_width, bounds.south + 0.1 * g.pixel_height,
         bounds.east - 0.1 * g.pixel_width, bounds.north - 0.1 * g.pixel_height},
        dataset, 100, running);
    assert(shifted.columns == discovered.columns && shifted.rows == discovered.rows);
    assert(std::abs(shifted.geometry.origin_x - discovered.geometry.origin_x) < 1e-12);
    assert(std::abs(shifted.geometry.origin_y - discovered.geometry.origin_y) < 1e-12);
    TerrainFetchMetrics native_metrics;
    const auto native_data = readTerrain(source, discovered, dataset, running, &native_metrics, true);
    assert(native_data.elevations_m.size() == 24);
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 6; ++col)
            assert(native_data.elevations_m[std::size_t(row * 6 + col)] ==
                1050.5f + row * 100.0f + col);
    assert(native_metrics.patch_count == 6);
    assert(native_metrics.response_bytes > 35 * sizeof(float));

    bool rejected = false;
    try { (void)resolveNativeTerrainGeometry(source, bounds, dataset, 23, running); }
    catch (const std::runtime_error &) { rejected = true; }
    assert(rejected);
    native_mismatch = true;
    rejected = false;
    try { (void)readTerrain(source, discovered, dataset, running, nullptr, true); }
    catch (const std::runtime_error &) { rejected = true; }
    assert(rejected);
    native_mismatch = false;
    malformed_native = true;
    rejected = false;
    try { (void)resolveNativeTerrainGeometry(source, bounds, dataset, 100, running); }
    catch (const std::runtime_error &) { rejected = true; }
    assert(rejected);
    malformed_native = false;

    // End-to-end native job: submission remains asynchronous, the source
    // geometry is published before analysis, and raster windows use it.
    QTemporaryDir output;
    assert(output.isValid());
    ServiceConfig config;
    config.output_directory = output.path();
    config.source = source;
    config.maximum_cells = 100;
    config.max_active_terrain_cells = 50;
    QString error;
    QString native_id;
    {
        AnalysisService service(config);
        assert(service.initialize(&error));
        AnalysisRequest request;
        request.west = bounds.west;
        request.south = bounds.south;
        request.east = bounds.east;
        request.north = bounds.north;
        request.native_aligned = true;
        native_id = service.submit(request, &error);
        assert(!native_id.isEmpty());
        assert(service.job(native_id).value(QStringLiteral("grid_mode")).toString() == QStringLiteral("native"));
        // No mock server events have been processed since submit, so the
        // geometry probe cannot have completed yet.
        assert(!service.job(native_id).value(QStringLiteral("grid_ready")).toBool());
        assert(service.terrainJobCapacity().value(QStringLiteral("active_cells")).toInt() == 50);
        QElapsedTimer timer;
        timer.start();
        QJsonObject job;
        do
        {
            application.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
            job = service.job(native_id);
        }
        while (job.value(QStringLiteral("state")).toString() != QStringLiteral("completed") &&
               job.value(QStringLiteral("state")).toString() != QStringLiteral("failed") &&
               timer.elapsed() < 15000);
        assert(job.value(QStringLiteral("state")).toString() == QStringLiteral("completed"));
        assert(job.value(QStringLiteral("grid_ready")).toBool());
        assert(job.value(QStringLiteral("grid_topology")).toString() == QStringLiteral("dem-vertex-quads"));
        assert(job.value(QStringLiteral("columns")).toInt() == 6);
        assert(job.value(QStringLiteral("rows")).toInt() == 4);
        assert(std::abs(job.value(QStringLiteral("west")).toDouble() - (g.origin_x + 0.5 * g.pixel_width)) < 1e-12);
        assert(std::abs(job.value(QStringLiteral("north")).toDouble() - (g.origin_y - 0.5 * g.pixel_height)) < 1e-12);
        const QByteArray raster = service.rasterWindow(native_id, QStringLiteral("elevation"),
            0, 0, 6, 4, &error);
        assert(error.isEmpty() && raster.size() == 24 * 4);
        for (int i = 0; i < 24; ++i)
        {
            const quint32 bits = qFromLittleEndian<quint32>(raster.constData() + i * 4);
            float elevation;
            std::memcpy(&elevation, &bits, sizeof(elevation));
            assert(elevation == native_data.elevations_m[std::size_t(i)]);
        }
        // Native geometry limits are checked after probing, before allocating
        // or reading the full-size DEM.
        config.max_active_terrain_cells = 23;
    }
    {
        AnalysisService limited(config);
        assert(limited.initialize(&error));
        AnalysisRequest request;
        request.west = bounds.west; request.south = bounds.south;
        request.east = bounds.east; request.north = bounds.north;
        request.native_aligned = true;
        const QString limited_id = limited.submit(request, &error);
        assert(!limited_id.isEmpty());
        QElapsedTimer timer;
        timer.start();
        while (limited.job(limited_id).value(QStringLiteral("state")).toString() != QStringLiteral("failed") &&
               timer.elapsed() < 5000)
        {
            application.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        assert(limited.job(limited_id).value(QStringLiteral("state")).toString() == QStringLiteral("failed"));
        assert(!limited.job(limited_id).value(QStringLiteral("grid_ready")).toBool());
        assert(limited.job(native_id).value(QStringLiteral("grid_mode")).toString() == QStringLiteral("native"));
        assert(limited.job(native_id).value(QStringLiteral("grid_ready")).toBool());
        assert(limited.job(native_id).value(QStringLiteral("grid_topology")).toString() == QStringLiteral("dem-vertex-quads"));
    }
    // Never accept an unbounded number of requests from a malformed library
    // config, even when the caller bypasses the REST server INI parser.
    for (const int invalid_limit : {0, 5})
    {
        source.max_concurrent_requests = invalid_limit;
        bool invalid_rejected = false;
        try
        {
            (void)readTerrain(source, geometry, QStringLiteral("copernicus-glo30"), running);
        }
        catch (const std::invalid_argument &)
        {
            invalid_rejected = true;
        }
        assert(invalid_rejected);
    }
    return 0;
}

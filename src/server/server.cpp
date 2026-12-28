#include "server.h"
#include "http_status.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QUrlQuery>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>

namespace Aowis::Hydrology
{
namespace
{
using Status = HttpResponse::StatusCode;

HttpResponse jsonResponse(const QJsonObject &json, Status status = Status::Ok)
{
    return HttpResponse(QByteArrayLiteral("application/json"),
                               QJsonDocument(json).toJson(QJsonDocument::Compact), status);
}

HttpResponse errorResponse(const QString &error, Status status)
{
    return jsonResponse(QJsonObject{{QStringLiteral("error"), error}}, status);
}

bool readInt(const QUrlQuery &query, const QString &name, int *value)
{
    bool ok = false;
    *value = query.queryItemValue(name).toInt(&ok);
    return ok;
}

bool readDouble(const QJsonObject &json, const QString &name, double *value)
{
    if (!json.value(name).isDouble()) return false;
    *value = json.value(name).toDouble();
    return std::isfinite(*value);
}

// An empty body stands for an object without fields.
bool readObject(const HttpRequest &request, QJsonObject *object)
{
    if (request.body().isEmpty()) return true;
    QJsonParseError problem;
    const QJsonDocument document = QJsonDocument::fromJson(request.body(), &problem);
    *object = document.object();
    return problem.error == QJsonParseError::NoError && document.isObject();
}

ServiceConfig serviceConfig(const ServerConfig &config)
{
    ServiceConfig result;
    result.source = config.source;
    result.output_directory = config.output_directory;
    result.dataset = config.dataset;
    result.maximum_cells = config.maximum_cells;
    result.maximum_coupled_dem_cells = config.maximum_coupled_dem_cells;
    result.max_concurrent_analyses = config.max_concurrent_analyses;
    result.max_outstanding_analyses = config.max_outstanding_analyses;
    result.max_active_terrain_cells = config.max_active_terrain_cells;
    result.max_concurrent_heavy_queries = config.max_concurrent_heavy_queries;
    result.hierarchy_cache_basins = config.hierarchy_cache_basins;
    result.elevation_cache_bytes = config.elevation_cache_bytes;
    return result;
}

// Length-independent comparison so response timing does not reveal how many
// leading characters of a guessed key were correct.
bool sameSecret(const std::string &presented, const QByteArray &expected)
{
    unsigned char difference = presented.size() == std::size_t(expected.size()) ? 0 : 1;
    for (std::size_t index = 0; index < presented.size(); ++index)
        difference |= static_cast<unsigned char>(presented[index]) ^
            static_cast<unsigned char>(expected.isEmpty() ? 0 :
                expected.at(qsizetype(index % std::size_t(expected.size()))));
    return difference == 0;
}

bool authorized(const httplib::Request &request, const QByteArray &api_key)
{
    if (api_key.isEmpty()) return true;
    if (request.has_header("X-API-Key") &&
        sameSecret(request.get_header_value("X-API-Key"), api_key))
        return true;
    const std::string bearer = "Bearer ";
    if (request.has_header("Authorization"))
    {
        const std::string value = request.get_header_value("Authorization");
        if (value.size() > bearer.size() && value.compare(0, bearer.size(), bearer) == 0 &&
            sameSecret(value.substr(bearer.size()), api_key))
            return true;
    }
    return false;
}
} // namespace

Server::Server(const ServerConfig &config)
    : config(config), service(serviceConfig(config))
{
    // Independent HTTP workers must not own any Qt event-loop objects.
    // Numerical work is admitted through the service's bounded queues.
    constexpr std::size_t maxHttpBodyBytes = 256 * 1024;
    // cpp-httplib enforces this limit while reading a body, but a client
    // declaring an oversized Content-Length without sending the body would
    // otherwise tie up a worker until read_timeout. Reject it from headers,
    // before entering the route's body reader. Chunked/decoded bodies remain
    // guarded by the transport's payload limit below.
    this->http.set_payload_max_length(maxHttpBodyBytes);
    this->http.set_pre_routing_handler([api_key = config.api_key](
                                           const httplib::Request &request,
                                           httplib::Response &response) {
        // Health/status stays open for probes; everything else needs the key
        // when one is configured. Checked before any body is read.
        if (!(request.method == "GET" && request.path == "/status") &&
            !authorized(request, api_key))
        {
            response.status = httplib::StatusCode::Unauthorized_401;
            response.set_header("WWW-Authenticate", "Bearer");
            response.set_content(R"({"error":"Missing or invalid API key"})",
                                 "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }
        if (request.has_header("Content-Length") &&
            request.get_header_value_u64("Content-Length") > maxHttpBodyBytes)
        {
            response.status = httplib::StatusCode::PayloadTooLarge_413;
            response.set_content(R"({"error":"HTTP request body too large"})",
                                 "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });
    this->http.set_read_timeout(config.http_read_timeout_s);
    this->http.set_write_timeout(config.http_write_timeout_s);
    this->http.set_keep_alive_timeout(config.http_keep_alive_timeout_s);
    this->http.new_task_queue = [workers = config.http_workers,
                                 queued = config.http_max_queued_requests]() {
        return new httplib::ThreadPool(size_t(workers), size_t(workers), size_t(queued));
    };
    this->http.set_error_handler([](const httplib::Request &, httplib::Response &response)
        -> httplib::Server::HandlerResponse {
        // Preserve the precise domain error and its HTTP status. Only synthesize
        // a body for transport-level errors such as 404 or oversized requests.
        if (!response.body.empty())
            return httplib::Server::HandlerResponse::Unhandled;
        const QByteArray body = QJsonDocument(QJsonObject{
            {QStringLiteral("error"), response.status == 413
                ? QStringLiteral("HTTP request body too large")
                : QStringLiteral("HTTP request failed")}}).toJson(QJsonDocument::Compact);
        response.set_content(body.toStdString(), "application/json");
        return httplib::Server::HandlerResponse::Handled;
    });
    setupRoutes();
}

Server::~Server()
{
    this->http.stop();
    if (this->listener.joinable()) this->listener.join();
    // The service is destroyed after all HTTP workers have stopped.
}

bool Server::start(QString *error_message)
{
    if (!this->service.initialize(error_message)) return false;
    const std::string host = this->config.listen_address.toString().toStdString();
    if (!this->http.bind_to_port(host, this->config.port))
    {
        if (error_message) *error_message = QStringLiteral("Cannot bind Hydrology HTTP listener to %1:%2")
            .arg(this->config.listen_address.toString()).arg(this->config.port);
        return false;
    }
    this->listener = std::thread([this] { this->http.listen_after_bind(); });
    return true;
}

void Server::setupRoutes()
{
    this->http.route("/status", HttpRequest::Method::Get, [this]()
    {
        return jsonResponse(QJsonObject{
            {QStringLiteral("service"), QStringLiteral("aowis-server-hydrology")},
            {QStringLiteral("status"), QStringLiteral("ok")},
            {QStringLiteral("max_concurrent_analyses"), this->config.max_concurrent_analyses},
            {QStringLiteral("max_cells"), double(this->service.maximumTerrainCells())},
            {QStringLiteral("max_cells_automatic"), this->config.maximum_cells == 0},
            {QStringLiteral("max_coupled_dem_cells"), double(this->config.maximum_coupled_dem_cells)},
            {QStringLiteral("max_outstanding_analyses"), this->config.max_outstanding_analyses},
            {QStringLiteral("max_active_terrain_cells"), double(this->config.max_active_terrain_cells == 0
                ? this->service.maximumTerrainCells() : this->config.max_active_terrain_cells)},
            {QStringLiteral("http_workers"), this->config.http_workers},
            {QStringLiteral("http_max_queued_requests"), this->config.http_max_queued_requests},
            {QStringLiteral("max_concurrent_heavy_queries"), this->config.max_concurrent_heavy_queries},
            {QStringLiteral("saved_storms"), true},
            {QStringLiteral("storm_estimates"), true},
            {QStringLiteral("catchment_outlines"), true},
            {QStringLiteral("storm_flow"), true},
            {QStringLiteral("waterways"), true},
            {QStringLiteral("waterway_index"), true},
            {QStringLiteral("authentication_required"), !this->config.api_key.isEmpty()},
            {QStringLiteral("terrain_jobs"), this->service.terrainJobCapacity()},
            {QStringLiteral("map_requests_per_analysis"), this->config.source.max_concurrent_requests}});
    });

    this->http.route("/v1/jobs", HttpRequest::Method::Post,
                     [this](const HttpRequest &request)
    {
        if (request.body().size() > 16384)
            return errorResponse(QStringLiteral("Job request too large"), Status::BadRequest);
        QJsonParseError parse_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parse_error);
        if (parse_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Expected JSON request object"), Status::BadRequest);
        const QJsonObject json = document.object();
        AnalysisRequest analysis;
        if (!readDouble(json, QStringLiteral("west"), &analysis.west) ||
            !readDouble(json, QStringLiteral("south"), &analysis.south) ||
            !readDouble(json, QStringLiteral("east"), &analysis.east) ||
            !readDouble(json, QStringLiteral("north"), &analysis.north))
            return errorResponse(QStringLiteral("Provide numeric WGS84 bounds"), Status::BadRequest);
        if (json.contains(QStringLiteral("grid_mode")))
        {
            const QString mode = json.value(QStringLiteral("grid_mode")).toString();
            if (mode != QStringLiteral("native") && mode != QStringLiteral("requested"))
                return errorResponse(QStringLiteral("Invalid grid_mode; use native or requested"), Status::BadRequest);
            analysis.native_aligned = mode == QStringLiteral("native");
        }
        if (analysis.native_aligned && json.contains(QStringLiteral("resolution_m")))
            return errorResponse(QStringLiteral("Native grid mode does not accept resolution_m"), Status::BadRequest);
        if (json.contains(QStringLiteral("grid_coarsening")))
        {
            const QJsonValue value = json.value(QStringLiteral("grid_coarsening"));
            if (!analysis.native_aligned || !value.isDouble() || value.toInt(-1) < 1 ||
                value.toDouble() != value.toInt() || value.toInt() > int(MaximumCoarsening))
                return errorResponse(QStringLiteral("Invalid grid_coarsening"), Status::BadRequest);
            analysis.native_coarsening = std::uint32_t(value.toInt());
        }
        if (json.contains(QStringLiteral("resolution_m")) &&
            !readDouble(json, QStringLiteral("resolution_m"), &analysis.resolution_m))
            return errorResponse(QStringLiteral("Invalid resolution_m"), Status::BadRequest);
        analysis.dataset = json.value(QStringLiteral("dataset")).toString();
        analysis.fill_depressions = json.value(QStringLiteral("fill_depressions")).toBool(true);
        analysis.breach_depressions = json.value(QStringLiteral("breach_depressions")).toBool(false);
        if (json.contains(QStringLiteral("maximum_breach_cut_depth_m")) &&
            !readDouble(json, QStringLiteral("maximum_breach_cut_depth_m"),
                        &analysis.maximum_breach_cut_depth_m))
            return errorResponse(QStringLiteral("Invalid maximum_breach_cut_depth_m"), Status::BadRequest);
        if (json.contains(QStringLiteral("maximum_breach_excavation_m3")) &&
            !readDouble(json, QStringLiteral("maximum_breach_excavation_m3"),
                        &analysis.maximum_breach_excavation_m3))
            return errorResponse(QStringLiteral("Invalid maximum_breach_excavation_m3"), Status::BadRequest);
        if (json.contains(QStringLiteral("maximum_breach_path_cells")))
        {
            const QJsonValue value = json.value(QStringLiteral("maximum_breach_path_cells"));
            if (!value.isDouble() || value.toDouble() != std::floor(value.toDouble()) ||
                value.toDouble() < 2 || value.toDouble() > 32)
                return errorResponse(QStringLiteral("Invalid maximum_breach_path_cells"), Status::BadRequest);
            analysis.maximum_breach_path_cells = std::uint32_t(value.toInt());
        }
        if (json.contains(QStringLiteral("maximum_breach_candidates")))
        {
            const QJsonValue value = json.value(QStringLiteral("maximum_breach_candidates"));
            if (!value.isDouble() || value.toDouble() != std::floor(value.toDouble()) ||
                value.toDouble() < 1 || value.toDouble() > 100000)
                return errorResponse(QStringLiteral("Invalid maximum_breach_candidates"), Status::BadRequest);
            analysis.maximum_breach_candidates = std::uint32_t(value.toInt());
        }
        QString error;
        const QString id = this->service.submit(analysis, &error);
        if (id.isEmpty())
            return errorResponse(error, statusForError(error, Status::BadRequest));
        return jsonResponse(this->service.job(id), Status::Accepted);
    });

    this->http.route("/v1/jobs", HttpRequest::Method::Get, [this]()
    {
        return jsonResponse(QJsonObject{{QStringLiteral("jobs"), this->service.jobs()}});
    });

    this->http.route("/v1/jobs/<arg>", HttpRequest::Method::Get,
                     [this](const QString &id)
    {
        const QJsonObject found = this->service.job(id);
        if (found.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        return jsonResponse(found);
    });

    this->http.route("/v1/jobs/<arg>", HttpRequest::Method::Delete,
                     [this](const QString &id)
    {
        if (!this->service.cancel(id))
            return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        return jsonResponse(this->service.job(id), Status::Accepted);
    });

    // Saved storms; docs/SAVED_STORMS.md describes the JSON. Their results are
    // read through the job and scenario routes below.
    const auto storm_response = [](const QJsonObject &storm, const QString &error,
                                   Status status = Status::Ok)
    {
        return error.isEmpty() ? jsonResponse(storm, status)
                               : errorResponse(error, statusForError(error, Status::InternalServerError));
    };

    this->http.route("/v1/storms", HttpRequest::Method::Get,
                     [this](const HttpRequest &request)
    {
        const QUrlQuery query(request.url());
        std::optional<QString> project_id;
        if (query.hasQueryItem(QStringLiteral("project_id")))
            project_id = query.queryItemValue(QStringLiteral("project_id"), QUrl::FullyDecoded);
        return jsonResponse(QJsonObject{{QStringLiteral("storms"), this->service.storms(project_id)}});
    });

    this->http.route("/v1/storms", HttpRequest::Method::Post,
                     [this, storm_response](const HttpRequest &request)
    {
        QJsonObject body;
        if (!readObject(request, &body))
            return errorResponse(QStringLiteral("Invalid storm JSON"), Status::BadRequest);
        QString error;
        const QJsonObject storm = this->service.createStorm(body, &error);
        return storm_response(storm, error, Status::Created);
    });

    this->http.route("/v1/storms/<arg>", HttpRequest::Method::Get,
                     [this, storm_response](const QString &id)
    {
        QString error;
        const QJsonObject storm = this->service.storm(id, &error);
        return storm_response(storm, error);
    });

    this->http.route("/v1/storms/<arg>", HttpRequest::Method::Patch,
                     [this, storm_response](const QString &id, const HttpRequest &request)
    {
        QJsonObject body;
        if (!readObject(request, &body))
            return errorResponse(QStringLiteral("Invalid storm JSON"), Status::BadRequest);
        QString error;
        const QJsonObject storm = this->service.updateStorm(id, body, &error);
        return storm_response(storm, error);
    });

    this->http.route("/v1/storms/<arg>", HttpRequest::Method::Delete,
                     [this, storm_response](const QString &id)
    {
        QString error;
        this->service.deleteStorm(id, &error);
        return storm_response(QJsonObject{{QStringLiteral("id"), id},
                                          {QStringLiteral("deleted"), true}}, error);
    });

    this->http.route("/v1/storms/<arg>/duplicate", HttpRequest::Method::Post,
                     [this, storm_response](const QString &id, const HttpRequest &request)
    {
        QJsonObject body;
        if (!readObject(request, &body))
            return errorResponse(QStringLiteral("Invalid storm JSON"), Status::BadRequest);
        QString error;
        const QJsonObject storm = this->service.duplicateStorm(id, body, &error);
        return storm_response(storm, error, Status::Created);
    });

    this->http.route("/v1/storms/<arg>/estimate", HttpRequest::Method::Get,
                     [this, storm_response](const QString &id)
    {
        QString error;
        const QJsonObject estimate = this->service.stormEstimate(id, &error);
        return storm_response(estimate, error);
    });

    this->http.route("/v1/storms/<arg>/calculation", HttpRequest::Method::Post,
                     [this, storm_response](const QString &id)
    {
        QString error;
        const QJsonObject storm = this->service.calculateStorm(id, &error);
        return storm_response(storm, error, storm.value(QStringLiteral("state")) ==
            QStringLiteral("calculating") ? Status::Accepted : Status::Ok);
    });

    this->http.route("/v1/storms/<arg>/calculation", HttpRequest::Method::Delete,
                     [this, storm_response](const QString &id)
    {
        QString error;
        if (!this->service.cancelStormCalculation(id, &error)) return storm_response({}, error);
        const QJsonObject storm = this->service.storm(id, &error);
        return storm_response(storm, error);
    });

    // UUID-addressed basin hierarchy endpoints. The same operations are
    // available to an embedded GUI through AOWIS::HydrologyService.
    this->http.route("/v1/jobs/<arg>/basins", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int offset = 0;
        int limit = 50;
        if ((query.hasQueryItem(QStringLiteral("offset")) &&
             !readInt(query, QStringLiteral("offset"), &offset)) ||
            (query.hasQueryItem(QStringLiteral("limit")) &&
             !readInt(query, QStringLiteral("limit"), &limit)))
            return errorResponse(QStringLiteral("Invalid basin pagination"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.basins(id, offset, limit, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/basins/<arg>", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &basin_uuid)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        QString error;
        const QJsonObject result = this->service.basin(id, basin_uuid, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/basins/<arg>/storage", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &basin_uuid,
                            const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        bool valid = false;
        const double level = query.queryItemValue(QStringLiteral("level_m")).toDouble(&valid);
        if (!valid || !std::isfinite(level))
            return errorResponse(QStringLiteral("Invalid basin water level"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.basinStorage(id, basin_uuid, level, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/basins/<arg>/curve", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &basin_uuid,
                            const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int samples = 9;
        if (query.hasQueryItem(QStringLiteral("samples")) &&
            !readInt(query, QStringLiteral("samples"), &samples))
            return errorResponse(QStringLiteral("Invalid curve sample count"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.basinStorageCurve(id, basin_uuid, samples, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/raster/<arg>", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &layer,
                            const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QByteArray mime = AnalysisService::layerMime(layer);
        if (mime.isEmpty())
            return errorResponse(QStringLiteral("Unknown raster layer"), Status::BadRequest);
        const QUrlQuery query(request.url());
        int x = 0, y = 0, width = 0, height = 0, stride = 1;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y) ||
            !readInt(query, QStringLiteral("width"), &width) ||
            !readInt(query, QStringLiteral("height"), &height) ||
            (query.hasQueryItem(QStringLiteral("stride")) &&
             !readInt(query, QStringLiteral("stride"), &stride)))
            return errorResponse(QStringLiteral("Invalid raster window"), Status::BadRequest);
        QString error;
        const QByteArray data = this->service.rasterWindow(id, layer, x, y, width, height, &error, stride);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return HttpResponse(mime, data);
    });

    this->http.route("/v1/jobs/<arg>/trace", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int x = 0, y = 0;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y))
            return errorResponse(QStringLiteral("Invalid trace origin"), Status::BadRequest);
        bool distance_ok = true;
        double distance_km = 20.0;
        if (query.hasQueryItem(QStringLiteral("distance_km")))
        {
            distance_km = query.queryItemValue(QStringLiteral("distance_km")).toDouble(&distance_ok);
            if (!distance_ok || !std::isfinite(distance_km))
                return errorResponse(QStringLiteral("Invalid trace distance"), Status::BadRequest);
        }
        QString error;
        const QJsonObject feature = this->service.downstreamTrace(id, x, y, distance_km, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(feature);
    });

    this->http.route("/v1/jobs/<arg>/network", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        bool valid = false;
        const double area_km2 = query.queryItemValue(
            QStringLiteral("min_upstream_area_km2")).toDouble(&valid);
        if (!valid || !std::isfinite(area_km2))
            return errorResponse(QStringLiteral("Invalid minimum contributing area"), Status::BadRequest);
        QString error;
        QJsonObject feature_collection;
        if (query.hasQueryItem(QStringLiteral("west")) ||
            query.hasQueryItem(QStringLiteral("east")) ||
            query.hasQueryItem(QStringLiteral("south")) ||
            query.hasQueryItem(QStringLiteral("north")))
        {
            bool west_ok = false, east_ok = false, south_ok = false, north_ok = false;
            DrainageWindow window;
            window.west = query.queryItemValue(QStringLiteral("west")).toDouble(&west_ok);
            window.east = query.queryItemValue(QStringLiteral("east")).toDouble(&east_ok);
            window.south = query.queryItemValue(QStringLiteral("south")).toDouble(&south_ok);
            window.north = query.queryItemValue(QStringLiteral("north")).toDouble(&north_ok);
            if (!west_ok || !east_ok || !south_ok || !north_ok)
                return errorResponse(QStringLiteral("Invalid drainage window coordinates"),
                                     Status::BadRequest);
            feature_collection = this->service.channelNetworkWindow(id, area_km2, window, &error);
        }
        else feature_collection = this->service.channelNetwork(id, area_km2, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(feature_collection);
    });

    this->http.route("/v1/jobs/<arg>/waterways", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QUrlQuery query(request.url());
        bool valid = true;
        const auto number = [&query, &valid](const char *name)
        {
            bool good = false;
            const double value = query.queryItemValue(QLatin1String(name)).toDouble(&good);
            valid = valid && good && std::isfinite(value);
            return value;
        };
        WaterwayRequest wanted;
        wanted.window = {number("west"), number("south"), number("east"), number("north")};
        wanted.minimum_area_m2 = number("min_upstream_area_km2") * 1.0e6;
        wanted.tolerance_m = number("tolerance_m");
        if (!valid)
            return errorResponse(QStringLiteral("Invalid waterway request"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.waterways(id, wanted, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/waterways/index", HttpRequest::Method::Get, [this](const QString &id)
    {
        QString error;
        const QJsonObject result = this->service.waterwayIndexStatus(id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });
    this->http.route("/v1/jobs/<arg>/waterways/index", HttpRequest::Method::Post, [this](const QString &id)
    {
        QString error;
        const QJsonObject result = this->service.startWaterwayIndex(id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, result.value(QStringLiteral("state")) == QStringLiteral("completed")
            ? Status::Ok : Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/watershed", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int x = 0, y = 0;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y))
            return errorResponse(QStringLiteral("Invalid watershed outlet"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.watershedBoundary(id, x, y, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/affected-network", HttpRequest::Method::Post,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        if (request.body().size() > 262144)
            return errorResponse(QStringLiteral("Polygon query exceeds 256 KiB"), Status::BadRequest);
        QJsonParseError parser_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parser_error);
        if (parser_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Invalid polygon request JSON"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.affectedNetwork(id, document.object(), &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    // Terrain analysis jobs may host many independent rainfall scenarios.
    // Scenario rasters and manifests are immutable after creation, so
    // fetching a scenario never reruns or changes the DEM analysis.
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios", HttpRequest::Method::Post,
                     [this](const QString &id, const HttpRequest &request)
    {
        if (request.body().size() > 262144)
            return errorResponse(QStringLiteral("Rainfall request exceeds 256 KiB"), Status::BadRequest);
        QJsonParseError parse_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parse_error);
        if (parse_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Invalid rainfall scenario JSON"), Status::BadRequest);
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        QString error;
        const QJsonObject result = this->service.createRainfallScenario(id, document.object(), &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, Status::Created);
    });

    // Optional asynchronous scenario creation. The legacy POST above keeps
    // its response contract; the task API does not block the HTTP event loop.
    this->http.route("/v1/jobs/<arg>/rainfall-scenario-tasks",
                     HttpRequest::Method::Post,
                     [this](const QString &id, const HttpRequest &request)
    {
        if (request.body().size() > 262144)
            return errorResponse(QStringLiteral("Rainfall request exceeds 256 KiB"), Status::BadRequest);
        QJsonParseError parse_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parse_error);
        if (parse_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Invalid rainfall scenario JSON"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.startRainfallScenario(id, document.object(), &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::BadRequest));
        return jsonResponse(result, Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenario-tasks/<arg>",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        const QJsonObject result = this->service.rainfallScenarioTask(id, task_id, &error);
        if (!error.isEmpty()) return errorResponse(error, statusForError(error, Status::NotFound));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenario-tasks/<arg>",
                     HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        if (!this->service.cancelRainfallScenarioTask(id, task_id, &error))
            return errorResponse(error, statusForError(error, Status::NotFound));
        return jsonResponse(this->service.rainfallScenarioTask(id, task_id, &error),
                            Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios", HttpRequest::Method::Get,
                     [this](const QString &id)
    {
        if (this->service.job(id).isEmpty())
            return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        QString error;
        const QJsonArray items = this->service.rainfallScenarios(id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(QJsonObject{{QStringLiteral("scenarios"), items}});
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id)
    {
        if (this->service.job(id).isEmpty())
            return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        QString error;
        const QJsonObject result = this->service.rainfallScenario(id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/runoff",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id,
                            const HttpRequest &request)
    {
        if (this->service.job(id).isEmpty())
            return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        const QUrlQuery query(request.url());
        int x = 0, y = 0, width = 0, height = 0, stride = 1;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y) ||
            !readInt(query, QStringLiteral("width"), &width) ||
            !readInt(query, QStringLiteral("height"), &height) ||
            (query.hasQueryItem(QStringLiteral("stride")) &&
             !readInt(query, QStringLiteral("stride"), &stride)))
            return errorResponse(QStringLiteral("Invalid rainfall raster window"), Status::BadRequest);
        QString error;
        const QByteArray output = this->service.rainfallRunoffWindow(
            id, scenario_id, x, y, width, height, &error, stride);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return HttpResponse(QByteArrayLiteral("application/vnd.aowis.raster-f64le"), output);
    });

    // Nonblocking background calculation, one active task per scenario.
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/redistribution",
                     HttpRequest::Method::Post,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.startRainfallRedistribution(
            id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, result.value(QStringLiteral("cache_ready")).toBool()
            ? Status::Ok : Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/redistribution/status",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.rainfallRedistributionStatus(
            id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/redistribution",
                     HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        if (!this->service.cancelRainfallRedistribution(id, scenario_id, &error))
            return errorResponse(error, statusForError(error, Status::Conflict));
        return jsonResponse(QJsonObject{{QStringLiteral("state"),
            QStringLiteral("cancel_requested")}}, Status::Accepted);
    });

    // Cache-only volume-balance result. GET never triggers computation; use
    // POST and poll the status route before retrieving paginated records.
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/redistribution",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id,
                            const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int offset = 0;
        int limit = 50;
        if ((query.hasQueryItem(QStringLiteral("offset")) &&
             !readInt(query, QStringLiteral("offset"), &offset)) ||
            (query.hasQueryItem(QStringLiteral("limit")) &&
             !readInt(query, QStringLiteral("limit"), &limit)))
            return errorResponse(QStringLiteral("Invalid redistribution pagination"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.rainfallRedistributionReady(
            id, scenario_id, offset, limit, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });


    // Inundation is a separately cached, conservative standing-water
    // reconstruction. POST queues work, GET status is nonblocking and
    // GET depth returns only fully published, checksum-checked raster windows.
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/inundation",
                     HttpRequest::Method::Post,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.startStaticInundation(id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, result.value(QStringLiteral("cache_ready")).toBool()
            ? Status::Ok : Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/inundation/status",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.staticInundationStatus(id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/inundation",
                     HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        if (!this->service.cancelStaticInundation(id, scenario_id, &error))
            return errorResponse(error, statusForError(error, Status::Conflict));
        return jsonResponse(QJsonObject{{QStringLiteral("state"),
            QStringLiteral("cancel_requested")}}, Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/inundation/depth",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id,
                            const HttpRequest &request)
    {
        const QUrlQuery query(request.url());
        int x = 0, y = 0, width = 0, height = 0, stride = 1;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y) ||
            !readInt(query, QStringLiteral("width"), &width) ||
            !readInt(query, QStringLiteral("height"), &height) ||
            (query.hasQueryItem(QStringLiteral("stride")) &&
             !readInt(query, QStringLiteral("stride"), &stride)))
            return errorResponse(QStringLiteral("Invalid inundation raster window"), Status::BadRequest);
        QString error;
        const QByteArray result = this->service.staticInundationDepthWindow(
            id, scenario_id, x, y, width, height, &error, stride);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return HttpResponse(QByteArrayLiteral("application/vnd.aowis.raster-f32le"), result);
    });

    // Water volume and estimated speed: POST queues the calculation, GET follows it.
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/flow", HttpRequest::Method::Post,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.startStormFlow(id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, result.value(QStringLiteral("state")) == QStringLiteral("completed")
            ? Status::Ok : Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/flow", HttpRequest::Method::Get,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        const QJsonObject result = this->service.stormFlowStatus(id, scenario_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/flow", HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &scenario_id)
    {
        QString error;
        if (!this->service.cancelStormFlow(id, scenario_id, &error))
            return errorResponse(error, statusForError(error, Status::Conflict));
        return jsonResponse(QJsonObject{{QStringLiteral("state"), QStringLiteral("canceled")}},
                            Status::Accepted);
    });

    const auto flow_window = [this](AnalysisService::FlowLayer layer)
    {
        return [this, layer](const QString &id, const QString &scenario_id, const HttpRequest &request)
        {
            const QUrlQuery query(request.url());
            int x = 0, y = 0, width = 0, height = 0, stride = 1;
            if (!readInt(query, QStringLiteral("x"), &x) ||
                !readInt(query, QStringLiteral("y"), &y) ||
                !readInt(query, QStringLiteral("width"), &width) ||
                !readInt(query, QStringLiteral("height"), &height) ||
                (query.hasQueryItem(QStringLiteral("stride")) &&
                 !readInt(query, QStringLiteral("stride"), &stride)))
                return errorResponse(QStringLiteral("Invalid storm flow raster window"), Status::BadRequest);
            QString error;
            const QByteArray result = this->service.stormFlowWindow(id, scenario_id,
                layer, x, y, width, height, &error, stride);
            if (!error.isEmpty())
                return errorResponse(error, statusForError(error, Status::InternalServerError));
            return HttpResponse(QByteArrayLiteral("application/vnd.aowis.raster-f32le"), result);
        };
    };
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/flow/volume", HttpRequest::Method::Get,
                     flow_window(AnalysisService::FlowLayer::Volume));
    this->http.route("/v1/jobs/<arg>/rainfall-scenarios/<arg>/flow/speed", HttpRequest::Method::Get,
                     flow_window(AnalysisService::FlowLayer::Speed));

    // Experimental time-dependent lumped-reservoir simulation. Inputs include
    // explicit stage-storage and calibrated controls. POST queues work; GET
    // reads only fully persisted, bounded time-series windows.
    this->http.route("/v1/jobs/<arg>/coupled-simulations", HttpRequest::Method::Post,
                     [this](const QString &id, const HttpRequest &request)
    {
        if (request.body().size() > 256 * 1024)
            return errorResponse(QStringLiteral("Invalid coupled simulation request size"),
                                 Status::BadRequest);
        QJsonParseError parse_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parse_error);
        if (parse_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Invalid coupled simulation JSON"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.startCoupledSimulation(id, document.object(), &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result, Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/coupled-simulations/<arg>",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &simulation_id)
    {
        QString error;
        const QJsonObject result = this->service.coupledSimulationStatus(id, simulation_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/coupled-simulations/<arg>/snapshots",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &simulation_id,
                            const HttpRequest &request)
    {
        const QUrlQuery query(request.url());
        int offset = 0;
        int limit = 25;
        if ((query.hasQueryItem(QStringLiteral("offset")) &&
             !readInt(query, QStringLiteral("offset"), &offset)) ||
            (query.hasQueryItem(QStringLiteral("limit")) &&
             !readInt(query, QStringLiteral("limit"), &limit)))
            return errorResponse(QStringLiteral("Invalid coupled simulation pagination"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.coupledSimulationSnapshots(
            id, simulation_id, offset, limit, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/coupled-simulations/<arg>",
                     HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &simulation_id)
    {
        QString error;
        if (!this->service.cancelCoupledSimulation(id, simulation_id, &error))
            return errorResponse(error, statusForError(error, Status::Conflict));
        return jsonResponse(QJsonObject{{QStringLiteral("state"),
            QStringLiteral("cancel_requested")}}, Status::Accepted);
    });

    // Prefer these asynchronous endpoints for large rasters. Work executes in
    // a bounded service-owned pool; task masks are transient, disk-backed,
    // and entirely independent of the current HTTP adapter.
    this->http.route("/v1/jobs/<arg>/catchment-tasks",
                     HttpRequest::Method::Post,
                     [this](const QString &id, const HttpRequest &request)
    {
        if (request.body().size() > 1024)
            return errorResponse(QStringLiteral("Catchment request too large"), Status::BadRequest);
        QJsonParseError parse_error;
        const QJsonDocument document = QJsonDocument::fromJson(request.body(), &parse_error);
        if (parse_error.error != QJsonParseError::NoError || !document.isObject())
            return errorResponse(QStringLiteral("Invalid catchment JSON"), Status::BadRequest);
        const QJsonObject object = document.object();
        if (!object.value(QStringLiteral("x")).isDouble() ||
            !object.value(QStringLiteral("y")).isDouble() ||
            object.value(QStringLiteral("x")).toDouble() !=
                double(object.value(QStringLiteral("x")).toInt(-1)) ||
            object.value(QStringLiteral("y")).toDouble() !=
                double(object.value(QStringLiteral("y")).toInt(-1)))
            return errorResponse(QStringLiteral("Invalid catchment outlet coordinates"), Status::BadRequest);
        const QJsonValue outline = object.value(QStringLiteral("outline"));
        if (!outline.isUndefined() && !outline.isBool())
            return errorResponse(QStringLiteral("Invalid catchment outline choice"), Status::BadRequest);
        QString error;
        const QJsonObject result = this->service.startCatchment(
            id, object.value(QStringLiteral("x")).toInt(),
            object.value(QStringLiteral("y")).toInt(), &error, outline.toBool());
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::BadRequest));
        return jsonResponse(result, Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/catchment-tasks/<arg>",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        const QJsonObject result = this->service.catchmentTask(id, task_id, &error);
        if (!error.isEmpty()) return errorResponse(error, statusForError(error, Status::NotFound));
        return jsonResponse(result);
    });

    this->http.route("/v1/jobs/<arg>/catchment-tasks/<arg>/mask",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        const auto source = this->service.catchmentTaskMaskFile(id, task_id, &error);
        if (!source)
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return HttpResponse(QByteArrayLiteral("application/vnd.aowis.catchment-u8"), source);
    });

    this->http.route("/v1/jobs/<arg>/catchment-tasks/<arg>/outline",
                     HttpRequest::Method::Get,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        const QJsonObject outline = this->service.catchmentTaskOutline(id, task_id, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return jsonResponse(outline);
    });

    this->http.route("/v1/jobs/<arg>/catchment-tasks/<arg>",
                     HttpRequest::Method::Delete,
                     [this](const QString &id, const QString &task_id)
    {
        QString error;
        if (!this->service.cancelCatchmentTask(id, task_id, &error))
            return errorResponse(error, statusForError(error, Status::NotFound));
        return jsonResponse(this->service.catchmentTask(id, task_id, &error), Status::Accepted);
    });

    this->http.route("/v1/jobs/<arg>/catchment", HttpRequest::Method::Get,
                     [this](const QString &id, const HttpRequest &request)
    {
        const QJsonObject job = this->service.job(id);
        if (job.isEmpty()) return errorResponse(QStringLiteral("Unknown job"), Status::NotFound);
        if (job.value(QStringLiteral("state")) != QStringLiteral("completed"))
            return errorResponse(QStringLiteral("Analysis not completed"), Status::Conflict);
        const QUrlQuery query(request.url());
        int x = 0, y = 0;
        if (!readInt(query, QStringLiteral("x"), &x) ||
            !readInt(query, QStringLiteral("y"), &y))
            return errorResponse(QStringLiteral("Invalid catchment outlet"), Status::BadRequest);
        QString error;
        const QByteArray data = this->service.catchment(id, x, y, &error);
        if (!error.isEmpty())
            return errorResponse(error, statusForError(error, Status::InternalServerError));
        return HttpResponse(QByteArrayLiteral("application/vnd.aowis.catchment-u8"), data);
    });
}
} // namespace Aowis::Hydrology

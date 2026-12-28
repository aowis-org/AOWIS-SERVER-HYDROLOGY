#include "server.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <cstddef>
#include <string>

namespace Aowis::Hydrology
{
namespace
{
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
    : config(config), service(serviceConfig(config)),
      api(this->service, serviceConfig(config), QJsonObject{
          {QStringLiteral("http_workers"), config.http_workers},
          {QStringLiteral("http_max_queued_requests"), config.http_max_queued_requests},
          {QStringLiteral("authentication_required"), !config.api_key.isEmpty()}})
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
    for (const Api::Route &route : this->api.routes())
        this->http.add(route);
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
} // namespace Aowis::Hydrology

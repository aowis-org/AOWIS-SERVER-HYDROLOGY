#ifndef AOWIS_HYDROLOGY_API_H
#define AOWIS_HYDROLOGY_API_H

#include <aowis/hydrology/api_message.h>
#include <aowis/hydrology/service.h>

#include <QJsonObject>
#include <QString>

#include <functional>
#include <type_traits>
#include <utility>
#include <vector>

namespace Aowis::Hydrology
{

// The requests that clients send to Hydrology and their answers. The HTTP
// server passes on what it receives; an application that contains Hydrology
// calls handle(), which opens no connection. Both have the same behaviour.
class Api final
{
public:
    using Method = ApiRequest::Method;
    // Empty unless the pattern has that many <arg> parts.
    using Handler = std::function<ApiResponse(const QString &first, const QString &second,
                                             const ApiRequest &request)>;
    struct Route
    {
        QString pattern; // such as /v1/jobs/<arg>/raster/<arg>
        Method method = Method::Get;
        Handler handler;
    };

    // The service must outlive this object. transport_status is added to the
    // answer of /status.
    explicit Api(AnalysisService &service, const ServiceConfig &config,
                 const QJsonObject &transport_status = {});
    Api(const Api &) = delete;
    Api &operator=(const Api &) = delete;

    const std::vector<Route> &routes() const { return this->route_list; }
    // Runs on the calling thread and can take a while. Thread-safe.
    ApiResponse handle(Method method, const ApiRequest &request) const;

private:
    template <typename F>
    void route(const char *pattern, Method method, F handler)
    {
        this->route_list.push_back({QString::fromLatin1(pattern), method,
            [handler = std::move(handler)](const QString &first, const QString &second,
                                           const ApiRequest &request) -> ApiResponse
            {
                if constexpr (std::is_invocable_v<F, const QString &, const QString &, const ApiRequest &>)
                    return handler(first, second, request);
                else if constexpr (std::is_invocable_v<F, const QString &, const QString &>)
                    return handler(first, second);
                else if constexpr (std::is_invocable_v<F, const QString &, const ApiRequest &>)
                    return handler(first, request);
                else if constexpr (std::is_invocable_v<F, const QString &>)
                    return handler(first);
                else if constexpr (std::is_invocable_v<F, const ApiRequest &>)
                    return handler(request);
                else
                    return handler();
            }});
    }

    AnalysisService &service;
    ServiceConfig config;
    QJsonObject transport_status;
    std::vector<Route> route_list;
};

} // namespace Aowis::Hydrology
#endif

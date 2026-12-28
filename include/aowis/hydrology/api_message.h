#ifndef AOWIS_HYDROLOGY_API_MESSAGE_H
#define AOWIS_HYDROLOGY_API_MESSAGE_H

// Requests and answers of the Hydrology API (api.h), without any transport.
// Header-only and Qt Core only.
#include <aowis/hydrology/http_status.h>

#include <QByteArray>
#include <QFile>
#include <QJsonObject>
#include <QUrl>

#include <memory>
#include <utility>

namespace Aowis::Hydrology
{
class ApiRequest
{
public:
    enum class Method { Get, Post, Patch, Delete };
    // The target is the path with its query, such as /v1/storms?project_id=1.
    explicit ApiRequest(QUrl target, QByteArray body = {})
        : content(std::move(body)), target(std::move(target)) {}
    const QByteArray &body() const { return this->content; }
    const QUrl &url() const { return this->target; }

private:
    QByteArray content;
    QUrl target;
};

// JSON stays an object, so that a caller in the same process gets it without
// writing and parsing text. Other answers are bytes or an open file.
class ApiResponse
{
public:
    using StatusCode = HttpStatus;
    ApiResponse(QJsonObject json, StatusCode status = StatusCode::Ok)
        : mime_type(QByteArrayLiteral("application/json")), object(std::move(json)), code(status) {}
    ApiResponse(QByteArray mime, QByteArray body, StatusCode status = StatusCode::Ok)
        : mime_type(std::move(mime)), data(std::move(body)), code(status) {}
    ApiResponse(QByteArray mime, std::shared_ptr<QFile> source, StatusCode status = StatusCode::Ok)
        : mime_type(std::move(mime)), source(std::move(source)), code(status) {}

    int status() const { return int(this->code); }
    const QByteArray &mime() const { return this->mime_type; }
    bool isJson() const { return this->mime_type == "application/json"; }
    const QJsonObject &json() const { return this->object; }
    const QByteArray &bytes() const { return this->data; }
    // Open for reading, or null.
    const std::shared_ptr<QFile> &file() const { return this->source; }

private:
    QByteArray mime_type;
    QJsonObject object;
    QByteArray data;
    std::shared_ptr<QFile> source;
    StatusCode code;
};
} // namespace Aowis::Hydrology
#endif

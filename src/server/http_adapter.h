#ifndef AOWIS_HYDROLOGY_HTTP_ADAPTER_H
#define AOWIS_HYDROLOGY_HTTP_ADAPTER_H

// Offers the routes of the Hydrology API (api.h) through cpp-httplib.
// There is no Qt HttpServer dependency and no QObjects cross HTTP threads.
#include <httplib.h>
#include <aowis/hydrology/api.h>

#include <QByteArray>
#include <QFile>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QString>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <string>

namespace Aowis::Hydrology
{
inline void writeResponse(const ApiResponse &answer, httplib::Response &output)
{
    output.status = answer.status();
    const std::string mime = answer.mime().toStdString();
    if (answer.file())
    {
        // File is already opened under the service's task-eviction lock.
        // The content provider owns it until the response is finished;
        // its only allocation is one <=64 KiB read at a time.
        auto source = answer.file();
        auto read_lock = std::make_shared<QMutex>();
        const qint64 total = source->size();
        output.set_content_provider(size_t(total), mime,
            [source, read_lock, total](size_t offset, size_t length, httplib::DataSink &sink)
            {
                if (offset > size_t(total) || length > size_t(total) - offset)
                    return false;
                QMutexLocker guard(read_lock.get());
                if (!source->seek(qint64(offset))) return false;
                const qsizetype chunk_size = qsizetype(std::min<size_t>(length, 64 * 1024));
                const QByteArray chunk = source->read(chunk_size);
                return chunk.size() == chunk_size &&
                    sink.write(chunk.constData(), size_t(chunk.size()));
            });
        return;
    }
    const QByteArray data = answer.isJson()
        ? QJsonDocument(answer.json()).toJson(QJsonDocument::Compact) : answer.bytes();
    if (data.size() <= 64 * 1024)
    {
        output.set_content(std::string(data.constData(), size_t(data.size())), mime);
        return;
    }
    // Stream large answers without duplicating the full QByteArray in an
    // additional std::string response buffer.
    auto payload = std::make_shared<QByteArray>(data);
    output.set_content_provider(size_t(payload->size()), mime,
        [payload](size_t offset, size_t length, httplib::DataSink &sink)
        {
            if (offset > size_t(payload->size()) ||
                length > size_t(payload->size()) - offset) return false;
            return sink.write(payload->constData() + offset, length);
        });
}

class HttpAdapter final : public httplib::Server
{
public:
    void add(const Api::Route &route)
    {
        std::string target = route.pattern.toStdString();
        size_t position = 0;
        size_t index = 0;
        while ((position = target.find("<arg>", position)) != std::string::npos)
        {
            const std::string name = ":arg" + std::to_string(index++);
            target.replace(position, 5, name);
            position += name.length();
        }
        const Handler bridge = [handler = route.handler](const httplib::Request &request,
                                                        httplib::Response &response)
        {
            const auto argument = [&request](const char *name)
            {
                const auto it = request.path_params.find(name);
                return it == request.path_params.end()
                    ? QString() : QString::fromUtf8(it->second.data(), qsizetype(it->second.size()));
            };
            const ApiRequest input(
                QUrl::fromEncoded(QByteArray(request.target.data(), qsizetype(request.target.size()))),
                QByteArray(request.body.data(), qsizetype(request.body.size())));
            writeResponse(handler(argument("arg0"), argument("arg1"), input), response);
        };
        switch (route.method)
        {
        case ApiRequest::Method::Get: Get(target, bridge); break;
        case ApiRequest::Method::Post: Post(target, bridge); break;
        case ApiRequest::Method::Patch: Patch(target, bridge); break;
        case ApiRequest::Method::Delete: Delete(target, bridge); break;
        }
    }
};
} // namespace Aowis::Hydrology
#endif

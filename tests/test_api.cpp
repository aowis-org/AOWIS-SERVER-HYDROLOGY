// The API without HTTP: finding the route of a request and its answers.
// tests/test_http_contract.py covers what the routes do.
#include <aowis/hydrology/api.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <iostream>

namespace
{
using namespace Aowis::Hydrology;
using Method = ApiRequest::Method;

bool check(bool valid, const char *message)
{
    if (!valid) std::cerr << message << '\n';
    return valid;
}

ApiResponse ask(const Api &api, Method method, const char *target, const QJsonObject &body = {})
{
    return api.handle(method, ApiRequest(QUrl(QString::fromLatin1(target)),
        body.isEmpty() ? QByteArray() : QJsonDocument(body).toJson()));
}

bool failed(const ApiResponse &response, int status)
{
    return response.status() == status && response.isJson() &&
        !response.json().value(QStringLiteral("error")).toString().isEmpty();
}
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    QTemporaryDir folder;
    ServiceConfig config;
    config.output_directory = folder.path();
    AnalysisService service(config);
    QString error;
    if (!check(folder.isValid() && service.initialize(&error), "The service did not start"))
        return 1;
    const Api api(service, config, {{QStringLiteral("transport"), QStringLiteral("none")}});

    bool valid = true;
    const ApiResponse status = ask(api, Method::Get, "/status");
    valid &= check(status.status() == 200 && status.isJson() &&
        status.json().value(QStringLiteral("saved_storms")).toBool() &&
        status.json().value(QStringLiteral("transport")) == QStringLiteral("none"), "Wrong /status");

    const QJsonObject settings{{QStringLiteral("name"), QStringLiteral("Rain & more")},
        {QStringLiteral("project_id"), QStringLiteral("a b")}, {QStringLiteral("depth_mm"), 20.0},
        {QStringLiteral("duration_seconds"), 3600.0}, {QStringLiteral("effective_runoff_fraction"), 1.0}};
    const ApiResponse created = ask(api, Method::Post, "/v1/storms", settings);
    const QByteArray storm = "/v1/storms/" + created.json().value(QStringLiteral("id")).toString().toLatin1();
    valid &= check(created.status() == 201 && storm.size() > 36, "The storm was not created");
    valid &= check(ask(api, Method::Get, storm.constData()).json().value(QStringLiteral("name")) ==
        settings.value(QStringLiteral("name")), "The storm was not found");
    valid &= check(ask(api, Method::Get, "/v1/storms?project_id=a%20b").json()
        .value(QStringLiteral("storms")).toArray().size() == 1 &&
        ask(api, Method::Get, "/v1/storms?project_id=other").json()
        .value(QStringLiteral("storms")).toArray().isEmpty(), "The query was not used");
    valid &= check(ask(api, Method::Patch, storm.constData(), {{QStringLiteral("depth_mm"), 30.0}})
        .json().value(QStringLiteral("depth_mm")).toDouble() == 30.0, "The storm was not changed");
    // One <arg> is one part of a path, and a longer path is another route.
    valid &= check(failed(ask(api, Method::Delete, (storm + "/calculation").constData()), 409),
        "Canceling nothing was accepted");
    valid &= check(ask(api, Method::Delete, storm.constData()).status() == 200 &&
        failed(ask(api, Method::Get, storm.constData()), 404), "The storm was not deleted");

    valid &= check(failed(ask(api, Method::Get, "/v1/nothing"), 404) &&
        failed(ask(api, Method::Get, "/v1/storms/"), 404), "An unknown path was answered");
    valid &= check(ask(api, Method::Delete, "/status").status() >= 400, "/status was deleted");
    valid &= check(failed(api.handle(Method::Post, ApiRequest(QUrl(QStringLiteral("/v1/storms")), "{")), 400),
        "Broken JSON was accepted");
    return valid ? 0 : 1;
}

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/service.h>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>

#include <atomic>
#include <cassert>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Aowis::Hydrology;

namespace
{
// Terrain with a pit in the middle; can be held back or made to fail.
struct Terrain
{
    std::atomic<int> reads {0};
    std::atomic<bool> hold {false};
    std::atomic<bool> fail {false};
};

ServiceConfig configuration(const QString &folder, Terrain &terrain)
{
    ServiceConfig config;
    config.output_directory = folder;
    config.maximum_cells = 100000;
    config.terrain_reader = [&terrain](const ElevationGrid &geometry, const QString &,
                                       const std::atomic<bool> &cancelled)
    {
        ++terrain.reads;
        while (terrain.hold.load() && !cancelled.load()) QThread::msleep(5);
        if (cancelled.load()) throw std::runtime_error("Job canceled");
        if (terrain.fail.load()) throw std::runtime_error("Map is offline");
        ElevationGrid grid = geometry;
        for (std::uint32_t y = 0; y < grid.rows; ++y)
            for (std::uint32_t x = 0; x < grid.columns; ++x)
            {
                const float dx = float(x) - float(grid.columns) / 2;
                const float dy = float(y) - float(grid.rows) / 2;
                grid.elevations_m.push_back(100.0f + std::min(20.0f, (dx * dx + dy * dy) * 0.2f)
                                            - float(x) * 0.01f);
            }
        return grid;
    };
    return config;
}

std::unique_ptr<AnalysisService> startService(const QString &folder, Terrain &terrain)
{
    auto service = std::make_unique<AnalysisService>(configuration(folder, terrain));
    QString error;
    assert(service->initialize(&error));
    return service;
}

QJsonObject area(double west, double south, double size)
{
    const double east = west + size, north = south + size;
    return {{"type", "Polygon"}, {"coordinates", QJsonArray{QJsonArray{
        QJsonArray{west, south}, QJsonArray{east, south}, QJsonArray{east, north},
        QJsonArray{west, north}, QJsonArray{west, south}}}}};
}

QJsonObject settings(const QString &name, double depth_mm = 20.0)
{
    return {{"name", name}, {"project_id", "project-a"}, {"geometry", area(8.0, 50.0, 0.01)},
            {"depth_mm", depth_mm}, {"duration_seconds", 3600},
            {"effective_runoff_fraction", 0.5}, {"grid_mode", "requested"}, {"resolution_m", 30}};
}

QString idOf(const QJsonObject &storm) { return storm.value("id").toString(); }
QString stateOf(const QJsonObject &storm) { return storm.value("state").toString(); }

QJsonObject create(AnalysisService &service, const QJsonObject &request)
{
    QString error;
    const QJsonObject storm = service.createStorm(request, &error);
    if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
    return storm;
}

QJsonObject waitUntilIdle(const AnalysisService &service, const QString &id)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 20000)
    {
        QString error;
        const QJsonObject storm = service.storm(id, &error);
        assert(error.isEmpty());
        if (stateOf(storm) != "calculating") return storm;
        assert(storm.value("calculation").isObject());
        QThread::msleep(5);
    }
    throw std::runtime_error("Storm calculation timed out");
}

QJsonObject calculate(AnalysisService &service, const QString &id)
{
    QString error;
    const QJsonObject started = service.calculateStorm(id, &error);
    assert(error.isEmpty() && !started.isEmpty());
    const QJsonObject storm = waitUntilIdle(service, id);
    if (stateOf(storm) != "ready")
        throw std::runtime_error(storm.value("error").toString().toStdString());
    return storm;
}

QStringList analyses(const QString &folder)
{
    QStringList ids;
    for (const QString &name : QDir(folder).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        if (!QUuid(name).isNull()) ids.append(name);
    return ids;
}

QStringList scenarios(const QString &folder, const QString &job)
{
    return QDir(folder + "/" + job + "/rainfall-scenarios").entryList(
        QDir::Dirs | QDir::NoDotAndDotDot);
}

template <typename Condition>
void eventually(const Condition &condition)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition())
    {
        assert(timer.elapsed() < 10000);
        QThread::msleep(5);
    }
}

QJsonObject resultOf(const QJsonObject &storm) { return storm.value("result").toObject(); }

void testEditing()
{
    QTemporaryDir folder;
    Terrain terrain;
    const auto service = startService(folder.path(), terrain);
    QString error;
    for (const QJsonObject &bad : {
             QJsonObject{}, settings(""), settings("a\nb"),
             QJsonObject{{"name", "no rain"}},
             [] { QJsonObject s = settings("x"); s["depht_mm"] = 3; return s; }(),
             [] { QJsonObject s = settings("x"); s["effective_runoff_fraction"] = 2; return s; }(),
             [] { QJsonObject s = settings("x"); s["grid_mode"] = "native"; return s; }(),
             [] { QJsonObject s = settings("x"); s["geometry"] = QJsonObject{{"type", "Point"}}; return s; }()})
    {
        assert(service->createStorm(bad, &error).isEmpty());
        assert(error.startsWith("Invalid"));
    }
    // A storm can be saved before its area is drawn, but not calculated.
    QJsonObject request = settings("Draft");
    request.remove("geometry");
    const QString id = idOf(create(*service, request));
    assert(stateOf(service->storm(id, &error)) == "not_calculated");
    assert(service->storm(id, &error).value("geometry").isNull());
    assert(service->calculateStorm(id, &error).isEmpty() && error.startsWith("Invalid storm"));

    QJsonObject storm = service->updateStorm(id, {{"name", "Renamed"},
        {"geometry", area(8.0, 50.0, 0.01)}}, &error);
    assert(error.isEmpty() && storm.value("name") == "Renamed");
    assert(storm.value("depth_mm").toDouble() == 20.0);
    assert(storm.value("bounds").toObject().value("east").toDouble() == 8.01);
    // A refused change leaves the storm as it was.
    assert(service->updateStorm(id, {{"name", "Other"}, {"depth_mm", -1}}, &error).isEmpty());
    assert(service->storm(id, &error) == storm);

    QJsonObject other = settings("another");
    other["project_id"] = "project-b";
    create(*service, other);
    assert(service->storms().size() == 2);
    assert(service->storms()[0].toObject().value("name") == "another"); // sorted by name
    assert(service->storms(QString("project-a")).size() == 1);
    assert(!service->storms()[0].toObject().contains("geometry"));
    assert(service->storms(QString()).isEmpty());
    assert(service->storm("unknown", &error).isEmpty() && error == "Unknown storm");
    assert(!service->cancelStormCalculation(id, &error) && error.startsWith("No active"));
    assert(terrain.reads == 0 && analyses(folder.path()).isEmpty());
}

void testCalculationAndCleanup()
{
    QTemporaryDir folder;
    Terrain terrain;
    const auto service = startService(folder.path(), terrain);
    QString error;
    // An analysis made without a storm must survive everything below.
    AnalysisRequest manual;
    manual.west = 8.0; manual.south = 50.0; manual.east = 8.01; manual.north = 50.01;
    const QString manual_job = service->submit(manual, &error);
    eventually([&] { return service->job(manual_job).value("state") == "completed"; });
    const QString manual_scenario =
        service->createRainfallScenario(manual_job, settings("manual"), &error).value("id").toString();
    assert(!manual_scenario.isEmpty() && terrain.reads == 1);

    const QString id = idOf(create(*service, settings("Storm")));
    const QJsonObject first = calculate(*service, id);
    const QString job = resultOf(first).value("job_id").toString();
    const QString first_scenario = resultOf(first).value("scenario_id").toString();
    assert(terrain.reads == 2 && job != manual_job);
    assert(resultOf(first).value("depth_available").toBool());
    assert(!resultOf(first).value("outdated").toBool());
    // The result is read through the ordinary analysis methods.
    const QByteArray depth = service->staticInundationDepthWindow(
        job, first_scenario, 0, 0, 10, 10, &error);
    assert(depth.size() == 400 && error.isEmpty());
    // Storm-owned terrain takes no scenarios of others.
    assert(service->createRainfallScenario(job, settings("x"), &error).isEmpty());
    assert(error.startsWith("Invalid rainfall scenario"));
    assert(service->startRainfallScenario(job, settings("x"), &error).isEmpty());
    assert(error.startsWith("Invalid rainfall scenario"));
    // Calculating a ready storm again does nothing.
    assert(service->calculateStorm(id, &error) == first);

    // Renaming keeps the result; new rain makes it outdated but still viewable.
    assert(stateOf(service->updateStorm(id, {{"name", "Big"}}, &error)) == "ready");
    const QJsonObject edited = service->updateStorm(id, {{"depth_mm", 40}}, &error);
    assert(stateOf(edited) == "outdated" && resultOf(edited).value("outdated").toBool());
    assert(resultOf(edited).value("settings").toObject().value("depth_mm") == 20);
    assert(stateOf(service->updateStorm(id, {{"depth_mm", 20}}, &error)) == "ready");
    service->updateStorm(id, {{"depth_mm", 40}}, &error);

    // Recalculation reuses the terrain and removes the old result.
    const QJsonObject second = calculate(*service, id);
    const QString second_scenario = resultOf(second).value("scenario_id").toString();
    assert(terrain.reads == 2 && resultOf(second).value("job_id") == job);
    assert(scenarios(folder.path(), job) == QStringList{second_scenario});
    assert(resultOf(second).value("effective_runoff_volume_m3").toDouble() >
           1.9 * resultOf(first).value("effective_runoff_volume_m3").toDouble());
    assert(service->staticInundationDepthWindow(
        job, first_scenario, 0, 0, 10, 10, &error).isEmpty());
    assert(error == "Unknown rainfall scenario UUID");

    // A duplicate shows the same result at once; each keeps what it needs.
    const QJsonObject copy = service->duplicateStorm(id, {{"name", "Copy"}}, &error);
    assert(stateOf(copy) == "ready" && idOf(copy) != id && copy.value("name") == "Copy");
    service->updateStorm(id, {{"depth_mm", 10}}, &error);
    calculate(*service, id);
    assert(scenarios(folder.path(), job).size() == 2 && terrain.reads == 2);
    assert(service->deleteStorm(id, &error));
    assert(!service->deleteStorm(id, &error) && error == "Unknown storm");
    assert(scenarios(folder.path(), job) == QStringList{second_scenario});
    assert(stateOf(service->storm(idOf(copy), &error)) == "ready");

    // Moving the area needs new terrain; the old one goes with the old result.
    service->updateStorm(idOf(copy), {{"geometry", area(8.5, 50.0, 0.01)}}, &error);
    const QString moved = resultOf(calculate(*service, idOf(copy))).value("job_id").toString();
    assert(terrain.reads == 3 && moved != job);
    assert(service->job(job).isEmpty() && !QDir(folder.path() + "/" + job).exists());

    // A missing result file is noticed and can be calculated again.
    const QString scenario = scenarios(folder.path(), moved).first();
    assert(QFile::remove(folder.path() + "/" + moved + "/rainfall-scenarios/" + scenario +
                         "/inundation-v2.json"));
    const QJsonObject damaged = service->storm(idOf(copy), &error);
    assert(stateOf(damaged) == "failed" && damaged.value("result").isNull());
    calculate(*service, idOf(copy));
    assert(terrain.reads == 3 && scenarios(folder.path(), moved).size() == 1);

    assert(service->deleteStorm(idOf(copy), &error));
    assert(analyses(folder.path()) == QStringList{manual_job});
    assert(scenarios(folder.path(), manual_job) == QStringList{manual_scenario});
    assert(QDir(folder.path() + "/storms").isEmpty());
}

void testRunningCalculations()
{
    QTemporaryDir folder;
    Terrain terrain;
    const auto service = startService(folder.path(), terrain);
    QString error;
    const QString id = idOf(create(*service, settings("Storm")));

    // Canceling returns at once and leaves nothing on disk.
    terrain.hold = true;
    assert(stateOf(service->calculateStorm(id, &error)) == "calculating");
    eventually([&] { return terrain.reads == 1; });
    const QJsonObject calculation = service->storm(id, &error).value("calculation").toObject();
    assert(calculation.value("stage") == "terrain" && calculation.value("detail") == "fetching-terrain");
    assert(service->cancelStormCalculation(id, &error));
    assert(stateOf(service->storm(id, &error)) == "not_calculated");
    eventually([&] { return analyses(folder.path()).isEmpty(); });

    // Edits during a calculation make its result outdated.
    service->calculateStorm(id, &error);
    eventually([&] { return terrain.reads == 2; });
    assert(stateOf(service->updateStorm(id, {{"depth_mm", 30}}, &error)) == "calculating");
    terrain.hold = false;
    assert(stateOf(waitUntilIdle(*service, id)) == "outdated");

    // Calculating again after an edit replaces the running calculation, while
    // the previous result stays viewable.
    terrain.hold = true;
    service->updateStorm(id, {{"geometry", area(8.2, 50.0, 0.01)}}, &error);
    service->calculateStorm(id, &error);
    eventually([&] { return terrain.reads == 3; });
    service->updateStorm(id, {{"geometry", area(8.3, 50.0, 0.01)}}, &error);
    const QJsonObject restarted = service->calculateStorm(id, &error);
    assert(stateOf(restarted) == "calculating" && restarted.value("result").isObject());
    terrain.hold = false;
    const QJsonObject final_storm = waitUntilIdle(*service, id);
    assert(stateOf(final_storm) == "ready" && terrain.reads == 4);
    assert(analyses(folder.path()) == QStringList{resultOf(final_storm).value("job_id").toString()});

    // A failure is reported and keeps the previous result.
    terrain.fail = true;
    service->updateStorm(id, {{"geometry", area(8.4, 50.0, 0.01)}}, &error);
    service->calculateStorm(id, &error);
    const QJsonObject failed = waitUntilIdle(*service, id);
    assert(stateOf(failed) == "failed" && failed.value("error") == "Map is offline");
    assert(resultOf(failed).value("outdated").toBool());
    assert(analyses(folder.path()).size() == 1);
    terrain.fail = false;

    // Deleting a storm during its calculation removes everything.
    terrain.hold = true;
    const int reads = terrain.reads;
    service->calculateStorm(id, &error);
    eventually([&] { return terrain.reads == reads + 1; });
    assert(service->deleteStorm(id, &error));
    eventually([&] { return analyses(folder.path()).isEmpty(); });
}

void testRestart()
{
    QTemporaryDir folder;
    Terrain terrain;
    QString error, ready, outdated, interrupted, kept_job, lost_job;
    {
        const auto service = startService(folder.path(), terrain);
        ready = idOf(create(*service, settings("Ready")));
        kept_job = resultOf(calculate(*service, ready)).value("job_id").toString();
        outdated = idOf(service->duplicateStorm(ready, {{"name", "Outdated"}, {"depth_mm", 5}}, &error));
        interrupted = idOf(create(*service, settings("Interrupted")));
        service->updateStorm(interrupted, {{"geometry", area(9.0, 50.0, 0.01)}}, &error);
        terrain.hold = true;
        service->calculateStorm(interrupted, &error);
        eventually([&] { return terrain.reads == 2; });
        // The service stops here, in the middle of a calculation.
    }
    terrain.hold = false;
    // A result nobody refers to, as left behind by a killed server.
    const QString orphan = folder.path() + "/" + kept_job + "/rainfall-scenarios/" +
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    assert(QDir().mkpath(orphan) && analyses(folder.path()).size() == 2);
    {
        const auto service = startService(folder.path(), terrain);
        assert(analyses(folder.path()) == QStringList{kept_job} && !QDir(orphan).exists());
        const QJsonObject storm = service->storm(ready, &error);
        assert(stateOf(storm) == "ready" && stateOf(service->storm(outdated, &error)) == "outdated");
        const QJsonObject failed = service->storm(interrupted, &error);
        assert(stateOf(failed) == "failed" && failed.value("error").toString().contains("stopped"));
        // Terrain reuse also works across a restart.
        const QJsonObject recalculated = calculate(*service, outdated);
        assert(resultOf(recalculated).value("job_id") == kept_job && terrain.reads == 2);
        assert(!service->staticInundationDepthWindow(kept_job,
            resultOf(storm).value("scenario_id").toString(), 0, 0, 5, 5, &error).isEmpty());
        calculate(*service, interrupted);
        assert(terrain.reads == 3);
    }
    // With an unreadable storm nothing is cleaned up: it may own the leftovers.
    {
        QFile file(folder.path() + "/storms/" + ready + ".json");
        assert(file.open(QIODevice::WriteOnly) && file.write("{") == 1);
        file.close();
        assert(QFile::remove(folder.path() + "/storms/" + outdated + ".json"));
        const auto service = startService(folder.path(), terrain);
        assert(service->storms().size() == 1 && analyses(folder.path()).size() == 2);
        assert(scenarios(folder.path(), kept_job).size() == 2);
    }
}

// A storm that does not fit into the free memory is calculated in chunks, with the
// same result, but only if that is allowed.
void testChunks()
{
    Terrain terrain;
    QTemporaryDir normal_folder, small_folder;
    ServiceConfig config = configuration(normal_folder.path(), terrain);
    config.maximum_cells = 0;
    AnalysisService normal(config);
    config.output_directory = small_folder.path();
    config.maximum_memory_bytes = 70000000; // 6 MB more than is always needed
    AnalysisService small(config);
    QString error;
    assert(normal.initialize(&error) && small.initialize(&error));

    QJsonObject request = settings("Small");
    const QString fitting = idOf(create(small, request));
    assert(small.stormEstimate(fitting, &error).value("feasible").toBool());
    assert(small.stormEstimate(fitting, &error).value("chunks").isNull());
    calculate(small, fitting);

    request = settings("Large", 150.0);
    request.insert("geometry", area(8.0, 50.0, 0.3));
    const QString normal_id = idOf(create(normal, request));
    const QString id = idOf(create(small, request));
    const QJsonObject expected = resultOf(calculate(normal, normal_id));

    const QJsonObject estimate = small.stormEstimate(id, &error);
    assert(!estimate.value("feasible").toBool() && estimate.value("obstacle") == "memory");
    const QJsonObject chunks = estimate.value("chunks").toObject();
    assert(chunks.value("feasible").toBool());
    assert(chunks.value("seconds").toDouble() > 0.0);
    assert(chunks.value("disk_bytes").toDouble() > estimate.value("disk_bytes").toDouble());
    assert(small.calculateStorm(id, &error).isEmpty() && error.startsWith("Storm needs chunks"));
    assert(stateOf(small.storm(id, &error)) == "not_calculated");

    terrain.hold = true;
    const QJsonObject started = small.calculateStorm(id, &error, true);
    assert(error.isEmpty() && stateOf(started) == "calculating");
    eventually([&]
    {
        return small.storm(id, &error).value("calculation").toObject().value("in_chunks").toBool();
    });
    terrain.hold = false;
    const QJsonObject storm = waitUntilIdle(small, id);
    assert(stateOf(storm) == "ready");
    const QJsonObject result = resultOf(storm);
    const QString job = result.value("job_id").toString(), scenario = result.value("scenario_id").toString();
    const QString normal_job = expected.value("job_id").toString();
    const QString normal_scenario = expected.value("scenario_id").toString();
    const QJsonObject files = small.job(job).value("artifact_integrity").toObject();
    const QJsonObject normal_files = normal.job(normal_job).value("artifact_integrity").toObject();
    assert(files.size() == normal_files.size());
    for (const QString &name : files.keys()) // the basins are numbered differently
        if (name != "basins.aowbin") assert(files.value(name) == normal_files.value(name));
    assert(small.job(job).value("basin_count") == normal.job(normal_job).value("basin_count"));

    const auto bytesOf = [](const AnalysisService &service, const QString &job_id, const QString &scenario_id)
    {
        QString problem;
        const QByteArray depth = service.staticInundationDepthWindow(job_id, scenario_id, 200, 200, 300, 300, &problem);
        assert(problem.isEmpty() && depth.size() == 360000);
        return depth;
    };
    assert(bytesOf(small, job, scenario) == bytesOf(normal, normal_job, normal_scenario));
    assert(result.value("reconstructed_volume_m3") == expected.value("reconstructed_volume_m3"));

    // What is calculated later needs no confirmation.
    const auto flowOf = [](AnalysisService &service, const QString &job_id, const QString &scenario_id)
    {
        QString problem;
        service.startStormFlow(job_id, scenario_id, &problem);
        eventually([&]
        { return service.stormFlowStatus(job_id, scenario_id, &problem).value("state") == "completed"; });
        return service.stormFlowWindow(job_id, scenario_id, AnalysisService::FlowLayer::Volume,
                                       200, 200, 300, 300, &problem);
    };
    assert(flowOf(small, job, scenario) == flowOf(normal, normal_job, normal_scenario));
    // Only results are left on the disk.
    for (const QString &name : QDir(small_folder.path() + "/" + job).entryList(QDir::Files | QDir::Hidden))
        assert(!name.startsWith(".cells"));
}

// Readers keep reading while results are replaced and deleted. A read either
// returns the complete window or an error, and no files are left behind.
void testReadersDuringRemoval()
{
    QTemporaryDir folder;
    Terrain terrain;
    const auto service = startService(folder.path(), terrain);
    QString error;
    const QString id = idOf(create(*service, settings("Storm")));
    calculate(*service, id);
    std::atomic<bool> stop {false};
    std::atomic<int> successes {0};
    std::vector<std::thread> readers;
    for (int index = 0; index < 4; ++index)
        readers.emplace_back([&]
        {
            while (!stop.load())
            {
                QString problem;
                const QJsonObject result = resultOf(service->storm(id, &problem));
                const QString job = result.value("job_id").toString();
                const QString scenario = result.value("scenario_id").toString();
                if (job.isEmpty()) continue;
                const QByteArray depth = service->staticInundationDepthWindow(
                    job, scenario, 0, 0, 20, 20, &problem);
                assert(depth.size() == (problem.isEmpty() ? 1600 : 0));
                const QByteArray runoff = service->rainfallRunoffWindow(
                    job, scenario, 0, 0, 20, 20, &problem);
                assert(runoff.size() == (problem.isEmpty() ? 3200 : 0));
                if (problem.isEmpty()) ++successes;
                else assert(problem.startsWith("Unknown"));
                service->basins(job, 0, 5, &problem);
                service->startRainfallRedistribution(job, scenario, &problem);
            }
        });
    for (int round = 1; round <= 12; ++round)
    {
        service->updateStorm(id, {{"depth_mm", 20 + round},
            {"geometry", area(8.0 + (round / 3) * 0.1, 50.0, 0.01)}}, &error);
        calculate(*service, id);
    }
    assert(service->deleteStorm(id, &error));
    QThread::msleep(50);
    stop = true;
    for (std::thread &reader : readers) reader.join();
    assert(successes > 0);
    eventually([&] { return analyses(folder.path()).isEmpty(); });
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    testEditing();
    testCalculationAndCleanup();
    testRunningCalculations();
    testRestart();
    testReadersDuringRemoval();
    testChunks();
    return 0;
}

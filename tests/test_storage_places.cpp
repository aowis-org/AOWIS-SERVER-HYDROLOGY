// Storage places: storms in several folders, drives that come and go, and moves
// that are canceled, interrupted or impossible.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <aowis/hydrology/api.h>
#include <aowis/hydrology/service.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>

#include <atomic>
#include <cassert>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace Aowis::Hydrology;

namespace
{
std::atomic<bool> hold_terrain {false};

std::unique_ptr<AnalysisService> start(const QString &folder)
{
    ServiceConfig config;
    config.output_directory = folder;
    config.maximum_cells = 100000;
    config.storage_places = true;
    config.terrain_reader = [](const ElevationGrid &geometry, const QString &, const std::atomic<bool> &cancelled)
    {
        while (hold_terrain.load() && !cancelled.load()) QThread::msleep(5);
        if (cancelled.load()) throw std::runtime_error("Job canceled");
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
    auto service = std::make_unique<AnalysisService>(config);
    QString error;
    const bool started = service->initialize(&error);
    if (!started) std::cerr << error.toStdString() << '\n';
    assert(started);
    return service;
}

void eventually(const std::function<bool()> &condition)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition())
    {
        if (timer.elapsed() > 20000) throw std::runtime_error("Timed out");
        QThread::msleep(5);
    }
}

QString idOf(const QJsonObject &object) { return object.value("id").toString(); }
QString stateOf(const QJsonObject &object) { return object.value("state").toString(); }

QJsonObject storm(const AnalysisService &service, const QString &id)
{
    QString error;
    return service.storm(id, &error);
}

QString create(AnalysisService &service, const QString &name, double west)
{
    const auto corner = [](double x, double y) { return QJsonArray{x, y}; };
    QString error;
    const QJsonObject created = service.createStorm({{"name", name}, {"depth_mm", 20}, {"duration_seconds", 3600},
        {"effective_runoff_fraction", 0.5}, {"grid_mode", "requested"}, {"resolution_m", 30},
        {"geometry", QJsonObject{{"type", "Polygon"}, {"coordinates", QJsonArray{QJsonArray{
            corner(west, 50.0), corner(west + 0.01, 50.0), corner(west + 0.01, 50.01), corner(west, 50.01),
            corner(west, 50.0)}}}}}}, &error);
    if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
    return idOf(created);
}

QJsonObject calculate(AnalysisService &service, const QString &id)
{
    QString error;
    service.calculateStorm(id, &error);
    if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
    eventually([&] { return stateOf(storm(service, id)) != "calculating"; });
    assert(stateOf(storm(service, id)) == "ready");
    return storm(service, id);
}

QJsonObject place(AnalysisService &service, const QString &id)
{
    for (const QJsonValue &value : service.storagePlaces().value("places").toArray())
        if (idOf(value.toObject()) == id) return value.toObject();
    return {};
}

QString homeId(AnalysisService &service)
{
    return idOf(service.storagePlaces().value("places").toArray().first().toObject());
}

QString add(AnalysisService &service, const QString &folder)
{
    QString error;
    const QJsonObject added = service.addStoragePlace({{"directory", folder}}, &error);
    if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
    return idOf(added);
}

void activate(AnalysisService &service, const QString &id)
{
    QString error;
    assert(service.changeStoragePlace(id, {{"active", true}}, &error).value("active").toBool() && error.isEmpty());
}

QJsonObject finishedMove(AnalysisService &service)
{
    eventually([&] { return stateOf(service.storageMove()) != "running"; });
    return service.storageMove();
}

QJsonObject move(AnalysisService &service, const QJsonObject &request)
{
    QString error;
    service.moveStorms(request, &error);
    if (!error.isEmpty()) throw std::runtime_error(error.toStdString());
    return finishedMove(service);
}

QString refusal(const std::function<void(QString *)> &request)
{
    QString error;
    request(&error);
    assert(!error.isEmpty());
    return error;
}

// Names and contents of everything below a folder.
QMap<QString, QByteArray> contents(const QString &folder)
{
    QMap<QString, QByteArray> files;
    QDirIterator iterator(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (iterator.hasNext())
    {
        QFile file(iterator.next());
        assert(file.open(QIODevice::ReadOnly));
        files.insert(QDir(folder).relativeFilePath(file.fileName()),
                     QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256));
    }
    return files;
}

QStringList analyses(const QString &folder)
{
    QStringList ids;
    for (const QString &name : QDir(folder).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        if (!QUuid(name).isNull() || name.startsWith(".moving-")) ids.append(name);
    return ids;
}

QStringList stormFiles(const QString &folder)
{
    return QDir(folder + "/storms").entryList({"*.json"}, QDir::Files);
}

QByteArray depths(const AnalysisService &service, const QString &id)
{
    const QJsonObject result = storm(service, id).value("result").toObject();
    QString error;
    const QByteArray data = service.staticInundationDepthWindow(result.value("job_id").toString(),
        result.value("scenario_id").toString(), 0, 0, 20, 20, &error);
    if (!error.isEmpty()) std::cerr << error.toStdString() << "\n";
    assert(error.isEmpty() && data.size() == 1600);
    return data;
}

struct Folders
{
    QTemporaryDir root;
    // Another file system where there is one, so that files are really copied.
    std::unique_ptr<QTemporaryDir> drive;
    QString home, other;
    explicit Folders(bool copying)
    {
        this->home = this->root.filePath("home");
        this->drive = std::make_unique<QTemporaryDir>(
            copying && QFileInfo("/dev/shm").isWritable() ? QString("/dev/shm/aowis-places-XXXXXX")
                                                          : this->root.filePath("drive-XXXXXX"));
        assert(this->drive->isValid());
        this->other = this->drive->filePath("storms here");
        assert(QDir().mkpath(this->other));
    }
};

void testPlaces()
{
    Folders folders(false);
    auto service = start(folders.home);
    const QString home = homeId(*service);
    assert(place(*service, home).value("home").toBool() && place(*service, home).value("active").toBool());
    const QString first = create(*service, "First", 8.0);
    assert(storm(*service, first).value("storage_place") == home);

    // An empty folder is used as it is, one with other files gets a folder inside.
    const QString other = add(*service, folders.other);
    assert(place(*service, other).value("name") == "storms here");
    assert(place(*service, other).value("directory") == folders.other);
    const QString mixed = folders.root.filePath("mixed");
    QDir().mkpath(mixed + "/photos");
    const QString inside = add(*service, mixed);
    assert(place(*service, inside).value("directory") == mixed + "/aowis-storms");
    assert(place(*service, inside).value("name") == "mixed");

    const auto adding = [&service](const QString &folder)
    {
        return refusal([&](QString *error) { service->addStoragePlace({{"directory", folder}}, error); });
    };
    assert(adding(folders.other).startsWith("Storage place is in the list"));
    assert(adding(mixed).startsWith("Storage place is in the list"));
    assert(adding(folders.home).startsWith("Storage place is in the list"));
    assert(adding(folders.home + "/storms").startsWith("Storage place would share"));
    assert(adding("relative").startsWith("Invalid") && adding(folders.root.filePath("none")).startsWith("Invalid"));

    // New storms go to the active place, a duplicate stays with its original.
    activate(*service, other);
    const QString second = create(*service, "Second", 8.0);
    assert(storm(*service, second).value("storage_place") == other && stormFiles(folders.other).size() == 1);
    QString error;
    const QString copy = idOf(service->duplicateStorm(first, {}, &error));
    assert(storm(*service, copy).value("storage_place") == home);
    // Equal terrain in another place is not shared.
    const QJsonObject one = calculate(*service, first).value("result").toObject();
    const QJsonObject two = calculate(*service, second).value("result").toObject();
    assert(one.value("job_id") != two.value("job_id"));
    assert(analyses(folders.home).size() == 1 && analyses(folders.other).size() == 1);

    assert(refusal([&](QString *problem) { service->removeStoragePlace(other, problem); }).startsWith("Storage place is active"));
    assert(refusal([&](QString *problem) { service->removeStoragePlace(home, problem); }).startsWith("Storage place cannot"));
    service->changeStoragePlace(other, {{"name", "Big disk"}}, &error);
    assert(error.isEmpty() && storm(*service, second).value("storage_place_name") == "Big disk");
    activate(*service, home);

    // Removing leaves every file alone, and adding brings the storms back.
    const QMap<QString, QByteArray> before = contents(folders.other + "/storms");
    assert(service->removeStoragePlace(other, &error));
    assert(storm(*service, second).isEmpty() && contents(folders.other + "/storms") == before);
    assert(analyses(folders.other).size() == 1);
    assert(add(*service, folders.other) == other && stateOf(storm(*service, second)) == "ready");

    // The list and the names are there after a restart.
    service.reset();
    service = start(folders.home);
    assert(service->storagePlaces().value("places").toArray().size() == 3);
    assert(service->waitForArtifactVerification(20000));
    assert(stateOf(storm(*service, first)) == "ready" && stateOf(storm(*service, second)) == "ready");
    depths(*service, second);
}

void testMissingDrive()
{
    Folders folders(true);
    const QString away = folders.drive->filePath("unplugged");
    const auto unplug = [&] { assert(QDir().rename(folders.other, away) && QDir().mkpath(folders.other)); };
    const auto plug = [&] { assert(QDir().rmdir(folders.other) && QDir().rename(away, folders.other)); };
    auto service = start(folders.home);
    const QString home = homeId(*service);
    const QString other = add(*service, folders.other);
    activate(*service, other);
    const QString id = create(*service, "On the drive", 8.0);
    calculate(*service, id);
    const QByteArray expected = depths(*service, id);

    // The empty folder is what a drive leaves behind. Nothing is written there.
    unplug();
    service->refreshStoragePlaces();
    assert(stateOf(storm(*service, id)) == "unavailable" && storm(*service, id).value("result").isNull());
    assert(place(*service, other).value("problem") == "missing");
    assert(place(*service, other).value("storms").toArray().size() == 1);
    const auto unavailable = [](const QString &error) { return error.startsWith("Storage place not available: "); };
    assert(unavailable(refusal([&](QString *error) { service->createStorm({{"name", "New"}, {"depth_mm", 1},
        {"duration_seconds", 1}, {"effective_runoff_fraction", 1}}, error); })));
    assert(unavailable(refusal([&](QString *error) { service->calculateStorm(id, error); })));
    assert(unavailable(refusal([&](QString *error) { service->updateStorm(id, {{"name", "New"}}, error); })));
    assert(unavailable(refusal([&](QString *error) { service->deleteStorm(id, error); })));
    assert(unavailable(refusal([&](QString *error) { service->moveStorms({{"to", home}, {"from", other}}, error); })));
    assert(QDir(folders.other).isEmpty() && stormFiles(folders.home).isEmpty());
    plug();
    service->refreshStoragePlaces();
    assert(service->waitForArtifactVerification(20000));
    assert(stateOf(storm(*service, id)) == "ready" && depths(*service, id) == expected);

    // The same if it is missing at the start.
    service.reset();
    unplug();
    service = start(folders.home);
    assert(stateOf(storm(*service, id)) == "unavailable" && storm(*service, id).value("name") == "On the drive");
    assert(QDir(folders.other).isEmpty() && place(*service, other).value("active").toBool());
    // Back with another path: the marker tells which place it is.
    assert(add(*service, away) == other);
    assert(service->waitForArtifactVerification(20000));
    assert(stateOf(storm(*service, id)) == "ready" && depths(*service, id) == expected);
    assert(place(*service, other).value("directory") == away);

    // Without looking first, a request still notices that the drive is gone.
    assert(QDir().rename(away, folders.other + "2"));
    assert(unavailable(refusal([&](QString *error) { service->calculateStorm(id, error); })));
    assert(unavailable(refusal([&](QString *error) { service->updateStorm(id, {{"name", "New"}}, error); })));
    assert(!QDir(away).exists());
    assert(QDir().rename(folders.other + "2", away));

    // A calculation ends when the drive disappears, and can be done afterwards.
    QString error;
    hold_terrain.store(true);
    service->updateStorm(id, {{"resolution_m", 40}}, &error);
    service->calculateStorm(id, &error);
    assert(error.isEmpty());
    eventually([&] { return storm(*service, id).value("calculation").toObject().value("detail") == "fetching-terrain"; });
    assert(QDir().rename(away, folders.other + "2"));
    service->refreshStoragePlaces();
    assert(stateOf(storm(*service, id)) == "unavailable");
    assert(QDir().rename(folders.other + "2", away));
    hold_terrain.store(false);
    eventually([&] { service->refreshStoragePlaces(); return stateOf(storm(*service, id)) != "unavailable"; });
    assert(!QFileInfo::exists(folders.other + "2") && storm(*service, id).value("result").isObject());
    calculate(*service, id);
    assert(analyses(away).size() == 1);
}

void testMoving(bool copying)
{
    Folders folders(copying);
    if (copying && QStorageInfo(folders.home).device() == QStorageInfo(folders.other).device())
        std::cerr << "No second file system: copying is not tested\n";
    auto service = start(folders.home);
    const QString home = homeId(*service);
    const QString first = create(*service, "First", 8.0);
    const QString result = calculate(*service, first).value("result").toObject().value("job_id").toString();
    QString error;
    const QString copy = idOf(service->duplicateStorm(first, {{"name", "Copy"}}, &error));
    const QString drawn = create(*service, "Only drawn", 8.2);
    const QString away = create(*service, "Elsewhere", 8.1);
    calculate(*service, away);
    const QByteArray expected = depths(*service, first);
    const QString other = add(*service, folders.other);
    const QMap<QString, QByteArray> original = contents(folders.home + "/" + result);

    // Storms with the same terrain move together.
    for (const QJsonValue &listed : place(*service, home).value("storms").toArray())
        assert(listed.toObject().value("moves_with").toArray() == (idOf(listed.toObject()) == first
            ? QJsonArray{copy} : idOf(listed.toObject()) == copy ? QJsonArray{first} : QJsonArray{}));
    QJsonObject done = move(*service, {{"to", other}, {"storms", QJsonArray{first}}});
    assert(stateOf(done) == "completed" && done.value("storms_moved") == 2 && done.value("storms_total") == 2);
    assert(contents(folders.other + "/" + result) == original);
    assert(!QFileInfo::exists(folders.home + "/" + result) && stormFiles(folders.other).size() == 2);
    assert(analyses(folders.home).size() == 1 && stormFiles(folders.home).size() == 2);
    for (const QString &id : {first, copy})
        assert(stateOf(storm(*service, id)) == "ready" && storm(*service, id).value("storage_place") == other &&
               !storm(*service, id).contains("moving") && depths(*service, id) == expected);

    // Calculating again stays in the new place.
    service->updateStorm(copy, {{"depth_mm", 30}}, &error);
    assert(calculate(*service, copy).value("result").toObject().value("job_id") == result);
    service->updateStorm(first, {{"resolution_m", 40}}, &error);
    calculate(*service, first);
    assert(analyses(folders.other).size() == 2 && analyses(folders.home).size() == 1);

    assert(refusal([&](QString *problem) { service->moveStorms({{"to", other}, {"storms", QJsonArray{first}}}, problem); })
        .contains("nothing to move"));
    assert(refusal([&](QString *problem) { service->moveStorms({{"to", "x"}, {"from", home}}, problem); })
        .startsWith("Unknown storage place"));
    assert(refusal([&](QString *problem) { service->moveStorms({{"to", other}}, problem); }).startsWith("Invalid"));

    // Not while it is calculated.
    hold_terrain.store(true);
    service->calculateStorm(drawn, &error);
    assert(error.isEmpty());
    assert(refusal([&](QString *problem) { service->moveStorms({{"to", other}, {"from", home}}, problem); })
        .startsWith("Storage move not possible"));
    service->cancelStormCalculation(drawn, &error);
    hold_terrain.store(false);

    // Everything, while somebody reads and more files are being made.
    std::atomic<bool> stop {false};
    const QJsonObject shown = storm(*service, away).value("result").toObject();
    const QString job = shown.value("job_id").toString(), scenario = shown.value("scenario_id").toString();
    const QByteArray seen = depths(*service, away);
    std::thread reader([&]
    {
        while (!stop.load()) assert(depths(*service, away) == seen);
    });
    service->startStormFlow(job, scenario, &error);
    done = move(*service, {{"to", other}, {"from", home}});
    stop.store(true);
    reader.join();
    assert(stateOf(done) == "completed" && done.value("storms_moved") == 2);
    assert(stormFiles(folders.home).isEmpty() && !analyses(folders.home).contains(job));
    // The canceled calculation cleans up after itself.
    eventually([&] { return analyses(folders.home).isEmpty(); });
    eventually([&]
    {
        service->startStormFlow(job, scenario, &error);
        return stateOf(service->stormFlowStatus(job, scenario, &error)) == "completed";
    });
    assert(QFileInfo::exists(folders.other + "/" + job + "/rainfall-scenarios/" + scenario + "/flow-v1.json"));

    // Back again, and everything is as before after a restart.
    assert(stateOf(move(*service, {{"to", home}, {"from", other}})) == "completed");
    assert(analyses(folders.other).isEmpty() && stormFiles(folders.home).size() == 4);
    service.reset();
    service = start(folders.home);
    assert(service->waitForArtifactVerification(20000));
    assert(depths(*service, away) == seen && stateOf(storm(*service, copy)) == "ready");
}

void testRefusedMoves()
{
    Folders folders(true);
    auto service = start(folders.home);
    const QString home = homeId(*service);
    const QString id = create(*service, "Storm", 8.0);
    const QString job = calculate(*service, id).value("result").toObject().value("job_id").toString();
    const QByteArray expected = depths(*service, id);
    const QString other = add(*service, folders.other);

    // A folder of that name is not ours: nothing is overwritten or deleted.
    QDir().mkpath(folders.other + "/" + job + "/mine");
    QJsonObject done = move(*service, {{"to", other}, {"from", home}});
    assert(stateOf(done) == "failed" && done.value("error").toString().contains("already"));
    assert(QDir(folders.other + "/" + job + "/mine").exists());
    QDir(folders.other + "/" + job).removeRecursively();

    // The new place cannot take the storm: the original stays.
    QDir(folders.other + "/storms").removeRecursively();
    QFile obstacle(folders.other + "/storms");
    assert(obstacle.open(QIODevice::WriteOnly));
    done = move(*service, {{"to", other}, {"from", home}});
    assert(stateOf(done) == "failed" && done.value("storms_moved") == 0);
    assert(analyses(folders.other).isEmpty() && stateOf(storm(*service, id)) == "ready");
    assert(storm(*service, id).value("storage_place") == home && depths(*service, id) == expected);
    assert(obstacle.remove());

    // The list cannot be written at the decisive moment, or never: the same.
    const QString list = folders.home + "/storage-places.json";
    QFile kept(list);
    assert(kept.open(QIODevice::ReadOnly));
    const QByteArray saved = kept.readAll();
    kept.close();
    assert(QFile::remove(list) && QDir().mkpath(list + "/x"));
    done = move(*service, {{"to", other}, {"from", home}});
    assert(stateOf(done) == "failed" && stateOf(storm(*service, id)) == "ready" && depths(*service, id) == expected);
    assert(analyses(folders.other).isEmpty() && stormFiles(folders.other).isEmpty());
    assert(QDir(list).removeRecursively() && kept.open(QIODevice::WriteOnly) && kept.write(saved) == saved.size());
    kept.close();

    QString error;
    service->moveStorms({{"to", other}, {"from", home}}, &error);
    service->cancelStorageMove(&error);
    done = finishedMove(*service);
    // It can be faster than the cancellation.
    assert(stateOf(done) == "canceled" || stateOf(done) == "completed");
    const QString where = stateOf(done) == "canceled" ? home : other;
    assert(storm(*service, id).value("storage_place") == where && depths(*service, id) == expected);
    assert(refusal([&](QString *problem) { service->cancelStorageMove(problem); }).startsWith("No active"));
}

QJsonObject readJson(const QString &path)
{
    QFile file(path);
    assert(file.open(QIODevice::ReadOnly));
    return QJsonDocument::fromJson(file.readAll()).object();
}

void writeJson(const QString &path, const QJsonObject &object)
{
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly));
    file.write(QJsonDocument(object).toJson());
}

void copyFolder(const QString &from, const QString &to)
{
    QDirIterator iterator(from, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (iterator.hasNext())
    {
        const QString target = to + "/" + QDir(from).relativeFilePath(iterator.next());
        assert(QDir().mkpath(QFileInfo(target).path()) && QFile::copy(iterator.filePath(), target));
    }
}

// What is on the drives when the application is killed before and after the
// moment of decision.
void testInterruptedMoves()
{
    for (const bool decided : {false, true})
        for (const bool unplugged : {false, true})
        {
            Folders folders(false);
            auto service = start(folders.home);
            const QString home = homeId(*service);
            const QString id = create(*service, "Storm", 8.0);
            const QString job = calculate(*service, id).value("result").toObject().value("job_id").toString();
            const QByteArray expected = depths(*service, id);
            const QString other = add(*service, folders.other);
            service.reset();
            const QString storm_file = "/storms/" + id + ".json";
            copyFolder(folders.home + "/" + job, folders.other + "/" + job);
            const QString move_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (!decided) QDir().mkpath(folders.other + "/.moving-" + move_id + "/rest");
            QDir().mkpath(folders.other + "/storms");
            assert(QFile::copy(folders.home + storm_file, folders.other + storm_file));
            const QString remembered = folders.home + "/remembered-storms/" + other + "/" + id + ".json";
            QDir().mkpath(QFileInfo(remembered).path());
            assert(QFile::copy(folders.home + storm_file, remembered));
            const QString list = folders.home + "/storage-places.json";
            QJsonObject places = readJson(list);
            places.insert("moves", QJsonArray{QJsonObject{{"id", move_id}, {"from", home}, {"to", other},
                {"storms", QJsonArray{id}}, {"jobs", QJsonArray{job}}, {"decided", decided}}});
            writeJson(list, places);

            const QString away = folders.other + " away";
            if (unplugged) assert(QDir().rename(folders.other, away));
            service = start(folders.home);
            if (unplugged)
            {
                assert(service->storms().size() == 1);
                assert(stateOf(storm(*service, id)) == (decided ? "unavailable" : "ready"));
                assert(QDir().rename(away, folders.other));
                service->refreshStoragePlaces();
            }
            assert(service->waitForArtifactVerification(20000));
            assert(service->storms().size() == 1 && stateOf(storm(*service, id)) == "ready");
            assert(storm(*service, id).value("storage_place") == (decided ? other : home));
            assert(depths(*service, id) == expected);
            const QString left = decided ? folders.home : folders.other;
            assert(analyses(left).isEmpty() && stormFiles(left).isEmpty());
            assert(readJson(list).value("moves").toArray().isEmpty());
        }
}

// A copy made by hand is not mixed up with the original, and stays whole.
void testCopiedFolders()
{
    Folders folders(false);
    auto service = start(folders.home);
    const QString id = create(*service, "Storm", 8.0);
    calculate(*service, id);
    const QString copied = folders.root.filePath("backup");
    copyFolder(folders.home, copied);
    assert(refusal([&](QString *error) { service->addStoragePlace({{"directory", copied}}, error); })
        .startsWith("Storage place is a copy"));
    // As from before there were storage places.
    assert(QFile::remove(copied + "/aowis-storage-place.json"));
    const QMap<QString, QByteArray> before = contents(copied + "/storms");
    const QStringList terrain = analyses(copied);
    const QString place_id = add(*service, copied);
    assert(place(*service, place_id).value("skipped_storms") == 1 && service->storms().size() == 1);
    assert(storm(*service, id).value("storage_place") == homeId(*service));
    assert(contents(copied + "/storms") == before && analyses(copied) == terrain);

    // Another application has the folder open.
    QString error;
    assert(service->removeStoragePlace(place_id, &error));
    QProcess holder;
    holder.start(QCoreApplication::applicationFilePath(), {"--hold", copied + "/in-use.lock"});
    assert(holder.waitForReadyRead(10000));
    assert(refusal([&](QString *problem) { service->addStoragePlace({{"directory", copied}}, problem); })
        .startsWith("Storage place is in use"));
    holder.kill();
    holder.waitForFinished();
    // Its lock file is still there.
    assert(QFileInfo::exists(copied + "/in-use.lock") && add(*service, copied) == place_id);
}

void testApi()
{
    Folders folders(false);
    ServiceConfig config;
    config.output_directory = folders.home;
    using Method = ApiRequest::Method;
    const auto ask = [](const Api &api, Method method, const QString &target, const QJsonObject &body = {})
    {
        return api.handle(method, ApiRequest(QUrl(target), QJsonDocument(body).toJson()));
    };
    {
        // As in the server: one place, and no sign of others.
        AnalysisService service(config);
        QString error;
        assert(service.initialize(&error));
        const Api api(service, config);
        assert(ask(api, Method::Get, "/v1/storage-places").status() == 404);
        assert(!ask(api, Method::Get, "/status").json().value("storage_places").toBool());
        assert(!storm(service, create(service, "Storm", 8.0)).contains("storage_place"));
        assert(!QFileInfo::exists(folders.home + "/storage-places.json"));
        assert(!QFileInfo::exists(folders.home + "/aowis-storage-place.json"));
    }
    config.storage_places = true;
    AnalysisService service(config);
    QString error;
    assert(service.initialize(&error));
    const Api api(service, config);
    assert(ask(api, Method::Get, "/status").json().value("storage_places").toBool());
    const QJsonObject home = ask(api, Method::Get, "/v1/storage-places").json().value("places").toArray()[0].toObject();
    assert(home.value("storms").toArray().size() == 1 && home.value("free_bytes").toDouble() > 0.0);
    const ApiResponse added = ask(api, Method::Post, "/v1/storage-places", {{"directory", folders.other}});
    assert(added.status() == 201);
    const QString path = "/v1/storage-places/" + idOf(added.json());
    assert(ask(api, Method::Post, "/v1/storage-places", {{"directory", folders.other}}).status() == 409);
    assert(ask(api, Method::Post, "/v1/storage-places", {{"directory", "x"}}).status() == 400);
    assert(ask(api, Method::Patch, path, {{"name", "New"}}).json().value("name") == "New");
    assert(ask(api, Method::Patch, path, {{"name", " "}}).status() == 400);
    assert(ask(api, Method::Patch, "/v1/storage-places/x", {{"name", "New"}}).status() == 404);
    assert(stateOf(ask(api, Method::Get, "/v1/storage-move").json()) == "idle");
    assert(ask(api, Method::Delete, "/v1/storage-move").status() == 409);
    assert(ask(api, Method::Post, "/v1/storage-move", {{"from", idOf(home)}, {"to", idOf(added.json())}}).status() == 202);
    eventually([&] { return stateOf(ask(api, Method::Get, "/v1/storage-move").json()) == "completed"; });
    assert(ask(api, Method::Delete, path).status() == 200 && ask(api, Method::Delete, path).status() == 404);
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (application.arguments().value(1) == "--hold")
    {
        QLockFile lock(application.arguments().value(2));
        lock.setStaleLockTime(0);
        std::cout << (lock.tryLock(0) ? "locked" : "failed") << std::endl;
        QThread::sleep(60);
        return 0;
    }
    try
    {
        testPlaces();
        testMissingDrive();
        testMoving(true);
        testMoving(false);
        testRefusedMoves();
        testInterruptedMoves();
        testCopiedFolders();
        testApi();
    }
    catch (const std::exception &problem)
    {
        std::cerr << problem.what() << '\n';
        return 1;
    }
    std::cout << "storage places: all checks passed\n";
    return 0;
}

// Saved storms: named rainfall settings with their latest calculated result.
//
// Each storm is one JSON file in <output_directory>/storms. Its result lives in
// an ordinary terrain analysis with rainfall scenarios, marked as owned by
// storms through the terrain request stored in its manifest ("storm_terrain").
// Storms needing the same terrain share one analysis. What no storm refers to
// any more is removed right away; interrupted leftovers go on the next start.
#include <aowis/hydrology/service.h>

#include "scenario_pin.h"
#include "service_limits.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStringList>
#include <QThread>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology
{
// One calculation of a snapshot of the settings. It belongs to its storm until
// it finishes, is canceled or is replaced; afterwards it only cleans up.
struct AnalysisService::StormRun
{
    QString storm_id;
    QJsonObject settings;
    QString stage = QStringLiteral("queued");
    QString job_id;
    QString scenario_id;
    std::atomic<bool> cancelled {false};
};

struct AnalysisService::Storm
{
    QString id;
    QString project_id;
    QString name;
    QString created_at;
    QString updated_at;
    // geometry, depth_mm, duration_seconds, effective_runoff_fraction,
    // grid_mode and, for the requested grid, resolution_m.
    QJsonObject settings;
    // Why the last calculation failed; cleared by the next one or by an edit.
    QString error;
    // Empty, or job_id, scenario_id, the settings used and outcome details.
    QJsonObject result;
    // Terrain finished for this storm. Kept after a failure for the next try.
    QString terrain_job_id;
    QSharedPointer<StormRun> run;
};

namespace
{
constexpr qsizetype MaximumStorms = 10000;
constexpr qsizetype MaximumScenariosPerTerrain = 64; // limit of a terrain job
constexpr qint64 MaximumStormFileBytes = 4 * Internal::MaximumScenarioManifestBytes;
const QString Geometry = QStringLiteral("geometry");
const QString GridMode = QStringLiteral("grid_mode");
const QString Resolution = QStringLiteral("resolution_m");
const QString JobId = QStringLiteral("job_id");
const QString ScenarioId = QStringLiteral("scenario_id");
const QString Settings = QStringLiteral("settings");

QString currentTime()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

QString validText(const QJsonValue &value, qsizetype maximum, const char *problem)
{
    const QString text = value.toString();
    if (!value.isString() || text.size() > maximum ||
        std::any_of(text.cbegin(), text.cend(), [](QChar c) { return c.category() == QChar::Other_Control; }))
        throw std::invalid_argument(problem);
    return text;
}

void setError(QString *error, const std::exception &problem)
{
    if (error != nullptr) *error = QString::fromUtf8(problem.what());
}

// Runs work on another pool; exceptions arrive here.
void runAndWait(QThreadPool &workers, std::function<void()> work)
{
    const auto task = std::make_shared<std::packaged_task<void()>>(std::move(work));
    std::future<void> finished = task->get_future();
    workers.start([task]() { (*task)(); });
    finished.get();
}

// The rainfall area's bounding box; empty without an area.
QJsonObject areaBounds(const QJsonObject &settings)
{
    if (!settings.contains(Geometry)) return {};
    double west = 180.0, south = 90.0, east = -180.0, north = -90.0;
    for (const GeographicPolygon &polygon : Internal::parseRainfallArea(settings))
        for (const MapCoordinate &point : polygon.exterior)
        {
            west = std::min(west, point.x);
            east = std::max(east, point.x);
            south = std::min(south, point.y);
            north = std::max(north, point.y);
        }
    return QJsonObject{{QStringLiteral("west"), west}, {QStringLiteral("south"), south},
                       {QStringLiteral("east"), east}, {QStringLiteral("north"), north}};
}

// The area plus 10 % of its span, at least 60 m, on each side. The analysis
// domain is no watershed: water can leave it through the open boundary.
AnalysisRequest terrainRequest(const QJsonObject &settings, const QString &dataset)
{
    const QJsonObject area = areaBounds(settings);
    const double west = area.value(QStringLiteral("west")).toDouble();
    const double south = area.value(QStringLiteral("south")).toDouble();
    const double east = area.value(QStringLiteral("east")).toDouble();
    const double north = area.value(QStringLiteral("north")).toDouble();
    constexpr double metres_per_degree = 111195.08;
    const double latitude = (south + north) * 0.5 * std::numbers::pi / 180.0;
    const double latitude_margin = std::max((north - south) * 0.1, 60.0 / metres_per_degree);
    const double longitude_margin = std::max((east - west) * 0.1,
        60.0 / (metres_per_degree * std::max(0.01, std::cos(latitude))));
    AnalysisRequest request;
    request.dataset = dataset;
    request.west = std::max(-180.0, west - longitude_margin);
    request.south = std::max(-85.0, south - latitude_margin);
    request.east = std::min(180.0, east + longitude_margin);
    request.north = std::min(85.0, north + latitude_margin);
    request.native_aligned = settings.value(GridMode).toString() == QStringLiteral("native");
    if (!request.native_aligned) request.resolution_m = settings.value(Resolution).toDouble();
    return request;
}

// Identifies a terrain analysis: storms with equal objects share it.
QJsonObject terrainIdentity(const AnalysisRequest &request)
{
    QJsonObject identity{
        {QStringLiteral("dataset"), request.dataset},
        {QStringLiteral("west"), request.west}, {QStringLiteral("south"), request.south},
        {QStringLiteral("east"), request.east}, {QStringLiteral("north"), request.north},
        {QStringLiteral("fill_depressions"), request.fill_depressions},
        {GridMode, request.native_aligned ? QStringLiteral("native") : QStringLiteral("requested")}};
    if (!request.native_aligned) identity.insert(Resolution, request.resolution_m);
    return identity;
}

// Applies the given fields to the settings and checks the outcome as a whole.
QJsonObject changedSettings(QJsonObject settings, const QJsonObject &changes)
{
    for (const QString &field : {QStringLiteral("depth_mm"), QStringLiteral("duration_seconds"),
                                 QStringLiteral("effective_runoff_fraction"), GridMode, Resolution})
        if (changes.contains(field)) settings.insert(field, changes.value(field));
    if (changes.contains(Geometry))
    {
        const QJsonValue geometry = changes.value(Geometry);
        if (!geometry.isNull() && !geometry.isObject())
            throw std::invalid_argument("Invalid storm geometry");
        settings.remove(Geometry);
        if (geometry.isObject()) settings.insert(Geometry, geometry);
    }
    if (settings.contains(Geometry)) (void)Internal::parseRainfallArea(settings);
    Internal::validateRainfallEvent(settings);
    const QString mode = settings.value(GridMode).toString();
    if (mode == QStringLiteral("native"))
    {
        if (changes.contains(Resolution))
            throw std::invalid_argument("Invalid storm: the native grid does not accept resolution_m");
        settings.remove(Resolution);
    }
    else if (mode == QStringLiteral("requested"))
    {
        if (!settings.contains(Resolution)) settings.insert(Resolution, 30.0);
        const double resolution = settings.value(Resolution).toDouble(-1.0);
        if (!(resolution >= 30.0 && resolution <= 5000.0))
            throw std::invalid_argument("Invalid storm resolution_m");
    }
    else throw std::invalid_argument("Invalid storm grid_mode; use native or requested");
    return settings;
}

QString changedName(const QString &name, const QJsonObject &changes)
{
    if (!changes.contains(QStringLiteral("name")) && !name.isEmpty()) return name;
    const QString changed = validText(changes.value(QStringLiteral("name")), 128,
                                      "Invalid storm name");
    if (changed.trimmed().isEmpty()) throw std::invalid_argument("Invalid storm name");
    return changed;
}

QString changedProject(const QString &project_id, const QJsonObject &changes)
{
    if (!changes.contains(QStringLiteral("project_id"))) return project_id;
    return validText(changes.value(QStringLiteral("project_id")), 128,
                     "Invalid storm project_id");
}

// Rejects misspelled and read-only fields instead of ignoring them.
void requireKnownFields(const QJsonObject &request)
{
    static const QStringList known{QStringLiteral("name"), QStringLiteral("project_id"), Geometry,
        QStringLiteral("depth_mm"), QStringLiteral("duration_seconds"),
        QStringLiteral("effective_runoff_fraction"), GridMode, Resolution};
    for (const QString &field : request.keys())
        if (!known.contains(field))
            throw std::invalid_argument(QStringLiteral("Invalid storm field: %1").arg(field).toStdString());
}
} // namespace

// --- Files --------------------------------------------------------------------

QString AnalysisService::stormPath(const QString &storm_id) const
{
    return QDir(this->config.output_directory).filePath(
        QStringLiteral("storms/%1.json").arg(storm_id));
}

bool AnalysisService::saveStormLocked(const Storm &storm) const
{
    const QByteArray data = QJsonDocument(QJsonObject{
        {QStringLiteral("format_version"), 1},
        {QStringLiteral("id"), storm.id},
        {QStringLiteral("project_id"), storm.project_id},
        {QStringLiteral("name"), storm.name},
        {QStringLiteral("created_at"), storm.created_at},
        {QStringLiteral("updated_at"), storm.updated_at},
        {Settings, storm.settings},
        {QStringLiteral("error"), storm.error},
        {QStringLiteral("calculating"), !storm.run.isNull()},
        {QStringLiteral("terrain_job_id"), storm.terrain_job_id},
        {QStringLiteral("result"), storm.result}
    }).toJson(QJsonDocument::Compact);
    QSaveFile file(stormPath(storm.id));
    return QDir().mkpath(QFileInfo(file.fileName()).path()) &&
        file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

void AnalysisService::restoreStorms()
{
    this->storm_workers.setMaxThreadCount(1);
    QMutexLocker locker(&this->storms_mutex);
    const QDir folder(QDir(this->config.output_directory).filePath(QStringLiteral("storms")));
    bool all_readable = true;
    for (const QString &name : folder.entryList({QStringLiteral("*.json")}, QDir::Files))
    {
        try
        {
            QFile file(folder.filePath(name));
            if (!file.open(QIODevice::ReadOnly) || file.size() > MaximumStormFileBytes)
                throw std::runtime_error("unreadable file");
            const QJsonObject saved = QJsonDocument::fromJson(file.readAll()).object();
            const QSharedPointer<Storm> storm = QSharedPointer<Storm>::create();
            storm->id = saved.value(QStringLiteral("id")).toString();
            if (saved.value(QStringLiteral("format_version")).toInt() != 1 ||
                storm->id != QFileInfo(name).completeBaseName())
                throw std::runtime_error("unknown format or identity");
            storm->project_id = saved.value(QStringLiteral("project_id")).toString();
            storm->name = saved.value(QStringLiteral("name")).toString();
            storm->created_at = saved.value(QStringLiteral("created_at")).toString();
            storm->updated_at = saved.value(QStringLiteral("updated_at")).toString();
            storm->settings = changedSettings(saved.value(Settings).toObject(), {});
            storm->terrain_job_id = saved.value(QStringLiteral("terrain_job_id")).toString();
            storm->result = saved.value(QStringLiteral("result")).toObject();
            storm->error = saved.value(QStringLiteral("calculating")).toBool()
                ? QStringLiteral("The server stopped before the calculation finished")
                : saved.value(QStringLiteral("error")).toString();
            this->storm_map.insert(storm->id, storm);
        }
        catch (const std::exception &problem)
        {
            all_readable = false;
            qWarning("Skipping unreadable storm %s: %s", qPrintable(name), problem.what());
        }
    }
    if (!all_readable)
    {
        qWarning("Leftover storm results are kept because a storm could not be read");
        return;
    }
    // Remove what an interrupted calculation or deletion left behind.
    for (const QJsonValue &value : jobs())
    {
        const QJsonObject job = value.toObject();
        if (!job.contains(QStringLiteral("storm_terrain"))) continue;
        const QString id = job.value(QStringLiteral("id")).toString();
        if (!terrainReferencedLocked(id))
        {
            discardStormTerrain(id);
            continue;
        }
        const QSet<QString> referenced = referencedScenariosLocked(id);
        for (const QString &scenario : QDir(scenarioDirectory(id, QString())).entryList(
                 QDir::Dirs | QDir::NoDotAndDotDot))
            if (!referenced.contains(scenario)) retireScenario(id, scenario);
    }
}

// --- References -----------------------------------------------------------------

bool AnalysisService::terrainReferencedLocked(const QString &id) const
{
    if (this->active_storm_run && this->active_storm_run->job_id == id) return true;
    return std::any_of(this->storm_map.cbegin(), this->storm_map.cend(),
        [&id](const QSharedPointer<Storm> &storm)
        {
            return storm->terrain_job_id == id || storm->result.value(JobId).toString() == id;
        });
}

QSet<QString> AnalysisService::referencedScenariosLocked(const QString &id) const
{
    QSet<QString> scenarios;
    for (const QSharedPointer<Storm> &storm : this->storm_map)
        if (storm->result.value(JobId).toString() == id)
            scenarios.insert(storm->result.value(ScenarioId).toString());
    if (this->active_storm_run && this->active_storm_run->job_id == id &&
        !this->active_storm_run->scenario_id.isEmpty())
        scenarios.insert(this->active_storm_run->scenario_id);
    return scenarios;
}

void AnalysisService::releaseTerrainLocked(const QString &id)
{
    if (!id.isEmpty() && !terrainReferencedLocked(id)) discardStormTerrain(id);
}

void AnalysisService::releaseScenarioLocked(const QString &id, const QString &scenario_uuid)
{
    if (!scenario_uuid.isEmpty() && !referencedScenariosLocked(id).contains(scenario_uuid))
        retireScenario(id, scenario_uuid);
}

// --- Queries --------------------------------------------------------------------

bool AnalysisService::resultUsableLocked(const Storm &storm) const
{
    const QString id = storm.result.value(JobId).toString();
    const QDir folder(scenarioDirectory(id, storm.result.value(ScenarioId).toString()));
    return job(id).value(QStringLiteral("state")).toString() == QStringLiteral("completed") &&
        folder.exists(QStringLiteral("scenario.json")) &&
        folder.exists(QStringLiteral("inundation-v2.json"));
}

QJsonObject AnalysisService::stormJsonLocked(const Storm &storm, bool summary) const
{
    const bool usable = !storm.result.isEmpty() && resultUsableLocked(storm);
    const bool outdated = usable && storm.result.value(Settings).toObject() != storm.settings;
    QString state = QStringLiteral("not_calculated");
    QString problem = storm.error;
    QJsonValue calculation = QJsonValue::Null;
    if (storm.run)
    {
        state = QStringLiteral("calculating");
        problem.clear();
        // The terrain stage takes longest; pass on what its job is doing.
        const QString detail = storm.run->stage == QStringLiteral("terrain")
            ? job(storm.run->job_id).value(QStringLiteral("state")).toString() : QString();
        calculation = QJsonObject{{QStringLiteral("stage"), storm.run->stage},
                                  {QStringLiteral("detail"), detail}};
    }
    else if (!problem.isEmpty())
        state = QStringLiteral("failed");
    else if (usable)
        state = outdated ? QStringLiteral("outdated") : QStringLiteral("ready");
    else if (!storm.result.isEmpty())
    {
        state = QStringLiteral("failed");
        problem = QStringLiteral("The saved result is missing or damaged; calculate the storm again");
    }

    QJsonObject json = storm.settings;
    const QJsonObject bounds = areaBounds(storm.settings);
    json.insert(QStringLiteral("bounds"), bounds.isEmpty() ? QJsonValue(QJsonValue::Null)
                                                           : QJsonValue(bounds));
    if (summary) json.remove(Geometry);
    else if (!json.contains(Geometry)) json.insert(Geometry, QJsonValue::Null);
    json.insert(QStringLiteral("id"), storm.id);
    json.insert(QStringLiteral("project_id"), storm.project_id);
    json.insert(QStringLiteral("name"), storm.name);
    json.insert(QStringLiteral("created_at"), storm.created_at);
    json.insert(QStringLiteral("updated_at"), storm.updated_at);
    json.insert(QStringLiteral("state"), state);
    json.insert(QStringLiteral("error"), problem);
    json.insert(QStringLiteral("calculation"), calculation);
    if (usable)
    {
        QJsonObject result = storm.result;
        result.insert(QStringLiteral("outdated"), outdated);
        result.insert(QStringLiteral("artifact_verification"),
            job(result.value(JobId).toString()).value(QStringLiteral("artifact_verification")));
        if (summary) result.remove(Settings);
        json.insert(QStringLiteral("result"), result);
    }
    else json.insert(QStringLiteral("result"), QJsonValue::Null);
    return json;
}

QJsonArray AnalysisService::storms(const std::optional<QString> &project_id) const
{
    QMutexLocker locker(&this->storms_mutex);
    QList<QSharedPointer<Storm>> selected;
    for (const QSharedPointer<Storm> &storm : this->storm_map)
        if (!project_id || storm->project_id == *project_id) selected.append(storm);
    std::sort(selected.begin(), selected.end(),
        [](const QSharedPointer<Storm> &a, const QSharedPointer<Storm> &b)
        {
            const int order = QString::compare(a->name, b->name, Qt::CaseInsensitive);
            return order != 0 ? order < 0 : a->id < b->id;
        });
    QJsonArray output;
    for (const QSharedPointer<Storm> &storm : std::as_const(selected))
        output.append(stormJsonLocked(*storm, true));
    return output;
}

QJsonObject AnalysisService::storm(const QString &storm_id, QString *error) const
{
    if (error != nullptr) error->clear();
    QMutexLocker locker(&this->storms_mutex);
    const QSharedPointer<Storm> found = this->storm_map.value(storm_id);
    if (found) return stormJsonLocked(*found);
    if (error != nullptr) *error = QStringLiteral("Unknown storm");
    return {};
}

// --- Editing --------------------------------------------------------------------

QJsonObject AnalysisService::createStorm(const QJsonObject &request, QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        requireKnownFields(request);
        const QSharedPointer<Storm> storm = QSharedPointer<Storm>::create();
        storm->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        storm->name = changedName(QString(), request);
        storm->project_id = changedProject(QString(), request);
        storm->settings = changedSettings({{GridMode, QStringLiteral("native")}}, request);
        storm->created_at = storm->updated_at = currentTime();
        QMutexLocker locker(&this->storms_mutex);
        if (this->storm_map.size() >= MaximumStorms)
            throw std::invalid_argument("Too many storms");
        if (!saveStormLocked(*storm)) throw std::runtime_error("Cannot save storm");
        this->storm_map.insert(storm->id, storm);
        return stormJsonLocked(*storm);
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

QJsonObject AnalysisService::updateStorm(const QString &storm_id, const QJsonObject &changes,
                                         QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        requireKnownFields(changes);
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
        if (!storm) throw std::invalid_argument("Unknown storm");
        Storm changed = *storm;
        changed.name = changedName(storm->name, changes);
        changed.project_id = changedProject(storm->project_id, changes);
        changed.settings = changedSettings(storm->settings, changes);
        if (changed.settings != storm->settings) changed.error.clear();
        changed.updated_at = currentTime();
        if (!saveStormLocked(changed)) throw std::runtime_error("Cannot save storm");
        *storm = changed;
        return stormJsonLocked(*storm);
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

QJsonObject AnalysisService::duplicateStorm(const QString &storm_id, const QJsonObject &changes,
                                            QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        requireKnownFields(changes);
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> source = this->storm_map.value(storm_id);
        if (!source) throw std::invalid_argument("Unknown storm");
        if (this->storm_map.size() >= MaximumStorms)
            throw std::invalid_argument("Too many storms");
        const QSharedPointer<Storm> copy = QSharedPointer<Storm>::create(*source);
        copy->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        copy->name = changedName(source->name, changes);
        copy->project_id = changedProject(source->project_id, changes);
        copy->settings = changedSettings(source->settings, changes);
        copy->created_at = copy->updated_at = currentTime();
        copy->error.clear();
        copy->run.reset();
        if (!saveStormLocked(*copy)) throw std::runtime_error("Cannot save storm");
        this->storm_map.insert(copy->id, copy);
        return stormJsonLocked(*copy);
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

bool AnalysisService::deleteStorm(const QString &storm_id, QString *error)
{
    if (error != nullptr) error->clear();
    QMutexLocker locker(&this->storms_mutex);
    const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
    if (!storm)
    {
        if (error != nullptr) *error = QStringLiteral("Unknown storm");
        return false;
    }
    if (!QFile::remove(stormPath(storm_id)) && QFile::exists(stormPath(storm_id)))
    {
        if (error != nullptr) *error = QStringLiteral("Cannot delete storm");
        return false;
    }
    // A running calculation cleans up after itself; see finishStorm().
    if (storm->run) storm->run->cancelled.store(true);
    this->storm_map.remove(storm_id);
    const QString job_id = storm->result.value(JobId).toString();
    releaseScenarioLocked(job_id, storm->result.value(ScenarioId).toString());
    releaseTerrainLocked(job_id);
    releaseTerrainLocked(storm->terrain_job_id);
    return true;
}

// --- Calculation ------------------------------------------------------------------

QJsonObject AnalysisService::calculateStorm(const QString &storm_id, QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
        if (!storm) throw std::invalid_argument("Unknown storm");
        if (!storm->settings.contains(Geometry))
            throw std::invalid_argument("Invalid storm: draw a rainfall area first");
        const bool calculating = storm->run && storm->run->settings == storm->settings;
        const bool ready = !storm->run && storm->error.isEmpty() &&
            storm->result.value(Settings).toObject() == storm->settings &&
            resultUsableLocked(*storm);
        if (calculating || ready) return stormJsonLocked(*storm);

        Storm changed = *storm;
        changed.error.clear();
        changed.run = QSharedPointer<StormRun>::create();
        changed.run->storm_id = storm_id;
        changed.run->settings = storm->settings;
        if (!saveStormLocked(changed)) throw std::runtime_error("Cannot save storm");
        // A calculation of settings edited since is replaced.
        if (storm->run) storm->run->cancelled.store(true);
        *storm = changed;
        this->storm_workers.start([this, run = changed.run]() { runStorm(run); });
        return stormJsonLocked(*storm);
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

bool AnalysisService::cancelStormCalculation(const QString &storm_id, QString *error)
{
    if (error != nullptr) error->clear();
    QMutexLocker locker(&this->storms_mutex);
    const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
    if (!storm || !storm->run)
    {
        if (error != nullptr)
            *error = storm ? QStringLiteral("No active storm calculation")
                           : QStringLiteral("Unknown storm");
        return false;
    }
    storm->run->cancelled.store(true);
    storm->run.reset();
    if (!saveStormLocked(*storm))
        qWarning("Cannot save storm %s after canceling its calculation", qPrintable(storm_id));
    return true;
}

void AnalysisService::stopStorms()
{
    {
        // Their files keep saying "calculating", which the next start reports.
        QMutexLocker locker(&this->storms_mutex);
        for (const QSharedPointer<Storm> &storm : std::as_const(this->storm_map))
            if (storm->run) storm->run->cancelled.store(true);
    }
    this->storm_workers.waitForDone();
}

void AnalysisService::setStormStage(const QSharedPointer<StormRun> &run, const QString &stage)
{
    if (run->cancelled.load()) throw std::runtime_error("Storm calculation canceled");
    QMutexLocker locker(&this->storms_mutex);
    run->stage = stage;
}

void AnalysisService::prepareStormTerrain(const QSharedPointer<StormRun> &run)
{
    const AnalysisRequest request = terrainRequest(run->settings, this->config.dataset);
    const QJsonObject identity = terrainIdentity(request);
    while (true)
    {
        setStormStage(run, QStringLiteral("terrain"));
        QString problem;
        {
            // Holding the lock keeps a terrain from being removed between
            // finding or submitting it and marking it as used by this run.
            QMutexLocker locker(&this->storms_mutex);
            run->job_id.clear();
            for (const QString &id : stormTerrains(identity))
                if (referencedScenariosLocked(id).size() < MaximumScenariosPerTerrain)
                {
                    run->job_id = id;
                    break;
                }
            if (run->job_id.isEmpty()) run->job_id = submitJob(request, identity, &problem);
        }
        if (run->job_id.isEmpty())
        {
            if (!problem.startsWith(QStringLiteral("Terrain analysis capacity")))
                throw std::runtime_error(problem.toStdString());
            QThread::msleep(250); // wait for a free place in the terrain queue
            continue;
        }
        while (true)
        {
            const QJsonObject terrain = job(run->job_id);
            const QString state = terrain.value(QStringLiteral("state")).toString();
            const bool verifying = terrain.value(QStringLiteral("artifact_verification"))
                .toString() == QStringLiteral("pending");
            if (this->stopping.load()) throw std::runtime_error("Storm calculation canceled");
            if (state == QStringLiteral("completed") && !verifying) return;
            if (state == QStringLiteral("completed") && run->cancelled.load())
                throw std::runtime_error("Storm calculation canceled");
            if (state.isEmpty()) throw std::runtime_error("Storm terrain analysis is missing");
            if (state == QStringLiteral("failed") || state == QStringLiteral("canceled"))
            {
                problem = terrain.value(QStringLiteral("error")).toString();
                break;
            }
            // Wait until it has really stopped, so that it can be removed.
            if (run->cancelled.load()) cancel(run->job_id);
            QThread::msleep(50);
        }
        // A reused terrain can turn out to be damaged; then calculate a new one.
        if (!problem.startsWith(QStringLiteral("Invalid completed analysis artifacts")))
            throw std::runtime_error(problem.toStdString());
    }
}

void AnalysisService::runStorm(const QSharedPointer<StormRun> &run)
{
    {
        QMutexLocker locker(&this->storms_mutex);
        if (run->cancelled.load()) return; // no longer attached to its storm
        this->active_storm_run = run;
    }
    QJsonObject result;
    QString failure;
    try
    {
        prepareStormTerrain(run);
        setStormStage(run, QStringLiteral("rainfall"));
        {
            // Remember the finished terrain: it is the expensive part, and a
            // retry can use it if a later stage fails or is interrupted.
            QMutexLocker locker(&this->storms_mutex);
            const QSharedPointer<Storm> storm = this->storm_map.value(run->storm_id);
            if (storm && storm->run == run && storm->terrain_job_id != run->job_id)
            {
                const QString previous = std::exchange(storm->terrain_job_id, run->job_id);
                if (!saveStormLocked(*storm)) throw std::runtime_error("Cannot save storm");
                releaseTerrainLocked(previous);
            }
        }
        QString problem;
        const QJsonObject scenario = createRainfallScenarioImpl(
            run->job_id, run->settings, &run->cancelled, &problem);
        if (scenario.isEmpty()) throw std::runtime_error(problem.toStdString());
        {
            QMutexLocker locker(&this->storms_mutex);
            run->scenario_id = scenario.value(QStringLiteral("id")).toString();
        }
        // The last two stages load whole grids. Running them on the common
        // worker keeps them from adding to the memory of other calculations.
        setStormStage(run, QStringLiteral("redistribution"));
        runAndWait(this->redistribution_workers, [this, &run, &problem]()
        {
            rainfallRedistributionImpl(run->job_id, run->scenario_id, 0, 1, true,
                                       &run->cancelled, &problem);
        });
        if (!problem.isEmpty()) throw std::runtime_error(problem.toStdString());
        setStormStage(run, QStringLiteral("inundation"));
        runAndWait(this->redistribution_workers, [this, &run]()
        {
            calculateStaticInundation(run->job_id, run->scenario_id, &run->cancelled);
        });

        const QJsonObject water = staticInundationStatus(run->job_id, run->scenario_id, &problem);
        if (!water.value(QStringLiteral("cache_ready")).toBool())
            throw std::runtime_error(problem.isEmpty() ? "Storm result could not be verified"
                                                       : problem.toStdString());
        result = QJsonObject{{JobId, run->job_id}, {ScenarioId, run->scenario_id},
                             {QStringLiteral("calculated_at"), currentTime()},
                             {Settings, run->settings}};
        for (const QString &field : {QStringLiteral("inundation_status"),
                                     QStringLiteral("depth_available"),
                                     QStringLiteral("allocation_assumed"),
                                     QStringLiteral("reconstructed_volume_m3"),
                                     QStringLiteral("inundated_area_m2")})
            result.insert(field, water.value(field));
        for (const QString &field : {QStringLiteral("gross_rainfall_volume_m3"),
                                     QStringLiteral("effective_runoff_volume_m3"),
                                     QStringLiteral("touches_domain_boundary")})
            result.insert(field, scenario.value(field));
    }
    catch (const std::exception &problem)
    {
        failure = QString::fromUtf8(problem.what());
        if (failure.isEmpty()) failure = QStringLiteral("Storm calculation failed");
    }
    finishStorm(run, result, failure);
}

void AnalysisService::finishStorm(const QSharedPointer<StormRun> &run, const QJsonObject &result,
                                  const QString &failure)
{
    QMutexLocker locker(&this->storms_mutex);
    this->active_storm_run.reset();
    // On shutdown nothing is changed; the next start cleans up.
    if (this->stopping.load() && !failure.isEmpty()) return;
    const QSharedPointer<Storm> storm = this->storm_map.value(run->storm_id);
    if (storm && storm->run == run)
    {
        const QJsonObject previous = storm->result;
        Storm changed = *storm;
        changed.run.reset();
        changed.error = failure;
        if (failure.isEmpty()) changed.result = result;
        if (!saveStormLocked(changed))
        {
            changed.error = QStringLiteral("Cannot save storm result");
            changed.result = previous;
        }
        *storm = changed;
        const QString previous_job = previous.value(JobId).toString();
        releaseScenarioLocked(previous_job, previous.value(ScenarioId).toString());
        releaseTerrainLocked(previous_job);
    }
    // Only has an effect if the storm did not take the new result.
    releaseScenarioLocked(run->job_id, run->scenario_id);
    releaseTerrainLocked(run->job_id);
}
} // namespace Aowis::Hydrology

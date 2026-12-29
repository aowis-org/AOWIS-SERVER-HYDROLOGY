// Saved storms: named rainfall settings with their latest calculated result.
//
// Each storm is one JSON file in the folder "storms" of its storage place,
// usually the output directory. Its result lives in the same place, in an
// ordinary terrain analysis with rainfall scenarios, marked as owned by
// storms through the terrain request stored in its manifest ("storm_terrain").
// Storms needing the same terrain share one analysis. What no storm refers to
// any more is removed right away; interrupted leftovers go on the next start.
#include <aowis/hydrology/service.h>

#include "calculation_estimate.h"
#include "scenario_pin.h"
#include "service_limits.h"
#include "storage_places.h"
#include "storm_records.h"
#include "stored_elevations.h"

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
#include <chrono>
#include <cmath>
#include <numbers>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace Aowis::Hydrology
{
namespace
{
constexpr qsizetype MaximumStorms = 10000;
constexpr qsizetype MaximumScenariosPerTerrain = 64; // limit of a terrain job
constexpr qint64 MaximumStormFileBytes = 4 * Internal::MaximumScenarioManifestBytes;
const QString Geometry = QStringLiteral("geometry");
const QString GridMode = QStringLiteral("grid_mode");
const QString Resolution = QStringLiteral("resolution_m");
const QString Coarsening = QStringLiteral("grid_coarsening");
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
    if (request.native_aligned)
        request.native_coarsening = std::uint32_t(settings.value(Coarsening).toInt(1));
    else request.resolution_m = settings.value(Resolution).toDouble();
    return request;
}

// The grid Map will most likely deliver for the request.
Internal::CalculationSize expectedSize(const AnalysisRequest &request)
{
    constexpr double metres_per_degree = 111195.08;
    double longitude_step = 1.0 / 3600.0;
    double latitude_step = 1.0 / 3600.0;
    if (!request.native_aligned)
    {
        const double latitude = (request.south + request.north) * 0.5 * std::numbers::pi / 180.0;
        latitude_step = request.resolution_m / metres_per_degree;
        longitude_step = latitude_step / std::cos(latitude);
    }
    else if (request.dataset == QStringLiteral("copernicus-glo30"))
    {
        // The finest spacing within the area; see resolveNativeTerrainGeometry().
        const double finest = request.south <= 0.0 && request.north >= 0.0 ? 0.0
            : std::min(std::abs(request.south), std::abs(request.north));
        longitude_step = glo30LongitudeStep(finest);
    }
    Internal::CalculationSize size;
    size.coarsening = request.native_coarsening;
    size.columns = std::uint64_t(std::ceil(
        (request.east - request.west) / (longitude_step * size.coarsening))) + 1;
    size.rows = std::uint64_t(std::ceil(
        (request.north - request.south) / (latitude_step * size.coarsening))) + 1;
    return size;
}

double sum(const Internal::StepSeconds &seconds, std::size_t first = 0,
           std::size_t last = Internal::StepCount)
{
    return std::accumulate(seconds.begin() + std::ptrdiff_t(first),
                           seconds.begin() + std::ptrdiff_t(last), 0.0);
}

double &secondsOf(Internal::StepSeconds &seconds, Internal::Step step)
{
    return seconds[std::size_t(step)];
}

// The basins can be found during the other steps of the terrain analysis; then
// only what is left of them afterwards counts.
Internal::StepSeconds overlapped(Internal::StepSeconds seconds, bool basins_alongside)
{
    double &basins = secondsOf(seconds, Internal::Step::AnalyzeBasins);
    if (basins_alongside)
        basins = std::max(0.0, basins - secondsOf(seconds, Internal::Step::AnalyzeTerrain) -
                                   secondsOf(seconds, Internal::Step::SaveTerrain));
    return seconds;
}

QString gigabytes(double bytes)
{
    return QString::number(bytes / 1.0e9, 'f', bytes < 1.0e10 ? 1 : 0);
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
    if (request.native_coarsening > 1) identity.insert(Coarsening, int(request.native_coarsening));
    return identity;
}

// Applies the given fields to the settings and checks the outcome as a whole.
QJsonObject changedSettings(QJsonObject settings, const QJsonObject &changes)
{
    for (const QString &field : {QStringLiteral("depth_mm"), QStringLiteral("duration_seconds"),
                                 QStringLiteral("effective_runoff_fraction"), GridMode, Resolution, Coarsening})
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
        const QJsonValue coarsening = settings.value(Coarsening);
        if (!coarsening.isUndefined() && (!coarsening.isDouble() || coarsening.toInt(-1) < 1 ||
            coarsening.toInt() > int(MaximumCoarsening) || coarsening.toInt() != coarsening.toDouble()))
            throw std::invalid_argument("Invalid storm grid_coarsening");
        // Not stored, so that settings saved before this field stay equal.
        if (coarsening.toInt(1) == 1) settings.remove(Coarsening);
    }
    else if (mode == QStringLiteral("requested"))
    {
        if (changes.value(Coarsening).toInt(1) != 1)
            throw std::invalid_argument("Invalid storm: only the native grid accepts grid_coarsening");
        settings.remove(Coarsening);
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
        QStringLiteral("effective_runoff_fraction"), GridMode, Resolution, Coarsening};
    for (const QString &field : request.keys())
        if (!known.contains(field))
            throw std::invalid_argument(QStringLiteral("Invalid storm field: %1").arg(field).toStdString());
}
} // namespace

// --- Files --------------------------------------------------------------------

QString AnalysisService::stormPath(const Storm &storm) const
{
    return QDir(placeDirectory(storm.place_id)).filePath(
        QStringLiteral("storms/%1.json").arg(storm.id));
}

bool AnalysisService::saveStormLocked(const Storm &storm) const
{
    if (!placePresent(storm.place_id)) return false;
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
    const auto write = [&data](const QString &path)
    {
        QSaveFile file(path);
        return QDir().mkpath(QFileInfo(path).path()) &&
            file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
    };
    if (!write(stormPath(storm))) return false;
    const QString remembered = rememberedStormPath(storm.place_id, storm.id);
    if (!remembered.isEmpty() && !write(remembered))
        qWarning("Storm %s will be missing in the list while its drive is not connected", qPrintable(storm.id));
    return true;
}

QSharedPointer<AnalysisService::Storm> AnalysisService::readStorm(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > MaximumStormFileBytes)
        throw std::runtime_error("unreadable file");
    const QJsonObject saved = QJsonDocument::fromJson(file.readAll()).object();
    const QSharedPointer<Storm> storm = QSharedPointer<Storm>::create();
    storm->id = saved.value(QStringLiteral("id")).toString();
    if (saved.value(QStringLiteral("format_version")).toInt() != 1 ||
        storm->id != QFileInfo(path).completeBaseName())
        throw std::runtime_error("unknown format or identity");
    storm->project_id = saved.value(QStringLiteral("project_id")).toString();
    storm->name = saved.value(QStringLiteral("name")).toString();
    storm->created_at = saved.value(QStringLiteral("created_at")).toString();
    storm->updated_at = saved.value(QStringLiteral("updated_at")).toString();
    storm->settings = changedSettings(saved.value(Settings).toObject(), {});
    storm->terrain_job_id = saved.value(QStringLiteral("terrain_job_id")).toString();
    storm->result = saved.value(QStringLiteral("result")).toObject();
    storm->error = saved.value(QStringLiteral("calculating")).toBool()
        ? QStringLiteral("Hydrology stopped before the calculation finished")
        : saved.value(QStringLiteral("error")).toString();
    return storm;
}

void AnalysisService::restoreStorms(const QSharedPointer<StoragePlace> &place)
{
    const bool available = placeAvailable(place->id);
    // Of a place that is not there, only what is remembered of it.
    const QDir folder(available ? QDir(place->directory).filePath(QStringLiteral("storms"))
                                : QFileInfo(rememberedStormPath(place->id, QStringLiteral("-"))).path());
    QMutexLocker locker(&this->storms_mutex);
    this->storm_map.removeIf([&place](const std::pair<const QString &, QSharedPointer<Storm> &> &entry)
    {
        return entry.second->place_id == place->id;
    });
    bool all_readable = true;
    int skipped = 0;
    for (const QString &name : folder.entryList({QStringLiteral("*.json")}, QDir::Files))
    {
        try
        {
            const QSharedPointer<Storm> storm = readStorm(folder.filePath(name));
            storm->place_id = place->id;
            // The folder is a copy of another place, or was one.
            const auto elsewhere = [this, &place](const QString &job_id)
            {
                return !job_id.isEmpty() && !job(job_id).isEmpty() && jobPlace(job_id) != place->id;
            };
            if (this->storm_map.contains(storm->id) || elsewhere(storm->terrain_job_id) ||
                elsewhere(storm->result.value(JobId).toString()))
            {
                ++skipped;
                throw std::runtime_error("it is in another storage place, too");
            }
            this->storm_map.insert(storm->id, storm);
        }
        catch (const std::exception &problem)
        {
            all_readable = false;
            qWarning("Skipping storm %s: %s", qPrintable(name), problem.what());
        }
    }
    {
        QMutexLocker places_locker(&this->places_mutex);
        place->skipped_storms = skipped;
    }
    if (!available) return;
    // Remember them as they are now.
    if (!place->home)
    {
        const QDir remembered(QFileInfo(rememberedStormPath(place->id, QStringLiteral("-"))).path());
        for (const QString &name : remembered.entryList({QStringLiteral("*.json")}, QDir::Files))
            QFile::remove(remembered.filePath(name));
        QDir().mkpath(remembered.path());
        for (const QSharedPointer<Storm> &storm : std::as_const(this->storm_map))
            if (storm->place_id == place->id)
                QFile::copy(stormPath(*storm), remembered.filePath(storm->id + QStringLiteral(".json")));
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
        const QString id = job.value(QStringLiteral("id")).toString();
        if (!job.contains(QStringLiteral("storm_terrain")) || jobPlace(id) != place->id) continue;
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

void AnalysisService::requireChangeableLocked(const Storm &storm, bool moving_allowed) const
{
    requirePlace(storm.place_id);
    if (!moving_allowed && this->moving_storms.contains(storm.id))
        throw std::runtime_error("Storm is being moved to another storage place");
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
    if (this->config.storage_places && !placeAvailable(storm.place_id)) return false;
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
        calculation = stormProgress(*storm.run, storm.run->stage == QStringLiteral("terrain")
            ? job(storm.run->job_id) : QJsonObject());
    }
    else if (!placeAvailable(storm.place_id))
    {
        state = QStringLiteral("unavailable");
        problem.clear();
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
    if (this->config.storage_places)
    {
        json.insert(QStringLiteral("storage_place"), storm.place_id);
        json.insert(QStringLiteral("storage_place_name"), placeName(storm.place_id));
        if (this->moving_storms.contains(storm.id))
            json.insert(QStringLiteral("moving"), true);
    }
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

QJsonObject AnalysisService::stormProgress(const StormRun &run, const QJsonObject &terrain) const
{
    using Internal::Step;
    const QString detail = terrain.value(QStringLiteral("state")).toString();
    // Checking the finished result counts as the last stage.
    const QString stage = run.stage == QStringLiteral("finishing") ? QStringLiteral("inundation") : run.stage;
    QJsonObject json{{QStringLiteral("stage"), stage}, {QStringLiteral("detail"), detail},
                     {QStringLiteral("in_chunks"), run.in_chunks}};
    if (run.stage == QStringLiteral("queued"))
    {
        json.insert(QStringLiteral("progress"), 0.0);
        return json;
    }
    const auto now = std::chrono::steady_clock::now();
    Step step = Step::FetchTerrain;
    double step_elapsed = terrain.value(QStringLiteral("state_seconds")).toDouble();
    double fraction = -1.0; // unknown
    if (run.stage == QStringLiteral("terrain"))
    {
        const bool basins_done = terrain.value(QStringLiteral("stage_timings_ms")).toObject()
            .contains(QStringLiteral("depression_hierarchy"));
        if (detail == QStringLiteral("analyzing")) step = Step::AnalyzeTerrain;
        else if (detail == QStringLiteral("saving") && !basins_done) step = Step::SaveTerrain;
        else if (detail == QStringLiteral("analyzing-basins")) step = Step::AnalyzeBasins;
        else if (basins_done)
        {
            step = Step::AnalyzeBasins;
            fraction = 1.0;
        }
        else fraction = terrain.value(QStringLiteral("fetched_fraction")).toDouble();
    }
    else
    {
        step = run.stage == QStringLiteral("rainfall") ? Step::Rainfall
            : run.stage == QStringLiteral("redistribution") ? Step::Redistribution : Step::Inundation;
        step_elapsed = std::chrono::duration<double>(now - run.stage_started).count();
    }
    const double expected = run.expected[std::size_t(step)];
    double remaining = 0.0;
    if (step == Step::FetchTerrain)
        // The first patches say more than the estimate as soon as there are some.
        remaining = fraction > 0.02 ? step_elapsed * (1.0 - fraction) / fraction
                                    : std::max(0.0, expected - step_elapsed);
    else if (fraction < 0.0)
    {
        // Approaches the end without reaching it when a step takes longer.
        const double share = expected > 0.0 ? step_elapsed / expected : 1.0;
        fraction = share < 0.8 ? share : 1.0 - 0.2 * std::exp(-(share - 0.8) / 0.2);
        remaining = std::max(expected * (1.0 - fraction), 0.0);
    }
    const double total = sum(run.expected);
    if (total > 0.0)
        json.insert(QStringLiteral("progress"), std::clamp(
            (sum(run.expected, 0, std::size_t(step)) + fraction * expected) / total, 0.0, 1.0));
    json.insert(QStringLiteral("elapsed_seconds"),
                std::chrono::duration<double>(now - run.started).count());
    json.insert(QStringLiteral("remaining_seconds"),
                remaining + sum(run.expected, std::size_t(step) + 1));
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
        refreshStoragePlaces();
        QMutexLocker locker(&this->storms_mutex);
        if (this->storm_map.size() >= MaximumStorms)
            throw std::invalid_argument("Too many storms");
        {
            QMutexLocker places_locker(&this->places_mutex);
            storm->place_id = this->active_place;
        }
        requirePlace(storm->place_id);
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
        requireChangeableLocked(*storm, true);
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
        // In the same place: it shares the terrain.
        requireChangeableLocked(*source);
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
    try { requireChangeableLocked(*storm); }
    catch (const std::exception &problem)
    {
        setError(error, problem);
        return false;
    }
    const QString path = stormPath(*storm);
    if (!QFile::remove(path) && QFile::exists(path))
    {
        if (error != nullptr) *error = QStringLiteral("Cannot delete storm");
        return false;
    }
    const QString remembered = rememberedStormPath(storm->place_id, storm_id);
    if (!remembered.isEmpty()) QFile::remove(remembered);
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

QString AnalysisService::reusableTerrainLocked(const QJsonObject &settings, const QString &place_id,
                                               bool moving_allowed) const
{
    const AnalysisRequest request = terrainRequest(settings, this->config.dataset);
    // A larger terrain serves as well. Its edges are farther away from the
    // storm, so the water is followed at least as far as in one of its own.
    for (const QString &id : stormTerrains(terrainIdentity(request)) +
                             enclosingStormTerrains(request, expectedSize(request).cells()))
        if (jobPlace(id) == place_id && (moving_allowed || !this->moving_jobs.contains(id)) &&
            referencedScenariosLocked(id).size() < MaximumScenariosPerTerrain) return id;
    return {};
}

// What the steps of a storm calculation will take.
Internal::StepSeconds AnalysisService::expectedSeconds(const Internal::CalculationSize &size,
                                                       bool terrain_ready, bool in_chunks) const
{
    Internal::StepSeconds seconds = in_chunks ? this->chunks_speed->estimate(size)
        : overlapped(this->calculation_speed->estimate(size), basinsAlongside(size.cells()));
    if (terrain_ready) std::fill_n(seconds.begin(), std::size_t(Internal::Step::Rainfall), 0.0);
    return seconds;
}

QJsonObject AnalysisService::stormEstimateJson(const QJsonObject &settings,
                                               const QString &reusable_terrain,
                                               const QString &place_id) const
{
    const AnalysisRequest request = terrainRequest(settings, this->config.dataset);
    const double memory = freeMemoryBytes();
    // The cache makes room when necessary.
    const double disk_free = Internal::availableDiskBytes(placeDirectory(place_id));
    const std::shared_ptr<Internal::ElevationCache> cache = placeCache(place_id);
    const double disk = disk_free > 0.0 ? disk_free + (cache ? double(cache->bytes()) : 0.0) : 0.0;
    const double maximum_cells = double(maximumTerrainCells(true));
    // Why a grid cannot be calculated in one go; empty if it can.
    const auto obstacle = [&](std::uint64_t cells)
    {
        if (double(cells) > maximum_cells) return QStringLiteral("cells");
        if (!fitsIntoMemory(cells, Internal::MemoryBytesPerCell)) return QStringLiteral("memory");
        if (disk > 0.0 && Internal::requiredDiskBytes(cells, false) > disk) return QStringLiteral("disk");
        return QString();
    };
    Internal::CalculationSize size = expectedSize(request);
    const QJsonObject terrain = reusable_terrain.isEmpty() ? QJsonObject() : job(reusable_terrain);
    if (!terrain.isEmpty())
    {
        size.columns = std::uint64_t(terrain.value(QStringLiteral("columns")).toDouble());
        size.rows = std::uint64_t(terrain.value(QStringLiteral("rows")).toDouble());
    }
    else size.fetched_share = missingShare(request);
    const Internal::StepSeconds seconds = expectedSeconds(size, !terrain.isEmpty(), false);
    const QString problem = obstacle(size.cells());
    QJsonValue chunks = QJsonValue::Null;
    if (problem == QStringLiteral("memory"))
    {
        const Internal::StepSeconds chunks_seconds = expectedSeconds(size, !terrain.isEmpty(), true);
        const double chunks_disk = Internal::requiredDiskBytes(size.cells(), true);
        chunks = QJsonObject{
            {QStringLiteral("seconds"), sum(chunks_seconds)},
            {QStringLiteral("terrain_seconds"), chunks_seconds[std::size_t(Internal::Step::FetchTerrain)]},
            {QStringLiteral("measured"), this->chunks_speed->measured()},
            {QStringLiteral("disk_bytes"), chunks_disk},
            {QStringLiteral("feasible"), disk <= 0.0 || chunks_disk <= disk}};
    }
    QJsonValue suggestion = QJsonValue::Null;
    if (!problem.isEmpty() && request.native_aligned)
        for (const std::uint32_t coarsening : {2U, 3U, 4U, 6U, 10U, 20U, 30U, 60U})
        {
            if (coarsening <= request.native_coarsening) continue;
            AnalysisRequest coarser = request;
            coarser.native_coarsening = coarsening;
            if (!obstacle(expectedSize(coarser).cells()).isEmpty()) continue;
            suggestion = int(coarsening);
            break;
        }
    // Cells are as high as one arc second per sample, and narrower.
    constexpr double metres_per_arc_second = 30.887;
    return QJsonObject{
        {QStringLiteral("columns"), double(size.columns)},
        {QStringLiteral("rows"), double(size.rows)},
        {QStringLiteral("cells"), double(size.cells())},
        {QStringLiteral("cell_size_m"), request.native_aligned
            ? metres_per_arc_second * size.coarsening : request.resolution_m},
        {QStringLiteral("seconds"), sum(seconds)},
        {QStringLiteral("terrain_seconds"), seconds[std::size_t(Internal::Step::FetchTerrain)]},
        {QStringLiteral("measured"), this->calculation_speed->measured()},
        {QStringLiteral("terrain_ready"), !terrain.isEmpty()},
        {QStringLiteral("known_terrain_share"), terrain.isEmpty() ? 1.0 - size.fetched_share : 1.0},
        {QStringLiteral("memory_bytes"), Internal::requiredMemoryBytes(size.cells())},
        {QStringLiteral("memory_available_bytes"), memory > 0.0 ? QJsonValue(memory)
                                                                : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("disk_bytes"), Internal::requiredDiskBytes(size.cells(), false)},
        {QStringLiteral("disk_available_bytes"), disk > 0.0 ? QJsonValue(disk)
                                                            : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("maximum_cells"), maximum_cells},
        {QStringLiteral("feasible"), problem.isEmpty()},
        {QStringLiteral("obstacle"), problem},
        {QStringLiteral("chunks"), chunks},
        {QStringLiteral("suggested_grid_coarsening"), suggestion}
    };
}

QJsonObject AnalysisService::stormEstimate(const QString &storm_id, QString *error) const
{
    if (error != nullptr) error->clear();
    try
    {
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
        if (!storm) throw std::invalid_argument("Unknown storm");
        if (!storm->settings.contains(Geometry))
            throw std::invalid_argument("Invalid storm: draw a rainfall area first");
        requireChangeableLocked(*storm, true);
        return stormEstimateJson(storm->settings,
            reusableTerrainLocked(storm->settings, storm->place_id, true), storm->place_id);
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

bool AnalysisService::requireCapacity(const QJsonObject &settings,
                                      const QString &reusable_terrain,
                                      const QString &place_id, bool allow_chunks) const
{
    const QJsonObject estimate = stormEstimateJson(settings, reusable_terrain, place_id);
    const QString obstacle = estimate.value(QStringLiteral("obstacle")).toString();
    if (obstacle.isEmpty()) return false;
    const auto number = [&estimate](const char *field)
    {
        return estimate.value(QLatin1String(field)).toDouble();
    };
    if (obstacle == QStringLiteral("cells"))
        throw std::runtime_error(QStringLiteral(
            "Storm too large: %1 million cells, but max_cells in the server configuration allows %2 million")
            .arg(number("cells") / 1.0e6, 0, 'f', 1).arg(number("maximum_cells") / 1.0e6, 0, 'f', 1)
            .toStdString());
    const QJsonObject chunks = estimate.value(QStringLiteral("chunks")).toObject();
    const bool in_chunks = !chunks.isEmpty();
    if (!in_chunks || !chunks.value(QStringLiteral("feasible")).toBool())
        throw std::runtime_error(QStringLiteral("Storm too large: it needs about %1 GB of disk space, but only %2 GB are free")
            .arg(gigabytes(in_chunks ? chunks.value(QStringLiteral("disk_bytes")).toDouble() : number("disk_bytes")),
                 gigabytes(number("disk_available_bytes"))).toStdString());
    if (!allow_chunks)
        throw std::runtime_error(QStringLiteral("Storm needs chunks: calculated in one go it needs about %1 GB of memory, "
            "but only %2 GB are free. In chunks it takes longer, so please confirm that first")
            .arg(gigabytes(number("memory_bytes")), gigabytes(number("memory_available_bytes"))).toStdString());
    return true;
}

void AnalysisService::makeRoomForTerrain(const QJsonObject &settings, const QString &place_id,
                                         bool in_chunks) const
{
    const double disk = Internal::availableDiskBytes(placeDirectory(place_id));
    const double required = Internal::requiredDiskBytes(
        expectedSize(terrainRequest(settings, this->config.dataset)).cells(), in_chunks);
    const std::shared_ptr<Internal::ElevationCache> cache = placeCache(place_id);
    if (disk <= 0.0 || required <= disk || !cache) return;
    cache->shrinkTo(std::uint64_t(std::max(0.0, double(cache->bytes()) - (required - disk))));
}

QJsonObject AnalysisService::calculateStorm(const QString &storm_id, QString *error, bool allow_chunks)
{
    if (error != nullptr) error->clear();
    try
    {
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> storm = this->storm_map.value(storm_id);
        if (!storm) throw std::invalid_argument("Unknown storm");
        if (!storm->settings.contains(Geometry))
            throw std::invalid_argument("Invalid storm: draw a rainfall area first");
        requireChangeableLocked(*storm);
        const bool calculating = storm->run && storm->run->settings == storm->settings;
        const bool ready = !storm->run && storm->error.isEmpty() &&
            storm->result.value(Settings).toObject() == storm->settings &&
            resultUsableLocked(*storm);
        if (calculating || ready) return stormJsonLocked(*storm);
        // Say so now rather than after the terrain has been fetched.
        requireCapacity(storm->settings, reusableTerrainLocked(storm->settings, storm->place_id),
                        storm->place_id, allow_chunks);

        Storm changed = *storm;
        changed.error.clear();
        changed.run = QSharedPointer<StormRun>::create();
        changed.run->storm_id = storm_id;
        changed.run->place_id = storm->place_id;
        changed.run->settings = storm->settings;
        changed.run->allow_chunks = allow_chunks;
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
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - run->stage_started).count();
    if (run->stage == QStringLiteral("rainfall"))
        secondsOf(run->taken, Internal::Step::Rainfall) = seconds;
    else if (run->stage == QStringLiteral("redistribution"))
        secondsOf(run->taken, Internal::Step::Redistribution) = seconds;
    else if (run->stage == QStringLiteral("inundation"))
        secondsOf(run->taken, Internal::Step::Inundation) = seconds;
    run->stage = stage;
    run->stage_started = now;
}

bool AnalysisService::prepareStormTerrain(const QSharedPointer<StormRun> &run)
{
    AnalysisRequest request = terrainRequest(run->settings, this->config.dataset);
    request.allow_chunks = run->in_chunks;
    const QJsonObject identity = terrainIdentity(request);
    while (true)
    {
        bool submitted = false;
        setStormStage(run, QStringLiteral("terrain"));
        QString problem;
        {
            // Holding the lock keeps a terrain from being removed between
            // finding or submitting it and marking it as used by this run.
            QMutexLocker locker(&this->storms_mutex);
            requirePlace(run->place_id);
            run->job_id = reusableTerrainLocked(run->settings, run->place_id);
            run->size = expectedSize(request);
            if (run->job_id.isEmpty()) run->size.fetched_share = missingShare(request);
            run->expected = expectedSeconds(run->size, !run->job_id.isEmpty(), run->in_chunks);
            if (run->job_id.isEmpty())
            {
                run->job_id = submitJob(request, identity, run->place_id, &problem);
                submitted = true;
            }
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
            if (state == QStringLiteral("completed") && !verifying) return submitted;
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

void AnalysisService::learnSpeed(const QSharedPointer<StormRun> &run, bool new_terrain)
{
    const QJsonObject terrain = job(run->job_id);
    Internal::CalculationSize size = run->size;
    size.columns = std::uint64_t(terrain.value(QStringLiteral("columns")).toDouble());
    size.rows = std::uint64_t(terrain.value(QStringLiteral("rows")).toDouble());
    size.fetched_share = 1.0 - terrain.value(QStringLiteral("terrain_fetch_details")).toObject()
        .value(QStringLiteral("reused_cells")).toDouble() / double(std::max<std::uint64_t>(1, size.cells()));
    Internal::StepSeconds taken = run->taken;
    if (new_terrain)
    {
        const QJsonObject timings = terrain.value(QStringLiteral("stage_timings_ms")).toObject();
        const auto seconds = [&timings](const char *name)
        {
            return timings.value(QLatin1String(name)).toDouble() / 1000.0;
        };
        secondsOf(taken, Internal::Step::FetchTerrain) = seconds("terrain_fetch");
        secondsOf(taken, Internal::Step::AnalyzeTerrain) = seconds("d8_analysis");
        secondsOf(taken, Internal::Step::SaveTerrain) = seconds("raster_persistence");
        secondsOf(taken, Internal::Step::AnalyzeBasins) =
            seconds("depression_hierarchy") + seconds("basin_persistence");
    }
    (run->in_chunks ? this->chunks_speed : this->calculation_speed)->learn(size, taken);
}

void AnalysisService::runStorm(const QSharedPointer<StormRun> &run)
{
    {
        QMutexLocker locker(&this->storms_mutex);
        if (run->cancelled.load()) return; // no longer attached to its storm
        this->active_storm_run = run;
        run->started = run->stage_started = std::chrono::steady_clock::now();
    }
    QJsonObject result;
    QString failure;
    try
    {
        {
            // Memory or disk space can have become scarce while it was waiting.
            QMutexLocker locker(&this->storms_mutex);
            requirePlace(run->place_id);
            const QString terrain = reusableTerrainLocked(run->settings, run->place_id);
            run->in_chunks = requireCapacity(run->settings, terrain, run->place_id, run->allow_chunks);
            if (terrain.isEmpty() || run->in_chunks)
                makeRoomForTerrain(run->settings, run->place_id, run->in_chunks);
        }
        const bool new_terrain = prepareStormTerrain(run);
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

        setStormStage(run, QStringLiteral("finishing"));
        learnSpeed(run, new_terrain);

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

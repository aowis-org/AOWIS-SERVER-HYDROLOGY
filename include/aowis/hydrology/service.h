#ifndef AOWIS_HYDROLOGY_SERVICE_H
#define AOWIS_HYDROLOGY_SERVICE_H

#include <aowis/hydrology/analysis.h>
#include <aowis/hydrology/flow_network.h>
#include <aowis/hydrology/rainfall.h>
#include <aowis/hydrology/spatial_queries.h>
#include <aowis/hydrology/terrain_source.h>
#include <aowis/hydrology/waterways.h>

#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QQueue>
#include <QSemaphore>
#include <QSet>
#include <QSharedPointer>
#include <QString>
#include <QThreadPool>
#include <QTemporaryDir>
#include <QWaitCondition>

#include <memory>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <optional>
#include <vector>

namespace Aowis::Hydrology
{

struct AnalysisRequest
{
    QString dataset;
    double west = 0.0;
    double south = 0.0;
    double east = 0.0;
    double north = 0.0;
    double resolution_m = 30.0;
    bool fill_depressions = true;
    bool breach_depressions = false;
    double maximum_breach_cut_depth_m = 3.0;
    std::uint32_t maximum_breach_path_cells = 8;
    double maximum_breach_excavation_m3 = 100000.0;
    std::uint32_t maximum_breach_candidates = 2000;
    bool native_aligned = false;  // Ignore resolution_m; use Map's native lattice.
    // Native lattice only: each cell is the mean of this many source samples
    // per axis (1..64). Larger cells make larger areas affordable.
    std::uint32_t native_coarsening = 1;
    // Calculates terrain that does not fit into the free memory in chunks, with
    // its large arrays on the disk. That takes longer.
    bool allow_chunks = false;
};

namespace Internal
{
class CalculationSpeed;
struct CalculationSize;
class ElevationCache;
struct StoredElevations;
}
struct CachedBasinHierarchy; // service-internal decoded hierarchy + UUID index

// Used by standalone builds or tests to supply terrain without Map HTTP.
// The callback runs on a worker thread and must be safe to invoke there.
using TerrainReader = std::function<ElevationGrid(
    const ElevationGrid &, const QString &, const std::atomic<bool> &)>;

struct ServiceConfig
{
    SourceConfig source;
    QString output_directory;
    QString dataset = QStringLiteral("copernicus-glo30");
    // Largest terrain analysis. Zero: whatever fits into the free memory, or for
    // storms calculated in chunks onto the disk.
    std::uint64_t maximum_cells = 0;
    // Memory to plan with instead of the free memory; zero measures it.
    std::uint64_t maximum_memory_bytes = 0;
    // DEM-based coupled geometry/scenario forcing is an additional costly
    // workload. Keep its independently configurable ceiling explicit.
    std::uint64_t maximum_coupled_dem_cells = 10000000;
    // Bounded number of simultaneous terrain-analysis jobs (1..4). Each
    // REST job can also issue source.max_concurrent_requests Map requests.
    // Keep the default at one for embedded integrations and large rasters.
    int max_concurrent_analyses = 1;
    // Maximum accepted terrain analyses that are queued or running together.
    // Independent from completed/failed/canceled results, which stay on disk.
    // Must be >= max_concurrent_analyses (1..64).
    int max_outstanding_analyses = 8;
    // Bound the *combined* cells in dispatched terrain workers, not merely
    // their number. Zero (default) inherits maximum_cells. This is a workload
    // proxy, NOT a guaranteed peak-RSS bound; rainfall/coupled tasks have
    // separate queues and can overlap terrain computations.
    std::uint64_t max_active_terrain_cells = 0;
    // Synchronous whole-grid queries (channel networks, affected networks,
    // basin storage/curves, uncached hierarchy loads, synchronous rainfall
    // scenarios) each materialize full-grid arrays of up to 16 bytes/cell on
    // the calling thread. At most this many run at once (1..16); further
    // callers fail fast with "Heavy query capacity busy" instead of
    // multiplying peak memory by the number of HTTP workers.
    int max_concurrent_heavy_queries = 2;
    // Decoded basin hierarchies (with a UUID index) kept in memory for
    // basin listing/lookup, bounded by the total number of cached basins.
    std::uint64_t hierarchy_cache_basins = 4000000;
    // Disk space for elevations that no storm needs any more. They make it
    // faster to calculate the same place again. Zero keeps none.
    std::uint64_t elevation_cache_bytes = 10000000000ULL;
    // Lets clients keep saved storms in further folders, chosen by them; see
    // docs/STORAGE_PLACES.md. Not for servers: their clients must not choose
    // folders on the server.
    bool storage_places = false;
    TerrainReader terrain_reader; // optional; defaults to Map HTTP/in-process adapter
};

// Transport-independent Hydrology job service. No Qt HttpServer dependency.
// One instance owns its queue and persistent job metadata. The terrain_reader
// and any externally owned Map instance must outlive this service.
class AnalysisService final
{
public:
    explicit AnalysisService(const ServiceConfig &config);
    ~AnalysisService();
    AnalysisService(const AnalysisService &) = delete;
    AnalysisService &operator=(const AnalysisService &) = delete;

    // Removes catchment spools left behind by killed processes. SHA-256
    // verification of restored analyses runs in the background; such a job
    // reports "artifact_verification": "pending" and its data endpoints
    // fail with "Analysis integrity verification in progress" until done.
    bool initialize(QString *error);
    // Blocks until the background verification of restored analyses has
    // finished (embedders wanting the former blocking startup call this right
    // after initialize()). Returns false on timeout; -1 waits indefinitely.
    bool waitForArtifactVerification(int timeout_ms = -1);
    QString submit(const AnalysisRequest &request, QString *error);
    QJsonObject job(const QString &id) const;
    QJsonArray jobs() const;
    // Admission and queue state for status reporting, including in-flight
    // submissions that have reserved capacity but not yet published a job.
    QJsonObject terrainJobCapacity() const;
    // Most cells an analysis can have now: maximum_cells or what fits into memory.
    std::uint64_t maximumTerrainCells() const;
    bool cancel(const QString &id);
    // stride > 1 gives an overview: one value per block of stride x stride
    // cells (up to 64), taken from the cell in its middle, or for the
    // upstream area the largest one.
    QByteArray rasterWindow(const QString &id, const QString &layer,
                            int x, int y, int width, int height, QString *error,
                            int stride = 1) const;
    QByteArray catchment(const QString &id, int x, int y, QString *error) const;
    // Heavy full-grid catchments can be requested without occupying an HTTP
    // handler. Task state/masks are transient; masks are spooled to disk and
    // the bounded task cache is discarded when this service stops.
    // With outline, the result is catchmentTaskOutline() instead of a mask.
    QJsonObject startCatchment(const QString &id, int x, int y, QString *error,
                               bool outline = false);
    QJsonObject catchmentTask(const QString &id, const QString &task_id,
                              QString *error) const;
    QByteArray catchmentTaskMask(const QString &id, const QString &task_id,
                                 QString *error) const;
    // Open the immutable spool under its eviction lock. Streaming callers
    // retain the file descriptor across task eviction without holding the lock.
    std::shared_ptr<QFile> catchmentTaskMaskFile(const QString &id,
        const QString &task_id, QString *error) const;
    // The boundary for drawing it, as a GeoJSON Feature; see
    // docs/DRAINAGE_NETWORKS.md. Unlike watershedBoundary() it is bounded in
    // size for every grid, and simplified where that requires it.
    QJsonObject catchmentTaskOutline(const QString &id, const QString &task_id,
                                     QString *error) const;
    bool cancelCatchmentTask(const QString &id, const QString &task_id,
                             QString *error);

    // Transport-independent spatial queries on a completed persistent graph.
    // Trace reads only cells along its path; network extraction is bounded by
    // the selected-channel and segment budgets to limit memory and output.
    QJsonObject downstreamTrace(const QString &id, int x, int y,
                                double maximum_distance_km, QString *error) const;
    QJsonObject channelNetwork(const QString &id, double minimum_area_km2,
                               QString *error) const;
    // Polygonal D8 watershed for one outlet: GeoJSON MultiPolygon including
    // holes/disjoint components and domain-clipping diagnostics.
    QJsonObject channelNetworkWindow(const QString &id, double minimum_area_km2,
                                     const DrainageWindow &window, QString *error) const;
    QJsonObject watershedBoundary(const QString &id, int x, int y,
                                  QString *error) const;
    // Streams with their flow direction for drawing them at one scale, for a
    // terrain of any size; see docs/STORM_FLOW.md.
    QJsonObject waterways(const QString &id, const WaterwayRequest &request, QString *error) const;
    // With an index waterways() reads only the streams instead of all land in
    // the window. New analyses have one; for older ones it is built once, on
    // request. Without it waterways() works as well, only slower.
    QJsonObject startWaterwayIndex(const QString &id, QString *error);
    QJsonObject waterwayIndexStatus(const QString &id, QString *error) const;
    // A WGS84 GeoJSON Polygon/MultiPolygon rainfall *selection*. Returns
    // the topologically downstream-affected channels, not rainfall volumes.
    QJsonObject affectedNetwork(const QString &id, const QJsonObject &request,
                                QString *error) const;

    // UUID-addressed depression hierarchy for a completed terrain analysis.
    // Numeric basin positions are strictly internal and never public entity IDs.
    QJsonObject basins(const QString &id, int offset, int limit, QString *error) const;
    QJsonObject basin(const QString &id, const QString &basin_uuid, QString *error) const;
    QJsonObject basinStorage(const QString &id, const QString &basin_uuid,
                             double level_m, QString *error) const;
    QJsonObject basinStorageCurve(const QString &id, const QString &basin_uuid,
                                  int samples, QString *error) const;

    // Rainfall scenarios reuse one immutable terrain-analysis job. The
    // resulting row-major runoff raster is persisted separately by UUID;
    // no D8 routing, infiltration timing, or basin filling occurs here.
    QJsonObject createRainfallScenario(const QString &id, const QJsonObject &request,
                                       QString *error) const;
    // Non-blocking scenario creation. Unlike the legacy synchronous method,
    // task submission never loads a DEM or calculates polygon coverage.
    // A bounded cancelable queue is owned by the service (HTTP independent).
    QJsonObject startRainfallScenario(const QString &id, const QJsonObject &request,
                                     QString *error);
    QJsonObject rainfallScenarioTask(const QString &id, const QString &task_id,
                                    QString *error) const;
    bool cancelRainfallScenarioTask(const QString &id, const QString &task_id,
                                   QString *error);
    QJsonArray rainfallScenarios(const QString &id, QString *error) const;
    QJsonObject rainfallScenario(const QString &id, const QString &scenario_uuid,
                                 QString *error) const;
    QByteArray rainfallRunoffWindow(const QString &id, const QString &scenario_uuid,
                                    int x, int y, int width, int height,
                                    QString *error, int stride = 1) const;
    // Static redistribution of a saved scenario. The first request calculates
    // and atomically caches an immutable result; later requests read only the
    // requested records, with integrity validation and cache repair. Basin
    // totals are nested; sum only root basins for total storage.
    QJsonObject rainfallRedistribution(const QString &id, const QString &scenario_uuid,
                                       int offset, int limit, QString *error) const;

    // Schedule a bounded background redistribution. Repeated submissions for
    // one scenario return its active task, or the completed cached result.
    // Task IDs are UUIDs; task states are transient, but result caches survive
    // restarts. No HTTP or GUI dependency.
    QJsonObject startRainfallRedistribution(const QString &id, const QString &scenario_uuid,
                                           QString *error);
    QJsonObject rainfallRedistributionStatus(const QString &id,
                                              const QString &scenario_uuid,
                                              QString *error) const;
    bool cancelRainfallRedistribution(const QString &id, const QString &scenario_uuid,
                                      QString *error);
    // Cache-only result lookup: never runs a synchronous calculation.
    QJsonObject rainfallRedistributionReady(const QString &id, const QString &scenario_uuid,
                                            int offset, int limit, QString *error) const;

    // Static standing-water reconstruction is a separate derived, asynchronous
    // artifact. GET methods never recalculate a missing or invalid cache.
    QJsonObject startStaticInundation(const QString &id, const QString &scenario_uuid,
                                      QString *error);
    QJsonObject staticInundationStatus(const QString &id, const QString &scenario_uuid,
                                       QString *error) const;
    // With stride > 1 one value per block of cells: its largest depth.
    QByteArray staticInundationDepthWindow(const QString &id, const QString &scenario_uuid,
                                           int x, int y, int width, int height,
                                           QString *error, int stride = 1) const;
    bool cancelStaticInundation(const QString &id, const QString &scenario_uuid,
                                QString *error);

    // How much water of the storm passes each cell, and a rough estimate of how
    // fast it flows there; see docs/STORM_FLOW.md. Calculated on request and
    // kept with the scenario; GET methods never calculate.
    QJsonObject startStormFlow(const QString &id, const QString &scenario_uuid, QString *error);
    QJsonObject stormFlowStatus(const QString &id, const QString &scenario_uuid, QString *error) const;
    bool cancelStormFlow(const QString &id, const QString &scenario_uuid, QString *error);
    enum class FlowLayer { Volume, Speed };
    // Little-endian float32. With stride > 1 the largest value of each block.
    QByteArray stormFlowWindow(const QString &id, const QString &scenario_uuid, FlowLayer layer,
                               int x, int y, int width, int height,
                               QString *error, int stride = 1) const;

    // Independent, opt-in dynamic reservoir simulations with EXPLICIT hydraulic
    // curves, controls and timed inflows. Results never modify scenario caches.
    QJsonObject startCoupledSimulation(const QString &id, const QJsonObject &request,
                                       QString *error);
    QJsonObject coupledSimulationStatus(const QString &id, const QString &simulation_id,
                                        QString *error) const;
    QJsonObject coupledSimulationSnapshots(const QString &id, const QString &simulation_id,
                                           int offset, int limit, QString *error) const;
    bool cancelCoupledSimulation(const QString &id, const QString &simulation_id,
                                 QString *error);

    // Saved storms: named rainfall settings plus their latest result. The
    // service runs the whole calculation (terrain, rainfall, redistribution,
    // standing water) and owns the files it produces: they are removed when no
    // storm refers to them any more. Other analyses are never touched.
    // Every method returning a storm returns its full JSON; see
    // docs/SAVED_STORMS.md for the fields and states.
    QJsonObject createStorm(const QJsonObject &request, QString *error);
    // Without geometry; sorted by name. No project_id lists every storm.
    QJsonArray storms(const std::optional<QString> &project_id = std::nullopt) const;
    QJsonObject storm(const QString &storm_id, QString *error) const;
    // Changes only the fields present in changes, also during a calculation.
    QJsonObject updateStorm(const QString &storm_id, const QJsonObject &changes,
                            QString *error);
    // The copy shares the terrain and the result until it is recalculated.
    QJsonObject duplicateStorm(const QString &storm_id, const QJsonObject &changes,
                               QString *error);
    bool deleteStorm(const QString &storm_id, QString *error);
    // Queues a calculation of the current settings. Does nothing when they are
    // already calculated or being calculated. A storm that does not fit into the
    // free memory is only calculated with allow_chunks: in chunks, which takes
    // longer. Without it the error begins with "Storm needs chunks".
    QJsonObject calculateStorm(const QString &storm_id, QString *error, bool allow_chunks = false);
    // Time, memory and disk space calculating the storm now would take. Does
    // not ask Map; the grid size follows from the known sample spacing.
    QJsonObject stormEstimate(const QString &storm_id, QString *error) const;
    bool cancelStormCalculation(const QString &storm_id, QString *error);

    // Storage places: the folders in which storms are saved. New storms go to
    // the active one. Needs ServiceConfig::storage_places. docs/STORAGE_PLACES.md
    // has the JSON.
    QJsonObject storagePlaces();
    // Notices drives that were connected or disconnected since the last call,
    // so call it before storms(). Cheap as long as nothing has changed.
    void refreshStoragePlaces();
    QJsonObject addStoragePlace(const QJsonObject &request, QString *error);
    // Renames a place or makes it the active one.
    QJsonObject changeStoragePlace(const QString &place_id, const QJsonObject &changes, QString *error);
    // Forgets the place and leaves its files alone.
    bool removeStoragePlace(const QString &place_id, QString *error);
    // Moves storms in the background, one move at a time.
    QJsonObject moveStorms(const QJsonObject &request, QString *error);
    QJsonObject storageMove() const;
    bool cancelStorageMove(QString *error);

    static QByteArray layerMime(const QString &layer);

private:
    struct Job;
    struct RainfallTask;
    struct Storm;
    struct StormRun;
    struct ScenarioPin;
    struct StoragePlace;
    struct MoveRecord;
    struct StormGroup;
    struct StorageMove;
    struct JobWriter;
    struct CatchmentTask
    {
        QString id;
        QString analysis_id;
        int x = 0;
        int y = 0;
        QString state = QStringLiteral("queued");
        QString error;
        QString mask_path;
        bool wants_outline = false;
        QJsonObject outline;
        std::atomic<bool> cancelled {false};
    };
    struct RedistributionTask;
    struct InundationTask;
    struct FlowTask;
    struct WaterwayIndexTask;
    struct CoupledTask
    {
        QString id;
        QString analysis_id;
        QString state = QStringLiteral("queued");
        QString error;
        QJsonObject request; // released once the worker finishes; on disk in the manifest
        std::atomic<bool> cancelled {false};
    };
    QJsonObject createRainfallScenarioImpl(const QString &id, const QJsonObject &request,
                                           const std::atomic<bool> *cancel_requested,
                                           QString *error) const;
    QByteArray catchmentImpl(const QString &id, int x, int y,
                             const std::atomic<bool> *cancel_requested,
                             QString *error) const;
    // One byte per cell; empty after an error.
    CellVector<std::uint8_t> catchmentMask(const QString &id, int x, int y,
                                           const std::atomic<bool> *cancel_requested,
                                           QString *error) const;
    QJsonObject catchmentOutline(const QString &id, int x, int y,
                                 const std::atomic<bool> *cancel_requested,
                                 QString *error) const;
    void scheduleCatchmentTasks();
    void runCatchmentTask(const QSharedPointer<CatchmentTask> &task);
    QJsonObject catchmentTaskJson(const QSharedPointer<CatchmentTask> &task) const;
    void pruneCatchmentResultsLocked();
    void scheduleRainfallTasks();
    void runRainfallTask(const QSharedPointer<RainfallTask> &task);
    QJsonObject rainfallTaskJson(const QSharedPointer<RainfallTask> &task) const;
    void runCoupledTask(const QSharedPointer<CoupledTask> &task);
    void runInundationTask(const QSharedPointer<InundationTask> &task);
    void runFlowTask(const QSharedPointer<FlowTask> &task);
    void runWaterwayIndexTask(const QSharedPointer<WaterwayIndexTask> &task);
    void runRedistributionTask(const QSharedPointer<RedistributionTask> &task);
    QJsonObject rainfallRedistributionImpl(const QString &id, const QString &scenario_uuid,
                                           int offset, int limit, bool allow_calculation,
                                           const std::atomic<bool> *cancel_requested,
                                           QString *error) const;
    // Runs on the calling worker; throws on failure or cancellation.
    void calculateStaticInundation(const QString &id, const QString &scenario_uuid,
                                   const std::atomic<bool> *cancel_requested) const;
    QString submitJob(const AnalysisRequest &request, const QJsonObject &storm_terrain,
                      const QString &place_id, QString *error);
    // Completed analyses owned by storms whose terrain request equals the given one.
    QStringList stormTerrains(const QJsonObject &storm_terrain) const;
    // The same for storms on the native grid that need a part of a completed
    // analysis which is at most twice as large as theirs; smallest first.
    QStringList enclosingStormTerrains(const AnalysisRequest &request,
                                       std::uint64_t expected_cells) const;
    // Elevations of completed analyses and of the cache.
    std::vector<Internal::StoredElevations> storedElevations() const;
    // Fills in what is stored of the terrain; the rest stays NaN.
    std::uint64_t reuseElevations(const QSharedPointer<Job> &job, ElevationGrid &grid) const;
    // About how much of the terrain is not stored yet, 0 to 1.
    double missingShare(const AnalysisRequest &request) const;
    // Whether the basins can be calculated during the rest of the analysis.
    bool basinsAlongside(std::uint64_t cells) const;
    // Removes a finished storm-owned analysis. It disappears immediately; its
    // files are deleted once the last reader or worker has let go of it, except
    // for the elevations, which move to the cache.
    void discardStormTerrain(const QString &id);
    void retireScenario(const QString &id, const QString &scenario_uuid);
    bool scenarioRetired(const QString &id, const QString &scenario_uuid) const;
    QString scenarioDirectory(const QString &id, const QString &scenario_uuid) const;

    // The storms of one place, instead of those known of it so far.
    void restoreStorms(const QSharedPointer<StoragePlace> &place);
    static QSharedPointer<Storm> readStorm(const QString &path);
    void stopStorms();
    QString stormPath(const Storm &storm) const;
    // Methods ending in Locked require storms_mutex.
    bool saveStormLocked(const Storm &storm) const;
    // Throws if the storm cannot be changed because its place is not there or,
    // unless that does not matter, because it is being moved.
    void requireChangeableLocked(const Storm &storm, bool moving_allowed = false) const;
    QJsonObject stormJsonLocked(const Storm &storm, bool summary = false) const;
    bool resultUsableLocked(const Storm &storm) const;
    bool terrainReferencedLocked(const QString &id) const;
    QSet<QString> referencedScenariosLocked(const QString &id) const;
    void releaseTerrainLocked(const QString &id);
    void releaseScenarioLocked(const QString &id, const QString &scenario_uuid);
    void runStorm(const QSharedPointer<StormRun> &run);
    // Returns whether the terrain had to be calculated for this run.
    bool prepareStormTerrain(const QSharedPointer<StormRun> &run);
    void learnSpeed(const QSharedPointer<StormRun> &run, bool new_terrain);
    std::array<double, 7> expectedSeconds(const Internal::CalculationSize &size, bool terrain_ready,
                                          bool in_chunks) const;
    double freeMemoryBytes() const;
    bool fitsIntoMemory(std::uint64_t cells, double bytes_per_cell) const;
    // Throws "Not enough memory".
    void requireMemory(std::uint64_t cells, double bytes_per_cell) const;
    // For the large arrays of a calculation: files in the folder, or nothing if
    // they fit into the free memory.
    CellStoragePointer arrayStorage(const QString &folder, std::uint64_t cells,
                                    double bytes_per_cell) const;
    std::uint64_t maximumTerrainCells(bool allow_chunks) const;
    QJsonObject stormEstimateJson(const QJsonObject &settings, const QString &reusable_terrain,
                                  const QString &place_id) const;
    // Only terrain in the same place, so that no place needs another one.
    QString reusableTerrainLocked(const QJsonObject &settings, const QString &place_id,
                                  bool moving_allowed = false) const;
    // Throws if it cannot be calculated. Returns whether chunks are needed.
    bool requireCapacity(const QJsonObject &settings, const QString &reusable_terrain,
                         const QString &place_id, bool allow_chunks) const;
    void makeRoomForTerrain(const QJsonObject &settings, const QString &place_id, bool in_chunks) const;
    QJsonObject stormProgress(const StormRun &run, const QJsonObject &terrain) const;
    void setStormStage(const QSharedPointer<StormRun> &run, const QString &stage);
    void finishStorm(const QSharedPointer<StormRun> &run, const QJsonObject &result,
                     const QString &failure);

    // The methods up to moveGroup() are in storage_places.cpp.
    bool loadPlaces(QString *error);
    bool savePlaces() const;
    QSharedPointer<StoragePlace> storagePlace(const QString &place_id) const;
    QList<QSharedPointer<StoragePlace>> allPlaces() const;
    QString placeDirectory(const QString &place_id) const;
    QString placeName(const QString &place_id) const;
    bool placeAvailable(const QString &place_id) const;
    // Looks at the drive as well.
    bool placePresent(const QString &place_id) const;
    // The same; throws "Storage place not available".
    void requirePlace(const QString &place_id) const;
    std::shared_ptr<Internal::ElevationCache> placeCache(const QString &place_id) const;
    std::vector<std::shared_ptr<Internal::ElevationCache>> elevationCaches() const;
    // These require place_changes_mutex.
    void openPlace(const QSharedPointer<StoragePlace> &place);
    void closePlace(const QSharedPointer<StoragePlace> &place, bool files_gone);
    // Copies of the storms of other places in the output directory, to know them
    // while their drive is not connected.
    QString rememberedStormPath(const QString &place_id, const QString &storm_id) const;
    // Deletes what a move left behind, as far as its place is there.
    void settleMoves();
    bool settleMove(const MoveRecord &record);
    QJsonObject storagePlaceJson(const StoragePlace &place, bool active, const QJsonArray &storms,
                                 double bytes) const;
    std::vector<StormGroup> stormGroupsLocked(const QStringList &storm_ids) const;
    void runStorageMove(const QSharedPointer<StorageMove> &move);
    void moveGroup(const QSharedPointer<StorageMove> &move, const StormGroup &group);
    // Whether something that a client asked for writes files of these analyses.
    bool writingFiles(const QStringList &jobs) const;
    bool writingDerivedFiles(const QStringList &jobs) const;
    // Whose folder an analysis is in.
    QString jobPlace(const QString &id) const;
    void setJobPlace(const QString &id, const QString &place_id);
    // Lets new users of an analysis use its new folder. The result tells whether
    // the last user of the old one has finished.
    std::function<bool()> replaceJob(const QString &id);
    // Without deleting anything.
    void forgetCompletedJobs(const QString &place_id);

    QSharedPointer<Job> findJob(const QString &id) const;
    // Completed AND integrity-verified job, or null with an error message.
    QSharedPointer<Job> completedJob(const QString &id, QString *error) const;
    // Decoded hierarchy with UUID index from the bounded cache. A cache miss
    // takes a heavy-query slot while decoding. Throws on failure or when busy.
    std::shared_ptr<const CachedBasinHierarchy> cachedHierarchy(const QSharedPointer<Job> &job) const;
    void rememberScenarioDigests(const QString &id) const;
    void verifyRestoredArtifacts();
    void pruneCoupledTasksLocked();
    QJsonObject jobJson(const QSharedPointer<Job> &job) const;
    void restoreJobs(const QString &directory, const QString &place_id);
    void runJob(const QSharedPointer<Job> &job);
    void scheduleTerrainJobs();
    bool writeManifest(const QSharedPointer<Job> &job,
                       const QString &state_override = {}) const;
    QString jobDirectory(const QString &id) const;

    ServiceConfig config;
    std::unique_ptr<Internal::CalculationSpeed> calculation_speed;
    std::unique_ptr<Internal::CalculationSpeed> chunks_speed;
    mutable QMutex jobs_mutex;
    // Reserve scenario slots before CPU work, including synchronous callers.
    mutable QMutex rainfall_creation_mutex;
    mutable QHash<QString, int> rainfall_creation_reservations;
    // Counts of committed scenario manifests, initialized lazily from disk.
    // Protected by rainfall_creation_mutex alongside in-flight reservations.
    mutable QHash<QString, int> rainfall_committed_scenario_counts;
    mutable QMutex rainfall_tasks_mutex;
    QHash<QString, QSharedPointer<RainfallTask>> rainfall_tasks;
    QQueue<QString> rainfall_task_order; // bounded terminal-status retention
    QQueue<QSharedPointer<RainfallTask>> rainfall_queue;
    int rainfall_worker_slots = 0;
    QThreadPool rainfall_workers;
    // Shared by legacy synchronous calls and asynchronous worker tasks.
    // Prevent multiplying multi-gigabyte graph allocations when HTTP becomes
    // multithreaded. An ordinary sync caller is rejected rather than blocked.
    mutable QSemaphore catchment_calculation_slot {1};
    mutable QMutex catchment_tasks_mutex;
    QHash<QString, QSharedPointer<CatchmentTask>> catchment_tasks;
    QQueue<QString> catchment_task_order;
    QQueue<QSharedPointer<CatchmentTask>> catchment_queue;
    int catchment_worker_slots = 0;
    QThreadPool catchment_workers;
    std::unique_ptr<QTemporaryDir> catchment_spool;
    mutable QMutex redistribution_cache_mutex;
    mutable QMutex redistribution_tasks_mutex;
    QHash<QString, QSharedPointer<RedistributionTask>> redistribution_tasks;
    QHash<QString, QSharedPointer<InundationTask>> inundation_tasks;
    QHash<QString, QSharedPointer<FlowTask>> flow_tasks;
    QThreadPool redistribution_workers;
    mutable QMutex waterway_index_tasks_mutex;
    QHash<QString, QSharedPointer<WaterwayIndexTask>> waterway_index_tasks; // by analysis
    // On its own, so that it does not wait for the calculation of a storm.
    QThreadPool waterway_index_workers;
    mutable QMutex coupled_tasks_mutex;
    QHash<QString, QSharedPointer<CoupledTask>> coupled_tasks;
    QQueue<QString> coupled_task_order; // bounded terminal-status retention
    QThreadPool coupled_workers;
    // Bounds concurrent synchronous whole-grid queries; see ServiceConfig.
    mutable QSemaphore heavy_query_slots {0}; // released to the configured count in initialize()
    mutable QMutex hierarchy_cache_mutex;
    mutable QHash<QString, std::shared_ptr<const CachedBasinHierarchy>> hierarchy_cache;
    // Concurrent misses for the same analysis share a single decode and UUID
    // index build, including propagation of the same failure to all waiters.
    mutable QHash<QString, std::shared_future<std::shared_ptr<const CachedBasinHierarchy>>>
        hierarchy_inflight;
    mutable QQueue<QString> hierarchy_cache_order; // least recently used first
    mutable std::uint64_t hierarchy_cache_size = 0;
    bool initialized = false;
    std::atomic<bool> stopping {false};
    QThreadPool verification_workers;
    QHash<QString, QSharedPointer<Job>> job_map;
    QQueue<QSharedPointer<Job>> terrain_queue; // cancelable before worker dispatch
    int terrain_worker_slots = 0; // active runnable slots, guarded by jobs_mutex
    std::uint64_t active_terrain_cells = 0; // sum for dispatched workers, under jobs_mutex
    // Protected by jobs_mutex. Reserve a slot before touching the filesystem
    // to make admission atomic even with concurrent library API callers.
    int terrain_admission_reservations = 0;
    // Users of each scenario directory, and scenarios removed in this process.
    // Both are keyed by scenarioKey(): job and scenario UUID.
    mutable QMutex scenario_pins_mutex;
    mutable QHash<QString, int> scenario_pins;
    mutable QSet<QString> retired_scenarios;
    // Opening, closing, adding and removing storage places. The first of all
    // mutexes; storms_mutex comes next.
    QMutex place_changes_mutex;
    // Never held while taking another one.
    mutable QMutex places_mutex;
    QList<QSharedPointer<StoragePlace>> places; // the output directory first
    QString active_place;
    std::vector<MoveRecord> move_records;
    struct JobPlace
    {
        QString place_id;
        QString directory;
    };
    // Only for analyses outside the output directory. Entries stay: somebody
    // can still be reading files of an analysis that was removed.
    QHash<QString, JobPlace> job_places;
    // Never held while taking another one either.
    mutable QMutex move_mutex;
    QSharedPointer<StorageMove> storage_move;
    QThreadPool move_workers;
    mutable QMutex job_switch_mutex;
    mutable QWaitCondition job_switch_changed;
    mutable QHash<QString, int> job_writers;
    QSet<QString> switching_jobs;
    // Taken before the mutexes above it, except for place_changes_mutex, and
    // never while holding one.
    mutable QMutex storms_mutex;
    // Those of the running move that have not arrived yet.
    QSet<QString> moving_storms;
    QSet<QString> moving_jobs;
    QHash<QString, QSharedPointer<Storm>> storm_map;
    QSharedPointer<StormRun> active_storm_run;
    QThreadPool storm_workers; // one calculation at a time
    QThreadPool workers;
};

} // namespace Aowis::Hydrology
#endif

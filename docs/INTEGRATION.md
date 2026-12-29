# Hydrology service architecture and integration contracts

Hydrology owns terrain-flow analysis, depression-storage topology, scenario
calculations and derived result persistence. Map owns DEM acquisition and
caching; GUI owns interaction and rendering. Standalone embeds the same C++
service. This division keeps the scientific calculations independent of the
transport used to reach them.

## Deployment models

### Separate services (HTTP)

```text
GUI or client -> Hydrology HTTP :8123 -> Map HTTP :8122 -> Map-owned DEM data
                   | 
                   +-> Hydrology-owned analysis/scenario result archives
```

The client creates a terrain job with geographic bounds and target resolution,
then polls its UUID and retrieves cached results. Hydrology obtains
analysis-grade DEM patches from Map; no proxy through the GUI or rendering-tile
conversion is involved. Jobs may finish after the requesting client disconnects.

### In-process / standalone

```text
Host application
  +-- single Map instance (host-owned DEM policy and cache)
  +-- Hydrology application service (C++/Qt, jobs/results/persistence)
        +-- pure C++ hydrology algorithms
        +-- borrowed Map terrain adapter or injected TerrainReader
```

The host initializes Map and keeps it alive until the Hydrology service stops.
A borrowed Map object is **not** owned or destroyed by Hydrology. Avoid
running Map/Hydrology HTTP daemons inside Standalone. The algorithms and
application-service semantics are shared with the HTTP deployment; only the
terrain adapter and client transport change.

`Aowis::Hydrology::Api` (`api.h`) answers all requests of the HTTP API without
a connection, with the same JSON, rasters, status codes and error texts:

```cpp
AnalysisService service(config); // config.source.local_map = &terrain
service.initialize(&error);
const Api api(service, config);
const ApiResponse answer = api.handle(ApiRequest::Method::Get,
    ApiRequest(QUrl(QStringLiteral("/v1/storms"))));
```

`handle()` runs on the calling thread and can take a while, so a GUI calls it
from worker threads; it is thread-safe. AOWIS-SERVER-Standalone uses it for the
drainage editor and monitor. The HTTP server is an adapter over the same class.

## Library targets

| Target | Responsibilities | Dependencies |
| --- | --- | --- |
| `AOWIS::Hydrology` | Geometry, conditioning/D8, basins, rainfall, redistribution, inundation, hydraulic routing | C++20, GeographicLib; no Qt |
| `AOWIS::HydrologyService` | Job lifecycle, async workers, cancellation, archive and cache reads, terrain-source callbacks | Qt Core and Network, core |
| `AOWIS::HydrologyRaster` (optional) | Read-only GeoTIFF development/test input | GDAL, core |
| `aowis-server-hydrology` | CLI configuration and HTTP route presentation | cpp-httplib, service |

Set `AOWIS_HYDROLOGY_BUILD_SERVER=OFF` and
`AOWIS_HYDROLOGY_BUILD_SERVICE=ON` when embedding the job service. A parent
build can supply an existing `AOWIS::Map` and
`GeographicLib::GeographicLib` target; the local Map adapter does not add
either target twice. Its `SourceConfig::local_map` implementation is enabled
with `AOWIS_HYDROLOGY_USE_LOCAL_MAP=ON`, or the caller can inject
`ServiceConfig::terrain_reader`. This callback executes in analysis worker
threads and must remain reentrant if `max_concurrent_analyses` exceeds one.

With `ServiceConfig::storage_places` the user of the host application can keep storms
in several folders and move them between these; see [storage places](STORAGE_PLACES.md).

The HTTP adapter delegates to `AnalysisService`, rather than implementing a
second hydrology engine. Results and errors should remain consistent across
C++ and HTTP integrations. See the [README](../README.md) for build examples
and the specialist documentation for operation-specific payloads.

## DEM source and coordinate contract

The source interface delivers a georeferenced `ElevationGrid`, including
horizontal CRS, cell-centre sampling, NoData/validity, vertical reference and
dataset identity. Internal core grids support north-up geographic WGS84 and
WGS84 UTM rasters. HTTP job bounds are geographic WGS84; Map supplies native
source pixels at each requested cell centre and the job describes its full
grid geometry. Internal distance/area calculations use GeographicLib rather
than assuming degrees are metres. See [Geometry](GEOMETRY.md).

The Map HTTP contract is:

```text
GET /terrain/v1/analysis/grid?dataset=copernicus-glo30&west=...&south=...&east=...&north=...&columns=256&rows=256
Content-Type: application/vnd.aowis.dem-f32le
Body: row-major, north-to-south IEEE754 little-endian float32 elevations
```

Missing elevations are NaN. Patches must refer to consistent cell centres
on **one** requested raster grid, not independently rounded rendering tiles.
The corresponding Map C++ path is `Aowis::Map::TerrainData::analysisGrid()`.
The source's dataset and vertical datum (EGM2008 for the used Copernicus
GLO-30 terrain) remain explicitly identified. Terrain input is never silently
filled where a source patch is incomplete. The production HTTP executable
uses Map REST; optional GDAL GeoTIFF readers are for testing/development.

### Native DEM job mode

Set `AnalysisRequest::native_aligned = true` in C++ or `"grid_mode":"native"`
in POST /v1/jobs (omit `resolution_m`). The default remains the existing
requested-resolution grid. The native mode requires Map's
`GET /terrain/v1/native/grid` response (`application/vnd.aowis.native-dem-v1`:
a little-endian uint32 JSON length, UTF-8 metadata, then float32 elevations).
The local Map adapter uses the same native geometry through
`TerrainAnalysisGridRequest::native_aligned`. Custom terrain-reader callbacks
only support the requested-grid mode.

Geometry discovery runs asynchronously on the analysis worker. It probes a
small window to obtain the authoritative source lattice and aligns the job
domain to its sample vertices. Because a Map native window is limited to
512 samples per axis, the full grid is fetched using the existing patch
scheduler and its configured concurrency. Every native patch must match
the expected sample centres, dimensions, spacing and vertical datum before
it is placed into the DEM. Patches beyond a transition of the source-grid spacing are
resampled to the lattice of the probe and counted in `resampled_patches`; other
incompatible data fail the job. Patches that fail with 429, 502, 503, 504 or a dropped
connection are tried up to four times.
All original samples bracketing the requested bounds are included. Each
sample is the centre of one solver control volume; no corner averaging
is performed. In particular, shallow pits must survive terrain acquisition.

While `grid_ready` is false the native job's numeric grid fields are not
usable. Once true, the existing job geometry fields describe the exact
native analysis grid in the Hydrology convention: the northwestern outer
cell edge is half a step northwest of the first DEM sample. The original
sample locations coincide with the renderer's original mesh vertices.
New jobs publish `grid_topology: "dem-sample-centres"`; older averaged
`dem-vertex-quads` results remain readable without reinterpretation. Rerun
those jobs. GUI visualization may aggregate corner result values per native
terrain quad; this must not alter the solver's elevations, volumes or flow
links. The requested
envelope is also persisted as `requested_bounds`. While the geometry is
being discovered, and through job completion, the scheduler conservatively
reserves the smaller of the configured maximum cells and active cell budget;
actual dimensions are checked before full-raster allocation. The existing
Map patch metrics exclude the small geometry probe, which is timed separately
as `native_grid_resolution` (also included in overall terrain-fetch time).
No changes are needed to raster window, downstream, rainfall or inundation
result formats.

## Jobs, persistence and concurrency

- The analysis service owns UUID jobs, bounded requests, stage status,
  cancellation, manifests, raster and basin archives, scenario caches and
  checksum-based recovery/read validation.
- Catchment masks have a bounded asynchronous task API (`POST /v1/jobs/{id}/catchment-tasks`,
  `GET/DELETE /v1/jobs/{id}/catchment-tasks/{task-id}`, and `GET .../{task-id}/mask`).
  One full-grid calculation runs at a time; four may be queued/running; the four
  newest terminal tasks remain readable while the service is running. Masks
  are disk-spooled, not kept in the job map, and are deleted on server shutdown.
  Canceled queued tasks release capacity immediately. Full-grid catchment
  D8 graph traversal is serialized across both APIs; a second synchronous
  catchment request receives HTTP 429 rather than allocating another graph. The legacy synchronous
  `GET /catchment` remains compatible for existing clients; asynchronous
  requests are recommended for large grids. Catchment status and masks are not
  persisted across restarts. With `"outline": true` the task yields a drawable
  outline instead of a mask, see [drainage networks](DRAINAGE_NETWORKS.md).
- Rainfall scenario creation also has an opt-in async task API with at most
  two calculation workers and eight queued/running tasks; legacy synchronous
  scenario creation remains supported. Scenario-count admission is atomic for
  concurrent library callers. Task status is transient, persisted scenario
  archives are not.
- Persisted rasters are read through memory maps. Channel, window and polygon
  network queries use the reader-based core overloads (`extractChannelNetwork`,
  `extractWindowChannelNetwork`, `downstreamNetworkFromPolygon`,
  `basinStorageAtLevel` taking readers), whose memory is proportional to the
  selected cells; the `AnalysisResult` overloads wrap them with identical
  results. Full-grid scans still share `ServiceConfig::max_concurrent_heavy_queries`
  slots (1–16, default 2): channel networks, affected networks, uncached
  hierarchy loads and rainfall scenario creation. A
  synchronous caller fails fast with `Heavy query capacity busy; retry later`
  (HTTP 429); asynchronous rainfall tasks wait cancellably. Decoded
  hierarchies plus their UUID index are cached up to
  `ServiceConfig::hierarchy_cache_basins` basins (least recently used first).
- `initialize()` checks restored analyses structurally and hashes their
  artifacts in a background worker. Until that finishes such a job reports
  `artifact_verification: "pending"` and data methods return
  `Analysis integrity verification in progress; retry later`. Embedders that
  prefer the former blocking startup call `waitForArtifactVerification()`
  right after `initialize()`. Catchment spools are named after the owning PID;
  `initialize()` removes spools of processes that no longer exist.
- Active terrain-worker cells are bounded independently by
  `max_active_terrain_cells` (0 inherits `max_cells`, or an explicit value from 4).
  The service checks individual job feasibility before creating a job folder
  and schedules admitted requests in FIFO order without exceeding the
  aggregate running-cell budget. This limit is not a peak-RSS guarantee:
  separate rainfall/catchment/redistribution/coupled worker pools may overlap.
- Terrain workers (`max_concurrent_analyses`, 1–4) are separate from admission
  (`max_outstanding_analyses`, 1–64, >= worker count). Admission counts queued
  plus running terrain jobs and in-progress submission reservations. The
  service reserves space before creating output paths, and concurrent API
  callers cannot overfill the queue. The returned error begins with
  `Terrain analysis capacity reached`; HTTP responds with JSON and 429.
- A service-managed pending queue holds jobs not yet given a worker. Canceling
  a queued job marks it `canceled`, persists its manifest, frees admission
  immediately and prevents terrain acquisition. Canceling running jobs signals
  cooperative cancellation. Completed/failed/canceled results do not occupy
  admission slots, and saved artifacts are retained by default; DELETE of a
  job UUID requests cancellation, not artifact deletion. An opt-in,
  dry-run-first offline retention tool (`tools/prune_hydrology_analyses.py`)
  can delete terminal analysis folders older than a chosen threshold only
  after the server has been stopped. This also removes dependent scenario
  artifacts; no automatic retention deletion occurs. The exception are analyses
  of [saved storms](SAVED_STORMS.md), which are deleted with their last storm.
  Their files stay until running reads and tasks have released them.
- `AnalysisService::terrainJobCapacity()` and the `terrain_jobs` object in
  `/status` expose `queued`, `running`, `outstanding`, `limit`, `active_cells`
  and `active_cell_limit` for operations
  and benchmarks. Analysis admission is separate from asynchronous
  redistribution, inundation and coupled-simulation task scheduling.
- Map retrieval uses 1–4 parallel patch calls per active analysis
  (`max_concurrent_requests`), over HTTP and in-process. In-process they are
  threads; Map's downloads run one at a time. There is no service-wide
  Map request semaphore in the current implementation.
- Some results are explicitly unavailable even after their task completes:
  unresolved partial basin merges can prohibit an inundation depth raster.
  Client applications must propagate that status, not display a zero raster.
- Saved rainfall scenarios specify total event volumes; time-dependent
  simulations require independent time profiles, reservoir storage curves,
  calibrated hydraulic controls and explicit interpretation of direct
  domain-boundary runoff.

## Integration verification

Check identical source-raster patches, cell-centre alignment, basin UUID and
count identity, numerical conservation, bounded raster formats and query
responses across library and HTTP calls. Ensure interrupted work is
recoverable or visibly failed, corrupt caches are not accepted, and Map's
source policy is not bypassed. Large-region and concurrent-client testing
must account for **both** Hydrology worker memory and Map process/cache
memory. The [benchmark guide](BENCHMARKING.md) describes the repeatable
validation tools and [findings](BENCHMARK_FINDINGS.md) record observed limits.

AOWIS-SERVER-Standalone links these libraries into the GUI; its
`aowis-standalone-embedded-hydrology` test calculates a storm that way with the
real Map library.

### HTTP transport and worker ownership

The standalone executable uses the pinned cpp-httplib HTTP/1.1 adapter (not
Qt HttpServer). The `AOWIS::HydrologyService` target remains an independent
Qt Core/Network C++ library for embedded AOWIS. No local HTTP listener is
required when linking the library into Standalone or GUI.

The HTTP listener runs on its own thread, accepts connections into a bounded
cpp-httplib worker queue and invokes `AnalysisService` methods concurrently.
Asynchronous terrain, rainfall, catchment and simulation calculations use
service-owned scheduling rather than occupying request workers. Legacy
synchronous catchment/rainfall endpoints are retained for API compatibility,
so callers should prefer the corresponding task endpoints for expensive work.
Outbound Map REST requests continue to use Qt Network inside Hydrology's
terrain workers. Callers using borrowed in-process Map instances remain
responsible for that instance's thread-safety and lifetime.

The server enforces an overall 256 KiB inbound body limit; endpoint-specific
smaller limits remain in effect. Large binary results use a streaming HTTP
content provider; their *generation* can still require bounded raster buffers,
which is addressed separately by the resource/large-raster improvements.

### Large catchment results and concurrent hierarchy queries

Completed asynchronous catchment masks are kept in the service's transient
spool. The HTTP `GET /v1/jobs/{id}/catchment-tasks/{task-id}/mask` route
opens the result under the task-eviction lock and streams its bytes in chunks
of at most 64 KiB. It does not materialize a full mask in an HTTP-worker
`QByteArray`. The existing `AnalysisService::catchmentTaskMask` method still
returns an in-memory `QByteArray` for embedded callers; integrations that
need bounded-memory reads can use `catchmentTaskMaskFile` instead. A running
HTTP download retains its open file descriptor if terminal-task metadata is
evicted (standard Unix unlink semantics).

Concurrent basin-detail/list requests for the same uncached analysis share
a single hierarchy decode and UUID-index build. Other analysis IDs remain
subject to the configured heavy-query admission limit; the hierarchy cache
retains its existing basin-count-based capacity and eviction policy.

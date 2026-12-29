# Saved storms

A storm is a named set of rainfall settings (area, rain, runoff fraction, grid)
together with its latest calculated result. The Hydrology server stores both, so
a result can be looked at again without a new simulation, also after a restart.
Clients create, edit and calculate storms here and read the results through the
existing terrain-job and scenario endpoints.

The server runs the whole calculation (terrain analysis, rainfall, runoff
redistribution, standing water). It goes on when the client that started it
closes. The model and its limits are those of
[rainfall scenarios](RAINFALL_SCENARIOS.md) and
[static inundation](STATIC_INUNDATION.md).

Storms are not versioned: there is one set of settings and one result.

## Endpoints

| Request | Success | Purpose |
| --- | --- | --- |
| `GET /v1/storms` | 200 | List all storms, sorted by name |
| `GET /v1/storms?project_id=...` | 200 | Only the storms of one project (URL-encoded) |
| `POST /v1/storms` | 201 | Create a storm |
| `GET /v1/storms/{id}` | 200 | One storm; poll this during a calculation |
| `PATCH /v1/storms/{id}` | 200 | Change the given fields, e.g. rename |
| `DELETE /v1/storms/{id}` | 200 | Delete the storm and its files: `{"id": "...", "deleted": true}` |
| `POST /v1/storms/{id}/duplicate` | 201 | Copy the storm; optional body with changed fields |
| `GET /v1/storms/{id}/estimate` | 200 | Time, memory and disk space for calculating the current settings |
| `POST /v1/storms/{id}/calculation` | 202 | Calculate the current settings; body `{"allow_chunks": true}` allows [chunks](#storms-larger-than-the-memory) |
| `DELETE /v1/storms/{id}/calculation` | 200 | Cancel the calculation |

All of them except the list, the estimate and DELETE of a storm answer with the storm object
below. Errors are `{"error": "..."}` with 400 (rejected input), 404 (unknown
storm), 409 (nothing to cancel, the storm is too large or needs chunks) or 500 (cannot
write). `GET /status` reports `"saved_storms": true`, `"storm_estimates": true` and
`"storm_chunks": true`; older servers lack these fields.

## Fields a client sets

```json
{
  "name": "Starkregen 2026",
  "project_id": "any text up to 128 characters",
  "geometry": {
    "type": "Polygon",
    "coordinates": [[[8.01,50.01],[8.02,50.01],[8.02,50.02],[8.01,50.02],[8.01,50.01]]]
  },
  "depth_mm": 20,
  "duration_seconds": 3600,
  "effective_runoff_fraction": 1.0,
  "grid_mode": "native"
}
```

| Field | On creation | Meaning |
| --- | --- | --- |
| `name` | required | 1 to 128 characters without control characters; need not be unique |
| `project_id` | default `""` | Project the storm belongs to. The server only stores and filters it |
| `geometry` | default `null` | WGS84 GeoJSON Polygon or MultiPolygon. `null` means no area yet |
| `depth_mm` | required | Total rain depth, 0 to 100000. For an intensity: mm/h × duration / 3600 |
| `duration_seconds` | required | Above 0, up to 31557600 |
| `effective_runoff_fraction` | required | 0 to 1 |
| `grid_mode` | default `"native"` | `"native"` or `"requested"`, as for terrain jobs |
| `resolution_m` | default 30 | 30 to 5000; only with `"requested"` |
| `grid_coarsening` | default 1 | 1 to 64; only with `"native"`. Calculates on the means of n × n native cells: 3 is about 90 m. Omitted from storms where it is 1 |

PATCH and duplicate accept any subset. Unknown or read-only fields are rejected.

The terrain around the area is chosen by the server: 10 % of the area's span on
each side, at least 60 m. This is no watershed; water can leave the domain.

## The storm object

The server adds these fields:

```json
{
  "id": "2f0c…",
  "created_at": "2026-12-28T00:30:00.000Z",
  "updated_at": "2026-12-28T00:31:00.000Z",
  "bounds": {"west": 8.01, "south": 50.01, "east": 8.02, "north": 50.02},
  "state": "outdated",
  "error": "",
  "calculation": null,
  "result": {
    "job_id": "91ab…",
    "scenario_id": "c77e…",
    "calculated_at": "2026-12-28T00:30:40.000Z",
    "outdated": true,
    "artifact_verification": "verified",
    "inundation_status": "available",
    "depth_available": true,
    "allocation_assumed": false,
    "reconstructed_volume_m3": 1234.5,
    "inundated_area_m2": 9000.0,
    "gross_rainfall_volume_m3": 15800.0,
    "effective_runoff_volume_m3": 15800.0,
    "touches_domain_boundary": false,
    "settings": {"geometry": {}, "depth_mm": 20, "duration_seconds": 3600,
                 "effective_runoff_fraction": 1.0, "grid_mode": "native"}
  }
}
```

`bounds` is the box around the rainfall area, or `null` without an area.
`result.settings` holds the settings the result was calculated with, for example
to outline the simulated area. List entries omit `geometry` and
`result.settings`; everything else is the same.

| `state` | Meaning |
| --- | --- |
| `not_calculated` | There is no result |
| `calculating` | Queued or running; see `calculation` |
| `ready` | `result` belongs to the current settings |
| `outdated` | `result` belongs to earlier settings |
| `failed` | The last calculation failed; `error` says why |
| `unavailable` | Its [storage place](STORAGE_PLACES.md) is away; not with the HTTP server |

**`result` is independent of `state`.** It is present whenever there is something
to show: a previous result stays viewable during a recalculation and after a
failure. Check `result.outdated` to see whether it fits the current settings.

During a calculation, `calculation` is

```json
{"stage": "terrain", "detail": "analyzing", "progress": 0.35,
 "elapsed_seconds": 21.0, "remaining_seconds": 39.5}
```

with the stages `queued`, `terrain`, `rainfall`, `redistribution` and
`inundation`. `detail` is the state of the terrain job (`queued`,
`fetching-terrain`, `analyzing`, `analyzing-basins`, `saving`) and empty in the
other stages. `progress` goes from 0 to 1 over the whole calculation. The two times
are missing while the storm is queued.

## Calculating

- Calculating a storm that is `ready`, or being calculated with the same
  settings, does nothing and answers with the storm (200 or 202).
- Storms can be edited during a calculation, which uses the settings it was
  started with. Its result is then `outdated`. Calculating again replaces the
  running calculation.
- Canceling answers at once and stops the work behind it within a fraction of a second: the storm returns to the state it had before.
  A canceled first attempt is `not_calculated` again.
- One storm is calculated at a time; others wait in the `queued` stage.
- If the server stops during a calculation, the storm is `failed` afterwards.
  Calculations are not restarted automatically.

## Large areas

There is no fixed limit on the area. What fits depends on the free memory and disk
space of the server. `GET /v1/storms/{id}/estimate` tells before a calculation:

```json
{
  "columns": 12962, "rows": 12961, "cells": 168000482, "cell_size_m": 30.9,
  "seconds": 154.0, "terrain_seconds": 122.8, "measured": true, "terrain_ready": false,
  "known_terrain_share": 0.4,
  "memory_bytes": 4435121396, "memory_available_bytes": 16353546240,
  "disk_bytes": 9408026992, "disk_available_bytes": 61000000000,
  "maximum_cells": 628000000, "feasible": true, "obstacle": "",
  "suggested_grid_coarsening": null, "chunks": null
}
```

- `seconds` comes from built-in speeds until the server has finished its first
  calculation (`measured: false`), afterwards from its own speed, which it keeps in
  `<output_directory>/calculation-speed.json`. Downloading terrain that Map does not
  have yet can take longer than expected.
- `terrain_ready` means that the terrain analysis exists already and only the rain is
  calculated.
- `known_terrain_share` is about how much of the elevations is stored already, 0 to 1.
  `seconds` counts only the rest as downloads.
- `disk_available_bytes` includes the space the elevation cache can give up.
- `memory_available_bytes` and `disk_available_bytes` are `null` where the operating
  system does not tell.
- When `feasible` is false, `obstacle` is `cells` (`max_cells` in the configuration),
  `memory` or `disk`, and `suggested_grid_coarsening` is the smallest value that fits,
  or `null`. Starting the calculation then answers 409, before any terrain is fetched,
  unless `chunks` offers another way.
- 400 means that the storm has no area.

A calculation needs at least 26 bytes of memory and 58 bytes of disk space per cell. At
30 m, 16 GB of free memory are enough for some 500 million cells or 300,000 km² in
Central Europe; a coarsening of 3 takes a ninth of the cells. Coarser cells average
the terrain, so narrow valleys, dams and streets disappear.

### Storms larger than the memory

A storm that needs more memory than is free can be calculated in chunks: the arrays are
kept in temporary files, and only the part that is being worked on is in memory. Every
array still covers the whole terrain, so water from a distant mountain reaches a distant
basin as usual, and the results are the same as in one go. Only the numbering of the
basins differs. It takes longer and needs more disk space, so somebody has to agree first:

1. The estimate says `"feasible": false, "obstacle": "memory"`, and `chunks` tells what the
   other way costs:

   ```json
   "chunks": {"seconds": 1540.0, "terrain_seconds": 1100.0, "measured": false,
              "disk_bytes": 42000000000, "feasible": true}
   ```

   `feasible` is false when the disk has not enough space either. `chunks` is `null` when
   the storm fits into the memory or exceeds `max_cells`.
2. `POST /v1/storms/{id}/calculation` with `{"allow_chunks": true}` starts it. Without that,
   it answers 409 with an error that begins with `Storm needs chunks`. If the memory is only
   found to be too small when a queued calculation begins, the storm fails with the same
   text. With `allow_chunks`, a storm that does fit is still calculated in one go.
3. `calculation.in_chunks` says which way was taken.

What to expect:

- About 84 bytes of disk space per cell while it runs, 58 afterwards. Nothing has to be
  cleaned up after a crash on Linux and macOS, the files have no name there.
- The time depends on the disk and on how much memory there is for each cell; `seconds` is
  a rough guess until the server has finished a first calculation in chunks. It keeps those
  speeds in `<output_directory>/calculation-speed-chunks.json`. A hard disk instead of an
  SSD can be many times slower.
- `max_cells` still applies when it is set, `max_active_terrain_cells` does not.
- At most 4,294,967,294 basins in one terrain. Cells are not limited in practice.
- Rivers, catchments, volume and speed of such a storm also use temporary files when the
  memory is short, without asking. Terrain analyses started with `POST /v1/jobs` and
  coupled simulations always need the memory.

The native terrain has fewer columns per degree towards the poles, with steps at
50°, 60°, 70° and 80°. An area that crosses one is brought to one spacing, so that it
can be calculated in one piece. Tiles that the terrain model leaves out because they
are open sea are taken as height 0 where the coast around them is at sea level;
`sea_cells` in the terrain job counts them.

## Showing a result

Use `job_id` and `scenario_id` with the read endpoints of
[terrain jobs](INTEGRATION.md) and scenarios, for example:

```text
GET /v1/jobs/{job_id}                                             grid geometry
GET /v1/jobs/{job_id}/raster/upstream-area?...                    contributing area
GET /v1/jobs/{job_id}/rainfall-scenarios/{scenario_id}/runoff?...
GET /v1/jobs/{job_id}/rainfall-scenarios/{scenario_id}/inundation/status
GET /v1/jobs/{job_id}/rainfall-scenarios/{scenario_id}/inundation/depth?...
```

- `&stride=n` (1 to 64) reads a raster window in blocks of n × n cells, for overviews
  of large results. The answer has `ceil(width / n)` columns and `ceil(height / n)`
  rows. Upstream area, runoff and water depth are the maximum of the block; the other
  rasters have the value of its middle cell. Downstream links stay cell numbers of the
  full grid.
- What drains to a cell: `POST /v1/jobs/{job_id}/catchment-tasks` with
  `"outline": true`, see [drainage networks](DRAINAGE_NETWORKS.md).
- `depth_available: false` is a valid outcome of the model (unresolved partial
  merge). It must not be shown as zero depth.
- After a restart the server first verifies saved terrain. Until
  `artifact_verification` is no longer `pending`, data requests answer 503.
- If another client recalculates or deletes the storm while its rasters are being
  downloaded, the remaining requests answer 404 or 409. Read the storm again and
  start over with its new result.

## Reusing terrain

What a changed storm needs again depends on the change:

| Change | Elevations | Terrain analysis | Rain |
| --- | --- | --- | --- |
| Rain, runoff, duplicating, same bounding box | – | – | calculated |
| Smaller or moved, inside a terrain at most twice as large | – | – | calculated |
| Larger or moved beyond it | only the new part is fetched | calculated | calculated |
| Other `grid_coarsening` | fetched | calculated | calculated |

- **Results are the same as without reuse.** Contributing area, basins and ponds in the
  old part change when water from the new part reaches it, so they are always calculated
  for the whole new terrain, on all processor cores.
- In a larger terrain than its own a storm's water is followed farther. Close to the
  edge of the smaller terrain the result can therefore differ from a storm that never
  had the larger one.
- Elevations come from every completed analysis on the native grid, also of other storms
  and from before this feature, and from `elevation-cache`. Each file is compared
  with its SHA-256 once before it is used. The spacing of the samples has to be the same:
  an area that is extended across 50°, 60°, 70° or 80° towards the equator is fetched anew.
- Coarser cells begin at multiples of their size, so that larger areas have the same
  cells. Those of storms calculated before this feature can lie differently; their next
  enlargement fetches everything once.
- With `"grid_mode": "requested"` the cells depend on the area; nothing but the same
  terrain is reused.
- The cache takes the elevations of removed and canceled analyses unless another analysis
  has them. It is limited by `elevation_cache_gb` in the configuration (default 10 GB, 0
  for none), drops what was used longest ago, and makes room when a calculation needs
  the disk space. The folder can be deleted while the server is stopped, for example
  after the terrain data of Map was replaced.

## Files and cleanup

```text
<output_directory>/storms/<storm-id>.json      settings, state and result reference
<output_directory>/<job-id>/                   terrain and rainfall-scenarios/
<output_directory>/elevation-cache/            elevations of removed analyses
```

An analysis takes up to 64 storm results; further storms get another one.

Files are removed as soon as no storm needs them: the old result when a new one is
saved, everything when the last storm using it is deleted. Only the elevations move to
the cache. A read or calculation
that is still using them finishes first. A finished terrain is kept when a later
stage fails, so that the next attempt can use it. Leftovers of a killed server are
removed on the next start, unless a storm file cannot be read.

A storm's analysis has `storm_terrain` in its job JSON. It appears in `/v1/jobs`
but accepts no rainfall scenarios of other clients (400), and coupled simulations
stored in it are deleted with it. Analyses **without** `storm_terrain` are never
reused, changed or removed by storms. `tools/prune_hydrology_analyses.py` in turn
skips analyses of storms.

Two servers must not share one output directory.

An application that contains Hydrology can keep storms in further folders; see
[storage places](STORAGE_PLACES.md).

## C++ interface

`AnalysisService` offers the same operations without HTTP, for Standalone:
`createStorm`, `storms`, `storm`, `updateStorm`, `duplicateStorm`, `deleteStorm`,
`stormEstimate`, `calculateStorm` and `cancelStormCalculation`. They take and return the JSON
described here. `Api::handle()` answers the requests above without HTTP, see
[Integration](INTEGRATION.md). A service with a custom `terrain_reader` supports only
`"grid_mode": "requested"`.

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
| `POST /v1/storms/{id}/calculation` | 202 | Calculate the current settings |
| `DELETE /v1/storms/{id}/calculation` | 200 | Cancel the calculation |

All of them except the list and DELETE of a storm answer with the storm object
below. Errors are `{"error": "..."}` with 400 (rejected input), 404 (unknown
storm), 409 (nothing to cancel) or 500 (cannot write). `GET /status` reports
`"saved_storms": true`; older servers lack the field.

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

**`result` is independent of `state`.** It is present whenever there is something
to show: a previous result stays viewable during a recalculation and after a
failure. Check `result.outdated` to see whether it fits the current settings.

During a calculation, `calculation` is `{"stage": "...", "detail": "..."}` with
the stages `queued`, `terrain`, `rainfall`, `redistribution` and `inundation`.
`detail` is the state of the terrain job (`queued`, `fetching-terrain`,
`analyzing`, `analyzing-basins`, `saving`) and empty in the other stages. There
is no percentage.

## Calculating

- Calculating a storm that is `ready`, or being calculated with the same
  settings, does nothing and answers with the storm (200 or 202).
- Storms can be edited during a calculation, which uses the settings it was
  started with. Its result is then `outdated`. Calculating again replaces the
  running calculation.
- Canceling takes effect at once: the storm returns to the state it had before.
  A canceled first attempt is `not_calculated` again.
- One storm is calculated at a time; others wait in the `queued` stage.
- If the server stops during a calculation, the storm is `failed` afterwards.
  Calculations are not restarted automatically.

- The box around the rainfall area may hold at most 500,000 grid cells, about
  450 km² at 30 m. This is only known once the terrain is there: a larger storm
  fails with "Too many DEM cells within rainfall polygon bounding box".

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

- `depth_available: false` is a valid outcome of the model (unresolved partial
  merge). It must not be shown as zero depth.
- After a restart the server first verifies saved terrain. Until
  `artifact_verification` is no longer `pending`, data requests answer 503.
- If another client recalculates or deletes the storm while its rasters are being
  downloaded, the remaining requests answer 404 or 409. Read the storm again and
  start over with its new result.

## Files and cleanup

```text
<output_directory>/storms/<storm-id>.json      settings, state and result reference
<output_directory>/<job-id>/                   terrain and rainfall-scenarios/
```

Storms whose area leads to the same terrain request share one terrain analysis:
changing the rain or duplicating a storm needs no new terrain. A shape with a
different bounding box does. An analysis takes up to 64 storm results; further
storms get another one.

Files are removed as soon as no storm needs them: the old result when a new one is
saved, everything when the last storm using it is deleted. A read or calculation
that is still using them finishes first. A finished terrain is kept when a later
stage fails, so that the next attempt can use it. Leftovers of a killed server are
removed on the next start, unless a storm file cannot be read.

A storm's analysis has `storm_terrain` in its job JSON. It appears in `/v1/jobs`
but accepts no rainfall scenarios of other clients (400), and coupled simulations
stored in it are deleted with it. Analyses **without** `storm_terrain` are never
reused, changed or removed by storms. `tools/prune_hydrology_analyses.py` in turn
skips analyses of storms.

Two servers must not share one output directory.

## C++ interface

`AnalysisService` offers the same operations without HTTP, for Standalone:
`createStorm`, `storms`, `storm`, `updateStorm`, `duplicateStorm`, `deleteStorm`,
`calculateStorm` and `cancelStormCalculation`. They take and return the JSON
described here. A service with a custom `terrain_reader` supports only
`"grid_mode": "requested"`.

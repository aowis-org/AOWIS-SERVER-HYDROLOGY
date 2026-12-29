# Storm flow: water volume, estimated speed and waterways

Three results that show how water moves over the terrain. They differ a lot in how far they
can be trusted, and clients should say so wherever they show a value.

| Result | Reliability | Why |
| --- | --- | --- |
| Waterways and their direction | **From terrain data** | Follows the calculated drainage directions; as good as the elevation model |
| Water volume | **Simplified model** | Adds up runoff along those directions; nothing is held back or lost on the way |
| Flow speed | **Rough estimate** | Width, depth and roughness of the stream are assumed; easily off by a factor of two |

## Water volume

`volume` is the runoff of the whole storm that passes a cell, its own included, in m³. It
uses the same drainage directions as the contributing area, so with even rain it is that
area times the runoff depth.

- It is an upper value: ponds are taken to be full, and nothing seeps away, evaporates or
  leaves through a sewer. The [inundation](STATIC_INUNDATION.md) instead asks where water
  stays, so the two do not add up.
- It has no time in it. It is a total, not a flow in m³/s and not a peak.
- Water from outside the calculated terrain is missing.

## Flow speed

`speed` is the estimated mean speed of the water in a stream at the peak, in m/s:

1. **Discharge** Q = volume / time. The time is the duration of the storm, or the time the
   water needs from the farthest point if that is longer. Water on its way to a stream moves
   at 4.918 · √slope m/s (NRCS, unpaved), in a stream at the speed below.
2. **Slope** is measured over the reach in which the stream drops 5 m, at most 20 km, on the
   filled terrain. Shorter reaches say more about errors of the elevation model than about
   the stream.
3. **Width** w = 4.75 · √Q m (Lacey's regime width), because the terrain model does not show
   the bed.
4. **Speed** from Manning's formula for a wide bed with roughness n = 0.035, and at most
   critical flow, which steep natural streams hardly exceed.

It is 0 where less than 0.1 km² (or 10 cells) drains together, where no water arrives, and
where there is no measurable slope, for example in a lake or a filled hollow. There 0 means
"no estimate", not "standing water".

**How wrong can it be?** With the discharge uncertain by a factor of 2.5, slope by 1.6,
width by 1.8 (one standard deviation each) and roughness between 0.02 and 0.07, 90 % of
simulated cases lay between 0.5 and 1.85 times the estimate. These spreads are judgements,
not measurements, and nothing was compared with a gauge. So read it as "off by a factor of
two is normal", and more where a bed is lined, dammed, piped or overgrown. It is good for
comparing places within one storm, and not for design or safety decisions.

## API

All paths start with `/v1/jobs/{job_id}`. `/status` has `"storm_flow": true` and
`"waterways": true` on servers with these features.

```http
POST   /rainfall-scenarios/{scenario_id}/flow      starts it: 202, or 200 when it is there
GET    /rainfall-scenarios/{scenario_id}/flow      "state": not_started, queued, running,
                                                   completed, failed (with "error"), canceled
DELETE /rainfall-scenarios/{scenario_id}/flow      gives up: 202, or 409 without a task
GET    /rainfall-scenarios/{scenario_id}/flow/volume?x=0&y=0&width=256&height=256&stride=1
GET    /rainfall-scenarios/{scenario_id}/flow/speed?x=0&y=0&width=256&height=256&stride=1
```

- Volume and speed are calculated once, on request, and kept with the scenario, so results
  calculated before this feature can be used too. It takes 8 bytes of disk space and, while
  it runs, 19 bytes of memory per cell, or of disk space when the memory is short. A finished state also has `maximum_volume_m3`,
  `maximum_speed_m_s` and `stream_area_m2`.
- The rasters are little-endian `float32` rows from north to south
  (`application/vnd.aowis.raster-f32le`), at most 512 × 512 values. With `stride` above 1
  each value is the largest of its block. They answer 409 until the state is `completed`.

```http
GET /waterways?west=8.0&south=50.0&east=8.4&north=50.3&min_upstream_area_km2=2&tolerance_m=20
```

Streams that pass through the window and drain at least the given area, for drawing them at
one scale. They need no storm.

```json
{"min_upstream_area_km2": 2, "lines": [[[8.01, 50.21, 2.113], [8.02, 50.2, 2.871]]]}
```

- Each point is longitude, latitude and contributing area in km². Lines run downstream and
  start with the largest. Where two streams meet, the larger one carries on and the other
  ends there.
- Lines are smoothed and simplified by about `tolerance_m`, so they are for drawing. Use
  `/network` for the exact cells.
- If a window holds too many streams, the smallest are left out.
  `min_upstream_area_km2` in the answer is the limit actually used.
- In filled hollows and lakes the line shows how the water would cross them when full.

### Waterway index

A terrain never changes after its analysis, so its stream cells are collected once and
stored beside it, sorted by contributing area. `/waterways` then reads only streams of the
size that is asked for, instead of all land in the window. The answers are identical.

```http
POST /waterways/index      builds it: 202, or 200 when it is there
GET  /waterways/index      "state": not_started, queued, running, completed, failed
                           (with "error"); "progress" 0 to 1; "size_bytes" when completed
```

- Every new analysis gets its index at the end. For analyses from before this feature a
  client asks for it once and can show `progress`. `/status` has `"waterway_index": true`
  on servers that can do this.
- Without an index, or with a damaged one, `/waterways` reads the terrain itself. It does
  the same for streams that drain less than 400 cells: clients ask for those only close up,
  where the window has few cells, and leaving them out keeps the index small.
- It takes 16 bytes per stream cell. On two synthetic terrains with 37 and 141 million
  cells that was 39 MB and 232 MB, 2 to 3 % of what the storm takes in total. It is
  deleted with the terrain.
- Files: `waterways-v1.bin` and, written last, `waterways-v1.json` with its SHA-256.

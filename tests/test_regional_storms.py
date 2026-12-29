#!/usr/bin/env python3
"""Large-area behaviour of saved storms against a Map that acts like GLO-30.

The fixture has one arc second between rows, a longitude spacing that widens at
50 degrees north, no data at sea, and a request that fails once.
"""
import http.client
import http.server
import json
import math
import struct
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_http_contract as contract  # noqa: E402

SECOND = 1.0 / 3600.0
COAST = 8.0


def longitude_step(row):
    """Row 0 is the equator; rows count northwards in arc seconds."""
    return 1.0 if row < 50 * 3600 else 1.5


def height(longitude_s, row):
    """Elevation at a longitude in arc seconds; missing west of the coast."""
    if longitude_s < COAST * 3600 - 0.01:
        return math.nan
    inland = longitude_s - COAST * 3600
    if inland < 3:
        return 0.0
    return 0.2 * inland + 8 * math.sin(inland / 7) * math.cos(row / 5) + 9


class GloFixture(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        uri = urlsplit(self.path)
        query = {key: value[0] for key, value in parse_qs(uri.query).items()}
        west, south, east, north = (float(query[key]) * 3600
                                    for key in ("west", "south", "east", "north"))
        server = self.server
        with server.lock:
            server.requests.append(uri.path)
            fail = server.fail_once and len(server.requests) == 3
        if fail:
            self.reply(503, "text/plain", b"busy")
            return
        if not server.release.wait(timeout=20):
            self.reply(500, "text/plain", b"held too long")
            return
        if uri.path == "/terrain/v1/native/grid":
            y0, y1 = math.floor(north), math.ceil(south)
            if longitude_step(y0) != longitude_step(y1):
                self.reply(422, "text/plain", b"mixed native spacing")
                return
            step = longitude_step(y0)
            # Take the samples whose cells the window touches.
            x0 = math.floor(west / step + 0.5 + 1e-6)
            columns = math.ceil(east / step + 0.5 - 1e-6) - x0
            y0 = math.ceil(north - 0.5 - 1e-6)
            rows = y0 - math.floor(south + 0.5 + 1e-6) + 1
            values = [height((x0 + x) * step, y0 - y) for y in range(rows) for x in range(columns)]
            metadata = json.dumps({
                "dataset": "copernicus-glo30", "horizontal_crs": "EPSG:4326",
                "vertical_datum": "egm2008", "nodata": "NaN",
                "first_longitude_deg": x0 * step * SECOND, "first_latitude_deg": y0 * SECOND,
                "columns": columns, "rows": rows,
                "step_lon_deg": step * SECOND, "step_lat_deg": SECOND}).encode()
            body = struct.pack("<I", len(metadata)) + metadata
            mime = "application/vnd.aowis.native-dem-v1"
        else:
            columns, rows = int(query["columns"]), int(query["rows"])
            dx, dy = (east - west) / columns, (north - south) / rows
            values = []
            for y in range(rows):
                row = round(north - (y + 0.5) * dy)
                step = longitude_step(row)
                values += [height(round((west + (x + 0.5) * dx) / step) * step, row)
                           for x in range(columns)]
            body = b""
            mime = "application/vnd.aowis.dem-f32le"
        self.reply(200, mime, body + struct.pack(f"<{len(values)}f", *values))

    def reply(self, status, mime, body):
        try:
            self.send_response(status)
            self.send_header("Content-Type", mime)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass  # an aborted calculation does not wait for its requests

    def log_message(self, *_args):
        pass


class RegionalStormTests(unittest.TestCase):
    stop_map = contract.HttpContractTests.stop_map
    start_server = contract.HttpContractTests.start_server
    stop_server = contract.HttpContractTests.stop_server
    call = contract.HttpContractTests.call

    def setUp(self):
        self.executable = EXECUTABLE
        self.temporary = tempfile.TemporaryDirectory(prefix="aowis-hydrology-regional-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.map_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), GloFixture)
        self.map_server.lock = threading.Lock()
        self.map_server.requests = []
        self.map_server.fail_once = False
        self.map_server.release = threading.Event()
        self.map_server.release.set()
        self.map_thread = threading.Thread(target=self.map_server.serve_forever, daemon=True)
        self.map_thread.start()
        self.addCleanup(self.stop_map)
        self.port = contract.free_local_port()
        self.url = f"http://127.0.0.1:{self.port}"
        self.config = self.root / "server.ini"
        self.write_config("")
        self.process = None
        self.log = None
        self.addCleanup(self.stop_server)
        self.start_server()

    def write_config(self, server_lines, output="analyses"):
        self.config.write_text(
            f"[server]\nlisten_address=127.0.0.1\nport={self.port}\noutput_directory={output}\n"
            f"{server_lines}[terrain]\ndataset=copernicus-glo30\n"
            f"map_url=http://127.0.0.1:{self.map_server.server_port}/\n"
            "patch_size=32\nmax_concurrent_requests=4\n", encoding="utf-8")

    def json(self, expected, method, path, body=None):
        status, _mime, value = self.call(method, path, body)
        self.assertEqual(status, expected, value)
        return value

    def storm(self, west, south, east, north, **fields):
        ring = [[west, south], [east, south], [east, north], [west, north], [west, south]]
        return "/v1/storms/" + self.json(201, "POST", "/v1/storms", {
            "name": "Region", "geometry": {"type": "Polygon", "coordinates": [ring]},
            "depth_mm": 50, "duration_seconds": 3600, "effective_runoff_fraction": 1.0,
            **fields})["id"]

    def coastal_storm(self, **fields):
        # Crosses 50 degrees north and reaches a little into the sea.
        return self.storm(COAST - 0.003, 49.99, COAST + 0.03, 50.01, **fields)

    def finish(self, path):
        progress = [0.0]
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            storm = self.json(200, "GET", path)
            if storm["state"] != "calculating":
                self.assertEqual(storm["state"], "ready", storm["error"])
                return storm, progress
            calculation = storm["calculation"]
            progress.append(calculation["progress"])
            if calculation["stage"] != "queued":
                self.assertGreaterEqual(calculation["elapsed_seconds"], 0)
                self.assertGreaterEqual(calculation["remaining_seconds"], 0)
            time.sleep(0.02)
        self.fail("Storm calculation timed out")

    def raster(self, storm, path, **window):
        base = f"/v1/jobs/{storm['result']['job_id']}"
        query = "&".join(f"{key}={value}" for key, value in window.items())
        status, _mime, data = self.call(
            "GET", f"{base}/{path.format(scenario=storm['result']['scenario_id'])}?{query}")
        self.assertEqual(status, 200, data)
        return data

    def floats(self, data):
        return struct.unpack(f"<{len(data) // 4}f", data)

    def check_result(self, storm, coarsening):
        job = self.json(200, "GET", f"/v1/jobs/{storm['result']['job_id']}")
        self.assertEqual(job.get("grid_coarsening", 1), coarsening)
        self.assertAlmostEqual(job["step_lon_deg"], coarsening * SECOND, delta=1e-12)
        self.assertGreater(job["terrain_fetch_details"]["resampled_patches"], 0)
        self.assertGreater(job["sea_cells"], 0)
        columns, rows = job["columns"], job["rows"]
        elevations = self.floats(self.raster(storm, "raster/elevation", x=0, y=0,
                                             width=columns, height=rows))
        west = round(job["west"] * 3600 + 0.5, 6)
        north = round(job["north"] * 3600 - 0.5, 6)
        for y in range(rows):
            for x in range(columns):
                samples = []
                for sample_y in range(coarsening):
                    row = round(north - y * coarsening - sample_y)
                    step = longitude_step(row)
                    for sample_x in range(coarsening):
                        longitude = west + x * coarsening + sample_x
                        # In the wider zone Map picks the nearest sample; a tie may go either way.
                        samples.append({height(math.floor(longitude / step + 0.5 - e) * step, row)
                                        for e in (-1e-4, 1e-4)})
                known = [values for values in samples if not any(map(math.isnan, values))]
                actual = elevations[y * columns + x]
                if len(known) == len(samples):
                    low = sum(map(min, known)) / len(known)
                    high = sum(map(max, known)) / len(known)
                    self.assertTrue(low - 1e-3 <= actual <= high + 1e-3, (x, y, actual, low, high))
                elif not known:
                    self.assertEqual(actual, 0.0)
        return job

    def test_spacing_change_sea_and_coarser_grids(self):
        self.map_server.fail_once = True
        path = self.coastal_storm()
        estimate = self.json(200, "GET", path + "/estimate")
        self.assertTrue(estimate["feasible"])
        self.assertFalse(estimate["terrain_ready"])
        self.assertFalse(estimate["measured"])
        self.assertGreater(estimate["seconds"], 0)
        self.json(202, "POST", path + "/calculation")
        storm, progress = self.finish(path)
        self.assertEqual(progress, sorted(progress))
        self.assertLessEqual(progress[-1], 1.0)
        job = self.check_result(storm, 1)
        self.assertGreaterEqual(job["terrain_fetch_details"]["retried_requests"], 1)
        self.assertAlmostEqual(estimate["cells"] / (job["columns"] * job["rows"]), 1, delta=0.05)
        # The terrain is there now, so more rain costs only the last steps.
        self.json(200, "PATCH", path, {"depth_mm": 80})
        again = self.json(200, "GET", path + "/estimate")
        self.assertTrue(again["terrain_ready"] and again["measured"])
        self.assertEqual(again["terrain_seconds"], 0)
        self.assertEqual(again["cells"], job["columns"] * job["rows"])

        # An overview holds the deepest water of each block.
        columns, rows = job["columns"], job["rows"]
        window = {"x": 0, "y": 0, "width": columns, "height": rows}
        depth_path = "rainfall-scenarios/{scenario}/inundation/depth"
        depths = self.floats(self.raster(storm, depth_path, **window))
        self.assertGreater(max(depths), 0)
        overview = self.floats(self.raster(storm, depth_path, **window, stride=7))
        across = (columns + 6) // 7
        self.assertEqual(len(overview), across * ((rows + 6) // 7))
        for index, value in enumerate(overview):
            left, top = index % across * 7, index // across * 7
            self.assertEqual(value, max(depths[y * columns + x]
                for y in range(top, min(top + 7, rows)) for x in range(left, min(left + 7, columns))))
        # And the largest river of each block.
        area = struct.unpack(f"<{columns * rows}d", self.raster(storm, "raster/upstream-area", **window))
        overview = struct.unpack(f"<{across * ((rows + 6) // 7)}d",
                                 self.raster(storm, "raster/upstream-area", **window, stride=7))
        self.assertEqual(max(overview), max(area))
        self.assertEqual(overview[0], max(area[y * columns + x] for y in range(7) for x in range(7)))
        status, _mime, _data = self.call(
            "GET", f"/v1/jobs/{storm['result']['job_id']}/raster/downstream?"
                   f"x=0&y=0&width={columns}&height={rows}&stride=65")
        self.assertNotEqual(status, 200)

        self.check_flow(storm, job)

        # A coarser grid is another terrain; the finer result stays until then.
        changed = self.json(200, "PATCH", path, {"grid_coarsening": 3, "depth_mm": 50})
        self.assertEqual((changed["state"], changed["grid_coarsening"]), ("outdated", 3))
        self.assertFalse(self.json(200, "GET", path + "/estimate")["terrain_ready"])
        self.json(202, "POST", path + "/calculation")
        storm, _progress = self.finish(path)
        self.check_result(storm, 3)
        # One is the default and leaves no trace in the settings.
        self.assertNotIn("grid_coarsening", self.json(200, "PATCH", path, {"grid_coarsening": 1}))
        for bad in (0, 65, 1.5, "2"):
            self.json(400, "PATCH", path, {"grid_coarsening": bad})
        self.json(400, "PATCH", path, {"grid_mode": "requested", "grid_coarsening": 2})

    def check_flow(self, storm, job):
        """Volume and speed are calculated on request; waterways need no storm."""
        status = self.json(200, "GET", "/status")
        self.assertTrue(status["storm_flow"] and status["waterways"])
        columns, rows = job["columns"], job["rows"]
        window = {"x": 0, "y": 0, "width": columns, "height": rows}
        base = f"/v1/jobs/{storm['result']['job_id']}"
        flow = f"{base}/rainfall-scenarios/{storm['result']['scenario_id']}/flow"
        self.assertEqual(self.json(200, "GET", flow)["state"], "not_started")
        query = f"?x=0&y=0&width={columns}&height={rows}"
        self.json(409, "GET", flow + "/volume" + query)
        self.json(409, "DELETE", flow)
        self.json(202, "POST", flow)
        deadline = time.monotonic() + 30
        while (state := self.json(200, "GET", flow))["state"] in ("queued", "running"):
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)
        self.assertEqual(state["state"], "completed", state)
        self.assertEqual(self.json(200, "POST", flow)["state"], "completed")

        volume_path = "rainfall-scenarios/{scenario}/flow/volume"
        volume = self.floats(self.raster(storm, volume_path, **window))
        speed = self.floats(self.raster(storm, "rainfall-scenarios/{scenario}/flow/speed", **window))
        self.assertEqual(len(volume), columns * rows)
        self.assertAlmostEqual(max(volume) / state["maximum_volume_m3"], 1, delta=1e-5)
        self.assertAlmostEqual(max(speed), state["maximum_speed_m_s"], places=5)
        # Everything that leaves the terrain is all the runoff there is.
        runoff = struct.unpack(f"<{columns * rows}d",
                               self.raster(storm, "rainfall-scenarios/{scenario}/runoff", **window))
        downstream = struct.unpack(f"<{columns * rows}q", self.raster(storm, "raster/downstream", **window))
        leaving = sum(value for value, target in zip(volume, downstream) if target < 0)
        self.assertAlmostEqual(leaving / sum(runoff), 1, delta=1e-4)
        across = (columns + 6) // 7
        overview = self.floats(self.raster(storm, volume_path, **window, stride=7))
        self.assertEqual(overview[1], max(volume[y * columns + x] for y in range(7) for x in range(7, 14)))
        self.assertEqual(len(overview), across * ((rows + 6) // 7))
        self.json(404, "GET", flow + "/depth" + query)
        self.json(400, "GET", flow + "/speed?x=0&y=0&width=600&height=1")

        south = job["north"] - rows * job["step_lat_deg"]
        east = job["west"] + columns * job["step_lon_deg"]
        view = f"west={job['west']}&south={south}&east={east}&north={job['north']}"
        ways = self.json(200, "GET", f"{base}/waterways?{view}&min_upstream_area_km2=0.1&tolerance_m=10")
        self.assertEqual(ways["min_upstream_area_km2"], 0.1)
        self.assertTrue(ways["lines"])
        for line in ways["lines"]:
            self.assertGreaterEqual(len(line), 2)
            areas = [area for _longitude, _latitude, area in line]
            self.assertEqual(areas, sorted(areas))
            self.assertGreaterEqual(areas[0], 0.0999)
            for longitude, latitude, _area in line:
                self.assertTrue(job["west"] <= longitude <= east and
                                south <= latitude <= job["north"])
        fewer = self.json(200, "GET", f"{base}/waterways?{view}&min_upstream_area_km2=2&tolerance_m=10")
        self.assertLess(len(fewer["lines"]), len(ways["lines"]))
        self.json(400, "GET", f"{base}/waterways?{view}&min_upstream_area_km2=nan&tolerance_m=10")
        self.json(400, "GET", f"{base}/waterways?{view}&min_upstream_area_km2=0&tolerance_m=10")
        self.json(400, "GET", f"{base}/waterways?{view}")

    def test_waterway_index(self):
        """Older results get their index on request; the rivers never depend on it."""
        path = self.storm(8.1, 49.1, 8.2, 49.2)
        storm, _count = self.calculate(path)
        self.assertTrue(self.json(200, "GET", "/status")["waterway_index"])
        folder = self.root / "analyses" / storm["result"]["job_id"]
        stored, manifest = folder / "waterways-v1.bin", folder / "waterways-v1.json"
        base = f"/v1/jobs/{storm['result']['job_id']}/waterways"
        index = self.json(200, "GET", base + "/index")
        self.assertEqual((index["state"], index["progress"], index["size_bytes"]),
                         ("completed", 1, stored.stat().st_size))
        self.assertGreater(stored.stat().st_size, 1000)
        self.assertEqual(self.json(200, "POST", base + "/index"), index)
        # Below 400 cells the terrain itself is read.
        requests = [f"{base}?west=8.0&south=49.0&east=8.3&north=49.3&min_upstream_area_km2={area}"
                    "&tolerance_m=20" for area in (0.05, 0.5, 3)]
        rivers = [self.json(200, "GET", request) for request in requests]
        self.assertTrue(all(answer["lines"] for answer in rivers))
        first = stored.read_bytes()

        # A result from before this feature, after a restart.
        self.stop_server()
        stored.unlink()
        manifest.unlink()
        self.start_server()
        deadline = time.monotonic() + 30
        while self.call("GET", base + "/index")[0] == 503:
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)
        self.assertEqual(self.json(200, "GET", base + "/index")["state"], "not_started")
        self.assertEqual([self.json(200, "GET", request) for request in requests], rivers)
        self.assertFalse(manifest.exists())
        self.assertIn(self.call("POST", base + "/index")[0], (200, 202))
        while (index := self.json(200, "GET", base + "/index"))["state"] != "completed":
            self.assertIn(index["state"], ("queued", "running"))
            self.assertTrue(0 <= index["progress"] <= 1)
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)
        self.assertEqual(stored.read_bytes(), first)
        self.assertEqual([self.json(200, "GET", request) for request in requests], rivers)

        # A damaged one is noticed and not used.
        stored.write_bytes(first[:-1] + bytes([first[-1] ^ 1]))
        self.assertEqual([self.json(200, "GET", request) for request in requests], rivers)
        self.assertEqual(self.json(200, "GET", base + "/index")["state"], "not_started")
        self.json(404, "GET", "/v1/jobs/unknown/waterways/indexes")
        self.json(409, "POST", "/v1/jobs/unknown/waterways/index")

        self.json(200, "DELETE", path)
        while folder.exists():
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)

    def calculate(self, path):
        """The finished storm and the number of requests it took."""
        before = len(self.map_server.requests)
        self.json(202, "POST", path + "/calculation")
        storm, _progress = self.finish(path)
        return storm, len(self.map_server.requests) - before

    def restart(self, server_lines="", output="analyses"):
        self.stop_server()
        self.write_config(server_lines, output)
        self.start_server()

    def files(self, storm, output="analyses"):
        """Every raster of a result, and its basins."""
        terrain = self.root / output / storm["result"]["job_id"]
        scenario = terrain / "rainfall-scenarios" / storm["result"]["scenario_id"]
        files = {path.name: path.read_bytes() for path in (*terrain.iterdir(), *scenario.iterdir())
                 if path.suffix in (".f32", ".f64", ".u64", ".i64") or path.name == "basins.aowbin"}
        self.assertEqual(len(files), 11, sorted(files))
        return files

    def polygon(self, west, south, east, north):
        return {"type": "Polygon", "coordinates": [[[west, south], [east, south], [east, north],
                                                    [west, north], [west, south]]]}

    def assert_same_files(self, actual, expected):
        self.assertEqual(sorted(actual), sorted(expected))
        for name in actual:
            self.assertTrue(actual[name] == expected[name], name + " differs")

    def test_enlarged_storm_equals_a_new_one(self):
        # To every side, across the change of spacing and farther into the sea.
        larger = (COAST - 0.007, 49.978, COAST + 0.051, 50.019)
        moved = (COAST + 0.02, 49.985, COAST + 0.07, 50.025)
        for coarsening in (1, 3):
            with self.subTest(coarsening=coarsening):
                self.restart(output=f"grown-{coarsening}")
                path = self.coastal_storm(grid_coarsening=coarsening)
                self.calculate(path)
                results, requests = [], []
                for area in (larger, moved):
                    self.json(200, "PATCH", path, {"geometry": self.polygon(*area)})
                    estimate = self.json(200, "GET", path + "/estimate")
                    self.assertFalse(estimate["terrain_ready"])
                    self.assertTrue(0.1 < estimate["known_terrain_share"] < 0.9, estimate)
                    storm, count = self.calculate(path)
                    job = self.json(200, "GET", f"/v1/jobs/{storm['result']['job_id']}")
                    self.assertGreater(job["terrain_fetch_details"]["reused_cells"], 0)
                    results.append(self.files(storm, f"grown-{coarsening}"))
                    requests.append(count)
                for index, area in enumerate((larger, moved)):
                    self.restart(output=f"new-{coarsening}-{index}")
                    storm, count = self.calculate(self.storm(*area, grid_coarsening=coarsening))
                    self.assert_same_files(results[index],
                                           self.files(storm, f"new-{coarsening}-{index}"))
                    self.assertLess(requests[index], count)

    def test_smaller_area_inside_calculated_terrain(self):
        path = self.storm(8.1, 49.1, 8.15, 49.15)
        whole, _count = self.calculate(path)
        self.json(200, "PATCH", path, {"geometry": self.polygon(8.105, 49.105, 8.145, 49.145)})
        self.assertTrue(self.json(200, "GET", path + "/estimate")["terrain_ready"])
        smaller, count = self.calculate(path)
        self.assertEqual(count, 0)
        self.assertEqual(smaller["result"]["job_id"], whole["result"]["job_id"])
        # A much smaller one gets its own terrain, but needs no elevations.
        tiny = (8.12, 49.12, 8.13, 49.13)
        self.json(200, "PATCH", path, {"geometry": self.polygon(*tiny)})
        estimate = self.json(200, "GET", path + "/estimate")
        self.assertEqual((estimate["terrain_ready"], estimate["known_terrain_share"]), (False, 1))
        storm, count = self.calculate(path)
        self.assertEqual(count, 1)  # where the samples lie
        self.assertNotEqual(storm["result"]["job_id"], whole["result"]["job_id"])
        files = self.files(storm)
        # The large terrain is gone, its elevations are not.
        self.assertFalse((self.root / "analyses" / whole["result"]["job_id"]).exists())
        self.assertEqual(len(list((self.root / "analyses/elevation-cache").glob("*.f32"))), 1)
        self.restart(output="new")
        self.assert_same_files(files, self.files(self.calculate(self.storm(*tiny))[0], "new"))

    def test_elevations_outlive_their_storm(self):
        area = (8.1, 49.1, 8.13, 49.13)
        cache = self.root / "analyses/elevation-cache"
        path = self.storm(*area)
        storm, first_count = self.calculate(path)
        files = self.files(storm)
        self.json(200, "DELETE", path)
        self.assertEqual(len(list(cache.iterdir())), 2)
        self.restart()
        path = self.storm(*area)
        storm, count = self.calculate(path)
        self.assertEqual(count, 1)
        self.assert_same_files(self.files(storm), files)
        # Deleting it again adds nothing: the same elevations are there.
        self.json(200, "DELETE", path)
        self.assertEqual(len(list(cache.iterdir())), 2)
        # A damaged file is noticed and fetched again.
        self.stop_server()
        raster = next(cache.glob("*.f32"))
        data = bytearray(raster.read_bytes())
        data[len(data) // 2] ^= 1
        raster.write_bytes(data)
        self.start_server()
        path = self.storm(*area)
        storm, count = self.calculate(path)
        self.assertEqual(count, first_count)
        self.assert_same_files(self.files(storm), files)
        # Without a cache nothing stays.
        self.restart("elevation_cache_gb=0\n")
        self.assertEqual(list(cache.iterdir()), [])
        self.json(200, "DELETE", path)
        self.assertEqual(list(cache.iterdir()), [])

    def test_abort_while_fetching(self):
        path = self.coastal_storm()
        self.map_server.release.clear()
        self.json(202, "POST", path + "/calculation")
        deadline = time.monotonic() + 10
        while not self.map_server.requests and time.monotonic() < deadline:
            time.sleep(0.01)
        started = time.monotonic()
        self.assertEqual(self.json(200, "DELETE", path + "/calculation")["state"], "not_calculated")
        while any(job["state"] not in ("canceled", "failed", "completed")
                  for job in self.json(200, "GET", "/v1/jobs")["jobs"]):
            self.assertLess(time.monotonic() - started, 5)
            time.sleep(0.01)
        self.map_server.release.set()
        self.json(202, "POST", path + "/calculation")
        self.finish(path)

    def test_too_large_is_said_before_the_calculation(self):
        # Half a hemisphere at full resolution fits into no computer.
        path = self.storm(-170, 0, 170, 80)
        estimate = self.json(200, "GET", path + "/estimate")
        self.assertFalse(estimate["feasible"])
        self.assertEqual(estimate["obstacle"], "memory")
        self.assertFalse(estimate["chunks"]["feasible"])
        for body in (None, {"allow_chunks": True}):
            problem = self.json(409, "POST", path + "/calculation", body)["error"]
            self.assertTrue(problem.startswith("Storm too large"), problem)
        self.json(400, "POST", path + "/calculation", {"allow_chunks": "yes"})
        self.assertEqual(self.map_server.requests, [])
        self.assertEqual(self.json(200, "GET", path)["state"], "not_calculated")

        # A limit in the configuration still counts, and a coarser grid helps.
        path = self.storm(8, 49, 8.2, 49.2)
        self.assertTrue(self.json(200, "GET", path + "/estimate")["feasible"])
        self.stop_server()
        self.write_config("max_cells=200000\n")
        self.start_server()
        estimate = self.json(200, "GET", path + "/estimate")
        self.assertEqual((estimate["feasible"], estimate["obstacle"]), (False, "cells"))
        self.assertEqual(estimate["suggested_grid_coarsening"], 2)
        self.assertIn("max_cells", self.json(409, "POST", path + "/calculation")["error"])
        self.json(200, "PATCH", path, {"grid_coarsening": 3})
        self.assertTrue(self.json(200, "GET", path + "/estimate")["feasible"])

    def test_estimate_needs_an_area(self):
        path = self.storm(8, 49, 8.2, 49.2, geometry=None)
        self.json(400, "GET", path + "/estimate")
        self.json(404, "GET", "/v1/storms/unknown/estimate")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("Usage: test_regional_storms.py <aowis-server-hydrology>")
    EXECUTABLE = Path(sys.argv.pop(1)).resolve()
    unittest.main()

#!/usr/bin/env python3
"""Black-box Hydrology HTTP contract regression against a deterministic Map mock.

The tests check the server’s public contract independently of its HTTP adapter.
No Map service, credentials, internet access, external datasets or Python packages
are required. Run through CTest or pass the built server executable explicitly.
"""

import http.server
import json
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import uuid
from urllib.error import HTTPError, URLError
from urllib.parse import parse_qs, urlsplit
from urllib.request import Request, urlopen


class MapFixture(http.server.BaseHTTPRequestHandler):
    """One small, strictly descending DEM; cell centres are supplied by Map."""

    def do_GET(self):
        uri = urlsplit(self.path)
        native = uri.path == "/terrain/v1/native/grid"
        if not native and uri.path != "/terrain/v1/analysis/grid":
            self.send_error(404)
            return
        query = parse_qs(uri.query)
        try:
            assert query["dataset"] == ["copernicus-glo30"]
            if native:
                assert "columns" not in query and "rows" not in query
                step = 0.00025
                west, south, east, north = (float(query[key][0])
                                            for key in ("west", "south", "east", "north"))
                x0 = math.floor(west / step + 0.5 + 1e-8)
                y0 = math.floor(-north / step + 0.5 + 1e-8)
                columns = math.ceil(east / step + 0.5 - 1e-8) - x0
                rows = math.ceil(-south / step + 0.5 - 1e-8) - y0
            else:
                columns = int(query["columns"][0])
                rows = int(query["rows"][0])
                x0 = y0 = 0
            assert 1 <= rows <= 256 and 1 <= columns <= 256
        except (KeyError, ValueError, AssertionError):
            self.send_error(400)
            return
        release = getattr(self.server, "terrain_release", None)
        if release is not None and not release.wait(timeout=15):
            self.send_error(503, "Mock terrain request timed out")
            return
        values = [float(1000 - 10 * (y + (y0 + 200000 if native else 0))
                        - (x + (x0 - 32000 if native else 0)))
                  for y in range(rows) for x in range(columns)]
        if native and getattr(self.server, "native_shallow_pit", False):
            values = [0.9 if (x0+x,y0+y)==(32002,-200002) else float(x0+x-32000)
                      for y in range(rows) for x in range(columns)]
        data = struct.pack("<" + "f" * len(values), *values)
        if native:
            metadata = json.dumps({
                "dataset": "copernicus-glo30", "horizontal_crs": "EPSG:4326",
                "vertical_datum": "egm2008", "nodata": "NaN",
                "first_longitude_deg": x0 * step, "first_latitude_deg": -y0 * step,
                "columns": columns, "rows": rows,
                "step_lon_deg": step, "step_lat_deg": step,
            }, separators=(",", ":")).encode()
            data = struct.pack("<I", len(metadata)) + metadata + data
        self.send_response(200)
        self.send_header("Content-Type", "application/vnd.aowis.native-dem-v1" if native
                         else "application/vnd.aowis.dem-f32le")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_args):
        pass


def free_local_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


class HttpContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if len(sys.argv) != 2:
            raise RuntimeError("Usage: test_http_contract.py <aowis-server-hydrology>")
        cls.executable = Path(sys.argv[1]).resolve()
        if not cls.executable.is_file():
            raise RuntimeError(f"Hydrology executable missing: {cls.executable}")
        sys.argv[1:] = []

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="aowis-hydrology-http-contract-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.map_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MapFixture)
        self.map_thread = threading.Thread(target=self.map_server.serve_forever, daemon=True)
        self.map_thread.start()
        self.addCleanup(self.stop_map)
        self.port = free_local_port()
        self.url = f"http://127.0.0.1:{self.port}"
        self.config = self.root / "server.ini"
        self.config.write_text(
            "[server]\n"
            "listen_address=127.0.0.1\n"
            f"port={self.port}\n"
            "output_directory=analyses\n"
            "max_cells=10000\n"
            "max_concurrent_analyses=1\n"
            "[terrain]\n"
            "dataset=copernicus-glo30\n"
            f"map_url=http://127.0.0.1:{self.map_server.server_port}/\n"
            "request_timeout_ms=5000\n"
            "patch_size=256\n"
            "max_concurrent_requests=1\n",
            encoding="utf-8",
        )
        self.process = None
        self.log = None
        self.addCleanup(self.stop_server)
        self.start_server()

    def stop_map(self):
        self.map_server.shutdown()
        self.map_server.server_close()
        self.map_thread.join(timeout=3)

    def start_server(self):
        log_path = self.root / f"server-{time.monotonic_ns()}.log"
        self.log = log_path.open("wb")
        env = os.environ.copy()
        env["XDG_DATA_HOME"] = str(self.root / "xdg-data")
        self.process = subprocess.Popen(
            [str(self.executable), "--config", str(self.config)],
            stdout=self.log, stderr=subprocess.STDOUT, env=env,
        )
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                break
            try:
                status, _mime, value = self.call("GET", "/status", timeout=0.4)
                if status == 200 and value.get("status") == "ok":
                    return
            except (OSError, URLError, ValueError):
                pass
            time.sleep(0.05)
        self.stop_server()
        self.fail(f"Hydrology did not start: {log_path.read_text(errors='replace')}")

    def stop_server(self):
        if self.process is not None:
            if self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=3)
            self.process = None
        if self.log is not None:
            self.log.close()
            self.log = None

    def call(self, method, path, payload=None, timeout=4):
        body = None
        headers = {}
        if payload is not None:
            body = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
            headers["Content-Type"] = "application/json"
        request = Request(self.url + path, data=body, headers=headers, method=method)
        try:
            response = urlopen(request, timeout=timeout)
        except HTTPError as error:
            response = error
        with response:
            mime = response.headers.get("Content-Type", "").split(";", 1)[0]
            data = response.read()
            if mime == "application/json":
                data = json.loads(data)
            return response.status, mime, data

    def expect_json(self, status, method, path, payload=None):
        actual, mime, result = self.call(method, path, payload)
        self.assertEqual(actual, status, (method, path, result))
        self.assertEqual(mime, "application/json", (method, path))
        self.assertIsInstance(result, dict)
        return result

    def await_completed(self, job_id):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            job = self.expect_json(200, "GET", f"/v1/jobs/{job_id}")
            if job["state"] == "completed":
                return job
            if job["state"] in ("failed", "canceled"):
                self.fail(f"Analysis did not complete: {job}")
            time.sleep(0.05)
        self.fail(f"Analysis timed out: {job_id}")

    def submit(self):
        created = self.expect_json(202, "POST", "/v1/jobs", {
            "west": 8.0, "south": 50.0, "east": 8.004, "north": 50.004,
            "resolution_m": 30.0, "fill_depressions": False,
        })
        self.assertRegex(created["id"], r"^[0-9a-f-]{36}$")
        return self.await_completed(created["id"])

    def raster(self, job_id, layer, width=2, height=2):
        path = (f"/v1/jobs/{job_id}/raster/{layer}"
                f"?x=0&y=0&width={width}&height={height}")
        status, mime, data = self.call("GET", path)
        self.assertEqual(status, 200, (layer, data))
        self.assertTrue(mime.startswith("application/vnd.aowis.raster-"), mime)
        return mime, data

    def persisted_job_directories(self):
        """Count analysis UUID directories, not transient service scratch space.

        Hydrology can keep ephemeral task spools beside immutable analysis
        directories. A rejected submission must not create a new analysis
        directory, but scratch storage is not itself an admitted analysis.
        """
        jobs = set()
        for path in (self.root / "analyses").iterdir():
            if not path.is_dir():
                continue
            try:
                canonical = str(uuid.UUID(path.name))
            except ValueError:
                continue
            if path.name == canonical:
                jobs.add(path.name)
        return jobs

    def test_status_errors_and_request_size(self):
        status = self.expect_json(200, "GET", "/status")
        self.assertEqual(status["service"], "aowis-server-hydrology")
        self.assertEqual(status["max_concurrent_analyses"], 1)
        self.assertEqual(status["max_outstanding_analyses"], 8)
        self.assertEqual(status["max_cells"], 10000)
        self.assertEqual(status["max_coupled_dem_cells"], 10000000)
        # An unspecified active-cell budget inherits this test server's
        # max_cells=10000, not the production default of ten million.
        self.assertEqual(status["max_active_terrain_cells"], 10000)
        self.assertEqual(status["terrain_jobs"]["active_cell_limit"], 10000)
        self.assertEqual(status["http_workers"], 8)
        self.assertEqual(status["http_max_queued_requests"], 32)
        self.assertEqual(status["terrain_jobs"]["outstanding"], 0)
        self.assertEqual(status["map_requests_per_analysis"], 1)
        self.assertEqual(self.expect_json(200, "GET", "/v1/jobs")["jobs"], [])
        self.assertEqual(self.expect_json(404, "GET", "/v1/jobs/not-a-job")["error"], "Unknown job")
        self.assertEqual(self.expect_json(404, "DELETE", "/v1/jobs/not-a-job")["error"], "Unknown job")
        for payload in (b"{bad", b"[]", {}, {"west": "nope"}):
            bad = self.expect_json(400, "POST", "/v1/jobs", payload)
            self.assertIn("error", bad)
        oversized = self.expect_json(400, "POST", "/v1/jobs", b" " * 16385)
        self.assertEqual(oversized["error"], "Job request too large")
        # The HTTP transport rejects payloads before they reach any route.
        # Declare an oversized body without transmitting it: the transport
        # must reject the declared Content-Length before reading the payload.
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as raw:
            raw.settimeout(5)
            raw.sendall(b"POST /v1/jobs HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: 262145\r\n"
                        b"Connection: close\r\n\r\n")
            # The server must answer directly from Content-Length rather than
            # occupying a request worker waiting for bytes that never arrive.
            # Verify the same JSON error contract as other transport errors.
            with raw.makefile("rb") as reply:
                status_line = reply.readline()
                self.assertIn(b" 413 ", status_line, status_line)
                headers = {}
                while True:
                    line = reply.readline()
                    if line == b"\r\n":
                        break
                    name, _, value = line.partition(b":")
                    headers[name.lower()] = value.strip()
                self.assertEqual(headers.get(b"content-type"), b"application/json")
                self.assertEqual(headers.get(b"connection"), b"close")
                self.assertEqual(json.load(reply),
                                 {"error": "HTTP request body too large"})
        self.assertEqual(self.expect_json(200, "GET", "/v1/jobs")["jobs"], [])

    def test_explicit_active_terrain_cell_budget(self):
        # The effective limit defaults to max_cells, but can also be
        # configured independently. Exercise both paths through HTTP.
        inherited = self.expect_json(200, "GET", "/status")
        self.assertEqual(inherited["max_active_terrain_cells"], 10000)
        self.assertEqual(inherited["terrain_jobs"]["active_cell_limit"], 10000)

        self.stop_server()
        config = self.config.read_text(encoding="utf-8")
        config = config.replace("max_cells=10000\n",
                                "max_cells=10000\n"
                                "max_active_terrain_cells=20000\n")
        self.config.write_text(config, encoding="utf-8")
        self.start_server()
        overridden = self.expect_json(200, "GET", "/status")
        self.assertEqual(overridden["max_cells"], 10000)
        self.assertEqual(overridden["max_active_terrain_cells"], 20000)
        self.assertEqual(overridden["terrain_jobs"]["active_cell_limit"], 20000)

    def test_bounded_admission_queued_cancel_and_restart(self):
        # Hold the worker in a terrain request, so the next job is definitely
        # queued. The third submission must not create any job directory.
        self.stop_server()
        # Append to the *server* group (before [terrain]), not after it.
        content = self.config.read_text(encoding="utf-8")
        content = content.replace("max_concurrent_analyses=1\n",
                                  "max_concurrent_analyses=1\n"
                                  "max_outstanding_analyses=2\n")
        self.config.write_text(content, encoding="utf-8")
        release = threading.Event()
        self.map_server.terrain_release = release
        try:
            self.start_server()
            request = {"west": 8.0, "south": 50.0, "east": 8.004,
                       "north": 50.004, "resolution_m": 30.0,
                       "fill_depressions": False}
            first = self.expect_json(202, "POST", "/v1/jobs", request)["id"]
            second = self.expect_json(202, "POST", "/v1/jobs", request)["id"]
            self.assertEqual(self.expect_json(200, "GET", "/status")
                             ["terrain_jobs"]["outstanding"], 2)
            rejected = self.expect_json(429, "POST", "/v1/jobs", request)
            self.assertIn("capacity", rejected["error"])
            # A transient catchment spool may be present under analyses/.
            # Require *exactly* the two accepted UUID job directories: the
            # rejected submission must not leave a third job directory.
            self.assertEqual(self.persisted_job_directories(), {first, second})
            self.assertEqual(self.expect_json(202, "DELETE", f"/v1/jobs/{second}")
                             ["state"], "canceled")
            self.assertEqual(self.expect_json(200, "GET", "/status")
                             ["terrain_jobs"]["outstanding"], 1)
            replacement = self.expect_json(202, "POST", "/v1/jobs", request)["id"]
            self.assertEqual(self.expect_json(200, "GET", "/status")
                             ["terrain_jobs"]["outstanding"], 2)
            release.set()
            self.await_completed(first)
            self.await_completed(replacement)
            self.assertEqual(self.expect_json(200, "GET", f"/v1/jobs/{second}")
                             ["state"], "canceled")
            self.assertEqual(self.expect_json(200, "GET", "/status")
                             ["terrain_jobs"]["outstanding"], 0)
            self.stop_server()
            self.start_server()
            self.assertEqual(self.expect_json(200, "GET", f"/v1/jobs/{second}")
                             ["state"], "canceled")
            self.assertEqual(self.expect_json(200, "GET", "/status")
                             ["terrain_jobs"]["outstanding"], 0)
        finally:
            release.set()
            del self.map_server.terrain_release

    def test_native_grid_job(self):
        request = {"west": 8.0001, "south": 50.0001, "east": 8.001,
                   "north": 50.001, "grid_mode": "native"}
        self.expect_json(400, "POST", "/v1/jobs", dict(request, resolution_m=30))
        self.expect_json(400, "POST", "/v1/jobs", dict(request, grid_mode="bogus"))
        created = self.expect_json(202, "POST", "/v1/jobs", request)
        job = self.await_completed(created["id"])
        self.assertEqual(job["grid_mode"], "native")
        self.assertTrue(job["grid_ready"])
        self.assertEqual(job["grid_topology"], "dem-sample-centres")
        self.assertEqual(job["requested_bounds"]["west"], request["west"])
        self.assertAlmostEqual(job["west"], 7.999875, places=10)
        self.assertAlmostEqual(job["north"], 50.001125, places=10)
        self.assertEqual((job["columns"], job["rows"]), (5, 5))
        self.assertAlmostEqual(job["step_lon_deg"], 0.00025)
        self.assertAlmostEqual(job["step_lat_deg"], 0.00025)
        _, first = self.raster(job["id"], "elevation", 5, 5)
        shifted = self.expect_json(202, "POST", "/v1/jobs",
            dict(request, west=8.0003, east=8.0012))
        other = self.await_completed(shifted["id"])
        self.assertAlmostEqual(other["west"], job["west"] + job["step_lon_deg"], places=10)
        _, second = self.raster(other["id"], "elevation", 5, 5)
        a = struct.unpack("<25f", first)
        b = struct.unpack("<25f", second)
        self.assertEqual(a[0], 1040.0)
        for row in range(5):
            self.assertEqual(a[row * 5 + 1:row * 5 + 5], b[row * 5:row * 5 + 4])

    def test_native_shallow_depression_survives(self):
        self.map_server.native_shallow_pit = True
        try:
            request = {"west": 8.0001, "south": 50.0001, "east": 8.001,
                       "north": 50.001, "grid_mode": "native"}
            created = self.expect_json(202, "POST", "/v1/jobs", request)
            job = self.await_completed(created["id"])
            self.assertEqual((job["columns"], job["rows"]), (5, 5))
            self.assertEqual(job["basin_count"], 1)
            _, elevation = self.raster(job["id"], "elevation", 5, 5)
            self.assertAlmostEqual(struct.unpack("<25f", elevation)[12], 0.9, places=6)
            self.assertGreater(job["potential_fill_volume_m3"], 0)
            path = f"/v1/jobs/{job['id']}/rainfall-scenarios"
            rain = {"name": "Native pit", "geometry": {"type": "Polygon",
                    "coordinates": [[[8.0001,50.0001],[8.001,50.0001],
                    [8.001,50.001],[8.0001,50.001],[8.0001,50.0001]]]},
                    "depth_mm": 20, "duration_seconds": 3600,
                    "effective_runoff_fraction": 1.0}
            scenario = self.expect_json(201, "POST", path, rain)
            path += "/" + scenario["id"]
            for product in ("redistribution", "inundation"):
                endpoint = path + "/" + product
                self.expect_json(202, "POST", endpoint)
                deadline = time.monotonic() + 12
                while time.monotonic() < deadline:
                    status = self.expect_json(200, "GET", endpoint + "/status")
                    if status["state"] in ("completed", "failed", "canceled"):
                        break
                    time.sleep(.025)
                self.assertEqual(status["state"], "completed", status)
            balance = self.expect_json(200, "GET", path + "/redistribution")
            self.assertGreater(balance["basin_storage_m3"], 0)
            self.assertTrue(status["depth_available"])
            self.assertGreater(status["inundated_cells"], 0)
            http, mime, depth = self.call("GET", path + "/inundation/depth?x=0&y=0&width=5&height=5")
            self.assertEqual(http, 200)
            self.assertGreater(struct.unpack("<25f", depth)[12], 0)
        finally:
            del self.map_server.native_shallow_pit

    def test_analysis_products_rainfall_and_restart(self):
        first = self.submit()
        columns, rows = first["columns"], first["rows"]
        self.assertGreaterEqual(columns, 3)
        self.assertGreaterEqual(rows, 3)
        self.assertLess(columns, 256)
        self.assertLess(rows, 256)
        self.assertEqual(first["dataset"], "copernicus-glo30")
        self.assertEqual(first["vertical_datum"], "EGM2008")

        expected_mimes = {
            "elevation": "application/vnd.aowis.raster-f32le",
            "conditioned": "application/vnd.aowis.raster-f32le",
            "potential-fill-depth": "application/vnd.aowis.raster-f32le",
            "upstream-area": "application/vnd.aowis.raster-f64le",
            "upstream-count": "application/vnd.aowis.raster-u64le",
            "downstream": "application/vnd.aowis.raster-i64le",
        }
        snapshots = {}
        for layer, expected_mime in expected_mimes.items():
            mime, data = self.raster(first["id"], layer)
            self.assertEqual(mime, expected_mime)
            self.assertEqual(len(data), 4 * (4 if "f32" in mime else 8))
            snapshots[layer] = data
        self.assertEqual(struct.unpack("<4f", snapshots["elevation"]),
                         (1000.0, 999.0, 990.0, 989.0))
        self.assertEqual(snapshots["elevation"], snapshots["conditioned"])
        self.assertEqual(struct.unpack("<4f", snapshots["potential-fill-depth"]),
                         (0.0, 0.0, 0.0, 0.0))

        self.assertEqual(self.expect_json(400, "GET",
            f"/v1/jobs/{first['id']}/raster/elevation?x=0&y=0&width=0&height=1")["error"],
            "Invalid raster layer or window")
        self.expect_json(400, "GET", f"/v1/jobs/{first['id']}/raster/elevation?x=0")
        self.expect_json(400, "GET", f"/v1/jobs/{first['id']}/basins?limit=nonsense")
        basins = self.expect_json(200, "GET", f"/v1/jobs/{first['id']}/basins?offset=0&limit=5")
        self.assertIn("basins", basins)
        # A contributing-area threshold must be strictly positive. The
        # zero-threshold request is intentionally rejected by the service;
        # check that contract independently of the successful network query.
        invalid_threshold = self.expect_json(400, "GET",
            f"/v1/jobs/{first['id']}/network?min_upstream_area_km2=0")
        self.assertEqual(invalid_threshold["error"], "Invalid minimum contributing area")
        network = self.expect_json(200, "GET",
            f"/v1/jobs/{first['id']}/network?min_upstream_area_km2=0.000001")
        self.assertEqual(network["type"], "FeatureCollection")
        trace = self.expect_json(200, "GET", f"/v1/jobs/{first['id']}/trace?x=0&y=0")
        self.assertIn("type", trace)
        status, mime, mask = self.call("GET", f"/v1/jobs/{first['id']}/catchment?x=0&y=0")
        self.assertEqual((status, mime), (200, "application/vnd.aowis.catchment-u8"))
        self.assertEqual(len(mask), columns * rows)
        self.assertEqual(mask[0], 1)
        # Full-grid masks are also available via a bounded asynchronous path.
        # Both adapters must return bit-for-bit identical binary output.
        catchment_path = f"/v1/jobs/{first['id']}/catchment-tasks"
        self.expect_json(400, "POST", catchment_path, {"x": "0", "y": 0})
        self.expect_json(400, "POST", catchment_path, {"x": -1, "y": 0})
        submitted_catchment = self.expect_json(202, "POST", catchment_path,
                                               {"x": 0, "y": 0})
        catchment_task_path = catchment_path + "/" + submitted_catchment["task_id"]
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            catchment_state = self.expect_json(200, "GET", catchment_task_path)
            if catchment_state["state"] in ("completed", "failed", "canceled"):
                break
            time.sleep(0.025)
        self.assertEqual(catchment_state["state"], "completed", catchment_state)
        status, mime, async_mask = self.call("GET", catchment_task_path + "/mask")
        self.assertEqual((status, mime), (200, "application/vnd.aowis.catchment-u8"))
        self.assertEqual(async_mask, mask)
        self.assertEqual(self.expect_json(202, "DELETE", catchment_task_path)["state"],
                         "completed")
        self.expect_json(404, "GET", catchment_path + "/unknown")
        self.expect_json(400, "GET", catchment_task_path + "/outline")

        # The same catchment as a line to draw. From (0, 0), the highest cell,
        # nothing else drains; the lowest corner collects the last column or row.
        self.assertTrue(self.expect_json(200, "GET", "/status")["catchment_outlines"])
        self.expect_json(400, "POST", catchment_path, {"x": 0, "y": 0, "outline": 1})
        outlet = {"x": columns - 1, "y": rows - 1, "outline": True}
        outline_task = self.expect_json(202, "POST", catchment_path, outlet)
        self.assertTrue(outline_task["outline"])
        outline_path = catchment_path + "/" + outline_task["task_id"]
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            if self.expect_json(200, "GET", outline_path)["state"] == "completed":
                break
            time.sleep(0.025)
        outline = self.expect_json(200, "GET", outline_path + "/outline")
        exact = self.expect_json(200, "GET",
            f"/v1/jobs/{first['id']}/watershed?x={columns - 1}&y={rows - 1}")
        self.assertEqual(outline["geometry"]["type"], "Polygon")
        for name in ("contributing_cells", "contributing_area_m2", "touches_domain_boundary"):
            self.assertEqual(outline["properties"][name], exact["properties"][name])
        self.assertTrue(outline["properties"]["touches_domain_boundary"])
        self.assertEqual(outline["properties"]["tolerance_cells"], 0)
        exact_corners = [corner for polygon in exact["geometry"]["coordinates"]
                         for ring in polygon for corner in ring]
        for corner in outline["geometry"]["coordinates"][0]:
            self.assertTrue(any(abs(corner[0] - other[0]) < 1e-6 and
                                abs(corner[1] - other[1]) < 1e-6
                                for other in exact_corners), corner)
        self.expect_json(400, "GET", outline_path + "/mask")
        self.expect_json(404, "GET", catchment_path + "/unknown/outline")

        # A second independently computed job must give identical binary
        # products: no UUIDs, timing data or floating JSON key order involved.
        second = self.submit()
        self.assertEqual((columns, rows), (second["columns"], second["rows"]))
        for layer, expected in snapshots.items():
            self.assertEqual(self.raster(second["id"], layer)[1], expected, layer)
        self.assertEqual(len(self.expect_json(200, "GET", "/v1/jobs")["jobs"]), 2)

        rainfall = {
            "name": "HTTP contract fixture",
            "geometry": {"type": "Polygon", "coordinates": [[
                [8.0005, 50.0005], [8.0025, 50.0005],
                [8.0025, 50.0025], [8.0005, 50.0025], [8.0005, 50.0005],
            ]]},
            "depth_mm": 20, "duration_seconds": 3600,
            "effective_runoff_fraction": 0.5,
        }
        scenario = self.expect_json(201, "POST",
            f"/v1/jobs/{first['id']}/rainfall-scenarios", rainfall)
        self.assertGreater(scenario["effective_runoff_volume_m3"], 0)
        scenario_id = scenario["id"]
        scenario_path = f"/v1/jobs/{first['id']}/rainfall-scenarios/{scenario_id}"
        self.assertEqual(self.expect_json(200, "GET", scenario_path)["id"], scenario_id)
        runoff_path = scenario_path + "/runoff?x=0&y=0&width=2&height=2"
        status, mime, runoff = self.call("GET", runoff_path)
        self.assertEqual((status, mime), (200, "application/vnd.aowis.raster-f64le"))
        self.assertEqual(len(runoff), 32)
        self.assertTrue(all(value >= 0 for value in struct.unpack("<4d", runoff)))

        # The opt-in task endpoint must return without running the raster
        # calculation on the HTTP thread, and persist the same result type.
        task_path = f"/v1/jobs/{first['id']}/rainfall-scenario-tasks"
        self.expect_json(400, "POST", task_path, {"depth_mm": "bad"})
        submitted = self.expect_json(202, "POST", task_path, rainfall)
        task_id = submitted["task_id"]
        detail_path = task_path + "/" + task_id
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            async_state = self.expect_json(200, "GET", detail_path)
            if async_state["state"] in ("completed", "failed", "canceled"):
                break
            time.sleep(0.025)
        self.assertEqual(async_state["state"], "completed", async_state)
        async_scenario = async_state["scenario"]
        self.assertGreater(async_scenario["effective_runoff_volume_m3"], 0)
        async_id = async_scenario["id"]
        self.assertNotEqual(async_id, scenario_id)
        self.assertEqual(self.expect_json(200, "GET",
            f"/v1/jobs/{first['id']}/rainfall-scenarios/{async_id}")["id"], async_id)
        self.assertEqual(self.expect_json(202, "DELETE", detail_path)["state"], "completed")
        self.expect_json(404, "GET", task_path + "/unknown")

        # Derived redistribution is a disposable but persistent, content-
        # identified cache. A GET must not silently generate it; POST queues
        # the calculation. Repeated reads and post-restart reads must agree.
        redistribution_path = scenario_path + "/redistribution"
        missing_cache = self.expect_json(409, "GET", redistribution_path)
        self.assertIn("error", missing_cache)
        started = self.expect_json(202, "POST", redistribution_path)
        self.assertFalse(started["cache_ready"])
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            redistribution_status = self.expect_json(200, "GET", redistribution_path + "/status")
            if redistribution_status["state"] in ("completed", "failed", "canceled"):
                break
            time.sleep(0.025)
        self.assertEqual(redistribution_status["state"], "completed", redistribution_status)
        self.assertTrue(redistribution_status["cache_ready"])
        redistribution = self.expect_json(200, "GET", redistribution_path + "?offset=0&limit=50")
        self.assertTrue(redistribution["cache_hit"])
        self.assertAlmostEqual(redistribution["generated_runoff_m3"],
                               scenario["effective_runoff_volume_m3"],
                               delta=1e-7 * max(1, scenario["effective_runoff_volume_m3"]))
        self.assertLessEqual(abs(redistribution["mass_balance_error_m3"]),
                             1e-7 * max(1, redistribution["generated_runoff_m3"]))
        self.assertEqual(self.expect_json(200, "GET", redistribution_path + "?offset=0&limit=50"),
                         redistribution)

        # The next process must discover both jobs and the immutable scenario.
        # Interrupted artifact publication is covered by service recovery tests.
        self.stop_server()
        self.start_server()
        # Catchment tasks, unlike completed terrain analyses, are intentionally
        # transient across service restarts (and their spool is removed).
        self.expect_json(404, "GET", catchment_task_path)
        self.assertEqual(len(self.expect_json(200, "GET", "/v1/jobs")["jobs"]), 2)
        self.assertEqual(self.expect_json(200, "GET", scenario_path)["id"], scenario_id)
        for layer, expected in snapshots.items():
            self.assertEqual(self.raster(first["id"], layer)[1], expected, layer)
        self.assertEqual(self.call("GET", runoff_path)[2], runoff)
        self.assertEqual(self.expect_json(200, "GET", redistribution_path + "?offset=0&limit=50"),
                         redistribution)

    def await_storm(self, path, state):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            storm = self.expect_json(200, "GET", path)
            if storm["state"] != "calculating":
                self.assertEqual(storm["state"], state, storm)
                return storm
            time.sleep(0.05)
        self.fail("Storm calculation timed out")

    def test_saved_storms(self):
        self.map_server.native_shallow_pit = True
        self.assertIs(self.expect_json(200, "GET", "/status")["saved_storms"], True)
        manual = self.submit()["id"]
        area = {"type": "Polygon", "coordinates": [[
            [8.0, 50.0], [8.004, 50.0], [8.004, 50.004], [8.0, 50.004], [8.0, 50.0]]]}
        request = {"name": "Starkregen", "project_id": "network 1", "geometry": area,
                   "depth_mm": 20, "duration_seconds": 3600, "effective_runoff_fraction": 1}
        for bad in (b"{bad", b"[]", {}, {**request, "id": "mine"}, {**request, "name": " "},
                    {**request, "resolution_m": 30}, {**request, "depth_mm": "20"}):
            self.expect_json(400, "POST", "/v1/storms", bad)
        storm = self.expect_json(201, "POST", "/v1/storms", request)
        self.assertEqual((storm["state"], storm["error"], storm["calculation"], storm["result"]),
                         ("not_calculated", "", None, None))
        self.assertEqual(storm["grid_mode"], "native")
        path = "/v1/storms/" + storm["id"]
        missing = "/v1/storms/" + str(uuid.uuid4())
        for method, route in (("GET", missing), ("PATCH", missing), ("DELETE", missing),
                              ("POST", missing + "/duplicate"), ("POST", missing + "/calculation"),
                              ("DELETE", missing + "/calculation")):
            self.expect_json(404, method, route)
        self.expect_json(409, "DELETE", path + "/calculation")

        started = self.expect_json(202, "POST", path + "/calculation")
        self.assertEqual(started["state"], "calculating")
        ready = self.await_storm(path, "ready")
        result = ready["result"]
        self.assertTrue(result["depth_available"])
        self.assertEqual(self.expect_json(200, "POST", path + "/calculation"), ready)
        scenario = f"/v1/jobs/{result['job_id']}/rainfall-scenarios/{result['scenario_id']}"
        depth_path = scenario + "/inundation/depth?x=0&y=0&width=4&height=4"
        depth = self.call("GET", depth_path)
        self.assertEqual((depth[0], len(depth[2])), (200, 64))
        self.assertEqual(self.expect_json(200, "GET", scenario + "/inundation/status")["state"],
                         "completed")

        listed = self.expect_json(200, "GET", "/v1/storms?project_id=network%201")["storms"]
        self.assertEqual([entry["id"] for entry in listed], [storm["id"]])
        self.assertNotIn("geometry", listed[0])
        self.assertEqual(self.expect_json(200, "GET", "/v1/storms?project_id=x")["storms"], [])
        copy = self.expect_json(201, "POST", path + "/duplicate", {"name": "Copy"})
        self.assertEqual(copy["state"], "ready")
        edited = self.expect_json(200, "PATCH", path, {"depth_mm": 50})
        self.assertEqual(edited["state"], "outdated")
        self.assertEqual(edited["result"]["settings"]["depth_mm"], 20)

        # Kill the server in the middle of a calculation of other terrain.
        self.map_server.terrain_release = threading.Event()
        moved = {"type": "Polygon", "coordinates": [[
            [8.1, 50.0], [8.104, 50.0], [8.104, 50.004], [8.1, 50.0]]]}
        self.expect_json(200, "PATCH", path, {"geometry": moved})
        self.expect_json(202, "POST", path + "/calculation")
        while self.expect_json(200, "GET", path)["calculation"]["detail"] != "fetching-terrain":
            time.sleep(0.01)
        self.assertEqual(len(self.persisted_job_directories()), 3)
        self.process.kill()
        self.process.wait(timeout=5)
        self.map_server.terrain_release.set()
        self.stop_server()
        self.start_server()
        self.assertEqual(self.persisted_job_directories(), {manual, result["job_id"]})
        interrupted = self.expect_json(200, "GET", path)
        self.assertEqual(interrupted["state"], "failed")
        self.assertIn("stopped", interrupted["error"])
        self.assertTrue(interrupted["result"]["outdated"])
        self.await_verified(result["job_id"])
        self.assertEqual(self.call("GET", depth_path), depth)

        self.expect_json(202, "POST", path + "/calculation")
        self.await_storm(path, "ready")
        for route in (path, "/v1/storms/" + copy["id"]):
            self.assertIs(self.expect_json(200, "DELETE", route)["deleted"], True)
        self.assertEqual(self.call("GET", depth_path)[0], 409)
        self.assertEqual(self.persisted_job_directories(), {manual})
        self.assertEqual(self.expect_json(200, "GET", "/v1/storms")["storms"], [])

    def await_verified(self, job_id):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.expect_json(200, "GET", f"/v1/jobs/{job_id}")["artifact_verification"] != "pending":
                return
            time.sleep(0.05)
        self.fail("Restored analysis was not verified")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

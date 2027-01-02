"""End-to-end tests for Step 28: /api/datasets/{id}/histogram exact per-bin parity & error/corrupt/cap
gates, opt-in ?max=N tile scale parity & ETag sensitivity, ?v=<fp> immutable cache policy & reactor-inline
304, and headless Chrome sparkline brush, Play/Pause, contrast, AbortController, URL hash & 60 fps scrub."""
import concurrent.futures
import http.client
import importlib.util
import json
import math
import os
import pathlib
import re
import socket
import struct
import subprocess
import tempfile
import time
import urllib.parse

TESTS = pathlib.Path(__file__).resolve().parents[1]
E2E = pathlib.Path(__file__).resolve().parent
BIN = os.environ.get("GPSTILES_BIN", "build/gpstiles")
IS_SAN = os.environ.get("GPSTILES_SANITIZER", "") == "1"
IS_CI = os.environ.get("CI", "") == "true" or os.environ.get("GITHUB_ACTIONS", "") == "true"

ACCESS_LINE_RE = re.compile(
    r"^gpstiles access: ts=\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z "
    r"method=(GET|HEAD|OTHER) route=[a-z]+ dataset=[a-z0-9_-]+ status=\d{3} "
    r"bytes=\d+ dur_us=\d+ inline=[01]$"
)
VTAG_RE = re.compile(r"^[0-9a-f]{32}$")


def load(name, folder="oracle"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gpt = load("gpt_rules")
box_rules = load("box_rules")
tile_rules = load("tile_rules")
browser = load("browser", "e2e")


def gpstiles(*args):
    return subprocess.run([BIN, *(str(a) for a in args)], capture_output=True, text=True)


class Server:
    """Runs gpstiles serve on a free port while capturing stderr into a separate file."""

    def __init__(self, *files, timeout=5, extra_args=()):
        self.files = [str(f) for f in files]
        self.timeout = timeout
        self.extra_args = [str(a) for a in extra_args]
        self.proc = None
        self.err_dir = None
        self.err_path = None
        self.err_file = None
        self.port = None

    def __enter__(self):
        self.err_dir = tempfile.TemporaryDirectory()
        self.err_path = pathlib.Path(self.err_dir.name) / "serve.err"
        self.err_file = open(self.err_path, "wb")
        cmd = [BIN, "serve", "--port", "0", "--timeout", str(self.timeout), *self.extra_args, *self.files]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self.err_file, text=True)
        line = self.proc.stdout.readline().strip()
        assert line.startswith("gpstiles serve: http://127.0.0.1:"), f"bad startup: {line!r} err={self.stderr()}"
        self.port = int(line.rsplit(":", 1)[1].rstrip("/"))
        return self

    def stderr(self):
        self.err_file.flush()
        return self.err_path.read_text(encoding="utf-8", errors="replace")

    def get(self, path, method="GET", headers=None, timeout=15):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            conn.request(method, path, headers=headers or {})
            r = conn.getresponse()
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            return r.status, hdrs, r.read()
        finally:
            conn.close()

    def __exit__(self, exc_type, *_):
        err_text = ""
        rc = None
        if self.proc is not None:
            self.proc.terminate()
            try:
                rc = self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                rc = self.proc.wait(timeout=5)
        if self.err_file is not None:
            err_text = self.stderr()
            self.err_file.close()
        if self.err_dir is not None:
            self.err_dir.cleanup()
        if exc_type is None:
            assert rc != 66, f"TSan exit 66 on server shutdown: {err_text}"
            assert "ThreadSanitizer" not in err_text and "AddressSanitizer" not in err_text, err_text


def build_from_rows(tmp, name, rows, timed=True, step=None, v1=False):
    """rows: list of (lon, lat, ts) tuples. Returns Path to built .gpt/.gpt2."""
    csv_path = tmp / f"{name}.csv"
    pts_path = tmp / f"{name}.pts"
    ext = ".gpt" if v1 else ".gpt2"
    out_path = tmp / f"{name}{ext}"
    with open(csv_path, "w", encoding="utf-8") as f:
        f.write("lon,lat,ts\n")
        for lon, lat, ts in rows:
            f.write(f"{lon:.6f},{lat:.6f},{ts}\n")
    imp_args = ["import", "--skip", "1", "--lon-col", "1", "--lat-col", "2"]
    if timed:
        imp_args += ["--time-col", "3"]
    imp_args += ["-o", pts_path, csv_path]
    r = gpstiles(*imp_args)
    assert r.returncode == 0, f"import failed: {r.stderr}"
    bld_args = ["build"]
    if timed and step is not None:
        bld_args += ["--time-step", str(step)]
    bld_args += ["-o", out_path, pts_path]
    r = gpstiles(*bld_args)
    assert r.returncode == 0, f"build failed: {r.stderr}"
    return out_path


def oracle_histogram(rows, bbox, t_epoch, t_step, max_bucket, wm_bits, req_bins):
    """Independent Python integer-math histogram oracle over raw (lon, lat, ts) rows."""
    w, s, e, n = bbox
    x0, y0 = box_rules.world_x(w), box_rules.world_y(n)
    x1, y1 = box_rules.world_x(e), box_rules.world_y(s)
    req_levels = {64: 6, 128: 7, 256: 8}[req_bins]
    depth = min(req_levels, wm_bits)
    shift = wm_bits - depth
    bin_buckets = 1 << shift
    active_bins = (max_bucket >> shift) + 1
    counts = [0] * req_bins
    total = 0
    for lon, lat, ts in rows:
        wx = 0 if lon == 180.0 else box_rules.world_x(lon)
        wy = box_rules.world_y(lat)
        if x0 <= wx <= x1 and y0 <= wy <= y1:
            bkt = (ts - t_epoch) // t_step
            counts[bkt >> shift] += 1
            total += 1
    return {
        "requested_bins": req_bins,
        "bins": req_bins,
        "active_bins": active_bins,
        "t_epoch": t_epoch,
        "t_step": t_step,
        "t_max": t_epoch + max_bucket * t_step,
        "max_bucket": max_bucket,
        "bin_buckets": bin_buckets,
        "bin_seconds": bin_buckets * t_step,
        "total": total,
        "counts": counts,
    }


def tile_center_lonlat(z, fx, fy):
    """Converts fractional Web Mercator tile coordinates (fx, fy) at zoom z to (lon, lat)."""
    n = 2 ** z
    lon = (fx / n) * 360.0 - 180.0
    lat = math.degrees(math.atan(math.sinh(math.pi * (1.0 - 2.0 * fy / n))))
    return lon, lat


def parse_metrics(text):
    out = {}
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        k, v = line.rsplit(" ", 1)
        out[k] = float(v)
    return out


def test_histogram_http_parity_errors_corruption_metrics_and_shared_cap():
    """catches: /api/datasets/{id}/histogram per-bin mismatch vs CSV oracle, total != sum(counts) != /count, bad bins/t0/untimed accepted, missing ETag/304/HEAD, corrupt/mutated WM not latching 500 + no-store across /count, missing route=histogram in /metrics or --access-log, or bypassing the limit that it shares with /count: three quarters of the workers, 6 of 8 here (steps 28 and 52)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # Skewed 101-bucket timed dataset (max_bucket = 100, wm_bits = 7, t_step = 60):
        # bins=64 -> 51 active bins (bin_buckets=2, last bin partial), bins=128/256 -> 101 active bins!
        epoch = 1704067200
        step = 60
        rows = []
        for bkt in range(101):
            # Skewed count per bucket so any bit-swap or off-by-one fails immediately.
            cnt = 5 + ((bkt * 7) % 29)
            for k in range(cnt):
                if (bkt + k) % 3 == 0:
                    # Inside Beijing box (116.25..116.50, 39.80..40.00)
                    lon = 116.26 + ((bkt * 13 + k * 3) % 200) * 0.001
                    lat = 39.81 + ((bkt * 5 + k * 7) % 180) * 0.001
                else:
                    # Outside Beijing box (near Shanghai)
                    lon = 121.40 + ((bkt + k) % 100) * 0.001
                    lat = 31.15 + ((bkt * 3 + k) % 100) * 0.001
                rows.append((lon, lat, epoch + bkt * step))

        # Include a +180.0 antimeridian point (DESIGN §9.4 maps lon=+180 to x=0 -> inside west-edge box, not east-edge).
        rows.append((180.0, 10.0, epoch + 50 * step))

        timed_f = build_from_rows(tmp, "skew", rows, timed=True, step=step)
        plain_f = build_from_rows(tmp, "plain", rows[:100], timed=False, v1=True)
        # Single-bucket negative pre-1970 dataset (ts = -2208546000, max_bucket = 0).
        neg_rows = [(116.35, 39.90, -2208546000), (116.36, 39.91, -2208546000), (116.37, 39.92, -2208546000)]
        neg_f = build_from_rows(tmp, "neg-single", neg_rows, timed=True, step=60)

        # Separate copy for WM corruption test and separate copy for post-open mutation test.
        corrupt_f = tmp / "badwm.gpt2"
        mut_f = tmp / "mutwm.gpt2"
        raw_bytes = bytearray(timed_f.read_bytes())
        mut_f.write_bytes(raw_bytes)
        wm_off = struct.unpack_from("<Q", raw_bytes, 344)[0]
        # Build a clean copy first (corrupt AFTER server opens so startup succeeds and runtime catches it).
        corrupt_f.write_bytes(raw_bytes)

        with Server(timed_f, plain_f, neg_f, corrupt_f, mut_f, extra_args=["--access-log"]) as srv:
            # 1. Exact 3-way parity across world, Beijing partial, and empty boxes x bins=64, 128, 256.
            boxes = [
                (-180.0, -85.0, 180.0, 85.0),
                (116.25, 39.80, 116.50, 40.00),
                (-180.0, 9.0, -179.0, 11.0),   # west-edge box catches +180.0 point mapped to x=0
                (179.0, 9.0, 180.0, 11.0),     # east-edge box must NOT include +180.0 point
                (-10.0, -10.0, -9.0, -9.0),
            ]
            for bbox in boxes:
                bstr = f"{bbox[0]},{bbox[1]},{bbox[2]},{bbox[3]}"
                st_c, _, body_c = srv.get(f"/api/datasets/skew/count?bbox={bstr}")
                assert st_c == 200
                want_cnt = json.loads(body_c)["count"]
                for req_bins in (64, 128, 256):
                    path = f"/api/datasets/skew/histogram?bbox={bstr}&bins={req_bins}"
                    st, hdrs, body = srv.get(path)
                    assert st == 200, (path, st, body)
                    assert hdrs.get("content-type") == "application/json", hdrs
                    assert hdrs.get("cache-control") == "private, no-cache", hdrs
                    etag = hdrs.get("etag")
                    assert etag and etag.startswith('"') and etag.endswith('"'), hdrs
                    doc = json.loads(body)
                    want = oracle_histogram(rows, bbox, epoch, step, 100, 7, req_bins)
                    want["id"] = "skew"
                    assert doc == want, (path, doc, want)
                    assert doc["total"] == sum(doc["counts"]) == want_cnt

                    # HEAD, If-None-Match exact & *, non-matching -> 200.
                    st_h, hdrs_h, body_h = srv.get(path, method="HEAD")
                    assert st_h == 200 and body_h == b"" and int(hdrs_h["content-length"]) == len(body)
                    st_304, hdrs_304, body_304 = srv.get(path, headers={"If-None-Match": etag})
                    assert st_304 == 304 and body_304 == b"" and hdrs_304.get("etag") == etag
                    st_star, _, body_star = srv.get(path, headers={"If-None-Match": "*"})
                    assert st_star == 304 and body_star == b""
                    st_200, _, _ = srv.get(path, headers={"If-None-Match": '"different-etag"'})
                    assert st_200 == 200

            # 2. Pre-1970 single-bucket dataset -> exact power-of-two length (64/128/256), active_bins=1, negative t_epoch == t_max.
            for req_bins in (64, 128, 256):
                st, _, body = srv.get(f"/api/datasets/neg-single/histogram?bbox=-180,-85,180,85&bins={req_bins}")
                assert st == 200, (st, body)
                doc = json.loads(body)
                assert doc["bins"] == req_bins and doc["active_bins"] == 1 and len(doc["counts"]) == req_bins
                assert doc["total"] == 3 and doc["counts"][0] == 3 and all(c == 0 for c in doc["counts"][1:])
                assert doc["t_epoch"] == -2208546000 and doc["t_max"] == -2208546000

            # 3. Error matrix (400 / 404 / 405), including %ZZ / %00 bad escapes and trailing &.
            bad_400 = [
                "/api/datasets/skew/histogram?bbox=0,0,1,1",
                "/api/datasets/skew/histogram?bins=64",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=0",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=32",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=65",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=512",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=064",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=+64",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=%ZZ",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64%00",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64&bins=64",
                f"/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64&t0={epoch}&t1={epoch + 60}",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64&limit=10",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64&foo=bar",
                "/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64&",
                "/api/datasets/skew/count?bbox=0,0,1,1&",
                "/api/datasets/skew/export.csv?bbox=0,0,1,1&",
                "/api/datasets/plain/histogram?bbox=0,0,1,1&bins=64",
            ]
            for url in bad_400:
                st, _, _ = srv.get(url)
                assert st == 400, (url, st)
            assert srv.get("/api/datasets/ghost/histogram?bbox=0,0,1,1&bins=64")[0] == 404
            st_m, hdrs_m, _ = srv.get("/api/datasets/skew/histogram?bbox=0,0,1,1&bins=64", method="POST")
            assert st_m == 405 and hdrs_m.get("allow") == "GET, HEAD", (st_m, hdrs_m)

            # 4. Corrupt WM data chunk in-place -> /histogram returns 500 + no-store AND latches dataset
            #    corrupt so subsequent /count also fails closed with 500 + no-store!
            with open(corrupt_f, "r+b") as f:
                f.seek(wm_off + 192 + 12)
                orig = f.read(1)
                f.seek(wm_off + 192 + 12)
                f.write(bytes([orig[0] ^ 0xFF]))
            st_bad, hdrs_bad, _ = srv.get("/api/datasets/badwm/histogram?bbox=-180,-85,180,85&bins=64")
            assert st_bad == 500 and hdrs_bad.get("cache-control") == "no-store", (st_bad, hdrs_bad)
            st_cnt_latched, hdrs_cl, _ = srv.get("/api/datasets/badwm/count?bbox=-180,-85,180,85")
            assert st_cnt_latched == 500 and hdrs_cl.get("cache-control") == "no-store", (st_cnt_latched, hdrs_cl)

            # 5. Post-open file mutation (append byte -> size changes) -> /histogram returns 500 + no-store!
            with open(mut_f, "ab") as f:
                f.write(b"\x00")
            st_mut, hdrs_mut, _ = srv.get("/api/datasets/mutwm/histogram?bbox=-180,-85,180,85&bins=64")
            assert st_mut == 500 and hdrs_mut.get("cache-control") == "no-store", (st_mut, hdrs_mut)

            # 6. Shared 6-of-8 count-pool cap: flood with 8 HISTOGRAM-ONLY clients (zero /count clients!)
            #    on a heavy dataset so pool="count" MUST be observed >= 1 (proves /histogram actually enters
            #    the capped count pool, NOT ordinary tile workers!) and NEVER exceeds 6 while tiles stay 200.
            heavy_rows = [
                (116.10 + ((i * 73) % 500) * 0.001, 39.70 + ((i * 151 + i // 500) % 400) * 0.001, epoch + (i % 101) * step)
                for i in range(60000)
            ]
            heavy_f = build_from_rows(tmp, "heavy", heavy_rows, timed=True, step=step)
            with Server(heavy_f, extra_args=("--workers", 8)) as hsrv:  # 6 of 8 may count
                stop = False

                def hist_only_flooder():
                    ok = 0
                    conn = http.client.HTTPConnection("127.0.0.1", hsrv.port, timeout=10)
                    # Thin sliver forces many Z-order edge intervals so each /histogram occupies a count worker briefly.
                    url = "/api/datasets/heavy/histogram?bbox=116.10,39.850,116.60,39.865&bins=256"
                    try:
                        while not stop:
                            conn.request("GET", url)
                            r = conn.getresponse()
                            _ = r.read()
                            if r.status == 200:
                                ok += 1
                    except Exception:
                        pass
                    finally:
                        conn.close()
                    return ok

                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                    futs = [ex.submit(hist_only_flooder) for _ in range(8)]
                    max_count_busy = 0.0
                    try:
                        deadline = time.monotonic() + 3.0
                        polls = 0
                        while time.monotonic() < deadline and (polls < 30 or max_count_busy == 0.0):
                            st_met, _, body_met = hsrv.get("/metrics")
                            assert st_met == 200
                            m_h = parse_metrics(body_met.decode("utf-8"))
                            busy = m_h.get('gpstiles_workers_busy{pool="count"}', -1.0)
                            assert 0.0 <= busy <= 6.0, f"histogram exceeded count pool cap: {busy}"
                            max_count_busy = max(max_count_busy, busy)
                            if polls % 5 == 0:
                                st_t, _, body_t = hsrv.get("/tiles/heavy/0/0/0.png")
                                assert st_t == 200 and body_t.startswith(b"\x89PNG\r\n\x1a\n")
                            polls += 1
                    finally:
                        stop = True
                    assert sum(f.result(timeout=10) for f in futs) >= 16
                    assert max_count_busy >= 1.0, f"histogram-only flood never occupied pool='count' (max={max_count_busy})"

            # 7. Verify /metrics and --access-log expose route="histogram".
            st_met, _, body_met = srv.get("/metrics")
            assert st_met == 200
            m = parse_metrics(body_met.decode("utf-8"))
            assert m.get('gpstiles_http_requests_total{route="histogram",code="200"}', 0.0) >= 9.0, m
            assert m.get('gpstiles_http_requests_total{route="histogram",code="304"}', 0.0) >= 9.0, m
            assert m.get('gpstiles_http_requests_total{route="histogram",code="500"}', 0.0) >= 2.0, m
            assert m.get('gpstiles_http_request_duration_seconds_count{route="histogram"}', 0.0) >= 20.0, m
            assert m.get('gpstiles_dataset_corrupt{dataset="badwm"}', 0.0) == 1.0, m
            assert m.get('gpstiles_dataset_mutated{dataset="mutwm"}', 0.0) == 1.0, m

            # Wait briefly for async logger thread to flush access lines.
            deadline = time.monotonic() + 3.0
            lines = []
            while time.monotonic() < deadline:
                lines = [ln for ln in srv.stderr().splitlines() if ln.startswith("gpstiles access:")]
                if any("route=histogram" in ln for ln in lines):
                    break
                time.sleep(0.05)
            hist_lines = [ln for ln in lines if "route=histogram" in ln]
            assert hist_lines and all(ACCESS_LINE_RE.match(ln) for ln in hist_lines), hist_lines[:5]


def test_tile_max_scale_pixel_parity_etag_and_error_matrix():
    """catches: ?max=N ignored or miscolored on v1 .gpt, untimed .gpt2, or timed .gpt2, ?max=N missing from ETag (including empty tiles or max == header_max), or invalid ?max= / unknown query params like ?mx=5 accepted (step 28)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # Put known pixel counts (1, 5, 18, 40) inside Beijing tile 10/843/388 across 2 hourly buckets.
        epoch = 1704067200
        step = 3600
        # Exact world coordinates for pixel (px, py) inside tile 10/843/388:
        # wx = ((843 * 256 + px) << 14) + 100, wy = ((388 * 256 + py) << 14) + 100.
        def pixel_lonlat(px, py):
            wx = ((843 * 256 + px) << 14) + 4096
            wy = ((388 * 256 + py) << 14) + 4096
            lon = (wx / float(1 << 32)) * 360.0 - 180.0
            lat = math.degrees(math.atan(math.sinh(math.pi * (1.0 - 2.0 * wy / float(1 << 32)))))
            return lon, lat

        spec = [(10, 10, 1), (40, 50, 5), (120, 130, 18), (200, 220, 40)]
        rows = []
        codes_all = []
        codes_b0 = []
        for px, py, cnt in spec:
            lon, lat = pixel_lonlat(px, py)
            c = gpt.code_of(box_rules.world_x(lon), box_rules.world_y(lat))
            for k in range(cnt):
                bkt = k & 1
                rows.append((lon, lat, epoch + bkt * step))
                codes_all.append(c)
                if bkt == 0:
                    codes_b0.append(c)

        v1_f = build_from_rows(tmp, "m-v1", rows, timed=False, v1=True)
        u2_f = build_from_rows(tmp, "m-u2", rows, timed=False, v1=False)
        t2_f = build_from_rows(tmp, "m-t2", rows, timed=True, step=step, v1=False)

        want_px_all = tile_rules.pixel_counts(codes_all, 10, 843, 388, gpt.x_of, gpt.y_of)
        want_px_b0 = tile_rules.pixel_counts(codes_b0, 10, 843, 388, gpt.x_of, gpt.y_of)
        assert sum(want_px_all.values()) == 64 and sum(want_px_b0.values()) == 33

        def check_png_exact(png_bytes, expected_counts, max_scale):
            w, h, grid = tile_rules.decode_png(png_bytes)
            assert (w, h) == (256, 256)
            for py in range(256):
                row = grid[py]
                for px in range(256):
                    want_rgba = tile_rules.color(expected_counts.get((px, py), 0), max_scale)
                    if row[px] != want_rgba:
                        raise AssertionError(f"pixel ({px},{py}) got {row[px]} != want {want_rgba} (max={max_scale})")

        with Server(v1_f, u2_f, t2_f, extra_args=["--access-log"]) as srv:
            # 1. Exact decoded RGBA pixel parity across all 3 formats & scales.
            for ds_id in ("m-v1", "m-u2", "m-t2"):
                meta = json.loads(srv.get(f"/api/datasets/{ds_id}")[2])
                hdr_max = meta["max_pixel"][10]
                assert hdr_max == 40
                etags = {}
                for label, q, eff in [
                    ("default", "", hdr_max),
                    ("eq_hdr", f"?max={hdr_max}", hdr_max),
                    ("max1", "?max=1", 1),
                    ("sat10", "?max=10", 10),
                    ("big10k", "?max=10000", 10000),
                    ("u64max", "?max=18446744073709551615", (1 << 64) - 1),
                ]:
                    st, hdrs, body = srv.get(f"/tiles/{ds_id}/10/843/388.png{q}")
                    assert st == 200 and int(hdrs["x-points"]) == 64, (ds_id, label, st)
                    check_png_exact(body, want_px_all, eff)
                    etags[label] = hdrs["etag"]
                # Every distinct scale (AND explicit max == header_max vs omitted!) has a distinct ETag.
                assert len(set(etags.values())) == len(etags), (ds_id, etags)

                # Cross-max conditional caching MUST return 200 (never falsely 304 across scales!).
                st_xm, h_xm, b_xm = srv.get(
                    f"/tiles/{ds_id}/10/843/388.png?max=10",
                    headers={"If-None-Match": etags["max1"]},
                )
                assert st_xm == 200 and h_xm["etag"] == etags["sat10"] and b_xm.startswith(b"\x89PNG")
                st_xh, h_xh, _ = srv.get(
                    f"/tiles/{ds_id}/10/843/388.png?max={hdr_max}",
                    headers={"If-None-Match": etags["default"]},
                )
                assert st_xh == 200 and h_xh["etag"] == etags["eq_hdr"]

                # Empty tile 10/0/0.png must also have distinct ETags for ?max=1 vs ?max=10!
                st_e1, h_e1, b_e1 = srv.get(f"/tiles/{ds_id}/10/0/0.png?max=1")
                st_e2, h_e2, b_e2 = srv.get(f"/tiles/{ds_id}/10/0/0.png?max=10")
                assert st_e1 == 200 and st_e2 == 200 and b_e1 == b_e2
                assert h_e1["etag"] != h_e2["etag"], (ds_id, h_e1["etag"], h_e2["etag"])
                st_ex, _, _ = srv.get(f"/tiles/{ds_id}/10/0/0.png?max=10", headers={"If-None-Match": h_e1["etag"]})
                assert st_ex == 200

            # 2. Timed tile + ?max=5 exact RGBA pixel parity (bucket 0 only, 33 pts).
            st_tm, h_tm, b_tm = srv.get(f"/tiles/m-t2/10/843/388.png?t0={epoch}&t1={epoch}&max=5")
            assert st_tm == 200 and int(h_tm["x-points"]) == 33
            check_png_exact(b_tm, want_px_b0, 5)

            # 3. Invalid ?max=, bad %-escapes, and unknown query params -> 400.
            bad_urls = [
                "/tiles/m-t2/10/843/388.png?max=0",
                "/tiles/m-t2/10/843/388.png?max=-1",
                "/tiles/m-t2/10/843/388.png?max=+5",
                "/tiles/m-t2/10/843/388.png?max=05",
                "/tiles/m-t2/10/843/388.png?max=1.5",
                "/tiles/m-t2/10/843/388.png?max=%ZZ",
                "/tiles/m-t2/10/843/388.png?max=10%00",
                "/tiles/m-t2/10/843/388.png?max=18446744073709551616",
                "/tiles/m-t2/10/843/388.png?max=",
                "/tiles/m-t2/10/843/388.png?max=1&max=2",
                "/tiles/m-t2/10/843/388.png?mx=5",
                "/tiles/m-t2/10/843/388.png?foo=bar",
                "/tiles/m-t2/10/843/388.png?max=5&",
                "/tiles/m-v1/10/843/388.png?max=0",
                "/tiles/m-v1/10/843/388.png?mx=5",
            ]
            for url in bad_urls:
                st, _, _ = srv.get(url)
                assert st == 400, (url, st)


def test_tile_vtag_immutable_cache_inline304_corrupt_and_rotation():
    """catches: missing/malformed v on .gpt2 or v leaked on v1 .gpt, matching ?v=<fp> missing immutable on 200/304/inline-304/HEAD, mismatched/v=1/absent leaking immutable, corrupt/mutated .gpt2 returning 304/immutable instead of 500 + no-store, or rebuilt dataset reusing old v (step 28)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        epoch = 1704067200
        rows = [(116.30 + (i % 50) * 0.002, 39.88 + (i // 50) * 0.002, epoch + (i % 20) * 60) for i in range(500)]
        v1_f = build_from_rows(tmp, "v-plain", rows, timed=False, v1=True)
        t2_f = build_from_rows(tmp, "v-timed", rows, timed=True, step=60, v1=False)
        corrupt_f = tmp / "v-corrupt.gpt2"
        corrupt_f.write_bytes(t2_f.read_bytes())

        with Server(v1_f, t2_f, corrupt_f, extra_args=["--access-log"]) as srv:
            # 1. /api/datasets & /api/datasets/{id} emit 32-hex v on .gpt2 only, omit on v1 .gpt.
            all_ds = {d["id"]: d for d in json.loads(srv.get("/api/datasets")[2])["datasets"]}
            assert "v" not in all_ds["v-plain"], all_ds["v-plain"]
            assert "v" in all_ds["v-timed"] and VTAG_RE.match(all_ds["v-timed"]["v"]), all_ds["v-timed"]
            vtag = all_ds["v-timed"]["v"]
            single = json.loads(srv.get("/api/datasets/v-timed")[2])
            assert single["v"] == vtag
            assert "v" not in json.loads(srv.get("/api/datasets/v-plain")[2])

            # 2. Matching ?v=<fp> on healthy .gpt2 -> private immutable on 200, HEAD, HEAD 304, and reactor-inline 304!
            immut = "private, max-age=31536000, immutable"
            for q in (f"?v={vtag}", f"?t0={epoch}&t1={epoch + 600}&max=5&v={vtag}"):
                url = f"/tiles/v-timed/10/843/388.png{q}"
                st, h, body = srv.get(url)
                assert st == 200 and h.get("cache-control") == immut, (url, st, h)
                etag = h["etag"]
                st_hd, h_hd, b_hd = srv.get(url, method="HEAD")
                assert st_hd == 200 and b_hd == b"" and h_hd.get("cache-control") == immut
                assert int(h_hd["content-length"]) == len(body)
                st_hd304, h_hd304, b_hd304 = srv.get(url, method="HEAD", headers={"If-None-Match": etag})
                assert st_hd304 == 304 and b_hd304 == b"" and h_hd304.get("cache-control") == immut
                st_304, h_304, b_304 = srv.get(url, headers={"If-None-Match": etag})
                assert st_304 == 304 and b_304 == b"" and h_304.get("cache-control") == immut, (url, st_304, h_304)
                # Second warm 304 must hit reactor-inline path (inline=1).
                st_304b, h_304b, _ = srv.get(url, headers={"If-None-Match": etag})
                assert st_304b == 304 and h_304b.get("cache-control") == immut

            # Verify --access-log recorded inline=1 on the immutable 304!
            deadline = time.monotonic() + 3.0
            found_inline = False
            while time.monotonic() < deadline:
                for ln in srv.stderr().splitlines():
                    if "route=tile dataset=v-timed status=304" in ln and "inline=1" in ln:
                        assert ACCESS_LINE_RE.match(ln), ln
                        found_inline = True
                        break
                if found_inline:
                    break
                time.sleep(0.05)
            assert found_inline, f"expected inline=1 304 in access log:\n{srv.stderr()}"

            # 3. Mismatched ?v=1 / ?v=000... / omitted ?v / v1 .gpt -> private, no-cache!
            for url in (
                "/tiles/v-timed/10/843/388.png",
                "/tiles/v-timed/10/843/388.png?v=1",
                f"/tiles/v-timed/10/843/388.png?v={'0' * 32}",
                "/tiles/v-plain/10/843/388.png",
                "/tiles/v-plain/10/843/388.png?v=1",
            ):
                st, h, _ = srv.get(url)
                assert st == 200 and h.get("cache-control") == "private, no-cache", (url, st, h)
                st3, h3, _ = srv.get(url, headers={"If-None-Match": h["etag"]})
                assert st3 == 304 and h3.get("cache-control") == "private, no-cache", (url, st3, h3)

            # 4. Malformed ?v= (incl. %ZZ / %00 bad escapes) -> 400.
            for bad_v in ("", "a" * 33, "bad.dot", "a%20b", "a%ZZb", "abc%00"):
                st, _, _ = srv.get(f"/tiles/v-timed/0/0/0.png?v={bad_v}")
                assert st == 400, (bad_v, st)
            assert srv.get("/tiles/v-timed/0/0/0.png?v=1&v=2")[0] == 400

            # 5. Corrupt/mutated .gpt2 with matching ?v=<fp> + valid If-None-Match -> 500 + no-store!
            v_corrupt = all_ds["v-corrupt"]["v"]
            st_ok, h_ok, _ = srv.get(f"/tiles/v-corrupt/0/0/0.png?v={v_corrupt}")
            assert st_ok == 200 and h_ok.get("cache-control") == immut
            # Mutate file on disk (append byte) -> MUST return 500 + no-store, NEVER 304 or immutable!
            with open(corrupt_f, "ab") as f:
                f.write(b"\xFF")
            st_fail, h_fail, _ = srv.get(
                f"/tiles/v-corrupt/0/0/0.png?v={v_corrupt}",
                headers={"If-None-Match": h_ok["etag"]},
            )
            assert st_fail == 500 and h_fail.get("cache-control") == "no-store", (st_fail, h_fail)

        # 6. Rebuilt dataset with 1 changed point rotates `v`; old `?v=<old>` gets private, no-cache.
        rows2 = list(rows)
        rows2[0] = (116.305, 39.885, epoch + 120)
        t2_rebuilt = build_from_rows(tmp, "v-timed", rows2, timed=True, step=60, v1=False)
        with Server(t2_rebuilt) as srv2:
            vtag2 = json.loads(srv2.get("/api/datasets/v-timed")[2])["v"]
            assert VTAG_RE.match(vtag2) and vtag2 != vtag
            st_old, h_old, _ = srv2.get(f"/tiles/v-timed/10/843/388.png?v={vtag}")
            assert st_old == 200 and h_old.get("cache-control") == "private, no-cache", (st_old, h_old)
            st_new, h_new, _ = srv2.get(f"/tiles/v-timed/10/843/388.png?v={vtag2}")
            assert st_new == 200 and h_new.get("cache-control") == immut, (st_new, h_new)


def test_chrome_sparkline_brush_play_contrast_abort_and_url_hash():
    """catches: sparkline canvas blank, drag-to-brush / drag-window / Play-Pause broken, opt-in contrast default-on or out of sync with legend / ?max=N / &contrast=1, stale /count not aborted via AbortController, failed tile blanking prior image, or URL hash (incl. negative pre-1970 timestamps) failing to restore exact view (step 28)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # 16 hourly buckets in Beijing tile 10/843/388 with strongly varying counts per bucket.
        epoch = 1704067200
        step = 3600
        rows = []
        bucket_counts = [10, 20, 40, 80, 120, 60, 30, 15, 25, 50, 100, 150, 90, 45, 20, 10]
        for b, cnt in enumerate(bucket_counts):
            for k in range(cnt):
                lon = 116.30 + (k / float(cnt)) * 0.12
                lat = 39.88 + (b % 4) * 0.015 + (k % 10) * 0.0005
                rows.append((lon, lat, epoch + b * step))
        total_pts = sum(bucket_counts)

        plain_f = build_from_rows(tmp, "u-plain", rows[:200], timed=False, v1=True)
        timed_f = build_from_rows(tmp, "u-timed", rows, timed=True, step=step)

        # Multi-bucket pre-1970 dataset (1950 timestamps: -631152000 + b * 3600, 8 buckets).
        neg_epoch = -631152000
        neg_rows = []
        for b in range(8):
            for k in range((b + 1) * 10):
                neg_rows.append((116.32 + (k % 20) * 0.003, 39.89 + (b * 0.005), neg_epoch + b * step))
        neg_f = build_from_rows(tmp, "u-neg", neg_rows, timed=True, step=step)

        loaded = """(() => { const t = [...document.querySelectorAll("#map .heat-tile")];
          return t.length > 0 && t.every((i) => i.look); })()"""

        with Server(plain_f, timed_f, neg_f) as srv, browser.Browser(1200, 800) as chrome:
            # 1. Untimed v1 .gpt: #time-section hidden, bare 4-part hash (no ?t0 or contrast).
            chrome.open(f"http://127.0.0.1:{srv.port}/#u-plain/10/39.90/116.36")
            chrome.wait(loaded)
            chrome.wait("document.getElementById('in-view').textContent === '200'")
            assert chrome.js("document.getElementById('time-section').hidden") is True
            assert "?" not in chrome.js("location.hash"), chrome.js("location.hash")

            # 2. Switch to timed .gpt2: sparkline canvas has drawn non-transparent pixels, contrast OFF by default.
            chrome.click('#switch button[data-id="u-timed"]')
            chrome.wait(f"!document.getElementById('time-section').hidden && document.getElementById('in-view').textContent === '{total_pts:,}'")
            chrome.wait(loaded)
            chrome.wait("""(() => {
                const c = document.getElementById('time-spark');
                const d = c.getContext('2d').getImageData(0, 0, c.width, c.height).data;
                let nz = 0; for (let i = 3; i < d.length; i += 4) if (d[i] > 0) nz++;
                return nz > 100;
            })()""")
            assert chrome.js("document.getElementById('time-contrast').checked") is False
            assert "?" not in chrome.js("location.hash"), chrome.js("location.hash")

            # 3. Drag-to-brush on #time-spark-wrap (from 15% to 45% width): updates from/to & #in-view & hash.
            rect = chrome.js("""(() => {
                const r = document.getElementById('time-spark-wrap').getBoundingClientRect();
                return [r.left, r.top, r.width, r.height];
            })()""")
            lx, ty, rw, rh = rect
            cy = ty + rh / 2.0
            chrome.drag((lx + rw * 0.15, cy), (lx + rw * 0.45, cy), steps=6)
            chrome.wait("location.hash.includes('?t0=')")
            f0 = int(chrome.js("document.getElementById('time-from').value"))
            t0_idx = int(chrome.js("document.getElementById('time-to').value"))
            assert 0 < f0 < t0_idx < 15, (f0, t0_idx)
            want_brush_cnt = sum(bucket_counts[f0:t0_idx + 1])
            chrome.wait(f"document.getElementById('in-view').textContent === '{want_brush_cnt:,}'")
            brush_span = t0_idx - f0

            # 4. Width-preserving drag-window scrub: drag from midpoint of active brush rightward by 30%.
            mid_frac = ((f0 + t0_idx + 1) / 2.0) / 16.0
            chrome.drag((lx + rw * mid_frac, cy), (lx + rw * min(0.95, mid_frac + 0.30), cy), steps=6)
            chrome.wait(f"Number(document.getElementById('time-from').value) > {f0}")
            f1 = int(chrome.js("document.getElementById('time-from').value"))
            t1_idx = int(chrome.js("document.getElementById('time-to').value"))
            assert t1_idx - f1 == brush_span, f"width changed: {f0}..{t0_idx} -> {f1}..{t1_idx}"

            # 5. Play/Pause: pace tile fetches slightly so Play cannot finish 13 buckets before Pause,
            #    confirm window advances >= 4 buckets, click Pause, and assert paused_to < 15 (genuinely paused mid-run!).
            chrome.js("""(() => {
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '0'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '2'; b.dispatchEvent(new Event('change', {bubbles: true}));
                window.__origFetchPause = window.fetch.bind(window);
                window.fetch = (url, opts) => new Promise((res, rej) => {
                    setTimeout(() => window.__origFetchPause(url, opts).then(res, rej), 35);
                });
            })()""")
            chrome.wait("document.getElementById('time-from').value === '0' && document.getElementById('time-to').value === '2' && upToDate()")
            chrome.click("#time-play")  # from now on the controls show the time of the picture
            chrome.wait("Number(document.getElementById('time-to').value) >= 4")
            chrome.click("#time-play")
            chrome.wait("document.getElementById('time-play').textContent === 'Play'")
            paused_to = int(chrome.js("document.getElementById('time-to').value"))
            assert 4 <= paused_to < 15, f"Play was not paused mid-run (paused_to={paused_to})"
            time.sleep(0.25)
            assert int(chrome.js("document.getElementById('time-to').value")) == paused_to
            chrome.js("window.fetch = window.__origFetchPause; delete window.__origFetchPause;")

            # 6. Opt-in "Scale to window" (#time-contrast): other colors, #legend-max and &contrast=1, and no request at all.
            #    Ensure window is narrow (buckets 2..4 -> width 3 of 16) so scaled max < raw max!
            chrome.js("""(() => {
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '2'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '4'; b.dispatchEvent(new Event('change', {bubbles: true}));
            })()""")
            chrome.wait(f"document.getElementById('in-view').textContent === '{sum(bucket_counts[2:5]):,}'")
            most = next(d for d in json.loads(srv.get("/api/datasets")[2])["datasets"] if d["id"] == "u-timed")["max_pixel"][chrome.js("map.getZoom()")]
            scaled_val = round(most * 3 / 16)
            assert chrome.js("document.getElementById('legend-max').textContent") == f"{most:,}" and scaled_val < most, (most, scaled_val)
            before = chrome.js("performance.getEntriesByType('resource').filter((e) => e.name.includes('/tiles/u-timed/')).length")
            looks = "[...new Set([...document.querySelectorAll('#map .heat-tile')].map((t) => t.look))]"
            chrome.wait(f"{looks}.length === 1 && {looks}[0].startsWith('{most} ')")
            chrome.click("#time-contrast")
            chrome.wait("document.getElementById('time-contrast').checked && location.hash.includes('contrast=1')")
            chrome.wait(f"{looks}.length === 1 && {looks}[0].startsWith('{scaled_val} ')")
            assert chrome.js("document.getElementById('legend-max').textContent") == f"{scaled_val:,}"
            assert chrome.js("performance.getEntriesByType('resource').filter((e) => e.name.includes('/tiles/u-timed/')).length") == before

            # 7. Exact reload / shared URL hash restore (dataset, zoom, center, from/to, contrast, legend, tile query).
            saved_url = chrome.js("location.href")
            assert "?t0=" in saved_url and "contrast=1" in saved_url, saved_url
            chrome.open("about:blank")
            chrome.wait("location.href === 'about:blank'")
            chrome.open(saved_url)
            chrome.wait(loaded)
            chrome.wait(f"document.getElementById('in-view').textContent === '{sum(bucket_counts[2:5]):,}'")
            assert chrome.js("document.getElementById('time-from').value") == "2"
            assert chrome.js("document.getElementById('time-to').value") == "4"
            assert chrome.js("document.getElementById('time-contrast').checked") is True
            assert chrome.js("document.getElementById('legend-max').textContent") == f"{scaled_val:,}"
            first_tile_qs = chrome.js("""performance.getEntriesByType('resource')
                .map((e) => new URL(e.name))
                .filter((u) => u.pathname.startsWith('/tiles/u-timed/'))
                .map((u) => u.search)""")
            assert first_tile_qs and all(
                f"t0={epoch + 2 * step}" in q and f"t1={epoch + 5 * step - 1}" in q
                for q in first_tile_qs
            ), first_tile_qs

            # 8. Negative pre-1970 URL hash restore directly.
            neg_t0 = neg_epoch + 2 * step
            neg_t1 = neg_epoch + 5 * step
            want_neg_cnt = sum((b + 1) * 10 for b in range(2, 6))
            chrome.open(f"http://127.0.0.1:{srv.port}/#u-neg/10/39.90/116.35?t0={neg_t0}&t1={neg_t1}&contrast=1")
            chrome.wait(loaded)
            chrome.wait(f"document.getElementById('in-view').textContent === '{want_neg_cnt:,}'")
            assert chrome.js("document.getElementById('time-from').value") == "2"
            assert chrome.js("document.getElementById('time-to').value") == "5"
            assert chrome.js("document.getElementById('time-contrast').checked") is True
            assert "1950-01-01" in chrome.js("document.getElementById('time-from-label').textContent")

            # 8b. Malformed URL hash time params (t0 > t1, duplicate t0, non-int, unsafe int, contrast=1 on full)
            #     must safely fall back to full range without console/CSP errors.
            for bad_q in (
                f"?t0={epoch + 10 * step}&t1={epoch + 2 * step}",
                f"?t0={epoch}&t0={epoch + step}&t1={epoch + 2 * step}",
                "?t0=abc&t1=def",
                "?t0=9007199254740993&t1=9007199254740999",
                "?contrast=1",
            ):
                chrome.open(f"http://127.0.0.1:{srv.port}/#u-timed/10/39.90/116.36{bad_q}")
                chrome.wait(loaded)
                chrome.wait(f"document.getElementById('in-view').textContent === '{total_pts:,}'")
                assert chrome.js("document.getElementById('time-from').value") == "0", bad_q
                assert chrome.js("document.getElementById('time-to').value") == "15", bad_q

            # 8c. Switching from playing timed dataset -> untimed dataset MUST NOT send bogus ?t0= to untimed dataset!
            chrome.open(f"http://127.0.0.1:{srv.port}/#u-timed/10/39.90/116.36")
            chrome.wait(loaded)
            chrome.wait("!document.getElementById('time-peak').disabled")
            chrome.click("#time-loop")
            chrome.click("#time-play")
            chrome.wait("document.getElementById('time-play').textContent === 'Pause'")
            chrome.click('#switch button[data-id="u-plain"]')
            chrome.wait("document.getElementById('time-section').hidden && document.getElementById('in-view').textContent === '200'")
            # And Play with heat layer hidden MUST continue advancing without sticking!
            chrome.click('#switch button[data-id="u-timed"]')
            chrome.wait("!document.getElementById('time-section').hidden")
            chrome.click("#time-loop")
            chrome.click("#show-heat")
            chrome.click("#time-play")
            chrome.wait("Number(document.getElementById('time-to').value) >= 4")
            chrome.click("#time-play")
            chrome.click("#show-heat")
            chrome.wait(loaded)

            # 9. AbortController proof: hold first /count, change time window -> first signal MUST abort,
            #    and stale count MUST NEVER overwrite the newer count! Without heat tiles, for they know the count themselves.
            chrome.click("#show-heat")
            chrome.js("""(() => {
                const realFetch = window.fetch.bind(window);
                window.__heldSignal = null;
                window.__releaseHeld = null;
                let armed = true;
                window.fetch = (url, opts) => {
                    if (armed && String(url).includes('/count?')) {
                        armed = false;
                        window.__heldSignal = opts && opts.signal ? opts.signal : null;
                        return new Promise((resolve, reject) => {
                            window.__releaseHeld = () => resolve(new Response(JSON.stringify({count: 999999}), {
                                status: 200, headers: {'Content-Type': 'application/json'}
                            }));
                            if (opts && opts.signal) {
                                opts.signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')));
                            }
                        });
                    }
                    return realFetch(url, opts);
                };
            })()""")
            chrome.js("""(() => {
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '0'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '1'; b.dispatchEvent(new Event('change', {bubbles: true}));
            })()""")
            chrome.wait("window.__heldSignal !== null")
            # Now change to bucket 6..7 of u-timed (30 + 15 = 45 pts) -> aborts held request!
            chrome.js("""(() => {
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '6'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '7'; b.dispatchEvent(new Event('change', {bubbles: true}));
            })()""")
            chrome.wait("window.__heldSignal.aborted === true && document.getElementById('in-view').textContent === '45'")
            # Even trying to resolve the stale promise afterwards cannot touch #in-view.
            chrome.js("window.__releaseHeld && window.__releaseHeld()")
            time.sleep(0.1)
            assert chrome.js("document.getElementById('in-view').textContent") == "45"
            chrome.click("#show-heat")
            chrome.wait(loaded)

            # 10. Wrapped world copy deduplication at z=1 (multiple DOM tiles for same z/x/y swapped cleanly)
            #     AND stale-v recovery (no-cache response triggers /api/datasets refresh to rotated v).
            chrome.open(f"http://127.0.0.1:{srv.port}/#u-timed/1/20.0/0.0")
            chrome.wait(loaded)
            wrap_res = chrome.js("""(async () => {
                const realFetch = window.fetch.bind(window);
                let fetchUrls = [];
                window.fetch = (url, opts) => {
                    if (String(url).includes('/tiles/u-timed/')) fetchUrls.push(String(url));
                    return realFetch(url, opts);
                };
                const fromEl = document.getElementById('time-from');
                const p = new Promise((res) => window.addEventListener('gpstiles:frame', (e) => res(e.detail), {once: true}));
                fromEl.value = '3';
                fromEl.dispatchEvent(new Event('input', {bubbles: true}));
                const detail = await p;
                window.fetch = realFetch;
                const domTiles = document.querySelectorAll('#map .heat-tile').length;
                const qs = new Set([...document.querySelectorAll('#map .heat-tile')].map((t) => t.dataset.q));
                return {domTiles, fetched: fetchUrls.length, uniqueUrls: new Set(fetchUrls).size, qsSize: qs.size, detail};
            })()""")
            # At 1200px wide z=1 (world=512px), Leaflet shows >= 2 wrapped copies of the world -> domTiles > uniqueUrls!
            assert wrap_res["domTiles"] > wrap_res["uniqueUrls"] and wrap_res["fetched"] == wrap_res["uniqueUrls"], wrap_res
            assert wrap_res["qsSize"] == 1, wrap_res

            # Stale-v refresh: the tiles' X-Snapshot says a new v, and so does /api/datasets -> UI auto-updates and the next tile
            # query carries the rotated v! This pretended server has the new version from then on, so it also answers counts
            # and histograms that ask for it (snapshot=).
            new_v = "a" * 32
            stale_res = chrome.js(f"""(async () => {{
                const realFetch = window.fetch.bind(window);
                window.__askedForNew = 0;
                window.fetch = async (url, opts) => {{
                    let u = String(url);
                    if (u.includes('&snapshot={new_v}')) {{
                        window.__askedForNew++;
                        u = u.replace('&snapshot={new_v}', '');
                    }}
                    if (u === '/api/datasets') {{
                        const r = await realFetch(url, opts);
                        const doc = await r.json();
                        for (const d of doc.datasets) if (d.id === 'u-timed') d.v = '{new_v}';
                        return new Response(JSON.stringify(doc), {{status: 200, headers: {{'Content-Type': 'application/json'}}}});
                    }}
                    const r = await realFetch(u, opts);
                    if (!r.headers.get('X-Snapshot')) return r;
                    const headers = new Headers(r.headers);
                    headers.set('X-Snapshot', '{new_v}');
                    return new Response(await r.blob(), {{status: r.status, headers}});
                }};
                const fromEl = document.getElementById('time-from');
                fromEl.value = '4';
                fromEl.dispatchEvent(new Event('input', {{bubbles: true}}));
                const deadline = performance.now() + 3000;
                while (performance.now() < deadline) {{
                    const q = document.querySelector('#map .heat-tile')?.dataset.q || '';
                    if (q.includes('v={new_v}')) return q;
                    await new Promise((r) => setTimeout(r, 30));
                }}
                return document.querySelector('#map .heat-tile')?.dataset.q || '';
            }})()""")
            assert f"v={new_v}" in stale_res, stale_res
            chrome.wait("window.__askedForNew >= 1")  # the histogram asks for the new version too; the tiles know the count themselves

            assert chrome.problems() == {}, chrome.problems()


def test_chrome_60fps_double_buffered_scrub_zero_blank_and_no_leaks():
    """catches: blank/flicker frames or mixed-window partial swaps during 60-frame scrub, heat.redraw() DOM removals, blob URL leaks (createObjectURL != revokeObjectURL), unthrottled history.replaceState, or 12-tile z12 scrub latency exceeding p95 <= 16.7 ms (step 28)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # Tile-aligned 1024x768 z12 viewport centered at (3372.0, 1553.5) -> EXACT 4x3 = 12 visible tiles:
        # x in [3370, 3371, 3372, 3373], y in [1552, 1553, 1554].
        center_lon, center_lat = tile_center_lonlat(12, 3372.0, 1553.5)
        w_lon, n_lat = tile_center_lonlat(12, 3370.05, 1552.05)
        e_lon, s_lat = tile_center_lonlat(12, 3373.95, 1554.95)

        epoch = 1704067200
        step = 60
        rows = []
        # 16,000 points across all 12 tiles and 80 distinct buckets so 60 distinct windows all draw pixels.
        for i in range(16000):
            fx = ((i * 73) % 400) / 400.0
            fy = ((i * 151 + (i // 400)) % 300) / 300.0
            lon = w_lon + fx * (e_lon - w_lon)
            lat = s_lat + fy * (n_lat - s_lat)
            bkt = (i * 17) % 80
            rows.append((lon, lat, epoch + bkt * step))
        ds_f = build_from_rows(tmp, "scrub12", rows, timed=True, step=step)

        setup_js = """
        window.__blobCreated = 0;
        window.__blobRevoked = 0;
        window.__replaceCalls = 0;
        const _co = URL.createObjectURL.bind(URL);
        const _ro = URL.revokeObjectURL.bind(URL);
        URL.createObjectURL = (b) => { window.__blobCreated++; return _co(b); };
        URL.revokeObjectURL = (u) => { window.__blobRevoked++; return _ro(u); };
        const _rs = history.replaceState.bind(history);
        history.replaceState = (...a) => { window.__replaceCalls++; return _rs(...a); };
        """

        loaded = """(() => { const tiles = [...document.querySelectorAll("#map .heat-tile")];
          return tiles.length === 12 && tiles.every((t) => {
            const cs = getComputedStyle(t);
            return t.classList.contains("leaflet-tile-loaded") && cs.visibility !== "hidden" && Number(cs.opacity) >= 0.99 && t.look;
          }); })()"""

        with Server(ds_f) as srv, browser.Browser(1024, 768) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=setup_js)
            chrome.open(f"http://127.0.0.1:{srv.port}/#scrub12/12/{center_lat:.6f}/{center_lon:.6f}")
            chrome.wait(loaded)
            chrome.wait("document.getElementById('in-view').textContent === '16,000'")

            # Warm 1 window, then measure 60 DISTINCT fixed-width sliding windows via real sparkline brush drag!
            stats = chrome.js("""(async () => {
                const mapEl = document.getElementById('map');
                const wrap = document.getElementById('time-spark-wrap');
                const toEl = document.getElementById('time-to');
                const waitFrame = () => new Promise((res) => {
                    window.addEventListener('gpstiles:frame', (e) => res(e.detail), {once: true});
                });
                // Prime fixed 10-bucket window [0, 10] so pointerdown at bucket 0 drags fixed-width [i, i+10].
                toEl.value = '10';
                toEl.dispatchEvent(new Event('change', {bubbles: true}));
                await waitFrame();

                const rect = wrap.getBoundingClientRect();
                const xOfBucket = (b) => rect.left + ((b + 0.5) / 80) * rect.width;
                const cy = rect.top + rect.height / 2;

                // Reset counters after initial map load settles.
                const replaceBefore = window.__replaceCalls;
                let blankFrames = 0, mixedFrames = 0, tileRemovals = 0, rafSamples = 0;
                const mo = new MutationObserver((muts) => {
                    for (const m of muts) {
                        for (const node of m.removedNodes) {
                            if (node.nodeType === 1 && node.classList && node.classList.contains('heat-tile')) {
                                tileRemovals++;
                            }
                        }
                    }
                });
                mo.observe(mapEl, {childList: true, subtree: true});

                let sampling = true;
                const sampleRaf = () => {
                    if (!sampling) return;
                    rafSamples++;
                    const tiles = [...document.querySelectorAll('#map .heat-tile')];
                    if (tiles.length !== 12) blankFrames++;
                    const qs = new Set();
                    for (const t of tiles) {
                        const cs = getComputedStyle(t);
                        if (!t.classList.contains('leaflet-tile-loaded') || cs.visibility === 'hidden' || Number(cs.opacity) < 0.9 ||
                            !t.look) blankFrames++;
                        qs.add(t.dataset.q || '');
                    }
                    if (qs.size > 1) mixedFrames++;
                    requestAnimationFrame(sampleRaf);
                };
                requestAnimationFrame(sampleRaf);

                wrap.dispatchEvent(new PointerEvent('pointerdown', {
                    bubbles: true, button: 0, pointerId: 1, clientX: xOfBucket(0), clientY: cy
                }));

                const readyList = [];
                const commitList = [];
                const seenQ = new Set();
                const scrubWallStart = performance.now();
                for (let i = 1; i <= 60; i++) {
                    const p = waitFrame();
                    const t0 = performance.now();
                    wrap.dispatchEvent(new PointerEvent('pointermove', {
                        bubbles: true, button: 0, buttons: 1, pointerId: 1, clientX: xOfBucket(i), clientY: cy
                    }));
                    const detail = await p;
                    readyList.push(detail.readyMs);
                    commitList.push(performance.now() - t0);
                    seenQ.add(detail.q);
                }
                const scrubWallMs = performance.now() - scrubWallStart;
                const replaceDuringScrubOnly = window.__replaceCalls - replaceBefore;
                wrap.dispatchEvent(new PointerEvent('pointerup', {
                    bubbles: true, button: 0, pointerId: 1, clientX: xOfBucket(60), clientY: cy
                }));

                // Also exercise Play mode for 60 consecutive fixed-width 10-bucket frames (NOT 1-bucket!).
                const fromEl = document.getElementById('time-from');
                fromEl.value = '0';
                fromEl.dispatchEvent(new Event('input', {bubbles: true}));
                toEl.value = '10';
                toEl.dispatchEvent(new Event('change', {bubbles: true}));
                let primed = await waitFrame(); // maybe one for the first of the two changes comes before it
                while (primed.t1 - primed.t0 !== 11 * 60 - 1) primed = await waitFrame();
                const primedSpan = primed.t1 - primed.t0;
                const playCommits = [];
                let lastPlayAt = performance.now();
                let playWindowSpan = 0;
                const playDone = new Promise((resolve) => {
                    const onF = (e) => {
                        const now = performance.now();
                        playCommits.push(now - lastPlayAt);
                        lastPlayAt = now;
                        playWindowSpan = e.detail.t1 - e.detail.t0;
                        if (playCommits.length >= 60) {
                            window.removeEventListener('gpstiles:frame', onF);
                            document.getElementById('time-play').click();
                            resolve();
                        }
                    };
                    window.addEventListener('gpstiles:frame', onF);
                    document.getElementById('time-play').click();
                });
                await playDone;
                const playPausedTo = Number(toEl.value);

                sampling = false;
                const totalWallMs = performance.now() - scrubWallStart;
                mo.disconnect();
                await new Promise((r) => setTimeout(r, 25));
                readyList.sort((a, b) => a - b);
                commitList.sort((a, b) => a - b);
                const playTail = playCommits.slice(1).sort((a, b) => a - b);
                const pct = (arr, q) => arr[Math.min(arr.length - 1, Math.floor(arr.length * q))];

                // Count distinct fresh network tile fetches (transferSize > 0) during the 60 scrub frames.
                const freshUrls = new Set(
                    performance.getEntriesByType('resource')
                        .filter((e) => e.name.includes('/tiles/scrub12/12/') && e.name.includes('t0=') && e.transferSize > 0)
                        .map((e) => e.name)
                );

                return {
                    visibleTiles: document.querySelectorAll('#map .heat-tile').length,
                    distinctFrames: seenQ.size,
                    blankFrames,
                    mixedFrames,
                    tileRemovals,
                    rafSamples,
                    blobCreated: window.__blobCreated,
                    blobRevoked: window.__blobRevoked,
                    replaceDuringScrub: replaceDuringScrubOnly,
                    replaceTotal: window.__replaceCalls - replaceBefore,
                    scrubWallMs,
                    totalWallMs,
                    freshTileFetches: freshUrls.size,
                    primedSpan,
                    playWindowSpan,
                    playPausedTo,
                    readyP50: pct(readyList, 0.50),
                    readyP95: pct(readyList, 0.95),
                    readyP99: readyList[readyList.length - 1],
                    commitP50: pct(commitList, 0.50),
                    commitP95: pct(commitList, 0.95),
                    avgCommitMs: scrubWallMs / 60.0,
                    playP50: pct(playTail, 0.50),
                    playP95: pct(playTail, 0.95),
                    finalQ: document.querySelector('#map .heat-tile').dataset.q,
                };
            })()""")

            assert stats["visibleTiles"] == 12, stats
            assert stats["distinctFrames"] == 60, stats
            assert stats["blankFrames"] == 0, stats
            assert stats["mixedFrames"] == 0, stats
            assert stats["tileRemovals"] == 0, stats
            assert stats["rafSamples"] >= 10, stats
            assert stats["blobCreated"] == stats["blobRevoked"] == 0, stats  # tiles are painted from numbers: no image, no address of one
            # history.replaceState is throttled at >= 200 ms (5 Hz): bound by actual elapsed wall time, never unthrottled 60/120.
            scrub_replace_cap = max(10, int(math.ceil(stats["scrubWallMs"] / 200.0)) + 2)
            total_replace_cap = max(14, int(math.ceil(stats["totalWallMs"] / 200.0)) + 4)
            assert stats["replaceDuringScrub"] <= scrub_replace_cap and stats["replaceDuringScrub"] < 30, stats
            assert stats["replaceTotal"] <= total_replace_cap and stats["replaceTotal"] < 45, stats
            assert stats["freshTileFetches"] >= 60 * 12, stats
            assert stats["primedSpan"] == stats["playWindowSpan"] == 11 * step - 1, stats
            assert stats["playPausedTo"] < 79, stats
            if not IS_SAN and not IS_CI:
                assert stats["readyP95"] <= 16.7, f"60-frame scrub ready p95 {stats['readyP95']:.2f} ms > 16.7 ms ({stats})"
                # Gate BOTH p50/avg AND p95 (<= 22 ms strictly rejects even 4 dropped 33.3 ms vsyncs!).
                assert stats["commitP50"] <= 18.0 and stats["commitP95"] <= 22.0 and stats["avgCommitMs"] <= 19.0, stats
                assert stats["playP50"] <= 18.5 and stats["playP95"] <= 22.0, stats
            elif not IS_SAN:
                # Shared CI VMs run --disable-gpu software Chrome on 4 vCPUs; keep a strict stall ceiling.
                assert stats["readyP95"] <= 60.0 and stats["commitP95"] <= 75.0 and stats["playP95"] <= 75.0, stats

            # Failed single tile resilience, also of one that Leaflet hides because it never came (test_paint.py has more of that):
            assert chrome.problems() == {}, chrome.problems()
            resilience = chrome.js("""(async () => {
                const realFetch = window.fetch.bind(window);
                let tripped = false;
                window.fetch = (url, opts) => {
                    if (!tripped && String(url).includes('/tiles/scrub12/12/3370/1552.counts')) {
                        tripped = true;
                        return Promise.resolve(new Response('boom', {status: 500}));
                    }
                    return realFetch(url, opts);
                };
                const targetTile = [...document.querySelectorAll('#map .heat-tile')]
                    .find((t) => t.dataset.tile === '12/3370/1552');
                // Simulate Leaflet's initial-503 state (missing leaflet-tile-loaded class) on that tile too.
                targetTile.classList.remove('leaflet-tile-loaded');
                const fromEl = document.getElementById('time-from');
                const toEl = document.getElementById('time-to');
                fromEl.value = '65'; toEl.value = '75';
                fromEl.dispatchEvent(new Event('input', {bubbles: true}));
                await new Promise((r) => setTimeout(r, 150));
                const paintedDuringErr = [...document.querySelectorAll('#map .heat-tile')].every((t) => t.look);
                const errShown = document.getElementById('error').style.display === 'block';
                // Restore fetch and scrub again -> recovers cleanly and is visible!
                window.fetch = realFetch;
                const p = new Promise((res) => window.addEventListener('gpstiles:frame', (e) => res(e.detail), {once: true}));
                fromEl.value = '66'; toEl.value = '76';
                fromEl.dispatchEvent(new Event('input', {bubbles: true}));
                const detail = await p;
                const errCleared = document.getElementById('error').style.display === 'none';
                const cs = getComputedStyle(targetTile);
                const visibleAgain = cs.visibility !== 'hidden' && Number(cs.opacity) > 0.9;
                return {tripped, paintedDuringErr, errShown, errCleared, visibleAgain, recoveredQ: detail.q};
            })()""")
            assert (
                resilience["tripped"] and resilience["paintedDuringErr"] and resilience["errShown"]
                and resilience["errCleared"] and resilience["visibleAgain"]
            ), resilience

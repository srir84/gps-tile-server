"""End-to-end tests for Step 24: --version CLI & safe Makefile metadata, structured non-blocking
HTTP 5xx/stream-abort stderr logging with gpt2/wm detail, /api/datasets format field + UI .gpt/.gpt2
badge, and deterministic timed synthetic demo-gen pipeline."""
import http.client
import importlib.util
import json
import os
import pathlib
import re
import socket
import struct
import subprocess
import tempfile
import time

E2E = pathlib.Path(__file__).resolve().parent
ROOT = E2E.parent.parent
BIN = os.environ.get("GPSTILES_BIN", "build/gpstiles")
DEMO_GEN = str(pathlib.Path(BIN).resolve().parent / "demo-gen")

LOG_LINE_RE = re.compile(r"^gpstiles serve: ts=\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z status=\d{3} ")


def load(name, folder=E2E):
    spec = importlib.util.spec_from_file_location(name, folder / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


tile_rules = load("tile_rules", ROOT / "tests" / "oracle")
browser = load("browser")


def gpstiles(*args):
    return subprocess.run([BIN, *(str(a) for a in args)], capture_output=True, text=True)


class Server:
    """Runs gpstiles serve on a free port while capturing stderr into a separate file (never sharing read offset)."""

    def __init__(self, *files, timeout=5):
        self.files = [str(f) for f in files]
        self.timeout = timeout
        self.proc = None
        self.err_dir = None
        self.err_path = None
        self.err_file = None
        self.port = None

    def __enter__(self):
        self.err_dir = tempfile.TemporaryDirectory()
        self.err_path = pathlib.Path(self.err_dir.name) / "serve.err"
        self.err_file = open(self.err_path, "wb")
        self.proc = subprocess.Popen(
            [BIN, "serve", "--port", "0", "--timeout", str(self.timeout), *self.files],
            stdout=subprocess.PIPE,
            stderr=self.err_file,
            text=True,
        )
        line = self.proc.stdout.readline().strip()
        assert line.startswith("gpstiles serve: http://127.0.0.1:"), f"bad startup: {line!r} err={self.stderr()}"
        self.port = int(line.rsplit(":", 1)[1].rstrip("/"))
        return self

    def stderr(self):
        self.err_file.flush()
        return self.err_path.read_text(encoding="utf-8", errors="replace")

    def get(self, path, method="GET", headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        try:
            conn.request(method, path, headers=headers or {})
            r = conn.getresponse()
            return r.status, dict(r.getheaders()), r.read()
        finally:
            conn.close()

    def raw(self, payload, timeout=15):
        with socket.create_connection(("127.0.0.1", self.port), timeout=timeout) as s:
            s.settimeout(timeout)
            s.sendall(payload)
            chunks = []
            while True:
                data = s.recv(65536)
                if not data:
                    break
                chunks.append(data)
            return b"".join(chunks)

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


def make_timed_gpt2(tmp, name, count=6000):
    csv_path = tmp / f"{name}.csv"
    pts_path = tmp / f"{name}.pts"
    gpt2_path = tmp / f"{name}.gpt2"
    rows = ["lon,lat,ts\n"]
    t0 = 1704067200
    for i in range(count):
        lon = 116.20 + (i % 40) * 0.01
        lat = 39.75 + ((i // 40) % 30) * 0.01
        ts = t0 + (i % 120) * 60
        rows.append(f"{lon:.5f},{lat:.5f},{ts}\n")
    csv_path.write_text("".join(rows), encoding="utf-8")
    r1 = gpstiles("import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", pts_path, csv_path)
    assert r1.returncode == 0, r1
    r2 = gpstiles("build", "--time-step", "60", "-o", gpt2_path, pts_path)
    assert r2.returncode == 0, r2
    return gpt2_path


def superblock_offsets(gpt2_path):
    """Returns list of absolute on-disk byte offsets of all superblock payloads from a .gpt2 directory (DESIGN §9.3)."""
    data = gpt2_path.read_bytes()
    sb_cnt = struct.unpack_from("<Q", data, 280)[0]
    dir_off = struct.unpack_from("<Q", data, 312)[0]
    offs_base = dir_off + sb_cnt * 8  # SoA layout: first_keys[B] (8B), then block_offs[B+1] (8B)
    return [struct.unpack_from("<Q", data, offs_base + i * 8)[0] for i in range(sb_cnt)]


def test_cli_version_flag():
    """catches: missing --version/version command, non-zero exit, missing gpstiles prefix, extra args ignored, or unsafe Makefile GPSTILES_VERSION interpolation (step 24)"""
    for flag in ("--version", "version"):
        r = gpstiles(flag)
        assert r.returncode == 0 and r.stderr == "", r
        lines = r.stdout.splitlines()
        assert len(lines) == 1 and lines[0].startswith("gpstiles ") and len(lines[0].split()) == 2, r.stdout
        bad = gpstiles(flag, "extra")
        assert bad.returncode == 2 and "bad argument 'extra'" in bad.stderr, bad
    h = gpstiles("help")
    assert h.returncode == 0 and "--version" in h.stdout, h.stdout

    # Verify Makefile rejects spaces, shell metacharacters, Make expressions, and >64-char versions,
    # and verify `make -n GPSTILES_VERSION=...` dry run does NOT delete the existing executable.
    for bad_ver in ("1.0; echo PWN", "1.0$(shell id)", "1.0'2", "1.0\"2", "1 2", "", "a" * 65):
        mr = subprocess.run(
            ["make", "-C", str(ROOT), "-n", f"GPSTILES_VERSION={bad_ver}", "all"],
            capture_output=True, text=True,
        )
        assert mr.returncode != 0 and "invalid GPSTILES_VERSION" in mr.stderr and "PWN" not in mr.stdout, (bad_ver, mr)
    bin_path = pathlib.Path(BIN)
    if bin_path.exists():
        dr = subprocess.run(["make", "-C", str(ROOT), "-n", "GPSTILES_VERSION=9.9.9-dry", "all"],
                            capture_output=True, text=True)
        assert dr.returncode == 0 and bin_path.exists(), (dr, bin_path.exists())


def test_http_5xx_structured_stderr_logging():
    """catches: silent HTTP 500/503 responses, dropped gpt2/wm detail on corrupt or truncated files, wrong status on mid-stream CSV abort, stale thread-local error leaking across requests, duplicate log lines, or reactor deadlock on a full stderr pipe (step 24)"""
    with tempfile.TemporaryDirectory() as td:
        d = pathlib.Path(td)
        sb_path = make_timed_gpt2(d, "bad-sb", count=5000)
        wm_path = make_timed_gpt2(d, "bad-wm", count=5000)
        tsb_path = make_timed_gpt2(d, "trunc-sb", count=5000)
        twm_path = make_timed_gpt2(d, "trunc-wm", count=5000)
        mid_path = make_timed_gpt2(d, "mid-abort", count=6000)
        ok_pts = d / "ok-exp.pts"
        ok_path = d / "ok-exp.gpt2"
        gen = subprocess.run([DEMO_GEN, "--count", "200000", "--seed", "77"], capture_output=True)
        assert gen.returncode == 0
        imp = subprocess.run(
            [BIN, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", str(ok_pts), "/dev/stdin"],
            input=gen.stdout, capture_output=True,
        )
        assert imp.returncode == 0, imp.stderr
        assert gpstiles("build", "--time-step", "60", "-o", ok_path, ok_pts).returncode == 0

        sb_offs = superblock_offsets(sb_path)
        assert len(sb_offs) >= 2, sb_offs
        wm_off = struct.unpack_from("<Q", wm_path.read_bytes()[:512], 344)[0]
        tsb_off = struct.unpack_from("<Q", tsb_path.read_bytes()[:512], 296)[0]
        twm_off = struct.unpack_from("<Q", twm_path.read_bytes()[:512], 344)[0]
        mid_offs = superblock_offsets(mid_path)
        assert len(mid_offs) >= 2, mid_offs

        with Server(sb_path, wm_path, tsb_path, twm_path, mid_path, ok_path, timeout=3) as srv:
            # Corrupt ALL superblocks of bad-sb after open so any point read deterministically fails.
            with open(sb_path, "r+b") as f:
                for off in sb_offs:
                    f.seek(off + 10)
                    b = f.read(1)
                    f.seek(off + 10)
                    f.write(bytes([b[0] ^ 0xFF]))
            # Corrupt WM level-0 chunk 0 line 1 of bad-wm.
            with open(wm_path, "r+b") as f:
                f.seek(wm_off + 192 + 64 + 12)
                b = f.read(1)
                f.seek(wm_off + 192 + 64 + 12)
                f.write(bytes([b[0] ^ 0xFF]))
            # Truncate trunc-sb inside superblock 0 and trunc-wm inside WM level-0 bitvector after open.
            os.truncate(tsb_path, tsb_off + 2)
            os.truncate(twm_path, twm_off + 192 + 16)
            # Corrupt ONLY superblock 1 of mid-abort so CSV export sends HTTP 200 + SB0 rows, then aborts mid-stream.
            with open(mid_path, "r+b") as f:
                f.seek(mid_offs[1] + 10)
                b = f.read(1)
                f.seek(mid_offs[1] + 10)
                f.write(bytes([b[0] ^ 0xFF]))

            wh = gpstiles("where", "116.20", "39.75", "--zoom", "14")
            assert wh.returncode == 0, wh
            tz, tx, ty = wh.stdout.strip().split("/")

            # 1. Tile 500 on corrupt superblock (all superblocks corrupted).
            assert srv.get(f"/tiles/bad-sb/{tz}/{tx}/{ty}.png")[0] == 500
            # 2. Count 500 on corrupt WM chunk.
            assert srv.get("/api/datasets/bad-wm/count?bbox=116.0,39.5,117.0,40.5&t0=1704067260&t1=1704070000")[0] == 500
            # 3. Export 500 on corrupt superblock (fails before HTTP 200 headers are sent).
            assert srv.get("/api/datasets/bad-sb/export.csv?bbox=116.0,39.5,117.0,40.5&limit=50")[0] == 500
            # 4. Tile 500 on post-open truncated superblock -> must log detail="gpt2: truncated read...".
            assert srv.get(f"/tiles/trunc-sb/{tz}/{tx}/{ty}.png")[0] == 500
            # 5. Count 500 on post-open truncated WM section -> must log detail="wm: truncated wavelet-matrix read...".
            assert srv.get("/api/datasets/trunc-wm/count?bbox=116.0,39.5,117.0,40.5&t0=1704067260&t1=1704070000")[0] == 500
            # 6. Mid-stream CSV export abort after HTTP 200 headers -> must log status=200 reason="stream_aborted" detail="gpt2:...".
            raw_mid = srv.raw(
                b"GET /api/datasets/mid-abort/export.csv?bbox=-180,-85.05112877980659,180,85.05112877980659&limit=5000 HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n"
            )
            assert raw_mid.startswith(b"HTTP/1.1 200 OK\r\n"), raw_mid[:120]
            assert not raw_mid.endswith(b"0\r\n\r\n"), "mid-stream abort should not emit terminal 0 chunk"

            # 7. Deterministic 503 (two consecutive overloads -> two exact log lines under healthy stderr).
            held = []
            got_503 = 0
            try:
                req = (b"GET /api/datasets/ok-exp/export.csv?bbox=-180,-85,180,85 HTTP/1.1\r\n"
                       b"Host: 127.0.0.1\r\n\r\n")
                for _ in range(8):
                    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    s.settimeout(5)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    s.connect(("127.0.0.1", srv.port))
                    s.sendall(req)
                    held.append(s)
                deadline = time.monotonic() + 3.0
                while time.monotonic() < deadline and got_503 < 2:
                    st503, _, _ = srv.get("/api/datasets/ok-exp/export.csv?bbox=-180,-85,180,85&limit=5")
                    if st503 == 503:
                        got_503 += 1
                    else:
                        time.sleep(0.05)
                assert got_503 == 2, f"expected 2 consecutive 503s under 8 pinned exports, got {got_503}"
            finally:
                for s in held:
                    s.close()

            # 8. Stale thread-local error reuse check across 8 API workers: 16 alternating bad-sb / trunc-sb
            #    500s guarantee worker reuse; every log line must match its own dataset's exact failure.
            for _ in range(8):
                assert srv.get(f"/tiles/bad-sb/{tz}/{tx}/{ty}.png")[0] == 500
                assert srv.get(f"/tiles/trunc-sb/{tz}/{tx}/{ty}.png")[0] == 500

            # Wait briefly for async log worker to flush all 24 lines (5 + 1 + 2 + 16).
            deadline = time.monotonic() + 2.0
            lines = []
            while time.monotonic() < deadline:
                err = srv.stderr()
                lines = [ln for ln in err.splitlines() if ln.strip()]
                if len(lines) >= 24:
                    break
                time.sleep(0.02)

            # Every line must be valid single-line printable ASCII with UTC timestamp.
            assert len(lines) == 24, (len(lines), err)
            for ln in lines:
                assert LOG_LINE_RE.match(ln), f"malformed log line: {ln!r}"
                assert all(0x20 <= ord(ch) < 0x7F for ch in ln), f"non-ASCII log line: {ln!r}"

            # Exact 1-to-1 line counts (no duplicate diagnostics or stale cross-request detail leaks).
            l_500 = [ln for ln in lines if "status=500 " in ln]
            assert len(l_500) == 21, (len(l_500), lines)
            assert sum('route=tile dataset=bad-sb ' in ln and 'detail="gpt2: superblock CRC-32 mismatch' in ln for ln in l_500) == 9, l_500
            assert sum('route=count dataset=bad-wm ' in ln and 'detail="wm:' in ln for ln in l_500) == 1, l_500
            assert sum('route=export dataset=bad-sb ' in ln and 'detail="gpt2:' in ln for ln in l_500) == 1, l_500
            assert sum('route=tile dataset=trunc-sb ' in ln and 'detail="gpt2: truncated read' in ln for ln in l_500) == 9, l_500
            assert sum('route=count dataset=trunc-wm ' in ln and 'detail="wm: truncated wavelet-matrix read' in ln for ln in l_500) == 1, l_500

            l_abort = [ln for ln in lines if 'status=200 route=export dataset=mid-abort reason="stream_aborted"' in ln]
            assert len(l_abort) == 1 and 'detail="gpt2:' in l_abort[0], (l_abort, lines)

            l_503 = [ln for ln in lines if 'status=503 route=export dataset=ok-exp reason="too many concurrent exports"' in ln]
            assert len(l_503) == 2, (l_503, lines)
            assert all("detail=" not in ln for ln in l_503), l_503

        # 9. Non-blocking reactor proof: restore BLOCKING mode on a 100%-full stderr pipe so any
        #    synchronous reactor write(2) blocks forever, trigger BOTH a reactor-generated 503 and
        #    worker-generated 500s, verify healthy traffic never stalls, then drain and verify delivery.
        r_fd, w_fd = os.pipe()
        proc = None
        drained = bytearray()
        try:
            proc = subprocess.Popen(
                [BIN, "serve", "--port", "0", "--timeout", "3", str(sb_path), str(ok_path)],
                stdout=subprocess.PIPE,
                stderr=w_fd,
                text=True,
            )
            line = proc.stdout.readline().strip()
            assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
            port = int(line.rsplit(":", 1)[1].rstrip("/"))

            # Fill kernel stderr pipe to capacity, then RESTORE blocking mode on the shared pipe description!
            os.set_blocking(w_fd, False)
            chunk = b"X" * 4096
            filled = 0
            while True:
                try:
                    filled += os.write(w_fd, chunk)
                except BlockingIOError:
                    break
            assert filled > 0
            os.set_blocking(w_fd, True)
            os.close(w_fd)
            w_fd = -1

            # Trigger a reactor-generated 503 (the exact path that previously blocked the reactor) + worker 500s.
            held2 = []
            try:
                req = (b"GET /api/datasets/ok-exp/export.csv?bbox=-180,-85,180,85 HTTP/1.1\r\n"
                       b"Host: 127.0.0.1\r\n\r\n")
                for _ in range(8):
                    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    s.settimeout(5)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    s.connect(("127.0.0.1", port))
                    s.sendall(req)
                    held2.append(s)
                deadline = time.monotonic() + 3.0
                got_blk_503 = False
                while time.monotonic() < deadline:
                    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                    try:
                        conn.request("GET", "/api/datasets/ok-exp/export.csv?bbox=-180,-85,180,85&limit=5")
                        r = conn.getresponse()
                        r.read()
                        if r.status == 503:
                            got_blk_503 = True
                            break
                    finally:
                        conn.close()
                    time.sleep(0.05)
                assert got_blk_503, "expected reactor-generated 503 while stderr pipe was full & blocking"
            finally:
                for s in held2:
                    s.close()

            for _ in range(5):
                conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                try:
                    conn.request("GET", f"/tiles/bad-sb/{tz}/{tx}/{ty}.png")
                    r = conn.getresponse()
                    assert r.status == 500
                    r.read()
                finally:
                    conn.close()
            t_start = time.monotonic()
            for _ in range(20):
                conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                try:
                    conn.request("GET", "/api/datasets")
                    r = conn.getresponse()
                    assert r.status == 200
                    r.read()
                finally:
                    conn.close()
            assert time.monotonic() - t_start < 4.0, "healthy requests stalled while blocking stderr pipe was full"

            # Drain the pipe and verify queued 503 and 500 diagnostics actually arrive once stderr unblocks.
            os.set_blocking(r_fd, False)
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline:
                try:
                    data = os.read(r_fd, 65536)
                    if data:
                        drained.extend(data)
                except BlockingIOError:
                    if b"status=503 " in drained and b"status=500 " in drained:
                        break
                    time.sleep(0.02)
            assert b"status=503 " in drained and b"status=500 " in drained, drained[-400:]
        finally:
            os.set_blocking(r_fd, False)
            while True:
                try:
                    if not os.read(r_fd, 65536):
                        break
                except BlockingIOError:
                    break
            if proc is not None:
                proc.terminate()
                try:
                    rc = proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    rc = proc.wait(timeout=5)
                assert rc != 66, "TSan exit 66 on stalled-stderr server"
            os.close(r_fd)
            if w_fd >= 0:
                os.close(w_fd)


def test_dataset_format_json():
    """catches: /api/datasets or /api/datasets/{id} omitting format=1|2 for v1 .gpt vs v2 .gpt2 (step 24)"""
    with tempfile.TemporaryDirectory() as td:
        d = pathlib.Path(td)
        v2_path = make_timed_gpt2(d, "v2set", count=400)
        csv_v1 = d / "v1.csv"
        csv_v1.write_text("lon,lat\n116.39,39.90\n116.40,39.91\n", encoding="utf-8")
        pts_v1 = d / "v1.pts"
        v1_path = d / "v1set.gpt"
        assert gpstiles("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", pts_v1, csv_v1).returncode == 0
        assert gpstiles("build", "-o", v1_path, pts_v1).returncode == 0

        with Server(v2_path, v1_path) as srv:
            st, _, body = srv.get("/api/datasets")
            assert st == 200
            ds = {item["id"]: item for item in json.loads(body)["datasets"]}
            assert ds["v2set"]["format"] == 2 and ds["v1set"]["format"] == 1, ds
            assert json.loads(srv.get("/api/datasets/v2set")[2])["format"] == 2
            assert json.loads(srv.get("/api/datasets/v1set")[2])["format"] == 1


def test_ui_gpt2_badge_in_chrome():
    """catches: browser UI mislabeling .gpt2 datasets as .gpt when loading or switching between v1 and v2 datasets (step 24)"""
    if not browser.available():
        return "SKIPPED: Google Chrome not found"
    with tempfile.TemporaryDirectory() as td:
        d = pathlib.Path(td)
        v2_path = make_timed_gpt2(d, "v2set", count=400)
        csv_v1 = d / "v1.csv"
        csv_v1.write_text("lon,lat\n116.39,39.90\n116.40,39.91\n", encoding="utf-8")
        pts_v1 = d / "v1.pts"
        v1_path = d / "v1set.gpt"
        assert gpstiles("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", pts_v1, csv_v1).returncode == 0
        assert gpstiles("build", "-o", v1_path, pts_v1).returncode == 0

        with Server(v2_path, v1_path) as srv:
            with browser.Browser(1200, 800) as chrome:
                chrome.open(f"http://127.0.0.1:{srv.port}/")
                chrome.wait('document.getElementById("file").textContent === "v2set.gpt2"')
                chrome.js('[...document.querySelectorAll("#switch button")].find((b) => b.dataset.id === "v1set").click()')
                chrome.wait('document.getElementById("file").textContent === "v1set.gpt"')
                chrome.js('[...document.querySelectorAll("#switch button")].find((b) => b.dataset.id === "v2set").click()')
                chrome.wait('document.getElementById("file").textContent === "v2set.gpt2"')
                assert not chrome.problems(), chrome.problems()


def test_demo_gen_deterministic_and_timed_smoke():
    """catches: non-deterministic demo-gen, invalid/zero coords dropped by import, broken diurnal wave, or timed demo count/PNG mismatch vs independent Python scan (step 24)"""
    assert os.path.exists(DEMO_GEN), f"missing {DEMO_GEN}"
    r1 = subprocess.run([DEMO_GEN, "--count", "5000", "--seed", "20240101"], capture_output=True, text=True)
    r2 = subprocess.run([DEMO_GEN, "--count", "5000", "--seed", "20240101"], capture_output=True, text=True)
    assert r1.returncode == 0 and r2.returncode == 0 and r1.stdout == r2.stdout, (r1.stderr, r2.stderr)
    bad = subprocess.run([DEMO_GEN, "--count", "0"], capture_output=True, text=True)
    assert bad.returncode == 2

    lines = r1.stdout.splitlines()
    assert lines[0] == "lon,lat,time" and len(lines) == 5001, len(lines)
    t_base = 1704067200
    t_step = 60
    t0, t1 = t_base + 3600 * 6, t_base + 3600 * 9  # 06:00–09:00 UTC (Asia daytime, Americas nighttime)
    parsed = []
    for ln in lines[1:]:
        lon_s, lat_s, ts_s = ln.split(",")
        lon, lat, ts = float(lon_s), float(lat_s), int(ts_s)
        assert -180.0 <= lon <= 180.0 and -85.0 <= lat <= 85.0 and not (lon == 0.0 and lat == 0.0)
        assert t_base <= ts < t_base + 86400
        parsed.append((lon, lat, ts))
    t_epoch = min(ts for _, _, ts in parsed)
    want_window = 0
    asia_window = 0
    americas_window = 0
    for lon, _, ts in parsed:
        # Quantized bucket start q(b) = t_epoch + floor((ts - t_epoch)/60)*60 (DESIGN §9.2).
        q = t_epoch + ((ts - t_epoch) // t_step) * t_step
        if t0 <= q <= t1:
            want_window += 1
            if 60.0 <= lon <= 155.0:
                asia_window += 1
            if -130.0 <= lon <= -65.0:
                americas_window += 1
    assert 0 < want_window < 5000
    # Diurnal wave check: 06:00–09:00 UTC is afternoon in East/South Asia and pre-dawn in the Americas.
    assert asia_window > americas_window, f"expected diurnal wave (asia={asia_window} > americas={americas_window})"

    with tempfile.TemporaryDirectory() as td:
        d = pathlib.Path(td)
        csv_p = d / "demo.csv"
        pts_p = d / "demo.pts"
        gpt2_p = d / "synthetic-flights.gpt2"
        csv_p.write_text(r1.stdout, encoding="utf-8")
        imp = gpstiles("import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", pts_p, csv_p)
        assert imp.returncode == 0 and "imported=5000 skipped_zero=0 skipped_out_of_range=0 skipped_malformed=0" in imp.stdout, imp
        bld = gpstiles("build", "--time-step", "60", "-o", gpt2_p, pts_p)
        assert bld.returncode == 0, bld

        with Server(gpt2_p) as srv:
            ds = json.loads(srv.get("/api/datasets")[2])["datasets"][0]
            assert ds["id"] == "synthetic-flights" and ds["format"] == 2 and ds["points"] == 5000, ds
            st, _, jb = srv.get(f"/api/datasets/synthetic-flights/count?bbox=-180,-85.05112877980659,180,85.05112877980659&t0={t0}&t1={t1}")
            assert st == 200 and json.loads(jb)["count"] == want_window, (st, jb, want_window)
            st, hdr, png = srv.get(f"/tiles/synthetic-flights/0/0/0.png?t0={t0}&t1={t1}")
            assert st == 200 and int(hdr["X-Points"]) == want_window
            w, h, rows = tile_rules.decode_png(png)
            assert (w, h) == (256, 256) and any(px[3] > 0 for row in rows for px in row)

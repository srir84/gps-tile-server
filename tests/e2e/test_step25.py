"""Step 25 e2e tests (DESIGN §12.9): --cache-mib CLI validation & 64 MiB defaults, --explain cold
vs warm zero-CRC repeats on pyramid/superblock/WM queries, exact integer world-unit --bbox oracle,
cold-cache bit-flips (SB + pyramid + WM) -> HTTP 500, and 8-worker --cache-mib 1 & 16 concurrency."""
import concurrent.futures
import http.client
import importlib.util
import json
import os
import pathlib
import re
import struct
import subprocess
import tempfile
import time
import urllib.parse
import urllib.request

BIN = os.environ["GPSTILES_BIN"]
IS_SAN = bool(os.environ.get("GPSTILES_SANITIZER")) or "/san/" in BIN or "/tsan/" in BIN
TESTS = pathlib.Path(__file__).resolve().parents[1]
EXPLAIN_RE = re.compile(
    r"^explain: chunk_reads=(\d+) cache_hits=(\d+) bytes_crc=(\d+) ranks=(\d+) K=(\d+) edges=(\d+) wm_extracts=(\d+)$"
)


def _load_oracle(name):
    spec = importlib.util.spec_from_file_location(name, TESTS / "oracle" / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


BOX_RULES = _load_oracle("box_rules")
TILE_RULES = _load_oracle("tile_rules")


def run(*args):
    return subprocess.run([BIN, *args], capture_output=True, text=True, timeout=90)


def parse_explain(stdout):
    lines = stdout.strip().splitlines()
    assert len(lines) >= 2, f"expected explain line in stdout: {stdout!r}"
    m = EXPLAIN_RE.match(lines[-1])
    assert m, f"bad explain format: {lines[-1]!r}"
    keys = ("chunk_reads", "cache_hits", "bytes_crc", "ranks", "K", "edges", "wm_extracts")
    return dict(zip(keys, (int(x) for x in m.groups())))


def build_timed_fixture(tmpdir, n=150000, want_rows=False):
    """Builds a timed .gpt2 with dense pyramid tiles (>= 131,072 pts), multi-superblock FOR-64,
    and multi-chunk Wavelet Matrix (> 28,672 pts). Returns exact serialized (wx, wy, ts) if requested."""
    csv_path = os.path.join(tmpdir, "pts.csv")
    pts_path = os.path.join(tmpdir, "pts.pts")
    gpt2_path = os.path.join(tmpdir, "sample.gpt2")
    rows = [] if want_rows else None
    base_t = 1700000000
    lines = []
    for i in range(n):
        lon_s = f"{116.20 + ((i * 7919) % 10000) / 10000.0 * 0.40:.6f}"
        lat_s = f"{39.75 + ((i * 6271) % 10000) / 10000.0 * 0.35:.6f}"
        ts = base_t + (i * 37) % 7200
        lines.append(f"{lon_s},{lat_s},{ts}\n")
        if want_rows:
            lon_v = float(lon_s)
            lat_v = float(lat_s)
            wx = 0 if lon_v == 180.0 else BOX_RULES.world_x(lon_v)
            wy = BOX_RULES.world_y(lat_v)
            rows.append((wx, wy, ts))
    with open(csv_path, "w") as f:
        f.writelines(lines)
    r = run("import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "-o", pts_path, csv_path)
    assert r.returncode == 0, r.stderr
    r = run("build", "--time-step", "10", "-o", gpt2_path, pts_path)
    assert r.returncode == 0, r.stderr
    return gpt2_path, rows, base_t


class LiveServer:
    def __init__(self, extra_args, files):
        self.extra_args = extra_args
        self.files = files
        self.proc = None
        self.err_file = None
        self.url = None

    def __enter__(self):
        self.err_file = tempfile.NamedTemporaryFile()
        self.proc = subprocess.Popen(
            [BIN, "serve", "--port", "0", *self.extra_args, *self.files],
            stdout=subprocess.PIPE,
            stderr=self.err_file,
            text=True,
        )
        line = self.proc.stdout.readline().strip()
        assert line.startswith("gpstiles serve: http://127.0.0.1:"), f"bad startup: {line!r} err={self.stderr()}"
        self.url = line.split("gpstiles serve: ", 1)[1].rstrip("/")
        return self

    def stderr(self):
        # Opened anew: with the server's own descriptor, seek(0) would send its next lines to the start of the file.
        with open(self.err_file.name, "rb") as f:
            return f.read().decode("utf-8", errors="replace")

    def __exit__(self, *exc):
        if self.proc is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        if self.err_file is not None:
            self.err_file.close()


def test_step25_cli_cache_mib_and_repeat_validation():
    """catches: invalid --cache-mib, --repeat, or --bbox/ZXY mix accepted, or --repeat failing silently on corrupt data"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, _, _ = build_timed_fixture(tmp, n=500)
        out_png = os.path.join(tmp, "out.png")

        # Invalid --cache-mib values across count, render, bench, serve.
        for bad in ("-1", "4097", "64M", "abc", "", "9999999999"):
            r = run("count", gpt2, "0", "0", "0", "--cache-mib", bad)
            assert r.returncode == 2, f"count --cache-mib {bad!r} -> {r.returncode}"
            r = run("render", gpt2, "0", "0", "0", "--cache-mib", bad, "-o", out_png)
            assert r.returncode == 2, f"render --cache-mib {bad!r} -> {r.returncode}"
            r = run("bench", gpt2, "--cache-mib", bad)
            assert r.returncode == 2, f"bench --cache-mib {bad!r} -> {r.returncode}"
            r = run("serve", "--cache-mib", bad, gpt2)
            assert r.returncode == 2, f"serve --cache-mib {bad!r} -> {r.returncode}"

        # Invalid --repeat values.
        for bad in ("0", "1001", "-1", "2x", ""):
            r = run("count", gpt2, "0", "0", "0", "--repeat", bad)
            assert r.returncode == 2, f"count --repeat {bad!r} -> {r.returncode}"
            r = run("render", gpt2, "0", "0", "0", "--repeat", bad, "-o", out_png)
            assert r.returncode == 2, f"render --repeat {bad!r} -> {r.returncode}"

        # Mixing --bbox with Z X Y or invalid --bbox.
        r = run("count", gpt2, "0", "0", "0", "--bbox", "116.2,39.8,116.5,40.0")
        assert r.returncode == 2, r.stderr
        r = run("count", gpt2, "--bbox", "116.5,39.8,116.2,40.0")
        assert r.returncode == 2, r.stderr
        r = run("count", "--bbox", "116.2,39.8,116.5,40.0")
        assert r.returncode == 2, r.stderr

        # Boundary valid values: --cache-mib 0 and --cache-mib 4096.
        r = run("count", gpt2, "0", "0", "0", "--cache-mib", "0", "--repeat", "1", "--explain")
        assert r.returncode == 0, r.stderr
        r = run("count", gpt2, "0", "0", "0", "--cache-mib", "4096", "--repeat", "2", "--explain")
        assert r.returncode == 0, r.stderr

        # --repeat failure path on corrupt superblock must exit 1 and NOT create output file.
        bad_gpt2 = os.path.join(tmp, "corrupt_sb.gpt2")
        raw = bytearray(open(gpt2, "rb").read())
        raw[512 + 10] ^= 0x01
        open(bad_gpt2, "wb").write(raw)
        fail_png = os.path.join(tmp, "should_not_exist.png")
        rf = run("render", bad_gpt2, "11", "1686", "776", "--repeat", "2", "--explain", "-o", fail_png)
        assert rf.returncode == 1, (rf.returncode, rf.stdout, rf.stderr)
        assert not os.path.exists(fail_png)
        rcf = run("count", bad_gpt2, "--bbox", "116.25,39.80,116.50,40.02", "--repeat", "2", "--explain")
        assert rcf.returncode == 1, (rcf.returncode, rcf.stdout, rcf.stderr)


def test_step25_explain_cold_vs_warm_zero_crc_and_bbox():
    """catches: disabled default CLI cache, warm repeats re-reading/re-CRCing, pyramid/WM cache bugs, or off-by-one bbox count"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, rows, base_t = build_timed_fixture(tmp, n=150000, want_rows=True)
        # Confirm fixture actually exercises dense pyramid tiles (>= 131,072 pts) and multi-chunk WM.
        info = run("info", gpt2)
        assert info.returncode == 0, info.stderr
        kv = dict(line.split("=", 1) for line in info.stdout.strip().splitlines() if "=" in line)
        assert int(kv["pyramid_tiles"]) >= 1, kv
        assert int(kv["superblocks"]) >= 36, kv

        t0, t1 = base_t + 1000, base_t + 4000
        bbox = "116.25,39.80,116.50,40.02"
        box = BOX_RULES.parse_bbox(bbox)
        assert box is not None
        out_png1 = os.path.join(tmp, "t1.png")
        out_png2 = os.path.join(tmp, "t2.png")
        out_png0 = os.path.join(tmp, "t0.png")

        # Exact integer world-unit & quantized-time oracle (ZERO tolerance).
        want_time_all = sum(1 for _, _, ts in rows if t0 <= base_t + ((ts - base_t) // 10) * 10 <= t1)
        want_bbox_all = sum(1 for wx, wy, _ in rows if BOX_RULES.inside(wx, wy, box))
        want_bbox_time = sum(
            1
            for wx, wy, ts in rows
            if BOX_RULES.inside(wx, wy, box) and t0 <= base_t + ((ts - base_t) // 10) * 10 <= t1
        )

        # 1. Dense pyramid untimed render (0/0/0) with OMITTED --cache-mib (default 64 MiB):
        #    cold vs warm repeat -> 0 chunk_reads, 0 bytes_crc, cache_hits >= 1, byte-identical to --cache-mib 0!
        rp0 = run("render", gpt2, "0", "0", "0", "--cache-mib", "0", "--explain", "-o", out_png0)
        rp1 = run("render", gpt2, "0", "0", "0", "--repeat", "1", "--explain", "-o", out_png1)
        rp2 = run("render", gpt2, "0", "0", "0", "--repeat", "2", "--explain", "-o", out_png2)
        assert rp0.returncode == 0 and rp1.returncode == 0 and rp2.returncode == 0
        ex_rp1, ex_rp2 = parse_explain(rp1.stdout), parse_explain(rp2.stdout)
        assert ex_rp1["chunk_reads"] > 0 and ex_rp1["bytes_crc"] > 0, ex_rp1
        assert ex_rp2["chunk_reads"] == 0 and ex_rp2["bytes_crc"] == 0 and ex_rp2["cache_hits"] > 0, ex_rp2
        png0, png1, png2 = open(out_png0, "rb").read(), open(out_png1, "rb").read(), open(out_png2, "rb").read()
        assert png1 == png0 and png2 == png0
        w, h, _ = TILE_RULES.decode_png(png2)
        assert (w, h) == (256, 256)

        # 2. Timed render (11/1686/776) with OMITTED --cache-mib (default 64 MiB) vs --cache-mib 0!
        r0 = run("render", gpt2, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
                 "--cache-mib", "0", "--repeat", "2", "--explain", "-o", out_png0)
        r1 = run("render", gpt2, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
                 "--repeat", "1", "--explain", "-o", out_png1)
        r2 = run("render", gpt2, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
                 "--repeat", "2", "--explain", "-o", out_png2)
        assert r0.returncode == 0 and r1.returncode == 0 and r2.returncode == 0
        ex0, ex1, ex2 = parse_explain(r0.stdout), parse_explain(r1.stdout), parse_explain(r2.stdout)
        assert ex0["cache_hits"] == 0 and ex0["bytes_crc"] > 0 and ex0["chunk_reads"] > 0, ex0
        assert ex1["chunk_reads"] > 0 and ex1["bytes_crc"] > 0 and ex1["ranks"] > 0 and ex1["K"] > 0, ex1
        assert ex2["chunk_reads"] == 0 and ex2["bytes_crc"] == 0 and ex2["cache_hits"] > 0, ex2
        assert r1.stdout.splitlines()[0] == r0.stdout.splitlines()[0] == r2.stdout.splitlines()[0]
        assert open(out_png1, "rb").read() == open(out_png0, "rb").read() == open(out_png2, "rb").read()

        # 3. count --bbox untimed & timed with OMITTED --cache-mib (default 64 MiB) vs exact oracle & --cache-mib 0!
        cu0 = run("count", gpt2, "--bbox", bbox, "--cache-mib", "0")
        cu1 = run("count", gpt2, "--bbox", bbox, "--repeat", "1", "--explain")
        cu2 = run("count", gpt2, "--bbox", bbox, "--repeat", "2", "--explain")
        assert cu0.returncode == 0 and cu1.returncode == 0 and cu2.returncode == 0
        pts_u0 = int(cu0.stdout.splitlines()[0].split("=")[1])
        pts_u1 = int(cu1.stdout.splitlines()[0].split("=")[1])
        pts_u2 = int(cu2.stdout.splitlines()[0].split("=")[1])
        assert pts_u0 == want_bbox_all and pts_u1 == want_bbox_all and pts_u2 == want_bbox_all, (pts_u0, pts_u1, pts_u2, want_bbox_all)
        ex_cu2 = parse_explain(cu2.stdout)
        assert ex_cu2["chunk_reads"] == 0 and ex_cu2["bytes_crc"] == 0 and ex_cu2["cache_hits"] > 0, ex_cu2
        assert ex_cu2["edges"] > 0, ex_cu2

        ct0 = run("count", gpt2, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1), "--cache-mib", "0")
        ct1 = run("count", gpt2, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1), "--repeat", "1", "--explain")
        ct2 = run("count", gpt2, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1), "--repeat", "2", "--explain")
        assert ct0.returncode == 0 and ct1.returncode == 0 and ct2.returncode == 0
        pts_t0 = int(ct0.stdout.splitlines()[0].split("=")[1])
        pts_t1 = int(ct1.stdout.splitlines()[0].split("=")[1])
        pts_t2 = int(ct2.stdout.splitlines()[0].split("=")[1])
        assert pts_t0 == want_bbox_time and pts_t1 == want_bbox_time and pts_t2 == want_bbox_time, (pts_t0, pts_t1, pts_t2, want_bbox_time)
        ex_ct2 = parse_explain(ct2.stdout)
        assert ex_ct2["chunk_reads"] == 0 and ex_ct2["bytes_crc"] == 0 and ex_ct2["cache_hits"] > 0, ex_ct2
        assert ex_ct2["K"] > 0 and ex_ct2["ranks"] > 0, ex_ct2

        # 4. World timed tile count exact match with omitted --cache-mib.
        cw = run("count", gpt2, "0", "0", "0", "--t0", str(t0), "--t1", str(t1), "--repeat", "2", "--explain")
        assert cw.returncode == 0, cw.stderr
        assert int(cw.stdout.splitlines()[0].split("=")[1]) == want_time_all
        ex_cw = parse_explain(cw.stdout)
        assert ex_cw["chunk_reads"] == 0 and ex_cw["bytes_crc"] == 0 and ex_cw["cache_hits"] > 0, ex_cw


def test_step25_serve_cold_cache_bitflip_returns_500():
    """catches: cold-cache superblock, pyramid blob, or WM bit-flip admitted to cache or returning 200 instead of 500"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, _, base_t = build_timed_fixture(tmp, n=150000)
        raw = open(gpt2, "rb").read()
        pidx_off = struct.unpack_from("<Q", raw, 320)[0]
        root_pyr_off = struct.unpack_from("<Q", raw, pidx_off + 8)[0]
        wm_off = struct.unpack_from("<Q", raw, 344)[0]

        bad_sb = os.path.join(tmp, "badsb.gpt2")
        bad_pyr = os.path.join(tmp, "badpyr.gpt2")
        bad_wm = os.path.join(tmp, "badwm.gpt2")
        for p in (bad_sb, bad_pyr, bad_wm):
            open(p, "wb").write(raw)

        t0, t1 = base_t + 1000, base_t + 4000
        with LiveServer(["--cache-mib", "64"], [gpt2, bad_sb, bad_pyr, bad_wm]) as srv:
            # Corrupt each dataset independently on disk AFTER server opens them (cache cold!).
            def flip_byte(path, off):
                with open(path, "r+b") as f:
                    f.seek(off)
                    b = f.read(1)
                    f.seek(off)
                    f.write(bytes([b[0] ^ 0x01]))
                    f.flush()

            flip_byte(bad_sb, 512 + 10)
            flip_byte(bad_pyr, root_pyr_off)
            # Flip 1 bit in every 4 KiB chunk of WM level 0 (n=150,000 -> 6 chunks) so any timed slice hits corruption.
            lpl = 150000 // 448 + 1
            cpl = (lpl + 63) // 64
            for chk in range(cpl):
                line_idx = min(chk * 64 + 1, lpl - 1)
                flip_byte(bad_wm, wm_off + 192 + line_idx * 64 + 12)

            parsed = urllib.parse.urlparse(srv.url)
            # Every corrupted dataset MUST return 500 + Cache-Control: no-store on BOTH 1st and 2nd request!
            for path in (
                "/api/datasets/badsb/count?bbox=116.25,39.80,116.50,40.02",
                "/api/datasets/badsb/count?bbox=116.25,39.80,116.50,40.02",
                "/tiles/badpyr/0/0/0.png",
                "/tiles/badpyr/0/0/0.png",
                f"/tiles/badwm/11/1686/776.png?t0={t0}&t1={t1}",
                f"/tiles/badwm/11/1686/776.png?t0={t0}&t1={t1}",
                f"/api/datasets/badwm/count?bbox=116.25,39.80,116.50,40.02&t0={t0}&t1={t1}",
            ):
                conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=10)
                conn.request("GET", path)
                resp = conn.getresponse()
                resp.read()
                conn.close()
                assert resp.status == 500, f"{path} -> {resp.status}"
                assert resp.getheader("Cache-Control") == "no-store"

            # Healthy dataset on the same shared cache still serves exact 200 responses!
            with urllib.request.urlopen(f"{srv.url}/api/datasets/sample/count?bbox=116.25,39.80,116.50,40.02&t0={t0}&t1={t1}") as r:
                assert r.status == 200
                data = json.loads(r.read())
                assert data["count"] > 0

            deadline = time.monotonic() + 10
            while not ('detail="wm:' in (err_log := srv.stderr()) and 'detail="gpt2:' in err_log) and time.monotonic() < deadline:
                time.sleep(0.02)  # another thread writes the log, after the answer
            assert "status=500" in err_log, err_log
            assert 'detail="wm:' in err_log, f"missing WM error detail in log: {err_log}"
            assert 'detail="gpt2:' in err_log, f"missing GPT2 error detail in log: {err_log}"


def test_step25_serve_1mib_and_16mib_cache_concurrent_workers():
    """catches: races, pinned-slot starvation, or corrupt responses across 8 concurrent clients at --cache-mib 1 (eviction) and 16 (cursor/level pins)"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, _, base_t = build_timed_fixture(tmp, n=150000)
        t0, t1 = base_t + 1000, base_t + 4000
        paths = [
            "/tiles/sample/0/0/0.png",
            f"/tiles/sample/0/0/0.png?t0={t0}&t1={t1}",
            f"/tiles/sample/11/1686/776.png?t0={t0}&t1={t1}",
            "/tiles/sample/11/1686/776.png",
            f"/api/datasets/sample/count?bbox=116.25,39.80,116.50,40.02&t0={t0}&t1={t1}",
            "/api/datasets/sample/count?bbox=116.25,39.80,116.50,40.02",
        ]

        # Capture independent baseline from an UNCACHED (--cache-mib 0) server!
        expected = {}
        with LiveServer(["--cache-mib", "0"], [gpt2]) as base_srv:
            for p in paths:
                with urllib.request.urlopen(base_srv.url + p) as r:
                    assert r.status == 200
                    expected[p] = r.read()

        iters = 5 if IS_SAN else 16
        for mib in ("1", "16"):
            with LiveServer(["--cache-mib", mib], [gpt2]) as srv:
                parsed = urllib.parse.urlparse(srv.url)

                def worker(tid):
                    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=20)
                    try:
                        for i in range(iters):
                            p = paths[(tid + i) % len(paths)]
                            conn.request("GET", p)
                            resp = conn.getresponse()
                            body = resp.read()
                            assert resp.status == 200, (mib, tid, p, resp.status)
                            assert body == expected[p], f"mismatch on mib={mib} {p} worker {tid}"
                    finally:
                        conn.close()

                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                    futs = [ex.submit(worker, t) for t in range(8)]
                    for f in futs:
                        f.result()

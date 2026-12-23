"""Step 26 e2e tests (DESIGN §12.9): zero wm_extracts on timed /count across diverse windows & boxes
with exact Python box_rules.py oracle, warm zero-CRC repeats, dense z>=1 pyramid timed render across
direct 1x1 & ultra-sparse 4x4->1x1 adaptive paths verified against tile_rules.py RGBA oracle, and
forged sum-preserving 5+5->6+4 pyramid redistribution returning HTTP 500 even after untimed cache warm."""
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
import zlib

BIN = os.environ["GPSTILES_BIN"]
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


class LiveServer:
    def __init__(self, extra_args, files):
        self.extra_args = extra_args
        self.files = files
        self.proc = None
        self.err_file = None
        self.parsed = None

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
        self.parsed = urllib.parse.urlparse(line.split("gpstiles serve: ", 1)[1].rstrip("/"))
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


def _spread32(v):
    r = 0
    for i in range(32):
        if (v >> i) & 1:
            r |= 1 << (2 * i)
    return r


def _build_dense_tile_fixture(tmpdir):
    """Builds a 140,000-point timed .gpt2 directly from a timed .pts (so exact world-unit coordinates
    are known) where:
      - 200 points lie strictly before tile 11/1686/776 (so tile_lo > 0),
      - 139,800 points lie inside tile 11/1686/776 (>= 131,072 -> dense pyramid entry exists!):
          * pixel (0,0) has exactly 5 points and pixel (1,0) (Morton cell 1) has exactly 5 points
            (enabling exact 5+5 -> 6+4 sum-preserving blob forgery!),
          * 30 rare-window points sit at timestamps [base_t+9000, base_t+9090] (< 2*nb4 -> triggers
            4x4 -> 1x1 ultra-sparse solver across 1-pixel, full-match, and mixed blocks!),
          * remaining points span 1,200 distinct pixels across [base_t, base_t+7199]."""
    pts_path = os.path.join(tmpdir, "dense.pts")
    gpt2_path = os.path.join(tmpdir, "dense.gpt2")
    base_t = 1700000000

    # Tile 11/1686/776 pixel (px, py) has world origin ((1686 << 8) + px) << 13, ((776 << 8) + py) << 13.
    rows = []
    # 1. 200 points strictly before tile 11/1686/776 (tile 11/100/100).
    for i in range(200):
        wx = (100 << 21) + (i * 131)
        wy = (100 << 21) + (i * 257)
        rows.append((wx, wy, base_t + (i * 10) % 7200))

    # 2. Pixel (0, 0) [Morton cell 0] = 5 points, pixel (1, 0) [Morton cell 1] = 5 points.
    tx0, ty0 = 1686 << 21, 776 << 21
    for i in range(5):
        rows.append((tx0 + i * 7, ty0 + i * 3, base_t + 1000 + i * 10))
    for i in range(5):
        rows.append((tx0 + (1 << 13) + i * 7, ty0 + i * 3, base_t + 2000 + i * 10))

    # 3. Plant multi-pixel 4x4 blocks inside 11/1686/776 (full-match + mixed-match in rare window)
    #    plus remaining points across 1,200 distinct pixels (skipping cells 0, 1).
    #    Block (px in {4,5}, py=0): 6 points, ALL in rare window [base_t+9000, base_t+9090] (cnt4 == raw4).
    for i in range(6):
        px = 4 + (i % 2)
        rows.append((tx0 + (px << 13) + i * 5, ty0 + i * 3, base_t + 9000 + (i % 10) * 10))
    #    Block (px in {8,9,10}, py=0): 12 points, 4 in rare window & 8 outside (Stage 2 mixed block!).
    for i in range(12):
        px = 8 + (i % 3)
        ts = base_t + 9000 + (i % 10) * 10 if i < 4 else base_t + 1000 + i * 20
        rows.append((tx0 + (px << 13) + i * 5, ty0 + i * 3, ts))
    for i in range(139772):
        idx = 2 + (i % 1200) * 41
        px = idx & 255
        py = (idx >> 8) & 255
        if py == 0 and px <= 15:
            py = 2
        wx = tx0 + (px << 13) + ((i * 17) & 8191)
        wy = ty0 + (py << 13) + ((i * 29) & 8191)
        if i < 20:
            ts = base_t + 9000 + (i % 10) * 10
        else:
            ts = base_t + ((i * 37) % 7200)
        rows.append((wx, wy, ts))

    # Write canonical GPSTPTT\0 timed .pts binary file (36-byte header + N * 16B <Qq).
    with open(pts_path, "wb") as f:
        hdr24 = b"GPSTPTT\0" + struct.pack("<IIQ", 1, 16, len(rows))
        hcrc = zlib.crc32(hdr24) & 0xFFFFFFFF
        f.write(hdr24 + struct.pack("<IQ", hcrc, 0))
        buf = bytearray()
        for wx, wy, ts in rows:
            code = _spread32(wx) | (_spread32(wy) << 1)
            buf += struct.pack("<Qq", code, ts)
            if len(buf) >= 65536 * 16:
                f.write(buf)
                buf.clear()
        if buf:
            f.write(buf)

    r = run("build", "--time-step", "10", "-o", gpt2_path, pts_path)
    assert r.returncode == 0, r.stderr
    return gpt2_path, rows, base_t


def test_step26_zero_wm_extracts_and_exact_timed_bbox_counts():
    """catches: non-zero wm_extracts on timed /count, coalesced edge-run mismatch vs independent Python oracle, or warm repeat re-reading/re-CRCing chunks (step 26)"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, rows, base_t = _build_dense_tile_fixture(tmp)

        # Verify diverse boxes & time windows (full span, 1h-like, tight single-bucket lo==hi,
        # ultra-sparse rare window, empty sub-step, and partial tile-crossing box).
        bboxes = [
            "-180,-85.05112877980659,180,85.05112877980659",
            "116.36,39.90,116.50,40.00",
            "116.37,39.91,116.43,39.97",
            "116.367,39.909,116.395,39.935",
        ]
        windows = [
            (base_t, base_t + 9100),         # full span
            (base_t + 1000, base_t + 4599),  # dense mid slice
            (base_t + 2000, base_t + 2000),  # single bucket lo == hi
            (base_t + 9000, base_t + 9090),  # ultra-sparse 30-pt window
            (base_t + 1, base_t + 9),        # empty sub-step window
        ]

        with LiveServer(["--cache-mib", "64"], [gpt2]) as srv:
            conn = http.client.HTTPConnection(srv.parsed.hostname, srv.parsed.port, timeout=15)
            try:
                for bbox in bboxes:
                    box = BOX_RULES.parse_bbox(bbox)
                    assert box is not None
                    for t0, t1 in windows:
                        want = sum(
                            1
                            for wx, wy, ts in rows
                            if BOX_RULES.inside(wx, wy, box)
                            and t0 <= base_t + ((ts - base_t) // 10) * 10 <= t1
                        )

                        # CLI warm repeat: wm_extracts == 0, chunk_reads == 0, bytes_crc == 0 (when non-empty).
                        r_warm = run("count", gpt2, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1),
                                     "--repeat", "2", "--explain")
                        assert r_warm.returncode == 0, r_warm.stderr
                        got_cli = int(r_warm.stdout.splitlines()[0].split("=")[1])
                        assert got_cli == want, (bbox, t0, t1, got_cli, want)
                        ex = parse_explain(r_warm.stdout)
                        assert ex["wm_extracts"] == 0, (bbox, t0, t1, ex)
                        assert ex["chunk_reads"] == 0 and ex["bytes_crc"] == 0, (bbox, t0, t1, ex)

                        # Uncached CLI parity (--cache-mib 0).
                        r_unc = run("count", gpt2, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1),
                                    "--cache-mib", "0", "--explain")
                        assert r_unc.returncode == 0, r_unc.stderr
                        assert int(r_unc.stdout.splitlines()[0].split("=")[1]) == want
                        assert parse_explain(r_unc.stdout)["wm_extracts"] == 0

                        # Live HTTP parity.
                        conn.request("GET", f"/api/datasets/dense/count?bbox={bbox}&t0={t0}&t1={t1}")
                        resp = conn.getresponse()
                        body = resp.read()
                        assert resp.status == 200, (resp.status, body)
                        got_http = json.loads(body)["count"]
                        assert got_http == want, (bbox, t0, t1, got_http, want)
            finally:
                conn.close()


def test_step26_timed_pyramid_render_adaptive_paths_and_forged_5_5_corruption_500():
    """catches: dense z>=1 timed pyramid tile diverging from independent Python tile_rules RGBA oracle across dense & ultra-sparse windows, or forged sum-preserving 5+5->6+4 pyramid redistribution returning 200 instead of HTTP 500 after untimed warm-up (step 26)"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2, rows, base_t = _build_dense_tile_fixture(tmp)

        # Compute independent zoom-11 max_pixel_count across ALL tiles in rows.
        all_z11 = {}
        for wx, wy, _ in rows:
            k = (wx >> 21, wy >> 21, (wx >> 13) & 255, (wy >> 13) & 255)
            all_z11[k] = all_z11.get(k, 0) + 1
        max_z11 = max(all_z11.values())

        # Verify dense (direct 1x1 partition), ultra-sparse (4x4 -> 1x1), and empty windows on 11/1686/776.
        tile_windows = [
            ("dense", base_t + 1000, base_t + 4599),
            ("ultra-sparse", base_t + 9000, base_t + 9090),
            ("empty", base_t + 1, base_t + 9),
        ]
        for label, t0, t1 in tile_windows:
            px_cnt = {}
            want_pts = 0
            for wx, wy, ts in rows:
                if (wx >> 21) == 1686 and (wy >> 21) == 776:
                    q = base_t + ((ts - base_t) // 10) * 10
                    if t0 <= q <= t1:
                        want_pts += 1
                        k = ((wx >> 13) & 255, (wy >> 13) & 255)
                        px_cnt[k] = px_cnt.get(k, 0) + 1
            want_rows = [[TILE_RULES.color(px_cnt.get((px, py), 0), max_z11) for px in range(256)] for py in range(256)]

            out_c = os.path.join(tmp, f"{label}_c.png")
            out_u = os.path.join(tmp, f"{label}_u.png")
            rc = run("render", gpt2, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
                     "--repeat", "2", "--explain", "-o", out_c)
            ru = run("render", gpt2, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
                     "--cache-mib", "0", "--explain", "-o", out_u)
            assert rc.returncode == 0 and ru.returncode == 0, (rc.stderr, ru.stderr)
            got_pts = int(re.search(r"points=(\d+)", rc.stdout).group(1))
            assert got_pts == want_pts, (label, got_pts, want_pts)
            ex = parse_explain(rc.stdout)
            assert ex["wm_extracts"] == 0, (label, ex)
            assert ex["chunk_reads"] == 0 and ex["bytes_crc"] == 0, (label, ex)
            png_c = open(out_c, "rb").read()
            png_u = open(out_u, "rb").read()
            assert png_c == png_u, f"cached vs uncached PNG diverged for {label}"
            w, h, got_rows = TILE_RULES.decode_png(png_c)
            assert (w, h) == (256, 256) and got_rows == want_rows, f"RGBA mismatch on {label}"

        # Forge sum-preserving 5+5 -> 6+4 redistribution inside 11/1686/776's pyramid blob (with valid CRCs!).
        forged_path = os.path.join(tmp, "forged.gpt2")
        raw = bytearray(open(gpt2, "rb").read())
        pidx_count = struct.unpack_from("<Q", raw, 288)[0]
        pidx_off = struct.unpack_from("<Q", raw, 320)[0]
        tile_low = _spread32(1686 << 21) | (_spread32(776 << 21) << 1)
        tile_key = (11 << 48) | (tile_low >> 42)
        patched = False
        for pi in range(pidx_count):
            off = pidx_off + pi * 32
            tk, foff, tpts, clen, _crc = struct.unpack_from("<QQQII", raw, off)
            if tk == tile_key:
                # Morton cell 0 has 5 pts (5<<1 = 10) and cell 1 has 5 pts (5<<1 = 10).
                assert raw[foff] == 10 and raw[foff + 1] == 10, (raw[foff], raw[foff + 1])
                raw[foff] = 12     # 6 << 1
                raw[foff + 1] = 8  # 4 << 1 (exact same sum & comp_len!)
                new_bcrc = zlib.crc32(raw[foff:foff + clen]) & 0xFFFFFFFF
                struct.pack_into("<I", raw, off + 28, new_bcrc)
                patched = True
                break
        assert patched, "11/1686/776 pyramid entry not found"
        new_pidx_crc = zlib.crc32(raw[pidx_off:pidx_off + pidx_count * 32]) & 0xFFFFFFFF
        struct.pack_into("<I", raw, 340, new_pidx_crc)
        raw[16:20] = b"\0\0\0\0"
        new_hcrc = zlib.crc32(raw[:512]) & 0xFFFFFFFF
        struct.pack_into("<I", raw, 16, new_hcrc)
        open(forged_path, "wb").write(raw)

        # Serve forged.gpt2 with --cache-mib 64:
        #   1. Untimed request warms blkcache & pidx_verified (200),
        #   2. Subsequent timed requests (BOTH full-span AND narrow window) MUST return HTTP 500
        #      with corrupt reason logged on stderr!
        with LiveServer(["--cache-mib", "64"], [forged_path]) as srv:
            conn = http.client.HTTPConnection(srv.parsed.hostname, srv.parsed.port, timeout=15)
            try:
                conn.request("GET", "/tiles/forged/11/1686/776.png")
                r_unt = conn.getresponse()
                r_unt.read()
                assert r_unt.status == 200, r_unt.status

                for q in (
                    f"/tiles/forged/11/1686/776.png?t0={base_t}&t1={base_t + 9100}",
                    f"/tiles/forged/11/1686/776.png?t0={base_t + 1000}&t1={base_t + 4599}",
                    f"/tiles/forged/11/1686/776.png?t0={base_t + 1000}&t1={base_t + 4599}",
                ):
                    conn.request("GET", q)
                    r_tim = conn.getresponse()
                    body = r_tim.read().decode("utf-8", errors="replace")
                    assert r_tim.status == 500, f"expected 500 on forged 6+4 pyramid ({q}), got {r_tim.status}"
                    assert "corrupt" in body.lower(), body
            finally:
                conn.close()
            deadline = time.monotonic() + 2.0
            err_txt = srv.stderr()
            while ("500" not in err_txt or "corrupt" not in err_txt.lower()) and time.monotonic() < deadline:
                time.sleep(0.02)
                err_txt = srv.stderr()
            assert "500" in err_txt and "corrupt" in err_txt.lower(), err_txt

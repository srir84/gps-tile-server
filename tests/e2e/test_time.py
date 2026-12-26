"""End-to-end tests for Step 21 (Wavelet-Matrix time index): CLI import --time-col / build / info /
count / render / bench, unaligned sub-bucket & partition-additivity oracle, HTTP ?t0=&t1= & error
matrix, corrupt WM 500 & mid-stream chunked abort, and headless Chrome Time Slider (TESTING.md §9)."""
import concurrent.futures
import csv
import http.client
import importlib.util
import io
import json
import math
import os
import pathlib
import random
import re
import socket
import struct
import subprocess
import tempfile
import urllib.parse
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]
E2E = pathlib.Path(__file__).resolve().parent


def load(name, folder="oracle"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gpt = load("gpt_rules")
box_rules = load("box_rules")
tile_rules = load("tile_rules")
server_test = load("test_server", "e2e")
export_test = load("test_export", "e2e")
browser = load("browser", "e2e")
Server = server_test.Server


def gpstiles(*args, timeout=60):
    return subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True,
                          timeout=timeout)


def parse_kv(text):
    out = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k] = v
    return out


def wm_filter_buckets(t_epoch, t_step, max_bucket, t0, t1):
    """Independent Python oracle for inclusive closed-interval quantized bucket matching."""
    assert t0 <= t1
    if t1 < t_epoch:
        return None
    if t0 <= t_epoch:
        lo = 0
    else:
        d0 = t0 - t_epoch
        lo = (d0 + t_step - 1) // t_step
        if lo > max_bucket:
            return None
    hi = min((t1 - t_epoch) // t_step, max_bucket)
    if lo > hi:
        return None
    return lo, hi


def oracle_tile_rgba(points_xy_b, max_pixel, z, tx, ty, bucket_range):
    """Computes expected 256x256 RGBA bytes and total points using tile_rules + global max_pixel[z]."""
    shift = 24 - z
    counts = [0] * (256 * 256)
    total = 0
    if bucket_range is not None:
        lo, hi = bucket_range
        for x, y, b in points_xy_b:
            if b < lo or b > hi:
                continue
            if z == 0 or ((x >> (32 - z)) == tx and (y >> (32 - z)) == ty):
                px = (x >> shift) & 0xFF
                py = (y >> shift) & 0xFF
                counts[py * 256 + px] += 1
                total += 1
    rgba = bytearray()
    for py in range(256):
        rgba.append(0)
        for px in range(256):
            rgba.extend(tile_rules.color(counts[py * 256 + px], max_pixel[z]))
    return total, bytes(rgba)


def decode_png_raw(png_bytes):
    """Decodes an RGBA or indexed PLTE+tRNS PNG into filter-0 RGBA scanlines (256 * (1 + 256 * 4) bytes)."""
    w, h, rows = tile_rules.decode_png(png_bytes)
    assert (w, h) == (256, 256), (w, h)
    out = bytearray()
    for row in rows:
        out.append(0)
        for rgba in row:
            out.extend(rgba)
    return bytes(out)


def write_timed_csv(path, rows):
    """Writes CSV rows of (id, ts_text, lon, lat)."""
    with open(path, "w", encoding="utf-8") as f:
        for row in rows:
            f.write(",".join(map(str, row)) + "\n")


def test_cli_timed_import_build_info_count_render_and_unaligned_subbucket_oracle():
    """catches: broken --time-col parsing or precedence, timed .pts allowed in v1 or mixed with untimed, --time-step overflow accepted, multi-run timed build mismatch, info leaking time keys on untimed files, or unaligned sub-bucket / tile PNG pixel mismatch against independent Python oracle"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)

        # 1. Unaligned sub-bucket oracle fixture: raw points at 101, 109, 111 with --time-step 10.
        #    t_epoch = 101, buckets: 101 -> b=0 (q=101), 109 -> b=0 (q=101), 111 -> b=1 (q=111).
        #    Also test an explicit anchor at 100: points at 100, 101, 109, 111 with step=10 ->
        #    t_epoch = 100, q = {100, 100, 100, 110}.
        sub_csv = tmp / "sub.csv"
        write_timed_csv(sub_csv, [
            (1, "100", 116.391, 39.907),
            (2, "101", 116.392, 39.908),
            (3, "109", 116.393, 39.909),
            (4, "111", 116.394, 39.910),
            # Bad time precedes (0,0) and out-of-range -> 2 malformed, 1 zero, 1 out_of_range
            (5, "not-a-time", 0, 0),
            (6, "not-a-time", 200, 95),
            (7, "105", 0, 0),
            (8, "105", 200, 10),
        ])
        sub_pts = tmp / "sub.pts"
        r = gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", sub_pts, sub_csv)
        assert r.returncode == 0, r.stderr
        assert "rows=8 imported=4 skipped_zero=1 skipped_out_of_range=1 skipped_malformed=2" in r.stdout, r.stdout

        # Negative CLI rejections for import & build.
        assert gpstiles("import", "--gpx", "--time-col", "2", "-o", tmp / "bad.pts", sub_csv).returncode == 2
        assert gpstiles("import", "--lon-col", "2", "--lat-col", "3", "--time-col", "2", "-o", tmp / "bad.pts", sub_csv).returncode == 2
        assert gpstiles("build", "--format", "v1", "-o", tmp / "bad.gpt", sub_pts).returncode == 2
        untimed_pts = tmp / "untimed.pts"
        assert gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", untimed_pts, sub_csv).returncode == 0
        assert gpstiles("build", "-o", tmp / "mixed.gpt2", sub_pts, untimed_pts).returncode == 1

        sub_gpt2 = tmp / "sub.gpt2"
        r = gpstiles("build", "--time-step", "10", "-o", sub_gpt2, sub_pts)
        assert r.returncode == 0, r.stderr
        info = parse_kv(gpstiles("info", sub_gpt2).stdout)
        assert info["time_min"] == "100" and info["time_max"] == "110" and info["time_step"] == "10" and info["time_bits"] == "1", info

        # Unaligned sub-bucket exact checks: q = [100, 100, 100, 110].
        def cli_count(path, t0, t1):
            res = gpstiles("count", path, "0", "0", "0", "--t0", str(t0), "--t1", str(t1))
            assert res.returncode == 0, res.stderr
            return int(parse_kv(res.stdout)["points"])

        assert cli_count(sub_gpt2, 50, 99) == 0
        assert cli_count(sub_gpt2, 100, 109) == 3   # 100, 101, 109 all quantized to q=100
        assert cli_count(sub_gpt2, 101, 109) == 0   # strictly between q=100 and q=110 -> empty!
        assert cli_count(sub_gpt2, 101, 110) == 1   # q=110 only
        assert cli_count(sub_gpt2, 100, 110) == 4   # all 4
        assert cli_count(sub_gpt2, 111, 200) == 0   # above q=110
        # Exhaustive partition additivity across every integer cut m in [98..112].
        for a, b in [(98, 112), (100, 110), (100, 115), (95, 109)]:
            full = cli_count(sub_gpt2, a, b)
            for m in range(a, b):
                assert cli_count(sub_gpt2, a, m) + cli_count(sub_gpt2, m + 1, b) == full, (a, m, b)

        # 2. Larger 80k timed dataset: single-run vs multi-run (--mem 1M) byte parity, unfiltered
        #    parity against untimed .gpt2, and 20+ CLI count/render/bench windows vs Python oracle.
        rng = random.Random(21)
        big_csv = tmp / "big.csv"
        raw_pts = []  # (x, y, raw_ts)
        base_ts = 1201966568  # 2008-02-02 15:36:08 UTC
        with open(big_csv, "w", encoding="utf-8") as f:
            for i in range(75000):
                lon = round(116.2 + rng.random() * 0.4, 6) if i % 2 == 0 else round(rng.uniform(-179.9, 179.9), 6)
                lat = round(39.75 + rng.random() * 0.35, 6) if i % 2 == 0 else round(rng.uniform(-84.0, 84.0), 6)
                if i == 0:
                    ts_val = -2208574800  # 1900-01-05T19:00:00.000Z (pre-1970)
                    ts_txt = "1900-01-05T19:00:00.000Z"
                elif i == 1:
                    ts_val = base_ts + 604799
                    ts_txt = "2008-02-09 15:36:07"
                else:
                    # Mix ISO-8601 and Unix epoch strings over 2008-02-02..02-09
                    off = rng.randrange(0, 604800)
                    ts_val = base_ts + off
                    ts_txt = f"{ts_val}.5" if i % 5 == 0 else str(ts_val)
                f.write(f"{i},{ts_txt},{lon:.6f},{lat:.6f}\n")
                raw_pts.append((box_rules.world_x(lon), box_rules.world_y(lat), ts_val))

        big_pts = tmp / "big.pts"
        big_untimed_pts = tmp / "big_u.pts"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", big_pts, big_csv).returncode == 0
        assert gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", big_untimed_pts, big_csv).returncode == 0

        # --time-step 1 on 1900..2008 span (~3.4e9 s) must fail with exit 2 and minimum step hint.
        r_small = gpstiles("build", "--time-step", "1", "-o", tmp / "too_small.gpt2", big_pts)
        assert r_small.returncode == 2 and "time-step" in r_small.stderr.lower(), r_small.stderr

        # --time-step on untimed .pts fails upfront with exit 2.
        r_ts_u = gpstiles("build", "--time-step", "60", "-o", tmp / "bad_u.gpt2", big_untimed_pts)
        assert r_ts_u.returncode == 2 and "--time-step" in r_ts_u.stderr, r_ts_u.stderr

        # 0-row timed .pts builds a valid empty untimed .gpt2 (no time_* keys, --t0 rejected with exit 2).
        empty_csv = tmp / "empty_bad.csv"
        write_timed_csv(empty_csv, [(1, "not-a-time", 116.3, 39.9)])
        empty_pts = tmp / "empty_t.pts"
        empty_g2 = tmp / "empty_t.gpt2"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", empty_pts, empty_csv).returncode == 0
        assert empty_pts.stat().st_size == 36
        assert gpstiles("build", "-o", empty_g2, empty_pts).returncode == 0
        info_e = parse_kv(gpstiles("info", empty_g2).stdout)
        assert info_e["points"] == "0" and "time_min" not in info_e, info_e
        assert gpstiles("count", empty_g2, 0, 0, 0, "--t0", 0, "--t1", 10).returncode == 2

        # Timed .pts through a pipe (/dev/stdin) builds identically to the regular file.
        g_pipe = tmp / "sub_pipe.gpt2"
        rp = subprocess.run([os.environ["GPSTILES_BIN"], "build", "--time-step", "10", "-o", str(g_pipe), "/dev/stdin"],
                            input=sub_pts.read_bytes(), capture_output=True, timeout=60)
        assert rp.returncode == 0 and g_pipe.read_bytes() == sub_gpt2.read_bytes(), rp.stderr

        # Legacy .pts whose first 8 bytes equal b"GPSTPTT\0" — AND a 40-byte legacy .pts whose
        # first 36 bytes are a valid 0-count timed header + 4 bytes — succeed (both file and pipe),
        # while a magic-corrupted timed .pts fails (both file and pipe).
        leg_magic = tmp / "leg_magic.pts"
        leg_magic.write_bytes(empty_pts.read_bytes() + b"\x01\x02\x03\x04")  # 40 bytes = 5 legacy codes
        leg_out = tmp / "leg_magic.gpt"
        assert gpstiles("build", "-o", leg_out, leg_magic).returncode == 0
        assert parse_kv(gpstiles("info", leg_out).stdout)["points"] == "5"
        rp_leg = subprocess.run([os.environ["GPSTILES_BIN"], "build", "-o", str(tmp / "leg_pipe.gpt"), "/dev/stdin"],
                                input=leg_magic.read_bytes(), capture_output=True, timeout=60)
        assert rp_leg.returncode == 0 and parse_kv(gpstiles("info", tmp / "leg_pipe.gpt").stdout)["points"] == "5", rp_leg.stderr
        corrupt_t = tmp / "corrupt_magic.pts"
        b_sub = bytearray(sub_pts.read_bytes())
        b_sub[0] ^= 0xFF
        corrupt_t.write_bytes(b_sub)
        assert gpstiles("build", "-o", tmp / "bad_cm.gpt2", corrupt_t).returncode == 1
        rp_cm = subprocess.run([os.environ["GPSTILES_BIN"], "build", "-o", str(tmp / "bad_cmp.gpt2"), "/dev/stdin"],
                               input=bytes(b_sub), capture_output=True, timeout=60)
        assert rp_cm.returncode == 1

        # Unwritable --tmp directory during timed build fails cleanly with 1 stderr line and no leftover tmp file.
        if os.geteuid() != 0:
            ro_tmp = tmp / "ro_tmp"
            ro_tmp.mkdir()
            ro_tmp.chmod(0o500)
            try:
                r_ro = gpstiles("build", "--tmp", ro_tmp, "-o", tmp / "ro_out.gpt2", sub_pts)
                assert r_ro.returncode == 1 and len(r_ro.stderr.splitlines()) == 1, r_ro
                assert not list(tmp.glob("ro_out.gpt2.tmp-*"))
            finally:
                ro_tmp.chmod(0o700)

        # Single-run vs --mem 1M (forces >= 2 runs + streaming WM) must produce byte-identical .gpt2!
        g1 = tmp / "big1.gpt2"
        gm = tmp / "bigm.gpt2"
        gu = tmp / "bigu.gpt2"
        r1 = gpstiles("build", "--mem", "16M", "-o", g1, big_pts)
        rm = gpstiles("build", "--mem", "1M", "-o", gm, big_pts)
        ru = gpstiles("build", "--mem", "16M", "-o", gu, big_untimed_pts)
        assert r1.returncode == 0 and rm.returncode == 0 and ru.returncode == 0, (r1.stderr, rm.stderr, ru.stderr)
        assert g1.read_bytes() == gm.read_bytes(), "1-run and --mem 1M timed .gpt2 differ!"

        # Info keys: timed has time_*, untimed does NOT.
        info_t = parse_kv(gpstiles("info", g1).stdout)
        info_u = parse_kv(gpstiles("info", gu).stdout)
        for k in ("time_min", "time_max", "time_step", "time_bits"):
            assert k in info_t and k not in info_u, (k, info_t, info_u)
        t_epoch = int(info_t["time_min"])
        t_max = int(info_t["time_max"])
        t_step = int(info_t["time_step"])
        max_bucket = (t_max - t_epoch) // t_step
        assert t_epoch == -2208574800

        # Compute independent Python oracle header + quantized points.
        codes = [gpt.code_of(x, y) for x, y, _ in raw_pts]
        max_pixel = gpt.header(codes)["max_pixel"]
        pts_xy_b = [(x, y, (ts - t_epoch) // t_step) for x, y, ts in raw_pts]

        # Unfiltered render on timed .gpt2 == untimed .gpt2 byte-for-byte.
        for z, tx, ty in [(0, 0, 0), (4, 13, 6), (10, 843, 388)]:
            p_t, p_u = tmp / "rt.png", tmp / "ru.png"
            assert gpstiles("render", g1, z, tx, ty, "-o", p_t).returncode == 0
            assert gpstiles("render", gu, z, tx, ty, "-o", p_u).returncode == 0
            assert p_t.read_bytes() == p_u.read_bytes()

        # 20+ timed CLI count + render checks against independent Python oracle.
        windows = [
            (t_epoch - 1000, t_epoch - 1),
            (t_epoch, t_epoch),
            (t_epoch + 1, t_epoch + t_step - 1),
            (base_ts, base_ts + 86400),
            (base_ts + 100000, base_ts + 400000),
            (t_epoch, t_max),
            (-3000000000, 3000000000),
        ]
        for z, tx, ty in [(0, 0, 0), (1, 1, 0), (10, 843, 388)]:
            for t0, t1 in windows:
                br = wm_filter_buckets(t_epoch, t_step, max_bucket, t0, t1)
                want_pts, want_rgba = oracle_tile_rgba(pts_xy_b, max_pixel, z, tx, ty, br)
                rc = gpstiles("count", g1, z, tx, ty, "--t0", t0, "--t1", t1)
                assert rc.returncode == 0 and int(parse_kv(rc.stdout)["points"]) == want_pts, (z, tx, ty, t0, t1, rc.stdout, want_pts)
                out_png = tmp / "out.png"
                rr = gpstiles("render", g1, z, tx, ty, "--t0", t0, "--t1", t1, "-o", out_png)
                assert rr.returncode == 0, rr.stderr
                assert int(rr.stdout.split()[0].split("=")[1]) == want_pts
                assert decode_png_raw(out_png.read_bytes()) == want_rgba

        # CLI bench --t0 --t1 prints 25 zoom rows; bad/untimed/duplicate flags fail with exit 2.
        rb = gpstiles("bench", g1, "--t0", base_ts, "--t1", base_ts + 200000, timeout=240)
        assert rb.returncode == 0 and len([l for l in rb.stdout.splitlines() if re.match(r"^\d+\s", l)]) == 25, rb.stdout
        assert gpstiles("count", g1, 0, 0, 0, "--t0", base_ts).returncode == 2
        assert gpstiles("count", g1, 0, 0, 0, "--t0", base_ts, "--t0", base_ts, "--t1", base_ts).returncode == 2
        assert gpstiles("count", g1, 0, 0, 0, "--t0", base_ts + 10, "--t1", base_ts).returncode == 2
        assert gpstiles("count", gu, 0, 0, 0, "--t0", base_ts, "--t1", base_ts + 10).returncode == 2
        assert gpstiles("render", gu, 0, 0, 0, "--t0", base_ts, "--t1", base_ts + 10, "-o", tmp / "no.png").returncode == 2
        assert gpstiles("bench", gu, "--t0", base_ts, "--t1", base_ts + 10).returncode == 2


def test_http_timed_and_untimed_datasets_tiles_count_export_and_error_matrix():
    """catches: time key leaked on untimed JSON, wrong HTTP filtered tile/count/export answers, CSV header/limit bugs, bad ?t0=&t1= query validation (unpaired, reversed, bare, duplicate, untimed 400), or concurrent pread race"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        rng = random.Random(2102)
        csv_path = tmp / "pts.csv"
        raw_pts = []
        base_ts = 1700000000
        with open(csv_path, "w", encoding="utf-8") as f:
            for i in range(12000):
                # Include explicit duplicate coordinates across distinct timestamps (first 20 points).
                if i < 20:
                    lon, lat = 116.35, 39.90
                else:
                    lon = round(116.25 + rng.random() * 0.3, 6)
                    lat = round(39.80 + rng.random() * 0.25, 6)
                ts = base_ts + rng.randrange(0, 1000) * 60
                f.write(f"{i},{ts},{lon:.6f},{lat:.6f}\n")
                raw_pts.append((box_rules.world_x(lon), box_rules.world_y(lat), ts))
        t_pts, u_pts = tmp / "t.pts", tmp / "u.pts"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", t_pts, csv_path).returncode == 0
        assert gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", u_pts, csv_path).returncode == 0
        timed_f = tmp / "timed.gpt2"
        untimed_f = tmp / "untimed.gpt2"
        v1_f = tmp / "legacy.gpt"
        assert gpstiles("build", "--time-step", "60", "-o", timed_f, t_pts).returncode == 0
        assert gpstiles("build", "-o", untimed_f, u_pts).returncode == 0
        assert gpstiles("build", "-o", v1_f, u_pts).returncode == 0

        info = parse_kv(gpstiles("info", timed_f).stdout)
        t_epoch, t_max, t_step, t_bits = int(info["time_min"]), int(info["time_max"]), int(info["time_step"]), int(info["time_bits"])
        max_bucket = (t_max - t_epoch) // t_step
        codes = [gpt.code_of(x, y) for x, y, _ in raw_pts]
        max_pixel = gpt.header(codes)["max_pixel"]
        pts_xy_b = [(x, y, (ts - t_epoch) // t_step) for x, y, ts in raw_pts]

        with Server(timed_f, untimed_f, v1_f) as srv:
            # 1. /api/datasets & /api/datasets/{id} JSON metadata contract.
            st, _, body = srv.get("/api/datasets")
            assert st == 200
            ds_map = {d["id"]: d for d in json.loads(body)["datasets"]}
            assert ds_map["timed"]["time"] == {"min": t_epoch, "max": t_max, "step": t_step, "bits": t_bits}
            assert "time" not in ds_map["untimed"] and "time" not in ds_map["legacy"]
            assert json.loads(srv.get("/api/datasets/timed")[2])["time"] == ds_map["timed"]["time"]
            assert "time" not in json.loads(srv.get("/api/datasets/untimed")[2])
            # Existing compatibility: /api/datasets?x=1 and /tiles/...png?v=1 stay 200.
            assert srv.get("/api/datasets?x=1")[0] == 200
            assert srv.get("/tiles/timed/0/0/0.png?v=1")[0] == 200
            assert srv.get("/tiles/untimed/0/0/0.png?v=1")[0] == 200

            # 2. HTTP tiles, count, export vs pure-Python oracle across 5 windows & 2 boxes.
            bboxes = ["116.30,39.85,116.45,39.98", "-180,-85.05112877980659,180,85.05112877980659"]
            windows = [
                (t_epoch - 60, t_epoch - 1),
                (t_epoch + 1, t_epoch + 59),  # sub-step empty!
                (t_epoch, t_epoch + 6000),
                (t_epoch + 12000, t_epoch + 36000),
                (t_epoch, t_max),
            ]
            for t0, t1 in windows:
                br = wm_filter_buckets(t_epoch, t_step, max_bucket, t0, t1)
                want_pts, want_rgba = oracle_tile_rgba(pts_xy_b, max_pixel, 10, 843, 388, br)
                st, hdr, png = srv.get(f"/tiles/timed/10/843/388.png?t0={t0}&t1={t1}")
                assert st == 200 and int(hdr["X-Points"]) == want_pts, (st, hdr, want_pts)
                assert decode_png_raw(png) == want_rgba

                for bbox_s in bboxes:
                    bx = box_rules.parse_bbox(bbox_s)
                    if br is None:
                        want_in = []
                    else:
                        lo, hi = br
                        want_in = [(x, y) for x, y, b in pts_xy_b if lo <= b <= hi and box_rules.inside(x, y, bx)]
                    st, _, jb = srv.get(f"/api/datasets/timed/count?bbox={bbox_s}&t0={t0}&t1={t1}")
                    assert st == 200 and json.loads(jb)["count"] == len(want_in), (st, jb, len(want_in))

                    st, hdr, csv_b = srv.get(f"/api/datasets/timed/export.csv?bbox={bbox_s}&t0={t0}&t1={t1}&limit=25")
                    assert st == 200
                    assert int(hdr["X-Total-Points"]) == len(want_in)
                    exp_rows = min(len(want_in), 25)
                    assert int(hdr["X-Rows"]) == exp_rows
                    lines_raw = csv_b.decode().splitlines()
                    assert lines_raw[0] == "lon,lat" and len(lines_raw) - 1 == exp_rows
                    # Compare EVERY exported coordinate in exact Z-order against independent Python oracle.
                    want_sorted = sorted(want_in, key=lambda p: gpt.code_of(p[0], p[1]))[:exp_rows]
                    want_csv = [export_test.row_of(x, y, bbox_s) for x, y in want_sorted]
                    assert lines_raw[1:] == want_csv, (bbox_s, t0, t1, lines_raw[1:4], want_csv[:3])
                    # HEAD export returns headers only, empty body.
                    sth, hdrh, bh = srv.get(f"/api/datasets/timed/export.csv?bbox={bbox_s}&t0={t0}&t1={t1}&limit=25", method="HEAD")
                    assert sth == 200 and bh == b"" and int(hdrh["X-Total-Points"]) == len(want_in) and int(hdrh["X-Rows"]) == exp_rows

            # Extreme INT64_MIN / INT64_MAX and percent-encoded negative sign (%2D) over HTTP.
            st, hdr, _ = srv.get("/tiles/timed/0/0/0.png?t0=-9223372036854775808&t1=9223372036854775807")
            assert st == 200 and int(hdr["X-Points"]) == len(raw_pts)
            st, hdr, _ = srv.get("/tiles/timed/0/0/0.png?t0=%2D100&t1=%2D1")
            assert st == 200 and int(hdr["X-Points"]) == 0

            # 3. Full HTTP 400 validation matrix (including %00 NUL and overflow past INT64_MIN/MAX).
            bad_queries = [
                f"/tiles/timed/0/0/0.png?t0={t_epoch}",                        # unpaired t0
                f"/tiles/timed/0/0/0.png?t1={t_max}",                          # unpaired t1
                f"/tiles/timed/0/0/0.png?t0={t_epoch+100}&t1={t_epoch}",       # reversed t0 > t1
                f"/tiles/timed/0/0/0.png?t0&t1={t_max}",                       # bare t0
                f"/tiles/timed/0/0/0.png?t0=&t1={t_max}",                      # empty t0
                f"/tiles/timed/0/0/0.png?t0={t_epoch}&t0={t_epoch}&t1={t_max}",  # duplicate t0
                f"/tiles/timed/0/0/0.png?t0=%ZZ&t1={t_max}",                   # bad %XX
                f"/tiles/timed/0/0/0.png?t0=10%00&t1={t_max}",                 # embedded NUL %00
                f"/tiles/timed/0/0/0.png?t0=+{t_epoch}&t1={t_max}",            # leading '+'
                f"/tiles/timed/0/0/0.png?t0=%2B{t_epoch}&t1={t_max}",          # percent-encoded '+'
                f"/tiles/timed/0/0/0.png?t0=-9223372036854775809&t1=0",        # underflow INT64_MIN - 1
                f"/tiles/timed/0/0/0.png?t0=0&t1=9223372036854775808",         # overflow INT64_MAX + 1
                f"/tiles/untimed/0/0/0.png?t0={t_epoch}&t1={t_max}",           # untimed .gpt2
                f"/tiles/legacy/0/0/0.png?t0={t_epoch}&t1={t_max}",            # v1 .gpt
                f"/api/datasets/timed/count?bbox=0,0,1,1&t0={t_epoch}",
                f"/api/datasets/timed/count?bbox=0,0,1,1&t0={t_max}&t1={t_epoch}",
                f"/api/datasets/timed/count?bbox=0,0,1,1&t0&t1={t_max}",
                f"/api/datasets/untimed/count?bbox=0,0,1,1&t0={t_epoch}&t1={t_max}",
                f"/api/datasets/legacy/count?bbox=0,0,1,1&t0={t_epoch}&t1={t_max}",
                f"/api/datasets/timed/export.csv?bbox=0,0,1,1&t0={t_epoch}",
                f"/api/datasets/untimed/export.csv?bbox=0,0,1,1&t0={t_epoch}&t1={t_max}",
            ]
            for url in bad_queries:
                st, _, _ = srv.get(url)
                assert st == 400, (url, st)

            # 4. Concurrent pread() filtered requests across 16 worker threads.
            br = wm_filter_buckets(t_epoch, t_step, max_bucket, t_epoch + 6000, t_epoch + 24000)
            want_c = sum(1 for _, _, b in pts_xy_b if br[0] <= b <= br[1])

            def hit(i):
                conn = http.client.HTTPConnection("127.0.0.1", srv.port, timeout=15)
                try:
                    if i % 2 == 0:
                        conn.request("GET", f"/tiles/timed/0/0/0.png?t0={t_epoch+6000}&t1={t_epoch+24000}")
                        resp = conn.getresponse()
                        resp.read()
                        return resp.status, int(resp.getheader("X-Points"))
                    conn.request("GET", f"/api/datasets/timed/count?bbox=-180,-85.05112877980659,180,85.05112877980659&t0={t_epoch+6000}&t1={t_epoch+24000}")
                    resp = conn.getresponse()
                    data = json.loads(resp.read())
                    return resp.status, data["count"]
                finally:
                    conn.close()

            with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
                results = list(pool.map(hit, range(48)))
            assert all(st == 200 and c == want_c for st, c in results), results[:5]


def test_corrupt_wm_chunk_returns_http_500_and_aborts_chunked_export():
    """catches: corrupt WM data chunk silently serving wrong tiles/counts/exports instead of HTTP 500 or mid-stream chunked abort"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        rng = random.Random(2103)
        csv_path = tmp / "big.csv"
        base_ts = 1700000000
        # 60,000 points -> lpl = 134 lines -> 3 chunks (0..63, 64..127, 128..133) per level!
        # Corrupting chunk 1 (lines 64..127 = points 28672..57343) lets open() succeed (open checks
        # line 0 and line lpl-1), lets early export rows stream, and fails mid-stream / on query!
        with open(csv_path, "w", encoding="utf-8") as f:
            for i in range(60000):
                lon = -170.0 + (i / 60000.0) * 340.0
                lat = -40.0 + rng.random() * 80.0
                ts = base_ts + (i % 100) * 60
                f.write(f"{i},{ts},{lon:.6f},{lat:.6f}\n")
        pts = tmp / "c.pts"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", pts, csv_path).returncode == 0
        good_f = tmp / "good.gpt2"
        corrupt_f = tmp / "corrupt.gpt2"
        assert gpstiles("build", "--time-step", "60", "-o", good_f, pts).returncode == 0

        raw = bytearray(good_f.read_bytes())
        wm_off = struct.unpack_from("<Q", raw, 344)[0]
        # Flip a byte inside level 0, chunk 1 (line 64, well after line 0 and before last line 133).
        flip_off = wm_off + 192 + 64 * 64 + 16
        raw[flip_off] ^= 0xFF
        corrupt_f.write_bytes(raw)

        with Server(corrupt_f, good_f) as srv:
            # Unfiltered queries on corrupt_f still succeed (WM not touched).
            assert srv.get("/tiles/corrupt/0/0/0.png")[0] == 200
            # Filtered tile & count queries that touch chunk 1 fail cleanly with HTTP 500!
            t0, t1 = base_ts + 600, base_ts + 3000
            assert srv.get(f"/tiles/corrupt/0/0/0.png?t0={t0}&t1={t1}")[0] == 500
            # Eastern-hemisphere box slices cross points 28672..57343 (chunk 1), triggering HTTP 500
            # on both /count and pre-header /export.csv.
            assert srv.get(f"/api/datasets/corrupt/count?bbox=0,-40,170,40&t0={t0}&t1={t1}")[0] == 500
            assert srv.get(f"/api/datasets/corrupt/export.csv?bbox=0,-40,170,40&t0={t0}&t1={t1}")[0] == 500
            assert srv.get(f"/tiles/good/0/0/0.png?t0={t0}&t1={t1}")[0] == 200

            # 100,000 points -> 224 lines -> 4 chunks (0..63, 64..127, 128..191, 192..223).
            # Corrupting chunk 2 (lines 128..191 = points 57344..86015, in the eastern hemisphere)
            # lets open() (checks chunks 0 & 3) and world area_count (checks chunks 0 & 3) succeed,
            # streams the entire western hemisphere (> 500 KiB, flushing lon,lat + rows), and then
            # hits corrupt chunk 2 mid-stream and aborts WITHOUT emitting the terminating 0\r\n\r\n!
        csv1 = tmp / "b1.csv"
        with open(csv1, "w", encoding="utf-8") as f:
            for i in range(100000):
                lon = -170.0 + (i / 100000.0) * 340.0
                lat = 10.0 + (i % 100) * 0.1
                ts = base_ts + (i & 1) * 60
                f.write(f"{i},{ts},{lon:.6f},{lat:.6f}\n")
        pts1 = tmp / "b1.pts"
        mid_f = tmp / "mid.gpt2"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", pts1, csv1).returncode == 0
        assert gpstiles("build", "--time-step", "60", "-o", mid_f, pts1).returncode == 0
        raw1 = bytearray(mid_f.read_bytes())
        wm_off1 = struct.unpack_from("<Q", raw1, 344)[0]
        raw1[wm_off1 + 192 + 128 * 64 + 16] ^= 0xFF
        mid_f.write_bytes(raw1)

        with Server(mid_f, good_f) as srv:
            s = socket.create_connection(("127.0.0.1", srv.port), timeout=10)
            try:
                req = (f"GET /api/datasets/mid/export.csv?bbox=-180,-85.05112877980659,180,85.05112877980659"
                       f"&t0={base_ts}&t1={base_ts} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
                s.sendall(req.encode())
                chunks = []
                while True:
                    d = s.recv(65536)
                    if not d:
                        break
                    chunks.append(d)
                resp = b"".join(chunks)
            finally:
                s.close()
            head, _, body = resp.partition(b"\r\n\r\n")
            assert b"200 OK" in head and b"Transfer-Encoding: chunked" in head, head
            assert b"lon,lat\n" in body and not body.endswith(b"0\r\n\r\n"), body[-64:]
            assert srv.get(f"/tiles/good/0/0/0.png?t0={base_ts}&t1={base_ts + 6000}")[0] == 200


def test_chrome_time_slider_filters_tiles_counts_box_and_export():
    """catches: time slider shown on untimed dataset or hidden on timed dataset, slider/preset/reset not updating tiles (?t0=&t1=), #in-view, drawn #box-count, or #export href, race on rapid moves/dataset switch, or console/CSP errors"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        # 4 distinct hourly buckets (0, 1, 2, 3) inside Beijing tile 10/843/388 with distinct counts:
        # bucket 0: 100 pts (west half), bucket 1: 200 pts, bucket 2: 300 pts, bucket 3: 400 pts (east half) -> 1000 total.
        base_ts = 1201966568
        step = 3600
        csv_path = tmp / "bj.csv"
        raw_pts = []
        with open(csv_path, "w", encoding="utf-8") as f:
            idx = 0
            for b, count in [(0, 100), (1, 200), (2, 300), (3, 400)]:
                for k in range(count):
                    lon = 116.30 + (k / float(count)) * 0.12
                    lat = 39.88 + (b * 0.01) + (k % 10) * 0.0005
                    ts = base_ts + b * step
                    f.write(f"{idx},{ts},{lon:.6f},{lat:.6f}\n")
                    raw_pts.append((box_rules.world_x(lon), box_rules.world_y(lat), b))
                    idx += 1
        pts_t, pts_u = tmp / "bj_t.pts", tmp / "bj_u.pts"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", pts_t, csv_path).returncode == 0
        assert gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", pts_u, csv_path).returncode == 0
        timed_f = tmp / "bj-timed.gpt2"
        plain_f = tmp / "bj-plain.gpt"
        assert gpstiles("build", "--time-step", str(step), "-o", timed_f, pts_t).returncode == 0
        assert gpstiles("build", "-o", plain_f, pts_u).returncode == 0

        # Also build a single-bucket (maxBucket === 0) pre-1970 dataset to verify negative UTC
        # labels and disabled single-bucket slider controls in Chrome.
        neg_csv = tmp / "neg_single.csv"
        write_timed_csv(neg_csv, [
            (1, "1900-01-05T19:00:00.000Z", 116.35, 39.90),
            (2, "1900-01-05T19:00:00.000Z", 116.36, 39.91),
        ])
        neg_pts = tmp / "neg.pts"
        neg_f = tmp / "bj-neg.gpt2"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", neg_pts, neg_csv).returncode == 0
        assert gpstiles("build", "-o", neg_f, neg_pts).returncode == 0

        loaded = """(() => { const t = [...document.querySelectorAll("#map .heat-tile")];
          return t.length > 0 && t.every((i) => i.look); })()"""
        with Server(plain_f, timed_f, neg_f) as srv, browser.Browser(1200, 800) as chrome:
            # 1. Open non-time dataset first: #time-section MUST stay hidden, bare tile URLs.
            chrome.open(f"http://127.0.0.1:{srv.port}/#bj-plain/10/39.90/116.36")
            chrome.wait(loaded)
            chrome.wait("document.getElementById('in-view').textContent === '1,000'")
            assert chrome.js("document.getElementById('time-section').hidden") is True
            urls_plain = chrome.js("""performance.getEntriesByType("resource")
                .map((e) => new URL(e.name)).filter((u) => u.pathname.startsWith("/tiles/bj-plain/"))
                .map((u) => u.search)""")
            assert urls_plain and all(q == "" for q in urls_plain), urls_plain

            # 2. Switch to timed dataset: #time-section visible, 4 buckets (0..3), Reset disabled.
            chrome.click('#switch button[data-id="bj-timed"]')
            chrome.wait("!document.getElementById('time-section').hidden && document.getElementById('in-view').textContent === '1,000'")
            chrome.wait(loaded)
            assert chrome.js("document.getElementById('time-reset').disabled") is True
            assert chrome.js("document.getElementById('time-to').max") == "3"

            # 3. Click "First 25%" preset (buckets 0..floor(3/4)=0 -> 100 pts).
            ds_meta = json.loads(srv.get("/api/datasets/bj-timed")[2])
            want_v = ds_meta["v"]
            chrome.click('#time-presets button[data-preset="first25"]')
            chrome.wait("document.getElementById('in-view').textContent === '100'")
            chrome.wait(f"document.querySelectorAll('#map .heat-tile').length > 0 && "
                        f"[...document.querySelectorAll('#map .heat-tile')].every((t) => "
                        f"t.dataset.q === '?t0={base_ts}&t1={base_ts + step - 1}&v={want_v}')")
            chrome.wait(loaded)
            assert chrome.js("document.getElementById('time-reset').disabled") is False
            urls_f25 = chrome.js("""performance.getEntriesByType("resource")
                .map((e) => new URL(e.name)).filter((u) => u.pathname.startsWith("/tiles/bj-timed/"))
                .map((u) => u.search)""")
            parsed_f25 = [dict(urllib.parse.parse_qsl(q[1:], strict_parsing=True)) for q in urls_f25 if q.startswith("?")]
            want_params = {"t0": str(base_ts), "t1": str(base_ts + step - 1), "v": want_v}
            assert any(p == want_params for p in parsed_f25), (want_params, urls_f25)

            # 4. Move sliders to middle window (buckets 1..2 -> 200 + 300 = 500 pts).
            chrome.js("""(() => {
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '1'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '2'; b.dispatchEvent(new Event('change', {bubbles: true}));
            })()""")
            chrome.wait("document.getElementById('in-view').textContent === '500'")
            chrome.wait(loaded)
            assert "2008-02-02 16:36:08Z" in chrome.js("document.getElementById('time-from-label').textContent")
            assert "2008-02-02 18:36:07Z" in chrome.js("document.getElementById('time-to-label').textContent")  # the last second of its last step

            # 5. Draw a box covering the map center -> #box-count and #export href must include t0 & t1!
            chrome.click("#box-tool")
            chrome.drag((350, 250), (850, 600))
            chrome.wait("document.getElementById('box-count').textContent.includes('point')")
            box_txt = chrome.js("document.getElementById('box-count').textContent")
            export_href = chrome.js("document.getElementById('export').getAttribute('href')")
            assert export_href and f"t0={base_ts + step}&t1={base_ts + 3 * step - 1}" in export_href, (box_txt, export_href)
            # Fetch the exact export href and verify row count == #box-count!
            st, hdr, csv_body = srv.get(export_href)
            assert st == 200
            n_exp = int(hdr["X-Rows"])
            assert f"{n_exp:,} point" in box_txt, (box_txt, n_exp)
            assert len(csv_body.decode().splitlines()) - 1 == n_exp

            # 6. Click "Last 25%" preset (bucket 3..3 -> 400 pts) while box is drawn: box count + export live-update!
            chrome.click('#time-presets button[data-preset="last25"]')
            chrome.wait("document.getElementById('in-view').textContent === '400'")
            chrome.wait(f"(document.getElementById('export').getAttribute('href') || '').includes('t0={base_ts + 3 * step}')")
            export_l25 = chrome.js("document.getElementById('export').getAttribute('href')")
            st, hdr, _ = srv.get(export_l25)
            assert st == 200 and int(hdr["X-Rows"]) > 0

            # 6b. Drag slider away and back to starting position within debounce (< 150ms) and release:
            #     box count & Export link MUST recover (never stuck at "…" with Export hidden!).
            chrome.js("""(() => {
                const a = document.getElementById('time-from');
                a.value = '1'; a.dispatchEvent(new Event('input', {bubbles: true}));
                a.value = '3'; a.dispatchEvent(new Event('change', {bubbles: true}));
            })()""")
            chrome.wait("document.getElementById('box-count').textContent.includes('point') && !document.getElementById('export').hidden")

            # 7. Reset restores full count (1,000) and drops t0/t1 from #export href (wait on href update!).
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('in-view').textContent === '1,000'")
            chrome.wait("document.getElementById('time-reset').disabled")
            chrome.wait("!document.getElementById('export').hidden && !(document.getElementById('export').getAttribute('href') || '').includes('t0=')")
            export_full = chrome.js("document.getElementById('export').getAttribute('href')")
            assert export_full and "t0=" not in export_full and "t1=" not in export_full, export_full

            # 7b. Switch to single-bucket pre-1970 dataset: sliders & presets disabled, 1900 UTC formatted cleanly.
            chrome.click('#switch button[data-id="bj-neg"]')
            chrome.wait("!document.getElementById('time-section').hidden && document.getElementById('in-view').textContent === '2'")
            assert chrome.js("document.getElementById('time-from').disabled && document.getElementById('time-to').disabled") is True
            assert "1900-01-05 19:00:00Z" in chrome.js("document.getElementById('time-from-label').textContent")
            chrome.click('#switch button[data-id="bj-timed"]')
            chrome.wait("document.getElementById('in-view').textContent === '1,000'")

            # 8. Rapid slider scrubs then switch back to plain dataset -> no stale overwrite, 0 errors.
            chrome.js("""(() => {
                const a = document.getElementById('time-from');
                for (let i = 0; i < 6; i++) {
                    a.value = String(i % 4);
                    a.dispatchEvent(new Event('input', {bubbles: true}));
                }
            })()""")
            chrome.click('#switch button[data-id="bj-plain"]')
            chrome.wait("document.getElementById('time-section').hidden && document.getElementById('in-view').textContent === '1,000'")
            chrome.wait(loaded)
            assert not chrome.problems(), chrome.problems()

        # 9. Narrow viewport (600x800 <= 700px): Time Slider stays reachable on timed dataset, hidden on plain.
        with Server(timed_f, plain_f) as srv, browser.Browser(600, 800) as narrow:
            narrow.open(f"http://127.0.0.1:{srv.port}/#bj-timed/10/39.90/116.36")
            narrow.wait(loaded)
            narrow.wait("!document.getElementById('time-section').hidden")
            rect = narrow.js("(() => { const r = document.getElementById('time-section').getBoundingClientRect(); return [r.width, r.height]; })()")
            assert rect[0] > 100 and rect[1] > 50, f"Time slider inaccessible at 600px width: {rect}"
            narrow.click('#time-presets button[data-preset="first25"]')
            narrow.wait("!document.getElementById('time-reset').disabled")
            assert not narrow.problems(), narrow.problems()

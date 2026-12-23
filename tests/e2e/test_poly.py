"""End-to-end HTTP tests for Step 37 exact single-polygon GET ?poly= analytics."""

import concurrent.futures
import datetime
import importlib.util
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
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = os.environ.get("GPSTILES_BIN", str(ROOT / "build" / "gpstiles"))

_spec = importlib.util.spec_from_file_location("poly_rules", ROOT / "tests" / "oracle" / "poly_rules.py")
poly_rules = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(poly_rules)

OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def start_server(files, extra_args=None):
    cmd = [BIN, "serve", "--host", "127.0.0.1", "--port", "0"] + (extra_args or []) + [str(f) for f in files]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = proc.stdout.readline()
    m = re.search(r"http://127\.0\.0\.1:(\d+)/", line)
    if not m:
        err = proc.stderr.read()
        proc.kill()
        proc.wait()
        raise RuntimeError(f"server failed to start: stdout={line!r} stderr={err!r}")
    return proc, int(m.group(1))


def stop_server(proc):
    proc.terminate()
    try:
        _, err = proc.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate()
    return err


def http_req(port, path, method="GET", headers=None):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers=headers or {})
    try:
        with OPENER.open(req, timeout=15) as resp:
            return resp.status, dict(resp.headers.items()), resp.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers.items()), e.read()


def raw_http(port, raw_bytes, split_chunk=None):
    with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
        if split_chunk:
            for i in range(0, len(raw_bytes), split_chunk):
                sock.sendall(raw_bytes[i:i + split_chunk])
                time.sleep(0.001)
        else:
            sock.sendall(raw_bytes)
        sock.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            data = sock.recv(65536)
            if not data:
                break
            chunks.append(data)
        return b"".join(chunks)


def build_raw_dataset(work, name, raw_pts, fmt="v2", timed=True, time_step=60, grid=None):
    raw_p = work / f"{name}.bin"
    pts_p = work / f"{name}.pts"
    ext = "gpt" if fmt == "v1" else "gpt2"
    out_p = work / f"{name}.{ext}"
    buf = bytearray()
    if timed:
        for lon, lat, ts in raw_pts:
            buf += struct.pack("<ddq", lon, lat, ts)
        raw_p.write_bytes(buf)
        subprocess.run([BIN, "import", "--raw", "24", "--strict", "-o", str(pts_p), str(raw_p)],
                       check=True, stdout=subprocess.DEVNULL)
        time_args = ["--time-step", str(time_step)] if grid is None else ["--grid", grid]
        subprocess.run([BIN, "build", "--format", fmt, *time_args, "-o", str(out_p), str(pts_p)],
                       check=True, stdout=subprocess.DEVNULL)
    else:
        for lon, lat in raw_pts:
            buf += struct.pack("<dd", lon, lat)
        raw_p.write_bytes(buf)
        subprocess.run([BIN, "import", "--raw", "16", "--strict", "-o", str(pts_p), str(raw_p)],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run([BIN, "build", "--format", fmt, "-o", str(out_p), str(pts_p)],
                       check=True, stdout=subprocess.DEVNULL)
    return out_p


def fmt_utc(ts):
    return datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def test_poly_differential_count_histogram_export_v1_and_v2():
    """catches: polygon /count, /histogram, or /export.csv diverging from independent big-int winding oracle across v1/v2, time windows, CSV coordinate round-trip, ETag/304, HEAD, %2C escapes, or leaking geometry into --access-log."""
    rng = random.Random(3701)
    t_epoch = 1700000000
    t_step = 60

    raw_timed = []
    # 1. Exact vertex, edge, interior, exterior, duplicate Morton keys with distinct timestamps, and +180 wrap.
    specials = [
        (-74.02, 40.70, t_epoch + 0),
        (-73.96, 40.70, t_epoch + 120),
        (-73.99, 40.78, t_epoch + 240),
        (-73.99, 40.70, t_epoch + 360),   # bottom horizontal edge
        (-73.99, 40.73, t_epoch + 480),   # interior
        (-73.99, 40.73, t_epoch + 180),   # duplicate Morton key, earlier timestamp (tie order!)
        (-73.99, 40.73, t_epoch + 900),   # duplicate Morton key, later timestamp
        (180.0, 10.0, t_epoch + 600),     # stored at x = 0 (DESIGN §9.4), NOT at x = UINT32_MAX!
        (179.99999, 10.0, t_epoch + 660), # near east edge
    ]
    raw_timed.extend(specials)
    for i in range(1800):
        lon = -74.04 + rng.random() * 0.10
        lat = 40.68 + rng.random() * 0.12
        ts = t_epoch + rng.randrange(0, 7200)
        raw_timed.append((lon, lat, ts))

    proj_timed = [(poly_rules.world_x_point(lon), poly_rules.world_y(lat), ts) for lon, lat, ts in raw_timed]
    raw_untimed = [(lon, lat) for lon, lat, _ in raw_timed]
    proj_untimed = [(wx, wy) for wx, wy, _ in proj_timed]
    max_bkt = max((ts - t_epoch) // t_step for _, _, ts in raw_timed)
    wm_bits = max(1, max_bkt.bit_length())

    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        f_v1 = build_raw_dataset(work, "v1ds", raw_untimed, fmt="v1", timed=False)
        f_u2 = build_raw_dataset(work, "u2ds", raw_untimed, fmt="v2", timed=False)
        f_t2 = build_raw_dataset(work, "t2ds", raw_timed, fmt="v2", timed=True, time_step=t_step)

        proc, port = start_server([f_v1, f_u2, f_t2], extra_args=["--access-log"])
        try:
            polys = [
                # Triangle in Manhattan (CCW and CW)
                "-74.02,40.70,-73.96,40.70,-73.99,40.78",
                "-74.02,40.70,-73.99,40.78,-73.96,40.70",
                # Concave U-shape notch
                "-74.03,40.69,-73.95,40.69,-73.95,40.79,-73.97,40.79,-73.97,40.72,-74.01,40.72,-74.01,40.79,-74.03,40.79",
                # Axis-aligned rectangle (for bbox parity)
                "-74.01,40.71,-73.97,40.71,-73.97,40.76,-74.01,40.76",
                # East edge touching +180 (must include 179.99999,10.0 and exclude stored +180 point at x=0!)
                "179.5,9.0,180,9.0,180,11.0,179.5,11.0",
                # Empty polygon
                "10,10,11,10,10.5,11",
            ]

            for idx, pstr in enumerate(polys):
                kind, verts = poly_rules.parse_poly(pstr)
                assert kind == "ok", (pstr, kind, verts)
                enc = urllib.parse.quote(pstr, safe="") if idx == 0 else pstr  # test %2C on idx 0

                exp_u = poly_rules.eval_count(proj_untimed, verts)
                for ds in ("v1ds", "u2ds", "t2ds"):
                    st, hdrs, body = http_req(port, f"/api/datasets/{ds}/count?poly={enc}")
                    assert st == 200, (ds, st, body)
                    assert json.loads(body)["count"] == exp_u
                    assert "ETag" in hdrs and "private, no-cache" in hdrs.get("Cache-Control", "")
                    assert "Server-Timing" in hdrs

                # ETag conditional 304 + wildcard 304 + HEAD parity on t2ds
                st, hdrs, body = http_req(port, f"/api/datasets/t2ds/count?poly={enc}")
                etag = hdrs["ETag"]
                st304, _, b304 = http_req(port, f"/api/datasets/t2ds/count?poly={enc}", headers={"If-None-Match": etag})
                assert st304 == 304 and b304 == b""
                st304w, _, b304w = http_req(port, f"/api/datasets/t2ds/count?poly={enc}", headers={"If-None-Match": "*"})
                assert st304w == 304 and b304w == b""
                sth, hdrsh, bh = http_req(port, f"/api/datasets/t2ds/count?poly={enc}", method="HEAD")
                assert sth == 200 and bh == b"" and int(hdrsh["Content-Length"]) == len(body)

                # Timed count (on-grid, off-grid, empty window)
                for qt0, qt1 in ((t_epoch + 120, t_epoch + 3600), (t_epoch + 150, t_epoch + 1750), (t_epoch + 99999, t_epoch + 100500)):
                    exp_t = poly_rules.eval_count(proj_timed, verts, t_epoch, t_step, qt0, qt1)
                    st, _, body = http_req(port, f"/api/datasets/t2ds/count?poly={enc}&t0={qt0}&t1={qt1}")
                    assert st == 200 and json.loads(body)["count"] == exp_t

                # Histogram (64, 128, 256)
                for bins in (64, 128, 256):
                    exp_h = poly_rules.eval_histogram(proj_timed, verts, t_epoch, t_step, wm_bits, max_bkt, bins)
                    st, hdrs, body = http_req(port, f"/api/datasets/t2ds/histogram?poly={enc}&bins={bins}")
                    assert st == 200
                    got_h = json.loads(body)
                    assert got_h["total"] == exp_h["total"] == exp_u
                    assert got_h["counts"] == exp_h["counts"]
                    assert got_h["active_bins"] == exp_h["active_bins"]
                    assert got_h["bin_seconds"] == exp_h["bin_seconds"]

                # Export CSV (untimed v1 + timed v2 with include_time=0|1, limit, and reprojection round-trip!)
                for ds, has_t, inc_t, lim in (
                    ("v1ds", False, False, 50),
                    ("t2ds", False, False, 100),
                    ("t2ds", True, True, 40),
                    ("t2ds", False, True, 2000),
                ):
                    q = f"poly={enc}&limit={lim}"
                    qt0 = t_epoch + 120 if has_t else None
                    qt1 = t_epoch + 4000 if has_t else None
                    if has_t:
                        q += f"&t0={qt0}&t1={qt1}"
                    if inc_t:
                        q += "&include_time=1"
                    st, hdrs, body = http_req(port, f"/api/datasets/{ds}/export.csv?{q}")
                    assert st == 200, (ds, q, st, body)
                    assert "no-store" in hdrs.get("Cache-Control", "")
                    if ds == "v1ds":
                        exp_tot, exp_rows = poly_rules.eval_export(proj_untimed, verts, limit=lim)
                    else:
                        exp_tot, exp_rows = poly_rules.eval_export(proj_timed, verts, t_epoch, t_step, qt0, qt1, limit=lim)
                    assert int(hdrs["X-Total-Points"]) == exp_tot
                    assert int(hdrs["X-Rows"]) == len(exp_rows)
                    lines = body.decode("utf-8").splitlines()
                    assert lines[0] == ("lon,lat,time_utc" if inc_t else "lon,lat")
                    assert len(lines) - 1 == len(exp_rows)
                    for line, (ewx, ewy, eqts) in zip(lines[1:], exp_rows):
                        parts = line.split(",")
                        gwx = poly_rules.world_x_point(float(parts[0]))
                        gwy = poly_rules.world_y(float(parts[1]))
                        assert (gwx, gwy) == (ewx, ewy), (line, (gwx, gwy), (ewx, ewy))
                        if inc_t:
                            assert parts[2] == fmt_utc(eqts)
                    # HEAD & wildcard * on export
                    sth, hh, bh = http_req(port, f"/api/datasets/{ds}/export.csv?{q}", method="HEAD")
                    assert sth == 200 and bh == b"" and int(hh["X-Total-Points"]) == exp_tot and int(hh["X-Rows"]) == len(exp_rows)
                    st304, h304, b304 = http_req(port, f"/api/datasets/{ds}/export.csv?{q}", headers={"If-None-Match": "*"})
                    assert st304 == 304 and b304 == b"" and "no-store" in h304.get("Cache-Control", "")

            # Exact rectangle parity against ?bbox=
            rect_poly = "-74.01,40.71,-73.97,40.71,-73.97,40.76,-74.01,40.76"
            rect_bbox = "-74.01,40.71,-73.97,40.76"
            _, _, bc = http_req(port, f"/api/datasets/t2ds/count?bbox={rect_bbox}&t0={t_epoch+100}&t1={t_epoch+4000}")
            _, _, pc = http_req(port, f"/api/datasets/t2ds/count?poly={rect_poly}&t0={t_epoch+100}&t1={t_epoch+4000}")
            assert bc == pc
            _, _, bh = http_req(port, f"/api/datasets/t2ds/histogram?bbox={rect_bbox}&bins=128")
            _, _, ph = http_req(port, f"/api/datasets/t2ds/histogram?poly={rect_poly}&bins=128")
            assert bh == ph
        finally:
            stderr = stop_server(proc)
        # Geometry MUST NEVER appear in --access-log or stderr!
        assert "-74.02" not in stderr and "40.78" not in stderr and "poly=" not in stderr, stderr


def test_poly_wire_contract_400_405_422_and_healthy_recovery():
    """catches: wrong HTTP status codes (400/405/422), 422 latching corruption or incrementing 500 metrics, 304 bypassing 422 limits, bbox million-row export regressing, or split TCP headers breaking poly routing."""
    t_epoch = 1700000000
    # 66,000 points inside one square -> triggers >65,536 staged export row cap (422) for polygon, while bbox keeps 66,000!
    raw_big = [(-74.00 + (i % 200) * 0.0001, 40.71 + (i // 200) * 0.0001, t_epoch + (i % 10) * 60) for i in range(66000)]

    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        f_big = build_raw_dataset(work, "big", raw_big, fmt="v2", timed=True, time_step=60)
        f_unt = build_raw_dataset(work, "unt", [(-74.0, 40.7)], fmt="v2", timed=False)
        proc, port = start_server([f_big, f_unt])
        try:
            # Split HTTP request across tiny TCP chunks
            tri = "-74.05,40.69,-73.90,40.69,-73.97,40.80"
            raw_resp = raw_http(
                port,
                f"GET /api/datasets/big/count?poly={tri} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n".encode(),
                split_chunk=7,
            )
            assert raw_resp.startswith(b"HTTP/1.1 200 OK\r\n") and b'"count":66000' in raw_resp

            # 405 for POST across count, histogram, and export.csv with ?poly=
            for post_u in (
                f"/api/datasets/big/count?poly={tri}",
                f"/api/datasets/big/histogram?poly={tri}&bins=64",
                f"/api/datasets/big/export.csv?poly={tri}&limit=10",
            ):
                st, _, _ = http_req(port, post_u, method="POST")
                assert st == 405, (post_u, st)

            # 400s: mixed bbox+poly, missing, duplicate, %00, oversized+%ZZ, trailing comma, invalid topology, forbidden routes, untimed
            bad_urls = [
                f"/api/datasets/big/count?bbox=-74.1,40.6,-73.9,40.8&poly={tri}",
                "/api/datasets/big/count",
                f"/api/datasets/big/count?poly={tri}&poly={tri}",
                "/api/datasets/big/count?poly=0%00,0,1,0,0,1",
                "/api/datasets/big/count?poly=" + ("1" * 3200) + "%ZZ",
                "/api/datasets/big/count?poly=0,0,1,0,0,1,",
                "/api/datasets/big/count?poly=0,0,2,2,2,0,0,2",       # bow-tie
                "/api/datasets/big/count?poly=0,0,1,0,2,0,1,1",       # collinear
                "/api/datasets/big/count?poly=-100,0,100,0,0,10",     # span > 2^31
                "/api/datasets/big/count?poly=1e0,0,1,0,0,1",         # exponent
                f"/api/datasets/big/histogram?poly={tri}&bins=128&t0={t_epoch}&t1={t_epoch+60}",
                f"/api/datasets/unt/histogram?poly={tri}&bins=128",
                f"/api/datasets/unt/count?poly={tri}&t0={t_epoch}&t1={t_epoch+60}",
                f"/api/datasets/unt/export.csv?poly={tri}&include_time=1",
                f"/api/datasets/big/hotspots?poly={tri}",
                f"/tiles/big/0/0/0.png?poly={tri}",
                f"/tiles/big/0/0/0.counts?poly={tri}",
            ]
            for u in bad_urls:
                st, _, _ = http_req(port, u)
                assert st == 400, (u, st)

            # >= 8192-byte request line with ?poly= MUST still return 414 (not 422)!
            raw_414 = raw_http(
                port,
                f"GET /api/datasets/big/count?poly={'1' * 8200} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n".encode(),
            )
            assert raw_414.startswith(b"HTTP/1.1 414 "), raw_414[:64]

            # 64 vertices (200) vs 65 vertices (422 + no-store)
            verts64 = [f"{-74.0 + 0.05 * math.cos(2*math.pi*i/64):.5f},{40.72 + 0.05 * math.sin(2*math.pi*i/64):.5f}" for i in range(64)]
            p64 = ",".join(verts64)
            st, _, _ = http_req(port, f"/api/datasets/big/count?poly={p64}")
            assert st == 200
            p65 = p64 + ",-74.0,40.72"
            st, hdrs, body = http_req(port, f"/api/datasets/big/count?poly={p65}")
            assert st == 422 and "no-store" in hdrs.get("Cache-Control", ""), (st, hdrs, body)
            sth, hh, bh = http_req(port, f"/api/datasets/big/count?poly={p65}", method="HEAD")
            assert sth == 422 and bh == b"" and "no-store" in hh.get("Cache-Control", "")

            # 3200 decoded bytes (< 8192 request limit) -> 422 + no-store
            p3200 = ",".join(["-74.00000000000000000,40.700000000000000000"] * 80)
            assert 3200 <= len(p3200) < 7000
            st, hdrs, _ = http_req(port, f"/api/datasets/big/count?poly={p3200}")
            assert st == 422 and "no-store" in hdrs.get("Cache-Control", "")

            # Polygon export > 65,536 staged rows -> 422 with smaller-limit hint, BEFORE 304 on If-None-Match: *!
            big_sq = "-74.05,40.69,-73.90,40.69,-73.90,40.80,-74.05,40.80"
            st, hdrs, body = http_req(port, f"/api/datasets/big/export.csv?poly={big_sq}")
            assert st == 422 and b"limit" in body.lower() and "no-store" in hdrs.get("Cache-Control", ""), (st, body)
            st_w, _, _ = http_req(port, f"/api/datasets/big/export.csv?poly={big_sq}", headers={"If-None-Match": "*"})
            assert st_w == 422, f"If-None-Match:* must not bypass 422 export cap (got {st_w})"
            st_h, _, bh = http_req(port, f"/api/datasets/big/export.csv?poly={big_sq}", method="HEAD")
            assert st_h == 422 and bh == b""

            # Exact 65,536 staged rows succeeds for polygon; full 66,000 rows still succeeds for bbox!
            st, hdrs, body = http_req(port, f"/api/datasets/big/export.csv?poly={big_sq}&limit=65536")
            assert st == 200 and int(hdrs["X-Total-Points"]) == 66000 and int(hdrs["X-Rows"]) == 65536
            assert len(body.splitlines()) == 65537
            st, hdrs, _ = http_req(port, "/api/datasets/big/export.csv?bbox=-74.05,40.69,-73.90,40.80", method="HEAD")
            assert st == 200 and int(hdrs["X-Total-Points"]) == 66000 and int(hdrs["X-Rows"]) == 66000

            # Healthy recovery + /healthz 200 + /metrics code="422" > 0, ZERO 500s, ZERO corrupt latches!
            st, _, hbody = http_req(port, "/healthz")
            assert st == 200 and json.loads(hbody)["status"] == "ok"
            st, _, mbody = http_req(port, "/metrics")
            mtxt = mbody.decode("utf-8")
            assert st == 200
            assert 'code="422"' in mtxt, mtxt
            assert 'code="500"' not in mtxt, mtxt
            assert 'gpstiles_dataset_corrupt{dataset="big"} 0' in mtxt
        finally:
            stderr = stop_server(proc)
        assert "status=500" not in stderr, stderr


def test_poly_corrupt_mutated_precedence_ctime_disconnect_and_saturation():
    """catches: 422 or 304 overriding 500 on corrupt/mutated/ctime-tampered/in-flight datasets, v1 mmap SIGBUS on truncation, mid-flush mutation emitting 0-chunk terminator, ctime-only chmod breaking polygon queries, client disconnect wedging export workers, or polygon bursts starving tiles."""
    t_epoch = 1700000000
    raw_pts = [(-74.00 + (i % 100) * 0.0002, 40.71 + (i // 100) * 0.0002, t_epoch + (i % 20) * 60) for i in range(6000)]
    raw_big = [(-74.00 + (i % 320) * 0.0001, 40.71 + (i // 320) * 0.0001, t_epoch + (i % 20) * 60) for i in range(100000)]

    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        f_ok = build_raw_dataset(work, "okds", raw_pts, fmt="v2", timed=True, time_step=60)
        f_bigok = build_raw_dataset(work, "bigok", raw_big, fmt="v2", timed=True, time_step=60)
        f_mut = build_raw_dataset(work, "mutds", raw_pts, fmt="v2", timed=True, time_step=60)
        f_cor = build_raw_dataset(work, "cords", raw_pts, fmt="v2", timed=True, time_step=60)
        f_ct = build_raw_dataset(work, "cttamper", raw_pts, fmt="v2", timed=True, time_step=60)
        f_v1 = build_raw_dataset(work, "v1mut", [(p[0], p[1]) for p in raw_pts[:2000]], fmt="v1", timed=False)
        f_inf = build_raw_dataset(work, "inflight", raw_big[:67000], fmt="v2", timed=True, time_step=60)
        f_stm = build_raw_dataset(work, "streammut", raw_big[:67000], fmt="v2", timed=True, time_step=60)
        # Flip one byte inside superblock payload of cords (starts at offset 512) -> opens cleanly, fails CRC on read!
        cbytes = bytearray(f_cor.read_bytes())
        cbytes[540] ^= 0xFF
        f_cor.write_bytes(cbytes)

        proc, port = start_server([f_ok, f_bigok, f_mut, f_cor, f_ct, f_v1, f_inf, f_stm])
        try:
            sq = "-74.05,40.69,-73.90,40.69,-73.90,40.80,-74.05,40.80"
            p3200 = ",".join(["-74.00000000000000000,40.700000000000000000"] * 80)
            verts65 = ",".join([f"{-74.0 + 0.05 * math.cos(2*math.pi*i/64):.5f},{40.72 + 0.05 * math.sin(2*math.pi*i/64):.5f}" for i in range(64)] + ["-74.0,40.72"])
            verts64 = ",".join([f"{-74.0 + 0.05 * math.cos(2*math.pi*i/64):.5f},{40.72 + 0.05 * math.sin(2*math.pi*i/64):.5f}" for i in range(64)])

            # 1. Corrupt dataset: first read latches corrupt=1 (500); subsequent 422/304 candidates MUST stay 500!
            st, _, _ = http_req(port, f"/api/datasets/cords/count?poly={sq}")
            assert st == 500
            for path, hdrs in (
                (f"/api/datasets/cords/count?poly={sq}", {"If-None-Match": "*"}),
                (f"/api/datasets/cords/count?poly={p3200}", {}),
                (f"/api/datasets/cords/count?poly={verts65}", {}),
                (f"/api/datasets/cords/export.csv?poly={verts65}", {"If-None-Match": "*"}),
                (f"/api/datasets/cords/export.csv?poly={sq}", {"If-None-Match": "*"}),
            ):
                st, _, _ = http_req(port, path, headers=hdrs)
                assert st == 500, (path, st)

            # 2. Mutated v2 dataset (append byte -> size/mtime changes): MUST fail closed 500 ahead of 422/304!
            with open(f_mut, "ab") as fh:
                fh.write(b"\x00")
            for path, hdrs in (
                (f"/api/datasets/mutds/count?poly={sq}", {"If-None-Match": "*"}),
                (f"/api/datasets/mutds/count?poly={p3200}", {}),
                (f"/api/datasets/mutds/count?poly={verts65}", {}),
                (f"/api/datasets/mutds/export.csv?poly={sq}", {"If-None-Match": "*"}),
            ):
                st, _, _ = http_req(port, path, headers=hdrs)
                assert st == 500, (path, st)

            # 2b. Truncated v1 .gpt file: MUST fail closed 500 without touching mmap / SIGBUS (Codex H1)!
            st, _, body = http_req(port, f"/api/datasets/v1mut/count?poly={sq}")
            assert st == 200 and json.loads(body)["count"] == 2000
            f_v1.write_bytes(b"")
            st, _, _ = http_req(port, f"/api/datasets/v1mut/count?poly={sq}")
            assert st == 500
            st, _, _ = http_req(port, f"/api/datasets/v1mut/export.csv?poly={sq}")
            assert st == 500

            # 2c. ctime-only header tamper (utime restored): >3199 B poly MUST return 500, NOT 422 (Helium L3)!
            st, _, _ = http_req(port, f"/api/datasets/cttamper/count?poly={sq}")
            assert st == 200
            st_before = os.stat(f_ct)
            with open(f_ct, "r+b") as fh:
                fh.seek(8)
                fh.write(b"\xFF\xFF")
            os.utime(f_ct, ns=(st_before.st_atime_ns, st_before.st_mtime_ns))
            st, _, _ = http_req(port, f"/api/datasets/cttamper/count?poly={p3200}")
            assert st == 500, f"ctime-only header tamper on >3199B poly returned {st}, expected 500"

            def wait_metric(substr, timeout_s=5.0):
                end_t = time.monotonic() + timeout_s
                while time.monotonic() < end_t:
                    _, _, mb = http_req(port, "/metrics")
                    if substr in mb.decode("utf-8"):
                        return True
                    time.sleep(0.02)
                return False

            # 2d. Queued/in-flight >65536 polygon export mutated WITHOUT any /healthz call MUST return 500, NOT 422 (Codex R2 H2)!
            blockers = []
            q_res = []
            th = None
            try:
                for _ in range(4):
                    bs = socket.create_connection(("127.0.0.1", port), timeout=5)
                    bs.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    bs.sendall(f"GET /api/datasets/bigok/export.csv?bbox=-74.05,40.69,-73.90,40.80&include_time=1 HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n".encode())
                    _ = bs.recv(64)
                    blockers.append(bs)
                assert wait_metric('gpstiles_workers_busy{pool="export"} 4'), "4 export workers did not saturate"
                def run_inflight():
                    q_res.append(http_req(port, f"/api/datasets/inflight/export.csv?poly={sq}"))
                th = threading.Thread(target=run_inflight)
                th.start()
                assert wait_metric('gpstiles_queue_depth{queue="export"} 1'), "5th export did not queue"
                # Mutate on disk directly with NO /healthz call!
                with open(f_inf, "ab") as fh:
                    fh.write(b"\x00")
            finally:
                for bs in blockers:
                    bs.close()
            if th is not None:
                th.join(timeout=10)
            assert q_res and q_res[0][0] == 500, f"in-flight mutated polygon export (no /healthz) returned {q_res}"

            # 2e. Backpressured chunked polygon export mutated mid-flush WITHOUT /healthz MUST abort WITHOUT 0\r\n\r\n (Codex R2 H2)!
            assert wait_metric('gpstiles_workers_busy{pool="export"} 0'), "export workers did not drain"
            with socket.create_connection(("127.0.0.1", port), timeout=10) as ss:
                ss.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                ss.sendall(f"GET /api/datasets/streammut/export.csv?poly={sq}&limit=65536&include_time=1 HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n".encode())
                first = ss.recv(256)
                assert first.startswith(b"HTTP/1.1 200 OK\r\n"), first
                assert wait_metric('gpstiles_workers_busy{pool="export"} 1'), "streammut export not active mid-stream"
                # Mutate on disk directly with NO /healthz call!
                with open(f_stm, "ab") as fh:
                    fh.write(b"\x00")
                chunks = [first]
                while True:
                    b = ss.recv(65536)
                    if not b:
                        break
                    chunks.append(b)
                full_stream = b"".join(chunks)
                assert not full_stream.endswith(b"0\r\n\r\n"), "mid-flush mutated export (no /healthz) emitted 0-chunk terminator!"

            # 2f. ctime-only header tamper (utime restored) on queued >65536 polygon export WITHOUT /healthz -> 500 (Codex R2 M2)!
            f_ct2 = build_raw_dataset(work, "ctinf", raw_big[:67000], fmt="v2", timed=True, time_step=60)
            proc2, port2 = start_server([f_bigok, f_ct2])
            try:
                def wait_m2(substr):
                    end_t = time.monotonic() + 5.0
                    while time.monotonic() < end_t:
                        _, _, mb = http_req(port2, "/metrics")
                        if substr in mb.decode("utf-8"):
                            return True
                        time.sleep(0.02)
                    return False
                blk2, q2, th2 = [], [], None
                try:
                    for _ in range(4):
                        bs = socket.create_connection(("127.0.0.1", port2), timeout=5)
                        bs.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                        bs.sendall(f"GET /api/datasets/bigok/export.csv?bbox=-74.05,40.69,-73.90,40.80&include_time=1 HTTP/1.1\r\nHost: 127.0.0.1:{port2}\r\nConnection: close\r\n\r\n".encode())
                        _ = bs.recv(64)
                        blk2.append(bs)
                    assert wait_m2('gpstiles_workers_busy{pool="export"} 4')
                    th2 = threading.Thread(target=lambda: q2.append(http_req(port2, f"/api/datasets/ctinf/export.csv?poly={sq}")))
                    th2.start()
                    assert wait_m2('gpstiles_queue_depth{queue="export"} 1')
                    st_b = os.stat(f_ct2)
                    with open(f_ct2, "r+b") as fh:
                        fh.seek(8)
                        fh.write(b"\xFF\xFF")
                    os.utime(f_ct2, ns=(st_b.st_atime_ns, st_b.st_mtime_ns))
                finally:
                    for bs in blk2:
                        bs.close()
                if th2 is not None:
                    th2.join(timeout=10)
                assert q2 and q2[0][0] == 500, f"ctime-only tampered queued polygon export returned {q2}"
            finally:
                stop_server(proc2)

            # 3. Healthy ctime-only chmod on okds: polygon count/histogram/export continue returning 200 exact!
            os.chmod(f_ok, 0o644)
            st, _, body = http_req(port, f"/api/datasets/okds/count?poly={sq}")
            assert st == 200 and json.loads(body)["count"] == 6000
            st, _, body = http_req(port, f"/api/datasets/okds/histogram?poly={sq}&bins=64")
            assert st == 200 and json.loads(body)["total"] == 6000

            # 4. Mid-stream client disconnect during polygon export leaves export workers healthy.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
                sock.sendall(f"GET /api/datasets/okds/export.csv?poly={sq}&include_time=1 HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n".encode())
                _ = sock.recv(256)
            st, hdrs, _ = http_req(port, f"/api/datasets/okds/export.csv?poly={sq}&limit=10")
            assert st == 200 and int(hdrs["X-Rows"]) == 10

            # 5. Concurrent overlapping polygon count burst + tile fetches: tiles succeed AND >= 4 polygon counts succeed!
            barrier = threading.Barrier(12)
            def fetch_synced(p):
                barrier.wait(timeout=5)
                return http_req(port, p)[0]

            paths = [f"/api/datasets/okds/count?poly={verts64}" for _ in range(6)] + ["/tiles/okds/0/0/0.png" for _ in range(6)]
            with concurrent.futures.ThreadPoolExecutor(max_workers=12) as ex:
                codes = list(ex.map(fetch_synced, paths))
            assert all(c in (200, 503) for c in codes[:6]), codes
            assert sum(1 for c in codes[:6] if c == 200) >= 4, codes
            assert all(c == 200 for c in codes[6:]), codes[6:]

            # 6. Per-conn poly_buf isolation: 96 alternating pipelined counts across 8 concurrent clients
            #    with DISTINCT polygons & DISTINCT expected counts (Codex R2 L2)!
            poly_a = "-74.001,40.709,-73.991,40.709,-73.991,40.721,-74.001,40.721"
            poly_b = "-74.05,40.69,-73.90,40.69,-73.90,40.80,-74.05,40.80"
            want_a = json.loads(http_req(port, f"/api/datasets/okds/count?poly={poly_a}")[2])["count"]
            want_b = json.loads(http_req(port, f"/api/datasets/okds/count?poly={poly_b}")[2])["count"]
            assert 0 < want_a < want_b == 6000, (want_a, want_b)

            pipe_bar = threading.Barrier(8)
            def run_pipelined_client(cid):
                pipe_bar.wait(timeout=5)
                reqs = []
                wants = []
                for k in range(12):
                    use_a = ((cid + k) % 2) == 0
                    p = poly_a if use_a else poly_b
                    wants.append(want_a if use_a else want_b)
                    conn_h = "close" if k == 11 else "keep-alive"
                    reqs.append(f"GET /api/datasets/okds/count?poly={p} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: {conn_h}\r\n\r\n".encode())
                raw = raw_http(port, b"".join(reqs))
                # Parse all 12 JSON bodies in exact pipeline order (ignoring any 503 under burst)
                counts = [int(m) for m in re.findall(rb'"count":(\d+)', raw)]
                statuses = [int(m) for m in re.findall(rb"HTTP/1\.1 (\d{3}) ", raw)]
                assert len(statuses) == 12 or 503 in statuses, (cid, statuses)
                ci = 0
                for s_code, w_cnt in zip(statuses, wants):
                    if s_code == 200:
                        assert counts[ci] == w_cnt, (cid, counts[ci], w_cnt)
                        ci += 1
                    else:
                        assert s_code == 503, (cid, s_code)
                return ci

            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                ok_counts = list(ex.map(run_pipelined_client, range(8)))
            assert sum(ok_counts) >= 64, ok_counts
        finally:
            stop_server(proc)


def run_cli(args, check=True):
    return subprocess.run([BIN, *map(str, args)], capture_output=True, text=True, check=check)


def test_cli_poly_count():
    """catches: counting a polygon's box, dropping its edges or ignoring time or a manifest segment."""
    rng = random.Random(42)
    ring = "1,1,4,1,1,4"
    points = [(1, 1, 10), (2, 1, 11), (1, 2, 12), (2, 2, 13), (4, 4, 14)]
    points += [(rng.uniform(0, 5), rng.uniform(0, 5), 15 + i) for i in range(200)]
    projected = [(poly_rules.world_x_point(x), poly_rules.world_y(y), t) for x, y, t in points]
    kind, vertices = poly_rules.parse_poly(ring)
    assert kind == "ok"
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        lonlat = [(x, y) for x, y, _ in points]
        v1 = build_raw_dataset(work, "v1", lonlat, "v1", False)
        untimed = build_raw_dataset(work, "untimed", lonlat, timed=False)
        timed = build_raw_dataset(work, "timed", points, time_step=1)
        segments = [build_raw_dataset(work, f"seg{i}", rows, grid="0:1")
                    for i, rows in enumerate((points[:100], points[100:]))]
        manifest = work / "all.gpsm"
        run_cli(["manifest", "add", manifest, *segments])
        for dataset in (v1, untimed, timed, manifest):
            for window in (None, (11, 164), (300, 400)):
                args = ["count", dataset, "--poly", ring, "--cache-mib", "1", "--repeat", "2", "--explain"]
                if window:
                    args += ["--t0", window[0], "--t1", window[1]]
                result = run_cli(args, check=False)
                if dataset in (v1, untimed) and window:
                    assert result.returncode == 2 and "has no time index" in result.stderr
                    continue
                expected = sum(poly_rules.covers(vertices, (x, y)) and
                               (window is None or window[0] <= t <= window[1]) for x, y, t in projected)
                assert result.returncode == 0, result.stderr
                count, explain = result.stdout.splitlines()
                assert count == f"points={expected}" and explain.startswith("explain: chunk_reads=")


def test_cli_poly_refusals():
    """catches: mixed shapes, malformed rings, invalid times, size limits or corrupt data returning a count."""
    ring = "1,1,4,1,1,4"
    with tempfile.TemporaryDirectory() as td:
        dataset = build_raw_dataset(pathlib.Path(td), "points", [(1 + i / 200, 2, i) for i in range(200)])
        for args, reason in [
            ([], "missing arguments"),
            (["--poly"], "--poly"),
            (["--poly", ring, "0", "0", "0"], "Z X Y"),
            (["0", "0", "0", "--bbox", "0,0,5,5"], "Z X Y"),
            (["--bbox", "0,0,5,5", "--poly", ring], "--poly"),
            (["--poly", ring, "--bbox", "0,0,5,5"], "--bbox"),
            (["--poly", ring, "--poly", ring], "--poly"),
            (["--poly", ring, "--t0", "1"], "must both be given"),
            (["--poly", ring, "--t0", "2", "--t1", "1"], "must be <="),
            # A polygon's shape is judged last, as by the server.
            (["--poly", "1,1,2,2", "--t0", "1"], "must both be given"),
            (["--poly", ",".join(["1,1"] * 65), "--t0", "2", "--t1", "1"], "must be <="),
            (["--poly", ""], "poly must list 3 to 64 lon,lat vertices"),
        ]:
            result = run_cli(["count", dataset, *args], check=False)
            assert result.returncode == 2 and reason in result.stderr and not result.stdout
        for bad, reason in (("1,1,2", "invalid polygon"),
                            ("1e-07,1,2,1,2,2", "invalid polygon"),
                            ("1,1,2,2", "a polygon has 3 to 64 corners"),
                            ("1,1,1,1,2,2", "two corners of the polygon are at one place"),
                            ("1,1,2,1,3,1", "three corners in a row are on one line"),
                            ("1,1,4,4,1,4,4,1", "two sides of the polygon cross or touch"),
                            ("181,1,2,1,2,2", "a corner of the polygon is outside the map"),
                            ("-100,1,100,1,2,2", "the polygon is wider than 180 degrees")):
            result = run_cli(["count", dataset, "--poly", bad], check=False)
            assert result.returncode == 2 and f"({reason})" in result.stderr and not result.stdout, (bad, result.stderr)
        for poly, reason in (("1" * 3200, "poly exceeds 3199 decoded bytes"),
                             (",".join(["1,1"] * 65), "polygon exceeds 64 vertices")):
            result = run_cli(["count", dataset, "--poly", poly], check=False)
            assert result.returncode == 1 and result.stderr == f"gpstiles count: {dataset}: {reason}\n"
            assert not result.stdout
        data = bytearray(dataset.read_bytes())
        data[540] ^= 0xff
        dataset.write_bytes(data)
        result = run_cli(["count", dataset, "--poly", ring], check=False)
        assert result.returncode == 1 and "checksum mismatch or read error" in result.stderr and not result.stdout


def test_cli_poly_work_limit():
    """catches: reporting the polygon work limit as corruption or printing a partial count."""
    # Points along the last edge spend the geometry budget before the query can finish.
    arc = [(math.cos(math.pi * i / 63), 1 + math.sin(math.pi * i / 63)) for i in range(64)]
    ring = ",".join(f"{x:.8f},{y:.8f}" for x, y in arc)
    points = [(i / 70000 - 1, 1, 0) for i in range(140000)]
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        segment = build_raw_dataset(work, "seg", points, grid="0:1")
        manifest = work / "all.gpsm"
        run_cli(["manifest", "add", manifest, segment])
        for dataset in (segment, manifest):
            result = run_cli(["count", dataset, "--poly", ring], check=False)
            assert result.returncode == 1 and not result.stdout, result
            assert result.stderr == f"gpstiles count: {dataset}: polygon query exceeded work budget\n"


def test_cli_poly_out_of_memory():
    """catches: treating a failed polygon interval allocation as corrupt data or returning a partial count."""
    fault_bin = os.environ.get("GPSTILES_FI_BIN")
    if not fault_bin:
        return "SKIPPED: needs the fault-injection binary"
    with tempfile.TemporaryDirectory() as td:
        dataset = build_raw_dataset(pathlib.Path(td), "v1", [(1, 1)], "v1", False)
        cmd = [fault_bin, "count", str(dataset), "--cache-mib", "0", "--poly", "1,1,4,1,1,4"]
        # On v1 the last allocation is the first interval for the matching point.
        probe = subprocess.run(cmd, env=dict(os.environ, GPSTILES_FAULT="count"),
                               capture_output=True, text=True, check=True)
        last = int(re.search(r"FI_COUNTS alloc=(\d+)", probe.stderr).group(1))
        result = subprocess.run(cmd, env=dict(os.environ, GPSTILES_FAULT=f"alloc:{last}:enomem"),
                                capture_output=True, text=True)
        assert result.returncode == 1 and not result.stdout
        assert f"gpstiles count: {dataset}: out of memory\n" in result.stderr

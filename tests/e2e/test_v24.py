"""End-to-end tests for Step 33: GPSCNT1 compressed numerical .counts tiles (v1 .gpt & v2 .gpt2
untimed/timed parity, split-window cell-by-cell additivity, full .png/.counts cache/ETag/inline-304/
ctime/corrupt parity matrix), TileJSON 3.0.0 (/api/datasets/{id}/tilejson.json), and opt-in
--allow-frame-origin CSP embedding protection."""
import http.client
import json
import math
import os
import pathlib
import struct
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = os.environ.get("GPSTILES_BIN", "build/gpstiles")

sys.path.insert(0, str(ROOT / "tools"))
import format_ref  # noqa: E402


class Server:
    """Starts `gpstiles serve --port 0 ...` with optional extra CLI flags and stops it on exit."""

    def __init__(self, *files, extra_args=()):
        self.files = [str(f) for f in files]
        self.extra_args = list(extra_args)
        self.proc = None
        self.port = None

    def __enter__(self):
        cmd = [BIN, "serve", "--port", "0", *self.extra_args, *self.files]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.proc.stdout.readline().strip()
        if not line.startswith("gpstiles serve: http://"):
            err = self.proc.stderr.read()
            self.proc.kill()
            raise RuntimeError(f"server failed to start: {line!r} stderr={err!r}")
        self.port = int(line.rsplit(":", 1)[1].rstrip("/"))
        return self

    def __exit__(self, *exc):
        if self.proc is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()

    def req(self, method, path, headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        try:
            conn.request(method, path, headers=headers or {})
            r = conn.getresponse()
            body = r.read()
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            return r.status, hdrs, body
        finally:
            conn.close()


def world_x(lon):
    if lon == 180.0:
        return 0
    u = math.floor((lon + 180.0) / 360.0 * 4294967296.0)
    return min(max(u, 0), 0xFFFFFFFF)


def world_y(lat):
    pi = 3.14159265358979323846
    u = math.floor((1.0 - math.asinh(math.tan(lat * (pi / 180.0))) / pi) / 2.0 * 4294967296.0)
    return min(max(u, 0), 0xFFFFFFFF)


def compact8(c):
    c &= 0x5555
    c = (c | (c >> 1)) & 0x3333
    c = (c | (c >> 2)) & 0x0F0F
    c = (c | (c >> 4)) & 0x00FF
    return c


def nz_morton_to_rowmajor(nz_morton):
    grid = [0] * 65536
    for c, v in nz_morton.items():
        px = compact8(c)
        py = compact8(c >> 1)
        grid[py * 256 + px] = v
    return grid


def tile_bbox(z, x, y):
    n = 1 << z
    lon0 = (x / n) * 360.0 - 180.0
    lon1 = ((x + 1) / n) * 360.0 - 180.0
    # Use tiny inward epsilon inside pixel bounds? No: compute exact world units -> lon/lat via /count or exact cell check
    pi = 3.14159265358979323846
    lat_n = math.degrees(math.atan(math.sinh(pi * (1.0 - 2.0 * (y / n)))))
    lat_s = math.degrees(math.atan(math.sinh(pi * (1.0 - 2.0 * ((y + 1) / n)))))
    return lon0, lat_s, lon1, lat_n


def build_fixture(tmp, name, rows, fmt="v2", timed=False, step=60):
    raw_f = tmp / f"{name}.bin"
    pts_f = tmp / f"{name}.pts"
    ext = "gpt2" if fmt == "v2" else "gpt"
    out_f = tmp / f"{name}.{ext}"
    if timed:
        raw_f.write_bytes(b"".join(struct.pack("<ddq", lon, lat, ts) for lon, lat, ts in rows))
        subprocess.run([BIN, "import", "--raw", "24", "--strict", "-o", str(pts_f), str(raw_f)],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run([BIN, "build", "--format", "v2", "--time-step", str(step), "-o", str(out_f), str(pts_f)],
                       check=True, stdout=subprocess.DEVNULL)
    else:
        raw_f.write_bytes(b"".join(struct.pack("<dd", lon, lat) for lon, lat, *_ in rows))
        subprocess.run([BIN, "import", "--raw", "16", "--strict", "-o", str(pts_f), str(raw_f)],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run([BIN, "build", "--format", fmt, "-o", str(out_f), str(pts_f)],
                       check=True, stdout=subprocess.DEVNULL)
    return out_f


def test_counts_tiles_v1_v2_timed_oracle_and_split_additivity():
    """catches: GPSCNT1 .counts tiles disagreeing cell-by-cell with raw coordinate projection across v1 .gpt,
    v2 untimed, and v2 timed (pyramid + superblock tiles), violating [a,m]+[m+1,b]==[a,b] time additivity,
    emitting Content-Encoding, or accepting forbidden ?max / ?t0b / ?t1b params (step 33)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        epoch = 1704067200
        step = 60
        rows = []
        # Cluster around NYC & Beijing across 12 time buckets + global scatter
        for i in range(6000):
            if i < 3000:
                lon = -74.02 + (i % 50) * 0.0011
                lat = 40.70 + ((i // 50) % 60) * 0.0009
            elif i < 5500:
                lon = 116.30 + (i % 50) * 0.0013
                lat = 39.85 + ((i // 50) % 50) * 0.0011
            else:
                lon = -150.0 + ((i * 79) % 300)
                lat = -50.0 + ((i * 53) % 100)
            ts = epoch + (i % 12) * step
            rows.append((lon, lat, ts))

        f_v1 = build_fixture(tmp, "ds_v1", rows, fmt="v1", timed=False)
        f_v2 = build_fixture(tmp, "ds_v2", rows, fmt="v2", timed=False)
        f_tm = build_fixture(tmp, "ds_tm", rows, fmt="v2", timed=True, step=step)

        # Precompute exact world coords for oracle (excluding Null-Island (0.0, 0.0) skipped_zero)
        wpts = [(world_x(lon), world_y(lat), ts) for lon, lat, ts in rows if not (lon == 0.0 and lat == 0.0)]

        def oracle_grid(z, tx, ty, t0=None, t1=None):
            grid = [0] * 65536
            sh_t = 32 - z
            sh_p = 24 - z
            total = 0
            for wx, wy, ts in wpts:
                if t0 is not None and not (t0 <= ts <= t1):
                    continue
                if (wx >> sh_t) == tx and (wy >> sh_t) == ty:
                    px = (wx >> sh_p) & 255
                    py = (wy >> sh_p) & 255
                    grid[py * 256 + px] += 1
                    total += 1
            return total, grid

        # Pick diverse tiles across zooms 0, 2, 6, 10, 12 covering NYC, Beijing, and empty ocean!
        sample_tiles = [(0, 0, 0), (2, 1, 1), (2, 3, 1), (2, 0, 3)]
        for z in (6, 10, 12):
            for lon, lat in ((-74.00, 40.72), (116.33, 39.88), (-30.0, -20.0)):
                tx = world_x(lon) >> (32 - z)
                ty = world_y(lat) >> (32 - z)
                sample_tiles.append((z, tx, ty))

        with Server(f_v1, f_v2, f_tm) as srv:
            # 1. Untimed exact pixel parity across v1 .gpt, v2 .gpt2, and timed v2 (unfiltered)
            for z, tx, ty in sample_tiles:
                want_total, want_grid = oracle_grid(z, tx, ty)
                bodies = {}
                for ds_id in ("ds_v1", "ds_v2", "ds_tm"):
                    st, hdrs, body = srv.req("GET", f"/tiles/{ds_id}/{z}/{tx}/{ty}.counts")
                    assert st == 200, (ds_id, z, tx, ty, st, body)
                    assert hdrs["content-type"] == "application/vnd.gpstiles.counts", hdrs
                    assert "content-encoding" not in hdrs, hdrs
                    assert int(hdrs["x-points"]) == want_total, (ds_id, hdrs["x-points"], want_total)
                    dec = format_ref.decode_counts(body)
                    assert (dec["z"], dec["x"], dec["y"], dec["flags"], dec["count"]) == (z, tx, ty, 0, want_total), dec
                    got_grid = nz_morton_to_rowmajor(dec["nz_morton"])
                    assert got_grid == want_grid, (ds_id, z, tx, ty, "pixel mismatch vs Python oracle")
                    bodies[ds_id] = body
                # v1, v2 untimed, and v2 timed unfiltered must emit byte-identical GPSCNT1 payloads!
                assert bodies["ds_v1"] == bodies["ds_v2"] == bodies["ds_tm"], (z, tx, ty)

            # 2. Timed cell-by-cell split additivity: [a, m] + [m+1, b] == [a, b]
            a_t = epoch + 2 * step
            m_t = epoch + 5 * step
            m1_t = epoch + 6 * step
            b_t = epoch + 10 * step
            for z, tx, ty in sample_tiles:
                st_ab, h_ab, b_ab = srv.req("GET", f"/tiles/ds_tm/{z}/{tx}/{ty}.counts?t0={a_t}&t1={b_t}")
                st_am, h_am, b_am = srv.req("GET", f"/tiles/ds_tm/{z}/{tx}/{ty}.counts?t0={a_t}&t1={m_t}")
                st_mb, h_mb, b_mb = srv.req("GET", f"/tiles/ds_tm/{z}/{tx}/{ty}.counts?t0={m1_t}&t1={b_t}")
                assert (st_ab, st_am, st_mb) == (200, 200, 200)
                d_ab = format_ref.decode_counts(b_ab)
                d_am = format_ref.decode_counts(b_am)
                d_mb = format_ref.decode_counts(b_mb)
                assert d_ab["flags"] == 1 and d_ab["t0"] == a_t and d_ab["t1"] == b_t
                g_ab = nz_morton_to_rowmajor(d_ab["nz_morton"])
                g_am = nz_morton_to_rowmajor(d_am["nz_morton"])
                g_mb = nz_morton_to_rowmajor(d_mb["nz_morton"])
                assert [g_am[k] + g_mb[k] for k in range(65536)] == g_ab, (z, tx, ty)
                want_ab, want_g_ab = oracle_grid(z, tx, ty, a_t, b_t)
                assert d_ab["count"] == want_ab and int(h_ab["x-points"]) == want_ab and g_ab == want_g_ab

            # 3. Full signed int64 t0/t1 range outside import domain works consistently on GET 200 & If-None-Match: * 304!
            min_i64, max_i64 = -(1 << 63), (1 << 63) - 1
            st_x, hx, bx = srv.req("GET", f"/tiles/ds_tm/0/0/0.counts?t0={min_i64}&t1={max_i64}")
            assert st_x == 200 and int(hx["x-points"]) == len(wpts), (st_x, hx)
            dx = format_ref.decode_counts(bx)
            assert dx["flags"] == 1 and dx["t0"] == min_i64 and dx["t1"] == max_i64 and dx["count"] == len(wpts), dx
            st_xw, _, _ = srv.req("GET", f"/tiles/ds_tm/0/0/0.counts?t0={min_i64}&t1={max_i64}", {"If-None-Match": "*"})
            assert st_xw == 304

            # 4. Forbidden query params on .counts -> 400
            for bad_q in ("?max=10", f"?t0={a_t}&t1={m_t}&t0b={m1_t}&t1b={b_t}", "?bogus=1"):
                st, _, body = srv.req("GET", f"/tiles/ds_tm/0/0/0.counts{bad_q}")
                assert st == 400 and b"counts tiles take optional t0, t1, where, of, v" in body, (bad_q, st, body)


def test_counts_vs_png_cache_etag_inline304_corrupt_and_ctime_parity():
    """catches: .png/.counts ETag or inline-304 cache collision, broken ?v= immutable caching, missing
    inline-304 (0 preads), ctime-only chmod failing to bypass inline-304, or corrupt .gpt2 failing open
    on .counts (step 33)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        epoch = 1704067200
        rows = [(-74.0 + (i % 40) * 0.002, 40.7 + (i // 40) * 0.002, epoch + (i % 6) * 60) for i in range(800)]
        f_v2 = build_fixture(tmp, "par", rows, fmt="v2", timed=True, step=60)
        f_mut = build_fixture(tmp, "parmut", rows, fmt="v2", timed=True, step=60)
        f_v1 = build_fixture(tmp, "parv1", rows, fmt="v1", timed=False)

        with Server(f_v2, f_mut, f_v1, extra_args=("--cors", "*")) as srv:
            st, _, ds_body = srv.req("GET", "/api/datasets/par")
            assert st == 200
            vtag = json.loads(ds_body)["v"]
            bad_v = "0" * 32 if vtag != "0" * 32 else "1" * 32

            # 1. Warm .png first -> .counts MUST NOT collide in ETag or inline-304 cache!
            st_p, hp, _ = srv.req("GET", f"/tiles/par/0/0/0.png?v={vtag}")
            st_c, hc, bc = srv.req("GET", f"/tiles/par/0/0/0.counts?v={vtag}")
            assert st_p == 200 and st_c == 200
            assert hp["etag"] != hc["etag"], (hp["etag"], hc["etag"])
            assert hp["cache-control"] == hc["cache-control"] == "private, max-age=31536000, immutable"
            assert hc["access-control-allow-origin"] == "*"
            assert "X-Points" in hc["access-control-expose-headers"] and "ETag" in hc["access-control-expose-headers"]
            # Sending PNG's ETag to .counts must return 200 (not 304!)
            st_cross, _, _ = srv.req("GET", f"/tiles/par/0/0/0.counts?v={vtag}", {"If-None-Match": hp["etag"]})
            assert st_cross == 200

            # 2. Full (v_match, v_mismatch, v_absent) x (GET 200, HEAD 200, inline 304, wildcard *) parity!
            def read_inline304_metric():
                _, _, mb = srv.req("GET", "/metrics")
                for ln in mb.decode().splitlines():
                    if ln.startswith("gpstiles_tile_304_inline_total "):
                        return int(ln.split()[-1])
                raise AssertionError("missing gpstiles_tile_304_inline_total")

            for ext, want_ct in ((".png", "image/png"), (".counts", "application/vnd.gpstiles.counts")):
                for qs, want_cc in (
                    (f"?v={vtag}", "private, max-age=31536000, immutable"),
                    (f"?v={bad_v}", "private, no-cache"),
                    ("", "private, no-cache"),
                ):
                    path = f"/tiles/par/0/0/0{ext}{qs}"
                    st_g, hg, bg = srv.req("GET", path)
                    assert st_g == 200 and hg["content-type"] == want_ct and hg["cache-control"] == want_cc
                    st_h, hh, bh = srv.req("HEAD", path)
                    assert st_h == 200 and bh == b"" and int(hh["content-length"]) == len(bg)
                    assert hh["etag"] == hg["etag"] and hh["cache-control"] == want_cc

                    # Reactor-inline 304 (0 preads!)
                    m_before = read_inline304_metric()
                    st_304, h304, b304 = srv.req("GET", path, {"If-None-Match": hg["etag"]})
                    m_after = read_inline304_metric()
                    assert st_304 == 304 and b304 == b"" and h304["cache-control"] == want_cc
                    assert 'inline;dur=' in h304.get("server-timing", "") and 'reads;desc="0"' in h304.get("server-timing", ""), h304
                    assert m_after == m_before + 1, (ext, qs, m_before, m_after)

                    # Wildcard * must bypass inline-304 (runs worker CRC check) and return 304
                    m_w0 = read_inline304_metric()
                    st_w, hw, _ = srv.req("GET", path, {"If-None-Match": "*"})
                    m_w1 = read_inline304_metric()
                    assert st_w == 304 and m_w1 == m_w0 and hw["cache-control"] == want_cc

            # 3. v1 .gpt .counts supports GET/HEAD/304 without immutable
            st_v1, h_v1, b_v1 = srv.req("GET", "/tiles/parv1/0/0/0.counts")
            assert st_v1 == 200 and h_v1["cache-control"] == "private, no-cache"
            st_v1_304, _, _ = srv.req("GET", "/tiles/parv1/0/0/0.counts", {"If-None-Match": h_v1["etag"]})
            assert st_v1_304 == 304

            # 4. Verify Prometheus metrics include counts_tile & tilejson without altering existing tile series
            _, _, metrics_txt = srv.req("GET", "/metrics")
            mt = metrics_txt.decode()
            assert 'gpstiles_http_requests_total{route="counts_tile",code="200"}' in mt
            assert 'gpstiles_http_requests_total{route="counts_tile",code="304"}' in mt
            assert 'gpstiles_http_requests_total{route="tile",code="304"}' in mt

            def read_metric(prefix):
                _, _, mb = srv.req("GET", "/metrics")
                for ln in mb.decode().splitlines():
                    if ln.startswith(prefix):
                        return int(ln.split()[-1])
                raise AssertionError(f"missing {prefix}")

            # 5. ctime-only chmod (mtime preserved) invalidates inline-304 on .counts (exact ctime_changed +1 delta),
            #    then re-warms cleanly on next 200/304.
            ct_before = read_metric('gpstiles_tile_304_bypass_total{reason="ctime_changed"} ')
            st_os = os.stat(f_v2)
            time.sleep(0.02)
            os.chmod(f_v2, 0o600)
            os.utime(f_v2, ns=(st_os.st_atime_ns, st_os.st_mtime_ns))
            m_c0 = read_inline304_metric()
            st_ct, h_ct, _ = srv.req("GET", f"/tiles/par/0/0/0.counts?v={vtag}", {"If-None-Match": hc["etag"]})
            m_c1 = read_inline304_metric()
            ct_after = read_metric('gpstiles_tile_304_bypass_total{reason="ctime_changed"} ')
            assert st_ct == 304 and m_c1 == m_c0  # bypassed inline-304 after ctime bump!
            assert ct_after == ct_before + 1, (ct_before, ct_after)

            # 6. True CRC corruption latch (restore nanosecond mtime after flipping superblock byte -> mutated stays 0,
            #    corrupt becomes 1, and BOTH .counts and tilejson.json fail closed 500 + no-store!).
            st_pre = os.stat(f_v2)
            time.sleep(0.02)  # Linux counts a file's time of change in steps of up to 10 ms
            with open(f_v2, "r+b") as fh:
                fh.seek(520)
                b0 = fh.read(1)
                fh.seek(520)
                fh.write(bytes([b0[0] ^ 0xFF]))
            os.utime(f_v2, ns=(st_pre.st_atime_ns, st_pre.st_mtime_ns))
            st_err, h_err, _ = srv.req("GET", f"/tiles/par/0/0/0.counts?v={vtag}")
            assert st_err == 500 and h_err["cache-control"] == "no-store", (st_err, h_err)
            assert read_metric('gpstiles_dataset_corrupt{dataset="par"} ') == 1
            assert read_metric('gpstiles_dataset_mutated{dataset="par"} ') == 0
            st_tj_bad, h_tj_bad, _ = srv.req("GET", "/api/datasets/par/tilejson.json")
            assert st_tj_bad == 500 and h_tj_bad["cache-control"] == "no-store", (st_tj_bad, h_tj_bad)

            # 7. Separate mutation latch check (mtime bump without corrupting data -> mutated == 1, .counts & tilejson -> 500).
            st_m0 = os.stat(f_mut)
            os.utime(f_mut, ns=(st_m0.st_atime_ns, st_m0.st_mtime_ns + 2_000_000_000))
            st_m_err, h_m_err, _ = srv.req("GET", "/tiles/parmut/0/0/0.counts")
            assert st_m_err == 500 and h_m_err["cache-control"] == "no-store", (st_m_err, h_m_err)
            assert read_metric('gpstiles_dataset_mutated{dataset="parmut"} ') == 1
            st_mtj, h_mtj, _ = srv.req("GET", "/api/datasets/parmut/tilejson.json")
            assert st_mtj == 500 and h_mtj["cache-control"] == "no-store", (st_mtj, h_mtj)


def test_tilejson_schema_host_etag_304_and_errors():
    """catches: invalid TileJSON 3.0.0 schema, relative URLs instead of validated Host, leaking ?v= on v1,
    broken empty-dataset bounds/center, missing ETag/304, accepting query strings, or wrong Host not returning
    403 (step 33)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        epoch = 1704067200
        rows = [(-74.006, 40.7128, epoch), (-73.98, 40.75, epoch + 120), (-73.95, 40.72, epoch + 300)]
        f_empty = build_fixture(tmp, "empty2", [], fmt="v2", timed=False)
        f_one1 = build_fixture(tmp, "one1", [(-74.0, 40.7, epoch)], fmt="v1", timed=False)
        f_one2 = build_fixture(tmp, "one2", [(-74.0, 40.7, epoch)], fmt="v2", timed=True, step=60)
        f_v1 = build_fixture(tmp, "plain1", rows, fmt="v1", timed=False)
        f_v2 = build_fixture(tmp, "timed2", rows, fmt="v2", timed=True, step=60)

        with Server(f_empty, f_one1, f_one2, f_v1, f_v2, extra_args=("--allow-host", "maps.example.com")) as srv:
            # 1. Timed v2 TileJSON with default Host
            st, hdrs, body = srv.req("GET", "/api/datasets/timed2/tilejson.json")
            assert st == 200 and hdrs["content-type"] == "application/json"
            assert hdrs["cache-control"] == "private, no-cache" and hdrs.get("etag")
            tj = json.loads(body)
            assert tj["tilejson"] == "3.0.0" and tj["name"] == "timed2" and tj["scheme"] == "xyz"
            assert tj["minzoom"] == 0 and tj["maxzoom"] == 24
            assert len(tj["bounds"]) == 4 and tj["bounds"][0] <= tj["bounds"][2] and tj["bounds"][1] <= tj["bounds"][3]
            assert len(tj["center"]) == 3 and 0 <= tj["center"][2] <= 24
            gp = tj["gpstiles"]
            assert gp["format"] == 2 and len(gp["v"]) == 32 and len(gp["max_pixel_count"]) == 25
            assert gp["time"] == {"min": epoch, "max": epoch + 300, "step": 60, "bits": 3}
            want_base = f"http://127.0.0.1:{srv.port}/tiles/timed2/{{z}}/{{x}}/{{y}}"
            assert tj["tiles"] == [f"{want_base}.png?v={gp['v']}"]
            assert gp["counts"] == f"{want_base}.counts?v={gp['v']}"

            # Follow the published URL templates directly!
            png_path = tj["tiles"][0].split(f"http://127.0.0.1:{srv.port}", 1)[1].replace("{z}/{x}/{y}", "0/0/0")
            cnt_path = gp["counts"].split(f"http://127.0.0.1:{srv.port}", 1)[1].replace("{z}/{x}/{y}", "0/0/0")
            stp, hp, _ = srv.req("GET", png_path)
            stc, hc, bc = srv.req("GET", cnt_path)
            assert stp == 200 and "immutable" in hp["cache-control"]
            assert stc == 200 and "immutable" in hc["cache-control"] and format_ref.decode_counts(bc)["count"] == 3

            # HEAD & 304 (exact ETag and wildcard *)
            st_h, hh, bh = srv.req("HEAD", "/api/datasets/timed2/tilejson.json")
            assert st_h == 200 and bh == b"" and int(hh["content-length"]) == len(body) and hh["etag"] == hdrs["etag"]
            st_304, _, b304 = srv.req("GET", "/api/datasets/timed2/tilejson.json", {"If-None-Match": hdrs["etag"]})
            assert st_304 == 304 and b304 == b""
            st_w, _, _ = srv.req("GET", "/api/datasets/timed2/tilejson.json", {"If-None-Match": "*"})
            assert st_w == 304

            # 2. Custom validated --allow-host produces host-specific absolute URLs & distinct ETag!
            st_ah, h_ah, b_ah = srv.req("GET", "/api/datasets/timed2/tilejson.json", {"Host": "maps.example.com"})
            assert st_ah == 200 and h_ah["etag"] != hdrs["etag"]
            tj_ah = json.loads(b_ah)
            assert tj_ah["tiles"] == [f"http://maps.example.com/tiles/timed2/{{z}}/{{x}}/{{y}}.png?v={gp['v']}"]
            assert tj_ah["gpstiles"]["counts"] == f"http://maps.example.com/tiles/timed2/{{z}}/{{x}}/{{y}}.counts?v={gp['v']}"

            # 2b. Behind a TLS proxy (--allow-host matched), X-Forwarded-Proto: https emits https:// URLs & distinct ETag,
            #     while direct loopback Host: 127.0.0.1 stays http:// even if X-Forwarded-Proto: https is sent!
            st_tls, h_tls, b_tls = srv.req("GET", "/api/datasets/timed2/tilejson.json",
                                           {"Host": "maps.example.com", "X-Forwarded-Proto": "https"})
            assert st_tls == 200 and h_tls["etag"] != h_ah["etag"]
            tj_tls = json.loads(b_tls)
            assert tj_tls["tiles"] == [f"https://maps.example.com/tiles/timed2/{{z}}/{{x}}/{{y}}.png?v={gp['v']}"]
            assert tj_tls["gpstiles"]["counts"] == f"https://maps.example.com/tiles/timed2/{{z}}/{{x}}/{{y}}.counts?v={gp['v']}"
            st_dir, _, b_dir = srv.req("GET", "/api/datasets/timed2/tilejson.json", {"X-Forwarded-Proto": "https"})
            assert st_dir == 200 and json.loads(b_dir)["tiles"][0].startswith(f"http://127.0.0.1:{srv.port}/")

            # 2c. Single-point datasets MUST keep center strictly within bounds (TileJSON 3.0.0 §3.6)!
            for one_id in ("one1", "one2"):
                st_o, _, b_o = srv.req("GET", f"/api/datasets/{one_id}/tilejson.json")
                assert st_o == 200
                tjo = json.loads(b_o)
                bnds, ctr = tjo["bounds"], tjo["center"]
                assert bnds[0] <= ctr[0] <= bnds[2] and bnds[1] <= ctr[1] <= bnds[3], (one_id, bnds, ctr)

            # 3. v1 .gpt omits ?v= and "v" and "time"
            st_v1, _, b_v1 = srv.req("GET", "/api/datasets/plain1/tilejson.json")
            assert st_v1 == 200
            tj_v1 = json.loads(b_v1)
            assert "v" not in tj_v1["gpstiles"] and "time" not in tj_v1["gpstiles"]
            assert tj_v1["gpstiles"]["format"] == 1
            assert tj_v1["tiles"] == [f"http://127.0.0.1:{srv.port}/tiles/plain1/{{z}}/{{x}}/{{y}}.png"]
            assert tj_v1["gpstiles"]["counts"] == f"http://127.0.0.1:{srv.port}/tiles/plain1/{{z}}/{{x}}/{{y}}.counts"

            # 4. Empty dataset uses full world bounds and [0, 0, 0] center
            st_e, _, b_e = srv.req("GET", "/api/datasets/empty2/tilejson.json")
            assert st_e == 200
            tj_e = json.loads(b_e)
            assert tj_e["bounds"] == [-180, -85.05112877980659, 180, 85.05112877980659]
            assert tj_e["center"] == [0, 0, 0]

            # 5. Strict error checks: query string -> 400, unknown id -> 404, bad Host / bad port -> 403
            assert srv.req("GET", "/api/datasets/timed2/tilejson.json?x=1")[0] == 400
            assert srv.req("GET", "/api/datasets/timed2/tilejson.json?")[0] == 400
            assert srv.req("GET", "/api/datasets/missing/tilejson.json")[0] == 404
            assert srv.req("GET", "/api/datasets/timed2/tilejson.json", {"Host": "evil.example.com"})[0] == 403
            assert srv.req("GET", "/api/datasets/timed2/tilejson.json", {"Host": "127.0.0.1:99999"})[0] == 403

        # 6. Without --allow-host, X-Forwarded-Proto: https is ignored; binding 0.0.0.0 maps HTTP/1.0 fallback to 127.0.0.1!
        with Server(f_v2, extra_args=("--host", "0.0.0.0")) as srv0:
            st_no, _, b_no = srv0.req("GET", "/api/datasets/timed2/tilejson.json", {"X-Forwarded-Proto": "https"})
            assert st_no == 200
            assert json.loads(b_no)["tiles"][0].startswith("http://127.0.0.1:")
            import socket
            with socket.create_connection(("127.0.0.1", srv0.port), timeout=5) as sock:
                sock.sendall(b"GET /api/datasets/timed2/tilejson.json HTTP/1.0\r\n\r\n")
                raw = b""
                while True:
                    chunk = sock.recv(4096)
                    if not chunk:
                        break
                    raw += chunk
            tj10 = json.loads(raw.split(b"\r\n\r\n", 1)[1])
            assert tj10["tiles"][0].startswith(f"http://127.0.0.1:{srv0.port}/"), tj10["tiles"]


def test_allow_frame_origin_csp_and_rejection():
    """catches: default serve relaxing frame-ancestors 'none', --allow-frame-origin failing to update CSP
    on both 200 and 304, or invalid/injectable origins not rejected with exit 2 (step 33)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        f_v2 = build_fixture(tmp, "fr", [(-74.0, 40.7)], fmt="v2", timed=False)

        # Default: strict frame-ancestors 'none'
        with Server(f_v2) as srv:
            st, hdrs, _ = srv.req("GET", "/")
            assert st == 200 and "frame-ancestors 'none'" in hdrs["content-security-policy"]

        # Opt-in --allow-frame-origin http://127.0.0.1:8888
        with Server(f_v2, extra_args=("--allow-frame-origin", "http://127.0.0.1:8888")) as srv:
            st, hdrs, _ = srv.req("GET", "/")
            assert st == 200
            assert "frame-ancestors 'self' http://127.0.0.1:8888" in hdrs["content-security-policy"], hdrs
            st304, h304, _ = srv.req("GET", "/", {"If-None-Match": hdrs["etag"]})
            assert st304 == 304
            assert "frame-ancestors 'self' http://127.0.0.1:8888" in h304["content-security-policy"], h304

        # Invalid/injectable origins & duplicate --allow-frame-origin must fail at CLI with exit 2
        for bad in (
            "*",
            "'self'",
            "http://127.0.0.1:8888/",
            "http://127.0.0.1:8888; script-src *",
            "javascript:alert(1)",
            "http://127.0.0.1:0",
            "http://127.0.0.1:00080",
            "http://[::1]:8888",
            "ftp://127.0.0.1",
        ):
            r = subprocess.run([BIN, "serve", "--port", "0", "--allow-frame-origin", bad, str(f_v2)],
                               capture_output=True, text=True)
            assert r.returncode == 2, (bad, r)
        r_dup = subprocess.run(
            [BIN, "serve", "--port", "0", "--allow-frame-origin", "http://127.0.0.1:8888",
             "--allow-frame-origin", "http://localhost:8888", str(f_v2)],
            capture_output=True, text=True,
        )
        assert r_dup.returncode == 2 and "once" in r_dup.stderr, r_dup

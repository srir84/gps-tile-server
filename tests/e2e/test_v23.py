"""End-to-end tests for v2.3: C /api/datasets/{id}/hotspots (exact boundary clipping, high-zoom bbox
round-trip, diff surges/drops, ?v= immutable cache), exact C diverging Time-Diff PNG tiles
(?t0=&t1=&t0b=&t1b=, exact RGBA + CRC-32 oracle, HEAD/weak-ETag/wildcard/CORS), and the map-first UX
overhaul (Analyst vs Engine Dev mode, wide bottom timeline dock, true-peak Peak Finder, slow brush-hold
hotspot sync, Compare diff mode + hash round-trip, Area A vs B distinct comparison, box % of view,
opacity slider, coordinate jump, keyboard-accessible Guide modal, and 600x800 mobile touch box draw)."""
import http.client
import importlib.util
import json
import math
import os
import pathlib
import struct
import subprocess
import tempfile
import time
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]


def load(name, folder="e2e"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


Server = load("test_area").Server


def run_cli(*args):
    return subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True, timeout=30)


def http_req(port, method, path, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        h = {"Host": f"127.0.0.1:{port}"}
        if headers:
            h.update(headers)
        conn.request(method, path, headers=h)
        resp = conn.getresponse()
        body = resp.read()
        hdrs = {k.lower(): v for k, v in resp.getheaders()}
        return resp.status, hdrs, body
    finally:
        conn.close()


def decode_indexed_png_rgba(png_bytes):
    """Independent pure-Python decoder for 8-bit indexed PNG with full chunk CRC-32 verification."""
    assert png_bytes[:8] == b"\x89PNG\r\n\x1a\n"
    pos = 8
    plte = None
    trns = b""
    idat = bytearray()
    w = h = ctype = 0
    saw_iend = False
    while pos < len(png_bytes):
        length = struct.unpack(">I", png_bytes[pos:pos + 4])[0]
        ctype_b = png_bytes[pos + 4:pos + 8]
        data = png_bytes[pos + 8:pos + 8 + length]
        want_crc = struct.unpack(">I", png_bytes[pos + 8 + length:pos + 12 + length])[0]
        got_crc = zlib.crc32(ctype_b + data) & 0xFFFFFFFF
        assert got_crc == want_crc, (ctype_b, hex(got_crc), hex(want_crc))
        pos += 12 + length
        if ctype_b == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", data[:10])
            assert w == 256 and h == 256 and depth == 8 and ctype == 3, (w, h, depth, ctype)
        elif ctype_b == b"PLTE":
            plte = data
        elif ctype_b == b"tRNS":
            trns = data
        elif ctype_b == b"IDAT":
            idat.extend(data)
        elif ctype_b == b"IEND":
            saw_iend = True
    assert saw_iend and pos == len(png_bytes)
    raw = zlib.decompress(bytes(idat))
    assert len(raw) == h * (1 + w)
    out = []
    for y in range(h):
        row_off = y * (1 + w)
        assert raw[row_off] == 0
        row = []
        for x in range(w):
            idx = raw[row_off + 1 + x]
            r, g, b = plte[idx * 3:idx * 3 + 3]
            a = trns[idx] if idx < len(trns) else 255
            row.append((r, g, b, a))
        out.append(row)
    return out


def expected_diff_rgba(count_a, count_b, max_scale):
    """Independent oracle for area_render_diff_png's 65-color symmetric log diverging palette."""
    if count_a == count_b:
        return (0, 0, 0, 0)
    surge = count_b > count_a
    mag = (count_b - count_a) if surge else (count_a - count_b)
    stops = ((0xB9, 0x1C, 0x1C), (0xF9, 0x73, 0x16), (0xFE, 0xF0, 0x8A)) if surge else (
        (0x1D, 0x4E, 0xD8), (0x38, 0xBD, 0xF8), (0xE0, 0xF2, 0xFE))
    t = 1.0 if max_scale <= 1 else max(0.0, min(1.0, math.log(mag) / math.log(max_scale)))
    lvl = min(31, int(math.floor(t * 31.0 + 0.5 + 1e-9)))  # halves go up
    pos = (lvl / 31.0) * 2.0
    s = 1 if pos >= 2.0 else int(pos)
    f = pos - s
    rgb = tuple(int(math.floor(stops[s][k] + (stops[s + 1][k] - stops[s][k]) * f + 0.5)) for k in range(3))
    return (rgb[0], rgb[1], rgb[2], 255)


def lonlat_to_z0_px(lon, lat):
    px = int(((lon + 180.0) / 360.0) * 256.0)
    rad = math.radians(lat)
    py = int(((1.0 - math.asinh(math.tan(rad)) / math.pi) * 0.5) * 256.0)
    return max(0, min(255, px)), max(0, min(255, py))


def build_asymmetric_three_city_gpt2(tmp, name):
    """3 separated cities across 4 distinct hourly buckets with unequal Window A vs Window B totals
    and a unique global peak at bucket 2:
      Bucket 0 (tbase+0):    NYC=300,  London=700, Tokyo=250  (total 1250)
      Bucket 1 (tbase+3600): NYC=100,  London=200, Tokyo=250  (total  550) -> Window A [0,1] = 1800 (NYC=400, Lon=900, Tok=500)
      Bucket 2 (tbase+7200): NYC=1100, London=60,  Tokyo=400  (total 1560) <- UNIQUE PEAK!
      Bucket 3 (tbase+10800):NYC=200,  London=40,  Tokyo=100  (total  340) -> Window B [2,3] = 1900 (NYC=1300 +900, Lon=100 -800, Tok=500 0)
    All-time totals: NYC=1700, London=1000, Tokyo=1000 (grand total 3700)."""
    csv_path = pathlib.Path(tmp) / f"{name}.csv"
    pts_path = pathlib.Path(tmp) / f"{name}.pts"
    out_path = pathlib.Path(tmp) / f"{name}.gpt2"
    base_ts = 1704067200  # 2024-01-01T00:00:00Z
    rows = ["lon,lat,ts"]
    specs = [
        # (lon, lat, [b0, b1, b2, b3])
        (-74.006, 40.713, (300, 100, 1100, 200)),  # NYC: 400 -> 1300 (+900 surge)
        (-0.128, 51.507, (700, 200, 60, 40)),      # London: 900 -> 100 (-800 drop)
        (139.692, 35.689, (250, 250, 400, 100)),   # Tokyo: 500 -> 500 (0 diff)
    ]
    for lon, lat, counts in specs:
        for b_idx, cnt in enumerate(counts):
            ts = base_ts + b_idx * 3600
            for _ in range(cnt):
                rows.append(f"{lon:.6f},{lat:.6f},{ts}")
    csv_path.write_text("\n".join(rows) + "\n", encoding="utf-8")
    assert run_cli("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "ts", "--strict",
                   "-o", pts_path, csv_path).returncode == 0
    assert run_cli("build", "--time-step", "3600", "-o", out_path, pts_path).returncode == 0
    return out_path, base_ts


def test_v23_hotspots_and_diverging_diff_tiles_exact_oracle():
    """catches: out-of-bbox points leaked into /hotspots (H1), high-zoom bbox precision collapse (M2), wrong diff surge/drop ranking, wrong diverging PNG RGBA values/CRC/max scaling/reversals, ETag collision, missing ?v= immutable cache or HEAD/weak-ETag/CORS headers, or missing 400 validation"""
    with tempfile.TemporaryDirectory() as tmp:
        v2, tbase = build_asymmetric_three_city_gpt2(tmp, "cities")
        v1_csv = pathlib.Path(tmp) / "plain.csv"
        v1_pts = pathlib.Path(tmp) / "plain.pts"
        v1 = pathlib.Path(tmp) / "plain.gpt"
        v1_csv.write_text("lon,lat\n-74.0,40.7\n139.7,35.7\n", encoding="utf-8")
        assert run_cli("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", v1_pts, v1_csv).returncode == 0
        assert run_cli("build", "--format", "v1", "-o", v1, v1_pts).returncode == 0

        a0, a1 = tbase, tbase + 3600
        b0, b1 = tbase + 7200, tbase + 10800

        with Server(v2, v1, extra=("--cors", "https://example.test")) as srv:
            st_ds, _, b_ds = http_req(srv.port, "GET", "/api/datasets/cities")
            assert st_ds == 200
            vtag = json.loads(b_ds)["v"]

            # 1. All-time hotspots: NYC (1700) > London/Tokyo (1000 each), ?v= immutable cache, HEAD + weak ETag 304.
            st, hdrs, body = http_req(srv.port, "GET", f"/api/datasets/cities/hotspots?k=5&v={vtag}")
            assert st == 200 and "q;dur=" in hdrs.get("server-timing", ""), (st, hdrs)
            assert "immutable" in hdrs.get("cache-control", ""), hdrs
            doc = json.loads(body)
            assert doc["mode"] == "hotspots" and len(doc["hotspots"]) == 3, doc
            assert doc["hotspots"][0]["count"] == 1700 and abs(doc["hotspots"][0]["lon"] - (-74.006)) < 2.0, doc
            assert sorted(h["count"] for h in doc["hotspots"][1:]) == [1000, 1000], doc

            # Mismatched ?v= gets private, no-cache (never immutable).
            st_badv, h_badv, _ = http_req(srv.port, "GET", "/api/datasets/cities/hotspots?k=5&v=deadbeef")
            assert st_badv == 200 and "no-cache" in h_badv.get("cache-control", ""), h_badv

            # Weak ETag W/"..." and HEAD parity on /hotspots.
            st_hd, h_hd, b_hd = http_req(srv.port, "HEAD", f"/api/datasets/cities/hotspots?k=5&v={vtag}")
            assert st_hd == 200 and b_hd == b"" and int(h_hd["content-length"]) == len(body), (st_hd, h_hd)
            st304, _, b304 = http_req(srv.port, "GET", f"/api/datasets/cities/hotspots?k=5&v={vtag}",
                                      {"If-None-Match": f'W/{hdrs["etag"]}'})
            assert st304 == 304 and b304 == b"", (st304, b304)

            # 2. Exact boundary clipping regression (Codex H1):
            # NYC sits at lon -74.006. Requesting bbox starting at -74.005 MUST return 0 hotspots, matching /count=0!
            st_c0, _, b_c0 = http_req(srv.port, "GET", "/api/datasets/cities/count?bbox=-74.005,35,-50,45")
            st_h0, _, b_h0 = http_req(srv.port, "GET", "/api/datasets/cities/hotspots?bbox=-74.005,35,-50,45&k=5")
            assert st_c0 == 200 and json.loads(b_c0)["count"] == 0
            assert st_h0 == 200 and json.loads(b_h0)["hotspots"] == [], json.loads(b_h0)
            st_hd0, _, b_hd0 = http_req(
                srv.port, "GET",
                f"/api/datasets/cities/hotspots?bbox=-74.005,35,-50,45&t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&k=5",
            )
            dh0 = json.loads(b_hd0)
            assert st_hd0 == 200 and dh0["surges"] == [] and dh0["drops"] == [], dh0

            # Requesting bbox starting at -74.006 (exact edge included) returns NYC=1700 with center & bbox inside [-74.006, -50].
            st_hin, _, b_hin = http_req(srv.port, "GET", "/api/datasets/cities/hotspots?bbox=-74.006,35,-50,45&k=5")
            hin = json.loads(b_hin)["hotspots"]
            assert st_hin == 200 and len(hin) == 1 and hin[0]["count"] == 1700, hin
            assert -74.006 <= hin[0]["lon"] <= -50.0 and -74.006 <= hin[0]["bbox"][0] <= hin[0]["bbox"][2] <= -50.0, hin

            # 3. High-zoom precision round-trip (Codex M2): eval_zoom=20 cell bbox stays non-degenerate & matches /count.
            st_z20, _, b_z20 = http_req(srv.port, "GET", "/api/datasets/cities/hotspots?bbox=-74.00605,40.71295,-74.00595,40.71305&k=5")
            z20_doc = json.loads(b_z20)
            assert st_z20 == 200 and z20_doc["eval_zoom"] >= 18 and len(z20_doc["hotspots"]) == 1, z20_doc
            hb = z20_doc["hotspots"][0]["bbox"]
            assert hb[0] < hb[2] and hb[1] < hb[3], hb
            st_rt, _, b_rt = http_req(srv.port, "GET", f"/api/datasets/cities/count?bbox={hb[0]:.9f},{hb[1]:.9f},{hb[2]:.9f},{hb[3]:.9f}")
            assert st_rt == 200 and json.loads(b_rt)["count"] == z20_doc["hotspots"][0]["count"] == 1700

            # 4. Diff hotspots: unequal windows A=1800, B=1900; hotspots=[] (no duplicate surges), surges=[NYC +900], drops=[London -800].
            st_dh, _, b_dh = http_req(srv.port, "GET",
                                      f"/api/datasets/cities/hotspots?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&k=5")
            assert st_dh == 200
            dh = json.loads(b_dh)
            assert dh["mode"] == "diff" and dh["hotspots"] == [], dh
            assert len(dh["surges"]) == 1 and dh["surges"][0]["delta"] == 900, dh
            assert dh["surges"][0]["count_a"] == 400 and dh["surges"][0]["count_b"] == 1300, dh
            assert len(dh["drops"]) == 1 and dh["drops"][0]["delta"] == -800, dh
            assert dh["drops"][0]["count_a"] == 900 and dh["drops"][0]["count_b"] == 100, dh

            # 5. Exact RGBA diverging diff PNG oracle (with CRC-32, unequal A=1800/B=1900, max=, reversal, equal-window, CORS, HEAD, 304).
            st_norm, h_norm, _ = http_req(srv.port, "GET", f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&v={vtag}")
            assert st_norm == 200
            st_diff, h_diff, png_diff = http_req(
                srv.port, "GET",
                f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&max=1000&v={vtag}",
                {"Origin": "https://example.test"},
            )
            assert st_diff == 200, (st_diff, h_diff)
            assert h_diff["x-points"] == "1900" and h_diff["x-points-a"] == "1800" and h_diff["x-points-b"] == "1900", h_diff
            assert "immutable" in h_diff.get("cache-control", ""), h_diff
            assert "X-Points-A" in h_diff.get("access-control-expose-headers", "") and "X-Points-B" in h_diff.get("access-control-expose-headers", ""), h_diff
            assert h_diff["etag"] != h_norm["etag"], "diff tile ETag collided with normal tile ETag"
            assert "q;dur=" in h_diff.get("server-timing", ""), h_diff

            rgba = decode_indexed_png_rgba(png_diff)
            nx, ny = lonlat_to_z0_px(-74.006, 40.713)
            lx, ly = lonlat_to_z0_px(-0.128, 51.507)
            tx, ty = lonlat_to_z0_px(139.692, 35.689)
            assert rgba[ny][nx] == expected_diff_rgba(400, 1300, 1000), (rgba[ny][nx], expected_diff_rgba(400, 1300, 1000))
            assert rgba[ly][lx] == expected_diff_rgba(900, 100, 1000), (rgba[ly][lx], expected_diff_rgba(900, 100, 1000))
            assert rgba[ty][tx] == (0, 0, 0, 0), rgba[ty][tx]
            # Every other pixel in the 256x256 tile must be strictly transparent!
            for y in range(256):
                for x in range(256):
                    if (x, y) not in ((nx, ny), (lx, ly)):
                        assert rgba[y][x] == (0, 0, 0, 0), (x, y, rgba[y][x])

            # Reversed windows (B -> A) swap X-Points-A/B (1900/1800) and flip NYC drop / London surge!
            st_rev, h_rev, png_rev = http_req(
                srv.port, "GET", f"/tiles/cities/0/0/0.png?t0={b0}&t1={b1}&t0b={a0}&t1b={a1}&max=1")
            assert st_rev == 200 and h_rev["x-points-a"] == "1900" and h_rev["x-points-b"] == "1800", h_rev
            rgba_rev = decode_indexed_png_rgba(png_rev)
            assert rgba_rev[ny][nx] == expected_diff_rgba(1300, 400, 1)  # max=1 saturates to top drop stop
            assert rgba_rev[ly][lx] == expected_diff_rgba(100, 900, 1)   # max=1 saturates to top surge stop

            # Equal windows (A == A) -> 100% transparent tile.
            st_eq, _, png_eq = http_req(srv.port, "GET", f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={a0}&t1b={a1}")
            assert st_eq == 200
            rgba_eq = decode_indexed_png_rgba(png_eq)
            assert all(px == (0, 0, 0, 0) for row in rgba_eq for px in row)

            # HEAD parity + weak ETag + wildcard * 304 on diff tile.
            st_dhd, h_dhd, b_dhd = http_req(srv.port, "HEAD", f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&max=1000&v={vtag}")
            assert st_dhd == 200 and b_dhd == b"" and int(h_dhd["content-length"]) == len(png_diff)
            st_d304, _, b_d304 = http_req(srv.port, "GET",
                                          f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&max=1000&v={vtag}",
                                          {"If-None-Match": f'W/{h_diff["etag"]}'})
            assert st_d304 == 304 and b_d304 == b"", st_d304
            st_w304, _, _ = http_req(srv.port, "GET",
                                     f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}&max=1000&v={vtag}",
                                     {"If-None-Match": "*"})
            assert st_w304 == 304, st_w304

            # 6. Strict 400 validation on bad diff / hotspot parameters (and v1 untimed works for untimed hotspots).
            st_v1, _, b_v1 = http_req(srv.port, "GET", "/api/datasets/plain/hotspots?k=2")
            assert st_v1 == 200 and len(json.loads(b_v1)["hotspots"]) == 2
            for bad_path in (
                "/api/datasets/cities/hotspots?k=0",
                "/api/datasets/cities/hotspots?k=9",
                "/api/datasets/cities/hotspots?foo=1",
                "/api/datasets/cities/hotspots?v=bad!v",
                "/api/datasets/cities/hotspots?v=a&v=b",
                f"/api/datasets/cities/hotspots?t0b={b0}&t1b={b1}",
                f"/api/datasets/cities/hotspots?t0={a0}&t1={a1}&t0b={b1}&t1b={b0}",
                f"/tiles/cities/0/0/0.png?t0b={b0}&t1b={b1}",
                f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}",
                f"/tiles/cities/0/0/0.png?t0={a0}&t1={a1}&t0b={b1}&t1b={b0}",
                f"/tiles/plain/0/0/0.png?t0={a0}&t1={a1}&t0b={b0}&t1b={b1}",
            ):
                bst, _, _ = http_req(srv.port, "GET", bad_path)
                assert bst == 400, (bad_path, bst)


def test_chrome_v23_map_first_hotspots_compare_diff_area_ab_opacity_and_guide():
    """catches: regressions in Analyst vs Engine Dev mode, floating timeline dock geometry, exact Peak Finder selection, slow brush-hold hotspot sync (H3), full-viewport Compare diff tile & hash round-trip, distinct Area A vs B comparison (H1/H2/M3), box % of view on pan (M5), opacity slider, coordinate jump, keyboard-accessible Guide modal (M10), and 600x800 mobile touch box draw (M6)"""
    browser = load("browser")
    if not browser.available():
        return "SKIPPED: no headless Chrome found"

    with tempfile.TemporaryDirectory() as tmp:
        v2, tbase = build_asymmetric_three_city_gpt2(tmp, "cities")
        with Server(v2) as srv, browser.Browser(1200, 800) as chrome:
            chrome.open(f"http://127.0.0.1:{srv.port}/")
            chrome.wait("document.getElementById('rss-pill').textContent.includes('RAM')")
            chrome.wait("document.querySelectorAll('#hotspots-list .hs-item').length === 3")

            # 1. Analyst Mode default: dev sections hidden, bottom dock sits below y=650, live insight line visible.
            assert not chrome.js("document.body.classList.contains('dev')")
            assert chrome.js("getComputedStyle(document.getElementById('requests-section')).display") == "none"
            assert chrome.js("getComputedStyle(document.getElementById('engine-section')).display") == "none"
            dock_top = chrome.js("document.getElementById('time-section').getBoundingClientRect().top")
            assert dock_top >= 650, f"bottom timeline dock intrudes into drag area: top={dock_top}"
            chrome.wait("!document.getElementById('insight-line').hidden")

            # 2. Peak Finder selects the exact unique peak bucket (bucket 2: 1,560 pts!).
            chrome.wait("!document.getElementById('time-peak').disabled")
            chrome.click("#time-peak")
            chrome.wait("document.getElementById('time-from').value === '2' && document.getElementById('time-to').value === '2'")
            chrome.wait("document.getElementById('in-view').textContent === '1,560'")

            # 3. Slow brush hold (> 250 ms) regression (Codex H3): hotspots MUST flush on pointer release!
            sx, sy = chrome.js("(() => { const r = document.getElementById('time-spark-wrap').getBoundingClientRect(); return [r.left + r.width * 0.08, r.top + r.height * 0.5]; })()")
            chrome.mouse("mouseMoved", sx, sy)
            chrome.mouse("mousePressed", sx, sy, "left", 1)
            time.sleep(0.32)  # longer than the 150 ms scheduleTimeFilter debounce
            chrome.mouse("mouseReleased", sx, sy, "left", 0)
            chrome.wait("document.getElementById('time-from').value === '0' && document.getElementById('time-to').value === '0'")
            chrome.wait("document.getElementById('in-view').textContent === '1,250'")
            # Bucket 0 top hotspot is London (700), NOT all-time NYC (1.70k)!
            chrome.wait("document.querySelector('#hotspots-list .hs-item .hs-val')?.textContent === '700'")
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('time-reset').disabled")
            chrome.wait("document.getElementById('in-view').textContent === '3,700'")

            # 4. Compare (Time Diff) mode: ALL visible tiles have the numbers of both windows, diverging legend, BIGGEST CHANGES,
            # #in-view-label shows (B), swap works, Prev disables at start, and hash round-trips on reload.
            chrome.click("#time-compare")
            chrome.wait("document.getElementById('legend-bar').classList.contains('diff-bar')")
            assert chrome.js("document.getElementById('hotspots-title').textContent") == "BIGGEST CHANGES"
            assert "(B)" in chrome.js("document.getElementById('in-view-label').textContent")
            chrome.wait("Boolean(document.querySelector('#hotspots-list .hs-surge') && document.querySelector('#hotspots-list .hs-drop'))")
            chrome.wait("(() => { const ts = Array.from(document.querySelectorAll('#map .heat-tile')); return ts.length > 0 && ts.every(t => t.parts && t.parts.length === 2); })()")

            # Swap A and B -> Window B starts at bucket 0 -> Prev MUST disable cleanly!
            chrome.click("#cmp-swap")
            chrome.wait("document.getElementById('cmp-prev').disabled")
            chrome.click("#cmp-swap")
            chrome.wait("!document.getElementById('cmp-prev').disabled")

            # Hash round-trip for Compare diff URL.
            diff_hash = chrome.js("location.hash")
            assert "t0b=" in diff_hash and "t1b=" in diff_hash, diff_hash
            chrome.reload()
            chrome.wait("document.getElementById('legend-bar').classList.contains('diff-bar')")
            chrome.wait("Boolean(document.querySelector('#hotspots-list .hs-surge') && document.querySelector('#hotspots-list .hs-drop'))")
            chrome.click("#time-compare")
            chrome.wait("!document.getElementById('legend-bar').classList.contains('diff-bar')")
            chrome.wait("(() => { const ts = Array.from(document.querySelectorAll('#map .heat-tile')); return ts.length > 0 && ts.every(t => t.parts && t.parts.length === 1); })()")
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('time-reset').disabled")

            # 5. Distinct Area A vs Area B comparison (Fable H1 / Codex M3) + % of view update on pan (Codex M5).
            # Frame North Atlantic + Europe so NYC (~x=350) and London (~x=700) sit well clear of #title and #side.
            chrome.js("map.fitBounds([[20, -105], [62, 65]], {animate: false}); 0")
            chrome.wait("document.getElementById('in-view').textContent === '2,700'")
            nx, ny = chrome.js("(() => { const p = map.latLngToContainerPoint([40.713, -74.006]); return [p.x, p.y]; })()")
            lx, ly = chrome.js("(() => { const p = map.latLngToContainerPoint([51.507, -0.128]); return [p.x, p.y]; })()")
            chrome.click("#box-tool")
            chrome.drag((nx - 35, ny - 35), (nx + 35, ny + 35))
            chrome.wait("document.getElementById('box-count').textContent === '1,700 points'")
            chrome.wait("document.getElementById('box-stats').textContent.includes('% of view')")
            chrome.click("#box-pin-a")
            chrome.wait("document.getElementById('ab-body').textContent.includes('Draw a second box')")
            assert "B:" not in chrome.js("document.getElementById('ab-body').textContent")

            # Draw Area B around London (1,000 pts) -> verify distinct A (1,700) vs B (1,000) comparison.
            chrome.click("#box-tool")
            chrome.drag((lx - 35, ly - 35), (lx + 35, ly + 35))
            chrome.wait("document.getElementById('ab-body').textContent.includes('A: 1,700 pts') && document.getElementById('ab-body').textContent.includes('B: 1,000 pts')")

            # Codex H2 regression: simulated Area A 503 during a time change MUST show unavailable (never stale A vs new B!).
            chrome.js("""(() => {
                const aBox = state.areaA.boxes[0];
                window.__origFetch = window.fetch;
                window.fetch = function(u, o) {
                    if (typeof u === 'string' && u.includes('/count?') && u.includes('t0=') && u.includes(aBox)) {
                        return Promise.resolve(new Response('busy', {status: 503}));
                    }
                    return window.__origFetch.apply(this, arguments);
                };
            })(); 0""")
            chrome.click("#time-peak")
            chrome.wait("document.getElementById('ab-body').textContent.includes('unavailable')")
            assert "1,700" not in chrome.js("document.getElementById('ab-body').textContent")
            chrome.js("window.fetch = window.__origFetch; delete window.__origFetch; 0")
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('ab-body').textContent.includes('A: 1,700 pts')")

            # Pan away to Pacific so London box is out of viewport -> #box-stats MUST switch from '% of view' to '% of all'!
            chrome.js("map.setView([35.689, 139.692], 5, {animate: false}); 0")
            chrome.wait("document.getElementById('box-stats').textContent.includes('% of all')")
            chrome.click("#ab-clear")
            chrome.wait("document.getElementById('ab-card').hidden")
            chrome.click("#box-clear")

            # Codex H4 regression: simulated 503 on the tiles of the two windows MUST keep previous legend & warn instead of mismatching!
            chrome.js("""(() => {
                window.__origFetch = window.fetch;
                window.fetch = function(u, o) {
                    if (typeof u === 'string' && u.includes('/tiles/')) {
                        return Promise.resolve(new Response('busy', {status: 503}));
                    }
                    return window.__origFetch.apply(this, arguments);
                };
            })(); 0""")
            chrome.click("#time-compare")
            chrome.wait("document.getElementById('insight-line').textContent === 'Tiles failed to load. Move the pale map, which is still the one before, to try again.'")
            assert chrome.js("document.getElementById('map').classList.contains('behind')")
            assert not chrome.js("document.getElementById('legend-bar').classList.contains('diff-bar')")
            chrome.js("window.fetch = window.__origFetch; delete window.__origFetch; 0")
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('time-reset').disabled")

            # 6. Opacity slider changes .heat-layer opacity while keeping individual loaded .heat-tile opacity == 1.
            chrome.js("const el = document.getElementById('heat-opacity'); el.value = '60'; el.dispatchEvent(new Event('input', {bubbles:true})); 0")
            assert abs(float(chrome.js("getComputedStyle(document.querySelector('.heat-layer')).opacity")) - 0.6) < 0.02
            chrome.wait("(() => { const t = document.querySelector('.heat-tile.leaflet-tile-loaded'); return Boolean(t) && parseFloat(getComputedStyle(t).opacity) >= 0.99; })()")

            # 7. Coordinate jump moves map center to London (51.5, -0.1, z=10) & invalid input marks .invalid.
            chrome.js("document.getElementById('jump-input').value = 'not-a-coord'")
            chrome.js("document.getElementById('jump-form').dispatchEvent(new Event('submit', {bubbles:true, cancelable:true}))")
            assert chrome.js("document.getElementById('jump-input').classList.contains('invalid')")
            chrome.js("document.getElementById('jump-input').value = '51.5, -0.1, 10'")
            chrome.js("document.getElementById('jump-form').dispatchEvent(new Event('submit', {bubbles:true, cancelable:true}))")
            chrome.wait("map.getZoom() === 10 && Math.abs(map.getCenter().lat - 51.5) < 0.05")

            # 8. Accessible keyboard Guide modal (Codex M10 / Fable M8): initial focus, inert background, Escape restores focus.
            chrome.click("#guide-btn")
            chrome.wait("!document.getElementById('guide-modal').hidden")
            assert chrome.js("document.activeElement.id") == "guide-close"
            assert chrome.js("document.getElementById('side').inert === true")
            assert "gpstiles import" in chrome.js("document.getElementById('guide-snippet').textContent")
            chrome.call("Input.dispatchKeyEvent", type="keyDown", key="Escape", code="Escape", windowsVirtualKeyCode=27)
            chrome.call("Input.dispatchKeyEvent", type="keyUp", key="Escape", code="Escape", windowsVirtualKeyCode=27)
            chrome.wait("document.getElementById('guide-modal').hidden")
            assert chrome.js("document.getElementById('side').inert === false")
            assert chrome.js("document.activeElement.id") == "guide-btn"

            # 9. Engine pill toggles body.dev ON (revealing Engine & Tile Requests) and back OFF.
            chrome.click("#engine-pill")
            chrome.wait("document.body.classList.contains('dev') && document.getElementById('engine-details').open")
            assert chrome.js("getComputedStyle(document.getElementById('requests-section')).display") != "none"
            chrome.click("#engine-pill")
            chrome.wait("!document.body.classList.contains('dev')")
            assert not chrome.problems(), chrome.problems()

        # 10. Mobile 600x800 layout & touch box drawing regression (Codex M6 + Mobile layout).
        with Server(v2) as srv, browser.Browser(600, 800) as mob:
            mob.open(f"http://127.0.0.1:{srv.port}/")
            mob.wait("document.querySelectorAll('#hotspots-list .hs-item').length === 3")
            # Zoom bar sits cleanly below #time-section (zero overlap).
            overlap = mob.js("(() => { const z = document.querySelector('.leaflet-control-zoom').getBoundingClientRect(); const d = document.getElementById('time-section').getBoundingClientRect(); return z.top < d.bottom; })()")
            assert not overlap, "mobile zoom bar overlaps timeline dock"
            # Opening side panel keeps timeline dock uncovered below it.
            mob.click("#panel-toggle")
            mob.wait("document.getElementById('side').classList.contains('open')")
            side_overlaps_dock = mob.js("(() => { const s = document.getElementById('side').getBoundingClientRect(); const d = document.getElementById('time-section').getBoundingClientRect(); return s.bottom > d.top + 2; })()")
            assert not side_overlaps_dock, "mobile open side panel covers timeline dock"
            # Activate box tool and close panel, then drag with real CDP touch events to select the map!
            mob.click("#box-tool")
            mob.click("#panel-toggle")
            mob.wait("!document.getElementById('side').classList.contains('open')")
            mob.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=[{"x": 120, "y": 300, "id": 1}])
            mob.call("Input.dispatchTouchEvent", type="touchMove", touchPoints=[{"x": 480, "y": 500, "id": 1}])
            mob.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
            mob.wait("document.getElementById('box-count').textContent.includes('point')")
            assert not mob.js("document.getElementById('map').classList.contains('drawing')")
            assert not mob.problems(), mob.problems()

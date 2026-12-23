"""End-to-end tests for v2.2 backend telemetry (RSS, build_info, Server-Timing, v2 storage JSON)
and flagship web UI capabilities (Engine Inspector, Prove-it warm+304 benchmark, box-scoped
histogram overlay, adaptive time durations/stepping/speed/loop, and Morton Z-order inspector)."""
import http.client
import importlib.util
import json
import os
import pathlib
import re
import subprocess
import tempfile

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


def build_multiday_gpt2(tmp, name):
    csv_path = pathlib.Path(tmp) / f"{name}.csv"
    pts_path = pathlib.Path(tmp) / f"{name}.pts"
    out_path = pathlib.Path(tmp) / f"{name}.gpt2"
    rows = ["lon,lat,ts"]
    # 10 days of points near Manhattan (step=3600 -> 240 buckets -> adaptive 1h/6h/1d presets appear).
    base_ts = 1704067200  # 2024-01-01T00:00:00Z
    for day in range(10):
        for hr in (0, 6, 12, 18):
            ts = base_ts + (day * 24 + hr) * 3600
            lon = -73.99 + 0.002 * day
            lat = 40.74 + 0.002 * (hr / 6.0)
            rows.append(f"{lon:.6f},{lat:.6f},{ts}")
    csv_path.write_text("\n".join(rows) + "\n", encoding="utf-8")
    r1 = run_cli("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "ts", "--strict",
                 "-o", pts_path, csv_path)
    assert r1.returncode == 0, r1
    r2 = run_cli("build", "--time-step", "3600", "-o", out_path, pts_path)
    assert r2.returncode == 0, r2
    return out_path


def test_v22_metrics_rss_build_info_server_timing_and_v2_storage():
    """catches: missing process RSS or build_info in /metrics, missing Server-Timing on tiles/count/histogram/inline-304 or CORS expose header, or v2 storage leaking onto v1 /api/datasets"""
    with tempfile.TemporaryDirectory() as tmp:
        v2 = build_multiday_gpt2(tmp, "v2ds")
        v1_csv = pathlib.Path(tmp) / "v1ds.csv"
        v1_pts = pathlib.Path(tmp) / "v1ds.pts"
        v1 = pathlib.Path(tmp) / "v1ds.gpt"
        v1_csv.write_text("lon,lat\n-73.98,40.75\n", encoding="utf-8")
        assert run_cli("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", v1_pts, v1_csv).returncode == 0
        assert run_cli("build", "--format", "v1", "-o", v1, v1_pts).returncode == 0

        max_origin = "https://" + ("a" * 116) + ".com"
        assert len(max_origin) == 128
        with Server(v2, v1, extra=["--cors", max_origin]) as srv:
            # 1. /api/datasets exposes storage on .gpt2 only and keeps v1 .gpt strictly unchanged.
            st, h_d, body = http_req(srv.port, "GET", "/api/datasets")
            assert st == 200
            assert h_d.get("access-control-allow-origin") == max_origin, h_d
            by_id = {d["id"]: d for d in json.loads(body)["datasets"]}
            assert "storage" not in by_id["v1ds"], by_id["v1ds"]
            stor = by_id["v2ds"].get("storage")
            assert isinstance(stor, dict), by_id["v2ds"]
            assert stor["bytes"] == v2.stat().st_size and stor["superblocks"] >= 1, stor
            assert "pyramid_tiles" in stor and stor["pyramid_tiles"] >= 0, stor

            # 2. Server-Timing on tile 200, inline 304, /count, /histogram + CORS exposure.
            vtag = by_id["v2ds"]["v"]
            st_t, h_t, _ = http_req(srv.port, "GET", f"/tiles/v2ds/0/0/0.png?v={vtag}")
            assert st_t == 200 and "q;dur=" in h_t.get("server-timing", ""), h_t
            assert "reads;desc=" in h_t["server-timing"] and "hits;desc=" in h_t["server-timing"], h_t
            assert "Server-Timing" in h_t.get("access-control-expose-headers", ""), h_t

            st_304, h_304, _ = http_req(srv.port, "GET", f"/tiles/v2ds/0/0/0.png?v={vtag}",
                                        {"If-None-Match": h_t["etag"]})
            assert st_304 == 304 and "inline;dur=" in h_304.get("server-timing", ""), (st_304, h_304)

            st_c, h_c, _ = http_req(srv.port, "GET", "/api/datasets/v2ds/count?bbox=-75,40,-73,41")
            assert st_c == 200 and "q;dur=" in h_c.get("server-timing", ""), h_c

            st_h, h_h, _ = http_req(srv.port, "GET", "/api/datasets/v2ds/histogram?bbox=-75,40,-73,41&bins=64")
            assert st_h == 200 and "q;dur=" in h_h.get("server-timing", ""), h_h

            # 3. /metrics exposes live RSS (> 0) and build_info{version=...} 1.
            st_m, _, b_m = http_req(srv.port, "GET", "/metrics")
            assert st_m == 200
            mtext = b_m.decode("utf-8")
            m_rss = re.search(r"^gpstiles_process_resident_bytes (\d+)$", mtext, re.M)
            assert m_rss and int(m_rss.group(1)) > 0, mtext
            assert re.search(r'^gpstiles_build_info\{version="[^"]+"\} 1$', mtext, re.M), mtext


def test_chrome_v22_engine_inspector_prove_it_box_histogram_and_morton():
    """catches: regressions in live RSS/health pill, Server-Timing badges, box-scoped histogram overlay, adaptive durations/stepping/speed/loop, Prove-it inline-304 benchmark, or Morton Z-order inspector"""
    browser = load("browser")
    if not browser.available():
        return "SKIPPED: no headless Chrome found"

    with tempfile.TemporaryDirectory() as tmp:
        v2 = build_multiday_gpt2(tmp, "nyc10d")
        with Server(v2) as srv, browser.Browser(1200, 800) as chrome:
            chrome.open(f"http://127.0.0.1:{srv.port}/")
            chrome.wait("document.getElementById('rss-pill').textContent.includes('RAM')")
            assert chrome.js("document.getElementById('health-dot').classList.contains('ok')")
            assert "B/pt" in chrome.js("document.getElementById('storage-meta').textContent")
            chrome.wait("document.getElementById('in-view-ms').textContent.endsWith(' ms')")

            # Adaptive duration presets (1h/6h/1d), stepping, speed cycle, and loop playback.
            chrome.wait("!document.getElementById('time-durations').hidden")
            assert chrome.js("document.querySelectorAll('#time-durations button').length") == 3
            chrome.click("#time-durations button")
            chrome.wait("!document.getElementById('time-reset').disabled")
            from_before = int(chrome.js("document.getElementById('time-from').value"))
            chrome.click("#time-next")
            chrome.wait(f"Number(document.getElementById('time-from').value) > {from_before}")
            chrome.click("#time-speed")
            assert chrome.js("document.getElementById('time-speed').textContent") == "12fps"
            chrome.click("#time-loop")
            assert chrome.js("document.getElementById('time-loop').getAttribute('aria-pressed')") == "true"
            # Start playback near the end of the range with Loop ON and verify it wraps back to 0!
            chrome.js("state.time.fromIdx = state.time.maxBucket - 2; state.time.toIdx = state.time.maxBucket; applyTimeFilter(false);")
            chrome.click("#time-play")
            chrome.wait("Number(document.getElementById('time-from').value) === 0")
            chrome.click("#time-play")
            chrome.click("#time-reset")
            chrome.wait("document.getElementById('time-reset').disabled")

            # Draw a box (above fold, zero scrollIntoView) -> box server ms, area/density, BOX + VIEW scope & real histogram total.
            chrome.click("#box-tool")
            chrome.drag((350, 150), (880, 650))
            chrome.wait("!document.getElementById('box-stats').hidden && document.getElementById('box-ms').textContent.endsWith(' ms')")
            assert "km²" in chrome.js("document.getElementById('box-stats').textContent")
            chrome.wait("document.getElementById('time-scope').textContent === 'BOX + VIEW'")
            box_n = int(chrome.js("document.getElementById('box-count').textContent").split()[0].replace(",", ""))
            assert box_n > 0 and chrome.js("state.boxHist && state.boxHist.total") == box_n
            chrome.click("#box-clear")
            chrome.wait("document.getElementById('time-scope').textContent === 'VIEW'")

            # Enable Tile borders BEFORE opening Engine Inspector -> Morton Z-order inspector is immediately visible
            # and its 64-bit hex slice matches independent bit-interleave math!
            chrome.click("#show-borders")
            chrome.wait("!document.getElementById('morton-out').hidden")
            mout = chrome.js("document.getElementById('morton-out').textContent")
            m_tile = re.search(r"Morton Z-order tile (\d+)/(\d+)/(\d+).*Key slice \[0x([0-9a-f]{16}), 0x([0-9a-f]{16})\]", mout, re.S)
            assert m_tile, mout
            mz, mx, my = map(int, m_tile.groups()[:3])
            gpt_oracle = load("gpt_rules", "oracle")
            x0, y0 = mx << (32 - mz), my << (32 - mz)
            exp_lo = gpt_oracle.code_of(x0, y0)
            span_bits = 2 * (32 - mz)
            exp_hi = 0xFFFFFFFFFFFFFFFF if span_bits >= 64 else (exp_lo | ((1 << span_bits) - 1))
            assert m_tile.group(4) == f"{exp_lo:016x}" and m_tile.group(5) == f"{exp_hi:016x}", (mout, exp_lo, exp_hi)

            # Light base map -> the base map is light, and the points keep the colors of the legend (since step 46; until then they were multiplied).
            chrome.click("#light-base")
            assert chrome.js("[getComputedStyle(document.querySelector('.base-dark')).filter, getComputedStyle(document.querySelector('.heat-layer')).mixBlendMode, "
                             "getComputedStyle(document.querySelector('.heat-layer')).filter]") == ["none", "normal", "none"]
            chrome.click("#light-base")

            # Open Engine Inspector via #engine-pill and run the one-click Prove-it warm + inline-304 benchmark!
            chrome.click("#engine-pill")
            chrome.wait("document.getElementById('engine-details').open")
            chrome.wait("document.getElementById('eng-health').textContent.includes('ok')")
            assert "SBs" in chrome.js("document.getElementById('eng-storage').textContent")
            tiles_n = int(chrome.js("document.getElementById('tiles').textContent"))
            chrome.js("document.getElementById('bench-btn').scrollIntoView({block:'center'})")
            chrome.click("#bench-btn")
            chrome.wait("document.getElementById('bench-out').textContent.includes('Inline 304')")
            bout = chrome.js("document.getElementById('bench-out').textContent")
            m304 = re.search(r"Inline 304[^\n]*\+(\d+) 304 · \+0 rd\n", bout)  # the page has no pictures any more
            assert m304 and int(m304.group(1)) == tiles_n, (bout, tiles_n)
            assert chrome.errors == [], chrome.errors

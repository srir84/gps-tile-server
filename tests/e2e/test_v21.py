"""End-to-end tests for v2.1 server flags (--cors, --allow-host, --public-cache), /healthz,
opt-in timed CSV export (&include_time=1 including pre-1970 UTC), and shareable UI controls."""
import http.client
import importlib.util
import json
import os
import pathlib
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


def build_timed_gpt2(tmp, name, rows_csv, time_step=1):
    csv_path = pathlib.Path(tmp) / f"{name}.csv"
    pts_path = pathlib.Path(tmp) / f"{name}.pts"
    out_path = pathlib.Path(tmp) / f"{name}.gpt2"
    csv_path.write_text(rows_csv, encoding="utf-8")
    r1 = run_cli("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "ts", "--strict",
                 "-o", pts_path, csv_path)
    assert r1.returncode == 0, r1
    r2 = run_cli("build", "--time-step", str(time_step), "-o", out_path, pts_path)
    assert r2.returncode == 0, r2
    return out_path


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


def test_cors_allow_host_public_cache_and_healthz():
    """catches: --cors failing to emit CORS/OPTIONS headers or breaking default 405, --allow-host rejecting valid reverse-proxy hostnames, --public-cache failing to switch ?v= Cache-Control, or /healthz not returning 503 after on-disk mutation"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2 = build_timed_gpt2(
            tmp, "corsds",
            "lon,lat,ts\n-73.98,40.75,2024-01-01T00:00:00Z\n-73.97,40.76,2024-01-01T00:01:00Z\n",
            time_step=60,
        )
        # CLI rejects bad --cors and --allow-host values and bare --cors consuming dataset path.
        assert run_cli("serve", "--cors", str(gpt2)).returncode == 2
        assert run_cli("serve", "--cors", "https://bad origin", str(gpt2)).returncode == 2
        assert run_cli("serve", "--allow-host", "bad:8080", str(gpt2)).returncode == 2

        # Default server: no CORS headers, OPTIONS -> 405 Allow: GET, HEAD, custom Host -> 403, ?v= -> private.
        with Server(gpt2) as srv:
            st, hdrs, body = http_req(srv.port, "GET", "/healthz")
            assert st == 200 and json.loads(body) == {"status": "ok", "datasets": 1}, (st, body)
            assert "access-control-allow-origin" not in hdrs, hdrs
            st_opt, h_opt, _ = http_req(srv.port, "OPTIONS", "/api/datasets")
            assert st_opt == 405 and h_opt.get("allow") == "GET, HEAD", (st_opt, h_opt)
            st_host, _, _ = http_req(srv.port, "GET", "/api/datasets", {"Host": "maps.example.com:8080"})
            assert st_host == 403, st_host
            ds = json.loads(http_req(srv.port, "GET", "/api/datasets")[2])["datasets"][0]
            _, h_tile, _ = http_req(srv.port, "GET", f"/tiles/corsds/0/0/0.png?v={ds['v']}")
            assert h_tile.get("cache-control") == "private, max-age=31536000, immutable", h_tile

        # Configured server: --cors, --allow-host, --public-cache.
        extra = ["--cors", "https://app.example.com", "--allow-host", "maps.example.com", "--public-cache"]
        with Server(gpt2, extra=extra) as srv:
            st_h, h_h, _ = http_req(srv.port, "GET", "/api/datasets", {"Host": "MAPS.EXAMPLE.COM:443"})
            assert st_h == 200, st_h
            assert h_h.get("access-control-allow-origin") == "https://app.example.com", h_h
            assert h_h.get("vary") == "Origin", h_h
            assert "X-Points" in h_h.get("access-control-expose-headers", ""), h_h

            # HEAD /healthz returns 200 with empty body.
            st_hh, _, b_hh = http_req(srv.port, "HEAD", "/healthz")
            assert st_hh == 200 and b_hh == b"", (st_hh, b_hh)

            # Error responses (400, 403, 404, 405) and export.csv all emit CORS headers; 405 lists OPTIONS.
            st_bad, h_bad, _ = http_req(srv.port, "GET", "/api/datasets", {"Host": "evil.example.com"})
            assert st_bad == 403 and h_bad.get("access-control-allow-origin") == "https://app.example.com", (st_bad, h_bad)
            st_400, h_400, _ = http_req(srv.port, "GET", "/api/datasets/corsds/count?bbox=bad")
            assert st_400 == 400 and h_400.get("access-control-allow-origin") == "https://app.example.com", (st_400, h_400)
            st_404, h_404, _ = http_req(srv.port, "GET", "/no-such-path")
            assert st_404 == 404 and h_404.get("access-control-allow-origin") == "https://app.example.com", (st_404, h_404)
            st_405, h_405, _ = http_req(srv.port, "POST", "/api/datasets")
            assert st_405 == 405 and h_405.get("allow") == "GET, HEAD, OPTIONS" and h_405.get("access-control-allow-origin") == "https://app.example.com", (st_405, h_405)
            st_exp, h_exp, _ = http_req(srv.port, "GET", "/api/datasets/corsds/export.csv?bbox=-75,40,-73,41")
            assert st_exp == 200 and h_exp.get("access-control-allow-origin") == "https://app.example.com", (st_exp, h_exp)

            # OPTIONS preflight: allowed host -> 204; bad host -> 403; body -> 400; metrics tracks route="options".
            st_opt, h_opt, b_opt = http_req(srv.port, "OPTIONS", "/tiles/corsds/0/0/0.png",
                                            {"Host": "maps.example.com"})
            assert st_opt == 204 and b_opt == b"", (st_opt, b_opt)
            assert h_opt.get("access-control-allow-origin") == "https://app.example.com", h_opt
            assert "OPTIONS" in h_opt.get("access-control-allow-methods", ""), h_opt
            st_obad, _, _ = http_req(srv.port, "OPTIONS", "/tiles/corsds/0/0/0.png", {"Host": "evil.example.com"})
            assert st_obad == 403, st_obad
            st_obody, _, _ = http_req(srv.port, "OPTIONS", "/tiles/corsds/0/0/0.png", {"Content-Length": "4"})
            assert st_obody == 400, st_obody
            _, _, b_met = http_req(srv.port, "GET", "/metrics")
            assert b'gpstiles_http_requests_total{route="options",code="204"} 1' in b_met, b_met

            # --public-cache switches versioned ?v= tiles to public while keeping unversioned tiles private, no-cache.
            ds = json.loads(http_req(srv.port, "GET", "/api/datasets")[2])["datasets"][0]
            st_unv, h_unv, _ = http_req(srv.port, "GET", "/tiles/corsds/0/0/0.png")
            assert st_unv == 200 and h_unv.get("cache-control") == "private, no-cache", (st_unv, h_unv)
            st_t, h_t, _ = http_req(srv.port, "GET", f"/tiles/corsds/0/0/0.png?v={ds['v']}")
            assert st_t == 200 and h_t.get("cache-control") == "public, max-age=31536000, immutable", (st_t, h_t)
            st_304, h_304, _ = http_req(srv.port, "GET", f"/tiles/corsds/0/0/0.png?v={ds['v']}",
                                        {"If-None-Match": h_t["etag"]})
            assert st_304 == 304 and h_304.get("cache-control") == "public, max-age=31536000, immutable", (st_304, h_304)
            assert h_304.get("access-control-allow-origin") == "https://app.example.com", h_304

            # Mutate the backing .gpt2 on disk -> /healthz must immediately report 503 degraded!
            with open(gpt2, "ab") as f:
                f.write(b"X")
            st_deg, _, b_deg = http_req(srv.port, "GET", "/healthz")
            assert st_deg == 503 and json.loads(b_deg) == {"status": "degraded", "datasets": 1, "unhealthy": 1}, (st_deg, b_deg)

        # Wildcard --cors "*" emits ACAO: * WITHOUT Vary: Origin, and v1 .gpt mutation also flips /healthz to 503.
        v1_csv = pathlib.Path(tmp) / "v1ds.csv"
        v1_pts = pathlib.Path(tmp) / "v1ds.pts"
        v1_gpt = pathlib.Path(tmp) / "v1ds.gpt"
        v1_csv.write_text("lon,lat\n-73.98,40.75\n", encoding="utf-8")
        assert run_cli("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", v1_pts, v1_csv).returncode == 0
        assert run_cli("build", "--format", "v1", "-o", v1_gpt, v1_pts).returncode == 0
        with Server(v1_gpt, extra=["--cors", "*"]) as srv:
            st_w, h_w, _ = http_req(srv.port, "GET", "/api/datasets")
            assert st_w == 200 and h_w.get("access-control-allow-origin") == "*" and "vary" not in h_w, (st_w, h_w)
            assert http_req(srv.port, "GET", "/healthz")[0] == 200
            with open(v1_gpt, "ab") as f:
                f.write(b"X")
            st_v1d, _, b_v1d = http_req(srv.port, "GET", "/healthz")
            assert st_v1d == 503 and json.loads(b_v1d) == {"status": "degraded", "datasets": 1, "unhealthy": 1}, (st_v1d, b_v1d)


def test_timed_csv_export_include_time_with_pre1970_and_full_span():
    """catches: &include_time=1 broken on full-span queries (WM bypassed), pre-1970 UTC dates wrong, default lon,lat header broken, or untimed dataset accepting include_time=1"""
    with tempfile.TemporaryDirectory() as tmp:
        gpt2 = build_timed_gpt2(
            tmp, "hist",
            "lon,lat,ts\n"
            "-73.98,40.75,1900-01-05T19:00:00Z\n"
            "-73.97,40.76,1969-12-31T23:59:59Z\n"
            "-73.96,40.77,1970-01-01T00:00:00Z\n"
            "-73.95,40.78,2024-02-29T12:34:56Z\n",
            time_step=60000,  # large step fits 124-year span in 16-bit WM buckets
        )
        # Also build a plain untimed v1 .gpt.
        u_csv = pathlib.Path(tmp) / "plain.csv"
        u_pts = pathlib.Path(tmp) / "plain.pts"
        u_gpt = pathlib.Path(tmp) / "plain.gpt"
        u_csv.write_text("lon,lat\n-73.98,40.75\n", encoding="utf-8")
        assert run_cli("import", "--lon-col", "1", "--lat-col", "2", "--skip", "1", "-o", u_pts, u_csv).returncode == 0
        assert run_cli("build", "-o", u_gpt, u_pts).returncode == 0

        # Exact quantized timestamps for time_step=60000 anchored at 1900-01-05T19:00:00Z (-2208574800).
        with Server(gpt2, u_gpt) as srv:
            # Default export (no include_time) still has 2 columns (lon,lat).
            st0, _, b0 = http_req(srv.port, "GET", "/api/datasets/hist/export.csv?bbox=-75,40,-73,41")
            l0 = b0.decode("utf-8").splitlines()
            assert st0 == 200 and l0[0] == "lon,lat" and len(l0) == 5, l0

            # Full-span (no t0/t1) with include_time=1 MUST still extract timestamps from WM!
            st1, _, b1 = http_req(srv.port, "GET", "/api/datasets/hist/export.csv?bbox=-75,40,-73,41&include_time=1")
            l1 = b1.decode("utf-8").splitlines()
            assert st1 == 200 and l1[0] == "lon,lat,time_utc" and len(l1) == 5, l1
            times = sorted(row.split(",")[2] for row in l1[1:])
            assert times[0] == "1900-01-05T19:00:00Z", times
            assert times[1].startswith("1969-12-31T") and times[1].endswith("Z"), times
            assert times[2].startswith("1969-12-31T") or times[2].startswith("1970-01-01T"), times
            assert times[-1].startswith("2024-02-29T") and times[-1].endswith("Z"), times

            # Filtered window with include_time=1 returns only matching pre-1970 point.
            st2, _, b2 = http_req(srv.port, "GET",
                                  "/api/datasets/hist/export.csv?bbox=-75,40,-73,41&t0=-2208574800&t1=-2208574800&include_time=1")
            l2 = b2.decode("utf-8").splitlines()
            assert st2 == 200 and l2[0] == "lon,lat,time_utc" and len(l2) == 2, l2
            assert l2[1].endswith(",1900-01-05T19:00:00Z"), l2

            # Untimed dataset rejects include_time=1 with 400; invalid value rejects with 400.
            assert http_req(srv.port, "GET", "/api/datasets/plain/export.csv?bbox=-75,40,-73,41&include_time=1")[0] == 400
            assert http_req(srv.port, "GET", "/api/datasets/hist/export.csv?bbox=-75,40,-73,41&include_time=yes")[0] == 400


def test_chrome_v21_ui_shareable_box_latency_light_map_and_timestamps():
    """catches: v2.1 UI regressions in shareable &box= URL restore, Clear/Copy API buttons, Last tile latency readout, Light base map toggle, Space play/pause, or opt-in Include timestamps checkbox"""
    browser = load("browser")
    if not browser.available():
        return "SKIPPED: no headless Chrome found"

    with tempfile.TemporaryDirectory() as tmp:
        gpt2 = build_timed_gpt2(
            tmp, "ui",
            "lon,lat,ts\n"
            "-73.98,40.75,2024-01-01T00:00:00Z\n"
            "-73.97,40.76,2024-01-01T01:00:00Z\n"
            "-73.96,40.77,2024-01-01T02:00:00Z\n",
            time_step=3600,
        )
        with Server(gpt2) as srv, browser.Browser() as chrome:
            base_url = f"http://127.0.0.1:{srv.port}"
            chrome.open(base_url + "/")
            chrome.wait("document.getElementById('latency').textContent.endsWith(' ms')")
            assert "box=" not in chrome.js("location.hash"), chrome.js("location.hash")

            # Light base map toggle adds/removes .base-light while preserving .base-dark.
            chrome.click("#light-base")
            assert chrome.js("document.querySelector('.base-dark').classList.contains('base-light')")
            chrome.click("#light-base")
            assert not chrome.js("document.querySelector('.base-dark').classList.contains('base-light')")

            # Draw a box around the viewport center (NO scrollIntoView: proves #box-tool fits above fold at 1200x800!).
            chrome.click("#box-tool")
            chrome.drag((350, 150), (880, 650))
            chrome.wait("!document.getElementById('export').hidden && !document.getElementById('box-clear').hidden && !document.getElementById('box-copy').hidden")
            h_with_box = chrome.js("location.hash")
            assert "box=" in h_with_box, h_with_box
            assert not chrome.js("document.getElementById('export-time').checked")
            href0 = chrome.js("document.getElementById('export').getAttribute('href')")
            assert "include_time=1" not in href0, href0
            chrome.click("#export-time")
            href1 = chrome.js("document.getElementById('export').getAttribute('href')")
            assert href1.endswith("&include_time=1"), href1

            # Reloading the shareable URL in a fresh page restores the box and counts automatically (and resets #export-time).
            chrome.open("about:blank")
            chrome.open(base_url + "/" + h_with_box)
            chrome.wait("!document.getElementById('box-clear').hidden && document.getElementById('box-count').textContent.includes('point')")
            assert not chrome.js("document.getElementById('export-time').checked")

            # Clicking Clear removes the box and strips &box= from location.hash.
            chrome.click("#box-clear")
            chrome.wait("document.getElementById('box-clear').hidden")
            assert "box=" not in chrome.js("location.hash"), chrome.js("location.hash")

            # Spacebar starts playback on timed dataset.
            chrome.js("document.activeElement && document.activeElement.blur()")
            chrome.js("document.dispatchEvent(new KeyboardEvent('keydown', {key: ' ', code: 'Space', bubbles: true}))")
            chrome.wait("document.getElementById('time-play').textContent === 'Pause' || document.getElementById('time-reset').disabled === false")
            assert chrome.errors == [], chrome.errors

        # Mobile 600x800: #time-section visible by default; #panel-toggle expands/collapses all other sections.
        with Server(gpt2) as srv, browser.Browser(600, 800) as narrow:
            narrow.open(f"http://127.0.0.1:{srv.port}/")
            narrow.wait("!document.getElementById('time-section').hidden")
            t_rect = narrow.js("(() => { const r = document.getElementById('time-section').getBoundingClientRect(); return [r.width, r.height]; })()")
            assert t_rect[0] > 100 and t_rect[1] > 50, t_rect
            narrow.click("#panel-toggle")
            assert narrow.js("document.getElementById('side').classList.contains('open')")
            assert narrow.js("document.getElementById('panel-toggle').getAttribute('aria-expanded')") == "true"
            narrow.click("#panel-toggle")
            assert not narrow.js("document.getElementById('side').classList.contains('open')")
            assert narrow.errors == [], narrow.errors

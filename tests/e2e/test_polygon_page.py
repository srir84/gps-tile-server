"""The map page's polygon tool (step 42) in headless Chrome: a polygon drawn with real clicks shows the count,
density, time histogram and export rows that Python finds for the same corners over the dataset's points
(tests/oracle/poly_rules.py); the address brings it back; Backspace, Enter, Escape and a double click; a refused
polygon shows the server's message; a repeated world; the time slider; two pinned areas of any shape."""
import importlib.util
import json
import math
import os
import pathlib
import random
import re
import subprocess
import tempfile
import time
import urllib.parse

TESTS = pathlib.Path(__file__).resolve().parents[1]


def load(name, folder="oracle"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


poly_rules, browser = load("poly_rules"), load("browser", "e2e")
Server = load("test_server", "e2e").Server
T0, STEP, HOURS = 1704067200, 3600, 8  # 2024-01-01T00:00:00Z, hourly buckets
ZOOM, REF = 10, (138368, 88832)  # the corner of tile 10/540/347 (near 10°E 50°N) in zoom-10 pixels
NUMBER = r"-?\d+\.\d{6}"


def pixel_lonlat(z, px, py):
    """(lon, lat) of map pixel (px, py) at zoom z (the map is 256 × 2^z pixels across)."""
    n = 256 * 2**z
    return px / n * 360 - 180, math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * py / n))))


def make_dataset(tmp):
    """A timed dataset of 700 points: 400 within 110 pixels of REF at zoom 10, 300 over Europe and Africa.
    Returns its path and the points as (world x, world y, timestamp), as Python reads the same CSV text."""
    rng, rows, points = random.Random(42), ["lon,lat,ts"], []
    lon0, lat0 = pixel_lonlat(ZOOM, *REF)
    for k in range(700):
        if k < 400:
            lon, lat = lon0 + rng.uniform(-0.15, 0.15), lat0 + rng.uniform(-0.1, 0.1)
        else:
            lon, lat = rng.uniform(-40, 70), rng.uniform(-40, 65)
        ts = T0 + rng.randrange(HOURS) * STEP + rng.randrange(STEP) if k else T0  # buckets count from the first timestamp
        rows.append(f"{lon:.6f},{lat:.6f},{ts}")
        lon, lat = (float(t) for t in rows[-1].split(",")[:2])
        points.append((poly_rules.world_x_point(lon), poly_rules.world_y(lat), ts))
    assert {(p[2] - T0) // STEP for p in points} == set(range(HOURS))
    return build(tmp, "pts", rows, "--time-step", STEP), points


def run(*args):
    done = subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True, timeout=30)
    assert done.returncode == 0, done.stderr


def build(tmp, name, rows, *options):
    csv, pts, out = (pathlib.Path(tmp) / f"{name}.{ext}" for ext in ("csv", "pts", "gpt2"))
    csv.write_text("\n".join(rows) + "\n")
    run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "ts", "--strict", "-o", pts, csv)
    run("build", *options, "-o", out, pts)
    return out


def near_ref(rng, n, start):
    """n points within 75 pixels of REF at zoom 10, in the 8 hours from start: CSV rows, and the points as make_dataset gives them."""
    lon0, lat0 = pixel_lonlat(ZOOM, *REF)
    rows = [f"{lon0 + rng.uniform(-0.1, 0.1):.6f},{lat0 + rng.uniform(-0.06, 0.06):.6f},{start + rng.randrange(HOURS * STEP) if k else start}" for k in range(n)]
    fields = [r.split(",") for r in rows]
    return ["lon,lat,ts"] + rows, [(poly_rules.world_x_point(float(a)), poly_rules.world_y(float(b)), int(t)) for a, b, t in fields]


class Page:
    """The page on the dataset, with what the tests do to it."""

    def __init__(self, chrome, server, address=None):
        self.chrome, self.server = chrome, server
        lon, lat = pixel_lonlat(ZOOM, *REF)
        chrome.open(f"http://127.0.0.1:{server.port}/" + (address or f"#pts/{ZOOM}/{lat:.9f}/{lon:.9f}"))
        chrome.wait("typeof state === 'object' && state.current && /^[0-9,]+$/.test(document.getElementById('in-view').textContent)")

    def text(self, id):
        return self.chrome.js(f"document.getElementById('{id}').textContent")

    def hidden(self, id):
        return self.chrome.js(f"document.getElementById('{id}').hidden")

    def pressed(self):
        return self.chrome.js("document.getElementById('poly-tool').getAttribute('aria-pressed')")

    def screen(self, dx, dy):
        """Where pixel REF + (dx, dy) of the zoom-10 map is on screen now."""
        lon, lat = pixel_lonlat(ZOOM, *REF)
        x, y = self.chrome.js(f"(() => {{ const p = map.latLngToContainerPoint([{lat!r}, {lon!r}]); return [p.x, p.y]; }})()")
        return x + dx, y + dy

    def click_at(self, x, y, count=1):
        self.chrome.mouse("mouseMoved", x, y)
        for kind, buttons in (("mousePressed", 1), ("mouseReleased", 0)):
            self.chrome.call("Input.dispatchMouseEvent", type=kind, x=x, y=y, button="left", buttons=buttons, clickCount=count)

    def key(self, name, code):
        for kind in ("keyDown", "keyUp"):
            self.chrome.call("Input.dispatchKeyEvent", type=kind, key=name, code=name, windowsVirtualKeyCode=code)

    def draw(self, offsets, finish="first"):
        """Clicks the polygon tool, a corner at each REF + offset, then finishes the way asked."""
        self.chrome.click("#poly-tool")
        for dx, dy in offsets:
            self.click_at(*self.screen(dx, dy))
        if finish == "first":
            self.click_at(*self.screen(*offsets[0]))
        elif finish == "enter":
            self.key("Enter", 13)

    def wait_count(self):
        self.chrome.wait("/^[0-9,]+ points?$/.test(document.getElementById('box-count').textContent)")
        return int(self.text("box-count").split()[0].replace(",", ""))

    def asked(self, what="/count?"):
        """The polygon of the page's last request of this kind, as the text it sent."""
        urls = [u for u in self.chrome.js("performance.getEntriesByType('resource').map((e) => e.name)") if what in u and "poly=" in u]
        return urllib.parse.unquote(urls[-1].split("poly=")[1].split("&")[0])

    def window(self):
        """The time window in the address: (t0, t1), or None."""
        found = re.search(r"[?&]t0=(-?\d+)&t1=(-?\d+)", self.chrome.js("location.hash"))
        return (int(found[1]), int(found[2])) if found else None


def corners_of(text):
    values = [float(v) for v in text.split(",")]
    return list(zip(values[0::2], values[1::2]))


def same_corners(text, offsets, turn=0.0):
    """The polygon's text has six decimals and the corners clicked, in order: REF + each offset at zoom 10."""
    assert re.fullmatch(f"{NUMBER},{NUMBER}(,{NUMBER},{NUMBER})+", text), text
    got, want = corners_of(text), [pixel_lonlat(ZOOM, REF[0] + dx, REF[1] + dy) for dx, dy in offsets]
    assert len(got) == len(want), (got, want)
    for (lon, lat), (wlon, wlat) in zip(got, want):
        assert abs(lon - (wlon + turn)) < 1e-6 and abs(lat - wlat) < 1e-6, (got, want)


def inside(points, text, window=None):
    """The points in the polygon (and the time window), by Python's own exact rules."""
    kind, verts = poly_rules.parse_poly(text)
    assert kind == "ok", (text, verts)
    return [p for p in points if poly_rules.covers(verts, p[:2])
            and (window is None or window[0] <= T0 + (p[2] - T0) // STEP * STEP <= window[1])]


def sphere_km2(text, strips=20000):
    """The polygon's area on the sphere, added up from thin strips between parallels (its edges are straight on the map)."""
    def merc(lat):
        return math.asinh(math.tan(math.radians(lat)))
    ring = [(math.radians(lon), merc(lat)) for lon, lat in corners_of(text)]
    low, high = min(y for _, y in ring), max(y for _, y in ring)
    total = 0.0
    for k in range(strips):
        y0, y1 = low + (high - low) * k / strips, low + (high - low) * (k + 1) / strips
        mid, cuts = (y0 + y1) / 2, []
        for (xa, ya), (xb, yb) in zip(ring, ring[1:] + ring[:1]):
            if (ya <= mid) != (yb <= mid):
                cuts.append(xa + (xb - xa) * (mid - ya) / (yb - ya))
        cuts.sort()
        width = sum(b - a for a, b in zip(cuts[0::2], cuts[1::2]))
        total += width * (math.tanh(y1) - math.tanh(y0))  # sin(lat) = tanh(Mercator y)
    return 6371.0088**2 * total


def same_km2(text, km2):
    """The first area in a text of the page is this one, as the page rounds it (whole km² from 100 km²)."""
    return abs(float(re.search(r"([0-9.,]+) km²", text)[1].replace(",", "")) - km2) < (0.051 if km2 < 100 else 0.51)


CONCAVE = [(-90, -70), (95, -60), (20, 0), (80, 75), (-100, 60)]  # an arrow shape: pixels from REF


def test_a_drawn_polygon_shows_what_python_counts_in_it():
    """catches: a polygon counted as its bounding box, corners sent in another order or place than clicked, a density over the wrong area, a histogram or an export link still for the box or the view, an address that loses the polygon or its decimals"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            assert page.pressed() == "false" and page.hidden("poly-hint")
            chrome.click("#poly-tool")
            assert page.pressed() == "true" and "corner 1" in page.text("poly-hint"), page.text("poly-hint")
            chrome.click("#poly-tool")
            assert page.pressed() == "false" and page.hidden("poly-hint")

            page.draw(CONCAVE[:2], finish=None)
            assert "corner 3" in page.text("poly-hint"), page.text("poly-hint")
            # A line follows the pointer from the corners set so far.
            x, y = page.screen(40, 30)
            chrome.mouse("mouseMoved", x, y)
            line = chrome.js("box.getLatLngs()[0].map((p) => [p.lng, p.lat])")
            want_lon, want_lat = pixel_lonlat(ZOOM, REF[0] + 40, REF[1] + 30)
            assert len(line) == 3 and abs(line[2][0] - want_lon) < 1e-6 and abs(line[2][1] - want_lat) < 1e-6, (line, want_lon, want_lat)
            for dx, dy in CONCAVE[2:]:
                page.click_at(*page.screen(dx, dy))
            assert "first corner" in page.text("poly-hint") and "Enter" in page.text("poly-hint"), page.text("poly-hint")
            page.click_at(*page.screen(*CONCAVE[0]))
            shown = page.wait_count()
            assert page.pressed() == "false" and page.hidden("poly-hint")
            text = page.asked()
            same_corners(text, CONCAVE)
            want = inside(points, text)
            box = [p for p in points if abs(p[0] - REF[0] * 2**14) < 101 * 2**14 and abs(p[1] - REF[1] * 2**14) < 76 * 2**14]
            assert shown == len(want) and 50 < len(want) < len(box) - 20, (shown, len(want), len(box))  # not its bounding box
            assert page.text("box-text") == "Polygon of 5 corners", page.text("box-text")

            # Area and density.
            km2 = sphere_km2(text)
            stats = re.fullmatch(r"[0-9,]+ km² · ([0-9.]+) pts/km² · .*", page.text("box-stats"))
            assert stats and same_km2(page.text("box-stats"), km2) and km2 > 100, (page.text("box-stats"), km2)
            assert abs(float(stats[1]) - len(want) / km2) <= 0.0051, (page.text("box-stats"), len(want) / km2)

            # The time histogram is the polygon's.
            chrome.wait("state.boxHist !== null")
            hist = chrome.js("state.boxHist")
            hours = poly_rules.eval_histogram(points, poly_rules.parse_poly(text)[1], T0, STEP, 3, HOURS - 1, hist["bins"])
            assert hist["total"] == sum(hist["counts"]) == len(want) and hist["counts"] == hours["counts"], (hist, hours)
            same_corners(page.asked("/histogram?"), CONCAVE)

            # The export link and Copy API.
            href = chrome.js("document.getElementById('export').getAttribute('href')")
            assert f"poly={text}&" in urllib.parse.unquote(href) and chrome.js("document.getElementById('box-copy').dataset.url") == href, href
            status, _, body = server.get(href)
            rows = body.decode().splitlines()[1:]
            assert status == 200 and len(rows) == len(want), (status, len(rows), len(want))
            got = sorted((poly_rules.world_x_point(float(r.split(",")[0])), poly_rules.world_y(float(r.split(",")[1]))) for r in rows)
            assert got == sorted(p[:2] for p in want), "the exported rows aren't the polygon's points"
            chrome.click("#export-time")
            href = chrome.js("document.getElementById('export').getAttribute('href')")
            rows = server.get(href)[2].decode().splitlines()
            assert "include_time=1" in href and len(rows) == len(want) + 1 and rows[1].count(",") == 2, (href, rows[:2])

            # The address carries the polygon, and a reload asks for the same one again.
            assert f"poly={text}" in urllib.parse.unquote(chrome.js("location.hash")), chrome.js("location.hash")
            chrome.reload()
            chrome.wait("typeof state === 'object' && !!state.current")
            assert page.wait_count() == len(want) and page.asked() == text, (page.text("box-count"), page.asked())
            drawn = chrome.js("box.getLatLngs()[0].map((p) => [p.lng, p.lat])")
            assert [tuple(c) for c in drawn] == corners_of(text), (drawn, text)
            chrome.click("#box-clear")
            assert "poly=" not in chrome.js("location.hash") and page.text("box-count") == "" and chrome.js("box === null")
            assert not chrome.problems(), chrome.problems()


def settled(page):
    """The map has stopped moving after a drag."""
    page.chrome.js("new Promise((done) => setTimeout(done, 700))")


def test_keys_a_double_click_a_tap_and_a_drag_while_drawing():
    """catches: Backspace removing nothing or every corner, Escape leaving half a polygon or the tool on, Escape before the first corner throwing the old area away, Escape after the last corner was taken back leaving the old area in the address, a slow click next to a corner ignored, a double click setting its second click as a corner or zooming the map, a drag of the map setting a corner or not moving the map, a tap ignored, a 65th corner"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            # First of all, so that the page's handlers are in the order a visitor finds them.
            # A drag between two corners moves the map and sets no corner; a tap sets one; a double click finishes.
            quad = [(-60, -80), (70, -50), (90, 60), (-40, 90)]
            page.draw(quad[:1], finish=None)
            before = page.screen(0, 0)
            chrome.drag((before[0] + 150, before[1] + 150), (before[0] + 90, before[1] + 110), steps=20)
            settled(page)
            after = page.screen(0, 0)
            assert abs(after[0] - before[0] + 60) <= 3 and abs(after[1] - before[1] + 40) <= 3, (before, after)
            page.click_at(*page.screen(*quad[1]))
            x, y = page.screen(*quad[2])
            chrome.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=[{"x": x, "y": y, "id": 1}])
            chrome.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
            chrome.wait("document.getElementById('poly-hint').textContent.includes('first corner')")
            x, y = page.screen(*quad[3])
            page.click_at(x, y)
            page.click_at(x, y, count=2)
            first = page.wait_count()
            same_corners(page.asked(), quad)
            assert first == len(inside(points, page.asked())) > 30 and page.pressed() == "false", first
            settled(page)  # a zoom would have started by now
            assert chrome.js("map.getZoom()") == ZOOM and page.screen(0, 0) == after, (chrome.js("map.getZoom()"), page.screen(0, 0), after)
            # A double click on the first corner: its first click finishes, the rest of it does nothing.
            page.draw(quad, finish=None)
            page.click_at(*page.screen(*quad[0]))
            page.click_at(*page.screen(*quad[0]), count=2)
            assert page.wait_count() == first and page.pressed() == "false"
            same_corners(page.asked(), quad)
            settled(page)
            assert chrome.js("map.getZoom()") == ZOOM and page.screen(0, 0) == after and page.wait_count() == first, chrome.js("map.getZoom()")

            # Backspace takes the wrong corner away, Enter finishes.
            page.draw(quad[:2] + [(300, -200), (-200, -150)], finish=None)
            page.key("Backspace", 8)
            page.key("Backspace", 8)
            assert "corner 3" in page.text("poly-hint"), page.text("poly-hint")
            for dx, dy in quad[2:]:
                page.click_at(*page.screen(dx, dy))
            page.key("Enter", 13)
            assert page.wait_count() == first
            same_corners(page.asked(), quad)

            # Escape before the first corner: the tool is off and the finished polygon is still there.
            chrome.click("#poly-tool")
            page.key("Escape", 27)
            assert page.pressed() == "false" and page.wait_count() == first and "poly=" in chrome.js("location.hash")
            # Escape after two corners: nothing is left of the old or the new polygon.
            page.draw([(10, 10), (60, 20)], finish=None)
            assert chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 1
            page.key("Escape", 27)
            assert page.pressed() == "false" and page.text("box-count") == "" and "poly=" not in chrome.js("location.hash")
            assert chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 0
            assert page.text("box-text") == "Drag on the map to measure or export an area." and not page.hidden("box-text")
            page.key("Enter", 13)  # no tool is on: nothing to finish
            page.key("Backspace", 8)

            # Two corners next to each other, set one after the other: that is no double click.
            close = [quad[0], quad[1], (quad[1][0] + 6, quad[1][1] + 3), quad[3]]
            page.draw(close[:2], finish=None)
            time.sleep(0.6)
            for offset in close[2:]:
                page.click_at(*page.screen(*offset))
            page.key("Enter", 13)
            page.wait_count()
            same_corners(page.asked(), close)
            # The only corner taken back, then Escape: the polygon from before is gone from the map and from the address.
            page.draw(quad[:1], finish=None)
            page.key("Backspace", 8)
            page.key("Escape", 27)
            assert page.pressed() == "false" and page.text("box-count") == "" and "poly=" not in chrome.js("location.hash"), chrome.js("location.hash")
            assert chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 0

            # The 64th corner finishes the polygon by itself.
            circle = [(round(100 + 150 * math.cos(k * math.pi / 32 + 0.1)), round(60 + 150 * math.sin(k * math.pi / 32 + 0.1))) for k in range(64)]
            page.draw(circle[:63], finish=None)
            assert page.pressed() == "true"
            page.click_at(*page.screen(*circle[63]))
            shown = page.wait_count()
            same_corners(page.asked(), circle)
            assert page.pressed() == "false" and shown == len(inside(points, page.asked())) and 30 < shown < 390, shown
            assert page.text("box-text") == "Polygon of 64 corners", page.text("box-text")
            # After drawing, a double click zooms again.
            settled(page)
            page.click_at(300, 600)
            page.click_at(300, 600, count=2)
            chrome.wait(f"map.getZoom() === {ZOOM + 1}")
            assert not chrome.problems(), chrome.problems()


def refusals(chrome):
    """The page's problems, without the browser's own note of each refused request. Nothing else may be wrong."""
    problems = chrome.problems()
    assert not problems.get("errors") and not problems.get("violations"), problems
    return [e for e in problems.get("log", []) if "/count?poly=" not in e["url"] and "/histogram?poly=" not in e["url"]]


def test_a_refused_polygon_shows_the_servers_message_and_the_map_still_works():
    """catches: a refused polygon shown as 0 points or as an old count, the server's reason thrown away, an export link for a polygon that has no count, an address with too many corners breaking the page, drawing impossible after a refusal, a refused Area B said to be updating for ever"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            bow_tie = [(-80, -60), (80, 60), (80, -60), (-80, 60)]
            page.draw(bow_tie)
            chrome.wait("document.getElementById('box-count').textContent === 'error 400'")
            text = page.asked()
            same_corners(text, bow_tie)
            assert poly_rules.parse_poly(text) == ("bad", "self-intersection"), poly_rules.parse_poly(text)
            status, _, body = server.get(f"/api/datasets/pts/count?poly={text}")  # what the server says to anyone
            assert status == 400 and page.text("box-text") == body.decode().strip() != "", (status, body, page.text("box-text"))
            assert page.hidden("export") and page.hidden("box-pin-a") and page.hidden("box-copy") and page.hidden("box-stats")
            assert not page.hidden("box-clear") and chrome.js("state.boxHist") is None

            # The map still works: another polygon is counted.
            triangle = [(-70, -50), (60, -40), (0, 70)]
            page.draw(triangle, finish="enter")
            shown = page.wait_count()
            same_corners(page.asked(), triangle)
            assert shown == len(inside(points, page.asked())) > 20 and page.text("box-text") == "Polygon of 3 corners", shown
            assert refusals(chrome) == [], refusals(chrome)

            # 65 corners in an address: 422, with the server's words.
            lon, lat = pixel_lonlat(ZOOM, *REF)
            many = ",".join(f"{lon + 0.1 * math.cos(k / 65 * 2 * math.pi):.6f},{lat + 0.05 * math.sin(k / 65 * 2 * math.pi):.6f}" for k in range(65))
            assert poly_rules.parse_poly(many)[0] == "limit"
            page = Page(chrome, server, f"#pts/{ZOOM}/{lat:.6f}/{lon:.6f}?poly={many}")
            chrome.reload()  # only the part after # changed: load the page anew
            chrome.wait("document.getElementById('box-count').textContent === 'error 422'")
            status, _, body = server.get(f"/api/datasets/pts/count?poly={many}")
            assert status == 422 and page.text("box-text") == body.decode().strip() != "", (status, body, page.text("box-text"))
            chrome.click("#box-clear")
            page.draw(triangle)
            assert page.wait_count() == shown

            # As Area B it is said to have no count, not to be on its way.
            chrome.click("#box-pin-a")
            page.draw(bow_tie)
            chrome.wait("document.getElementById('box-count').textContent === 'error 400'")
            lines = page.text("ab-body").split("\n")
            assert lines[0].startswith(f"A: {shown} pts") and lines[1:] == ["B: no count"], lines
            assert refusals(chrome) == [], refusals(chrome)


def test_a_polygon_in_a_repeated_world_at_the_maps_edge_and_across_the_180_line():
    """catches: corners of a repeated world sent as longitudes below -180 (refused) or each turned on its own (another shape), a latitude past the map's edge sent on, a polygon across the 180° line sent anyway or counted as 0, a large polygon's area taken as flat"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server, "#pts/1/0/0")  # zoom 1: the world is 512 pixels wide, so it shows more than twice
            cx, cy = chrome.js("(() => { const p = map.latLngToContainerPoint([0, 0]); return [p.x, p.y]; })()")

            def click_lon(lon, dy, copy=-1):  # in the copy of the world to the left of the real one
                x, y = cx + copy * 512 + round(lon / 360 * 512), cy + dy
                assert chrome.js(f"!!document.elementFromPoint({x}, {y}).closest('#map')"), (x, y)
                page.click_at(x, y)
                return pixel_lonlat(1, 256 + round(lon / 360 * 512), 256 + dy)

            chrome.click("#poly-tool")
            want = [click_lon(lon, dy) for lon, dy in [(-28, -70), (63, -60), (50, 60), (-35, 40)]]
            page.key("Enter", 13)
            shown = page.wait_count()
            text = page.asked()
            for (lon, lat), (wlon, wlat) in zip(corners_of(text), want):  # the real world's longitudes
                assert abs(lon - wlon) < 1e-6 and abs(lat - wlat) < 1e-6, (text, want)
            assert len(corners_of(text)) == 4 and shown == len(inside(points, text)) and 100 < shown < 300, (text, shown)
            assert chrome.js("box.getLatLngs()[0].every((p) => p.lng < -180)"), "the polygon isn't where it was drawn"
            km2 = sphere_km2(text)
            stats = re.match(r"([0-9.]+)M km² · ", page.text("box-stats"))
            assert stats and abs(float(stats[1]) * 1e6 - km2) < 5100 and km2 > 4e7, (page.text("box-stats"), km2)

            # A corner above the world's top edge is put on the edge.
            chrome.click("#poly-tool")
            top = click_lon(10, -330, 0)
            assert top[1] > 86, top  # past the edge of the map
            click_lon(60, -60, 0), click_lon(-30, -50, 0)
            page.key("Enter", 13)
            chrome.wait(f"document.getElementById('box-text').textContent === 'Polygon of 3 corners' && location.hash.includes('85.051100')")
            shown = page.wait_count()
            assert corners_of(page.asked())[0][1] == 85.0511 and shown == len(inside(points, page.asked())) > 50, (page.asked(), shown)

            # Across the 180° line: not sent. The hint says why, and drawing goes on.
            asked = len(chrome.js("performance.getEntriesByType('resource').map((e) => e.name)"))
            chrome.click("#poly-tool")
            click_lon(150, -40), click_lon(160, 60), click_lon(-160, 10, 0)  # 150°E and 160°E in the copy, 160°W next to them
            page.key("Enter", 13)
            assert page.text("poly-hint") == "Draw one polygon on each side of the 180° line.", page.text("poly-hint")
            assert page.pressed() == "true" and page.text("box-count") == ""
            assert len(chrome.js("performance.getEntriesByType('resource').map((e) => e.name)")) == asked
            page.key("Backspace", 8)
            click_lon(175, 10)
            page.key("Enter", 13)
            shown = page.wait_count()
            lons = [c[0] for c in corners_of(page.asked())]
            assert all(abs(a - b) < 0.5 for a, b in zip(lons, [150, 160, 175])) and shown == len(inside(points, page.asked())), (lons, shown)
            assert not chrome.problems(), chrome.problems()


def test_a_polygons_count_follows_the_time_slider():
    """catches: a polygon's count, A → B line, histogram or export link left at the old time window when the slider moves, or asked for the bounding box once a time is given, the old density next to a count that is still to come"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            page.draw(CONCAVE)
            everything = page.wait_count()
            text = page.asked()
            assert everything == len(inside(points, text)) and not page.hidden("box-stats")
            assert chrome.js("(() => { countBox(boxBounds); return document.getElementById('box-stats').hidden; })()"), "the old density stays"
            assert page.wait_count() == everything and not page.hidden("box-stats")
            for preset in ("first25", "last25"):
                chrome.click(f'#time-presets button[data-preset="{preset}"]')
                chrome.wait("location.hash.includes('t0=') && (document.getElementById('export').getAttribute('href') || '').includes(location.hash.match(/t0=-?[0-9]+&t1=-?[0-9]+/)[0])")
                window = page.window()
                want = inside(points, text, window)
                assert T0 <= window[0] <= window[1] < T0 + HOURS * STEP and 0 < len(want) < everything, (window, len(want))
                assert page.wait_count() == len(want), (preset, page.text("box-count"), len(want))
                href = chrome.js("document.getElementById('export').getAttribute('href')")
                assert f"poly={text}&" in urllib.parse.unquote(href) and len(server.get(href)[2].decode().splitlines()) == len(want) + 1, href
            # The slider itself.
            chrome.js("""(() => { const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '2'; a.dispatchEvent(new Event('input', {bubbles: true}));
                b.value = '4'; b.dispatchEvent(new Event('change', {bubbles: true})); })()""")
            window = (T0 + 2 * STEP, T0 + 5 * STEP - 1)
            chrome.wait(f"location.hash.includes('t0={window[0]}&t1={window[1]}')")
            chrome.wait(f"document.getElementById('box-count').textContent === '{len(inside(points, text, window))} points'")

            # Two periods compared: A → B.
            chrome.click("#time-compare")
            chrome.wait("!document.getElementById('box-diff').hidden")
            found = re.search(r"t0=(\d+)&t1=(\d+)&t0b=(\d+)&t1b=(\d+)", chrome.js("location.hash"))
            a, b = (len(inside(points, text, (int(found[i]), int(found[i + 1])))) for i in (1, 3))
            assert page.text("box-diff").startswith(f"A → B: {a} → {b} ({'+' if b >= a else ''}{b - a}"), (page.text("box-diff"), a, b)
            assert page.wait_count() == b and a != b, (a, b)
            assert not chrome.problems(), chrome.problems()


def test_two_pinned_areas_of_any_shape_are_compared():
    """catches: Pin Area A turning a polygon into its bounding box or taking it off the map, Area A's count not following the time slider, a box that can't be compared with a polygon, a pinned box no longer counted like before"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, points = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            left, right = [(-105, -100), (-10, -20), (-100, 95)], [(100, -90), (20, -10), (40, 100), (105, 80)]
            page.draw(left)
            a = page.wait_count()
            a_text = page.asked()
            a_km2 = sphere_km2(a_text)
            assert a == len(inside(points, a_text)) > 20
            chrome.click("#box-pin-a")
            chrome.wait("!document.getElementById('ab-card').hidden")
            assert page.text("ab-body").startswith(f"Area A: {a} pts · ") and same_km2(page.text("ab-body"), a_km2), (page.text("ab-body"), a, a_km2)
            assert page.text("box-count") == "" and "poly=" not in chrome.js("location.hash")
            assert chrome.js("map.hasLayer(state.areaA.rect) && state.areaA.rect.getLatLngs()[0].length") == 3

            # Area B: another polygon.
            page.draw(right, finish="enter")
            b = page.wait_count()
            b_text = page.asked()
            assert b == len(inside(points, b_text)) > 20 and b != a
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('B: {b} pts')")
            lines = page.text("ab-body").split("\n")
            assert lines[0].startswith(f"A: {a} pts · ") and lines[1].startswith(f"B: {b} pts · "), lines
            assert same_km2(lines[0], a_km2) and same_km2(lines[1], sphere_km2(b_text)), (lines, a_km2, sphere_km2(b_text))
            assert chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 2

            # Both follow the time slider.
            chrome.click('#time-presets button[data-preset="first25"]')
            chrome.wait("location.hash.includes('t0=')")
            aw, bw = len(inside(points, a_text, page.window())), len(inside(points, b_text, page.window()))
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('A: {aw} pts') && document.getElementById('ab-body').textContent.includes('B: {bw} pts')")
            assert 0 < aw < a and 0 < bw < b, (aw, a, bw, b)
            chrome.click("#time-reset")
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('A: {a} pts')")

            # Area B: a box. Then that box as Area A, and a polygon as Area B.
            chrome.click("#box-tool")
            chrome.drag(page.screen(10, -90), page.screen(100, 90))
            in_box = page.wait_count()
            asked = [u for u in chrome.js("performance.getEntriesByType('resource').map((e) => e.name)") if "/count?bbox=" in u]
            w, s, e, n = (float(v) for v in urllib.parse.unquote(asked[-1]).split("bbox=")[1].split("&")[0].split(","))
            x0, x1, y0, y1 = poly_rules.world_x_edge(w), poly_rules.world_x_edge(e), poly_rules.world_y(n), poly_rules.world_y(s)
            assert abs(x0 - (REF[0] + 10) * 2**14) <= 1 and abs(y1 - (REF[1] + 90) * 2**14) <= 1, (w, s, e, n)
            assert in_box == sum(1 for p in points if x0 <= p[0] <= x1 and y0 <= p[1] <= y1) > 20, in_box
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('A: {a} pts') && document.getElementById('ab-body').textContent.includes('B: {in_box} pts')")
            chrome.click("#box-pin-a")
            chrome.wait(f"document.getElementById('ab-body').textContent.startsWith('Area A: {in_box} pts')")
            assert chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 1
            page.draw(left)
            assert page.wait_count() == a
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('A: {in_box} pts') && document.getElementById('ab-body').textContent.includes('B: {a} pts')")
            chrome.click("#ab-clear")
            assert page.hidden("ab-card") and chrome.js("document.querySelectorAll('#map .leaflet-overlay-pane path').length") == 1
            assert not chrome.problems(), chrome.problems()


def test_two_areas_are_counted_in_the_same_version_of_the_data():
    """catches: Area A counted before and Area B after a day of data was added, shown side by side; a count refused because the data changed and never asked again; the page left with the old number of points, or an export that stops at the old count"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp, rng = pathlib.Path(tmp), random.Random(41)
        days = [near_ref(rng, n, T0 + day * 86400) for day, n in enumerate((300, 600))]
        files = [build(tmp, f"day{day}", rows, "--grid", f"{T0}:{STEP}") for day, (rows, _) in enumerate(days)]
        (tmp / "m").mkdir()
        man = tmp / "m" / "pts.gpsm"
        run("manifest", "add", man, files[0])
        with Server(man) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            page.draw(CONCAVE)
            before = page.wait_count()
            assert before == len(inside(days[0][1], page.asked())) > 50
            chrome.click("#box-pin-a")
            chrome.wait(f"document.getElementById('ab-body').textContent.startsWith('Area A: {before} pts')")
            chrome.js("""window.shown = []; new MutationObserver(() => shown.push(document.getElementById('ab-body').textContent))
                .observe(document.getElementById('ab-body'), {childList: true, characterData: true, subtree: true}); 0""")
            page.draw(CONCAVE)
            assert page.wait_count() == before
            href = chrome.js("document.getElementById('export').getAttribute('href')")
            run("manifest", "add", man, files[1])
            assert server.get("/api/datasets/pts")[0] == 200  # the server has seen it when this is answered; the page hasn't
            after = len(inside(days[0][1] + days[1][1], page.asked()))
            assert "snapshot" not in href and len(server.get(href)[2].splitlines()) == 1 + after  # all the rows there are now
            page.draw(CONCAVE)
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('B: {after} pts')")
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('A: {after} pts')")
            assert after > 2 * before and page.wait_count() == after and "nearly equal density" in page.text("ab-body"), page.text("ab-body")
            seen = chrome.js("shown")
            assert not [t for t in seen if f"A: {before} pts" in t and f"B: {after} pts" in t], seen
            chrome.wait(f"state.boxHist && state.boxHist.total === {after} && state.current.points === 900")
            assert page.text("points") == "900"
            log = [e for e in chrome.problems().get("log", []) if not ("snapshot=" in e["url"] and "409" in e["text"])]
            assert not log and not chrome.problems().get("errors"), chrome.problems()


def test_everything_on_screen_moves_to_the_new_data_together():
    """catches: a share of the view made of the new area's count and the old view's, the number under a resting pointer left from the old data, a histogram asked without its version, or counts that never come because /api/datasets failed once or answered with what it knew before the change"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp, rng = pathlib.Path(tmp), random.Random(43)
        lon, lat = pixel_lonlat(ZOOM, REF[0] + 20.5, REF[1] + 20.5)  # many points in one pixel, for the pointer
        days = [near_ref(rng, n, T0 + day * 86400)[0] + [f"{lon:.6f},{lat:.6f},{T0 + day * 86400 + k}" for k in range(more)]
                for day, (n, more) in enumerate(((300, 40), (600, 90)))]
        # And 1,500 outside the polygon but in view, so that the new count could pass for a share of the old view.
        days[0] += [",".join(f"{v:.6f}" for v in pixel_lonlat(ZOOM, REF[0] + rng.uniform(200, 350), REF[1] + rng.uniform(-200, 200))) + f",{T0 + k}"
                    for k in range(1500)]
        files = [build(tmp, f"day{day}", rows, "--grid", f"{T0}:{STEP}") for day, rows in enumerate(days)]
        (tmp / "m").mkdir()
        man = tmp / "m" / "pts.gpsm"
        run("manifest", "add", man, files[0])
        with Server(man) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            page.draw(CONCAVE)
            before = page.wait_count()
            chrome.mouse("mouseMoved", *page.screen(20.5, 20.5))
            chrome.wait("/^[0-9]+ points?$/.test(document.getElementById('hover').textContent)")
            pixel = chrome.js("pixelBox(map.containerPointToLayerPoint(mouseAt))")

            def here():
                return json.loads(server.get(f"/api/datasets/pts/count?{pixel}")[2])["count"]
            old = here()
            assert page.text("hover") == f"{old} points" and old >= 40, (page.text("hover"), old)
            shares = {f"{before / 1840 * 100:.1f}% of view"}
            chrome.wait("document.getElementById('box-stats').textContent.endsWith('of view')")
            # The first time /api/datasets fails, the second time its answer is from before the change. The tiles, and with them the
            # number of points in view, come last.
            chrome.js("""window.asked = []; window.stats = []; window.tries = 0; window.real = window.fetch;
                window.before = null; real("/api/datasets").then((r) => r.text()).then((t) => { before = t; });
                window.fetch = async (url, options) => {
                    asked.push(String(url));
                    if (url === "/api/datasets" && tries++ < 2) return tries === 1 ? new Response("busy", {status: 503}) : new Response(before);
                    const answer = await real(url, options);
                    if (String(url).startsWith("/tiles/")) await new Promise((r) => setTimeout(r, 600));
                    return answer;
                };
                new MutationObserver(() => stats.push(document.getElementById('box-stats').textContent))
                    .observe(document.getElementById('box-stats'), {childList: true, characterData: true, subtree: true}); 0""")
            chrome.wait("before !== null")
            run("manifest", "add", man, files[1])
            assert server.get("/api/datasets/pts")[0] == 200
            new = here()
            assert new >= old + 90
            chrome.js("countBox(boxBounds, false); 0")  # this count is refused
            chrome.wait(f"document.getElementById('hover').textContent === '{new} points'")
            chrome.wait("document.getElementById('in-view').textContent === '2,530'")
            after = page.wait_count()
            assert after == chrome.js("lastBoxCount") > before and chrome.js("tries") >= 3
            shares.add(f"{after / 2530 * 100:.1f}% of view")
            chrome.wait(f"document.getElementById('box-stats').textContent.endsWith('{after / 2530 * 100:.1f}% of view')")
            seen = {re.search(r"[0-9.]+% of view", t)[0] for t in chrome.js("stats") if "of view" in t}
            assert seen and seen <= shares, (seen, shares)
            asked = [u for u in chrome.js("asked") if "/count?" in u or "/histogram?" in u]
            assert {"/histogram?" in u for u in asked} == {True, False}, asked
            assert all(re.search(r"&snapshot=[0-9a-f]{32}$", u) for u in asked), asked


def test_a_large_polygon_exports_its_first_rows():
    """catches: an export link that asks for more rows than the server gives for a polygon, so that every click on it fails"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        rows, points = near_ref(random.Random(65), 70000, T0)
        with Server(build(tmp, "pts", rows, "--time-step", STEP)) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server)
            page.draw([(-110, -110), (110, -110), (110, 110), (-110, 110)])
            assert page.wait_count() == len(points) == 70000
            assert page.text("export") == "Export CSV (the first 65,536 of 70,000 points, in file order)", page.text("export")
            for with_time in (False, True):
                if with_time:
                    chrome.click("#export-time")
                href = chrome.js("document.getElementById('export').getAttribute('href')")
                status, headers, body = server.get(href)
                assert status == 200 and body.count(b"\n") == 65537 and body.startswith(b"lon,lat,time_utc\n" if with_time else b"lon,lat\n"), (status, body[:80])
            assert not chrome.problems(), chrome.problems()


def test_an_address_brings_a_shape_back_where_the_map_looks():
    """catches: a polygon or a box just across the 180° line drawn a whole world away from the middle of the map, and so out of sight"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        path, _ = make_dataset(tmp)
        with Server(path) as server, browser.Browser(1200, 800) as chrome:
            for lon, w, e, want in ((179.8, -179.9, -179.6, 180.1), (-179.8, 179.6, 179.9, -180.4), (179.8, 179.6, 179.9, 179.6)):
                for shape in (f"poly={w},-0.1,{e},-0.1,{w},0.1", f"box={w},-0.1,{e},0.1"):
                    page = Page(chrome, server, f"#pts/9/0/{lon}?{shape}")
                    chrome.reload()
                    chrome.wait("typeof box === 'object' && box && boxBounds")
                    assert page.wait_count() == 0  # no points there
                    west = chrome.js("box.getBounds().getWest()")
                    assert abs(west - want) < 1e-6 and chrome.js("map.getBounds().contains(box.getBounds())"), (shape, west, want)
                    kept = re.search(r"(?:poly|box)=([^&]*)", chrome.js("buildAddress()"))[1].split(",")
                    assert [float(v) for v in kept] == [float(v) for v in shape.split("=")[1].split(",")], (kept, shape)
            # A wide shape stays where its larger part is, whichever corner comes first.
            for shape in ("poly=-179,0,0,0,0,1", "poly=0,0,0,1,-179,0", "poly=0,1,-179,0,0,0", "box=-179,0,0,1"):
                page = Page(chrome, server, f"#pts/6/0/2?{shape}")
                chrome.reload()
                chrome.wait("typeof box === 'object' && box && boxBounds")
                assert abs(chrome.js("box.getBounds().getWest()") + 179) < 1e-6, shape
            assert not chrome.problems(), chrome.problems()

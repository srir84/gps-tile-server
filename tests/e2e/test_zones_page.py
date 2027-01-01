"""The map page shows zones (step 48): areas out of a .gpzone file in the color of their points, their names and numbers under the mouse, a
list of the busiest, and any of them as the chosen area; while the time plays, for two times, and when the data grow.
What is right comes from Python here: which zone lies at a pixel and how many points it has, from the points and the GeoJSON, and its color
from the rule."""
import importlib.util
import itertools
import json
import math
import pathlib
import random
import re
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_paint as painting  # noqa: E402
import test_poly as http  # noqa: E402
import test_zones as zoning  # noqa: E402

browser, rules, step28 = painting.browser, http.poly_rules, painting.step28
EPOCH, STEP = zoning.EPOCH, zoning.STEP
FEWER = [(0x1D, 0x4E, 0xD8), (0x38, 0xBD, 0xF8), (0xE0, 0xF2, 0xFE)]
MORE = [(0xB9, 0x1C, 0x1C), (0xF9, 0x73, 0x16), (0xFE, 0xF0, 0x8A)]
# The zones have the numbers of the time that the controls say, and lie where the map is.
SETTLED = """(() => zones && zones.numbers() && zones.seen && !repainting && !moving && !scrub.pending && !scrub.run && !state.behind && upToDate())()"""
# The world's coordinate of the map's corner: [zoom, x, y] in pixels
CORNER = "(() => { const p = map.getPixelOrigin().add(map.containerPointToLayerPoint([0, 0])); return [map.getZoom(), p.x, p.y]; })()"
# The colors at places of the map in the picture of the zones, as [red, green, blue, alpha]
COLORS = """((places) => {
    const canvas = zones._container, ink = new OffscreenCanvas(canvas.width, canvas.height).getContext("2d", {willReadFrequently: true});
    ink.drawImage(canvas, 0, 0);
    const {data} = ink.getImageData(0, 0, canvas.width, canvas.height), {min, max} = zones._bounds, scale = canvas.width / (max.x - min.x);
    return places.map(([x, y]) => {
        const p = map.containerPointToLayerPoint([x + 0.5, y + 0.5]), at = 4 * (Math.floor((p.y - min.y) * scale) * canvas.width + Math.floor((p.x - min.x) * scale));
        return p.x >= min.x && p.y >= min.y && p.x < max.x && p.y < max.y ? [...data.subarray(at, at + 4)] : null;
    });
})"""
# The same places on the screen
SCREEN = """(async (places, shot) => {
    const image = await createImageBitmap(new Blob([Uint8Array.from(atob(shot), (c) => c.charCodeAt(0))]));
    const ink = new OffscreenCanvas(image.width, image.height).getContext("2d", {willReadFrequently: true});
    ink.drawImage(image, 0, 0);
    const {data} = ink.getImageData(0, 0, image.width, image.height);
    return places.map(([x, y]) => [...data.subarray(4 * (y * image.width + x), 4 * (y * image.width + x) + 4)]);
})"""


def mix(stops, t):
    at = t * (len(stops) - 1)
    i = min(int(at), len(stops) - 2)
    return [math.floor(a + (b - a) * (at - i) + 0.5 + 1e-9) for a, b in zip(stops[i], stops[i + 1])] + [255]


def spots(places):
    """[(x, y, ...)] -> the x and y for JavaScript"""
    return json.dumps([place[:2] for place in places])


def press(chrome, x, y):
    """A click on the map, unlike Browser.click() at a place and not on an element"""
    chrome.mouse("mouseMoved", x, y)
    chrome.mouse("mousePressed", x, y, "left", 1)
    chrome.mouse("mouseReleased", x, y, "left", 0)


class Look:
    """What the page should show of a Town."""

    def __init__(self, town, seed=1):
        self.town, self.rng = town, random.Random(seed)
        self.steps = max(t for t, _ in town.inside) + 1
        self.shapes = {name: [[[(rules.world_x_edge(lon), rules.world_y(lat)) for lon, lat in ring] for ring in polygon] for polygon in shape]
                       for name, shape in town.zones.items()}
        self.km2 = {name: sum(self.flat_km2(polygon[0]) - sum(map(self.flat_km2, polygon[1:])) for polygon in shape) for name, shape in town.zones.items()}
        # The smallest first: by how much their rings enclose on the map
        twice = lambda ring: abs(sum(ax * by - bx * ay for (ax, ay), (bx, by) in zip(ring, ring[1:] + ring[:1])))
        self.order = sorted(self.shapes, key=lambda name: sum(twice(ring) for polygon in self.shapes[name] for ring in polygon))
        self.known = {}

    @staticmethod
    def flat_km2(ring):
        """Of an area so small that the earth is flat there"""
        lat = sum(y for _, y in ring) / len(ring)
        twice = sum((x0 - ring[0][0]) * (y1 - ring[0][1]) - (x1 - ring[0][0]) * (y0 - ring[0][1]) for (x0, y0), (x1, y1) in zip(ring, ring[1:] + ring[:1]))
        return abs(twice) / 2 * (math.pi / 180 * 6371.0088) ** 2 * math.cos(math.radians(lat))

    def points(self, lo=0, hi=None):
        """{name: its points in the steps lo..hi}"""
        hi = self.steps - 1 if hi is None else hi
        if (lo, hi) not in self.known:
            self.known[lo, hi] = {z["name"]: z["points"][0] for z in self.town.right(lo, hi)["counts"]}
        return self.known[lo, hi]

    def at(self, x, y):
        """The zones that this place of the world is in, the smallest first"""
        return [name for name in self.order if any(zoning.covers(rings, (x, y)) for rings in self.shapes[name])]

    def places(self, corner, size, n, clear=3.0, within=None):
        """[(x, y, the zones there)]: pixels of the screen, or only of this ring's box, that are at least so far from every border"""
        zoom, left, top = corner
        unit, out = 2 ** (24 - zoom), []
        edges = [(ax / unit - left, ay / unit - top, bx / unit - left, by / unit - top) for shape in self.shapes.values() for polygon in shape for ring in polygon
                 for (ax, ay), (bx, by) in zip(ring, ring[1:] + ring[:1])]
        # where the town is on the screen, and a little around it
        box = [min(e[0] for e in edges if e[0] < size[0] * 9) - 20, min(e[1] for e in edges) - 20, max(e[0] for e in edges if e[0] < size[0] * 9) + 20, max(e[1] for e in edges) + 20]
        if within:
            xs, ys = [rules.world_x_edge(lon) / unit - left for lon, _ in within], [rules.world_y(lat) / unit - top for _, lat in within]
            box = [min(xs), min(ys), max(xs) + 1, max(ys) + 1]
        x0, y0, x1, y1 = [int(max(min(v, most), 0)) for v, most in zip(box, (size[0], size[1]) * 2)]
        for _ in range(40 * n):
            x, y = self.rng.randrange(x0, x1), self.rng.randrange(y0, y1)
            if all(self.away(x + 0.5, y + 0.5, *e) >= clear for e in edges):
                out.append((x, y, self.at((x + 0.5 + left) * unit, (y + 0.5 + top) * unit)))
                if len(out) == n:
                    return out
        raise AssertionError(f"only {len(out)} places away from the borders")

    def through(self, corner, size, n=6):
        """Places in the hole of the small zone, where a larger one is seen"""
        places = self.places(corner, size, n, within=self.town.zones["frame"][0][1])
        assert any(names and self.order.index(names[0]) > self.order.index("frame") for _, _, names in places) and not any("frame" in names for _, _, names in places)
        return places

    @staticmethod
    def away(x, y, ax, ay, bx, by):
        dx, dy = bx - ax, by - ay
        t = max(min(((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy), 1), 0) if dx or dy else 0
        return math.hypot(ax + t * dx - x, ay + t * dy - y)

    def colors(self, lo=0, hi=None, before=None, scaled=False, least=1, stops=painting.PALETTES["heat"], brightest=1.0, per_km2=False):
        """{name: its color}, without those that have none"""
        hi = self.steps - 1 if hi is None else hi
        value = lambda name, n: n / self.km2[name] if per_km2 else n
        now, then = self.points(lo, hi), self.points(*before) if before else None
        every = sorted(v for v in (value(name, n) for name, n in self.points().items()) if v)
        span = min(max(every[-1] / every[len(every) // 10], 10), 10000)
        width = max(hi - lo, before[1] - before[0] if before else 0) + 1
        low = every[-1] * (width / self.steps if before or scaled else 1) / span
        out = {}
        for name in self.order:
            v = value(name, now[name] - (then[name] if then else 0))
            if v and abs(v) >= least:
                t = max(min(math.log(abs(v) / low) / math.log(span ** brightest), 1), 0) if brightest else 1
                out[name] = mix((FEWER if v < 0 else MORE) if then else stops, math.floor(t * 31 + 0.5 + 1e-9) / 31 if then else t)
        return out


def town_files(folder, town, *sets):
    """The town as a dataset, and its zones counted: town.gpt2 with "areas", and the sets that are named {name: features}"""
    data = http.build_raw_dataset(folder, "town", town.raw(), time_step=STEP)
    for name, features in (("areas", town.features()), *sets):
        zones, _ = zoning.zones_file(folder, name, features, "--id", "nr", "--name", "title")
        zoning.run("zones", data, zones)
    return data


def address(server, town, zoom=16, more="zones=areas"):
    return f"http://127.0.0.1:{server.port}/#town/{zoom}/{town.lat + town.size / 2:.6f}/{town.lon + town.size / 2:.6f}?{more}"


def opened(chrome, *args, **more):
    chrome.open("about:blank")
    chrome.open(address(*args, **more))
    chrome.wait(SETTLED)


def check(chrome, look, scene, n=150, near=0, **window):
    """The zones have the right colors at places all over the town."""
    chrome.wait(SETTLED)
    size, colors = chrome.js("(({x, y}) => [x, y])(map.getSize())"), look.colors(**window)
    places = look.places(chrome.js(CORNER), size, n)
    got, met = chrome.js(f"{COLORS}({spots(places)})"), set()
    for (x, y, names), color in zip(places, got):
        top = next((name for name in names if name in colors), None)  # the smallest zone with a color lies above the others
        want = colors[top] if top else [0, 0, 0, 0]
        met.add(top)
        assert max(abs(a - b) for a, b in zip(color, want)) <= near and color[3] == want[3], (scene, (x, y), names, color, want)
    assert len(met) > (8 if n >= 100 else 3) and (None in met or n < 100), (scene, met)
    return places, got


def test_every_zone_has_the_color_of_its_points():
    """catches: a zone with the color of another one, or of another time; a small zone that disappears under a large one, a hole that is filled, zones that lie beside their place on the map or under it; colors that aren't those of the legend (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        town = zoning.Town(5)
        data = town_files(pathlib.Path(tmp), town)
        with step28.Server(data) as server, browser.Browser(1200, 800) as chrome:
            look = Look(town)
            opened(chrome, server, town, more="zones=areas&heat=0&km2=0")
            assert chrome.js("[heatOn(), zones.perKm2, $('zones').value, [...$('zones').options].map((o) => o.text)]") == [False, False, "areas", ["None", f"areas ({len(town.zones)})"]]
            places, colors = check(chrome, look, "all", n=300)
            hole, color = look.through(chrome.js(CORNER), [1200, 800]), look.colors()
            got = chrome.js(f"{COLORS}({spots(hole)})")
            assert got == [list(next((color[name] for name in names if name in color), [0, 0, 0, 0])) for _, _, names in hole], (hole, got)
            # On the screen, too: nothing lies over the zones, and they over the map.
            painting.slide(chrome, "heat-opacity", 100)
            panels = "[...document.querySelectorAll('.panel, .leaflet-control')].forEach((el) => { el.style.visibility = '%s'; }); 0"
            chrome.js(panels % "hidden")
            chrome.wait("getComputedStyle(map.getPane('zones')).opacity === '1'")
            shot = json.dumps(chrome.call("Page.captureScreenshot", format="png", timeout=60)["data"])
            on_screen = chrome.js(f"{SCREEN}({spots(places)}, {shot})")
            other = [(a, b, place) for a, b, place in zip(on_screen, colors, places) if b[3] and a != b]
            assert not other and sum(b[3] > 0 for b in colors) > 100, other[:9]
            chrome.js(panels % "")
            # Other times, the scale for a short time, other colors.
            painting.at_once(chrome, 100, 250)
            check(chrome, look, "a time", lo=100, hi=250)
            chrome.js("$('time-contrast').click(); 0")
            check(chrome, look, "scaled", lo=100, hi=250, scaled=True)
            painting.slide(chrome, "palette", "viridis")
            painting.slide(chrome, "paint-top", 60)
            painting.slide(chrome, "paint-least", 6)
            assert chrome.js("[paint.top, paint.least]") == [0.6, 30]
            other = {"stops": painting.PALETTES["viridis"], "brightest": 0.6, "least": 30}
            check(chrome, look, "other colors", lo=100, hi=250, scaled=True, **other)
            # The legend has the numbers of its two ends: from the least that is shown on, and the points of the brightest.
            low, top = chrome.js("committedScale()")
            assert chrome.js("['legend-title', 'legend-min', 'legend-max'].map((id) => $(id).textContent)") == [
                "POINTS PER ZONE", f"{max(30, low):,.0f}" if max(30, low) >= 100 else f"{max(30, low):.1f}", f"{top:,.0f}" if top >= 100 else f"{top:.1f}"], (low, top)
            painting.slide(chrome, "paint-least", 0)
            painting.slide(chrome, "paint-top", 100)
            chrome.js("$('zones-km2').click(); 0")
            check(chrome, look, "per km²", near=2, lo=100, hi=250, scaled=True, stops=painting.PALETTES["viridis"], per_km2=True)
            assert chrome.js("$('legend-title').textContent") == "POINTS PER KM²" and "&km2=1" in chrome.js("location.hash")
            chrome.js("$('zones-km2').click(); 0")
            # Two times.
            chrome.js("$('time-compare').click(); 0")
            chrome.wait("state.committedCompare && " + SETTLED)
            windows = chrome.js("[state.time.fromIdx, state.time.toIdx, state.compare.fromIdx, state.compare.toIdx]")
            check(chrome, look, "a comparison", lo=windows[0], hi=windows[1], before=windows[2:])
            chrome.js("$('time-compare').click(); 0")
            # Elsewhere, and nearer or farther.
            for zoom, lat, lon in ((18, 0.6, 0.4), (14, 0.5, 0.5), (17, 0.3, 0.7)):
                painting.go(chrome, zoom, town.lat + lat * town.size, town.lon + lon * town.size)
                check(chrome, look, zoom, n=60, lo=100, hi=250, scaled=True, stops=painting.PALETTES["viridis"])
            # Under the heat map there are only their borders.
            chrome.js("$('show-heat').click(); 0")
            chrome.wait(SETTLED + " && " + painting.SETTLED)
            places = look.places(chrome.js(CORNER), [1200, 800], 60)
            assert chrome.js(f"{COLORS}({spots(places)})") == [[0, 0, 0, 0]] * 60 and "&heat=1" in chrome.js("location.hash")
            assert chrome.js("(() => { const {width, height} = zones._container; return zones._ctx.getImageData(0, 0, width, height).data.some((v) => v); })()")
            assert not [p for p in painting.problems(chrome) if "willReadFrequently" not in str(p)], painting.problems(chrome)


def said(name, now, before=None):
    """What the page says of a zone"""
    return f"{name}: {now:,} point{'' if now == 1 else 's'}" if before is None else f"{name}: {before:,} → {now:,} ({now - before:+,})"


def test_the_numbers_of_the_zones_are_at_hand():
    """catches: the name or the number of another zone under the mouse, in the list of the busiest or in the CSV file; a list in the wrong order or of another time; a question to the server for what the page already knows (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        town = zoning.Town(6)
        data = town_files(pathlib.Path(tmp), town)
        with step28.Server(data) as server, browser.Browser(1200, 800) as chrome:
            look = Look(town, 6)
            opened(chrome, server, town)

            def hovered(points, before=None, end="", n=12):
                met = set()
                for x, y, names in look.places(chrome.js(CORNER), [1200, 800], n) + look.through(chrome.js(CORNER), [1200, 800]):
                    if painting.free_place(chrome, [(x, y)]) is None:
                        continue
                    chrome.mouse("mouseMoved", x, y)
                    text = names and said(names[0], points[names[0]], before and before[names[0]]) + (end and f" · {end(names[0], points[names[0]])}/km²")
                    chrome.wait(f"mouseAt.x === {x} && mouseAt.y === {y} && $('map-tip').hidden === {json.dumps(not names)}")
                    if names:
                        assert chrome.js("$('map-tip').textContent") == text, (chrome.js("$('map-tip').textContent"), text)
                        assert text.startswith(f"{names[0]}: {chrome.js('$(`hover`).textContent')}") and chrome.js("zones.hot.name") == names[0]
                        met.add(names[0])
                    else:
                        assert chrome.js("[$('hover').textContent, zones.hot]") in (["–", None], ["–"])
                assert len(met) > 3, met

            def listed(points, before=None, least=10):
                change = {name: n - (before[name] if before else 0) for name, n in points.items()}
                first = sorted((name for name in town.zones if change[name]), key=lambda name: -abs(change[name]))[:20]  # equal ones as in the file
                rows = chrome.js("[...$('hotspots-list').children].map((row) => [row.children[0].textContent, row.children[1].textContent, row.children[2].textContent, row.title])")
                assert [row[:2] + row[3:] for row in rows] == [[str(i), name, said(name, points[name], before and before[name])] for i, name in enumerate(first, 1)], rows
                assert all(text == f"{change[name]:{'+' if before else ''}d}" for (_, _, text, _), name in zip(rows, first) if abs(change[name]) < 1000), rows
                assert len(first) >= least
            listed(look.points())
            asked = chrome.js(f"({painting.ASKED}).length")
            hovered(look.points())
            painting.slide(chrome, "palette", "ice")
            assert chrome.js(f"({painting.ASKED}).length") == asked, chrome.js(painting.ASKED)[asked:]
            painting.at_once(chrome, 40, 90)
            chrome.wait(SETTLED)
            listed(look.points(40, 90))
            hovered(look.points(40, 90))
            # The file of all zones is of the time that is shown.
            _, head, body = http.http_req(server.port, chrome.js("$('zones-csv').getAttribute('href')"))
            assert head["Content-Type"].startswith("text/csv") and body == http.http_req(
                server.port, f"/api/datasets/town/zonal?zones=areas&t0={EPOCH + 40 * STEP}&t1={EPOCH + 91 * STEP - 1}&format=csv")[2]
            assert body.decode().splitlines()[1] == f'"1","block 00",{http.fmt_utc(EPOCH + 40 * STEP)},{look.points(40, 90)["block 00"]}'
            # One point is a point.
            step = next(t for t in range(town.steps) if sorted(look.points(t, t).values())[-4:-1].count(1) > 0)
            painting.at_once(chrome, step, step)
            chrome.wait(SETTLED)
            listed(look.points(step, step), least=1)
            assert any(title.endswith(": 1 point") for title in chrome.js("[...$('hotspots-list').children].map((row) => row.title)"))
            painting.at_once(chrome, 40, 90)
            chrome.wait(SETTLED)
            # Per km²: another order and one more number.
            chrome.js("$('zones-km2').click(); 0")
            density = lambda name, n: chrome.js(f"fmtDensity({n} / zones.list.find((z) => z.name === {json.dumps(name)}).km2)")
            hovered(look.points(40, 90), end=density, n=6)
            order = sorted((name for name, n in look.points(40, 90).items() if n), key=lambda name: -look.points(40, 90)[name] / look.km2[name])
            assert chrome.js("[...$('hotspots-list').children].slice(0, 5).map((row) => row.zone.name)") == order[:5]
            chrome.js("$('zones-km2').click(); 0")
            # Two times.
            chrome.js("$('time-compare').click(); 0")
            chrome.wait("state.committedCompare && " + SETTLED)
            lo, hi, *before = chrome.js("[state.time.fromIdx, state.time.toIdx, state.compare.fromIdx, state.compare.toIdx]")
            listed(look.points(lo, hi), look.points(*before))
            hovered(look.points(lo, hi), look.points(*before))
            assert chrome.js("[$('hotspots-title').textContent, $('legend-title').textContent]") == ["BIGGEST CHANGES", "CHANGE (B − A PER ZONE)"]
            link, title = chrome.js("[$('zones-csv').getAttribute('href'), $('zones-csv').title]")
            assert f"t0={EPOCH + lo * STEP}&t1={EPOCH + (hi + 1) * STEP - 1}&" in link and title.endswith(" of Window B"), (link, title)
            chrome.js("$('time-compare').click(); 0")
            chrome.wait("!state.committedCompare && " + SETTLED)
            assert chrome.js("$('hotspots-title').textContent") == "BUSIEST ZONES"
            # With the heat map both numbers: of the pixel and of the zone.
            chrome.js("$('show-heat').click(); 0")
            chrome.wait(SETTLED + " && " + painting.SETTLED)
            x, y, names = next(p for p in look.places(chrome.js(CORNER), [1200, 800], 60) if p[2] and painting.free_place(chrome, [p[:2]]))
            chrome.mouse("mouseMoved", x, y)
            chrome.wait(f"mouseAt.x === {x} && mouseAt.y === {y} && $('map-tip').textContent.includes('\\n')")
            lo, hi = chrome.js("[state.time.fromIdx, state.time.toIdx]")
            assert re.fullmatch(r"[\d,]+ points?\n" + re.escape(said(names[0], look.points(lo, hi)[names[0]])), chrome.js("$('map-tip').textContent"))
            assert not painting.problems(chrome), painting.problems(chrome)


def test_a_zone_is_an_area_like_any_other():
    """catches: a chosen zone with the count, the timeline or the share of another one or of another time; an address that opens something else than what was seen; a copied question that the server doesn't answer or that expires (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        town = zoning.Town(7)
        data = town_files(pathlib.Path(tmp), town)
        same = http.build_raw_dataset(pathlib.Path(tmp), "again", town.raw(), time_step=STEP)
        zoning.run("zones", same, pathlib.Path(tmp) / "areas.gpzone")
        ids = {name: str(i) for i, name in enumerate(town.zones, 1)}
        with step28.Server(data, same) as server, browser.Browser(1200, 800) as chrome:
            look = Look(town, 7)
            opened(chrome, server, town)

            def click_a_zone(other_than=()):
                for x, y, names in look.places(chrome.js(CORNER), [1200, 800], 60):
                    if names and names[0] not in other_than and painting.free_place(chrome, [(x, y)]):
                        press(chrome, x, y)
                        return names[0]

            def chosen(name, lo=0, hi=None):
                points = look.points(lo, hi)
                chrome.wait(f"boxBounds && boxBounds.zone.name === {json.dumps(name)} && $('box-count').textContent === {json.dumps(f'{points[name]:,} point' + 's' * (points[name] != 1))} "
                            "&& state.boxHist && $('time-scope').textContent.startsWith('ZONE + ')")
                assert chrome.js("$('box-text').textContent") == f"{name} · zone {ids[name]}"
                each, bins = chrome.js("[state.boxHist.bin_buckets, state.boxHist.counts]")
                want = [0] * len(bins)
                for step, names in town.inside:
                    want[step // each] += name in names
                assert bins == want and sum(want) == chrome.js("state.boxHist.total"), (name, bins, want)
                assert f"zone={ids[name]}" in chrome.js("location.hash") and chrome.js("$('export').hidden")
                area = chrome.js("$('box-stats').textContent")
                assert abs(chrome.js("boxBounds.zone.km2") / look.km2[name] - 1) < 0.001 and " pts/km² · " in area, area
            name = click_a_zone()
            chosen(name)
            painting.at_once(chrome, 200, 399)
            chosen(name, 200, 399)
            # What "Copy API" gives is the zone's number of this time, and stays right when the zones are drawn anew.
            asked = chrome.js("$('box-copy').dataset.url")
            status, _, body = http.http_req(server.port, asked)
            assert status == 200 and "zv=" not in asked and json.loads(body)["counts"] == [{"id": ids[name], "name": name, "points": [look.points(200, 399)[name]]}]
            # Whoever opens the address sees the same.
            link = chrome.js("location.href")
            chrome.open("about:blank")
            chrome.open(link)
            chrome.wait(SETTLED)
            chosen(name, 200, 399)
            check(chrome, look, "by its address", n=60, lo=200, hi=399)
            # Two zones side by side, the second one out of the list, wherever the map is.
            chrome.click("#box-pin-a")
            painting.go(chrome, 19, town.lat, town.lon)
            chrome.wait(SETTLED)
            chrome.js("$('hotspots-list').children[1].click(); 0")
            other = chrome.js("$('hotspots-list').children[1].zone.name")
            chosen(other, 200, 399)
            assert chrome.js("map.getBounds().contains(boxBounds) && !$('ab-card').hidden")
            text = chrome.js("$('ab-body').textContent")
            assert all(part in text for part in (name, other, f"{look.points(200, 399)[name]:,}", f"{look.points(200, 399)[other]:,}")), text
            # Beside all zones a click puts it away; another set or none does, too.
            chrome.wait(SETTLED)
            painting.go(chrome, 15, town.lat + town.size / 2, town.lon + town.size / 2)
            chrome.wait(SETTLED)
            x, y = next((x, y) for x, y, names in look.places(chrome.js(CORNER), [1200, 800], 200) if not names and painting.free_place(chrome, [(x, y)]))
            press(chrome, x, y)
            chrome.wait("!boxBounds && $('time-scope').textContent === 'VIEW'")
            assert "zone=" not in chrome.js("location.hash")
            chosen(click_a_zone(), 200, 399)
            painting.slide(chrome, "zones", "")
            chrome.wait("!zones && heatOn() && !boxBounds && $('ab-card').hidden && " + painting.SETTLED)
            assert "zone" not in chrome.js("location.hash") and chrome.js("$('hotspots-title').textContent") == "WHERE TO LOOK"
            chrome.wait("[...$('hotspots-list').children].some((row) => / *[\\d.]+°N/.test(row.textContent))")
            # In other data with the same zones the same one is chosen, but none is pinned.
            painting.slide(chrome, "zones", "areas")
            chrome.wait(SETTLED)
            name = click_a_zone()
            chosen(name, 200, 399)
            chrome.click("#box-pin-a")
            chrome.wait("!$('ab-card').hidden && !boxBounds")
            other = click_a_zone((name,))
            chosen(other, 200, 399)
            chrome.js("document.querySelector('#switch button[data-id=\"again\"]').click(); 0")
            chrome.wait("state.current.id === 'again' && " + SETTLED)
            chosen(other)
            assert chrome.js("[zones.name, state.areaA, $('ab-card').hidden]") == ["areas", None, True]
            assert not painting.problems(chrome), painting.problems(chrome)


def test_zones_play():
    """catches: a frame of the timeline with the zones' numbers of another one; a list that isn't of the same time, or whose rows can't be clicked while it plays; heat tiles that are fetched for nothing (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        town = zoning.Town(8)
        data = town_files(pathlib.Path(tmp), town)
        with step28.Server(data) as server, browser.Browser(1000, 700) as chrome:
            look = Look(town, 8)
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.frames = [];
                window.addEventListener("gpstiles:frame", () => frames.push([state.committedWin && state.committedWin.fromIdx, state.committedWin && state.committedWin.toIdx,
                    zones && zones.numbers() && [...zones.numbers()[0]], $("hotspots-list").firstChild.title]));""")
            opened(chrome, server, town)
            painting.at_once(chrome, 0, 29)
            chrome.wait(SETTLED + " && state.committedWin")
            chrome.js("window.rows = [...$('hotspots-list').children]; window.frames = []; performance.clearResourceTimings(); $('time-play').click(); 0")
            chrome.wait("frames.length >= 15")
            chrome.js("$('time-play').click(); 0")
            chrome.wait(SETTLED)
            frames = chrome.js("frames")
            for lo, hi, numbers, first in frames:
                points = look.points(lo, hi)
                assert hi - lo == 29 and numbers == list(points.values()), (lo, hi)
                most = max(points.values())
                assert first in [said(name, n) for name, n in points.items() if n == most], (lo, hi, first, most)
            assert len({lo for lo, *_ in frames}) >= 14
            asked = chrome.js(painting.ASKED)
            assert not [path for path in asked if path.startswith("/tiles/")] and len([path for path in asked if "/zonal?" in path]) <= len(frames) + 2, asked
            same = chrome.js("[...$('hotspots-list').children].map((row, i) => row === rows[i])")
            assert len(same) >= 10 and all(same[:10]), same
            check(chrome, look, "after it", n=60, lo=chrome.js("state.time.fromIdx"), hi=chrome.js("state.time.toIdx"))
            assert not painting.problems(chrome), painting.problems(chrome)


def test_zones_of_data_that_grow():
    """catches: numbers of zones of the data as they were, beside others of the new ones; zones, or the chosen one, that are gone after a file was added; a page that asks for ever (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town, store = zoning.Town(9, 3000, 600), tmp / "store"
        store.mkdir()
        man, bounds = store / "town.gpsm", [0, 200, 400, 600]
        parts = [http.build_raw_dataset(tmp, f"part{i}", town.raw(a, b), grid=f"{EPOCH}:{STEP}") for i, (a, b) in enumerate(zip(bounds, bounds[1:]))]
        zones, _ = zoning.zones_file(tmp, "areas", town.features(), "--id", "nr", "--name", "title")
        zoning.run("manifest", "add", man, *parts[:2])
        zoning.run("zones", man, zones)
        with step28.Server(man) as server, browser.Browser(1000, 700) as chrome:
            look = Look(town, 9)
            name = "ring"
            opened(chrome, server, town, more=f"zones=areas&zone={list(town.zones).index(name) + 1}")
            points = {part: look.points(0, end) for part, end in ((2, 399), (3, look.steps - 1))}
            title = f"$('hotspots-list').firstChild.title"
            first = lambda part: max(points[part], key=points[part].get)
            assert chrome.js("[...zones.numbers()[0]]") == list(points[2].values()) and chrome.js(title) == said(first(2), points[2][first(2)])
            chrome.wait(f"$('box-count').textContent === '{points[2][name]:,} points'")
            chrome.click("#box-pin-a")
            chrome.js("$('hotspots-list').firstChild.click(); 0")
            both = lambda n: (f"$('ab-body').textContent.startsWith({json.dumps(f'A: {name} · {n[name]:,} pts')}) && "
                              f"$('ab-body').textContent.includes({json.dumps(f'B: {first(2)} · {n[first(2)]:,} pts')})")
            chrome.wait(both(points[2]))
            zoning.run("manifest", "add", man, parts[2])
            # The next question tells the page.
            painting.at_once(chrome, 0, 100)
            chrome.wait(f"zones && zones.wanted().zone && $('points').textContent === '{len(town.points):,}' && " + SETTLED)
            chrome.wait(both(look.points(0, 100)))
            chrome.js("$('time-reset').click(); 0")
            chrome.wait("!state.committedWin && " + SETTLED)
            chrome.wait(f"$('box-count').textContent === '{points[3][first(2)]:,} points' && {both(points[3])}")
            assert chrome.js("[...zones.numbers()[0]]") == list(points[3].values()) and chrome.js(title) == said(first(3), points[3][first(3)])
            chrome.js("performance.clearResourceTimings(); 0")
            time.sleep(1.5)
            assert len([path for path in chrome.js(painting.ASKED) if path.startswith("/api/")]) < 3, chrome.js(painting.ASKED)
            assert not [p for p in painting.problems(chrome) if "409" not in str(p)], painting.problems(chrome)


def test_zones_that_cannot_be_had():
    """catches: zones with the numbers of the time before that look like those of the time asked for; a page without any map because its zones can't be loaded, or one that is silent about it (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town = zoning.Town(10)
        data = town_files(tmp, town, ("more", [*town.features(), zoning.feature([], nr="void", title="nowhere")]))
        plain = http.build_raw_dataset(tmp, "plain", town.raw(), time_step=STEP)

        def page(chrome, more="zones=areas", fault="null"):
            chrome.open("about:blank")
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=f"window.fault = {fault};")
            chrome.open(address(server, town, more=more))

        def of_one_time(chrome):
            look = Look(town, 10)
            page(chrome)
            chrome.wait(SETTLED)
            places, colors = check(chrome, look, "before", n=60)
            again = f"{COLORS}({spots(places)})"
            name, x, y = next((names[0], x, y) for x, y, names in places if names and painting.free_place(chrome, [(x, y)]))
            link = chrome.js("$('zones-csv').getAttribute('href')")
            # Slow: after a second the picture of the time before is pale, and the number under the mouse is of the time that the controls say.
            chrome.js("fault = async (path) => { if (path.includes('/zonal?') && !path.includes('zone=') && path.includes('t0=')) await new Promise((done) => { window.go = done; }); }; 0")
            painting.at_once(chrome, 50, 80)
            chrome.wait("state.behind")
            assert chrome.js(again) == colors and chrome.js("getComputedStyle(map.getPane('zones')).filter") == "grayscale(1) opacity(0.5)"
            chrome.js("$('zones-km2').click(); $('zones-km2').click(); 0")  # which writes the list once more
            chrome.wait("!repainting")
            assert "t0=" not in link and chrome.js("$('zones-csv').getAttribute('href')") == link  # what can be saved is what the map shows
            chrome.mouse("mouseMoved", x, y)
            chrome.wait(f"$('map-tip').textContent === {json.dumps(said(name, look.points(50, 80)[name]))} && !$('map-tip').hidden")
            chrome.js("window.fault = null; go(); 0")
            chrome.wait(SETTLED)
            assert chrome.js("getComputedStyle(map.getPane('zones')).filter") == "none"
            assert f"t0={EPOCH + 50 * STEP}&t1=" in chrome.js("$('zones-csv').getAttribute('href')")
            check(chrome, look, "after it", n=60, lo=50, hi=80)
            # Refused: it stays pale, says so, and goes on when the map moves.
            chrome.js("fault = (path) => path.includes('/zonal?') ? new Response('', {status: 503}) : null; 0")
            painting.at_once(chrome, 300, 420)
            chrome.wait("$('error').textContent.includes('503') && state.behind")
            assert chrome.js("state.committedWin.fromIdx") == 50 and chrome.js("getComputedStyle(map.getPane('zones')).filter") != "none"
            chrome.js("window.fault = null; map.panBy([30, 20], {animate: false}); 0")
            chrome.wait(SETTLED)
            check(chrome, look, "again", n=60, lo=300, hi=420)
            assert chrome.js("$('error').style.display") == "none"

        def without_zones(chrome):
            whole = "!zones && heatOn() && " + painting.SETTLED
            # The address names zones that aren't there; or the list of them can't be had: the heat map, and nothing to choose.
            page(chrome, "zones=others&zone=3")
            chrome.wait(whole)
            assert chrome.js("[$('zones-row').hidden, $('zones').value, $('error').style.display]") == [False, "", "none"]
            # The address names a zone that has no area, or none that there is: the zones are shown, and none of them is chosen.
            for zone in ("void", "none"):
                page(chrome, f"zones=more&zone={zone}")
                chrome.wait(SETTLED)
                assert chrome.js("[zones.name, boxBounds, $('error').style.display, location.hash.includes('zone=')]") == ["more", None, "none", False]
            page(chrome, fault="(path) => path.endsWith('/zonal') ? new Response('', {status: 500}) : null")
            chrome.wait(whole + " && $('zones-row').hidden")
            # The list is there, but not their shapes, or not their numbers.
            for part in ("format=gpzone", "&snapshot="):
                page(chrome, fault=f"(path) => path.includes('/zonal?') && path.includes('{part}') && !path.includes('t0=') ? new Response('', {{status: 500}}) : null")
                chrome.wait(whole + " && $('error').textContent === \"Can't load the zones: HTTP 500\"")
                assert chrome.js("[$('zones').value, document.body.classList.contains('zones-on')]") == ["", False]
            # The server never answers: after a while the page says so.
            chrome.js("""patience = 300; window.fault = (path, {signal}) => path.includes('format=gpzone') ? new Promise((_, no) => signal && signal.addEventListener('abort', () => no(signal.reason)))
                      : null; 0""")
            painting.slide(chrome, "zones", "areas")
            chrome.wait("$('error').textContent === \"Can't load the zones: no answer for too long\" && $('zones').value === ''")
            chrome.js("patience = 60000; window.fault = null; 0")
            painting.slide(chrome, "zones", "areas")
            chrome.wait(SETTLED)
            check(chrome, Look(town, 11), "chosen again", n=60)
            # Two choices, and the answer to the first one comes last: it changes nothing.
            painting.slide(chrome, "zones", "")
            chrome.wait(whole)
            chrome.js("window.go = null; fault = async (path) => { if (path.includes('zones=areas') && path.includes('format=gpzone')) await new Promise((done) => { window.go = done; }); }; 0")
            painting.slide(chrome, "zones", "areas")
            chrome.wait("!!window.go")
            painting.slide(chrome, "zones", "more")
            chrome.wait("zones && zones.name === 'more' && " + SETTLED)
            chrome.js("window.fault = null; performance.clearResourceTimings(); go(); 0")
            chrome.wait("performance.getEntriesByType('resource').some(({name}) => name.includes('zones=areas') && name.includes('format=gpzone'))")
            chrome.js("new Promise((done) => setTimeout(done, 300))")
            assert chrome.js("[zones && zones.name, $('zones').value]") == ["more", "more"]
            # Another dataset has none: its heat map is there, and no words about zones.
            chrome.js("document.querySelector('#switch button[data-id=\"plain\"]').click(); 0")
            chrome.wait("state.current.id === 'plain' && " + whole)
            assert chrome.js("[$('zones-row').hidden, $('hotspots-title').textContent, $('legend-title').textContent, location.hash.includes('zone')]") == [
                True, "WHERE TO LOOK", "POINTS PER PIXEL", False]
        with step28.Server(data, plain) as server:
            def part(job):
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=painting.SLOW)
                    job(chrome)
                    assert not painting.problems(chrome), painting.problems(chrome)
            painting.side_by_side(part, of_one_time, without_zones)


def test_the_area_of_a_zone():
    """catches: points per km² with the area of a hole added, or that of an island in it taken away; an area that depends on where a ring begins, which way it goes or which one comes first; what is covered twice counted twice, or what a border that crosses itself encloses not at all (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    spec = importlib.util.spec_from_file_location("gpstiles_zones", zoning.TOOL)
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    rng, unit = random.Random(48), 2 * math.pi / 2 ** 32
    height = lambda y: math.tanh(math.pi - y * unit)  # the sine of the latitude
    km2 = lambda x0, y0, x1, y1: 6371.0088 ** 2 * (x1 - x0) * unit * (height(y0) - height(y1))  # between two meridians and two parallels, exactly

    def ring(x0, y0, x1, y1):
        """A box with some corners more on its edges, in either direction, from any of them on"""
        way = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
        out = []
        for (ax, ay), (bx, by) in zip(way, way[1:] + way[:1]):
            out += [(ax, ay)] + [(ax + (bx - ax) * t // 9, ay + (by - ay) * t // 9) for t in sorted(rng.sample(range(1, 9), rng.randrange(3)))]
        at = rng.randrange(len(out))
        return (out[at:] + out[:at])[::rng.choice((1, -1))]
    # Each box with 1 if its area belongs to the zone and -1 if not.
    plans = {"an island in a hole": [(1, 0, 0, 90, 90), (-1, 10, 10, 60, 80), (1, 20, 20, 50, 40), (-1, 70, 10, 80, 20)],
             "two pieces": [(1, 0, 0, 40, 90), (1, 50, 5, 90, 85), (-1, 60, 10, 80, 80), (-1, 10, 10, 30, 70)],
             "a hole at the edge": [(1, 0, 0, 90, 90), (-1, 0, 30, 40, 60), (1, 10, 40, 20, 50)]}
    zones, right = [], []
    for name, plan in plans.items():
        for turn, order in enumerate(itertools.permutations(plan)):
            size = rng.choice((900, 40_000, 9_000_000))
            left, top = rng.randrange(2 ** 32 - 90 * size), rng.randrange(2 ** 28, 2 ** 32 - 2 ** 28 - 90 * size)
            placed = [(sign, *(left + x0 * size, top + y0 * size, left + x1 * size, top + y1 * size)) for sign, x0, y0, x1, y1 in order]
            zones.append((f"{name} {turn}", "", [[ring(*box) for _, *box in placed]]))
            right.append(sum(sign * km2(*box) for sign, *box in placed))
    # Boxes on top of each other: in one polygon the odd ones count, of several polygons each place once. Between two of the boxes' sides all is the same.
    for turn in range(60):
        size = rng.choice((900, 40_000, 9_000_000))
        left, top = rng.randrange(2 ** 32 - 90 * size), rng.randrange(2 ** 28, 2 ** 32 - 2 ** 28 - 90 * size)
        some = lambda start: [start + a * size for a in sorted(rng.sample(range(91), 2))]
        shape = [[(x0, y0, x1, y1) for (x0, x1), (y0, y1) in ((some(left), some(top)) for _ in range(rng.randrange(1, 5)))] for _ in range(rng.randrange(1, 4))]
        xs, ys = (sorted({box[i] for polygon in shape for box in polygon for i in (a, a + 2)}) for a in (0, 1))
        inside = lambda x, y: any(sum(x0 <= x < x1 and y0 <= y < y1 for x0, y0, x1, y1 in polygon) % 2 for polygon in shape)
        zones.append((f"heap {turn}", "", [[ring(*box) for box in polygon] for polygon in shape]))
        right.append(sum(km2(x0, y0, x1, y1) for x0, x1 in zip(xs, xs[1:]) for y0, y1 in zip(ys, ys[1:]) if inside(x0, y0)))
    # Slanted edges: a border that crosses itself in the middle, and a triangle, each as wide as the row is far from its corner. In thin rows, that is exact enough.
    for turn in range(10):
        size, left, top = rng.choice((2_000, 5_000_000, 700_000_000)), rng.randrange(2 ** 30), rng.randrange(2 ** 28, 2 ** 30)
        wide, high, rows = size, rng.randrange(size // 3, 2 * size), 20_000
        corner = lambda x, y: (left + x * wide, top + y * high)
        zones.append((f"bow tie {turn}", "", [[[corner(0, 0), corner(2, 2), corner(2, 0), corner(0, 2)]]]))
        right.append(sum(km2(0, top + 2 * high * i / rows, 2 * wide * (1 - abs(1 - (2 * i + 1) / rows)), top + 2 * high * (i + 1) / rows) for i in range(rows)))
        zones.append((f"triangle {turn}", "", [[[corner(1, 0), corner(2, 2), corner(0, 2)]], [[corner(1, 1), corner(2, 2), corner(0, 2)]]]))
        right.append(sum(km2(0, top + 2 * high * i / rows, 2 * wide * (2 * i + 1) / (2 * rows), top + 2 * high * (i + 1) / rows) for i in range(rows)))
    # More corners than the rows that are looked at: under a slanted edge lies its width times the mean sine of the latitude along it.
    for size in (3_000_000, 900_000_000):
        turns = [(2 * math.pi * i / 20_000, size * rng.uniform(0.97, 1)) for i in range(20_000)]
        star = [(2 ** 31 + round(r * math.cos(a)), 2 ** 31 - 2 ** 29 + round(r * math.sin(a))) for a, r in turns]
        zones.append((f"star {size}", "", [[star]]))
        up = [math.pi - y * unit for _, y in star]
        under = lambda a, b: math.tanh(a) if a == b else math.log1p(2 * math.sinh((a + b) / 2) * math.sinh((b - a) / 2) / math.cosh(a)) / (b - a)
        right.append(6371.0088 ** 2 * unit * abs(sum((x1 - x0) * under(a, b) for (x0, _), (x1, _), a, b in zip(star, star[1:] + star[:1], up, up[1:] + up[:1]))))
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        data = http.build_raw_dataset(tmp, "town", [(rng.uniform(-179, 179), rng.uniform(-80, 80)) for _ in range(500)], timed=False)
        (tmp / "areas.gpzone").write_bytes(tool.encode(zones))
        zoning.run("zones", data, tmp / "areas.gpzone")
        with step28.Server(data) as server, browser.Browser(1000, 700) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#town/2/20.0/0.0?zones=areas")
            chrome.wait(SETTLED)
            got = chrome.js("zones.list.map((zone) => zone.km2)")
            near = {"bow": 2e-5, "triangle": 2e-5, "star": 2e-4}  # the others are exact
            wrong = [(zone[0], a, b) for zone, a, b in zip(zones, got, right) if abs(a - b) > near.get(zone[0].partition(" ")[0], 1e-9) * b]
            assert len(got) == len(right) == 54 + 60 + 20 + 2 and right.count(0) < 9 and not wrong, (len(wrong), wrong[:9])
            assert not painting.problems(chrome), painting.problems(chrome)


def test_zones_that_change_while_they_are_opened():
    """catches: a set of zones that was made anew while the page showed none, and can't be opened until one reloads it; a map with neither zones nor heat after another dataset was chosen while zones were loading, or when their list never comes; a page that asks for ever, or that a switch stops meanwhile (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town = zoning.Town(13)
        data = town_files(tmp, town)
        plain = http.build_raw_dataset(tmp, "plain", town.raw(), time_step=STEP)
        heat = "!zones && heatOn() && " + painting.SETTLED
        lists = "(path) => path.endsWith('/zonal') ? "
        with step28.Server(data, plain) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=painting.SLOW)
            show = lambda name: chrome.js(f"document.querySelector('#switch button[data-id=\"{name}\"]').click(); 0")
            chrome.open(address(server, town, more=""))
            chrome.wait(heat + " && !$('zones-row').hidden")
            # Made anew: the page's list has the zones' version of before.
            less = town.features()[4:20]
            zones, _ = zoning.zones_file(tmp, "areas", less, "--id", "nr", "--name", "title")
            zoning.run("zones", data, zones)
            painting.slide(chrome, "zones", "areas")
            chrome.wait(SETTLED)
            points = Look(town).points()
            assert chrome.js("[zones.list.map((zone) => zone.name), [...zones.numbers()[0]], $('error').style.display]") == [
                [f["properties"]["title"] for f in less], [points[f["properties"]["title"]] for f in less], "none"]
            # An address without zones puts them away.
            chrome.js("location.hash = location.hash.split('?')[0]; 0")
            chrome.wait(heat + " && !$('zones-row').hidden")
            assert chrome.js("[document.body.classList.contains('zones-on'), $('zones').value, $('hotspots-title').textContent]") == [False, "", "WHERE TO LOOK"]
            painting.slide(chrome, "zones", "areas")
            chrome.wait(SETTLED)
            # There and back while the lists are on their way; and meanwhile the switch for numbers per km².
            chrome.js(f"window.lists = []; fault = {lists}new Promise((done) => lists.push(done)) : null; 0")
            show("plain")
            chrome.wait("lists.length === 1")
            show("town")
            chrome.wait("lists.length === 2 && state.current.id === 'town'")
            chrome.js("$('zones-km2').click(); fault = null; lists.forEach((done) => done()); 0")
            chrome.wait(SETTLED)
            assert chrome.js("[zones.name, zones.perKm2, $('zones-km2').checked, heatOn()]") == ["areas", True, True, False]
            # The list never comes: the heat map does.
            chrome.js("""patience = 300; fault = (path, options) => path.endsWith('/zonal') ? new Promise((_, no) => options && options.signal.addEventListener('abort', () => no(options.signal.reason)))
                      : null; 0""")
            show("plain")
            chrome.wait("state.current.id === 'plain' && " + heat)
            assert chrome.js("[$('zones-row').hidden, document.body.classList.contains('zones-on'), $('error').style.display]") == [True, False, "none"]
            chrome.js("patience = 60000; fault = null; 0")
            # Two servers behind one address that never agree about the zones' version: the page says so and stops asking.
            show("town")
            chrome.wait(heat + " && !$('zones-row').hidden")
            chrome.js("performance.clearResourceTimings(); fault = (path) => path.includes('format=gpzone') ? new Response('', {status: 409}) : null; 0")
            painting.slide(chrome, "zones", "areas")
            chrome.wait("$('error').textContent === `Can't load the zones: ${TWO_VERSIONS}` && $('zones').value === '' && " + heat)
            asked = [path for path in chrome.js(painting.ASKED) if path.startswith("/api/")]
            time.sleep(0.5)
            assert len(asked) < 12 and len([path for path in chrome.js(painting.ASKED) if path.startswith("/api/")]) <= len(asked) + 1, asked
            assert not [p for p in painting.problems(chrome) if "409" not in str(p)], painting.problems(chrome)


def test_zones_all_around_the_world_and_very_near():
    """catches: zones that are missing in the second copy of the world, or that a mouse or a click there doesn't find; a zone over the 180° line in one half only; borders that shake or vanish at the nearest zoom; no zones where the map is dragged to (step 48)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    rng = random.Random(12)
    boxes = {"west": [(-125.0, 10.0, -60.0, 55.0)], "south": [(-80.0, -60.0, 40.0, -5.0)], "east": [(60.0, 5.0, 140.0, 60.0)], "line": [(165.0, -50.0, 180.0, 30.0), (-180.0, -50.0, -150.0, 30.0)],
             "small": [(100.0, 20.0, 100.02, 20.02)]}
    points = [(rng.uniform(-179.9, 179.9), rng.uniform(-70, 75)) for _ in range(6000)] + [(100.01, 20.01)] * 9
    inside = lambda name, lon, lat: any(w <= lon <= e and s <= lat <= n for w, s, e, n in boxes[name])
    count = {name: sum(inside(name, *p) for p in points) for name in boxes}
    features = [zoning.feature([[[(w, s), (e, s), (e, n), (w, n)]] for w, s, e, n in parts], nr=i, title=name) for i, (name, parts) in enumerate(boxes.items(), 1)]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        data = http.build_raw_dataset(tmp, "town", points, timed=False)
        zones, _ = zoning.zones_file(tmp, "areas", features, "--id", "nr", "--name", "title")
        zoning.run("zones", data, zones)
        with step28.Server(data) as server, browser.Browser(1400, 900) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.far = 0;
                for (const way of ["moveTo", "lineTo"]) {
                    const real = Path2D.prototype[way];
                    Path2D.prototype[way] = function (x, y) { far = Math.max(far, Math.abs(x), Math.abs(y)); return real.call(this, x, y); };
                }""")
            chrome.open(f"http://127.0.0.1:{server.port}/#town/1/20.0/0.0?zones=areas")
            chrome.wait(SETTLED)
            most, few = max(count.values()), sorted(count.values())[0]
            span = min(max(most / few, 10), 10000)
            color = {name: mix(painting.PALETTES["heat"], max(math.log(n * span / most) / math.log(span), 0)) for name, n in count.items()}

            def right(n, clear):
                """Places all over the map, in each copy of the world"""
                zoom, left, top = chrome.js(CORNER)
                width, height = chrome.js("(({x, y}) => [x, y])(map.getSize())")
                across, places = 256 * 2 ** zoom, []
                degree = across / 360
                while len(places) < n:
                    x, y = rng.randrange(width), rng.randrange(height)
                    world, turn = (x + 0.5 + left) % across, (x + 0.5 + left) // across
                    lon = world / degree - 180
                    lat = math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (y + 0.5 + top) / across))))
                    if not -85 < lat < 85:
                        continue
                    y_of = lambda deg: (1 - math.asinh(math.tan(math.radians(deg))) / math.pi) / 2 * across
                    if all(min(abs(world - (edge + 180) * degree) for edge in box[::2]) >= clear and min(abs(y + 0.5 + top - y_of(edge)) for edge in box[1::2]) >= clear
                           for box in sum(boxes.values(), [])):
                        places.append((x, y, next((name for name in ("small", "east", "line", "west", "south") if inside(name, lon, lat)), None), turn))
                got = chrome.js(f"{COLORS}({spots(places)})")
                assert all(a == (color[name] if name else [0, 0, 0, 0]) for a, (_, _, name, _) in zip(got, places)), [(a, p, color.get(p[2])) for a, p in zip(got, places) if a != (color[p[2]] if p[2] else [0, 0, 0, 0])][:9]
                return places
            places = right(400, 3)
            assert len({(name, turn) for _, _, name, turn in places if name}) >= 9, places  # three copies
            # In another copy the mouse finds them, and a click marks the zone there.
            for want in (0, 1):
                x, y, name, turn = next(p for p in places if p[2] == "west" and p[3] == want and painting.free_place(chrome, [p[:2]]))
                chrome.mouse("mouseMoved", x, y)
                chrome.wait(f"$('map-tip').textContent === {json.dumps(said(name, count[name]))}")
                press(chrome, x, y)
                chrome.wait("boxBounds && boxBounds.zone.name === 'west' && $('box-count').textContent.startsWith('%s ')" % f"{count['west']:,}")
                assert chrome.js("map.containerPointToLatLng([%d, %d]).lng > boxBounds.getWest() && map.containerPointToLatLng([%d, %d]).lng < boxBounds.getEast()" % (x, y, x, y)), want
            # The two halves of a zone over the 180° line are one, on either side of it.
            painting.go(chrome, 3, -10.0, 180.0)
            chrome.wait(SETTLED)
            places = right(300, 3)
            for turn in (0, 1):
                x, y, _, _ = next(p for p in places if p[2:] == ("line", turn) and painting.free_place(chrome, [p[:2]]))
                press(chrome, x, y)
                chrome.wait("boxBounds && boxBounds.zone.name === 'line'")
                west, east = chrome.js("[boxBounds.getWest(), boxBounds.getEast()]")
                assert abs(west - 165) < 1e-6 and abs(east - 210) < 1e-6, (turn, west, east)
                chrome.js("clearBox(true); 0")
            # At the nearest zoom a zone is many times wider than what a canvas can say to a tenth of a pixel.
            for zoom, lat, lon in ((24, 20.0, 60.0), (22, 5.0, 100.0), (24, 20.01, 100.02), (13, 20.01, 100.01)):
                painting.go(chrome, zoom, lat, lon)
                chrome.wait(SETTLED)
                assert len({name for _, _, name, _ in right(120, 2)}) > 1, zoom
            assert 1000 < chrome.js("far") < 2 ** 21  # its numbers have 24 bits
            # Dragged far: the zones are there before the mouse is let go.
            painting.go(chrome, 4, 25.0, 60.0)
            chrome.wait(SETTLED)
            x, y = painting.free_place(chrome, [(x, y) for x in range(1000, 500, -20) for y in range(200, 700, 50)])
            chrome.mouse("mouseMoved", x, y)
            chrome.mouse("mousePressed", x, y, "left", 1)
            for step in range(1, 31):
                chrome.mouse("mouseMoved", x - 20 * step, y - 4 * step, "left", 1)
            chrome.wait("moving && map.getPixelBounds().min.x")
            assert {name for _, _, name, _ in right(150, 3)} >= {"east", None}
            chrome.mouse("mouseReleased", x - 600, y - 120, "left", 0)
            chrome.wait(SETTLED)
            right(150, 3)
            assert not painting.problems(chrome), painting.problems(chrome)

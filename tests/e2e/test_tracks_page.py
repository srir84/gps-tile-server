"""The map page for points with tracks (step 51): its list of who was here, and the tracks of those whom one follows. What is right is worked out here from the rows: who has how
many points in the view, and which points of a ship a line connects, in which order."""
import collections
import csv
import io
import json
import math
import pathlib
import random
import re
import sys
import tempfile
import time
from urllib.parse import quote

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_paint as painting  # noqa: E402  (its place on the map, and ways to move the page)
import test_poly as http  # noqa: E402
from test_zones import feature, run, zones_file  # noqa: E402

import test_zones_page  # noqa: E402  (when a page with zones is ready)

browser, rules = painting.browser, http.poly_rules
ZOOM, REF, START, STEP = painting.ZOOM, painting.REF, 1_700_000_000, 60
NAMES = ["367000001", "Fähre", "a, b", 'say "hi"', "any", "x:y", "<b>bold</b>", "50% off; now", "Z"]
CARGO = ["", "", "coal", 'oil, "heavy"', "a;b"]
COLORS = ["#22d3ee", "#ffffff", "#22c55e", "#3b82f6"]
OPTIONS = ("--category", "ship=ship:500", "--value", "speed=speed:1:0..102.2", "--category", "cargo=cargo")
MOST_NAMES, MOST_ROWS, HOUR = 100, 50_000, 3600  # what the page shows of a list and of a track; and after so much silence a line is dashed
WHO = "state.current && !document.querySelector('#who .old') && document.querySelectorAll('#who .hs-item').length > 0"
# The tracks that are asked for are here, too: that of the time that is shown if that of all times is thinned out.
HERE = """[...followed.values()].every((one) => one.all && (one.all.places.length === one.all.points || !timeFilter() || playing || (one.here && one.here.t0 === timeFilter().t0 && one.here.t1 === timeFilter().t1)))"""
DRAWN = """[...followed].map(([item, one]) => { const where = (p) => [p.lng, p.lat, p.t];
    return {name: nameOf(item), color: one.color, line: one.line.getLatLngs().map((part) => part.map(where)), silent: one.silent.getLatLngs().map((part) => part.map(where)),
        style: [one.line.options.color, one.silent.options.color, one.silent.options.dashArray, one.dot.options.fillColor], dot: map.hasLayer(one.dot) ? where(one.dot.getLatLng()) : null,
        label: map.hasLayer(one.dot) ? one.dot.getTooltip().getElement().textContent : null, asked: [one.track.t0, one.track.t1, one.track.every, one.track.points]}; })"""
ON_THE_MAP = "[Object.values(map._layers).filter((layer) => layer instanceof L.Path && layer.options.pane === 'tracks').length, document.querySelectorAll('.track-name').length]"
HOLD = """window.real = fetch; window.late = []; window.how = 'late'; window.tries = 0; window.fetch = async (path, options) => { // the answers with tracks, until late[k]() is called
    if (!String(path).includes('order=track') || !how) return real(path, options);
    tries++;
    if (how === 'refused') return new Response('422 that is too much work for one question: ask for fewer names\\n', {status: 422});
    const answer = await real(path, options), text = await answer.text(), {status, headers} = answer;
    if (how === 'late') await new Promise((done) => late.push(done));
    return new Response(how === 'cut' ? text.slice(0, text.length >> 1) : text, {status, headers}); }; 0"""
# The list of names comes when one of two tracks is there, and the answer about that one, who isn't in the list, when the other track is there, too.
IN_TURNS = """const really = fetch, until = async (true_) => { while (!true_()) await new Promise((done) => setTimeout(done, 5)); }, loaded = () => [...followed.values()].filter((one) => one.all).length;
    window.asked = 0; window.fetch = async (path, options) => {
    if (String(path).includes('by=ship')) { const alone = path.includes('where='); asked += alone; await until(() => loaded() >= (alone ? 2 : 1)); if (alone) await new Promise((done) => setTimeout(done, 200)); } // the page has noticed both by then
    if (String(path).includes('order=track') && loaded() === 1) await until(() => asked);
    return really(path, options); };"""
Ship = collections.namedtuple("Ship", "x y time name speed cargo")


class Voyages:
    """Ships that wander about near one place on the map, each with some hours without a point, and points of nobody."""

    def __init__(self, seed, names=NAMES, count=150, often=(60, 120, 300, 300, 299, HOUR, HOUR + 1, 9000), place=REF, more=7):
        rng, self.rows = random.Random(seed), []
        for i, name in enumerate([*names, ""]):
            px, py, t = place[0] + rng.randrange(-150, 150), place[1] + rng.randrange(-120, 120), START + rng.randrange(3000)
            for _ in range(count + more * i):
                px, py = px + rng.uniform(-9, 9), py + rng.uniform(-9, 9)
                lon, lat = painting.step28.tile_center_lonlat(ZOOM, px / 256, py / 256)
                self.rows.append((f"{(lon + 180) % 360 - 180:.6f}", f"{lat:.6f}", t, name, f"{rng.uniform(0, 30):.1f}" if rng.random() < 0.9 else "", rng.choice(CARGO)))
                if rng.random() < 0.03:
                    self.rows.append((*self.rows[-1][:4], "99.9", self.rows[-1][5]))  # twice in one second at one place
                t += rng.choices(often, [20] * (len(often) - 3) + [1] * 3)[0]
        self.know(self.rows)

    def know(self, rows):
        self.rows = rows
        self.first, self.last = min(r[2] for r in self.rows), max(r[2] for r in self.rows)
        self.ships = [Ship(rules.world_x_point(float(lon)), rules.world_y(float(lat)), t, name or None, speed, cargo) for lon, lat, t, name, speed, cargo in self.rows]
        return self

    def build(self, path, step=STEP, tracks=True):
        with open(path.with_suffix(".csv"), "w", encoding="utf-8", newline="") as f:
            csv.writer(f, lineterminator="\n").writerows([("lon", "lat", "time", "ship", "speed", "cargo"), *self.rows])
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *OPTIONS, "-o", path.with_suffix(".pts"), path.with_suffix(".csv"))
        run("build", "--time-step", step, *(("--tracks", "ship") if tracks else ("--seconds",)), "-o", path, path.with_suffix(".pts"))
        return path

    def track(self, name, t0, t1, every):
        """Of the ship's points in this time the first one in each span of so many seconds; and how many there are"""
        mine = sorted((s for s in self.ships if s.name == name and t0 <= s.time <= t1), key=lambda s: (s.time, rules.morton_code(s.x, s.y), float(s.speed or -1)))
        return [s for i, s in enumerate(mine) if i == 0 or (s.time - t0) // every != (mine[i - 1].time - t0) // every], len(mine)


def item_of(name):
    """A name as it stands in the page's address and in where="""
    return "%61ny" if name == "any" else re.sub("[%,;]", lambda m: quote(m[0]), name)


def links(names):
    return "track=" + ",".join(quote(item_of(name)) for name in names)


class Page:
    def __init__(self, chrome, server, voyages, name="ships"):
        self.chrome, self.v, self.name, self.url, self.server = chrome, voyages, name, f"http://127.0.0.1:{server.port}/", server
        self.lon, self.lat = painting.step28.tile_center_lonlat(ZOOM, REF[0] / 256, REF[1] / 256)
        self.settled, self.meets = painting.SETTLED, lambda s: True  # which points the page is about

    def open(self, query="", zoom=ZOOM, lat=None, lon=None):
        self.chrome.open("about:blank")
        self.chrome.open(f"{self.url}#{self.name}/{zoom}/{self.lat if lat is None else lat:.6f}/{self.lon if lon is None else lon:.6f}{query and '?'}{query}")
        self.settle()
        self.chrome.js("$('show-rings').checked && $('show-rings').click()")  # a click on one of them goes there

    def again(self):
        """The page's own address opened afresh"""
        self.open(self.chrome.js("location.hash").partition("?")[2])

    def settle(self):
        self.chrome.wait(self.settled)
        self.chrome.wait(f"{WHO} && {HERE}")

    def window(self):
        return self.chrome.js("(() => { const w = state.committedWin; return w && [w.t0, w.t1]; })()")

    def in_view(self, x=0, y=0, width=None, height=None):
        """The points that the page is about in the pixels on the screen, or in so many of them"""
        zoom, (left, top, right, bottom), window = self.chrome.js("map.getZoom()"), painting.view(self.chrome), self.window()
        across = 256 << zoom
        left, top, width, height = left + x, top + y, min(width or right - left, across), height or bottom - top
        return [s for s in self.v.ships if ((s.x >> 24 - zoom) - left) % across < width and 0 <= (s.y >> 24 - zoom) - top < height and (window is None or window[0] <= s.time <= window[1]) and self.meets(s)]

    def names_in_view(self):
        """{name: how many points it has in the view}"""
        return collections.Counter(s.name for s in self.in_view())

    def check_list(self, followed=(), first=None):
        """The names of those in view, the ones with the most points first, but before them those that were followed when the view changed; and how many different ones there are.
        The points of nobody come last, and nobody can follow them."""
        self.settle()
        count = self.names_in_view()
        order = sorted(count, key=lambda name: (name is None, -count[name], (name or "").encode())) + [name for name in followed if name not in count]
        order.sort(key=lambda name: name not in (followed if first is None else first))
        shown = self.chrome.js("[...document.querySelectorAll('#who .hs-item')].map((row) => [row.children[1].textContent, row.title, row.firstChild.checked, row.firstChild.style.accentColor, "
                               "row.firstChild.disabled && getComputedStyle(row.firstChild).visibility])")
        colors = {one["name"]: one["color"] for one in self.drawn()}
        rgb = lambda color: "" if color is None else "rgb({}, {}, {})".format(*bytes.fromhex(color[1:]))
        rows = [name for i, name in enumerate(order) if i < MOST_NAMES or name is None or name in followed]
        if self.chrome.js("viewBoxes().length") > 1:  # added up from both sides of the 180° line: names with as many points can come in any order
            row, there = lambda name: (name not in (followed if first is None else first), name is None, -count[name]), {name or "no ship": name for name in order}
            assert len(shown) == len(rows) and len({one[0] for one in shown}) == len(rows) and [row(there[one[0]]) for one in shown] == [*map(row, rows)], ([one[0] for one in shown], rows)
            rows = [there[one[0]] for one in shown]
        want = [[name or "no ship", f"{name or 'no ship'}: {count[name]:,} point{'' if count[name] == 1 else 's'}", name in colors, rgb(colors.get(name)), name is None and "hidden"] for name in rows]
        assert shown == want, (self.window(), [s for s in shown if s not in want][:9], [w for w in want if w not in shown][:9], [s[0] for s in shown][:20], [w[0] for w in want][:20])
        assert self.chrome.js("[$('who-what').textContent, $('who-count').textContent]") == ["ship, different ones in view", f"{len(set(count) - {None}):,}"]
        assert self.chrome.js("[...document.querySelectorAll('#who .hs-list .note')].map((row) => row.textContent)") == ([f"and {len(order) - len(rows):,} more names"] if len(order) > len(rows) else [])
        return count

    def drawn(self):
        return self.chrome.js(DRAWN)

    def check_tracks(self, followed, note=None):
        """The lines connect the points of those who are followed in the time that the map shows, all of them or as many as may be, and are dashed where there is none for over an hour.
        `note`: what stands under the list if it isn't about the lines"""
        self.settle()
        window, drawn, all_of = self.window() or [self.v.first, self.v.last], self.drawn(), 0
        assert [one["name"] for one in drawn] == list(followed), (followed, [one["name"] for one in drawn])
        assert len({one["color"] for one in drawn}) == len(drawn) and {one["color"] for one in drawn} <= set(COLORS)
        middle = self.chrome.js("map.getCenter().lng")
        seen = most = 0
        asked = [(*one["asked"], len(self.v.track(one["name"], *one["asked"][:3])[0])) for one in drawn]
        every_of_all = max([every for _, _, every, points, rows in asked if rows < points], default=1)  # of the tracks that are thinned out
        for one in drawn:
            t0, t1, every, points = one["asked"]
            assert every == math.ceil((t1 - t0 + 1) / MOST_ROWS), one["asked"]
            track, n = self.v.track(one["name"], t0, t1, every)
            assert points == n, (one["name"], points, n)
            whole = len(track) == n
            thin = len(track)
            assert len(track) == n or [t0, t1] == window or window == [self.v.first, self.v.last], "a thinned-out track of another time"
            track = [s for s in track if window[0] <= s.time <= window[1]]
            seen, most = seen + (len(track) if whole else thin), most + (len(track) if whole else n)
            parts, silent = [], []
            for before, s in zip([None, *track], track):
                if before is None or s.time - before.time > max(HOUR, 3 * every_of_all):
                    parts.append([])
                    silent += [[before, s]] if before else []
                parts[-1].append(s)
            place = lambda p: (rules.world_x_point((p[0] + 180) % 360 - 180), rules.world_y(p[1]), p[2])
            short = lambda lines: [[(s.x, s.y, s.time) for s in line] for line in lines]
            assert [[place(p) for p in part] for part in one["line"]] == short(parts), (one["name"], window, len(one["line"]), len(parts))
            assert [[place(p) for p in part] for part in one["silent"]] == short(silent), (one["name"], window)
            assert (place(one["dot"]) if one["dot"] else None) == (short([track[-1:]])[0][0] if track else None), one["name"]
            assert one["label"] == (one["name"] if track else None) and one["style"] == [one["color"], one["color"], "2 6", one["color"]]
            flat = [p for part in one["line"] for p in part]
            assert all(abs(a[0] - b[0]) < 180 for a, b in zip(flat, flat[1:])), "a line all around the world"
            assert not flat or abs((min(p[0] for p in flat) + max(p[0] for p in flat)) / 2 - middle) <= 180.0001, "drawn on another copy of the world than the one in the middle"
            all_of += len(track)
        dots = sum(one["dot"] is not None for one in drawn)
        self.chrome.wait(f"{ON_THE_MAP}.join() === '{2 * len(drawn) + dots},{dots}'", 3)  # nothing is left of others: Leaflet lets a label fade out in 0.2 s
        every = every_of_all
        if not note and drawn:
            silent, short = max(HOUR, 3 * every), lambda s: self.chrome.js(f"formatStep({s})")
            note = f"Dashed: more than {short(silent)} without a point." + (f" Drawn: {seen:,} of {most:,} points, at most one in {short(every)}." if seen < most else "")
        said = self.chrome.js("$('who-note').textContent")
        assert said == (note or "Tick a name, or click the map, to see the track."), (said, note)
        assert self.chrome.js("$('who-actions').hidden") == (not drawn)
        track = re.search(r"[?&]track=([^&]*)", self.chrome.js("location.hash"))
        assert (track and track[1]) == (quote(",".join(map(item_of, followed)), safe=",!'()*") if followed else None), (track, followed)
        return all_of

    def check_export(self, followed):
        """The export has all points of the same ones in the time that is shown, one track after the other."""
        rows = list(csv.reader(io.StringIO(self.server.get(self.chrome.js("$('who-csv').getAttribute('href')"))[2].decode())))
        t0, t1 = self.window() or (self.v.first, self.v.last)
        right = [[name, http.fmt_utc(s.time), s.speed, s.cargo] for name in sorted(followed, key=str.encode) for s in self.v.track(name, t0, t1, 1)[0]]
        got = [[ship, at, *more] for _, _, at, ship, *more in rows[1:]]
        assert rows[0] == ["lon", "lat", "time_utc", "ship", "speed", "cargo"] and len(got) == sum(self.v.track(name, t0, t1, 1)[1] for name in followed), (rows[0], len(got))
        assert [row for before, row in zip([None, *got], got) if not before or row[:2] != before[:2]] == right, (len(got), len(right))  # of two in one second the first

    def tick(self, name):
        self.chrome.js(f"[...document.querySelectorAll('#who .hs-item')].find((row) => row.children[1].textContent === {json.dumps(name)}).firstChild.click(); 0")

    def press(self, x, y, modifiers=0, times=1, between=None, first=0):
        """A click, or a double click; between its two the page may be waited for. With first=1 only its second half: the mouse moved during the first one"""
        self.chrome.mouse("mouseMoved", x, y)
        for time_ in range(first, times):
            if time_ and between:
                self.chrome.wait(between)
            for kind, held in (("mousePressed", 1), ("mouseReleased", 0)):
                self.chrome.call("Input.dispatchMouseEvent", type=kind, x=x, y=y, button="left", buttons=held, clickCount=time_ + 1, modifiers=modifiers)

    def near(self, places, which=lambda s: True):
        """[(a place on the screen, how many of these points everybody has in the pixels next to it)]"""
        zoom, (left, top, _, _), there = self.chrome.js("map.getZoom()"), painting.view(self.chrome), collections.defaultdict(list)
        for s in self.in_view(-9, -9, 1300, 900):
            if which(s):
                there[((s.x >> 24 - zoom) - left) % (256 << zoom), (s.y >> 24 - zoom) - top].append(s.name)
        return [((x, y), collections.Counter(name for dx in range(-4, 5) for dy in range(-4, 5) for name in there[(x + dx) % (256 << zoom), y + dy])) for x, y in places]

    def pixel(self, s):
        """Where a ship's point is on the screen"""
        zoom, (left, top, _, _) = self.chrome.js("map.getZoom()"), painting.view(self.chrome)
        return (s.x >> 24 - zoom) - left, (s.y >> 24 - zoom) - top

    def spots(self, ships):
        """Where on the screen these points are, without those that something lies over"""
        zoom, (left, top, right, bottom) = self.chrome.js("map.getZoom()"), painting.view(self.chrome)
        places = {(((s.x >> 24 - zoom) - left) % (256 << zoom), (s.y >> 24 - zoom) - top) for s in ships}
        return free(self.chrome, sorted(p for p in places if 0 <= p[0] < right - left and 0 <= p[1] < bottom - top))

    def tip(self, followed, x, y):
        """What is said of the tracks next to this place: the nearest point; of several that are equally near the last one of the one that was chosen last"""
        (left, top, _, _), nearest, said = painting.view(self.chrome), 8, []
        half = lambda v: math.floor((v + 0.5) / 2 ** (24 - ZOOM) + 0.5)  # its middle, at the nearest corner of a pixel
        for name, asked in zip(followed, self.chrome.js("[...followed.values()].map(({track}) => [track.t0, track.t1, track.every])")):
            for s in self.v.track(name, *asked)[0]:
                far = math.hypot(half(s.x) - left - x, half(s.y) - top - y)
                if far <= nearest:
                    nearest, said = far, [f"{name} · {http.fmt_utc(s.time).replace('T', ' ')}", *([f"speed {s.speed}"] if s.speed else []), *([f"cargo {s.cargo}"] if s.cargo else [])]
        return said


def most(count, but=()):
    """Who has the most points, without those of nobody and of these"""
    return min((name for name in count if name and name not in but), key=lambda name: (-count[name], name.encode()), default=None)


def free(chrome, places):
    """Those of the places on the screen where nothing lies over the map"""
    return chrome.js(f"""{[[round(v) for v in p] for p in places]}.filter(([x, y]) => {{ const el = document.elementFromPoint(x, y);
        return el && el.closest('#map') && !el.closest('.leaflet-control'); }})""")


def colors_at(chrome, places):
    """The colors of these pixels in a picture of the screen"""
    shot = chrome.call("Page.captureScreenshot", format="png", timeout=60)["data"]
    return chrome.js("""(async (places) => { const image = await createImageBitmap(new Blob([Uint8Array.from(atob(%s), (c) => c.charCodeAt(0))])), ink = new OffscreenCanvas(image.width, image.height).getContext("2d", {willReadFrequently: true});
        ink.drawImage(image, 0, 0); return places.map(([x, y]) => Array.from(ink.getImageData(x, y, 1, 1).data).slice(0, 3)); })(%s)""" % (json.dumps(shot), json.dumps(places)))


def test_the_list_and_the_lines():
    """catches: a list of the ships in another view, another time or in another order, or a wrong number of different ones; a line through points of another ship, of another time or in another order, without a break where nothing is known, or in the wrong place on the screen; a line that stays after its ship was let go; an address, an export or a filter that means others than the lines (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    v = Voyages(5101)
    with tempfile.TemporaryDirectory() as tmp:
        with painting.step28.Server(v.build(pathlib.Path(tmp) / "ships.gpt2")) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server, v)
            page.open()
            count = page.check_list()
            page.tick("no ship")  # there is nothing to be ticked
            assert len(count) == len(NAMES) + 1 and page.check_tracks([]) == 0
            # One after the other by the list; the fifth takes the place of the first. Each keeps its color.
            followed, colors = [], {}
            for name in random.Random(5102).sample(NAMES, len(NAMES)):
                page.tick(name)
                followed = (followed + [name])[-4:]
                assert page.check_tracks(followed) > 100
                mine = {one["name"]: one["color"] for one in page.drawn()}
                assert all(colors.get(k, c) == c for k, c in mine.items()), (colors, mine)
                colors = mine
            page.check_list(followed, first=[])
            # On the screen: the last one lies on top of the others, with its color at each of its points.
            chrome.js("document.querySelector('.leaflet-tooltip-pane').hidden = true")
            places = page.spots(v.track(followed[-1], v.first, v.last, 1)[0])
            off = [max(abs(a - b) for a, b in zip(rgb, bytes.fromhex(colors[followed[-1]][1:]))) for rgb in colors_at(chrome, places)]
            assert len(places) > 50 and sum(one < 70 for one in off) > 0.9 * len(off), (len(places), sorted(off)[-30:])  # its dot lies over some
            # The address brings them back, in another view and another time as well, from one point of a ship to another one.
            page.again()
            assert page.check_tracks(followed) > 400
            page.check_list(followed)
            page.check_export(followed)
            two = [NAMES[2], NAMES[0]]
            a, b = (v.track(name, v.first, v.last, 1)[0] for name in two)
            t0, t1 = a[len(a) // 3].time, b[len(b) * 3 // 4].time
            page.open(f"t0={t0}&t1={t1}&{links(two)}", zoom=ZOOM + 1)
            assert page.window() == [t0, t1], (page.window(), t0, t1)
            assert page.check_tracks(two) > 60
            page.check_list(two)
            page.check_export(two)
            last = chrome.js("state.time.maxBucket")
            for a, b in ((0, last // 2), (last // 4, last // 4 + 1), (last * 2 // 3, last), (0, 0), (0, last)):
                painting.time_window(chrome, a, b)
                chrome.wait(f"(state.committedWin || {{fromIdx: 0, toIdx: {last}}}).fromIdx === {a} && (state.committedWin || {{toIdx: {last}}}).toIdx === {b}")
                page.check_tracks(two)
                page.check_list(two)
                page.check_export(two)
            # "Only these" makes the whole page be about them, with the other conditions; the others are still there to be chosen.
            fast = lambda s: s.speed and float(s.speed) >= 12
            page.open(f"where=speed:12..&{links(two)}")
            page.meets = fast
            page.check_list(two)
            page.check_tracks(two)  # all of it, slow or fast
            chrome.js("$('who-only').click()")
            page.check_list(two)
            assert chrome.js("$('in-view').textContent") == f"{sum(s.name in two for s in page.in_view()):,}"
            page.tick(NAMES[4])
            page.check_tracks([*two, NAMES[4]])
            assert chrome.js("$('in-view').textContent") == f"{sum(s.name in two for s in page.in_view()):,}"
            chrome.js("$('who-only').click()")
            page.check_list([*two, NAMES[4]], first=two)
            assert chrome.js("$('in-view').textContent") == f"{sum(s.name in (*two, NAMES[4]) for s in page.in_view()):,}"
            chrome.js("$('values-clear').click()")
            page.meets = lambda s: True
            page.settle()
            painting.go(chrome, ZOOM + 5, page.lat, page.lon)
            page.settle()
            chrome.js("$('who-fit').click()")
            page.settle()
            assert chrome.js("(() => { const b = map.getBounds(); return [...followed.values()].every((one) => one.track.places.every((p) => b.contains(p))); })()") and chrome.js("map.getZoom()") >= ZOOM - 1
            # The same in a short time, in which each of them is somewhere else
            tracks = [v.track(name, v.first, v.last, 1)[0] for name in (*two, NAMES[4])]
            shown = lambda t: [[(s.x >> 24 - ZOOM - 3, s.y >> 24 - ZOOM - 3) for s in track if t <= s.time <= t + 1800] for track in tracks]
            apart = lambda parts: all(parts) and max(abs(a - b) for part in parts for p in part for a, b in zip(p, parts[0][0])) > 900  # pixels, eight times as large as before
            t0 = next(t for t in range(v.first, v.last, 300) if apart(shown(t)))
            page.open(f"t0={t0}&t1={t0 + 1800}&{links((*two, NAMES[4]))}", zoom=ZOOM + 4)
            chrome.js("$('who-fit').click()")
            page.check_tracks([*two, NAMES[4]])
            assert chrome.js("(() => { const b = map.getBounds(); return [...followed.values()].every((one) => one.to > one.from && one.track.places.slice(one.from, one.to).every((p) => b.contains(p))); })()")
            chrome.js("$('who-clear').click()")
            page.check_tracks([])
            page.check_list(first=[*two, NAMES[4]])
            assert not painting.problems(chrome), painting.problems(chrome)


def test_a_click_on_the_map_finds_who_was_there():
    """catches: a click that finds somebody else than the one with the most points next to it, or nobody because most of the points there are nobody's; one that doesn't look at the time or at the conditions of the page, or loses those that were followed before; one with Shift that lets go of a ship where there are others to be added; an answer that undoes what was ticked after the click; a click that zooms and follows, or brings back those of long ago; a hover text about another place, another time or another ship (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    v, rng, shift = Voyages(5106, [*NAMES, "", "", ""]), random.Random(5107), 8
    three = Voyages(5111, ["MARY", "ANN", "MARY ANN"])
    with tempfile.TemporaryDirectory() as tmp:
        with painting.step28.Server(v.build(pathlib.Path(tmp) / "ships.gpt2"), three.build(pathlib.Path(tmp) / "three.gpt2")) as server, browser.Browser(1200, 800) as chrome:
            # Two whose names, one after the other, are the name of a third one: a click on that one asks for its track, too.
            page = Page(chrome, server, three, "three")
            page.open(links(["MARY", "ANN"]))
            page.check_tracks(["MARY", "ANN"])
            page.press(*next(at for at, count in page.near(page.spots(three.ships)) if most(count) == "MARY ANN"))
            chrome.wait("followed.size === 1 && followed.has('MARY ANN')")
            page.check_tracks(["MARY ANN"])
            page = Page(chrome, server, v)
            page.open()
            followed = []

            def click(kind, more=0):
                """At a place where this is so (kind(points of everybody there)): whoever has the most there instead of the others; with Shift, besides them, whoever has the most of those who aren't followed yet"""
                nonlocal followed
                at, count = next((at, count) for at, count in rng.sample(near, len(near)) if most(count, followed) and (more or most(count) not in followed) and kind(count))
                followed = [*followed, most(count, followed)][-4:] if more else [most(count)]
                page.press(*at, modifiers=more)
                chrome.wait(f"followed.has({json.dumps(item_of(followed[-1]))})")
                page.check_tracks(followed)
                return at, count

            def let_go(at, count, more=0):
                followed.remove(most(count))
                page.press(*at, modifiers=more)
                chrome.wait(f"!followed.has({json.dumps(item_of(most(count)))})")
                page.check_tracks(followed)

            near = page.near(page.spots(v.ships))
            assert len(near) > 500, len(near)
            for kind, more in ((bool, 0), (bool, 0), (bool, shift), (lambda count: len(count) > 2, shift), (lambda count: count[None] > count[most(count)], 0), (lambda count: count[most(count)] == 1 and len(count) > 1, shift), (bool, shift),
                               (lambda count: most(count) in followed, shift)):
                last = click(kind, more)
            let_go(*next((at, count) for at, count in near if not most(count, followed) and len(set(count) - {None}) > 1), shift)  # there is nobody else
            let_go(*last) if most(last[1]) in followed else click(lambda count: count is last[1])
            # Where there is nobody, or only points of nobody, nothing happens; and a double click zooms and nothing else.
            empty = page.near(free(chrome, [(rng.randrange(1200), rng.randrange(800)) for _ in range(400)]))
            for at in (next(at for at, count in empty if not count), next(at for at, count in near if set(count) == {None})):
                chrome.js("performance.clearResourceTimings()")
                page.press(*at)
                chrome.wait("performance.getEntriesByType('resource').some(({name}) => /by=ship&limit=1(&|$)/.test(name))")
                time.sleep(0.1)
                page.check_tracks(followed)
            for zoom, quick in ((ZOOM + 1, 1), (ZOOM + 2, 0)):  # with or without the first click's answer before the second one
                at, count = next((at, count) for at, count in page.near(page.spots(v.ships)) if most(count) not in (None, *followed))
                # The page's second for a double click begins when the answer is there, however long that took.
                page.press(*at, times=2, between=None if quick else f"followed.has({json.dumps(item_of(most(count)))}) && (picked.at = performance.now())")
                chrome.wait(f"map.getZoom() === {zoom}")
                page.check_tracks(followed)
            # The second half of a double click alone, after other clicks: it brings back nobody of before.
            for tick in (NAMES[7], None):
                page.open()
                near, followed = page.near(page.spots(v.ships)), []
                at, _ = click(lambda count: most(count) != NAMES[7])
                if tick:
                    page.tick(tick)
                    followed.append(tick)
                    chrome.js("picked && (picked.at = performance.now()); 0")  # if the page still knows the click it was just now, however slow the machine is
                else:
                    time.sleep(1.1)
                page.press(*at, times=2, first=1)
                chrome.wait(f"map.getZoom() === {ZOOM + 1}")
                page.check_tracks(followed)
            # Whoever is ticked, or let go, while the answer to a click is on its way
            page.open()
            near, followed = page.near(page.spots(v.ships)), []
            chrome.js("window.real = fetch; window.fetch = async (path, options) => { if (/by=ship&limit=1(&|$)/.test(path)) await new Promise((done) => { window.go = done; }); return real(path, options); }; 0")
            for do, right in ((lambda: page.tick(NAMES[1]), NAMES[1:2]), (lambda: chrome.js("$('who-clear').click()"), [])):
                chrome.js("window.go = null; 0")
                page.press(*next(at for at, count in near if most(count) not in (None, NAMES[1])))
                chrome.wait("!!go")
                do()
                chrome.js("go(); 0")
                time.sleep(0.3)
                page.check_tracks(right)
            # Two clicks, and the answer to the first one comes last: whom the second one found stays
            chrome.js("window.go = null; 0")
            first, name = next((at, most(count)) for at, count in near if most(count))
            second, other = next((at, most(count)) for at, count in near if most(count) not in (None, name))
            page.press(*first)
            chrome.wait("!!go")
            chrome.js("window.before = go; window.go = null; 0")
            page.press(*second)
            chrome.wait("!!go")
            chrome.js("go(); 0")
            chrome.wait(f"followed.has({json.dumps(item_of(other))})")
            chrome.js("before(); 0")
            time.sleep(0.3)
            page.check_tracks([other])
            # Of the time and the points that the page is about, these ships alone too: at a place where somebody else has the most of all points
            middle, fast, everything = (v.first + v.last) // 2, lambda s: s.speed and float(s.speed) >= 12, page.meets
            for query, meets in ((f"t0={middle}&t1={middle + 9000}", everything), ("where=speed:12..", fast), (f"where=speed:12..;ship:{NAMES[0]},{NAMES[8]}", lambda s: fast(s) and s.name in (NAMES[0], NAMES[8]))):
                page.open(query)
                page.meets, page.window = everything, lambda: None
                of_all = {at: most(count) for at, count in page.near([at for at, _ in near])}
                page.meets = meets
                del page.window
                near, followed = page.near(list(of_all)), []
                near = [(at, count) for at, count in near if most(count) not in (None, of_all[at])]
                click(bool)
            page.meets = everything
            # What the page says next to a track: who, when, and the values there. At places where several lie side by side, too.
            told, followed = collections.Counter(), [NAMES[3], NAMES[0], NAMES[6]]
            page.open(links(followed))
            for x, y in page.spots(s for name in followed for s in rng.sample(v.track(name, v.first, v.last, 1)[0], 25))[:50]:
                x += rng.randrange(-2, 3)
                chrome.mouse("mouseMoved", x, y)
                lines = chrome.js("$('map-tip').hidden ? '' : $('map-tip').textContent").split("\n")
                right = page.tip(followed, x, y)
                assert right and lines[:-1] == right and re.fullmatch(r"[\d,]+ points?", lines[-1]), (x, y, lines, right)
                told[len(right), any("," in line for line in right)] += 1
            assert told[1, False] and told[2, False] and told[3, False] and told[3, True], told  # with a speed, a cargo, both or none
            assert not painting.problems(chrome), painting.problems(chrome)


def test_long_tracks_the_date_line_and_the_player():
    """catches: a line all around the world where a ship crosses the 180° line, or one that is drawn beside the screen there; a track of more than 50,000 seconds that says nothing of the points it leaves out, or still leaves them out in a short time; one of years that is dashed all over; a picture of one time with the tracks of another while it plays (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    line = (0, REF[1])  # where the world begins and ends
    v, two = Voyages(5103, NAMES[:3], 2500, (1, 2, 3, 5, 20, HOUR, HOUR + 1, 4000), line), [NAMES[2], NAMES[0]]
    years, many = Voyages(5108, NAMES[:3], 900, (100, 4000, 5000, 150_000, 180_000, 200_000, 220_000, 240_000)), Voyages(5109, [f"ship {i}" for i in range(300)], 3, place=line, more=0)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        with painting.step28.Server(v.build(tmp / "ships.gpt2"), years.build(tmp / "years.gpt2", 7200), many.build(tmp / "many.gpt2")) as server, browser.Browser(1200, 800) as chrome:
            page = Page(chrome, server, v)
            for lon in (179.9999, -179.9999, 179.95):
                page.open(links(two), lon=lon)
                assert page.check_tracks(two) > 1000 and "Drawn: " in chrome.js("$('who-note').textContent")
                count = page.check_list(two)  # added up from both sides of the line
                assert sum(count.values()) > 3000, count
            assert {s.x >> 31 for s in v.ships if s.name in two} == {0, 1}
            page.open(lon=179.9999)  # a click next to the line finds whoever has the most points on both sides together
            places = page.spots(s for s in v.ships if min(s.x, 2 ** 32 - 1 - s.x) >> 24 - ZOOM < 4)
            sides, begin = [page.near(places, lambda s, side=side: s.x >> 31 == side) for side in (0, 1)], painting.view(chrome)[0]
            at, both = next((at, both) for (at, both), *here in zip(page.near(places), *sides) if most(both) != most(here[(at[0] + begin) % (256 << ZOOM) >= 128 << ZOOM][1]))
            page.press(*at)
            chrome.wait("followed.size")
            page.check_tracks([most(both)])
            page.open(links(two), lon=179.95)
            painting.time_window(chrome, 30, 200)
            chrome.wait("state.committedWin && state.committedWin.fromIdx === 30 && state.committedWin.toIdx === 200")
            assert page.check_tracks(two) > 100 and chrome.js("[...followed.values()].map((one) => one.track.every)") == [1, 1]
            painting.go(chrome, ZOOM, page.lat, -540.0001)  # two worlds further on
            assert page.check_tracks(two) > 100
            # While it plays, each picture has the tracks of its own time, made of what is here already.
            chrome.js("""(() => { window.frames = []; const real = drawTracks; performance.clearResourceTimings();
                drawTracks = () => { real(); const win = state.committedWin; if (playing && win) frames.push([win.t0, win.t1, [...followed.values()].map((one) => { const flat = one.line.getLatLngs().flat();
                    return [one.track === one.all, flat.length, flat.length && flat[0].t, flat.length && flat[flat.length - 1].t, map.hasLayer(one.dot) && one.dot.getLatLng().t]; })]); };
                window.commits = []; const commit = commitWindow; commitWindow = (win, ...more) => { commit(win, ...more); if (playing && win) commits.push([win.t0, win.t1, frames.length && frames[frames.length - 1][0], frames.length && frames[frames.length - 1][1]]); };
                $('time-loop').click(); $('time-play').click(); })()""")  # again and again: it doesn't end by itself
            chrome.wait("commits.length > 40", 300)
            assert not chrome.js("performance.getEntriesByType('resource').filter(({name}) => name.includes('order=track')).length")
            chrome.js("$('time-play').click()")
            all_of, moving, commits = chrome.js("[...followed.values()].map((one) => [one.all.t0, one.all.t1, one.all.every])"), 0, chrome.js("commits")
            tracks = [[s.time for s in v.track(name, *asked)[0]] for name, asked in zip(two, all_of)]
            for t0, t1, lines in chrome.js("frames"):
                for (whole, *said), track in zip(lines, tracks):
                    there = [t for t in track if t0 <= t <= t1]
                    if whole:  # not the first one, whose track in all its points is here
                        assert said == ([len(there), there[0], there[-1], there[-1]] if there else [0, 0, 0, False]), (t0, t1, said, len(there))
                        moving += len(there) > 0
            assert len({(t0, t1) for t0, t1, *_ in commits}) > 30 and moving > 30, (len(commits), moving)
            assert all([t0, t1] == drawn for t0, t1, *drawn in commits), "a picture was shown with the tracks of the time before"
            page.check_tracks(two)
            # Tracks of years: one point in 40 minutes and less often is still a line.
            old = Page(chrome, server, years, "years")
            old.open(links(two))
            assert old.check_tracks(two) > 1000 and chrome.js("[...followed.values()][0].track.every") > 1200 and "Dashed: more than 1h without" not in chrome.js("$('who-note').textContent")
            # More names than the list shows, on both sides of the line, and one that has few points.
            crowd = Page(chrome, server, many, "many")
            crowd.open(lon=179.9999)
            count = crowd.check_list()
            sides = [len({s.name for s in crowd.in_view() if s.x >> 31 == side}) for side in (0, 1)]
            assert min(sides) > MOST_NAMES, sides
            rare = max(filter(None, count), key=lambda name: (-count[name], name.encode()))
            crowd.open(links([rare]), lon=179.9999)
            crowd.check_list([rare])
            crowd.check_tracks([rare])
            # A long list of a view on one side of the line, in a time in which the one that is followed isn't there
            side = painting.step28.tile_center_lonlat(ZOOM, 2 ** ZOOM - 610 / 256, REF[1] / 256)[0]
            crowd.open(lon=side)
            here = crowd.in_view()
            t0, absent = next((t0, name) for t0 in sorted({s.time for s in here}) for name in sorted({s.name for s in here if s.name}) if len({s.name for s in here if s.name and s.time >= t0}) > MOST_NAMES and any(s.name is None and s.time >= t0 for s in here)
                              and not any(s.name == name and s.time >= t0 for s in here))
            crowd.open(f"t0={t0}&t1={many.last}&{links([absent])}", lon=side)
            assert absent not in crowd.check_list([absent]) and "more names" in chrome.js("$('who').textContent")
            # Under an average only points that have the number count, and they say who is among the 100.
            crowd.open("of=speed", lon=side)
            assert chrome.js("viewBoxes().length") == 1
            count, fast = crowd.names_in_view(), collections.Counter(s.name for s in crowd.in_view() if s.speed)
            right, by_all = (sorted(filter(None, count), key=lambda name: (-of[name], name.encode()))[:MOST_NAMES] for of in (fast, count))
            assert chrome.js("[...document.querySelectorAll('#who .hs-item')].map((row) => row.children[1].textContent)") == [*right, *["no ship"][: None in count]] and set(right) != set(by_all), (right, by_all)
            assert not painting.problems(chrome), painting.problems(chrome)


def test_tracks_that_cannot_be_had():
    """catches: a wrong name in the address that takes the others with it, or that nobody hears of; tracks of the data set before; a line made of an answer that came too late or was cut off; a list that hides why it is empty; a list of who was here for points that belong to nobody, or a click that follows a ship where it means a zone (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    v, w, many = Voyages(5104), Voyages(5105, NAMES[3:], 60), Voyages(5110, [f"ship {i}" for i in range(130)], 3, more=0)
    gone = lambda name: f"where: no point has the name '{name}'"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        files = v.build(tmp / "ships.gpt2"), w.build(tmp / "others.gpt2"), w.build(tmp / "plain.gpt2", tracks=False), many.build(tmp / "many.gpt2")
        square = [painting.step28.tile_center_lonlat(ZOOM, REF[0] / 256 + dx, REF[1] / 256 + dy) for dx, dy in ((-0.7, -0.7), (0.7, -0.7), (0.7, 0.7), (-0.7, 0.7))]
        run("zones", files[0], zones_file(tmp, "areas", [feature([[square]], nr="1", title="the middle")], "--id", "nr", "--name", "title")[0])
        with painting.step28.Server(*files) as server, browser.Browser(1200, 800) as chrome:
            ships, others, crowd = Page(chrome, server, v), Page(chrome, server, w, "others"), Page(chrome, server, many, "many")
            count = collections.Counter(s.name for s in many.ships if s.name)
            rare = max(count, key=lambda name: (-count[name], name.encode()))  # not among the 100 that the server names first
            for known in ([rare], []):
                crowd.open("track=" + ",".join(["nobody", *known]))
                crowd.check_tracks(known, gone("nobody"))
                crowd.check_list(known)
            two = sorted(count, key=lambda name: (-count[name], name.encode()))[-2:]
            script = chrome.call("Page.addScriptToEvaluateOnNewDocument", source=IN_TURNS)["identifier"]
            crowd.open(links(two))
            chrome.call("Page.removeScriptToEvaluateOnNewDocument", identifier=script)
            assert chrome.js("asked") == 2
            crowd.check_list(two)
            crowd.check_tracks(two)
            crowd.open("track=nobody")
            chrome.wait("!followed.size")
            chrome.js(HOLD)  # now the list comes first, and must not ask for that name either
            chrome.js("location.hash += (location.hash.includes('?') ? '&' : '?') + 'track=nobody'; 0")
            chrome.wait("late.length === 1")
            chrome.js("performance.clearResourceTimings()")
            painting.go(chrome, ZOOM, ships.lat, ships.lon + 0.01)
            chrome.wait("performance.getEntriesByType('resource').some(({name}) => name.includes('by=ship')) && !document.querySelector('#who .old')")
            assert chrome.js("[followed.size, late.length]") == [1, 1]
            chrome.js("late[0](); 0")
            chrome.wait("!followed.size")
            crowd.check_tracks([], gone("nobody"))
            crowd.check_list()
            ships.open(f"track=nobody,{links([NAMES[0], NAMES[3]])[6:]}")
            ships.check_tracks([NAMES[0], NAMES[3]], gone("nobody"))
            # Another data set: whoever is there, too, is still followed.
            chrome.click('#switch button[data-id="others"]')
            chrome.wait("state.current.id === 'others'")
            painting.go(chrome, ZOOM, ships.lat, ships.lon)
            others.check_tracks([NAMES[3]], gone(NAMES[0]))
            others.check_list([NAMES[3]])
            others.tick(NAMES[5])
            others.check_tracks([NAMES[3], NAMES[5]])
            chrome.click('#switch button[data-id="plain"]')
            chrome.wait("state.current.id === 'plain'")
            chrome.wait(painting.SETTLED)
            assert chrome.js("[$('who').hidden, followed.size, location.hash.includes('track=')]") == [True, 0, False]
            painting.go(chrome, ZOOM, ships.lat, ships.lon)
            chrome.wait(painting.SETTLED)
            others.press(*others.spots(w.ships)[0])
            time.sleep(0.3)
            assert chrome.js("followed.size") == 0
            # With zones: a click means the zone, and the tracks are drawn as before.
            ships.settled = test_zones_page.SETTLED
            ships.open(f"zones=areas&{links(NAMES[:1])}")
            ships.check_tracks(NAMES[:1])
            ships.press(*next(at for at, count in ships.near(ships.spots(v.ships)) if most(count) not in (None, NAMES[0]) and math.dist(at, (600, 400)) < 150))
            chrome.wait("boxBounds && boxBounds.zone")
            time.sleep(0.2)
            assert chrome.js("[...followed.keys()]") == NAMES[:1] and chrome.js("getComputedStyle($('who-only')).display") == "none"
            chrome.js("$('who-clear').click()")
            assert chrome.js("$('who-note').textContent") == "Tick a name to see the track."
            chrome.js("$('zones').value = ''; $('zones').dispatchEvent(new Event('input')); 0")
            chrome.wait("$('who-note').textContent === 'Tick a name, or click the map, to see the track.'")
            # Answers that come late, are cut off, or refuse.
            ships.settled = painting.SETTLED
            ships.open()
            chrome.js(HOLD)
            ships.tick(NAMES[3])
            chrome.wait("late.length === 1")
            chrome.js("how = ''; 0")
            chrome.click('#switch button[data-id="others"]')
            chrome.wait("state.current.id === 'others'")
            painting.go(chrome, ZOOM, ships.lat, ships.lon)
            others.check_tracks([NAMES[3]])
            chrome.js("late[0](); 0")  # the other ship of this name
            time.sleep(0.3)
            others.check_tracks([NAMES[3]])
            for how, words in (("refused", "that is too much work for one question: ask for fewer names"), ("cut", "The track can't be read.")):
                chrome.js(f"$('who-clear').click(); how = {how!r}; 0")
                others.tick(NAMES[4])
                chrome.wait(f"$('who-note').textContent === {json.dumps(words)}")
                assert chrome.js("[...followed.values()].map((one) => [one.line.getLatLngs().length, map.hasLayer(one.dot)])") == [[0, False]], how
                tries = chrome.js("tries")
                painting.go(chrome, ZOOM, ships.lat, ships.lon + (0.01 if how == "cut" else 0.02))  # the next view asks again, but not for what is too much work
                chrome.wait(painting.SETTLED)
                if how == "cut":  # while the page asks again the reason is gone, and it comes back with the answer
                    chrome.wait(f"tries > {tries} && $('who-note').textContent === {json.dumps(words)}")
                else:
                    assert chrome.js("tries") == tries and chrome.js("$('who-note').textContent") == words, how
            chrome.js("how = ''; 0")
            painting.go(chrome, ZOOM, ships.lat, ships.lon + 0.015)
            others.check_tracks([NAMES[4]])
            chrome.js("window.fetch = async (path, options) => String(path).includes('&by=ship') ? new Response('422 that is too much work\\n', {status: 422}) : real(path, options); 0")
            painting.go(chrome, ZOOM, ships.lat, ships.lon)
            chrome.wait("document.querySelector('#who .hs-list').textContent === 'that is too much work' && $('who-count').textContent === '–'")
            assert chrome.js("(() => { const asked = $('who').stop; listNames(); return asked === $('who').stop; })()"), "asked again for what is too much work"
            others.press(*others.spots(w.ships)[0])
            chrome.wait("$('who-note').textContent === 'that is too much work'")
            chrome.js("window.fetch = real; 0")
            painting.go(chrome, ZOOM, ships.lat, ships.lon + 0.01)
            others.check_list([NAMES[4]])
            others.check_tracks([NAMES[4]])  # that was about another view
            assert all(not found for kind, found in chrome.problems().items() if kind != "log"), chrome.problems()  # Chrome tells of the refusals itself


def test_other_addresses_and_the_other_side_of_the_world():
    """catches: an address that names one ship twice, or in another way than the page does, or "any" as if it were all ships; a click under an average that finds a ship without that number, which isn't on the map; a click, or "Only these", while the zones are on their way; an answer to a click that comes after another address; a short silence that isn't dashed because the file is long, or a note that counts points of another time; "Zoom to them" that shows the whole world for two ships next to the 180° line; a track around half the world that isn't drawn where one looks (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    v, minute, year = Voyages(5111), 60, 365 * 86400
    v.know([(*row[:4], "" if row[3] == NAMES[0] else row[4], row[5]) for row in v.rows])  # one that has no speed
    around = [(f"{(lon + 180) % 360 - 180}", "50", START + 1800 * lon, "around", "10", "") for lon in range(239)]  # from Greenwich to the east as far as California
    few, at = [], START + year
    for i in range(10):  # 35 minutes apart, and once 80
        at += (80 if i == 6 else 35) * minute
        few.append((f"{-30 + i / 10:.1f}", "20", at, "few", "5", ""))
    busy = [(f"{-31 + i / 1000:.3f}", "21", START + year + 8000 + i, "busy", "7", "") for i in range(3000)] + [("-31", "22", START + 3 * year, "busy", "7", "")]
    line = [(f"{lon:.2f}", f"{10 + i / 100:.2f}", START + 600 * i, name, "1", "") for name, lon in (("west", 179.5), ("east", -179.5)) for i in range(5)]
    world = object.__new__(Voyages).know([*around, *few, *busy, *line])
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        files = v.build(tmp / "ships.gpt2"), world.build(tmp / "world.gpt2", HOUR)
        square = [painting.step28.tile_center_lonlat(ZOOM, REF[0] / 256 + dx, REF[1] / 256 + dy) for dx, dy in ((-0.7, -0.7), (0.7, -0.7), (0.7, 0.7), (-0.7, 0.7))]
        run("zones", files[0], zones_file(tmp, "areas", [feature([[square]], nr="1", title="the middle")], "--id", "nr", "--name", "title")[0])
        with painting.step28.Server(*files) as server, browser.Browser(1200, 800) as chrome:
            page, there = Page(chrome, server, v), Page(chrome, server, world, "world")
            for query, followed in (("any", ["any"]), ("%255A,any,Z", ["any", "Z"]), ("Z,x:y,any,any,F%25C3%25A4hre,any", ["Z", "x:y", "Fähre", "any"])):
                page.open("track=" + query)
                assert chrome.js("[...followed.keys()]") == [item_of(name) for name in followed]
                page.tick("Z")
                followed = followed[:-1] if followed[-1] == "Z" else [name for name in followed if name != "Z"] + ["Z"] * ("Z" not in followed)
                page.check_tracks(followed)
            # Under an average: at a place where the one with the most points has no speed at all
            page.open("of=speed")
            page.meets = lambda s: s.speed
            places = page.spots(v.ships)
            fast = dict(page.near(places))
            page.meets = lambda s: True
            for at, count in page.near(places):
                if most(count) == NAMES[0] and most(fast[at]):
                    page.press(*at)
                    chrome.wait("followed.size")
                    page.check_tracks([most(fast[at])])
                    break
            else:
                raise AssertionError("no such place")
            at = next(at for at, count in page.near(places) if most(count) == NAMES[0] and not most(fast[at]))
            before = chrome.js("performance.clearResourceTimings(); [...followed.keys()]")
            page.press(*at)
            chrome.wait("performance.getEntriesByType('resource').some(({name}) => /by=ship&limit=1(&|$)/.test(name))")
            time.sleep(0.2)
            assert chrome.js("[...followed.keys()]") == before
            # Whatever is on its way when the page becomes another one
            page.open(links(NAMES[1:2]))
            somebody = next(at for at, count in page.near(page.spots(v.ships)) if most(count) not in (None, NAMES[1]))
            chrome.js("window.real = fetch; window.go = {}; window.fetch = async (path, options) => { for (const what of ['limit=1&', '/zonal?']) if (`${path}&`.includes(what)) await new Promise((done) => { go[what] = done; }); return real(path); }; 0")
            page.press(*somebody)
            chrome.wait("!!go['limit=1&']")
            chrome.js("location.hash = location.hash.replace(/\\/[^/]*\\?/, (lon) => `/${parseFloat(lon.slice(1)) + 0.001}?`); 0")
            time.sleep(0.2)
            chrome.js("go['limit=1&'](); go = {}; 0")
            time.sleep(0.2)
            page.check_tracks(NAMES[1:2])
            chrome.js("$('zones').value = 'areas'; $('zones').dispatchEvent(new Event('input')); 0")
            chrome.wait("!!go['/zonal?']")
            assert chrome.js("[!!zones, $('who-only').disabled]") == [False, True]
            page.press(*somebody)
            time.sleep(0.2)
            assert chrome.js("Object.keys(go)") == ["/zonal?"], "a click meant a ship"
            chrome.js("fetch = real; go['/zonal?'](); 0")
            chrome.wait("!!zones")
            assert chrome.js("[state.values.on, [...followed.keys()], $('error').hidden || !$('error').textContent]") == [False, [item_of(NAMES[1])], True]
            # Three years: whoever has only a few points is drawn with all of them, and their silence shows after an hour. With somebody else whose track is thinned out it takes longer, and the note says so.
            window = f"t0={few[2][2] - 60}&t1={few[8][2] + 60}"
            for names, query, dashed in ((["few"], "", 1), (["few"], window + "&", 1), (["few", "busy"], "", 0), (["busy", "few"], f"t0={few[2][2] - 60}&t1={few[2][2] + 100_000}&", 1)):
                there.open(query + links(names), zoom=5, lat=20, lon=-30)
                there.check_tracks(names)
                assert next(len(one["silent"]) for one in there.drawn() if one["name"] == "few") == dashed, (names, query)
            # On both sides of the 180° line, seen from Greenwich
            there.open(links(["west", "east"]), zoom=2, lat=20, lon=0)
            chrome.js("$('who-fit').click(); 0")
            there.check_tracks(["west", "east"])
            assert chrome.js("map.getZoom()") >= 8 and chrome.js("[...followed.values()].every((one) => one.track.places.every((place) => map.getBounds().contains(place)))")
            for lon in (0, 120, 180, -122):
                there.open(links(["around"]), zoom=4, lat=50, lon=lon)
                there.check_tracks(["around"])
                assert chrome.js("[...followed.values()][0].line.getLatLngs().flat().some((place) => Math.abs(place.lng - map.getCenter().lng) < 1)"), lon
            assert not painting.problems(chrome), painting.problems(chrome)

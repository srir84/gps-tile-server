"""The map page under a choice of values (step 50): it shows a column's average or sum instead of the number of points, and counts only the points that meet
conditions. What is right is worked out here from the rows: the color of each pixel, and every number that the page says."""
import base64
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
import unittest.mock
from decimal import Decimal
from fractions import Fraction
from urllib.parse import quote, unquote

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_paint as painting  # noqa: E402  (its points, colors and ways to move the page)
import test_values as values  # noqa: E402  (its columns, conditions and command lines)
import test_zones_page as zones_page  # noqa: E402
from test_zones import feature, run, zones_file  # noqa: E402

browser, rules, tile_rules = painting.browser, values.rules, painting.tile_rules
EPOCH, STEP, BUCKETS, ZOOM = painting.EPOCH, painting.STEP, painting.BUCKETS, painting.ZOOM
SETTLED, slide, view = painting.SETTLED, painting.slide, painting.view
ALL = (EPOCH, EPOCH + STEP * BUCKETS - 1)
FEWER, MORE = [(0x1D, 0x4E, 0xD8), (0x38, 0xBD, 0xF8), (0xE0, 0xF2, 0xFE)], [(0xB9, 0x1C, 0x1C), (0xF9, 0x73, 0x16), (0xFE, 0xF0, 0x8A)]


class Choice:
    """What to show, and of which ships."""

    def __init__(self, of="", add=False, where="", meets=lambda ship: True):
        self.of, self.add, self.where, self.meets = of, add, where, meets
        self.unit = 10 ** values.COLUMNS[of][0] if of else 1
        self.digits = (values.COLUMNS[of][0] + (not add)) if of else 0  # of what the page says; an average has one more than the column
        self.title = f"{'sum of' if add else 'average'} {of}" if of else ""

    def query(self):
        return "&".join(filter(None, (self.where and f"where={quote(self.where, safe=':;,.')}", self.of and f"of={self.of}", self.add and "sum=1")))

    def amount(self, points, total):
        """What is shown of so many points with this total, in units of the column's last decimal"""
        return points if not self.of else Fraction(total) if self.add else Fraction(total, points)


class Harbor(values.Fleet):
    """test_paint.py's points: a few hundred pixels at zoom 12, and some all over the world. Each has a speed, a name as its kind and a depth, or lacks one of them."""

    def __init__(self, seed):
        rng, points, usual = random.Random(seed), painting.Points(seed), {}
        self.rows = []
        for (lon, lat, at), (x, y, _) in zip(points.rows, points.places):
            mean = usual.setdefault((x >> 12, y >> 12), rng.uniform(0, rng.choice((1, 12, 100))))  # a pixel's ships are about as fast
            speed = "" if rng.random() < 0.1 else f"{min(max(rng.gauss(mean, 2), 0), 102.2):.1f}"
            depth = "" if rng.random() < 0.3 else str(rng.choice((0, rng.randint(-500, 500), rng.randint(-3, 3))))
            self.rows.append((lon, lat, at, speed, rng.choice(values.NAMES + ["", "Cargo", "Cargo", "Tanker"]), depth))
        self.all = self.ships(STEP, EPOCH)
        self.known = {}

    def build(self, folder, name="ships", *options):
        data = folder / f"{name}.gpt2"
        run("build", *(options or ("--time-step", STEP)), "-o", data, self.points(folder, name))
        return data

    def pixels(self, zoom, choice, window=ALL):
        """{(x, y): (points, their total)} of every pixel of the world; of an average or a sum only the points that have a number"""
        key = zoom, choice, window
        if key not in self.known:
            out = {}
            for s in self.all:
                if window[0] <= s.time <= window[1] and choice.meets(s):
                    number = getattr(s, choice.of) if choice.of else 0
                    if number is not None:
                        at = s.x >> 24 - zoom, s.y >> 24 - zoom
                        n, total = out.get(at, (0, 0))
                        out[at] = n + 1, total + int(number * choice.unit)
            self.known[key] = out
        return self.known[key]


def add_up(pairs):
    return tuple(map(sum, zip((0, 0), *pairs)))


def nice(n, down=False):
    """The next of 1, 2, 5, 10, 20 ..."""
    if not n:
        return 0
    ten = 10 ** (len(str(math.floor(n))) - 1)
    steps = [k * ten for k in (1, 2, 5, 10)]
    return max(s for s in steps if s <= n) if down else min(s for s in steps if s >= n)


def scale(choice, now, before, tiles, least=1):
    """From and up to which number the colors go, in units of the column's last decimal. now, before: {pixel: (points, total)}; tiles: those on the screen"""
    often = collections.Counter(tiles)
    if not choice.of:
        return 1, nice(max([1] + [n for part in (now, before or {}) for (x, y), (n, _) in part.items() if (x >> 8, y >> 8) in often]))
    sizes = sorted(v if before is None else abs(v) for (x, y), v in shown(choice, now, before, least).items() for _ in range(often[x >> 8, y >> 8])) or [0]
    at = lambda share: sizes[math.floor(share * (len(sizes) - 1) + 0.5)]
    if choice.add:
        most = nice(max(sizes[-1], 1))
        return max(0 if before is not None else nice(at(0.1), down=True), most / 10000, 1), most
    low, top = 0.0 if before is not None else float(at(0.05)), float(at(0.95))
    step = max(10.0 ** math.floor(math.log10(top - low or 1)) / 2, abs(low) / 2 ** 50)  # a browser's numbers have 53 bits
    low = math.floor(low / step) * step
    return low, max(math.ceil(top / step) * step, low + step)


def shown(choice, now, before, least=1):
    """{pixel: its number, or how much it has changed}, of the pixels that have enough points for it"""
    if before is None:
        return {at: choice.amount(*one) for at, one in now.items() if one[0] >= least}
    out = {}
    for at in set(now) | set(before):
        (n, total), (m, other) = now.get(at, (0, 0)), before.get(at, (0, 0))
        if (max(n, m) if choice.add else min(n, m)) >= least:  # an average of nothing can't have changed
            out[at] = choice.amount(n, total) - choice.amount(m, other)
    return out


def shade(stops, share):
    at = min(max(share, 0.0), 1.0) * (len(stops) - 1)
    i = min(int(at), len(stops) - 2)
    return tuple(math.floor(a + (b - a) * (at - i) + 1e-9 + 0.5) for a, b in zip(stops[i], stops[i + 1])) + (255,)


def colors(choice, value, low, top, compared, stops):
    """The colors that are right for an average or a sum: an average has the nearest of 1,024 shades from low to top, a sum one of 256 for each doubling
    above low. There are two if it lies where they meet: a browser's numbers may put it on either side"""
    if compared and not value:
        return {(0, 0, 0, 0)}
    size, stops, out = Fraction(abs(value) if compared else value), (MORE if value > 0 else FEWER) if compared else stops, set()
    for slip in (-1e-7, 1e-7):
        if choice.add:
            ratio = max(float(size / Fraction(low)) * (1 + slip), 1.0)
            doubling = 2.0 ** (math.frexp(ratio)[1] - 1)
            middle = doubling * (1 + (math.floor((ratio / doubling - 1) * 256) + 0.5) / 256)
            share = math.log(middle) / math.log(top / low) if top > low else 1
        else:
            share = min(max(math.floor(float((size - Fraction(low)) / (Fraction(top) - Fraction(low) or 1) * 1023) + 0.5 + slip), 0), 1023) / 1023
        out.add(shade(stops, share))
    return out


STRANGE = """{ // window.strange: what was painted in colors that were measured for another choice
    const measured = measure, painted = draw, found = {}, name = ({query, sum}) => `${query} ${sum}`;
    window.strange = [];
    measure = () => { const scale = measured(); (found[name(state.committedValues)] ??= []).push(scale || [1, 1]); return scale; };
    draw = (tiles, top, diff, low) => {
        const now = name(state.committedValues), same = (a, b) => Math.abs(a - b) <= 1e-9 * Math.abs(b);
        if (tiles.length && state.committedValues.on && !(found[now] || []).some((scale) => same(low, scale[0]) && same(top, scale[1]))) strange.push([now, low, top]);
        return painted(tiles, top, diff, low);
    };
}"""


class Look:
    """A page that shows the Harbor, and what it should show."""

    def __init__(self, chrome, server, harbor, name="ships"):
        self.chrome, self.harbor, self.name, self.url = chrome, harbor, name, f"http://127.0.0.1:{server.port}/"
        self.lon, self.lat = painting.step28.tile_center_lonlat(ZOOM, painting.REF[0] / 256, painting.REF[1] / 256)
        self.rng, self.filled = random.Random(3), 0  # how many colored pixels it has looked at
        self.halves = 0  # how many numbers lay in the middle between two that can be told
        self.begins = set()  # of the scales for sums: whether they begin with what a tenth of the pixels are below, and not with a 10,000th of the largest

    def open(self, choice, more="", zoom=ZOOM, afresh=True):
        query = "&".join(filter(None, (choice.query(), more)))
        address = f"#{self.name}/{zoom}/{self.lat:.6f}/{self.lon:.6f}" + (f"?{query}" if query else "")
        if afresh:
            self.chrome.open("about:blank")
            self.chrome.open(self.url + address)
        else:
            self.chrome.js(f"location.hash = {json.dumps(address)}; 0")
            # The page writes conditions in the order of the columns, and each name in one way.
            parts = lambda query: f"decodeURIComponent(decodeURIComponent({query})).replace('where=', '').split(/[;&]/).filter(Boolean).sort().join()"
            self.chrome.wait(f"{parts('state.values.query')} === {parts(json.dumps(choice.query().replace('&sum=1', '')))} && state.values.sum === {json.dumps(choice.add)}")
        self.chrome.wait(SETTLED)

    def text(self, name):
        return self.chrome.js(f"document.getElementById({name!r}).textContent")

    def is_number(self, text, exact, digits, what):
        """The text says this number, rounded to so many digits, halves away from zero"""
        exact = Fraction(exact) * 10 ** digits
        units = math.floor(abs(exact) + Fraction(1, 2))
        want = f"{'-' if exact < 0 and units else ''}{units // 10 ** digits:,}" + (f".{units % 10 ** digits:0{digits}d}" if digits else "")
        assert text == want, (what, text, want, float(exact))
        self.halves += (exact * 2).denominator == 1 and exact.denominator == 2

    def says(self, text, choice, pair, what):
        """`text` is what the page says of so many points with this total: "45 points", "average speed 10.32 · 45 points" """
        points = f"{pair[0]:,} point{'' if pair[0] == 1 else 's'}"
        if not choice.of:
            assert text == points, (what, text, points)
            return
        assert text.startswith(choice.title + " ") and text.endswith(" · " + points), (what, text, choice.title, points)
        self.amount(text[len(choice.title) + 1:-len(points) - 3], choice, pair, what)

    def amount(self, text, choice, pair, what):
        if pair[0] and choice.of and abs(pair[1]) > 2 ** 51:  # the page doesn't promise the last digits
            exact = choice.amount(*pair) / choice.unit
            assert re.fullmatch(r"≈ -?[\d,.]+", text) and abs(Fraction(text[2:].replace(",", "")) - exact) <= abs(exact) / 10 ** 13, (what, text, float(exact))
        elif pair[0]:
            self.is_number(text, choice.amount(*pair) / choice.unit, choice.digits, what)
        else:
            assert text == ("–" if choice.of and not choice.add else f"{0:.{choice.digits}f}"), (what, text)

    def on_screen(self, pixels, zoom):
        """The points and their total in the pixels on the screen, each once even if the world repeats there"""
        left, top, right, bottom = view(self.chrome)
        across = 256 << zoom
        width = min(right - left, across)
        return add_up(one for (x, y), one in pixels.items() if (x - left) % across < width and top <= y < bottom)

    def check(self, choice, window=ALL, before=None, stops=painting.PALETTES["heat"], least=1, top_share=1.0, hover=0):
        """The map, the legend and the numbers beside it are those of this choice and time (before: compared with that one)."""
        chrome, what = self.chrome, (choice.query(), window, before, least)
        chrome.wait(SETTLED)
        zoom = chrome.js("map.getZoom()")
        now, then = self.harbor.pixels(zoom, choice, window), self.harbor.pixels(zoom, choice, before) if before else None
        tiles = [tuple(map(int, key.split("/")[1:])) for key in chrome.js("collectCurrentTiles(map.getZoom()).map(({tileKey}) => tileKey)")]
        low, top = scale(choice, now, then, tiles, least)
        if choice.add:
            self.begins.add(low > top / 10000)
        if top_share < 1:
            top = low + (top - low) * top_share if choice.of and not choice.add else max(math.floor(low * (top / low) ** top_share + 0.5), low)
        page = chrome.js("committedScale()")
        assert all(math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9) for a, b in zip(page, (low, top))), (what, page, (low, top))
        numbers, filled = shown(choice, now, then, least if choice.of else 1), 0
        for key, text in chrome.js(painting.PAINTED).items():
            _, x, y = map(int, key.split("/"))
            got, want = base64.b64decode(text), bytearray(262144)
            for px, py in set(now) | set(then or {}):
                if px >> 8 != x or py >> 8 != y:
                    continue
                at = 4 * ((py & 255) * 256 + (px & 255))
                b, a = now.get((px, py), (0, 0))[0], (then or {}).get((px, py), (0, 0))[0]
                if (px, py) not in numbers if choice.of else abs(b - a) < least:
                    right = {(0, 0, 0, 0)}
                elif choice.of:
                    right = colors(choice, numbers[px, py], low, top, bool(before), stops)
                else:
                    right = {tuple(painting.v23.expected_diff_rgba(a, b, round(top)) if before else tile_rules.color(b, round(top), stops))}
                mine = tuple(got[at:at + 4])
                assert mine in right, (what, key, (px & 255, py & 255), mine, right, now.get((px, py)), (then or {}).get((px, py)))
                want[at:at + 4] = mine
                filled += mine[3] > 0
            assert got == want, (what, key, "a pixel without points has a color")
        assert filled, what
        self.filled += filled
        # What the page says of the points on the screen
        pair = self.on_screen(now, zoom)
        assert self.text("in-view") == f"{pair[0]:,}", (what, self.text("in-view"), pair)
        assert chrome.js("[$('in-view-of-row').hidden, $('in-view-label').textContent]") == [not choice.of, (f"Points with {choice.of}" if choice.of else "Points on screen") + (" (B)" if before else "")], what
        if choice.of:
            assert self.text("in-view-of-label").lower() == choice.title + (" (b)" if before else ""), what
            self.amount(self.text("in-view-of"), choice, pair, what)
        self.finding(choice, pair, bool(before), what)
        self.legend(choice, low, top, bool(before), what)
        self.hover(choice, zoom, now, then, hover, what)
        return pair

    def finding(self, choice, pair, compared, what):
        """The line on top of the page: the points in view, their average or sum, and which points they are"""
        said, only = self.text("insight-line"), dict(one.split(":", 1) for one in choice.where.split(";")) if choice.where else {}
        if compared:
            assert said.endswith("Red = more, Blue = less" if choice.of else "Red = surge, Blue = drop"), (what, said)
            return
        parts = said.split(" · ")
        assert parts[0].startswith(self.chrome.js(f"fmtCompact({pair[0]})") + (f" with {choice.of}" if choice.of else "") + " in view ("), (what, said, pair)
        assert (parts[1:] + [""])[0].startswith(choice.title + " ") == bool(choice.of) and ("average " in said or "sum of " in said) == bool(choice.of), (what, said)
        if choice.of:
            self.amount(parts[1][len(choice.title) + 1:], choice, pair, (what, said))
        for column in ("speed", "kind", "depth"):
            told, items = [part for part in parts if part.startswith(f"{column}: ")], [unquote(item) or "none" for item in only.get(column, "").split(",")]
            assert len(told) == (column in only), (what, said, column)
            for part in told:  # in the order in which they were chosen
                assert len(part) == len(f"{column}: {', '.join(items)}") and all(item in part for item in items), (what, part, items)

    def legend(self, choice, low, top, compared, what):
        title, least, middle, most = map(self.text, ("legend-title", "legend-min", "legend-mid", "legend-max"))
        if not choice.of:
            assert title == ("CHANGE (B − A PER PIXEL)" if compared else "POINTS PER PIXEL"), (what, title)
            return
        assert title == choice.title.upper() + (" (B − A)" if compared else " PER PIXEL" if choice.add else ""), (what, title)
        short = lambda text: float(text.replace(",", "")) * choice.unit
        near = lambda text, exact: math.isclose(short(text), exact, rel_tol=1e-9, abs_tol=0.051)  # one digit more than the column has
        if compared:
            assert least[0] == "-" and most[0] == "+" and middle == "0" and near(least[1:], top) and near(most[1:], top), (what, least, middle, most, top)
            return
        assert least.startswith("≤ ") and near(least[2:], low), (what, least, low)
        assert most.startswith("" if choice.add else "≥ ") and near(most.removeprefix("≥ "), top), (what, most, top)
        assert near(middle, (low + top) / 2) if not choice.add else (near(middle, math.sqrt(low * top)) if top >= 100 * low else not middle), (what, middle, low, top)

    def hover(self, choice, zoom, now, then, times, what):
        """What the page says of the pixel under the mouse"""
        left, top, right, bottom = view(self.chrome)
        free = lambda places: [(x, y) for x, y in places if left + 330 <= x < right - 310 and top + 240 <= y < bottom - 190]  # no panel lies there
        places = free(set(now) & set(then) if then else now)
        for x, y in self.rng.sample(sorted(places), min(times, len(places))) + ([(left + 401, top + 333)] if times else []):
            self.chrome.mouse("mouseMoved", x - left, y - top)
            text, pair = self.text("hover"), now.get((x, y), (0, 0))
            if then is None:
                if pair[0] or not choice.of:
                    self.says(text, choice, pair, (what, x, y))
                else:
                    assert text == "–", (what, x, y, text)
                continue
            other = then.get((x, y), (0, 0))
            if not choice.of:
                assert text == f"{other[0]:,} → {pair[0]:,} ({'+' if pair[0] >= other[0] else ''}{pair[0] - other[0]:,})", (what, x, y, text)
            elif pair[0] or other[0]:
                was, said, change = re.fullmatch(re.escape(choice.title) + r" (\S+) → (\S+) \((\S+)\)", text).groups()
                self.amount(was, choice, other, (what, x, y))
                self.amount(said, choice, pair, (what, x, y))
                if (pair[0] and other[0]) or choice.add:
                    grown = (choice.amount(*pair) if pair[0] else 0) - (choice.amount(*other) if other[0] else 0)
                    assert change.startswith("+") == (grown >= 0), (what, x, y, text)
                    self.is_number(change.removeprefix("+"), grown / choice.unit, choice.digits, (what, x, y))

    def problems(self):
        return painting.problems(self.chrome)


def choices(rng, harbor, n):
    """Averages and sums of both columns of numbers, or only the points themselves, under conditions of every kind"""
    out = [Choice("speed"), Choice("speed", add=True), Choice("depth"), Choice(where="kind:Tanker,Cargo", meets=lambda s: s.kind in ("Tanker", "Cargo"))]
    while len(out) < n:
        where, meets = values.some_conditions(rng, harbor.all)
        of, add = rng.choice((("speed", False), ("speed", True), ("depth", False), ("", False)))
        choice = Choice(of, add, where, meets)
        if len(harbor.pixels(ZOOM, choice)) > 60:  # enough to look at
            out.append(choice)
    return out


def test_averages_sums_and_filters_have_their_colors():
    """catches: a pixel with the average of other points, or of those that have no number, too; a sum or an average on the wrong scale; colors that stay when the choice, the palette or the time changes; a number on the page that is about other points than the map (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(50)
        data = harbor.build(pathlib.Path(tmp))
        rng = random.Random(8)
        several = choices(rng, harbor, 20)
        # Few points on each pixel, so that no pixel has 10,000 times as much as most of the others
        several += 2 * [Choice("speed", True, "speed:5..;depth:400..", lambda s: s.speed is not None and s.speed >= 5 and s.depth is not None and s.depth >= 400)]

        def job(webgl):
            with browser.Browser(1200, 800, webgl=webgl) as chrome:
                look = Look(chrome, server, harbor)
                for i, choice in enumerate(several[webgl != "none"::2]):
                    stops = list(painting.PALETTES)[i % 4]
                    window = [ALL, painting.window(5, 30), painting.window(12, 12), ALL][i % 4]
                    zoom = [ZOOM, ZOOM, 2, ZOOM - 1][i // 2 % 4]
                    more = f"palette={stops}" + (f"&t0={window[0]}&t1={window[1]}" if window != ALL else "")
                    look.open(choice, more, zoom=zoom, afresh=i % 2 == 0)
                    look.check(choice, window, stops=painting.PALETTES[stops], hover=6)
                    if i % 2 == 0:
                        chrome.js(STRANGE + "; 0")  # for the next choice, which comes without a new page
                    else:
                        assert chrome.js("strange") == [], (choice.query(), chrome.js("strange"))
                assert look.filled > 3000 and look.begins == {False, True} and not look.problems(), (look.filled, look.begins, look.problems())

        with painting.step28.Server(data) as server:
            painting.side_by_side(job, "none", "software")


def test_two_times_of_a_choice_compared():
    """catches: an average's change where one of the times has no points; a sum's change without the pixels that are new; the two times swapped; the difference of two averages worked out from the totals (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(51)
        data = harbor.build(pathlib.Path(tmp))
        rng = random.Random(9)
        with painting.step28.Server(data) as server, browser.Browser(1200, 800) as chrome:
            look = Look(chrome, server, harbor)
            a, b = painting.window(0, 14), painting.window(20, 39)
            for i, choice in enumerate(choices(rng, harbor, 9)):
                look.open(choice, f"t0={a[0]}&t1={a[1]}&t0b={b[0]}&t1b={b[1]}", afresh=i == 0)
                look.check(choice, b, before=a, hover=9)
                if i % 3 == 0:
                    slide(chrome, "paint-least", 2)  # 3 points
                    look.check(choice, b, before=a, least=3)
                    slide(chrome, "paint-least", 0)
                chrome.click("#cmp-swap")
                look.check(choice, a, before=b, hover=2)
            assert look.filled > 3000 and look.halves > 3 and not look.problems(), (look.filled, look.halves, look.problems())


def test_the_panel_chooses_what_is_shown():
    """catches: a control that does nothing or something else; a condition that is lost when the next one is chosen; a range that makes no sense and is asked for all the same; a list of names that counts other points than those on the screen, or that hides what the ticked names keep out; colors that don't follow the sliders (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(52)
        data = harbor.build(pathlib.Path(tmp))
        plain = painting.step28.build_from_rows(pathlib.Path(tmp), "plain", [r[:3] for r in harbor.rows], step=STEP)
        rides, other = pathlib.Path(tmp) / "rides.csv", pathlib.Path(tmp) / "rides.gpt2"
        rides.write_text("lon,lat,time,fare,paid\n" + "".join(f"{lon!r},{lat!r},{at},{i % 90}.25,{'cash' if i % 3 else 'card'}\n" for i, (lon, lat, at, *_) in enumerate(harbor.rows[:500])))
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "fare=fare:2:0..500", "--category", "paid=paid", "-o", rides.with_suffix(".pts"), rides)
        run("build", "--time-step", STEP, "-o", other, rides.with_suffix(".pts"))
        with painting.step28.Server(data, plain, other) as server, browser.Browser(1200, 800) as chrome:
            look = Look(chrome, server, harbor)
            look.open(Choice())
            js = chrome.js

            def write(column, text):
                js(f"""(() => {{ const field = [...$("values-only").children].find((el) => el.column.name === {json.dumps(column)}).querySelector("input");
                    field.value = {json.dumps(text)}; field.dispatchEvent(new Event("change", {{bubbles: true}})); }})()""")

            def names():
                """[(what stands for the name in an address, ticked, its label, what is said of it)] of the open list"""
                chrome.wait("!document.querySelector('.names .hs-list.old') && document.querySelectorAll('.names .hs-item').length > 0")
                return js("[...document.querySelectorAll('.names .hs-item')].map((row) => [row.firstChild.value, row.firstChild.checked, row.children[1].textContent, row.children[2].textContent, row.title])")

            def check_names(choice, others, ticked, window=ALL):
                """The list says of each name what it would bring: `others` are the conditions of the other columns"""
                groups, zoom = collections.defaultdict(list), js("map.getZoom()")
                left, top, right, bottom = view(chrome)
                for s in harbor.all:
                    if window[0] <= s.time <= window[1] and others(s) and left <= s.x >> 24 - zoom < right and top <= s.y >> 24 - zoom < bottom:
                        groups[s.kind].append(getattr(s, choice.of) if choice.of else 0)
                rows = names()
                assert len(rows) == len(groups), (len(rows), len(groups))
                counts = []
                for item, checked, label, number, title in rows:
                    name = label if label != "no kind" else None
                    have = [v for v in groups.pop(name) if v is not None]
                    pair = len(have), int(sum(have) * choice.unit)
                    counts.append(pair[0])
                    assert checked == (name in ticked) and (item == "") == (name is None), (item, checked, label)
                    assert title.startswith(f"{label}: "), title
                    look.says(title[len(label) + 2:], choice, pair, ("list", label))
                    assert number.endswith(js(f"fmtCompact({pair[0]})")) and (" · " in number) == bool(choice.of), (label, number)
                names_only = [n for n, (item, *_) in zip(counts, rows) if item]  # those without a name come last
                assert not groups and names_only == sorted(names_only, reverse=True) == counts[: len(names_only)], (groups, counts)

            def tick(label):
                js(f"[...document.querySelectorAll('.names .hs-item')].find((row) => row.children[1].textContent === {json.dumps(label)}).firstChild.click(); 0")

            assert js("[$('values-section').hidden, $('values-clear').hidden, [...$('values-of').options].map((o) => o.text), [...$('values-only').children].map((el) => el.column.name)]") == [
                False, True, ["Number of points", "Average speed", "Average depth", "Sum of speed"], ["speed", "kind", "depth"]]  # depths are below 0, too: they have no sum on a log scale
            slide(chrome, "values-of", "speed")
            look.check(Choice("speed"), hover=2)
            assert js("location.hash").endswith("?of=speed") and not js("$('values-clear').hidden")
            js("document.querySelector('.names').open = true; 0")
            check_names(Choice("speed"), lambda s: True, [])
            # One condition after the other
            write("depth", " -20 .. 7.5, 400..")
            deep = lambda s: s.depth is not None and (-20 <= s.depth <= 7 or s.depth >= 400)
            look.check(Choice("speed", where="depth:-20..7.5,400..", meets=deep), hover=2)
            check_names(Choice("speed"), deep, [])
            tick("a, b")
            some = Choice("speed", where="kind:a%2C b;depth:-20..7.5,400..", meets=lambda s: deep(s) and s.kind == "a, b")
            look.check(some)
            check_names(Choice("speed"), deep, ["a, b"])  # not only the one that is ticked
            tick("any")
            tick("no kind")
            some = Choice("speed", where="kind:a%2C b,%61ny,;depth:-20..7.5,400..", meets=lambda s: deep(s) and s.kind in ("a, b", "any", None))
            look.check(some, hover=2)
            check_names(Choice("speed"), deep, ["a, b", "any", None])
            assert js("[...$('values-only').children].map((el) => el.querySelector('b') ? el.querySelector('b').textContent : el.querySelector('input').value)")[2] == "-20..7.5, 400.."
            slide(chrome, "values-of", "speed sum")
            some = Choice("speed", True, some.where, some.meets)
            look.check(some)
            check_names(Choice("speed", True), deep, ["a, b", "any", None])
            slide(chrome, "values-of", "")
            some = Choice("", False, some.where, some.meets)
            look.check(some)
            for name in ("a, b", "any", "no kind"):
                tick(name)
                names()
            look.check(Choice(where="depth:-20..7.5,400..", meets=deep))
            # Ranges that can't be: the field says so, and the choice stays.
            for wrong in ("5..3", "abc", "1..2..3", "..", "7,x", "1e3", "--5"):
                before = js("state.values.query")
                write("speed", wrong)
                right = wrong == ".."  # any number at all
                assert js("[document.querySelector('#values-only input.invalid') !== null, state.values.query]")[0] == (not right), wrong
                assert right or js("state.values.query") == before, wrong
            write("speed", "none")
            look.check(Choice(where="speed:;depth:-20..7.5,400..", meets=lambda s: deep(s) and s.speed is None))
            write("speed", "any")
            look.check(Choice(where="speed:any;depth:-20..7.5,400..", meets=lambda s: deep(s) and s.speed is not None))
            write("speed", "0")
            write("depth", "")
            look.check(Choice(where="speed:0", meets=lambda s: s.speed == 0))
            # The sliders of the legend
            write("speed", "")
            slide(chrome, "values-of", "speed")
            slide(chrome, "palette", "viridis")
            slide(chrome, "paint-least", 1)
            look.check(Choice("speed"), stops=painting.PALETTES["viridis"], least=2)
            slide(chrome, "paint-top", 60)
            look.check(Choice("speed"), stops=painting.PALETTES["viridis"], least=2, top_share=0.6)
            slide(chrome, "values-of", "speed sum")
            look.check(Choice("speed", True), stops=painting.PALETTES["viridis"], least=2, top_share=0.6)
            slide(chrome, "paint-top", 100)
            slide(chrome, "paint-least", 0)
            slide(chrome, "palette", "heat")
            # Another time, then nothing chosen any more: the page is as it was.
            painting.time_window(chrome, 5, 30)
            look.check(Choice("speed", True), painting.window(5, 30), hover=2)
            check_names(Choice("speed", True), lambda s: True, [], painting.window(5, 30))
            # Pixels with fewer points are hidden, and the colors go by those that are left.
            write("speed", "5..")
            write("depth", "400..")
            some = Choice("speed", True, "speed:5..;depth:400..", lambda s: s.speed is not None and s.speed >= 5 and s.depth is not None and s.depth >= 400)
            look.check(some, painting.window(5, 30))
            low = js("committedScale()")[0]
            slide(chrome, "paint-least", 2)
            look.check(some, painting.window(5, 30), least=3)
            assert js("committedScale()")[0] > low, (low, js("committedScale()"))
            slide(chrome, "paint-least", 0)
            chrome.click("#values-clear")
            chrome.wait(SETTLED + " && !state.values.on && !state.committedValues.on")
            assert js("[$('values-of').value, $('values-clear').hidden, location.hash.includes('of='), $('in-view-of-row').hidden, $('legend-title').textContent]") == ["", True, False, True, "POINTS PER PIXEL"]
            count = look.on_screen(harbor.pixels(ZOOM, Choice(), painting.window(5, 30)), ZOOM)[0]
            assert look.text("in-view") == f"{count:,}"
            top = max(n for n, _ in harbor.pixels(ZOOM, Choice()).values())
            now = {at: n for at, (n, _) in harbor.pixels(ZOOM, Choice(), painting.window(5, 30)).items()}
            for key, text in js(painting.PAINTED).items():
                painting.compare_tile(base64.b64decode(text), ZOOM, key, now, None, lambda n, _: painting.shade(painting.PALETTES["heat"], n, top))
            # Data without values have no such section, and forget the choice.
            slide(chrome, "values-of", "speed")
            chrome.click('#switch button[data-id="plain"]')
            chrome.wait("state.current.id === 'plain' && " + SETTLED)
            assert js("[$('values-section').hidden, state.values.on, location.hash.includes('of='), $('in-view-of-row').hidden]") == [True, False, False, True]
            # Others have their own columns.
            for name, items, said in (("rides", ["Number of points", "Average fare", "Sum of fare"], ["fare", "paid"]), ("ships", ["Number of points", "Average speed", "Average depth", "Sum of speed"], ["speed", "kind", "depth"])):
                chrome.click(f'#switch button[data-id="{name}"]')
                chrome.wait(f"state.current.id === '{name}' && " + SETTLED)
                assert js("[$('values-section').hidden, [...$('values-of').options].map((o) => o.text), [...$('values-only').children].map((el) => el.column.name)]") == [False, items, said], name
            assert not look.problems(), look.problems()


LINES = """{ // window.line: the corners of the last line that was drawn over the chart of time
    const {beginPath, lineTo, stroke} = CanvasRenderingContext2D.prototype;
    let path = [];
    window.line = [];
    CanvasRenderingContext2D.prototype.beginPath = function () { path = []; return beginPath.call(this); };
    CanvasRenderingContext2D.prototype.lineTo = function (x, y) { path.push([x, y]); return lineTo.call(this, x, y); };
    CanvasRenderingContext2D.prototype.stroke = function (...more) { if (this.canvas.id === "time-spark") line = path; return stroke.apply(this, more); };
}"""


def in_box(area):
    """Whether a ship is in the box "bbox=west,south,east,north" """
    west, south, east, north = map(float, area.split("=")[1].split(","))
    x0, x1, y0, y1 = rules.world_x_point(west), rules.world_x_point(east), rules.world_y(north), rules.world_y(south)
    return lambda s: x0 <= s.x <= x1 and y0 <= s.y <= y1


def of_ships(choice, ships):
    """(points, their total)"""
    return add_up((1, int(number * choice.unit)) for s in ships if choice.meets(s) for number in [getattr(s, choice.of) if choice.of else 0] if number is not None)


def test_the_timeline_a_box_and_its_export_are_about_the_choice():
    """catches: a chart over time, a box, an area or an export with all points beside a map of some; a line of averages that falls where they rise; the average of two areas taken for that of one; two areas compared by their points although a sum is shown (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(53)
        data = harbor.build(pathlib.Path(tmp))
        fast = lambda s: s.speed is not None and s.speed >= 10
        with values.Served(data) as server, browser.Browser(1200, 800) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=LINES)
            look, js = Look(chrome, server, harbor), chrome.js

            def timeline(choice, which, inside):
                """The chart holds the ships of all times that are inside"""
                chrome.wait(f"!!state.{which} && !!state.{which}.said && state.{which}.said[0].by === state.values")
                h = js(f"(({{t_epoch, bin_seconds, counts, said}}) => [t_epoch, bin_seconds, counts, said.map(({{count, sum}}) => [count, sum])])(state.{which})")
                bins = collections.defaultdict(list)
                for s in harbor.all:
                    if inside(s):
                        bins[(s.time - h[0]) // h[1]].append(s)
                want = [of_ships(choice, bins[i]) for i in range(len(h[2]))]
                assert [tuple(one) for one in h[3]] == want and sum(n for n, _ in want) > 100, (which, choice.query(), h[3][:9], want[:9])
                assert all(math.isclose(a, total / choice.unit if choice.add else n) for a, (n, total) in zip(h[2], want)), (which, choice.query())
                return [one for one in want if one[0]]

            def in_view(ships):
                left, top, right, bottom = view(chrome)
                return lambda s: left <= s.x >> 12 < right and top <= s.y >> 12 < bottom

            def place(px, py):  # a pixel of the map as "longitude,latitude"
                lon, lat = painting.step28.tile_center_lonlat(ZOOM, (painting.REF[0] + px) / 256, (painting.REF[1] + py) / 256)
                return f"{lon:.6f},{lat:.6f}"

            def late(meta):
                """Charts that take long are announced, those that come at once aren't, and no word of it stays when they are here or nobody wants them any more"""
                said = "$('time-meta').textContent"
                js("window.quick = fetch; window.asked = []; window.fetch = (path, options) => String(path).includes('every=') ? new Promise((done, failed) => { "
                   "asked.push(() => done(quick(path, options))); options.signal.addEventListener('abort', () => failed(options.signal.reason)); }) : quick(path, options); 0")
                js("window.began = performance.now(); loadBoxHistogram(boxesOf(boxBounds)); 0")
                time.sleep(0.4)
                text, after = js(f"[{said}, performance.now() - began]")
                assert text == meta or after >= 700, "not at once"  # a busy machine may look too late for that
                chrome.wait(f"{said} === 'Working out the chart…'")
                js("loadHistogram(); 0")
                chrome.wait("lateCharts === 2")
                js("window.was = state.boxHist; asked.shift()(); 0")
                chrome.wait("lateCharts === 1 && state.boxHist !== was")
                assert js(said) == "Working out the chart…", "the other chart isn't here yet"
                js("asked.shift()(); 0")
                chrome.wait(f"{said} === {json.dumps(meta)}")
                js("loadBoxHistogram(boxesOf(boxBounds)); 0")
                chrome.wait(f"{said} === 'Working out the chart…'")
                js("loadBoxHistogram(null); 0")
                chrome.wait(f"{said}.startsWith('Average ') && {said} !== {json.dumps(meta)}")
                js("window.fetch = quick; loadBoxHistogram(boxesOf(boxBounds)); 0")
                chrome.wait(f"{said} === {json.dumps(meta)}")
                assert js("[1, 60, 1800, 5400, 76800, 86400, 90061, 31536000].map(formatStep)") == ["1s", "1m", "30m", "1h 30m", "21h 20m", "1d", "1d 1h 1m 1s", "365d"]

            box, seen = f"box={place(-230.5, 170.5)},{place(180.5, -160.5)}", 0
            for choice in (Choice("speed"), Choice("speed", True, "speed:10..", fast), Choice(where="kind:Cargo", meets=lambda s: s.kind == "Cargo"), Choice("depth", where="speed:10..", meets=fast),
                           Choice("speed", where="speed:,10..", meets=lambda s: s.speed is None or fast(s))):  # the ships without a speed are chosen, but have none to be shown
                look.open(choice, box)
                look.check(choice)
                everywhere = timeline(choice, "hist", in_view(harbor.all))
                boxes = js("boxesOf(boxBounds)")
                assert len(boxes) == 1, boxes
                here = in_box(boxes[0])
                there = timeline(choice, "boxHist", here)
                line, meta = js("line"), look.text("time-meta")
                if choice.of and not choice.add:  # the line is that of the box, from the lowest average to the highest
                    amounts = [total / n for n, total in there]
                    heights = [y for _, (_, y) in sorted(zip(amounts, line))]
                    assert len(line) == len(there) and [x for x, _ in line] == sorted(x for x, _ in line), (len(line), len(there))
                    assert all(a >= b - 1e-6 for a, b in zip(heights, heights[1:])) and heights[0] - heights[-1] > 10, heights
                    low, high = re.fullmatch(rf"Average {choice.of} per 10m: (\S+) to (\S+)", meta).groups()
                    look.is_number(low, min(Fraction(t, n) for n, t in there) / choice.unit, choice.digits, meta)
                    look.is_number(high, max(Fraction(t, n) for n, t in there) / choice.unit, choice.digits, meta)
                else:
                    assert not line and meta.startswith("Peak: ") and ("(sum " in meta) == choice.add, (line, meta)
                assert everywhere != there
                # Under the mouse the chart tells one of its bars.
                spot = js("(({left, top, width, height}) => [left + width * 0.4, top + height / 2])($('time-spark-wrap').getBoundingClientRect())")
                chrome.mouse("mouseMoved", *spot)
                one, text = js("[(({count, sum}) => [count, sum])(state.boxHist.said[sparkHoverBin]), $('time-meta').textContent]")
                look.says(re.fullmatch(r"(.*) in box · .+ – .+", text).group(1), choice, one, text)
                chrome.mouse("mouseMoved", 600, 300)
                if not seen:
                    late(meta)
                # The box, and the rows that its export gives
                inside = [s for s in harbor.all if here(s) and choice.meets(s) and (not choice.of or getattr(s, choice.of) is not None)]
                pair = of_ships(choice, inside)
                look.says(look.text("box-count"), choice, pair, "box")
                assert js("$('export-time').nextSibling.textContent") == " Include times (UTC) and values"
                js("$('export-time').click(); 0")
                assert js("$('box-copy').dataset.url === $('export').getAttribute('href')")
                table = list(csv.reader(io.StringIO(server.get(js("$('export').getAttribute('href')"))[1].decode())))
                told = lambda v, digits: "" if v is None else f"{v:.{digits}f}"
                want = sorted([values.http.fmt_utc(s.time), told(s.speed, 1), s.kind or "", told(s.depth, 0)] for s in inside)
                assert table[0] == ["lon", "lat", "time_utc", "speed", "kind", "depth"] and sorted(row[2:] for row in table[1:]) == want and len(want) > 60, (choice.query(), table[:3], want[:2], len(want))
                # Pinned as Area A, and compared with another box
                chrome.click("#box-pin-a")
                chrome.click("#box-tool")
                chrome.drag((470, 300), (700, 560))
                chrome.wait("boxBounds && lastBoxWinKey === areaWindowKey() && !$('ab-body').textContent.includes('updating')")
                other = of_ships(choice, filter(in_box(js("boxesOf(boxBounds)")[0]), harbor.all))
                look.says(look.text("box-count"), choice, other, "second box")
                lines = js("$('ab-body').textContent").split("\n")
                for label, line, (n, total) in zip("AB", lines, (pair, other)):
                    if choice.of:
                        amount, points = re.fullmatch(rf"{label}: (\S+) {choice.title} · (\S+) pts · \S+ km²", line).groups()
                        look.amount(amount, choice, (n, total), line)
                    else:
                        points = re.fullmatch(rf"{label}: (\S+) pts · \S+ km² · \S+/km²", line).group(1)
                    assert points == f"{n:,}", (line, n)
                if choice.of:
                    a, b = choice.amount(*pair) / choice.unit, choice.amount(*other) / choice.unit
                    more = "A" if a > b else "B"
                    if choice.add:
                        times = re.fullmatch(rf"The {choice.title} is (\S+)× as large in Area {more}\.", lines[2]).group(1)
                        assert abs(float(times.replace(",", "")) - max(a / b, b / a)) < 0.06, (lines, float(a), float(b))
                    else:
                        look.is_number(re.fullmatch(rf"The {choice.title} is (\S+) higher in Area {more}\.", lines[2]).group(1), abs(a - b), choice.digits, lines)
                    seen += 1
                # Another choice counts both again.
                slide(chrome, "values-of", "")
                again = Choice("", False, choice.where, choice.meets)
                chrome.wait("lastBoxWinKey === areaWindowKey() && state.areaA.status === 'ok' && state.areaA.winKey === lastBoxWinKey")
                first = of_ships(again, filter(here, harbor.all))[0]
                assert js("$('ab-body').textContent").startswith(f"A: {first:,} pts · "), (js("$('ab-body').textContent"), first)
            assert seen == 4
            # Two times of the box
            a, b = painting.window(0, 14), painting.window(20, 39)
            for choice in (Choice("speed"), Choice("speed", True, "speed:10..", fast)):
                look.open(choice, f"{box}&t0={a[0]}&t1={a[1]}&t0b={b[0]}&t1b={b[1]}")
                chrome.wait("!$('box-diff').hidden")
                was, now = [of_ships(choice, (s for s in harbor.all if here(s) and w[0] <= s.time <= w[1])) for w in (a, b)]
                said = re.fullmatch(r"A → B: (\S+) → (\S+) \(([+-]\S+) \(([+-]\S+)%\)\)", look.text("box-diff")).groups()
                x, y = choice.amount(*was) / choice.unit, choice.amount(*now) / choice.unit
                look.is_number(said[0], x, choice.digits, said)
                look.is_number(said[1], y, choice.digits, said)
                look.is_number(said[2].lstrip("+"), y - x, choice.digits, said)
                assert abs(float(said[3]) - float((y - x) / x * 100)) < 0.051, (said, float(x), float(y))
            assert not look.problems(), look.problems()


def test_a_chart_that_is_too_much_work_says_so():
    """catches: a chart that is missing without a word, words about a missing chart beside one that is there, or a reason that stays when the chart has come (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(59)
        with values.Served(harbor.build(pathlib.Path(tmp))) as server, browser.Browser(1200, 800) as chrome:
            look, js = Look(chrome, server, harbor), chrome.js
            look.open(Choice("speed"))
            chrome.wait("!!state.hist")
            # The server is real, but refuses the charts of the view or of the box as if they were too much work.
            js("""window.quick = fetch; window.refused = ""; window.fetch = (path, options) => {
                const which = !String(path).includes("every=") ? "none" : boxBounds && String(path).includes(boxesOf(boxBounds)[0]) ? "area" : "view";
                if (refused.includes(which + " broken")) return Promise.reject(new TypeError("no network"));
                return refused.includes(which) ? Promise.resolve(new Response("422 that is too much work for one question: ask for a smaller area", {status: 422})) : quick(path, options); }; 0""")
            why = "that is too much work for one question: ask for a smaller area"
            chrome.click("#box-tool")
            chrome.drag((470, 300), (700, 560))
            chrome.wait("!!state.boxHist")
            shown = "[!!state.hist, !!state.boxHist, $('time-scope').textContent, $('time-meta').textContent.replace(/^(Average speed) per .*/, '$1')]"
            chart = "Average speed"
            for refused, want in (("view", [False, True, "BOX", chart]), ("area", [True, False, "VIEW", f"No chart of the selected area: {why}"]),
                                  ("area broken", [True, False, "VIEW", chart]),  # another failure isn't a refusal
                                  ("view area", [False, False, "VIEW", f"No chart of the selected area: {why}"]), ("", [True, True, "BOX + VIEW", chart])):
                js(f"refused = {json.dumps(refused)}; loadHistogram(); loadBoxHistogram(boxesOf(boxBounds)); 0")
                chrome.wait(f"JSON.stringify({shown}) === JSON.stringify({json.dumps(want)})")
            js("refused = 'view area'; loadHistogram(); loadBoxHistogram(boxesOf(boxBounds)); 0")
            chrome.wait("!!state.noBoxHist && !!state.noHist")
            js("clearBox(); 0")  # the box is gone, and what was said of it
            chrome.wait(f"JSON.stringify({shown}) === JSON.stringify({json.dumps([False, False, 'VIEW', f'No chart: {why}'])})")
            js("refused = 'view broken'; loadHistogram(); 0")
            chrome.wait("!state.hist && /^\\d+ intervals · 10m step$/.test($('time-meta').textContent)")
            js("refused = ''; loadHistogram(); 0")
            chrome.wait(f"JSON.stringify({shown}) === JSON.stringify({json.dumps([True, False, 'VIEW', chart])})")
            # North of the pole there is nothing to be charted. What was there is gone, and the box keeps its chart.
            chrome.click("#box-tool")
            chrome.drag((470, 300), (700, 560))
            chrome.wait(f"JSON.stringify({shown}) === JSON.stringify({json.dumps([True, True, 'BOX + VIEW', chart])})")
            js("map.panBy([0, -5e5], {animate: false}); map.panBy([0, -450], {animate: false}); 0")  # Leaflet stops the first one at the pole
            chrome.wait(f"JSON.stringify({shown}) === JSON.stringify({json.dumps([False, True, 'BOX', chart])})")
            assert not look.problems(), look.problems()


def test_a_choice_that_no_point_meets():
    """catches: "NaN" or "Infinity" on a page about no points at all; colors that stay when the points are gone; a change from nothing that has a percentage (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor, late = Harbor(60), painting.window(20, 39)
        lon, lat = painting.step28.tile_center_lonlat(ZOOM, painting.REF[0] / 256, painting.REF[1] / 256)
        west, south, east, north = lon - 0.03, lat - 0.02, lon + 0.03, lat + 0.02
        some = [i for i, (x, y, at, *_) in enumerate(harbor.rows) if west < x < east and south < y < north and late[0] <= at <= late[1]][:5]
        harbor.rows = [(*row[:3], "88.7" if row[3] == "88.8" else row[3], *row[4:]) for row in harbor.rows]  # nobody is as fast as this
        for i in some:  # five ships in the box, all late, that nobody else is like
            harbor.rows[i] = (*harbor.rows[i][:3], "77.7", "Cargo", "-499")
        harbor.all = harbor.ships(STEP, EPOCH)
        rare = lambda s: s.speed == Decimal("77.7") and s.depth == -499
        assert len(some) == 5 == sum(map(rare, harbor.all)) and all(s.speed != Decimal("88.8") for s in harbor.all)
        box, early = f"box={west:.6f},{south:.6f},{east:.6f},{north:.6f}", painting.window(0, 19)
        with values.Served(harbor.build(pathlib.Path(tmp))) as server, browser.Browser(1200, 800) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=LINES)
            look, js = Look(chrome, server, harbor), chrome.js
            for choice, low, top in ((Choice("speed", where="speed:88.8"), 0, 0.5), (Choice("speed", True, "speed:88.8"), 1, 1), (Choice(where="speed:88.8"), 1, 1)):
                look.open(choice, box)
                chrome.wait("$('box-count').textContent !== '…' && !!state.boxHist && !!state.hist")
                assert js("committedScale()") == [low, top], (choice.query(), js("committedScale()"))
                assert not any(any(base64.b64decode(text)) for text in js(painting.PAINTED).values()), choice.query()
                assert look.text("in-view") == "0", look.text("in-view")
                if choice.of:
                    look.amount(look.text("in-view-of"), choice, (0, 0), "in view")
                look.says(look.text("box-count"), choice, (0, 0), "box")
                chrome.mouse("mouseMoved", 601, 433)
                assert look.text("hover") == ("–" if choice.of else "0 points"), look.text("hover")
                assert not js("line") and not any(js("state.hist.counts")) and not any(js("state.boxHist.counts")), js("line")
                chrome.click("#box-pin-a")
                chrome.click("#box-tool")
                chrome.drag((470, 300), (700, 560))
                chrome.wait("boxBounds && lastBoxWinKey === areaWindowKey() && !$('ab-body').textContent.includes('updating')")
                assert look.text("ab-body").endswith("Area A and Area B both have 0 points in this window."), look.text("ab-body")
                said = js("document.body.innerText")
                assert not re.search("NaN|Infinity|undefined|null", said), said
            # Points in one of two times
            for add, a, b, want in ((False, early, late, "– → 77.70 (–)"), (False, late, early, "77.70 → – (–)"), (True, early, late, "0.0 → 388.5 (+388.5)"), (True, late, early, "388.5 → 0.0 (-388.5 (-100.0%))")):
                look.open(Choice("speed", add, "speed:77.7;depth:-499", rare), f"{box}&t0={a[0]}&t1={a[1]}&t0b={b[0]}&t1b={b[1]}")
                chrome.wait("!$('box-diff').hidden")
                assert look.text("box-diff") == "A → B: " + want, (add, look.text("box-diff"), want)
            assert not look.problems(), look.problems()


def test_the_colors_wait_for_the_new_choice():
    """catches: a legend with the numbers of the column or the dataset before, as long as the tiles of the new one are on their way (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(61)
        other = Harbor(63)
        with painting.step28.Server(harbor.build(pathlib.Path(tmp)), other.build(pathlib.Path(tmp), "boats")) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=painting.SLOW)
            look, js = Look(chrome, server, harbor), chrome.js
            look.open(Choice("speed"))
            look.check(Choice("speed"))
            cargo = lambda s: s.kind == "Cargo"
            for choice in (Choice("depth"), Choice("speed", True, "kind:Cargo", cargo), Choice(where="kind:Cargo", meets=cargo)):  # each one needs other tiles
                js(f"wait = () => Infinity; location.hash = {json.dumps(f'#ships/{ZOOM}/{look.lat:.6f}/{look.lon:.6f}?{choice.query()}')}; 0")
                chrome.wait("held.length > 5 && state.committedValues === state.values && state.values.query + (state.values.sum ? '&sum=1' : '') === " + json.dumps("&" + choice.query()))
                assert js("committedScale()") == [1, 1], (choice.query(), js("committedScale()"))
                js("go(); 0")
                look.check(choice)
            # Another dataset, of which the same is asked
            look.open(Choice("speed"), afresh=False)
            look.check(Choice("speed"))
            js(f"wait = () => Infinity; location.hash = {json.dumps(f'#boats/{ZOOM}/{look.lat:.6f}/{look.lon:.6f}?of=speed')}; 0")
            chrome.wait("held.length > 5 && state.current.id === 'boats'")
            assert js("[state.committedValues.query, ...committedScale()]") == ["&of=speed", 1, 1], js("committedScale()")
            js("go(); 0")
            Look(chrome, server, other, "boats").check(Choice("speed"))
            assert not look.problems(), look.problems()


Extreme = collections.namedtuple("Extreme", "x y time same up down tiny")


class Limits(Harbor):
    """One to three ships on each of 300 pixels, with numbers at the limits: three columns are so large that a browser's numbers have no digits behind the point there, the last one has as many of them as a column can have"""
    COLUMNS = {"same": (0, None, None), "up": (0, None, None), "down": (0, None, None), "tiny": (9, None, None)}

    def __init__(self, seed):
        rng, self.rows, self.all, self.known = random.Random(seed), [], [], {}
        for px, py in rng.sample([(x, y) for x in range(-560, 560, 7) for y in range(-390, 390, 7)], 300):
            lon, lat = (float(f"{v:.6f}") for v in painting.step28.tile_center_lonlat(ZOOM, (painting.REF[0] + px + 0.5) / 256, (painting.REF[1] + py + 0.5) / 256))
            more = rng.choice((0, 4))  # the averages and sums are numbers that a browser has, too
            for _ in range(rng.randint(1, 3)):
                at, one = EPOCH + STEP * rng.randrange(BUCKETS), (2 ** 52, 2 ** 52 + more, -2 ** 52 - more, Decimal(rng.randint(0, 20)).scaleb(-9))
                self.rows.append((lon, lat, at, *one))
                self.all.append(Extreme(painting.box_rules.world_x(lon), painting.box_rules.world_y(lat), at, *one))

    def points(self, folder, name):
        path = folder / f"{name}.csv"
        path.write_text("lon,lat,time,same,up,down,tiny\n" + "".join(",".join(f"{v:f}" if isinstance(v, Decimal) else repr(v) for v in row) + "\n" for row in self.rows), encoding="utf-8")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", f"same=same:0:{2 ** 52}..{2 ** 52}", "--value", f"up=up:0:{2 ** 52}..{2 ** 52 + 9}",
            "--value", f"down=down:0:{-2 ** 52 - 9}..{-2 ** 52}", "--value", "tiny=tiny:9:0..2", "-o", path.with_suffix(".pts"), path)
        return path.with_suffix(".pts")


def test_numbers_at_the_limits_have_colors_and_words():
    """catches: a scale from a number to itself, because the next one of a browser's numbers is farther away than a step of the scale: a map without colors, a legend with "NaN"; pixels that vanish when the scale ends where it begins; a number whose last digits a browser can't know, or how much it has changed, shown as if they were right (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp, unittest.mock.patch.dict(values.COLUMNS, Limits.COLUMNS):
        limits = Limits(62)
        with values.Served(limits.build(pathlib.Path(tmp))) as server, browser.Browser(1200, 800) as chrome:
            look, js = Look(chrome, server, limits), chrome.js
            for choice, scaled in ((Choice("same"), [2 ** 52, 2 ** 52 + 4]), (Choice("up"), [2 ** 52, 2 ** 52 + 4]), (Choice("down"), [-2 ** 52 - 4, -2 ** 52]), (Choice("up", True), [2 * 10 ** 15, 2 * 10 ** 16]),
                                   (Choice("tiny"), None), (Choice("tiny", True), None)):
                look.open(choice)
                look.check(choice, hover=5)
                assert scaled is None or js("committedScale()") == scaled, (choice.query(), js("committedScale()"))  # check() doesn't look at the last digits
                said = js("document.body.innerText")
                assert not re.search("NaN|Infinity|undefined|null", said), said
            # Only the lowest hundredth of the scale has colors. For a browser's numbers it ends where it begins.
            for choice in (Choice("same"), Choice("up")):
                look.open(choice, "top=1")
                assert js("committedScale()") == [2 ** 52, 2 ** 52], js("committedScale()")
                look.check(choice, top_share=0.01)
            # Two times: how much such numbers have changed isn't exact either
            early, late, up = painting.window(0, BUCKETS // 2 - 1), painting.window(BUCKETS // 2, BUCKETS - 1), Choice("up")
            look.open(up, f"t0={early[0]}&t1={early[1]}&t0b={late[0]}&t1b={late[1]}")
            then, now = (limits.pixels(ZOOM, up, one) for one in (early, late))
            left, top, _, _ = view(chrome)
            x, y = painting.free_place(chrome, [(x - left, y - top) for x, y in set(then) & set(now)])
            chrome.mouse("mouseMoved", x, y)
            told, grown = look.text("hover"), up.amount(*now[x + left, y + top]) - up.amount(*then[x + left, y + top])
            change = re.fullmatch(r"average up ≈ [\d,.]+ → ≈ [\d,.]+ \(≈ ([+-][\d.]+)\)", told)
            assert change and abs(float(change[1]) - float(grown)) < 0.051, (told, float(grown))
            # Two areas
            for choice in (Choice("same"), Choice("up")):
                look.open(choice)
                pairs = []
                for corners in (((470, 300), (700, 560)), ((420, 260), (690, 540))):
                    chrome.click("#box-tool")
                    chrome.drag(*corners)
                    chrome.wait("boxBounds && lastBoxWinKey === areaWindowKey() && !$('ab-body').textContent.includes('updating')")
                    pairs.append(of_ships(choice, filter(in_box(js("boxesOf(boxBounds)")[0]), limits.all)))
                    look.says(look.text("box-count"), choice, pairs[-1], "box")
                    if len(pairs) == 1:
                        chrome.click("#box-pin-a")
                a, b = (choice.amount(*pair) for pair in pairs)
                said = look.text("ab-body").split("\n")[2]
                if choice.of == "same":
                    assert said == "The average same is about the same.", said
                else:
                    told, more = re.fullmatch(r"The average up is ≈ (\d\.\d) higher in Area ([AB])\.", said).groups()
                    assert more == ("A" if a > b else "B") and abs(float(told) - float(abs(a - b))) < 1, (said, float(a - b))
            assert look.filled > 1500 and not look.problems(), (look.filled, look.problems())


def test_the_address_keeps_the_choice():
    """catches: a choice that a link to the page loses or brings back as another one; a link that names what the data don't have, and a page that shows nothing because of it; a map that stays empty without a word when the server refuses a condition (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(54)
        data = harbor.build(pathlib.Path(tmp))
        rng = random.Random(12)
        with painting.step28.Server(data) as server, browser.Browser(1000, 700) as chrome:
            look, js = Look(chrome, server, harbor), chrome.js
            state = "[state.values.query, state.values.sum, $('values-of').value, [...$('values-only').children].map((el) => el.querySelector('b') ? el.querySelector('b').textContent : el.querySelector('input').value)]"
            for choice in choices(rng, harbor, 9):
                look.open(choice, "palette=ice&least=2")
                before = look.check(choice, stops=painting.PALETTES["ice"], least=2), js(state)
                chrome.wait("/[?&]least=2$/.test(location.hash)")
                address = js("location.href")
                assert js("location.hash.includes('&sum=1')") == choice.add, address
                chrome.open("about:blank")
                chrome.open(address)
                chrome.wait(SETTLED)
                assert (look.check(choice, stops=painting.PALETTES["ice"], least=2), js(state)) == before and js("location.href") == address, (address, js("location.href"))
                # What the panel says about each column
                said, conditions = before[1][3], dict(one.split(":", 1) for one in choice.where.split(";")) if choice.where else {}
                for column, text in zip(("speed", "kind", "depth"), said):
                    asked = conditions.get(column)
                    want = ("all" if column == "kind" else "") if asked is None else ", ".join(unquote(item) or "none" for item in asked.split(","))
                    assert text == want, (choice.where, column, text, want)
            # What makes no sense is left out.
            for query, choice in (("of=nothing", Choice()), ("of=kind", Choice()), ("of=depth&sum=1", Choice("depth")), ("where=nothing:5", Choice()), ("sum=1", Choice()), ("where=", Choice()), ("of=speed&sum=0", Choice("speed")),
                                  ("where=nothing:5;kind:T%2561nker&of=speed", Choice("speed", where="kind:Tanker", meets=lambda s: s.kind == "Tanker"))):
                chrome.open("about:blank")
                chrome.open(f"{look.url}#ships/{ZOOM}/{look.lat:.6f}/{look.lon:.6f}?{query}")
                chrome.wait(SETTLED)
                if choice.query():
                    look.check(choice)
                    assert js("state.values.query") == "&" + choice.query(), (query, js("state.values.query"))
                else:
                    assert js("[state.values.on, $('in-view-of-row').hidden]") == [False, True] and look.text("in-view") == f"{look.on_screen(harbor.pixels(ZOOM, choice), ZOOM)[0]:,}", query
            # What the server refuses is said in its words, and the choice can be cleared.
            for query, why in (("where=kind:Nobody", "no point has the name 'Nobody'"), ("where=speed:5..3&of=speed", "speed"), ("where=speed:x", "speed")):
                chrome.open("about:blank")
                chrome.open(f"{look.url}#ships/{ZOOM}/{look.lat:.6f}/{look.lon:.6f}?{query}")
                chrome.wait("getComputedStyle($('error')).display === 'block' && !!state.current")
                assert why in look.text("error") and "where" in look.text("error"), (query, look.text("error"))
                chrome.wait("$('in-view').textContent === '–' && $('in-view-of').textContent === '–'")
                chrome.click("#values-clear")
                chrome.wait(SETTLED)
                chrome.wait("getComputedStyle($('error')).display === 'none'")
                assert look.text("in-view") == f"{look.on_screen(harbor.pixels(ZOOM, Choice()), ZOOM)[0]:,}", query
            assert not [entry for entry in look.problems() if "400" not in str(entry)], look.problems()


def test_playing_under_a_choice():
    """catches: numbers beside a moving picture that are of another time than the picture; colors that mean something else in every picture of it; colors that stay those of the first picture when it stops, or of the choice before when there is a new one (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        harbor = Harbor(55)
        data = harbor.build(pathlib.Path(tmp))
        with painting.step28.Server(data) as server, browser.Browser(1000, 700) as chrome:
            look, js = Look(chrome, server, harbor), chrome.js
            for choice in (Choice("speed"), Choice("speed", True), Choice(where="kind:Cargo", meets=lambda s: s.kind == "Cargo")):
                first = painting.window(0, 5)
                look.open(choice, f"t0={first[0]}&t1={first[1]}")
                look.check(choice, first)
                scale = js("committedScale()")
                chrome.click("#time-play")
                times, late = set(), time.monotonic() + 60
                while time.monotonic() < late:  # by the clock: how often one can look meanwhile depends on the machine
                    t0, t1, count, amount, playing, scaled = js("[state.committedWin.t0, state.committedWin.t1, $('in-view').textContent, $('in-view-of').textContent, playing, committedScale()]")
                    if count == "…":
                        continue
                    pair = look.on_screen(harbor.pixels(ZOOM, choice, (t0, t1)), ZOOM)
                    assert count == f"{pair[0]:,}", (choice.query(), t0, t1, count, pair)
                    if choice.of:
                        look.amount(amount, choice, pair, (t0, t1))
                    assert not playing or scaled == scale, (scaled, scale)
                    times.add(t0)
                    if len(times) >= 6:
                        break
                assert len(times) >= 6, times
                chrome.click("#time-play")
                chrome.wait("!playing && " + SETTLED)
                look.check(choice, tuple(js("[state.committedWin.t0, state.committedWin.t1]")), hover=2)
            # Somebody presses Play before the tiles of a new choice are here: it has a scale of its own all the same. Only a depth can be below 0, and in the end only the sum is new.
            look.open(Choice("speed"), f"t0={first[0]}&t1={first[1]}")
            chrome.click("#time-loop")
            scales = [js("committedScale()")]
            for name, add in (("depth", False), ("speed", False), ("speed", True)):
                js(f"choose({{ ...state.values, of: {json.dumps(name)}, sum: {json.dumps(add)} }}); startPlay(); 0")
                chrome.wait(f"state.committedValues.of.name === {json.dumps(name)} && state.committedValues.sum === {json.dumps(add)}")
                playing, scaled = js("[playing, committedScale()]")
                assert playing, "it has stopped"
                scales.append(scaled)
            assert scales[0][0] >= 0 > scales[1][0] and scales[2][0] >= 0 and scales[3] != scales[2] and scales[3][0] >= 1, scales
            assert not look.problems(), look.problems()


def test_a_choice_beside_zones_hotspots_and_new_data():
    """catches: zones with all points beside a map of some, or a control that offers it; hotspots of all points under a choice, or none any more after it; a choice that is lost, or a list without the new names, when the data grow (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        store = tmp / "store"
        store.mkdir()
        harbor = Harbor(56)
        half = EPOCH + 20 * STEP
        harbor.rows = [(*r[:4], "Newcomer" if r[2] >= half and r[4] == "Fähre" else r[4], r[5]) for r in harbor.rows]
        harbor.all = harbor.ships(STEP, EPOCH)
        man, parts = store / "ships.gpsm", []
        for name, rows in (("early", [r for r in harbor.rows if r[2] < half]), ("late", [r for r in harbor.rows if r[2] >= half])):
            run("build", "--grid", f"{EPOCH}:{STEP}", "-o", tmp / f"{name}.gpt2", harbor.points(tmp, name, rows))
            parts.append(tmp / f"{name}.gpt2")
        run("manifest", "add", man, parts[0])
        lon, lat = painting.step28.tile_center_lonlat(ZOOM, painting.REF[0] / 256, painting.REF[1] / 256)
        square = [[[(lon - 0.05, lat - 0.04), (lon + 0.05, lat - 0.04), (lon + 0.05, lat + 0.04), (lon - 0.05, lat + 0.04)]]]
        run("zones", man, zones_file(tmp, "areas", [feature(square, nr="1", title="the middle")], "--id", "nr", "--name", "title")[0])
        early = EPOCH, half - 1
        with painting.step28.Server(man) as server, browser.Browser(1200, 800) as chrome:
            look, js = Look(chrome, server, harbor), chrome.js
            choice = Choice("speed", where="kind:Cargo,F%C3%A4hre", meets=lambda s: s.kind in ("Cargo", "Fähre"))
            look.open(choice)
            look.check(choice, early, hover=2)
            assert js("[$('zones-row').hidden, $('zones').disabled, $('values-set').disabled]") == [False, True, False]
            assert js("$('hotspots-list').textContent").startswith("Hotspots are found among all points") and not js("ringMarkers.length")
            assert 0 < js("$('hotspots-list').offsetHeight") < 100  # not as high as a list
            # The names, before and after
            js("document.querySelector('.names').open = true; 0")
            labels = "[...document.querySelectorAll('.names .hs-name')].map((el) => el.textContent)"
            chrome.wait(f"{labels}.length > 5 && !document.querySelector('.names .old')")
            assert "Newcomer" not in js(labels) and "Fähre" in js(labels)
            run("manifest", "add", man, parts[1])
            painting.time_window(chrome, 1, 9)  # the next question tells the page
            chrome.wait(f"$('points').textContent === '{len(harbor.all):,}' && " + SETTLED)
            look.check(choice, painting.window(1, 9))
            js("$('time-reset').click(); 0")
            chrome.wait("!state.committedWin && " + SETTLED)
            look.check(choice, hover=2)
            chrome.wait(f"{labels}.includes('Newcomer') && !document.querySelector('.names .old')")
            assert js("[...document.querySelectorAll('.names .hs-item')].filter((row) => row.firstChild.checked).map((row) => row.children[1].textContent).sort()") == ["Cargo", "Fähre"]
            # Zones instead: they count all points.
            chrome.click("#values-clear")
            chrome.wait("!$('zones').disabled && document.querySelectorAll('#hotspots-list button').length > 0")
            assert js("$('hotspots-list').offsetHeight") > 100
            slide(chrome, "zones", "areas")
            chrome.wait("!!zones && !zonesComing && " + zones_page.SETTLED)
            assert js("[$('values-set').disabled, state.values.on]") == [True, False]
            slide(chrome, "zones", "")
            chrome.wait("!zones && !$('values-set').disabled")
            # A link that asks for both gets the zones.
            chrome.open("about:blank")
            chrome.open(f"{look.url}#ships/{ZOOM}/{look.lat:.6f}/{look.lon:.6f}?zones=areas&of=speed&where=kind:Cargo")
            chrome.wait("!!zones && !zonesComing && " + zones_page.SETTLED)
            assert js("[$('values-set').disabled, state.values.on, $('in-view-of-row').hidden, location.hash.includes('of=')]") == [True, False, True, False]
            assert not [entry for entry in look.problems() if "409" not in str(entry)], look.problems()


def test_the_scale_of_many_pixels_and_large_numbers():
    """catches: a scale from the pixels of the first tiles only, where there are more than are looked at; a sum that a browser can't hold exactly, and is shown as if it were; "-0.0" (step 50)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp, rng = pathlib.Path(tmp), random.Random(57)
        ref, wide, tall = painting.REF, 1200, 160
        with open(tmp / "many.csv", "w", encoding="utf-8") as f:  # one ship on each of 192,000 pixels: slow ones in the middle, where the page's first tiles are, fast ones beside it
            f.write("lon,lat,time,speed,load\n")
            for i in range(wide * tall):
                x, y = i % wide, i // wide
                lon, lat = painting.step28.tile_center_lonlat(ZOOM, (ref[0] - wide // 2 + x + 0.5) / 256, (ref[1] - 200 + 2 * y + 0.5) / 256)
                f.write(f"{lon:.6f},{lat:.6f},{EPOCH + STEP * (i % 7)},{10 + 80 * abs(x - wide // 2) / (wide // 2) + rng.uniform(-1, 1):.1f},{1 if i else 10 ** 9}\n")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "speed=speed:1:0..100", "--value", "load=load:0:0..2000000000", "-o", tmp / "many.pts", tmp / "many.csv")
        run("build", "--time-step", STEP, "-o", tmp / "many.gpt2", tmp / "many.pts")
        with painting.step28.Server(tmp / "many.gpt2") as server, browser.Browser(1200, 800) as chrome:
            lon, lat = painting.step28.tile_center_lonlat(ZOOM, ref[0] / 256, ref[1] / 256)
            chrome.open(f"http://127.0.0.1:{server.port}/#many/{ZOOM}/{lat:.6f}/{lon:.6f}?of=speed")
            chrome.wait(SETTLED)
            assert chrome.js("state.viewCount") > 150000 and chrome.js("committedScale()") == [100, 900], chrome.js("[state.viewCount, committedScale()]")  # tenths: 5 % are below 14, 95 % below 86
            slide(chrome, "values-of", "load sum")  # one ship carries a billion tons, all the others one: with all colors from one ton on they would hardly differ
            chrome.wait("state.committedValues.sum && " + SETTLED)
            assert chrome.js("committedScale()") == [10 ** 5, 10 ** 9], chrome.js("committedScale()")
            say = lambda count, total, decimals, add: chrome.js(f"amount({{count: {count}, sum: {total}, by: {{of: {{name: 'x', decimals: {decimals}}}, sum: {json.dumps(add)}}}}})")
            assert say(3, 2 ** 51, 0, True) == "2,251,799,813,685,248" and say(3, 2 ** 51 + 1, 0, True) == "≈ 2,251,799,813,685,249"
            assert say(2, -2 ** 51, 1, False) == "-112,589,990,684,262.40" and say(2, -2 ** 53, 1, False) == "≈ -450,359,962,737,049.60"
            assert [say(1000, -3, 1, False), say(1000, -51, 0, False), say(2, -1, 0, True), say(0, 0, 1, False), say(0, 0, 1, True)] == ["0.00", "-0.1", "-1", "–", "0.0"]
            # 0.725, 0.825 and so on lie in the middle. The average of 0.5, 0.7, 0.8 and 0.9 is the first one.
            assert [say(4, 29, 1, False), say(4, 33, 1, False), say(4, -41, 1, False), say(20, 1, 0, False), say(20, -1, 0, False), say(21, 1, 0, False), say(3, 1000, 0, False)] == \
                ["0.73", "0.83", "-1.03", "0.1", "-0.1", "0.0", "333.3"]
            # Divided twice in a browser's fractions these end a little below the middle.
            assert [say(20, 7, 1, False), say(20, -199, 1, False), say(20, 23, 1, False), say(20, 1, 2, False)] == ["0.04", "-1.00", "0.12", "0.001"]
            one = lambda count, total, decimals, add: f"{{count: {count}, sum: {total}, by: {{of: {{name: 'x', decimals: {decimals}}}, sum: {json.dumps(add)}}}}}"
            grown = lambda now, before, *by: chrome.js(f"changeText({one(*now, *by)}, {one(*before, *by)})")
            assert [grown((4, 29), (1, 0), 1, False), grown((1, 0), (4, 29), 1, False), grown((3, 1), (6, 2), 1, False), grown((3, 1), (3000, 1001), 1, False), grown((0, 0), (3, 1), 1, False)] == \
                ["+0.73", "-0.73", "+0.00", "0.00", "–"]
            assert [grown((9, 1000), (3, 1), 0, True), grown((0, 0), (3, 1), 0, True), grown((9, 2), (0, 0), 0, True)] == ["+999", "-1", "+2"]
            assert [grown((1, 2 ** 52), (1, 2 ** 52 - 4), 0, True), grown((1, 5), (1, 2 ** 52), 1, False), grown((0, 0), (1, 2 ** 52), 0, False), grown((1, 2 ** 51), (1, -2 ** 51), 0, True)] == \
                ["≈ +4", "≈ -450,359,962,737,049.10", "–", "+4,503,599,627,370,496"]
            # Large numbers that nearly cancel each other out: what is left can be off, too.
            assert chrome.js(f"amount([{one(1, 2 ** 52, 0, True)}, {one(1, 3 - 2 ** 52, 0, True)}].reduce(addTo))") == "≈ 3"
            assert chrome.js("(() => { addUpView(); const before = $('in-view-of').textContent; for (const {el} of Object.values(heat._tiles)) if (el.parts && el.parts[0].points) el.parts[0].weight = 2 ** 51; "
                             "addUpView(); return $('in-view-of').textContent === '≈ ' + before && /^\\d/.test(before); })()")
            assert not painting.problems(chrome), painting.problems(chrome)


def test_a_long_list_of_names():
    """catches: a page that builds a row for each of thousands of names; a ticked name that isn't in the list because it has few points; a name that is taken for HTML; a list that doesn't say that there are more (step 50);
    more than a hundred ticked names of which some are said to have no points (step 51)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp, rng = pathlib.Path(tmp), random.Random(58)
        lon, lat = painting.step28.tile_center_lonlat(ZOOM, painting.REF[0] / 256, painting.REF[1] / 256)
        names = ["<b>bold</b>", *(f"ship {i}" for i in range(299))]
        rows = [name for i, name in enumerate(names) for _ in range(310 - i)]  # each has one point less than the one before
        with open(tmp / "fleet.csv", "w", encoding="utf-8") as f:
            f.write("lon,lat,time,name\n")
            f.writelines(f"{lon + rng.uniform(-0.05, 0.05):.6f},{lat + rng.uniform(-0.04, 0.04):.6f},{EPOCH + STEP * rng.randrange(9)},{name}\n" for name in rows)
            f.write(f"{lon + 20:.6f},{lat:.6f},{EPOCH},far away\n")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--category", "name=name:500", "-o", tmp / "fleet.pts", tmp / "fleet.csv")
        run("build", "--time-step", STEP, "-o", tmp / "fleet.gpt2", tmp / "fleet.pts")
        with painting.step28.Server(tmp / "fleet.gpt2") as server, browser.Browser(1200, 800) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#fleet/{ZOOM}/{lat:.6f}/{lon:.6f}?where=name:ship 250,ship 3,far away")
            chrome.wait(SETTLED)
            chrome.js("document.querySelector('.names').open = true; 0")
            chrome.wait("document.querySelectorAll('.names .hs-item').length > 0 && !document.querySelector('.names .old')")
            shown = chrome.js("[...document.querySelectorAll('.names .hs-item')].map((row) => [row.children[1].textContent, row.children[2].textContent, row.firstChild.checked])")
            assert shown == [[name, str(310 - i), name in ("ship 3", "ship 250")] for i, name in enumerate(names) if i < 100 or name == "ship 250"] + [["far away", "0", True]], shown[:5]
            assert chrome.js("document.querySelector('.names .hs-list .note').textContent") == "and 199 more names"
            assert chrome.js("$('in-view').textContent") == str(310 - 4 + 310 - 251)
            # More ticked names than the list has rows for the others: each still has its number (step 51).
            ticked = names[150:252]
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{server.port}/#fleet/{ZOOM}/{lat:.6f}/{lon:.6f}?where=name:{','.join(ticked)}")
            chrome.wait(SETTLED)
            chrome.js("document.querySelector('.names').open = true; 0")
            chrome.wait("document.querySelectorAll('.names .hs-item').length > 0 && !document.querySelector('.names .old')")
            shown = chrome.js("[...document.querySelectorAll('.names .hs-item')].map((row) => [row.children[1].textContent, row.children[2].textContent, row.firstChild.checked])")
            assert shown == [[name, str(310 - i), name in ticked] for i, name in enumerate(names) if i < 100 or name in ticked], shown[95:]
            assert chrome.js("document.querySelector('.names .hs-list .note').textContent") == "and 98 more names"
            assert not painting.problems(chrome), painting.problems(chrome)

"""The map page paints from numbers (step 46): a tile comes as a .counts file, www/unpack.js checks and unpacks it, and the page gives
every number its color, adds up what is in view and knows the number under the mouse, without another word to the server.
What is right comes from Python here: points counted per pixel from their coordinates, and colors from their written rule."""
import base64
import collections
import concurrent.futures
import importlib.util
import json
import math
import pathlib
import random
import struct
import tempfile
import time
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]
GOLDEN = TESTS / "golden" / "format"


def load(name, folder="oracle"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


box_rules, tile_rules, browser = load("box_rules"), load("tile_rules"), load("browser", "e2e")
step28, v23, v24 = load("test_step28", "e2e"), load("test_v23", "e2e"), load("test_v24", "e2e")

EPOCH, STEP, BUCKETS = 1704067200, 600, 40
ZOOM, REF = 12, (3372 * 256 + 128, 1553 * 256 + 128)  # a pixel in Beijing at zoom 12, in the middle of a tile
PALETTES = {
    "heat": [(0x8C, 0x29, 0x81), (0xB7, 0x37, 0x79), (0xDE, 0x49, 0x68), (0xFE, 0x9F, 0x6D), (0xFC, 0xFD, 0xBF)],
    "viridis": [(0x41, 0x44, 0x87), (0x2A, 0x78, 0x8E), (0x22, 0xA8, 0x84), (0x7A, 0xD1, 0x51), (0xFD, 0xE7, 0x25)],
    "ice": [(0x1E, 0x5A, 0x9C), (0x2F, 0x8F, 0xD0), (0x62, 0xC3, 0xE8), (0xB3, 0xE6, 0xF5), (0xFF, 0xFF, 0xFF)],
    "ink": [(0xF2, 0xA6, 0x5A), (0xE4, 0x57, 0x2E), (0xB3, 0x20, 0x2A), (0x6F, 0x10, 0x30), (0x2B, 0x0A, 0x1E)],
}
# Every tile on the screen is there and painted, with the window and the colors that the controls say.
SETTLED = """(() => {
    const tiles = state.current ? collectCurrentTiles(map.getZoom()) : [];
    return tiles.length >= tilesOnScreen().length && tiles.length > 0 && tiles.every(({el}) => el.look && el.dataset.q === state.committedQ)
        && !repainting && !moving && !scrub.pending && !scrub.run && !state.behind && upToDate();
})()"""
# {tile: its painted pixels, as base64 of red, green, blue, alpha ...}
PAINTED = """(() => {
    const copy = new OffscreenCanvas(256, 256).getContext("2d", {willReadFrequently: true}), out = {};
    copy.globalCompositeOperation = "copy";
    for (const {el, tileKey} of collectCurrentTiles(map.getZoom())) {
        copy.drawImage(el.firstChild, 0, 0);
        const bytes = copy.getImageData(0, 0, 256, 256).data;
        let text = "";
        for (let i = 0; i < bytes.length; i += 32768) text += String.fromCharCode(...bytes.subarray(i, i + 32768));
        if (tileKey in out && out[tileKey] !== btoa(text)) throw new Error(`${tileKey} is on the map twice, with two pictures`);
        out[tileKey] = btoa(text);
    }
    return out;
})()"""
# The page takes no graphics card that is only computed: it is slower than the page's own loop. For the tests it does.
ANY_SPEED = """{ const real = HTMLCanvasElement.prototype.getContext;
    HTMLCanvasElement.prototype.getContext = function (kind, wishes) {
        if (wishes) delete wishes.failIfMajorPerformanceCaveat;
        return real.call(this, kind, wishes);
    }; }"""
ANY_NAME = """{ const real = WebGL2RenderingContext.prototype.getParameter;
    WebGL2RenderingContext.prototype.getParameter = function (what) {
        const said = real.call(this, what);
        return typeof said === "string" ? said.replace(/SwiftShader/g, "Swift Shader") : said;
    }; }"""
ANY_WEBGL = ANY_SPEED + ANY_NAME
# The worker's file isn't there: the server answers 404.
NO_WORKER = "{ const Real = Worker; window.Worker = function (url) { return new Real(String(url).replace('unpack', 'gone')); }; }"
# window.wait(path): for how many milliseconds a tile's request does nothing; Infinity: until go() is called. window.fault(path, options):
# another answer, or nothing. window.ended: the tiles whose request the page gave up in that time.
SLOW = """window.realFetch = window.fetch; window.wait = () => 0; window.fault = null; window.ended = [];
    window.held = []; window.go = () => { wait = () => 0; held.splice(0).forEach((done) => done()); return 0; };
    window.fetch = async (path, options) => {
        const ms = String(path).startsWith("/tiles/") ? wait(path) : 0;
        if (ms) await new Promise((done, failed) => {
            if (ms === Infinity) held.push(done); else setTimeout(done, ms);
            options.signal.addEventListener("abort", () => { ended.push(path); failed(options.signal.reason); });
        });
        return (fault && await fault(String(path), options)) || realFetch(path, options);
    };"""
ASKED = """performance.getEntriesByType("resource").map((e) => e.name.slice(location.origin.length))"""


class Points:
    """The rows of a data set, and what Python counts in them."""

    def __init__(self, seed):
        rng = random.Random(seed)
        self.rows = []
        spots = [(REF[0] + rng.randrange(-560, 560), REF[1] + rng.randrange(-400, 400)) for _ in range(900)]
        many = [rng.choice([1, 1, 2, 3, 5, 9, 20, 40]) for _ in spots]
        many[:8] = [130, 255, 256, 300, 700, 2500, 4400, 9100]  # numbers for one byte, for two, and above the finest colors
        for (px, py), n in zip(spots, many):
            lon, lat = step28.tile_center_lonlat(ZOOM, (px + 0.5) / 256, (py + 0.5) / 256)
            early = rng.random()
            self.rows += [(lon, lat, EPOCH + STEP * int(BUCKETS * (rng.random() ** (0.5 + early)))) for _ in range(n)]
        for _ in range(3000):  # all over the world, and at its edges
            lon = rng.uniform(-180, 180) if rng.random() < 0.8 else rng.choice([-1, 1]) * rng.uniform(179.5, 179.9999)
            self.rows.append((lon, rng.uniform(-84.9, 84.9), EPOCH + STEP * rng.randrange(BUCKETS)))
        self.rows += [(116.3, 39.9, EPOCH), (116.3, 39.9, EPOCH + STEP * (BUCKETS - 1))]
        self.rows = [(float(f"{lon:.6f}"), float(f"{lat:.6f}"), at) for lon, lat, at in self.rows]
        self.places = [(box_rules.world_x(lon), box_rules.world_y(lat), at) for lon, lat, at in self.rows]
        self.known = {}

    def pixels(self, zoom, window=None):
        """{(x, y): points} of every pixel of the world at a zoom level"""
        if (zoom, window) not in self.known:
            first, last = window or (EPOCH, EPOCH + STEP * BUCKETS)
            self.known[zoom, window] = collections.Counter(
                (x >> (24 - zoom), y >> (24 - zoom)) for x, y, at in self.places if first <= at <= last)
        return self.known[zoom, window]

    def most(self, zoom):
        return max(self.pixels(zoom).values())

    def in_view(self, view, zoom, window=None):
        """How many points lie in the pixels [left, right) x [top, bottom), each once even if the world repeats there"""
        left, top, right, bottom = view
        across = 256 << zoom
        width = min(right - left, across)
        return sum(n for (x, y), n in self.pixels(zoom, window).items() if (x - left) % across < width and top <= y < bottom)


def window(first, last):
    """The first and the last second of the buckets first..last, as the page asks for them"""
    return EPOCH + STEP * first, EPOCH + STEP * (last + 1) - 1


def shade(stops, count, most):
    return tile_rules.color(count, most, stops)


def compare_tile(got, zoom, key, now, before, color, near=0):
    """Every pixel of a painted tile against color(points now, points before). `near`: from 4,096 points on a color may be this far off"""
    _, x, y = map(int, key.split("/"))
    want, seen = bytearray(262144), 0
    for px, py in set(now) | set(before or {}):
        if px >> 8 != x or py >> 8 != y:
            continue
        b, a = now.get((px, py), 0), (before or {}).get((px, py), 0)
        at = 4 * ((py & 255) * 256 + (px & 255))
        want[at:at + 4] = bytes(color(b, a))
        seen += want[at + 3] > 0
        if near and abs(b - a) >= 4096 and max(abs(p - q) for p, q in zip(want[at:at + 4], got[at:at + 4])) <= near:
            want[at:at + 4] = got[at:at + 4]
    wrong = [i for i in range(65536) if got[4 * i:4 * i + 4] != want[4 * i:4 * i + 4]] if got != want else []
    assert not wrong, f"tile {key}: {len(wrong)} wrong pixels, such as {wrong[0] % 256, wrong[0] // 256}: " \
        f"{tuple(got[4 * wrong[0]:4 * wrong[0] + 4])} instead of {tuple(want[4 * wrong[0]:4 * wrong[0] + 4])}"
    return seen


def slide(chrome, name, value, event="input"):
    chrome.js(f"""(() => {{ const el = document.getElementById({name!r}); el.value = {json.dumps(str(value))};
        el.dispatchEvent(new Event({event!r}, {{bubbles: true}})); }})()""")


def time_window(chrome, first, last):
    slide(chrome, "time-to", last)
    slide(chrome, "time-from", first)
    slide(chrome, "time-to", last, "change")


def at_once(chrome, first, last):
    """Both ends of the time in one event, as when the window is dragged"""
    chrome.js(f"""(() => {{ const from = document.getElementById("time-from"); document.getElementById("time-to").value = state.time.toIdx = {last};
        from.value = {first}; from.dispatchEvent(new Event("change", {{bubbles: true}})); }})()""")


def go(chrome, zoom, lat, lon):
    chrome.js(f"map.setView([{lat!r}, {lon!r}], {zoom}, {{animate: false}}); 0")


def view(chrome):
    return [round(v) for v in chrome.js("(() => { const b = map.getPixelBounds(); return [b.min.x, b.min.y, b.max.x, b.max.y]; })()")]


def free_place(chrome, places):
    """The first of the places on the screen where nothing lies on the map"""
    return chrome.js(f"{[list(p) for p in places][:3000]}.find(([x, y]) => document.elementFromPoint(x, y)?.closest('.leaflet-map-pane, #map') "
                     "&& !document.elementFromPoint(x, y).closest('.leaflet-control'))")


def seen(chrome, tile):
    """The red of the pixels where nothing else lies over a tile, in a picture of the screen"""
    shot = chrome.call("Page.captureScreenshot", format="png", timeout=60)["data"]
    return chrome.js("""(async (tile) => {
        const image = await createImageBitmap(new Blob([Uint8Array.from(atob(%s), (c) => c.charCodeAt(0))])), red = [];
        const ink = new OffscreenCanvas(image.width, image.height).getContext("2d", {willReadFrequently: true});
        ink.drawImage(image, 0, 0);
        const {data} = ink.getImageData(0, 0, image.width, image.height), box = tile.getBoundingClientRect();
        for (let y = Math.max(0, Math.ceil(box.top)); y < Math.min(box.bottom, image.height); y += 3) {
            for (let x = Math.max(0, Math.ceil(box.left)); x < Math.min(box.right, image.width); x += 3) {
                if (![...document.elementsFromPoint(x, y)].some((el) => el.closest(".panel, .leaflet-control"))) red.push(data[4 * (y * image.width + x)]);
            }
        }
        return red;
    })(%s)""" % (json.dumps(shot), tile))


def side_by_side(job, *cases):
    """Runs job(case) for all cases at the same time, each with a browser of its own. What one of them raises is raised here"""
    with concurrent.futures.ThreadPoolExecutor(len(cases)) as pool:
        for done in [pool.submit(job, case) for case in cases]:
            done.result()


def problems(chrome):
    """The page's problems, without what the driver of a computed graphics card says about the speed of our own reading"""
    found = {**chrome.problems()}
    if "log" in found:
        found["log"] = [entry for entry in found["log"] if "GPU stall due to ReadPixels" not in entry["text"]]
    return [value for value in found.values() if value]


def data_sets(tmp):
    """-> the points, the files with them: timed, and in the old format, which has no times and no version"""
    points = Points(46)
    timed = step28.build_from_rows(tmp, "spots", points.rows, step=STEP)
    return points, timed, step28.build_from_rows(tmp, "old", points.rows, timed=False, v1=True)


def tokens(numbers):
    """{place in Morton order: points} -> the format's numbers: twice the points, or twice the length of a gap and one"""
    out, at = [], 0
    for place in sorted(numbers):
        out += [2 * (place - at) + 1] * (place > at) + [2 * numbers[place]]
        at = place + 1
    return out + [2 * (65536 - at) + 1] * (at < 65536)


def seven_bits(n):
    """A number as the format writes it: the lowest seven bits first, and 128 on each byte but the last"""
    out = []
    while n > 127:
        out.append(n & 127 | 128)
        n >>= 7
    return bytes(out + [n])


def counts_file(numbers, raw=None, body=None, above=None, **other):
    """A .counts file by the rules of docs/FORMAT.md section 5, with sums if `above` says for each pixel what its points' numbers have above the base.
    `raw`, `body` and `other` put something else in one place; the checksums are right"""
    if raw is None:
        raw = b"".join(map(seven_bits, tokens(numbers))) + b"".join(seven_bits(above[place]) for place in sorted(numbers) if above)
    has = {"magic": b"GPSCNT1\0", "header": 80, "order": 1, "codec": int(len(raw) > 64), "zoom": 5, "flags": 0 if above is None else 2, "decimals": 0, "zero": 0,
           "x": 21, "y": 30, "t0": 0, "t1": 0, "points": sum(numbers.values()), "most": max(numbers.values(), default=0), "length": len(raw),
           "sum": zlib.crc32(raw), "base": 0, **other}
    body = (zlib.compress(raw) if has["codec"] == 1 else raw) if body is None else body
    has.setdefault("body length", len(body))
    head = struct.pack("<8sHBBBBBBIIqqQQIIIq", *(has[k] for k in ("magic", "header", "order", "codec", "zoom", "flags", "decimals", "zero", "x", "y", "t0", "t1",
                                                                "points", "most", "length", "sum", "body length", "base")))
    return head + struct.pack("<I", zlib.crc32(head)) + body


HERE = "/tiles/a/5/21/30.counts?v=0"  # what counts_file() makes, unless it is told otherwise
SUMS = "/tiles/a/5/21/30.counts?of=speed&v=0"  # the same with sums


def padded(some, size, **more):
    """A right file about the first `some` places with a point in each, and a sum of 1 if `above` is in `more`; its body is `size` bytes long because of empty blocks"""
    raw = b"".join(map(seven_bits, tokens(dict.fromkeys(range(some), 1)))) + b"\1" * len(more.get("above", ()))
    blocks, rest = divmod(size - 11 - len(raw), 5)
    assert rest == 0, (some, size)
    body = b"\x78\1" + b"\0\0\0\xff\xff" * blocks + b"\1" + struct.pack("<HH", len(raw), len(raw) ^ 0xFFFF) + raw + struct.pack(">I", zlib.adler32(raw))
    assert len(body) == size and zlib.decompress(body) == raw
    return counts_file(dict.fromkeys(range(some), 1), body=body, codec=1, **more)


def of_every_kind():
    """-> {name: numbers} of right files, {name: file, or (file, the address that was asked for)} of files that break one rule each"""
    rng = random.Random(5)
    right = {"nothing": {}, "one pixel": {40000: 1}, "every pixel": {i: 1 + i % 300 for i in range(65536)}}
    for most in (1, 127, 128, 255, 256, 65535, 65536, 2 ** 31, 2 ** 32 - 1, 2 ** 32, 2 ** 40 + 1, 2 ** 52 + 1):  # the last ones of a type, and the first of the next
        right[f"at most {most}"] = {**{rng.randrange(65536): rng.randint(1, min(most, 2 ** 20)) for _ in range(9)}, 65535: most, 0: 1}
    right["as many as a browser can count"] = {5: 2 ** 53 - 8, 6: 7}
    few, many = {7: 3, 9: 200}, {i: 1 + i % 5 for i in range(0, 65536, 3)}
    good, wrong = b"".join(map(seven_bits, tokens(few))), {}
    for name, value in (("magic", b"GPSCNT2\0"), ("header", 81), ("order", 0), ("codec", 1), ("zoom", 25), ("flags", 4), ("decimals", 1), ("zero", 1), ("x", 32), ("y", 32), ("t0", -1), ("t1", 1),
                        ("points", 204), ("most", 199), ("most", 201), ("length", len(good) + 1), ("sum", 1), ("body length", len(good) - 1), ("base", 1 << 56), ("base", -1)):
        wrong[f"{name}: {value}"] = counts_file(few, **{name: value})
    packed = zlib.compress(b"".join(map(seven_bits, tokens(many))))
    raw = zlib.decompress(packed)
    wrong |= {
        "flags: 3": counts_file(few, flags=3), "an end before the start": counts_file(few, flags=1, t0=9, t1=8), "over 64 bytes, not packed": counts_file(many, codec=0),
        "a byte more": counts_file(few) + b"\0", "a byte less": counts_file(few)[:-1], "a byte after the packed numbers": counts_file(many, body=packed + b"\0"),
        "the packed numbers cut short": counts_file(many, body=packed[:-1]), "a byte over 1 MiB": padded(73, 2 ** 20 + 1),
        "a pixel with 0 points": counts_file(few, raw=good[:1] + b"\0" + good[1:]), "a number that ends in zeros": counts_file(few, raw=good.replace(b"\x06", b"\x86\0")),
        "a gap in two parts": counts_file(few, raw=b"\x07\x09" + good[1:]), "a gap of 0": counts_file(few, raw=good[:2] + b"\x01" + good[2:]),
        "a gap too long": counts_file(few, raw=good[:5] + seven_bits(2 * 65527 + 1)), "a gap too short": counts_file(few, raw=good[:5] + seven_bits(2 * 65525 + 1)),
        "no last gap": counts_file(few, raw=good[:5]), "the last number cut short": counts_file(few, raw=good[:-1]), "no numbers": counts_file({}, raw=b""),
        "a pixel after the last one": counts_file({**many, 65536: 2}, raw=raw + b"\x04"),
        "a number after the end": counts_file(few, raw=good + b"\4", length=len(good)),
        # In a browser's numbers it loses its last bit, and with it what tells a gap from a pixel.
        "a gap of 2^52 pixels": counts_file({0: 2 ** 52}, raw=seven_bits(2 ** 53 + 1) + seven_bits(2 * 65535 + 1)),
        "a gap of 0 between two pixels": counts_file({7: 3, 8: 200}, raw=b"".join(map(seven_bits, [15, 6, 1, 400, 2 * 65527 + 1]))),
        "more than a browser can count": counts_file({5: 2 ** 53 - 8, 6: 8}), "nearly 2^64 points": counts_file({5: 2 ** 64 - 9, 6: 8}),
        "4 GB unpacked": counts_file(many, length=2 ** 32 - 1), "one byte more unpacked than it says": counts_file(many, length=len(raw) - 1),
        "one byte less unpacked than it says": counts_file(many, length=len(raw) + 1),
        "another row": counts_file(few, y=31), "another column": counts_file(few, x=20), "another zoom level": counts_file(few, zoom=6), "zoom level 15": (counts_file(few), "/tiles/a/15/21/30.counts?v=0"),
        "row 301": (counts_file(few, zoom=9), "/tiles/a/9/21/301.counts"), "no times": (counts_file(few), "/tiles/a/5/21/30.counts?t0=0&t1=0&v=0"),
        "times nobody asked for": counts_file(few, flags=1), "a later end": (counts_file(few, flags=1, t0=60, t1=130), "/tiles/a/5/21/30.counts?t0=60&t1=13&v=0"),
        "an earlier start": (counts_file(few, flags=1, t0=-60, t1=130), "/tiles/a/5/21/30.counts?t0=60&t1=130"),
    }
    return right, wrong


def with_sums():
    """The same for tiles with what a column's numbers add up to -> {name: (numbers, {place: the pixel's sum}, decimals, file)}, {name: (file, address)}"""
    rng, right, wrong = random.Random(50), {}, {}
    exact, value = 2 ** 53 - 1, 2 ** 32 - 2  # the largest whole number that a browser tells from its neighbors, the largest that a point can have above the base

    def add(name, numbers, above, base=0, decimals=0):
        right[name] = (numbers, {i: n * base + above[i] for i, n in numbers.items()}, decimals, counts_file(numbers, above=above, base=base, decimals=decimals))
    some = {rng.randrange(65536): rng.randint(1, 300) for _ in range(500)} | {0: 1, 65535: 2}
    add("sums of no points", {}, {}, 7, 3)
    for decimals, base in enumerate((0, 5, -5, -1023, 2 ** 31, -2 ** 31, 10 ** 12, -10 ** 12, 1, -1)):
        add(f"{decimals} decimals, from {base}", some, {i: rng.randint(0, n * rng.choice((0, 9, 1023, 10 ** 6))) for i, n in some.items()}, base, decimals)
    add("sums for every pixel", {i: 1 + i % 3 for i in range(65536)}, {i: i * 37 % 1000 for i in range(65536)}, -400, 1)
    add("the largest sums of 32 bits", {1: 1, 2: 1}, {1: 2 ** 32 - 2 ** 31 - 1, 2: 0}, 0)
    add("the smallest sum of 32 bits", {1: 1}, {1: 0}, -2 ** 31)
    add("one above 32 bits", {1: 1}, {1: 2 ** 31})
    add("one below 32 bits", {1: 1}, {1: 0}, -2 ** 31 - 1)
    # On the way to these sums there are numbers of more than 53 bits, whose last digits would be lost.
    many = 5_000_011
    add("many points, small sums", {3: many, 9: many + 2, 70: 1}, {3: many * (2 ** 31 - 1) + 1, 9: (many + 2) * (2 ** 31 - 1) - 1, 70: 0}, -(2 ** 31 - 1), 6)
    add("the most that many points can have", {3: many}, {3: many * value}, -value)
    add("a base beyond them", {3: 1}, {3: 5}, -exact - 5)
    add("the largest sum", {3: 1}, {3: 2}, exact - 2)
    add("the smallest sum", {3: 1}, {3: 0}, -exact)
    # Beyond them a browser has the nearest number that it can tell from others.
    add("a sum of 2^53 + 1", {3: 1}, {3: 1}, exact + 1)
    add("a sum of -2^53 - 3", {3: 1}, {3: 0}, -exact - 4)
    add("rounded sums of both signs", {3: many, 5: 7, 9: many + 1}, {3: many * value - 5, 5: 3, 9: 1}, -2 ** 31, 2)
    add("the largest sum that a file can say", {3: 2 ** 32 + 5, 5: 1}, {3: 2 ** 64 - 1, 5: 8}, 2 ** 62)
    add("sums of six to eight bytes", {1: 9, 2: 2000, 3: 2_100_000}, {1: 2 ** 35 + 5, 2: 2 ** 42 + 2 ** 35 + 9, 3: exact})
    add("more bytes than a tile without sums can have", {i: 2 ** 27 + i for i in range(65536)}, {i: 2 ** 52 + i * i for i in range(65536)})
    ones = [dict.fromkeys(range(n), 1) for n in (64, 62)]
    right["2 MiB of sums"] = (ones[0], ones[0], 0, padded(64, 2 ** 21, above=ones[0]))

    few, above = {7: 3, 9: 200}, {7: 9, 9: 200}
    tokens_of = b"".join(map(seven_bits, tokens(few)))
    wrong["a sum too few"] = counts_file(few, raw=tokens_of + b"\x09", flags=2)
    wrong["a sum more"] = counts_file(few, raw=tokens_of + b"\x09\x09\x09", flags=2)
    wrong["the last sum cut short"] = counts_file(few, raw=tokens_of + b"\x09\x89", flags=2)
    wrong["a sum that ends in zeros"] = counts_file(few, raw=tokens_of + b"\x89\0\x09", flags=2)
    wrong["0 in two bytes"] = counts_file(few, raw=tokens_of + b"\x80\0\x09", flags=2)
    wrong["a sum of 2^64"] = counts_file({3: 2 ** 32 + 5}, above={3: 2 ** 64})  # so many points could have it
    alone = b"".join(map(seven_bits, tokens({3: 1})))
    wrong["a sum of a million bytes"] = counts_file({3: 1}, raw=alone + b"\x81" * (2 * 655360 - len(alone) - 1) + b"\1", flags=2)  # work without an end for a browser
    raw = b"".join(map(seven_bits, tokens(ones[0]))) + bytes(64)
    wrong["zeros that the packed numbers leave out"] = counts_file(ones[0], raw=raw, body=zlib.compress(raw[:-5]), flags=2)
    wrong["more than three points can have"] = counts_file(few, above={7: 3 * value + 1, 9: 0})
    wrong["more than many points can have"] = counts_file({3: many}, above={3: many * value + 1}, base=-value)
    wrong["ten decimals"], wrong["another byte"] = counts_file(few, above=above, decimals=10), counts_file(few, above=above, zero=1)
    wrong["a base too large"], wrong["a base too small"] = counts_file(few, above=above, base=2 ** 62 + 1), counts_file(few, above=above, base=-2 ** 62 - 1)
    wrong["sums, but a flag more"], wrong["sums that the head doesn't name"] = counts_file(few, above=above, flags=6), counts_file(few, above=above, flags=0)
    wrong["no sums though asked for"] = counts_file(few)
    wrong["a head with sums, and none"] = counts_file(few, flags=2)
    wrong["a byte over 2 MiB of sums"] = padded(62, 2 ** 21 + 1, above=ones[1])
    wrong = {name: (data, SUMS) for name, data in wrong.items()}
    wrong["sums nobody asked for"] = (counts_file(few, above=above), HERE)
    wrong["sums for an address with another word"] = (counts_file(few, above=above), HERE + "&proof=1")
    return right, wrong


LAT, LON = (39.904, 116.367)  # near REF: every spot is on a screen of 1,200 x 800 pixels at zoom 12, or just beside it


def test_the_worker_takes_every_right_file_and_refuses_every_wrong_one():
    """catches: a tile that was cut short, damaged on its way or written by other rules than docs/FORMAT.md says, painted as if it were right; or numbers put in the wrong pixels, or cut to 8, 16 or 32 bits (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    cases = [case for case in json.loads((GOLDEN / "manifest.json").read_text())["cases"] if case["kind"] == "counts"]
    right, wrong = [c for c in cases if c["expect"] == "ok"], [c for c in cases if c["expect"] != "ok"]
    assert len(right) >= 6 and len(wrong) >= 10, (len(right), len(wrong))
    files = {case["name"]: (GOLDEN / case["file"]).read_bytes() for case in cases}
    header = bytearray(files["counts_c5_checkerboard_zlib"])
    whole = bytes(header)
    for name, at in (("magic", 0), ("header", 9), ("zoom", 12), ("x", 16), ("time", 24), ("points", 40), ("largest", 48), ("sum", 60), ("body", 90)):
        damaged = bytearray(whole)
        damaged[at] ^= 1
        files[f"one bit of the {name}"] = bytes(damaged)
    files["cut short"], files["empty"], files["only a header"], files["not even that"] = whole[:-1], b"", whole[:80], whole[:79]

    def address(data):
        """The one that a file of the format's examples belongs to"""
        z, flags, _, x, y, t0, t1 = struct.unpack_from("<BBHIIqq", data.ljust(80, b"\0"), 12)
        return f"/tiles/a/{z}/{x}/{y}.counts" + (f"?t0={t0}&t1={t1}&v=0" if flags & 1 else "?v=0") + ("&of=speed" if flags & 2 else "")
    files = {name: (data, address(whole if name.startswith(("one bit", "cut", "empty", "only", "not")) else data)) for name, data in files.items()}
    ours, bad = of_every_kind()
    files |= {name: (counts_file(numbers), HERE) for name, numbers in ours.items()} | {name: (f if type(f) is tuple else (f, HERE)) for name, f in bad.items()}
    files["with times"] = (counts_file({7: 3}, flags=1, t0=-60, t1=2 ** 40), f"/tiles/a/5/21/30.counts?t0=-60&t1={2 ** 40}")  # and no version
    files["1 MiB"] = (padded(72, 2 ** 20), HERE)
    ours |= {"with times": {7: 3}, "1 MiB": dict.fromkeys(range(72), 1)}
    summed, bad_sums = with_sums()
    files |= {name: (data, SUMS) for name, (_, _, _, data) in summed.items()} | bad_sums
    files["with times and sums"] = (counts_file({7: 3}, above={7: 5}, flags=3, t0=-60, t1=61), "/tiles/a/5/21/30.counts?t0=-60&t1=61&where=type%3AShip&of=speed&v=0")
    summed["with times and sums"] = ({7: 3}, {7: 5}, 0, b"")
    with tempfile.TemporaryDirectory() as tmp:
        with step28.Server(step28.build_from_rows(pathlib.Path(tmp), "one", [(1, 2, EPOCH)], step=1)) as server, browser.Browser() as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/")
            chrome.wait(SETTLED)
            answers = chrome.js("""(async () => {
                const files = %s, worker = new Worker("/unpack.js"), out = {}, names = Object.keys(files);
                const answer = new Promise((done, failed) => {
                    worker.onerror = () => failed(new Error("the worker ended"));
                    worker.onmessage = ({data: {id, tile, error}}) => {
                        out[names[id]] = error ? {error} : {points: tile.points, max: tile.max, kind: tile.counts.constructor.name,
                            pixels: [...tile.counts].flatMap((n, i) => n ? [[i, n]] : []), decimals: tile.decimals, weight: tile.weight, sums: tile.sums &&
                            {kind: tile.sums.constructor.name, rest: tile.sums.some((n, i) => n && !tile.counts[i]), each: [...tile.sums].flatMap((n, i) => tile.counts[i] ? [[i, n]] : [])}};
                        if (Object.keys(out).length === names.length) done(out);
                    };
                });
                names.forEach((name, id) => {
                    const file = Uint8Array.from(atob(files[name][0]), (c) => c.charCodeAt(0)).buffer;
                    worker.postMessage({id, file, path: files[name][1]}, [file]);
                });
                return answer;
            })()""" % json.dumps({name: [base64.b64encode(data).decode(), path] for name, (data, path) in files.items()}))
            assert not chrome.problems(), chrome.problems()
    kinds, sum_kinds = set(), set()

    def by_rows(numbers):
        """{place in Morton order: number} -> {row * 256 + column: number}; a place has the bits of its column and its row by turns"""
        return {sum((i >> 2 * b & 1) << b | (i >> 2 * b + 1 & 1) << b + 8 for b in range(8)): n for i, n in numbers.items()}

    def right_sums(name, got, sums, decimals):
        numbers = {i: float(n) for i, n in got["sums"]["each"]}  # 2^64 comes as 18446744073709552000
        assert got.get("decimals") == decimals and not got["sums"]["rest"] and numbers == by_rows({i: float(n) for i, n in sums.items()}), (name, str(got)[:300])
        weight = sum(map(abs, sums.values()))
        assert float(got["weight"]) == weight if weight < 2 ** 53 else math.isclose(got["weight"], weight, rel_tol=1e-9), (name, got["weight"], weight)
        small = all(-2 ** 31 <= n < 2 ** 31 for n in sums.values())
        assert got["sums"]["kind"] == ("Int32Array" if small else "Float64Array"), (name, got["sums"]["kind"])
        sum_kinds.add(small)
    for case in right:
        got, want = answers.pop(case["name"]), v24.format_ref.decode_counts(files[case["name"]][0])
        if want["count"] >= 2 ** 53:
            assert got == {"error": "more points than a browser can count"}, (case["name"], got)
            continue
        assert "error" not in got, (case["name"], got)
        if want["flags"] & 2:
            right_sums(case["name"], got, {i: n * want["base"] + want["sums_morton"][i] for i, n in want["nz_morton"].items()}, want["decimals"])
        else:
            assert "sums" not in got and "weight" not in got, case["name"]
        numbers = {i: n for i, n in enumerate(v24.nz_morton_to_rowmajor(want["nz_morton"])) if n}
        assert {i: n for i, n in got["pixels"]} == numbers, case["name"]
        assert (got["points"], got["max"]) == (want["count"], want["max_cell"]), (case["name"], got["points"], got["max"])
        kinds.add(got["kind"])
    for name, numbers in [*ours.items(), *((name, numbers) for name, (numbers, _, _, _) in summed.items())]:
        got = answers.pop(name)
        assert "error" not in got and dict(got["pixels"]) == by_rows(numbers), (name, str(got)[:300])
        assert (name in summed) == ("sums" in got), name
        if name in summed:
            right_sums(name, got, *summed[name][1:3])
        assert (got["points"], got["max"]) == (sum(numbers.values()), max(numbers.values(), default=0)), (name, got["points"], got["max"])
        kinds.add(got["kind"])
    assert kinds == {"Uint8Array", "Uint16Array", "Uint32Array", "Float64Array"} and sum_kinds == {False, True}, (kinds, sum_kinds)
    assert len(answers) == len(wrong) + 13 + len(bad) + len(bad_sums) and all(list(a) == ["error"] for a in answers.values()), {name: a for name, a in answers.items() if list(a) != ["error"]}
    others = {name: a["error"] for name, a in answers.items() if a["error"] != "a damaged tile"}
    for name in ("more than a browser can count", "nearly 2^64 points"):
        assert others.pop(name, "") == "more points than a browser can count", (name, answers[name])
    # The browser's own unpacking finds the rest.
    assert set(others) <= {"counts_n8_trailing_bytes", "one bit of the body", "a byte after the packed numbers", "the packed numbers cut short"}, others


def looks(chrome, points, zoom):
    """Goes through the page's looks at one place: yields what is on the screen as (name, points now, points before, color)"""
    most = points.most(zoom)
    every, early, late = points.pixels(zoom), window(3, 12), window(20, 39)

    def one(name="heat", top=most, least=1):
        return lambda n, _: shade(PALETTES[name], n, top) if n >= least else (0, 0, 0, 0)
    yield "all points", every, None, one()
    for name in ("viridis", "ice", "ink"):
        slide(chrome, "palette", name)
        yield name, every, None, one(name)
    slide(chrome, "palette", "heat")
    slide(chrome, "paint-least", 5)
    yield "at least 20 points", every, None, one(least=20)
    slide(chrome, "paint-top", 60)
    yield "brightest from fewer points on", every, None, one(top=round(most ** 0.6), least=20)
    slide(chrome, "paint-least", 0)
    slide(chrome, "paint-top", 100)
    time_window(chrome, 3, 12)
    yield "a window", points.pixels(zoom, early), None, one()
    chrome.click("#time-contrast")
    yield "a window, scaled", points.pixels(zoom, early), None, one(top=max(1, round(most * 10 / BUCKETS)))
    chrome.click("#time-contrast")
    chrome.click("#time-compare")
    before = chrome.js("state.compare")
    time_window(chrome, 20, 39)
    width = max(20, before["toIdx"] - before["fromIdx"] + 1)
    top = max(1, round(most * width / BUCKETS))
    yield "compared", points.pixels(zoom, late), points.pixels(zoom, window(before["fromIdx"], before["toIdx"])), lambda b, a: v23.expected_diff_rgba(a, b, top)
    slide(chrome, "paint-least", 1)
    yield "compared, changes of 2 and more", points.pixels(zoom, late), points.pixels(zoom, window(before["fromIdx"], before["toIdx"])), \
        lambda b, a: v23.expected_diff_rgba(a, b, top) if abs(a - b) >= 2 else (0, 0, 0, 0)


def test_every_painted_pixel_has_the_color_of_its_number_of_points():
    """catches: a pixel moved, missing or in a color that says another number; a painter (the loop, WebGL) that differs from the others and from the server's pictures; tiles left in the old colors, with the old window or of the wrong half of a comparison (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, old = data_sets(pathlib.Path(tmp))
        with step28.Server(timed, old) as server:
            def with_painter(painter):
                with browser.Browser(1000, 700, webgl=painter) as chrome:
                    if painter == "software":
                        def used(script):
                            added = chrome.call("Page.addScriptToEvaluateOnNewDocument", source=script)["identifier"]
                            chrome.open("about:blank")
                            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                            chrome.wait(SETTLED)
                            chrome.call("Page.removeScriptToEvaluateOnNewDocument", identifier=added)
                            return chrome.js("gl !== null")
                        # A card that is only computed is slower than the loop. The page asks for none, which Linux's Chrome ignores, and looks at the name.
                        assert not used("") and not used(ANY_SPEED)
                        assert used(ANY_NAME) == chrome.js("!!new OffscreenCanvas(1, 1).getContext('webgl2', {failIfMajorPerformanceCaveat: true})")
                        chrome.call("Page.addScriptToEvaluateOnNewDocument", source=ANY_WEBGL)
                        chrome.open("about:blank")
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    card = chrome.js("gl && gl.getParameter(gl.getExtension('WEBGL_debug_renderer_info').UNMASKED_RENDERER_WEBGL)")
                    assert painter == "card" or bool(card) == (painter == "software"), (painter, card)
                    names = []
                    for name, now, before, color in looks(chrome, points, ZOOM):
                        chrome.wait(SETTLED)
                        tiles = {key: base64.b64decode(text) for key, text in chrome.js(PAINTED).items()}
                        assert len(tiles) >= 12, len(tiles)
                        try:
                            near = 1 if card and before is None else 0
                            seen = sum(compare_tile(got, ZOOM, key, now, before, color, near) for key, got in tiles.items())
                        except AssertionError as error:
                            raise AssertionError(f"painter {painter}, {name}: {error}") from None
                        assert seen > 100, (painter, name, seen)
                        names.append(name)
                    assert len(names) == 10, names
                    # The same points in the old format, over the whole world, which is on the screen more than once.
                    chrome.js("location.hash = '#old/1/20/170'; 0")
                    chrome.wait("state.current.id === 'old'")
                    chrome.wait(SETTLED)
                    tiles = {key: base64.b64decode(text) for key, text in chrome.js(PAINTED).items()}
                    assert sorted(tiles) == ["1/0/0", "1/0/1", "1/1/0", "1/1/1"], sorted(tiles)
                    for key, got in tiles.items():
                        assert compare_tile(got, 1, key, points.pixels(1), None, lambda n, _: shade(PALETTES["heat"], n, points.most(1)), 1) > 100
                    # And the timeline there: each copy of the world has to show the new time.
                    chrome.js("location.hash = '#spots/1/20/170'; 0")
                    chrome.wait("state.current.id === 'spots'")
                    chrome.wait(SETTLED)
                    assert chrome.js("collectCurrentTiles(1).length") > 4
                    time_window(chrome, 3, 12)
                    chrome.wait(SETTLED)
                    for key, text in chrome.js(PAINTED).items():
                        now = points.pixels(1, window(3, 12))
                        assert compare_tile(base64.b64decode(text), 1, key, now, None, lambda n, _: shade(PALETTES["heat"], n, points.most(1)), 1) > 50
                    assert not problems(chrome) and (painter == "software" or not chrome.problems()), chrome.problems()
            side_by_side(with_painter, "none", "software", "card")


def test_numbers_of_every_size_get_the_color_of_the_rule():
    """catches: a dense pixel of billions of points in the wrong color, a change that gets its neighbor's shade because it is near the edge of one, or a number that is cut to 32 bits on its way to the graphics card (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    rng = random.Random(46)
    sizes = [n for bit in range(12, 33) for n in (2 ** bit - 1, 2 ** bit, 2 ** bit + 1)] + [int(2 ** rng.uniform(12, 32)) for _ in range(6000)]
    low = list(range(1, 4200)) + [n for n in sizes if n < 2 ** 32 - 1]
    # Of the powers of small numbers there are many counts right in the middle between two shades.
    tops = [1, 2, 4, 64, 999, 1024, 4096, 4097, 6 ** 6, 70001, 10 ** 6, 9100000, 3 ** 16, 2 ** 31 + 7, 2 ** 32 - 1, 3 * 10 ** 12]
    with tempfile.TemporaryDirectory() as tmp:
        with step28.Server(step28.build_from_rows(pathlib.Path(tmp), "one", [(1, 2, EPOCH)], step=1)) as server:
            for painter in ("none", "software"):
                with browser.Browser(webgl=painter) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=ANY_WEBGL)
                    chrome.open(f"http://127.0.0.1:{server.port}/")
                    chrome.wait(SETTLED)
                    assert chrome.js("!!gl") == (painter == "software")
                    last, huge = [2 ** 32 - 1], [2 ** 32 - 1, 2 ** 32, 2 ** 40 + 1, 2 ** 53]  # a tile with such numbers isn't for the graphics card
                    for top, more in [(top, []) for top in tops] + [(top, more) for more in (last, huge) for top in tops[-3:]]:
                        edges = [max(1, int(top ** ((k + 0.5) / 31)) + d) for k in range(31) for d in (-1, 0, 1, 2)]
                        for diff in (False, True):
                            numbers = low + [n for n in edges if n < 2 ** 32 - 1] + more
                            old = [rng.randrange(0, 2 ** 32 - n) if diff and n < 2 ** 32 else 0 for n in numbers]
                            new = [n + o for n, o in zip(numbers, old)]
                            flip = [diff and i % 2 == 1 for i in range(len(numbers))]
                            now, before = [o if f else n for n, o, f in zip(new, old, flip)], [n if f else o for n, o, f in zip(new, old, flip)]
                            painted = base64.b64decode(chrome.js("""(() => {
                                const kind = %s ? Float64Array : Uint32Array, part = (list) => {
                                    const counts = new kind(65536);
                                    counts.set(list);
                                    return {counts, max: list.reduce((a, b) => Math.max(a, b))};
                                };
                                const el = {parts: %s.map(part), look: "", classList: document.body.classList, firstChild: new OffscreenCanvas(256, 256)};
                                draw([el], %d, %s);
                                const bytes = el.firstChild.getContext("2d").getImageData(0, 0, 256, 256).data;
                                let text = "";
                                for (let i = 0; i < bytes.length; i += 32768) text += String.fromCharCode(...bytes.subarray(i, i + 32768));
                                return btoa(text);
                            })()""" % (json.dumps(more == huge), json.dumps([now, before] if diff else [now]), top, json.dumps(diff))))
                            for i, (b, a) in enumerate(zip(now, before)):
                                got = tuple(painted[4 * i:4 * i + 4])
                                want = v23.expected_diff_rgba(a, b, top) if diff else shade(PALETTES["heat"], b, top)
                                near = 1 if painter == "software" and not diff and not more and b >= 4096 else 0
                                assert max(abs(p - q) for p, q in zip(got, want)) <= near, (painter, top, diff, a, b, got, want)
                            assert not any(painted[4 * len(numbers):])


def test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking():
    """catches: a wrong number of points in view or under the mouse, at the 180 degree line, where the world repeats or beyond the poles; or a page that asks the server for numbers which it has already, when the mouse moves or the colors change (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, old = data_sets(pathlib.Path(tmp))
        rng = random.Random(7)
        places = [(ZOOM, LAT, LON), (0, 0.0, 0.0), (1, 84.0, 179.0), (2, -84.9, -179.9), (3, 10.0, 180.0), (24, *points.rows[0][1::-1])]
        for _ in range(16):
            lon, lat, _ = rng.choice(points.rows)
            places.append((rng.randrange(2, 21), lat + rng.uniform(-0.001, 0.001), lon + rng.uniform(-0.001, 0.001)))
        with step28.Server(timed, old, extra_args=["--access-log"]) as server, browser.Browser(1200, 800) as chrome:
            # The server counts for a page whose tiles take longer than a second, or a tenth of one under the mouse. Here they may take as long
            # as they need, until all are there.
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""{
                const real = setTimeout;
                window.tilesMayBeLate = true;
                window.setTimeout = (f, ms, ...more) => real(f, ms === 850 || ms === 1000 || (window.tilesMayBeLate && ms === 100) ? 60000 : ms, ...more);
            }""")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            some, windows = 0, [None, window(5, 30), window(10, 10)]
            for i, (zoom, lat, lon) in enumerate(places):
                now = windows[i % 3]
                time_window(chrome, *([0, BUCKETS - 1] if now is None else [(t - EPOCH) // STEP for t in now]))
                go(chrome, zoom, lat, lon)
                chrome.wait(SETTLED)
                left, top, right, bottom = view(chrome)
                want = points.in_view((left, top, right, bottom), zoom, now)
                chrome.wait(f"state.viewCount === {want} && document.getElementById('in-view').textContent === '{want:,}'")
                pixels, across = points.pixels(zoom, now), 256 << zoom
                near = [((x - left) % across, y - top) for x, y in pixels]
                near = [(x, y) for x, y in near if 320 <= x < 880 and 230 <= y < 620]
                for x, y in rng.sample(near, min(6, len(near))) + [(rng.randrange(320, 880), rng.randrange(230, 620)) for _ in range(2)]:
                    chrome.mouse("mouseMoved", x, y)
                    n = pixels.get(((left + x) % across, top + y), 0)
                    some += n > 0
                    said = chrome.js("document.getElementById('hover').textContent")
                    inside = 0 <= top + y < across
                    assert said == (f"{n:,} point{'' if n == 1 else 's'}" if inside else "–"), (zoom, lat, lon, x, y, said, n)
            assert some > 60, some
            # Two windows compared: both numbers of a pixel.
            time_window(chrome, 0, 9)
            chrome.click("#time-compare")
            time_window(chrome, 20, 39)
            go(chrome, ZOOM, LAT, LON)
            chrome.wait(SETTLED)
            a = chrome.js("[compareWindowA().t0, compareWindowA().t1]")
            left, top, *_ = view(chrome)
            now, before = points.pixels(ZOOM, window(20, 39)), points.pixels(ZOOM, tuple(a))
            for x, y in rng.sample([(x - left, y - top) for x, y in now if 320 <= x - left < 880 and 230 <= y - top < 620], 12):
                chrome.mouse("mouseMoved", x, y)
                b, a = now[left + x, top + y], before.get((left + x, top + y), 0)
                said = chrome.js("document.getElementById('hover').textContent")
                assert said == f"{a:,} → {b:,} ({'+' if b >= a else ''}{b - a:,})", (said, a, b)

            def requests():
                time.sleep(0.4)
                lines = [line for line in server.stderr().splitlines() if line.startswith("gpstiles access:")]
                return collections.Counter(line.split("route=")[1].split()[0] for line in lines)
            told = requests()
            assert told["counts_tile"] > 100 and not told["count"], told
            chrome.js("window.tilesMayBeLate = false; 0")
            for i in range(60):
                chrome.mouse("mouseMoved", 330 + 9 * i, 240 + 6 * i)
            for name, values in (("palette", ["viridis", "ice", "ink", "heat"]), ("paint-top", range(100, 4, -5)), ("paint-least", range(25))):
                for value in values:
                    slide(chrome, name, value)
            chrome.wait(SETTLED)
            assert requests() == told, (told, requests())
            assert not chrome.problems(), chrome.problems()


def test_a_comparison_fetches_only_the_window_that_moved():
    """catches: both halves of a comparison fetched for every step of one of them, or the colors of a pixel mixed from two versions of the data (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            a, b = window(0, 9), window(10, 19)
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}?t0={a[0]}&t1={a[1]}&t0b={b[0]}&t1b={b[1]}")
            chrome.wait(SETTLED)
            tiles = chrome.js("Object.keys(heat._tiles).length")
            asked = [p for p in chrome.js(ASKED) if p.startswith("/tiles/")]
            assert len(asked) == len(set(asked)) == 2 * tiles, (len(asked), tiles)
            for first in (15, 20):
                chrome.js("performance.clearResourceTimings(); kept.clear(); keptBytes = 0; 0")  # the tiles on the map still have their numbers
                time_window(chrome, first, first + 9)
                chrome.wait(SETTLED)
                asked = [p for p in chrome.js(ASKED) if p.startswith("/tiles/")]
                t0, t1 = window(first, first + 9)
                last = [p for p in asked if f"?t0={t0}&t1={t1}&" in p]
                assert len(last) == chrome.js("collectCurrentTiles(map.getZoom()).length") and not [p for p in asked if f"t0={a[0]}&t1={a[1]}&" in p], asked
            # A tile whose two halves are of different versions isn't painted, and is asked for again.
            chrome.js("""window.odd = 0; window.oddTime = "t0=%d&t1=%d&"; window.realFetch = window.fetch;
                window.fetch = async (path, options) => {
                    const answer = await realFetch(path, options);
                    if (!String(path).includes("/tiles/") || odd > 0 || !String(path).includes(oddTime)) return answer;
                    odd++;
                    return new Response(await answer.arrayBuffer(), {headers: {...Object.fromEntries(answer.headers), "X-Snapshot": "0123456789abcdef"}});
                }; kept.clear(); keptBytes = 0; 0""" % a)
            go(chrome, ZOOM - 1, LAT, LON)
            chrome.wait("odd === 1")
            chrome.wait(SETTLED)
            top = max(1, round(points.most(ZOOM - 1) * 10 / BUCKETS))

            def compare_all(late):
                now, before = points.pixels(ZOOM - 1, late), points.pixels(ZOOM - 1, a)
                for key, text in chrome.js(PAINTED).items():
                    compare_tile(base64.b64decode(text), ZOOM - 1, key, now, before, lambda n, m: v23.expected_diff_rgba(m, n, top))
            compare_all(window(20, 29))
            chrome.js("oddTime = 't0=%d&t1=%d&'; odd = 0" % window(24, 33))  # the same while the time moves
            time_window(chrome, 24, 33)
            chrome.wait("odd === 1")
            chrome.wait(SETTLED)
            compare_all(window(24, 33))
            assert not chrome.problems(), chrome.problems()


def test_the_legend_shows_the_colors_that_the_map_has():
    """catches: a legend with colors that no pixel has, where even one point has the brightest one, or where the fewest that are shown have; one that says nothing of the changes it hides; a slider without its number; a scale that loses a point in a browser's numbers though the whole time is shown; or a phone on which the panel covers the map that its sliders change (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        _, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)

            def bar(most, least=1):
                """-> the color at the left end of the bar, and the numbers under it, if the fullest pixel has `most` points"""
                chrome.js(f"state.current.max_pixel = Array(25).fill({most}); paint.least = {least}; updateLegend(); 0")
                return chrome.js("""(() => {
                    const canvas = Object.assign(new OffscreenCanvas(100, 1)), ink = canvas.getContext("2d"), fill = ink.createLinearGradient(0, 0, 100, 0);
                    const stops = [...getComputedStyle($("legend-bar")).backgroundImage.matchAll(/rgb\\((\\d+), (\\d+), (\\d+)\\) (-?[\\d.e+-]+)%/g)].map((m) => [m.slice(1, 4).map(Number), m[4] / 100]);
                    const i = stops.findLastIndex(([, at]) => at <= 0), [[a, from], [b, to]] = [stops[i], stops[i + 1]];
                    return [a.map((v, k) => Math.round(v + (b[k] - v) * -from / (to - from))), $("legend-min").textContent, $("legend-max").textContent];
                })()""")

            def near(color, count, most):
                return max(abs(p - q) for p, q in zip(color, shade(PALETTES["heat"], count, most)[:3])) <= 2
            for most, least, left in ((9100, 1, 1), (9100, 100, 100), (2, 1, 1), (1, 1, 1), (50, 50, 50), (50, 200, 50)):
                color, low, high = bar(most, least)
                assert near(color, left, most) and (low, high) == (f"{left:,}", f"{most:,}"), (most, least, color, low, high, shade(PALETTES["heat"], left, most))
            most = 2 ** 53 - 4  # times 40 and by 40 it is another number in a browser
            assert chrome.js(f"""state.current.max_pixel = Array(25).fill({most}); const all = {{ fromIdx: 0, toIdx: state.time.maxBucket }};
                [topFor(3, all, true, null), topFor(3, null, true, null), topFor(3, all, false, {{ fromIdx: 0, toIdx: 1 }})]""") == [most] * 3
            # The sliders show their numbers, and a comparison's legend says which changes it hides.
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            words = "['legend-title', 'legend-min', 'legend-mid', 'legend-max', 'legend-note', 'paint-least-val', 'paint-top-val'].map((id) => $(id).textContent)"
            title, _, _, _, note, least, brightest = chrome.js(words)
            assert (title, least) == ("POINTS PER PIXEL", "1") and brightest == chrome.js("fmtCompact(committedTop())") and "Hidden" not in note, (title, least, brightest, note)
            chrome.js("$('time-compare').click(); 0")
            chrome.wait("state.committedCompare && " + SETTLED)
            for index, number, hidden in ((0, "1", ""), (6, "30", "Hidden: changes under 30. ")):
                slide(chrome, "paint-least", index)
                chrome.wait(f"$('paint-least-val').textContent === '{number}'")
                top = chrome.js("fmtCompact(committedTop())")
                assert chrome.js(words) == ["CHANGE (B − A PER PIXEL)", f"-{top}", "0", f"+{top}",
                    f"{hidden}Blue = fewer · transparent = unchanged{' or hidden' if hidden else ''} · Red/Yellow = surge.", number, top], chrome.js(words)
            assert chrome.js("$('palette').disabled")
            # On a phone the panel leaves the sliders of the time free, and while a finger moves one of its own, one can look through it.
            chrome.call("Emulation.setTouchEmulationEnabled", enabled=True)
            for width, height in ((390, 844), (360, 640)):
                chrome.call("Emulation.setDeviceMetricsOverride", width=width, height=height, deviceScaleFactor=1, mobile=False)
                chrome.wait(f"innerWidth === {width}")
                chrome.js("$('side').classList.contains('open') || $('panel-toggle').click(); $('paint-least').scrollIntoView({block: 'center'}); 0")
                time.sleep(0.2)
                panel, time_from, at = chrome.js("['side', 'time-from', 'paint-least'].map((id) => { const r = $(id).getBoundingClientRect(); return [r.left, r.top, r.right, r.bottom]; })")
                assert panel[3] - panel[1] <= 0.56 * height and panel[3] <= time_from[1] and panel[1] < at[1] < at[3] < panel[3], (panel, time_from, at)
                x, y, seen = (at[0] + at[2]) / 2, (at[1] + at[3]) / 2, "[getComputedStyle($('side')).opacity, $('paint-least').value]"
                was = chrome.js(seen)[1]
                for back in (False, True):  # also if the finger ends where it began
                    chrome.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=[{"x": x, "y": y}])
                    for step in range(1, 7):
                        chrome.call("Input.dispatchTouchEvent", type="touchMove", touchPoints=[{"x": x + 10 * step, "y": y}])
                    chrome.wait("getComputedStyle($('side')).opacity === '0.4'")
                    assert chrome.js("getComputedStyle($('title')).visibility") == "hidden"  # the card behind the panel would hide the map, too
                    assert chrome.js(seen)[1] != was
                    if back:
                        chrome.call("Input.dispatchTouchEvent", type="touchMove", touchPoints=[{"x": x, "y": y}])
                    chrome.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
                    chrome.wait("getComputedStyle($('side')).opacity === '1'")
            assert not chrome.problems(), chrome.problems()


def test_an_address_brings_the_colors_back():
    """catches: a link that shows other colors than the page it was copied from, or an address with nonsense in it that breaks the page (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            here = f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}"
            chrome.open(here)
            chrome.wait(SETTLED)
            assert "palette" not in chrome.js("location.hash") and "least" not in chrome.js("location.hash")
            slide(chrome, "palette", "ice")
            slide(chrome, "paint-top", 70)
            slide(chrome, "paint-least", 2)
            chrome.wait("location.hash.endsWith('?palette=ice&top=70&least=3')")
            most = points.most(ZOOM)
            assert chrome.js("['legend-min', 'legend-max', 'legend-note'].map((id) => document.getElementById(id).textContent)") == \
                ["3", f"{round(most ** 0.7):,}", "Hidden: fewer than 3. Log scale · identical across all tiles at this zoom."]
            copied = chrome.js("location.href")
            chrome.open("about:blank")
            chrome.open(copied)
            chrome.wait(SETTLED)
            assert chrome.js("[palette.value, document.getElementById('paint-top').value, document.getElementById('paint-least').value]") == ["ice", "70", "2"]
            for key, text in chrome.js(PAINTED).items():
                compare_tile(base64.b64decode(text), ZOOM, key, points.pixels(ZOOM), None,
                             lambda n, _: shade(PALETTES["ice"], n, round(most ** 0.7)) if n >= 3 else (0, 0, 0, 0))
            for asked, got in (("palette=red&top=0&least=0", ["heat", 0.05, 1]), ("palette=ink&top=1e2&least=-5", ["ink", 1, 1]),
                               ("top=9999999999&least=7", ["heat", 1, 5]), ("top=101&least=999999999", ["heat", 1, 1000000]), ("palette=&top=&least=", ["heat", 1, 1]),
                               ("top=much&least=few&palette=%00", ["heat", 1, 1])):
                chrome.open("about:blank")
                chrome.open(f"{here}?{asked}")
                chrome.wait(SETTLED)
                assert chrome.js("[paint.palette, paint.top, paint.least]") == got, (asked, chrome.js("paint"))
            # More hidden than there are points: the legend begins and ends with the most there are. The sliders say their numbers, too.
            chrome.open("about:blank")
            chrome.open(f"{here}?least=1000000")
            chrome.wait(SETTLED)
            assert chrome.js("['legend-min', 'legend-max'].map((id) => document.getElementById(id).textContent)") == [f"{most:,}"] * 2
            assert chrome.js("['paint-least', 'paint-top'].map((id) => document.getElementById(id).getAttribute('aria-valuetext'))") == ["1,000,000 points", f"{most:,} points"]
            assert not any(any(base64.b64decode(text)) for text in chrome.js(PAINTED).values())
            # An address that names a data set nobody has: the colors change, and the map with them.
            chrome.js("location.hash = '#nobody/3/0/0?palette=viridis'; 0")
            chrome.wait("paint.palette === 'viridis'")
            chrome.wait(SETTLED)
            for key, text in chrome.js(PAINTED).items():
                compare_tile(base64.b64decode(text), ZOOM, key, points.pixels(ZOOM), None, lambda n, _: shade(PALETTES["viridis"], n, most))
            assert not chrome.problems(), chrome.problems()
            # A browser from before the tiles could be unpacked says so, instead of one error for every tile.
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="delete window.DecompressionStream")
            chrome.open("about:blank")
            chrome.open(here)
            chrome.wait("document.getElementById('error').style.display === 'block'")
            time.sleep(0.5)
            assert "too old for this map. Chrome 103" in chrome.js("document.getElementById('error').textContent")
            assert not [path for path in chrome.js(ASKED) if path.startswith(("/api/", "/tiles/"))]


def test_the_page_keeps_32_mib_of_tiles_and_lets_the_longest_unused_go():
    """catches: a page that grows with every tile it has seen, asks again for one that was on the screen a moment ago, or keeps an answer that the server doesn't call final (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, old = data_sets(pathlib.Path(tmp))
        with step28.Server(timed, old) as server, browser.Browser(1000, 700) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            got = chrome.js("""(async () => {
                const first = [...kept.keys()][0], path = (i) => tilePath(state.current, `5/${i % 32}/${i >> 5}`, tileQueries()[0]);
                const ask = (path) => numbersOf(state.current, path, new AbortController().signal);
                const least = () => [...kept.values()].reduce((sum, {counts}) => sum + counts.byteLength, 0), sizes = [];
                for (let i = 0; i < 1000; i += 50) {
                    await Promise.all(Array.from({length: 50}, (_, k) => ask(path(i + k))));
                    await ask(first); // the only one that is used again and again
                    sizes.push([least(), keptBytes]);
                }
                const asked = performance.getEntriesByType("resource").map((e) => e.name.slice(location.origin.length)), before = asked.length;
                const last = await ask(path(999)), again = performance.getEntriesByType("resource").length;
                await ask(path(0));
                return {sizes, first: asked.filter((p) => p === first).length, there: kept.has(first), last: last.points, again: again - before,
                    early: performance.getEntriesByType("resource").length - again, gone: !kept.has(path(1)), tiles: kept.size};
            })()""")
            assert all(real == said <= 32 << 20 for real, said in got["sizes"]), got["sizes"]
            assert got["sizes"][-1][0] > (32 << 20) - (512 << 10) and got["tiles"] >= 400, got
            assert (got["first"], got["there"], got["again"], got["early"], got["gone"]) == (1, True, 0, 1, True), got
            assert got["last"] == sum(n for (x, y), n in points.pixels(5).items() if (x >> 8, y >> 8) == (999 % 32, 999 >> 5))
            # The old format has no version, so its tiles aren't kept: the file may be another one tomorrow.
            kept = chrome.js("kept.size")
            chrome.js("location.hash = '#old/2/0/0'; 0")
            chrome.wait("state.current.id === 'old'")
            chrome.wait(SETTLED)
            assert chrome.js("kept.size") == kept and not chrome.js("[...kept.keys()].some((k) => k.includes('/old/'))")
            assert not chrome.problems(), chrome.problems()


FAULTS = {  # what comes instead of a tile, and what the page says then
    "a damaged file": ("""async (answer) => { const bytes = new Uint8Array(await answer.arrayBuffer()); bytes[bytes.length >> 1] ^= 4; return new Response(bytes, answer); }""",
                       "Tile error: "),
    "another place's": ("""async (answer, path) => realFetch(path.replace(KEY, NEXT))""", "Tile error: a damaged tile"),
    "another time's": ("""async (answer, path) => new Response(await (await realFetch(path.split("?")[0] + "?t0=%d&t1=%d")).arrayBuffer(), answer)"""
                       % window(1, 2), "Tile error: a damaged tile"),
    "an error": ("""async () => new Response("no", {status: 500})""", "Tile error: HTTP 500"),
    "nothing": ("""async () => { throw new TypeError("Failed to fetch"); }""", "Tile requests fail: is the server running?"),
}


def test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place():
    """catches: numbers of a damaged file or of another tile on the map; a place that looks empty because its tile didn't come, or whose stripes nobody can see; a count of the view or under the mouse that leaves such a tile out without a word; or a page that goes on complaining when all is well again (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        key, beside = f"{ZOOM}/{REF[0] >> 8}/{REF[1] >> 8}", f"{ZOOM}/{(REF[0] >> 8) + 1}/{REF[1] >> 8}"
        most, every = points.most(ZOOM), points.pixels(ZOOM)

        def said(chrome, now, message, x, y):
            """The view and the pixel under the mouse have the server's numbers, and the page says what is wrong"""
            left, top, *_ = view(chrome)
            chrome.mouse("mouseMoved", x - 1, y)
            chrome.mouse("mouseMoved", x, y)
            n = points.pixels(ZOOM, now)[left + x, top + y]
            chrome.wait(f"document.getElementById('hover').textContent === '{n:,} point{'' if n == 1 else 's'}'")
            chrome.wait(f"document.getElementById('in-view').textContent === '{points.in_view(view(chrome), ZOOM, now):,}'")
            assert chrome.js("document.getElementById('error').textContent").startswith(message)
            assert chrome.js("getComputedStyle(document.getElementById('error')).display") == "block"

        def right(chrome, now):
            for name, text in chrome.js(PAINTED).items():
                if name != key or chrome.js("!fault"):
                    compare_tile(base64.b64decode(text), ZOOM, name, points.pixels(ZOOM, now), None, lambda n, _: shade(PALETTES["heat"], n, most))
        with step28.Server(timed) as server:
            tile = f"document.querySelector('#map .heat-tile[data-tile=\"{key}\"]')"

            def with_fault(name):
                instead, message = FAULTS[name]
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW + f"window.KEY = '/{key}.'; window.NEXT = '/{beside}.';")
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM - 1}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    chrome.js("fault = async (path, options) => path.includes(KEY) ? (%s)(await realFetch(path, options), path) : null; 0" % instead)
                    go(chrome, ZOOM, LAT, LON)
                    chrome.wait(f"{tile}?.classList.contains('failed')")
                    chrome.wait(f"{tile}.checkVisibility({{checkOpacity: true, checkVisibilityCSS: true}}) && getComputedStyle({tile}).opacity === '1'")  # faded in
                    assert "linear-gradient" in chrome.js(f"getComputedStyle({tile}).backgroundImage"), name
                    assert not any(base64.b64decode(chrome.js(PAINTED)[key])), name
                    left, top, *_ = view(chrome)
                    x, y = free_place(chrome, [(x - left, y - top) for x, y in every if f"{ZOOM}/{x >> 8}/{y >> 8}" == key and points.pixels(ZOOM, window(0, 20))[x, y]])
                    said(chrome, None, message, x, y)
                    assert [p for p in chrome.js(ASKED) if "/count?" in p], name  # the server knows it
                    assert chrome.js("!document.querySelector('#map.behind')"), name  # all the other tiles are right
                    right(chrome, None)
                    if name == "an error":  # also if somebody has made the numbers' layer faint: there are stripes in the picture of the screen
                        slide(chrome, "heat-opacity", 25)
                        red = seen(chrome, tile)
                        assert len(red) > 300 and max(red) - min(red) >= 40, (len(red), min(red), max(red))
                        slide(chrome, "heat-opacity", 90)
                    # The timeline asks for the tile again. As long as it doesn't come, the picture before stays, pale, and the page says so.
                    chrome.js("wait = () => 2000; window.told = []; new MutationObserver(() => told.push($('insight-line').textContent)).observe($('insight-line'), {childList: true}); 0")
                    at_once(chrome, 0, 20)
                    chrome.wait("state.behind.startsWith('Tiles failed')")
                    assert any(text.startswith("Loading… the pale map") for text in chrome.js("told")), (name, chrome.js("told"))
                    chrome.js("wait = () => 0; 0")
                    assert chrome.js("getComputedStyle(document.querySelector('#map .heat-layer')).filter") == "grayscale(1) opacity(0.5)", name
                    assert chrome.js("document.getElementById('insight-line').textContent").startswith("Tiles failed to load"), name
                    said(chrome, window(0, 20), message, x, y)
                    right(chrome, None)
                    # Back to the time of the picture: it isn't pale any more, though the tile is still missing.
                    at_once(chrome, 0, BUCKETS - 1)
                    chrome.wait("!document.querySelector('#map.behind') && !scrub.run")
                    assert chrome.js(f"{tile}.classList.contains('failed') && !document.getElementById('insight-line').textContent.includes('failed')"), name
                    said(chrome, None, message, x, y)
                    # Away from it and back before the other time has failed: what is on the map is what was asked for last.
                    chrome.js("wait = () => 400; ended.length = 0; 0")
                    at_once(chrome, 0, 22)
                    at_once(chrome, 0, BUCKETS - 1)
                    chrome.wait("!scrub.run && !scrub.pending")
                    assert chrome.js("[state.behind, !!document.querySelector('#map.behind'), upToDate()]") == ["", False, True], name
                    said(chrome, None, message, x, y)
                    chrome.js("wait = () => 0; 0")
                    chrome.js("fault = null; map.panBy([3, 0], {animate: false}); 0")  # any move asks again
                    chrome.wait(SETTLED)
                    assert not chrome.js("document.querySelector('#map .failed, #map.behind')"), name
                    assert chrome.js("document.getElementById('error').style.display") == "none", name
                    right(chrome, None)
                    time_window(chrome, 0, 21)
                    chrome.wait(SETTLED)
                    right(chrome, window(0, 21))
                    chrome.wait(f"document.getElementById('in-view').textContent === '{points.in_view(view(chrome), ZOOM, window(0, 21)):,}'")
                    assert not chrome.errors and not chrome.violations(), (chrome.errors, chrome.violations())

            def all_seen(chrome):
                """No tile on the screen looks like an empty place: it is painted, or striped. -> how many are striped"""
                chrome.wait("!scrub.run && !scrub.pending && collectCurrentTiles(map.getZoom()).every(({el}) => el.look || el.classList.contains('failed'))", timeout=6)
                return chrome.js("collectCurrentTiles(map.getZoom()).filter(({el}) => el.classList.contains('failed')).length")

            def well_again(chrome):
                chrome.js("fault = null; map.panBy([3, 0], {animate: false}); 0")
                chrome.wait(SETTLED)
                assert all_seen(chrome) == 0
                right(chrome, None)

            def from_the_first_on(_):  # the page has shown nothing yet, and nobody moves the map or the time
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW + f"fault = async (path) => (path.includes('/{key}.') ? new Response('no', {{status: 500}}) : null);")
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                    chrome.wait("document.getElementById('error').textContent === 'Tile error: HTTP 500'")
                    assert all_seen(chrome) == 1 and chrome.js(f"{tile}.classList.contains('failed')")
                    right(chrome, None)
                    well_again(chrome)

            def with_a_new_version(_):  # it comes while the map goes somewhere else, and one of its tiles can't be had
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW + """window.was = window.is = ""; { const real = window.fetch; window.fetch = async (path, options) => {
                        const answer = await real(is ? String(path).replace(is, was) : path, options);
                        if (!is || !answer.ok) return answer;
                        const headers = new Headers(answer.headers);
                        if (headers.has("X-Snapshot")) headers.set("X-Snapshot", is);
                        return new Response(path === "/api/datasets" ? (await answer.text()).replaceAll(was, is) : answer.body, {status: answer.status, headers});
                    }; }""")
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM - 1}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    chrome.js(f"was = state.current.v; is = '0123456789abcdef'; fault = async (path) => (path.includes('/{key}.') ? new Response('no', {{status: 500}}) : null); 0")
                    go(chrome, ZOOM, LAT, LON)
                    chrome.wait("state.current.v === is && document.getElementById('error').textContent === 'Tile error: HTTP 500'")
                    assert all_seen(chrome) >= 1
                    well_again(chrome)
            parts = {None: from_the_first_on, 0: with_a_new_version}
            side_by_side(lambda case: parts.get(case, with_fault)(case), *FAULTS, *parts)


def label(at):
    return time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(at))


def test_the_map_shows_one_time_at_once_and_the_page_says_which():
    """catches: a picture that is one step behind the time written under it; tiles of two times next to each other; Play that begins with the wrong window because another one was still on its way; a slow window that comes after the one chosen later, or keeps it waiting; or a picture of before that looks like the one that was asked for (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        most = points.most(ZOOM)
        sample = """(() => ({label: ["time-from-label", "time-to-label"].map((id) => document.getElementById(id).textContent), tiles: PAINTED, playing,
            window: state.committedWin && [state.committedWin.t0, state.committedWin.t1], scaled: state.committedContrast, button: document.querySelector("#switch button").getBoundingClientRect().y, view: document.getElementById("in-view").textContent,
            others: collectCurrentTiles(map.getZoom()).filter(({el}) => el.look && el.dataset.q !== state.committedQ).length}))()""".replace("PAINTED", PAINTED)

        def right(shot, now):
            top = max(1, math.floor(most * ((now[1] - now[0]) // STEP + 1) / BUCKETS + 0.5)) if shot["scaled"] else most
            for name, text in shot["tiles"].items():
                compare_tile(base64.b64decode(text), ZOOM, name, points.pixels(ZOOM, now), None, lambda n, _: shade(PALETTES["heat"], n, top))
        with step28.Server(timed) as server:
            def with_play(chrome):
                button = chrome.js(sample)["button"]
                # Whatever the card says, the buttons under it stay where they are.
                assert chrome.js("""["…", "15k in view (53%)", "Tiles failed to load. Move the pale map, which is still the one before, to try again."].map((text) => {
                    const line = document.getElementById("insight-line"), was = line.textContent;
                    line.textContent = text;
                    const at = document.querySelector("#switch button").getBoundingClientRect().y;
                    line.textContent = was;
                    return at;
                })""") == [button] * 3 and button > 50, button
                # Play is pressed while another window is on its way.
                chrome.js("wait = () => 300; 0")
                at_once(chrome, 5, 9)
                at_once(chrome, 0, BUCKETS - 1)
                chrome.click("#time-play")
                shot = chrome.js(sample)  # until the first frame comes, the old picture keeps its time
                assert shot["playing"] and shot["label"] == [label(t) for t in shot["window"] or window(0, BUCKETS - 1)], (shot["label"], shot["window"])
                chrome.wait("frames.length >= 6")
                wide = 3  # buckets, of the 40 there are: a twelfth
                started = chrome.js("frames").index(list(window(0, wide)))
                assert chrome.js("frames")[started:started + 4] == [list(window(i, i + wide)) for i in range(4)], chrome.js("frames")
                shots = []
                for i in range(18):  # whenever one looks, and whatever else is clicked or not, the time that is written there is that of the picture
                    if i < 12 and i % 2:
                        chrome.js("$(%s).click(); 0" % json.dumps(["time-loop", "time-contrast", "time-speed"][i // 2 % 3]))
                    shots.append(chrome.js(sample))
                    time.sleep(0.11)
                assert chrome.js("[playLoop, state.contrast, playSpeedIdx]") == [False, False, 2]
                assert len({str(shot["window"]) for shot in shots}) >= 3, [shot["window"] for shot in shots]
                for shot in shots:
                    assert shot["playing"] and shot["others"] == 0 and shot["label"] == [label(t) for t in shot["window"]], (shot["label"], shot["window"])
                    assert shot["button"] == button, (shot["button"], button)  # nothing jumps while the numbers change
                    right(shot, tuple(shot["window"]))
                chrome.click("#time-play")
                chrome.js("wait = () => 0; 0")
                chrome.wait(SETTLED)
                # It is stopped between two frames, when nothing is on its way: the picture's numbers are here, and nobody needs to be asked.
                chrome.js("""new Promise((done) => {
                    playSpeedIdx = 2; // four frames a second
                    addEventListener("gpstiles:frame", () => setTimeout(() => { performance.clearResourceTimings(); $("time-play").click(); done(0); }, 60), {once: true});
                    $("time-play").click();
                })""")
                shot = chrome.js(sample)
                assert not shot["playing"] and shot["view"] == f"{points.in_view(view(chrome), ZOOM, tuple(shot['window'])):,}", (shot["view"], shot["window"])
                time.sleep(1.2)
                assert not [path for path in chrome.js(ASKED) if "/count?" in path], chrome.js(ASKED)

            def with_slow_tiles(chrome):
                # A window whose tiles take forever, and then another one.
                chrome.js("frames.length = 0; ended.length = 0; wait = (path) => path.includes('t0=%d&') ? 30000 : 0; 0" % window(7, 11)[0])
                at_once(chrome, 7, 11)
                time.sleep(0.3)
                at_once(chrome, 20, 29)
                chrome.wait(SETTLED)  # it waits for 20 s at most
                shot = chrome.js(sample)
                assert chrome.js("frames") == [list(window(20, 29))], chrome.js("frames")
                assert len(chrome.js("ended")) == len(shot["tiles"]), (chrome.js("ended"), len(shot["tiles"]))  # nobody waits for these any more
                right(shot, window(20, 29))
                # One that takes long: the picture before stays, and after a second it is pale, with the numbers of the time that was asked for.
                chrome.js("wait = (path) => path.includes('t0=%d&') ? Infinity : 0; frames.length = 0; 0" % window(12, 18)[0])
                left, top, *_ = view(chrome)
                now = points.pixels(ZOOM, window(12, 18))
                x, y = next((x - left, y - top) for (x, y), n in now.items() if n != points.pixels(ZOOM, window(20, 29))[x, y]
                            and 330 <= x - left < 670 and 240 <= y - top < 520)
                chrome.mouse("mouseMoved", x, y)
                chrome.js("""window.noted = []; new MutationObserver(() => noted.push([$("in-view").textContent, state.behind])).observe($("in-view"), {childList: true}); 0""")
                at_once(chrome, 12, 18)
                count = points.in_view(view(chrome), ZOOM, window(12, 18))
                chrome.wait(f"document.getElementById('in-view').textContent === '{count:,}'")
                chrome.wait(f"document.getElementById('hover').textContent === '{now[left + x, top + y]:,} point{'' if now[left + x, top + y] == 1 else 's'}'")
                assert chrome.js("[document.querySelector('#map .heat-layer')].map((l) => getComputedStyle(l).filter)[0]") == "grayscale(1) opacity(0.5)"
                assert chrome.js("[$('insight-line').textContent, $('insight-line').ariaLive]") == ["Loading… the pale map is still the one before.", "polite"]
                assert chrome.js("noted[0]") == ["…", ""], chrome.js("noted")  # that comes first, while the map isn't pale yet
                shot = chrome.js(sample)
                assert shot["window"] == list(window(20, 29)) and not chrome.js("frames"), (shot["window"], chrome.js("frames"))
                right(shot, window(20, 29))
                # Moved meanwhile, the map gets its new tiles for the time of the picture: no empty places, and no two times side by side.
                chrome.js("performance.clearResourceTimings(); map.panBy([300, 200], {animate: false}); 0")
                here = "collectCurrentTiles(map.getZoom())"
                chrome.wait(f"{here}.length === tilesOnScreen().length && {here}.every(({{el}}) => el.look)")
                shot, count = chrome.js(sample), points.in_view(view(chrome), ZOOM, window(12, 18))
                assert shot["window"] == list(window(20, 29)) and not chrome.js("frames") and shot["others"] == 0, (shot["window"], chrome.js("frames"))
                right(shot, window(20, 29))
                chrome.wait(f"document.getElementById('in-view').textContent === '{count:,}'")  # of the time that is set; the server is asked at once
                asked, tiles = (chrome.js("performance.getEntriesByType('resource').filter((e) => e.name.includes(%s)).map((e) => e.startTime)" % what)
                                for what in ("`/count?${viewBoxes()[0]}&`", "'/tiles/'"))
                assert asked and tiles and min(asked) - min(tiles) < 700, (asked, tiles)
                chrome.js("go()")
                chrome.wait(SETTLED)
                assert chrome.js("[getComputedStyle(document.querySelector('#map .heat-layer')).filter, $('insight-line').ariaLive]") == ["none", "off"]
                shot = chrome.js(sample)
                assert shot["view"] == f"{count:,}" and shot["label"] == [label(t) for t in window(12, 18)], (shot["view"], shot["label"])
                right(shot, window(12, 18))
                # Somebody drags the time for longer than a second, and nothing comes: the map turns pale all the same, and no number is of another time.
                chrome.js("$('time-compare').click(); 0")
                chrome.wait("state.committedCompare && " + SETTLED)
                for comparing in (True, False):
                    chrome.js("""new Promise((done) => {
                        wait = () => Infinity; window.at = 0; window.pale = [];
                        const look = () => { if (state.behind) pale.push([state.time.fromIdx, state.time.toIdx, $("in-view").textContent]); };
                        const turned = new MutationObserver(look); // also at the very moment when it turns pale
                        turned.observe($("map"), {attributes: true, attributeFilter: ["class"]});
                        const from = $("time-from"), start = performance.now(), end = setInterval(() => {
                            look();
                            if (pale.length > 5 || performance.now() - start > 15000) { clearInterval(end); turned.disconnect(); done(0); return; }
                            from.value = FIRST + at++ % 9;
                            from.dispatchEvent(new Event("input", {bubbles: true}));
                            look();
                        }, 100);
                    })""".replace("FIRST", "1" if comparing else "11"))  # never the time that the map shows
                    pale = chrome.js("pale")
                    assert len(pale) > 5 and chrome.js("at") > 9, (comparing, chrome.js("at"), pale)
                    for start, end, text in pale:
                        assert text in ("…", f"{points.in_view(view(chrome), ZOOM, window(start, end)):,}"), (comparing, pale)
                    # Without the heat layer there is no pale map to speak of.
                    assert chrome.js("[!!state.behind, $('insight-line').textContent.startsWith('Loading')]") == [True, True]
                    chrome.js("$('show-heat').click(); 0")
                    assert chrome.js("[state.behind, $('insight-line').textContent.startsWith('Loading')]") == ["", False]
                    chrome.js("$('show-heat').click(); 0")
                    chrome.js("go()")
                    chrome.wait(SETTLED)
                    if comparing:
                        chrome.js("$('time-compare').click(); 0")
                        chrome.wait("!state.committedCompare && " + SETTLED)
                # The browser window grows while a time is on its way: its new tiles belong to the picture, too.
                chrome.js("wait = () => 500; 0")
                at_once(chrome, 22, 33)
                chrome.call("Emulation.setDeviceMetricsOverride", width=1500, height=1000, deviceScaleFactor=1, mobile=False)
                chrome.wait("map.getSize().x === 1500")
                chrome.wait(SETTLED)
                shot = chrome.js(sample)
                assert len(shot["tiles"]) == chrome.js("tilesOnScreen().length") >= 24, (len(shot["tiles"]), chrome.js("tilesOnScreen().length"))
                right(shot, window(22, 33))
                assert shot["view"] == f"{points.in_view(view(chrome), ZOOM, window(22, 33)):,}", shot["view"]

            def part(job):
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW + """window.frames = [];
                        window.addEventListener("gpstiles:frame", (e) => { if (e.detail.fetched) frames.push([e.detail.t0, e.detail.t1]); });""")
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    job(chrome)
                    assert not chrome.problems(), chrome.problems()
            side_by_side(part, with_play, with_slow_tiles)


def test_no_tile_of_another_time_waits_beside_the_screen():
    """catches: tiles that were just outside of the screen while the time changed, and come back with their old numbers when the map is moved, on the picture and under the mouse; or a place asked for twice at the same time (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        most, late = points.most(ZOOM), window(25, 39)
        with step28.Server(timed) as server, browser.Browser(1400, 900) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW)
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            tiles = "Object.values(heat._tiles).filter(({el}) => el.dataset.q)"
            for height in (300, 520):  # one or two rows of tiles go out of the screen, and stay on the map
                time_window(chrome, 0, BUCKETS - 1)
                chrome.wait(SETTLED)
                chrome.js(f"map.panBy([0, -{height}], {{animate: false}}); 0")
                chrome.wait(SETTLED)
                assert chrome.js(f"{tiles}.length - collectCurrentTiles({ZOOM}).length") >= 6 * (height // 256)
                time_window(chrome, 25, 39)
                chrome.wait(SETTLED)
                chrome.js("wait = () => Infinity; kept.clear(); keptBytes = 0; performance.clearResourceTimings(); 0")
                # Moved back: what isn't here yet is empty, everything else is of the new time.
                assert chrome.js(f"map.panBy([0, {height}], {{animate: false}}); {tiles}.every(({{el}}) => el.dataset.q === state.committedQ)")
                left, top, *_ = view(chrome)
                time.sleep(0.2)
                painted = {key: base64.b64decode(text) for key, text in chrome.js(PAINTED).items()}
                empty = [key for key, pixels in painted.items() if not any(pixels)]
                assert len(empty) >= 6 * (height // 256), (height, empty)
                for key, pixels in painted.items():
                    if key not in empty:
                        compare_tile(pixels, ZOOM, key, points.pixels(ZOOM, late), None, lambda n, _: shade(PALETTES["heat"], n, most))
                x, y = free_place(chrome, [(x - left, y - top) for (x, y), n in points.pixels(ZOOM).items()
                                           if n != points.pixels(ZOOM, late)[x, y] and f"{ZOOM}/{x >> 8}/{y >> 8}" in empty])
                n = points.pixels(ZOOM, late)[left + x, top + y]
                chrome.mouse("mouseMoved", x, y)
                chrome.wait(f"document.getElementById('hover').textContent === '{n:,} point{'' if n == 1 else 's'}'")
                chrome.js("go()")
                chrome.wait(SETTLED)
                for key, text in chrome.js(PAINTED).items():
                    compare_tile(base64.b64decode(text), ZOOM, key, points.pixels(ZOOM, late), None, lambda n, _: shade(PALETTES["heat"], n, most))
                asked = [path for path in chrome.js(ASKED) if path.startswith("/tiles/")]
                assert len(asked) == len(set(asked)) >= 6 * (height // 256), (len(asked), len(set(asked)))  # the tile and the frame wait for the same request
            assert not chrome.problems(), chrome.problems()


def test_half_a_pixel_is_counted_once():
    """catches: a wrong number of points in view or under the mouse, or none at all, after a finger has left the map between two pixels, as on every screen with more than one dot for a pixel (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        rng, dense = random.Random(12), [at for at, _ in points.pixels(ZOOM).most_common(12)]

        def near(left, top):
            return [(x - left, y - top) for x, y in points.pixels(ZOOM) if 330 <= x - left < 670 and 240 <= y - top < 520]
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Emulation.setDeviceMetricsOverride", width=1000, height=700, deviceScaleFactor=2, mobile=False)
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            moved, fractions = 0, set()
            for dx, dy in ((40.5, 10.25), (-33.75, 61.5), (0.5, -20.5), (120.25, 0.75)):
                chrome.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=[{"x": 500, "y": 380}])
                for part in (0.3, 0.7, 1, 1, 1):  # it rests at the end, so the map doesn't roll on
                    chrome.call("Input.dispatchTouchEvent", type="touchMove", touchPoints=[{"x": 500 + dx * part, "y": 380 + dy * part}])
                    time.sleep(0.05)
                chrome.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
                chrome.wait(SETTLED)
                corner = "(() => { const {min} = map.getPixelBounds(); return [min.x, min.y]; })()"
                x0, y0 = chrome.js(corner)
                # A pixel with many points goes exactly into the corner of the screen: who rounds in another way leaves it out, or counts others.
                dense.append(dense.pop(0))
                left, top = next(at for at in dense if len(near(*at)) >= 5)
                chrome.js(f"map.panBy([{left - math.floor(x0 + 0.5)}, {top - math.floor(y0 + 0.5)}], {{animate: false}}); 0")
                chrome.wait(SETTLED)
                x0, y0 = chrome.js(corner)
                assert (left, top) == (math.floor(x0 + 0.5), math.floor(y0 + 0.5)), (left, top, x0, y0)
                moved += x0 % 1 > 0 and y0 % 1 > 0
                fractions |= {x0 % 1 < 0.5, y0 % 1 < 0.5}
                want = points.in_view((left, top, left + 1000, top + 700), ZOOM)
                chrome.wait(f"document.getElementById('in-view').textContent === '{want:,}'")
                assert chrome.js("countBoxes(viewBoxes()).then(({count}) => count)") == want  # what the server counts in its place
                for x, y in rng.sample(near(left, top), 5):
                    x, y = x + left - x0 + rng.uniform(0.05, 0.95), y + top - y0 + rng.uniform(0.05, 0.95)
                    chrome.mouse("mouseMoved", x, y)
                    at = chrome.js("[mouseAt.x, mouseAt.y]")  # as exact as the browser says it
                    n = points.pixels(ZOOM)[math.floor(x0 + at[0]), math.floor(y0 + at[1])]
                    assert chrome.js("document.getElementById('hover').textContent") == f"{n:,} point{'' if n == 1 else 's'}", (x0, y0, x, y, at)
            assert moved >= 3 and fractions == {True, False}, (moved, fractions)
            assert not chrome.problems(), chrome.problems()


def test_the_server_counts_the_view_when_the_tiles_are_late_or_cannot_be_read():
    """catches: no number of points in view, for as long as slow tiles take or for good if the browser starts no worker; or a page that then says nothing (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=SLOW + "wait = () => Infinity;")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait("state.current && map.getZoom() === %d" % ZOOM)
            want = points.in_view(view(chrome), ZOOM)
            chrome.wait(f"document.getElementById('in-view').textContent === '{want:,}'")
            assert not chrome.js(SETTLED) and len([p for p in chrome.js(ASKED) if "/count?" in p]) == 1
            chrome.js("go()")
            chrome.wait(SETTLED)
            chrome.js("performance.clearResourceTimings(); 0")
            go(chrome, ZOOM + 1, LAT, LON)
            chrome.wait(SETTLED)
            chrome.wait(f"document.getElementById('in-view').textContent === '{points.in_view(view(chrome), ZOOM + 1):,}'")
            assert not [p for p in chrome.js(ASKED) if "/count?" in p]
            assert not chrome.problems(), chrome.problems()
            # And without the worker that unpacks the tiles.
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="wait = () => 0;" + NO_WORKER)
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(f"document.getElementById('in-view').textContent === '{want:,}'")
            chrome.wait("document.querySelectorAll('#map .heat-tile.failed').length >= 12")
            assert "unpack.js doesn't run" in chrome.js("document.getElementById('error').textContent")
            # Or with one that ends when the first tiles are on their way to it.
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="window.Worker = class { terminate() {} postMessage() { setTimeout(() => this.onerror(), 300); } };")
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(f"document.getElementById('in-view').textContent === '{want:,}'")
            chrome.wait("collectCurrentTiles(map.getZoom()).length >= 12 && collectCurrentTiles(map.getZoom()).every(({el}) => el.classList.contains('failed'))")


def test_nothing_waits_for_an_answer_that_never_comes():
    """catches: Play that stands still for good because one tile never comes, or stops in the middle; a place that looks empty meanwhile; a worker that has died without a word and keeps every second tile for itself; or a count that is refused again and again and asks for everything anew each time (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        most, key = points.most(ZOOM), f"{ZOOM}/{REF[0] >> 8}/{REF[1] >> 8}"

        def right(chrome, now=None):
            for name, text in chrome.js(PAINTED).items():
                compare_tile(base64.b64decode(text), ZOOM, name, points.pixels(ZOOM, now), None, lambda n, _: shade(PALETTES["heat"], n, most))
        with step28.Server(timed) as server:
            tile = f"document.querySelector('#map .heat-tile[data-tile=\"{key}\"]')"
            # No answer at all, or one that stops in the middle, until the page gives up: with the error that Safari and Firefox have then,
            # whatever reason the page gave. (Chrome's is the reason.)
            script = SLOW + """
                window.silence = (path, { signal }) => new Promise((done, failed) => signal.addEventListener("abort", () => failed(new DOMException("Fetch is aborted", "AbortError"))));
                window.half = async (path, options) => Object.assign(await realFetch(path, options), { arrayBuffer: () => silence(path, options) });
                window.dead = -1; window.made = 0; { const Real = Worker; window.Worker = class extends Real {
                    constructor(url) { super(url); this.number = made++; }
                    postMessage(message, files) { if (this.number !== dead) super.postMessage(message, files); }
                }; }"""

            def without_answer(how):
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=script)
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM - 1}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    assert chrome.js("patience") == 60000
                    chrome.js(f"patience = 1500; fault = (path, options) => path.includes('/{key}.') ? {how}(path, options) : null; 0")
                    go(chrome, ZOOM, LAT, LON)
                    chrome.wait(f"{tile}?.classList.contains('failed')")
                    assert chrome.js("document.getElementById('error').textContent") == "Tile error: no answer for too long", (how, chrome.js("document.getElementById('error').textContent"))
                    chrome.js("fault = null; map.panBy([3, 0], {animate: false}); 0")
                    chrome.wait(SETTLED)
                    right(chrome)
                    # The same while it plays: it stops, and says why. Before, it says that it waits.
                    chrome.js(f"window.count = 0; addEventListener('gpstiles:frame', () => count++); fault = (path, options) => count >= 3 && path.includes('/{key}.') ? {how}(path, options) : null; 0")
                    chrome.click("#time-play")
                    chrome.wait("count >= 3 && document.getElementById('insight-line').textContent === 'Loading…'")
                    assert chrome.js("playing && !document.querySelector('#map.behind')"), how  # its time is that of the picture
                    chrome.wait("!playing")
                    assert chrome.js("document.getElementById('time-play').textContent") == "Play"
                    assert chrome.js("document.getElementById('error').textContent") == "Tile error: no answer for too long", (how, chrome.js("document.getElementById('error').textContent"))
                    chrome.js("fault = null; 0")
                    at_once(chrome, 0, BUCKETS - 1)
                    chrome.wait(SETTLED)
                    assert not chrome.js("document.querySelector('#map .failed')")
                    right(chrome)

            def with_wrong_ones(_):
                with browser.Browser(1000, 700) as chrome:
                    chrome.call("Page.addScriptToEvaluateOnNewDocument", source=script)
                    chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                    chrome.wait(SETTLED)
                    chrome.js("patience = 1500; 0")
                    # A worker that takes files and never answers is replaced; whatever waited for it is asked for again with the next move.
                    chrome.js("dead = made - 1; kept.clear(); keptBytes = 0; 0")
                    at_once(chrome, 3, 30)
                    chrome.wait("document.getElementById('error').textContent.includes(\"unpack.js doesn't run\")")
                    at_once(chrome, 4, 30)
                    chrome.wait(SETTLED)
                    right(chrome, window(4, 30))
                    assert chrome.js("[unpackers.filter(Boolean).every(({jobs}) => jobs.size === 0), coming.size]") == [True, 0]
                    assert not chrome.errors, chrome.errors
                    # A server that refuses the count for the version that it names itself. The page tries it five times more.
                    chrome.js("window.lists = 0; fault = async (path) => path === '/api/datasets' && ++lists && null || (path.includes('/count?') ? new Response('no', {status: 409}) : null); 0")
                    chrome.js("location.hash = location.hash.split('?')[0] + '?box=116.3,39.88,116.4,39.92'; 0")
                    chrome.wait("document.getElementById('error').textContent === 'the server gives out two versions of this data'")
                    chrome.wait("document.getElementById('box-count').textContent === 'error 409'")
                    time.sleep(1.2)
                    assert chrome.js("lists") == 6, chrome.js("lists")
                    chrome.wait(SETTLED)
                    right(chrome)
                    chrome.js("fault = null; countBox(boxBounds); 0")
                    chrome.wait("document.getElementById('box-count').textContent.endsWith(' points')")
            side_by_side(lambda how: (with_wrong_ones if how is None else without_answer)(how), "silence", "half", None)


def test_the_map_goes_where_it_is_told_and_sees_every_pixel():
    """catches: a place from the address, the list of hotspots or the form that is ignored while a zoom is still moving, so that the next data set opens somewhere else; or points in the last column of the screen that aren't counted after the window became one pixel wider (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        other = step28.build_from_rows(pathlib.Path(tmp), "other", points.rows, step=STEP)
        with step28.Server(timed, other) as server, browser.Browser(1000, 700) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            chrome.wait("document.querySelectorAll('#hotspots-list button').length > 0")
            ZOOMING = "new Promise((done) => { const look = () => (map._animatingZoom ? done() : requestAnimationFrame(look)); map.zoomIn(); look(); })"
            place = "(() => { const c = map.getCenter(); return [state.current.id, map.getZoom(), Math.round(c.lat * 1e4), Math.round(c.lng * 1e4)]; })()"
            for told, there in ((f"location.hash = '#other/{ZOOM + 2}/39.95/116.4'", ["other", ZOOM + 2, 399500, 1164000]),
                                ("$('jump-input').value = '39.8, 116.2, 9'; $('jump-form').requestSubmit()", ["other", 9, 398000, 1162000]),
                                (f"location.hash = '#spots/{ZOOM}/{LAT}/{LON}'", ["spots", ZOOM, round(LAT * 1e4), round(LON * 1e4)])):
                chrome.js(f"{ZOOMING}.then(() => {{ {told}; }})")
                chrome.wait(f"{place}.join() === '{','.join(map(str, there))}'")
                time.sleep(0.5)  # as long as the zoom would have taken
                assert chrome.js(place) == there, (told, chrome.js(place))
                assert chrome.js("location.hash").startswith(f"#{there[0]}/{there[1]}/{there[2] / 1e4:g}"), chrome.js("location.hash")
                chrome.wait(SETTLED)
            # The list, too: one click zooms in, the next one comes at once.
            spot = chrome.js(ZOOMING + ".then(() => { document.querySelector('#hotspots-list button').click(); return [state.hotspots[0].lat, state.hotspots[0].lon]; })")
            time.sleep(0.5)
            assert chrome.js(f"map.latLngToContainerPoint({spot}).distanceTo(map.getSize().divideBy(2)) < 2")
            # One pixel wider: Leaflet doesn't move the map then, and says nothing.
            chrome.wait(SETTLED)
            for width in (999, 1000, 1001):
                dense = [at for at, n in points.pixels(ZOOM).most_common(12)][width % 5]
                chrome.call("Emulation.setDeviceMetricsOverride", width=width, height=700, deviceScaleFactor=1, mobile=False)
                chrome.wait(f"map.getSize().x === {width}")
                go(chrome, ZOOM, LAT, LON)
                left, top, *_ = view(chrome)
                chrome.js(f"map.panBy([{dense[0] - width - left}, {dense[1] - 350 - top}], {{animate: false}}); 0")  # the first column that isn't seen
                chrome.wait(SETTLED)
                left, top, right, bottom = view(chrome)
                assert right == dense[0] and right - left == width
                before, after = (points.in_view((left, top, right + more, bottom), ZOOM) for more in (0, 1))
                assert after - before >= 100
                chrome.wait(f"document.getElementById('in-view').textContent === '{before:,}'")
                chrome.call("Emulation.setDeviceMetricsOverride", width=width + 1, height=700, deviceScaleFactor=1, mobile=False)
                chrome.wait(f"map.getSize().x === {width + 1} && map.getPixelBounds().max.x - map.getPixelBounds().min.x === {width + 1}")
                grown = (points.in_view(view(chrome), ZOOM))
                chrome.wait(f"document.getElementById('in-view').textContent === '{grown:,}'", timeout=3)
                chrome.wait(SETTLED)
            assert not chrome.problems(), chrome.problems()


def test_the_controls_say_what_the_map_shows():
    """catches: a base map, colors or an opacity that the controls deny, after they were changed while the page was still starting, or kept by the browser from the visit before; numbers of hotspots, or in view, that belong to another time than the one that is playing (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.go = null; { const real = fetch; window.fetch = async (path, options) => {
                if (path === "/api/datasets") await new Promise((done) => { go = done; });
                return real(path, options);
            }; }""")
            shown = """(() => ({heat: map.hasLayer(heat), base: map.hasLayer(base), light: !!base.getContainer()?.classList.contains("base-light"), opacity: getComputedStyle(document.querySelector(".heat-layer") || document.body).opacity}))()"""
            for others, want in ((["show-base", "show-heat"], {"heat": False, "base": False, "light": False, "opacity": "1"}),
                                 (["light-base"], {"heat": True, "base": True, "light": True, "opacity": "0.5"}),
                                 (["light-base", "show-base", "show-base"], {"heat": True, "base": True, "light": True, "opacity": "0.5"})):
                chrome.open("about:blank")
                chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
                chrome.wait("typeof go === 'function'")
                for name in others:  # with a click, or without a word: so does Firefox when the page is loaded again
                    chrome.js(f"$({name!r}).click(); 0" if len(others) == 3 else f"$({name!r}).checked = !$({name!r}).checked; 0")
                chrome.js("$('heat-opacity').value = 50; 0")
                chrome.js("go(); 0")
                chrome.wait("!!state.current && !moving")
                assert chrome.js(shown) == want and chrome.js("$('heat-opacity-val').textContent") == "50%", (others, chrome.js(shown))
            chrome.wait(SETTLED)
            chrome.wait("document.querySelectorAll('#hotspots-list button').length > 0")
            assert chrome.js("!document.querySelector('#hotspots-list.old')")
            assert chrome.js("map.panBy([90, 0], {animate: false}); !!document.querySelector('#hotspots-list.old')")  # those of the place before
            chrome.wait("!document.querySelector('#hotspots-list.old') && " + SETTLED)
            # It plays without the heat layer: nobody counts each step, so no number is there. Afterwards it is the right one.
            for heat in (True, False):
                if not heat:
                    chrome.js("$('show-heat').click(); 0")
                chrome.js("playSpeedIdx = 1; $('time-play').click(); 0")
                time.sleep(0.5)
                now = chrome.js("[state.committedWin.t0, state.committedWin.t1, document.getElementById('in-view').textContent, playing, getComputedStyle($('hotspots-list')).opacity]")
                want = f"{points.in_view(view(chrome), ZOOM, tuple(now[:2])):,}" if heat else "…"
                assert now[2:4] == [want, True] and float(now[4]) < 1, (heat, now, want)
                if heat:
                    chrome.js("$('show-heat').click(); 0")  # in the middle: the number of a moment ago goes, too
                    time.sleep(0.3)
                    assert chrome.js("[playing, document.getElementById('in-view').textContent]") == [True, "…"]
                    chrome.js("$('show-heat').click(); 0")
                chrome.js("$('time-play').click(); 0")
                chrome.wait("!playing && upToDate()")
                now = chrome.js("[state.time.min + state.time.fromIdx * state.time.step, state.time.min + state.time.toIdx * state.time.step]")
                chrome.wait(f"document.getElementById('in-view').textContent === '{points.in_view(view(chrome), ZOOM, tuple(now)):,}'")
                chrome.wait("!document.querySelector('#hotspots-list.old') && document.querySelectorAll('#hotspots-list button').length > 0")
            assert not chrome.problems(), chrome.problems()


def test_a_hidden_page_keeps_nothing_of_the_frames_that_it_gave_up():
    """catches: memory that grows with every change of the data or the time while the page's tab is in the background: there the browser draws nothing, and what waits for it to draw waits for good (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        _, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1400, 900) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)

            def held():
                chrome.js("kept.clear(); keptBytes = 0; 0")
                for _ in range(3):
                    chrome.call("HeapProfiler.collectGarbage")
                return chrome.call("Runtime.getHeapUsage")["backingStorageSize"]
            # In a hidden tab the browser calls nobody back. Here it is a list that holds those who wait.
            chrome.js("window.waiting = []; window.hiddenNow = false; { const real = requestAnimationFrame; window.requestAnimationFrame = (f) => hiddenNow ? waiting.push(f) : real(f); } 0")
            before = held()
            chrome.js("hiddenNow = true; 0")
            for i in range(12):
                at_once(chrome, i, 30)
                chrome.wait(f"waiting.length > {i}")
                chrome.js("invalidateScrub(); 0")
            after = held()
            assert after - before < 3 << 20, (before, after)  # 12 frames of 24 tiles with 64 KiB and more each are 18 MiB
            chrome.js("hiddenNow = false; 0")
            at_once(chrome, 3, 30)
            chrome.wait(SETTLED)
            assert not chrome.problems(), chrome.problems()


def test_a_lost_graphics_card_is_replaced():
    """catches: an empty map, or one that keeps its old colors for good, after the computer slept or its graphics driver was restarted (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700, webgl="software") as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=ANY_WEBGL)
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait(SETTLED)
            for name in ("heat", "ice", "ice"):
                chrome.js("window.lost = gl; for (const t of shownTiles()) t.firstChild.getContext('2d').clearRect(0, 0, 256, 256); "
                          "gl.getExtension('WEBGL_lose_context').loseContext(); 0")
                if name != chrome.js("paint.palette"):
                    slide(chrome, "palette", name)  # maybe before the page has heard of it
                chrome.wait("gl && gl !== lost && !gl.isContextLost()")
                chrome.wait(SETTLED)
                for key, text in chrome.js(PAINTED).items():
                    compare_tile(base64.b64decode(text), ZOOM, key, points.pixels(ZOOM), None, lambda n, _: shade(PALETTES[name], n, points.most(ZOOM)))
            # The tiles' own canvases may lose their pictures, too. The browser says so.
            chrome.js("for (const { firstChild } of shownTiles()) { firstChild.getContext('2d').clearRect(0, 0, 256, 256); firstChild.dispatchEvent(new Event('contextrestored')); } 0")
            chrome.wait(SETTLED)
            for key, text in chrome.js(PAINTED).items():
                compare_tile(base64.b64decode(text), ZOOM, key, points.pixels(ZOOM), None, lambda n, _: shade(PALETTES["ice"], n, points.most(ZOOM)))
            assert not chrome.errors, chrome.errors


def test_a_worker_that_ends_is_replaced_and_the_other_goes_on():
    """catches: one ended worker that takes the whole map with it, a tile that waits for it for good, or no way back but to load the page again (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        with step28.Server(timed) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.made = 0; window.sick = 1; { const Real = Worker; window.Worker = class extends Real {
                constructor(url) { super(url); this.number = made++; }
                postMessage(message, files) {
                    if (this.number !== sick) { super.postMessage(message, files); return; }
                    sick = -1; // this one ends at its first tile
                    setTimeout(() => this.onerror(new Event("error")));
                }
            }; }""")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}")
            chrome.wait("sick === -1 && !scrub.run && Object.values(heat._tiles).every(({el}) => el.look || el.classList.contains('failed'))")
            failed = chrome.js("[...document.querySelectorAll('#map .failed')].map((el) => el.dataset.tile)")
            assert failed and "unpack.js doesn't run" in chrome.js("document.getElementById('error').textContent"), failed
            painted = {key: base64.b64decode(text) for key, text in chrome.js(PAINTED).items()}
            assert len(painted) - len(failed) >= 3, (len(painted), failed)  # those of the other worker

            def right(tiles):
                for key, pixels in tiles.items():
                    compare_tile(pixels, ZOOM, key, points.pixels(ZOOM), None, lambda n, _: shade(PALETTES["heat"], n, points.most(ZOOM)))
            right({key: pixels for key, pixels in painted.items() if key not in failed})
            chrome.js("map.panBy([2, 0], {animate: false}); 0")
            chrome.wait(SETTLED)
            right({key: base64.b64decode(text) for key, text in chrome.js(PAINTED).items()})
            assert chrome.js("made") == 3 and chrome.js("document.getElementById('error').style.display") == "none"
            assert not chrome.problems(), chrome.problems()


def test_a_refusal_that_comes_late_does_not_touch_the_next_data_set():
    """catches: an answer for the data set before (a count refused with 409, because its data changed) that starts the one shown now from the beginning, with its time and its box gone (step 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        points, timed, _ = data_sets(pathlib.Path(tmp))
        other = step28.build_from_rows(pathlib.Path(tmp), "other", points.rows, step=STEP)
        with step28.Server(timed, other) as server, browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.refused = 0; window.refuse = null; { const real = fetch; window.fetch = async (path, options) => {
                if (!String(path).includes("/spots/count?")) return real(path, options);
                if (refuse !== 0) await new Promise((done) => { refuse = done; });
                refused++;
                return new Response("the dataset's version is now another", {status: 409});
            }; }""")
            chrome.open(f"http://127.0.0.1:{server.port}/#spots/{ZOOM}/{LAT}/{LON}?box=116.3,39.88,116.4,39.92")
            chrome.wait(SETTLED)
            chrome.wait("typeof refuse === 'function'")  # the count of the box is held
            first, last = window(5, 20)
            chrome.js(f"location.hash = '#other/{ZOOM}/{LAT}/{LON}?t0={first}&t1={last}'; 0")
            chrome.wait("state.current.id === 'other'")
            chrome.wait(SETTLED)
            chrome.js("window.layer = heat; window.times = state.time; performance.clearResourceTimings(); refuse(); refuse = 0")
            chrome.wait("refused === 1")
            time.sleep(0.8)
            assert chrome.js("heat === layer && state.time === times && state.current.id === 'other'")
            assert not [path for path in chrome.js(ASKED) if path == "/api/datasets"]
            # But for the data set that is shown it means: look what there is now, and count again.
            chrome.js(f"location.hash = '#spots/{ZOOM}/{LAT}/{LON}?box=116.3,39.88,116.4,39.92&t0={first}&t1={last}'; refused = 0; 0")
            chrome.wait("refused >= 2")  # asked again
            assert chrome.js("state.current.id === 'spots' && !!boxBounds && [timeFilter().t0, timeFilter().t1].join()") == f"{first},{last}"
            assert not chrome.errors, chrome.errors

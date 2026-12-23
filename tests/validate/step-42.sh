#!/bin/bash
# step-42.sh: validates Step 42 (the same features everywhere):
#   - 160 random polygons and time windows over T-Drive's 10 million points, as one file and as 7 daily segments, asked through
#     `count --poly`, HTTP, the Python package and the browser reader: all answers are the same, and the right ones. NumPy
#     counts the points itself: an exact winding number over the .pts file, no code shared with gpstiles
#   - histograms and exported rows of a part of them, checked the same way
#   - polygons that nobody may answer are refused everywhere, with the same words
#   - snapshot=: the current version is answered; after a day is dropped the old version is refused by all three that take it
# Needs data/build/, NumPy, node and the browser reader (SKIPPED without; it is built with `make wasm`, which needs Docker).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
skip() { echo "  SKIPPED ($*)"; exit 0; }
[ -f data/build/tdrive-timed.pts ] || skip "no data/build/tdrive-timed.pts"
python3 -I -c 'import numpy' 2> /dev/null || skip "no NumPy"
command -v node > /dev/null || skip "no node"
if [ ! -f wasm/dist/gpstiles.wasm ] || [ -n "$(find wasm/gpsw.c wasm/exports.txt src -newer wasm/dist/gpstiles.wasm | head -1)" ]; then
    docker info > /dev/null 2>&1 || skip "wasm/dist is missing or older than its sources, and there is no Docker for make wasm"
    make --no-print-directory -s wasm > /dev/null 2>&1 || fail "make wasm failed"
fi
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step42.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s build/gpstiles || fail "build failed"
cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"

GPSTILES_BIN="$ROOT/build/gpstiles" python3 -I -B - "$work" "$ROOT" <<'PY' || fail "see above"
import calendar, collections, concurrent.futures, http.client, json, math, os, pathlib, queue, random, re, subprocess, sys, threading, time
import numpy as np

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "python" / "src")]
import gpstiles

BIN, POINTS = os.environ["GPSTILES_BIN"], root / "data/build/tdrive-timed.pts"
DAY, FIRST, STEP = 86400, calendar.timegm((2008, 2, 2, 0, 0, 0)), 10
WORLD, BOX = 2**32, (116.2, 39.8, 116.6, 40.05)


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stderr.strip()}")
    return r.stdout


# ---- the points, and what is true about them ----
def every_other_bit(v):
    v = v & np.uint64(0x5555555555555555)
    for shift, mask in ((1, 0x3333333333333333), (2, 0x0F0F0F0F0F0F0F0F), (4, 0x00FF00FF00FF00FF), (8, 0x0000FFFF0000FFFF), (16, 0xFFFFFFFF)):
        v = (v | v >> np.uint64(shift)) & np.uint64(mask)
    return v.astype(np.int64)


rows = np.fromfile(POINTS, dtype=[("code", "<u8"), ("time", "<i8")], offset=36)
rows = rows[np.lexsort((rows["time"], rows["code"]))]  # by place, then by time: the order of exported rows
place, which = np.unique(rows["code"], return_inverse=True)
place_x, place_y = every_other_bit(place), every_other_bit(place >> np.uint64(1))
when = FIRST + (rows["time"] - FIRST) // STEP * STEP


def to_world(corners):
    """Corners in whole world units, as DESIGN §9.4 defines them."""
    return [(math.floor((lon + 180) / 360 * WORLD), math.floor((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * WORLD))
            for lon, lat in corners]


def covered(corners):
    """The points inside the polygon or on its border: an exact winding number (whole numbers, nothing rounded)."""
    ring = to_world(corners)
    xs, ys = [x for x, _ in ring], [y for _, y in ring]
    assert max(xs) - min(xs) < 2**30 and max(ys) - min(ys) < 2**30  # so no product below leaves 64 bits
    near = np.flatnonzero((place_x >= min(xs)) & (place_x <= max(xs)) & (place_y >= min(ys)) & (place_y <= max(ys)))
    x, y = place_x[near], place_y[near]
    turns, border = np.zeros(len(near), np.int64), np.zeros(len(near), bool)
    for (ax, ay), (bx, by) in zip(ring, ring[1:] + ring[:1]):
        side = (bx - ax) * (y - ay) - (by - ay) * (x - ax)
        border |= (side == 0) & (x >= min(ax, bx)) & (x <= max(ax, bx)) & (y >= min(ay, by)) & (y <= max(ay, by))
        turns += ((ay <= y) & (by > y) & (side > 0)).astype(np.int64) - ((ay > y) & (by <= y) & (side < 0))
    inside = np.zeros(len(place), bool)
    inside[near] = border | (turns != 0)
    return inside[which]


# ---- the questions ----
def corner_of(k):
    """The middle of a stored point's world unit: the polygon then has that point as its corner."""
    lat = math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (int(place_y[k]) + 0.5) / WORLD))))
    return (int(place_x[k]) + 0.5) / WORLD * 360 - 180, lat


def questions(rng, n):
    for i in range(n):
        corners = rng.choice([3, 3, 4, 5, 8, 16, 40, 64])
        lon, lat, size = rng.uniform(BOX[0], BOX[2]), rng.uniform(BOX[1], BOX[3]), 10 ** rng.uniform(-3, -0.6)
        if i % 4 == 0:  # three stored points near each other: border and corners count
            k = rng.randrange(len(place) - 4000)
            ring = [corner_of(k + rng.randrange(1300) + 1300 * j) for j in range(3)]
        else:  # around a middle, in turn, so that the sides can't cross
            ring = [(lon + size * r * math.cos(a), lat + 0.77 * size * r * math.sin(a)) for j in range(corners)
                    for a, r in [((j + rng.uniform(0.26, 0.74)) / corners * 2 * math.pi, rng.uniform(0.3, 1))]]
        a, b = sorted(rng.randrange(FIRST, FIRST + 7 * DAY) for _ in "ab")
        window = [None, (a, b), (FIRST + rng.randrange(7) * DAY, b), (a, a + 3600)][i % 4 if i % 8 else 2]
        yield ring, window if window and window[0] <= window[1] else None


def text(ring):
    return ",".join(np.format_float_positional(v, trim="0") for corner in ring for v in corner)


# ---- the four ways to ask ----
class Browser:
    """The browser reader, without a browser: tests/wasm/ask.mjs. Answers one question at a time."""

    def __init__(self, *files):
        self.process = subprocess.Popen(["node", root / "tests/wasm/ask.mjs", *files], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.lock = threading.Lock()

    def get(self, path):
        with self.lock:
            print(path, file=self.process.stdin, flush=True)
            line = self.process.stdout.readline()
        assert line, "the browser reader ended"
        r = json.loads(line)
        return r["status"], r["body"].encode("latin-1"), r["headers"].get("X-Total-Points")


def by_http(server, path):
    c = http.client.HTTPConnection("127.0.0.1", server.port, timeout=60)
    try:
        c.request("GET", path)
        r = c.getresponse()
        return r.status, r.read(), r.getheader("X-Total-Points")
    finally:
        c.close()


def by_command(path, ring, window):
    times = ["--t0", window[0], "--t1", window[1]] if window else []
    r = subprocess.run([str(a) for a in (BIN, "count", path, "--poly", text(ring), *times)], capture_output=True, text=True)
    return r.returncode, r.stdout.strip(), r.stderr.strip()


def by_python(ask, **what):
    try:
        return ask(**what)
    except gpstiles.GpstilesError as e:
        return e


one, days = work / "one.gpt2", [FIRST + i * DAY for i in range(8)]
run(work / "split", POINTS, work / "day", *days)
parts = [work / f"day{i:02d}.gpt2" for i in range(7)]
with concurrent.futures.ThreadPoolExecutor(4) as pool:
    list(pool.map(lambda f: run(BIN, "build", "--grid", f"{FIRST}:{STEP}", "-o", *f), [(one, POINTS), *((p, p.with_suffix(".pts")) for p in parts)]))
(work / "m").mkdir()
segs = work / "m" / "days.gpsm"
run(BIN, "manifest", "add", segs, *parts)
assert int(dict(line.split("=", 1) for line in run(BIN, "info", segs).splitlines() if "=" in line)["points"]) == len(rows)
files = {"one": one, "days": segs}
refused = collections.Counter()


def check(server, browser, ring, window, deep):
    """Asks everything about one polygon. Returns the number of its points."""
    times = f"&t0={window[0]}&t1={window[1]}" if window else ""
    inside = covered(ring)
    chosen = inside & (when >= window[0]) & (when <= window[1]) if window else inside
    want, told = int(chosen.sum()), f"{text(ring)} {window}"
    python = dict(poly=ring, t0=window[0] if window else None, t1=window[1] if window else None)
    for name, path in files.items():
        url = f"/api/datasets/{name}/count?poly={text(ring)}{times}"
        code, out, err = by_command(path, ring, window)
        web, js, py = by_http(server, url), browser.get(url), by_python(server.count, dataset_id=name, **python)
        if web[0] == 422:  # too much work is said by all, or by none
            reason = web[1].decode().split(" ", 1)[1].strip()
            assert code == 1 and err.endswith(reason) and js[:2] == web[:2] and reason in str(py), (told, web, code, err, js, py)
            refused[name] += 1
            continue
        got = {"command": (code, out), "http": json.loads(web[1])["count"], "browser": json.loads(js[1])["count"], "python": py}
        assert got == {"command": (0, f"points={want}"), "http": want, "browser": want, "python": want}, (name, told, want, got, web, js, err)
        if not deep:
            continue
        bins = [64, 128, 256][want % 3]
        url = f"/api/datasets/{name}/histogram?poly={text(ring)}&bins={bins}"
        web, js, py = by_http(server, url), browser.get(url), server.histogram(poly=ring, bins=bins, dataset_id=name)
        h = json.loads(web[1])
        width = h["bin_seconds"]
        # The bins cover all points, begin at whole multiples of their length since FIRST, and couldn't be half as long.
        epoch, steps = h["t_epoch"], width // STEP
        assert h["t_step"] == STEP and len(h["counts"]) <= bins and width == steps * STEP and steps & (steps - 1) == 0, h
        assert epoch <= int(when.min()) and int(when.max()) < epoch + bins * width and (epoch - FIRST) % width == 0, h
        assert steps == 1 or (int(when.max()) - FIRST) // (width // 2) - (int(when.min()) - FIRST) // (width // 2) >= bins, h
        true = np.bincount((when[inside] - epoch) // width, minlength=len(h["counts"])).tolist()
        assert web[0] == 200 and js[:2] == web[:2] and py == h and h["counts"] == true and h["total"] == int(inside.sum()), (name, told, h, true)
        url = f"/api/datasets/{name}/export.csv?poly={text(ring)}{times}&limit=500&include_time=1"
        web, js = by_http(server, url), browser.get(url)
        py = server.export_csv(limit=500, include_time=True, dataset_id=name, **python)
        first = np.flatnonzero(chosen)[:500]
        lines = [line.split(",") for line in web[1].decode().splitlines()]
        assert web[0] == 200 and js == web and py.encode() == web[1] and int(web[2]) == want and lines[0] == ["lon", "lat", "time_utc"], (name, told, web[2])
        at = to_world([(float(a), float(b)) for a, b, _ in lines[1:]])
        assert at == list(zip(place_x[which[first]].tolist(), place_y[which[first]].tolist())), (name, told)
        assert sorted(zip(at, (c for *_, c in lines[1:]))) == sorted(zip(at, map(utc, when[first]))), (name, told)
    return want


def utc(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(int(t)))


with gpstiles.serve(one, segs) as server:
    browsers = queue.SimpleQueue()
    for _ in range(4):
        browsers.put(Browser(one, segs))

    def one_question(q):
        browser = browsers.get()
        try:
            return check(server, browser, *q)
        finally:
            browsers.put(browser)

    asked = [(ring, window, i % 4 == 1) for i, (ring, window) in enumerate(questions(random.Random(4242), 160))]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        counts = list(pool.map(one_question, asked))
    full = sum(n > 0 for n in counts)
    assert full > 0.6 * len(asked) and max(refused.values(), default=0) < 0.2 * len(asked), (full, refused)
    print(f"  ok  {len(asked)} polygons with 3 to 64 corners, on {len(rows):,} points as one file and as 7 days: the command, HTTP, Python and "
          f"the browser reader count what NumPy counts ({full} not empty, up to {max(counts):,} points; too much work: {dict(refused) or 'none'})")
    print(f"  ok  histograms and exported rows of {sum(d for *_, d in asked)} of them, the same way")

    # polygons without an answer
    browser, bad = browsers.get(), 0
    for ring in ([(116, 39), (117, 40), (117, 39), (116, 40)], [(116, 39), (117, 39), (118, 39)], [(116, 39), (116, 39), (117, 40)],
                 [(-100, 0), (100, 0), (0, 1)], [(116, 39), (117, 39), (117, 91)], [(116 + i / 100, 39 + i * i / 1e4) for i in range(65)]):
        for name, path in files.items():
            url = f"/api/datasets/{name}/count?poly={text(ring)}"
            (code, out, err), web, js, py = by_command(path, ring, None), by_http(server, url), browser.get(url), by_python(server.count, poly=ring, dataset_id=name)
            reason = web[1].decode().split(" ", 1)[1].strip()
            assert web[0] in (400, 422) and js[:2] == web[:2] and isinstance(py, gpstiles.GpstilesError) and reason in str(py), (ring, web, js, py)
            assert code == (2 if web[0] == 400 else 1) and not out and reason in err, (ring, web, code, err)
            bad += 1
    print(f"  ok  {bad} polygons that nobody may answer: refused by all four, with the server's words")

    # snapshots: a day goes, and what was asked about the week isn't answered for six days
    ring = [(116.3, 39.85), (116.5, 39.85), (116.4, 40.0)]
    url = f"/api/datasets/days/{{}}?poly={text(ring)}{{}}&snapshot={{}}"
    routes = [("count", ""), ("histogram", "&bins=64"), ("export.csv", "&limit=5")]
    old, old_js = server.dataset("days")["v"], next(d["v"] for d in json.loads(browser.get("/api/datasets")[1])["datasets"] if d["id"] == "days")
    before = server.count(poly=ring, dataset_id="days", snapshot=old)
    assert before == int(covered(ring).sum())
    for route, more in routes:
        assert by_http(server, url.format(route, more, old))[0] == browser.get(url.format(route, more, old_js))[0] == 200
    run(BIN, "manifest", "drop", segs, "--before", FIRST + DAY)
    for _ in range(100):
        if (new := server.dataset("days")["v"]) != old:
            break
        time.sleep(0.05)
    assert new != old, "the server didn't notice the change"
    later = Browser(segs)
    for route, more in routes:
        web, js = by_http(server, url.format(route, more, old)), later.get(url.format(route, more, old_js))
        assert web[0] == js[0] == 409 and new in web[1].decode(), (route, web, js)
    for ask in (lambda: server.count(poly=ring, dataset_id="days", snapshot=old), lambda: server.histogram(poly=ring, dataset_id="days", snapshot=old),
                lambda: server.export_csv(poly=ring, dataset_id="days", snapshot=old)):
        assert isinstance(by_python(ask), gpstiles.SnapshotChanged)
    after = server.count(poly=ring, dataset_id="days", snapshot=new)
    assert after == int((covered(ring) & (when >= FIRST + DAY)).sum()) < before
    print(f"  ok  snapshot: {before:,} points before a day is dropped, {after:,} after; the old version is refused by HTTP, Python and the browser reader")
    for b in [browser, later, *(browsers.get() for _ in range(3))]:
        b.process.terminate()
PY
echo "step 42: PASSED"

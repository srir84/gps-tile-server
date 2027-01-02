#!/bin/bash
# step-46.sh: validates Step 46 (the page paints from numbers) in Chrome, on the real data in data/build/, or else on 2 million made-up
# flights:
#   - with each of the three painters (the page's own loop, WebGL that is computed, WebGL on the graphics card): every pixel on the map
#     against the server's picture of the same tile, the points in view and those under the mouse against its counts
#   - 200 moves of the mouse and 60 changes of the colors: the server hears nothing of them
#   - the timeline: 60 steps at 12 tiles on the screen, STEP46_SCRUBS times (3 without it); each step's numbers are there within 16.7 ms
#   - what the page keeps after all that: at most 32 MiB of tiles
#   - numbers against pictures: bytes and time on the server
# Needs Chrome (SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step46.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s build/gpstiles build/demo-gen || fail "make failed"

python3 -B - "$work" "$ROOT" "${STEP46_SCRUBS:-3}" <<'PY' || fail "see above"
import concurrent.futures, http.client, json, math, os, pathlib, random, statistics, subprocess, sys, time

work, root, scrubs = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), int(sys.argv[3])
sys.path[:0] = [str(root / "tests/e2e")]
os.environ["GPSTILES_BIN"] = str(root / "build/gpstiles")
import browser, test_paint

if not browser.available():
    print("  SKIPPED (no Google Chrome)")
    raise SystemExit(0)


def ok(text):
    print(f"  ok  {text}", flush=True)


# name, a place where it is dense, and windows as shares of its time
DATA = {"tdrive-timed.gpt2": [(11, 39.9, 116.4), (14, 39.91, 116.41), (22, 39.9075, 116.3972)],
        "nyc-taxi-timed.gpt2": [(11, 40.75, -73.95), (16, 40.758, -73.985), (1, 20, -60), (0, 0, 0)],
        "ais-2023-timed.gpt2": [(4, 38, -95), (8, 29, -90), (12, 29.6, -94.8)],
        "porto.gpt": [(13, 41.16, -8.62), (3, 80, 170)]}
places = {root / "data/build" / name: where for name, where in DATA.items() if (root / "data/build" / name).exists()}
if not any("timed" in file.name for file in places):
    run = lambda *args: subprocess.run([root / "build/gpstiles", *map(str, args)], check=True, capture_output=True)
    (work / "flights.csv").write_bytes(subprocess.run([root / "build/demo-gen"], capture_output=True, check=True).stdout)
    run("import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "-o", work / "flights.pts", work / "flights.csv")
    run("build", "--time-step", 60, "-o", work / "flights-timed.gpt2", work / "flights.pts")
    places = {work / "flights-timed.gpt2": [(3, 45, 0), (6, 50, 5), (9, 51, 0)], **places}
    print("  (without the real data in data/build: 2 million made-up flights)")
log = open(work / "server.log", "wb")
server = subprocess.Popen([root / "build/gpstiles", "serve", "--port", "0", "--cache-mib", "1024", "--access-log", *places], stdout=subprocess.PIPE, stderr=log, text=True)
port = int(server.stdout.readline().rsplit(":", 1)[1].split("/")[0])


def get(path):
    line = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    try:
        line.request("GET", path)
        answer = line.getresponse()
        body = answer.read()
        assert answer.status == 200, (path, answer.status, body[:200])
        return answer, body
    finally:
        line.close()


meta = {d["id"]: d for d in json.loads(get("/api/datasets")[1])["datasets"]}


def views():
    """Addresses of the page: each place, and for data with times also a window, a scaled one and two compared"""
    for file, where in places.items():
        name, time_of = file.stem, meta[file.stem].get("time")
        for i, (zoom, lat, lon) in enumerate(where):
            here = f"#{name}/{zoom}/{lat}/{lon}"
            yield here
            if time_of and i < 2:
                t = [time_of["min"] + round((time_of["max"] - time_of["min"]) / time_of["step"] * share) * time_of["step"] for share in (0.2, 0.4, 0.5, 0.9)]
                yield f"{here}?t0={t[0]}&t1={t[1]}" + ("&contrast=1" if i else "")
                yield f"{here}?t0={t[0]}&t1={t[1]}&t0b={t[2]}&t1b={t[3]}"


# Every pixel of the tiles on the map against the server's picture; then the sum of the view, and 40 pixels, against its counts.
PIXELS = r"""(async () => {
    const out = {tiles: 0, painted: 0, off1: 0, small: 0, worse: 0, example: null}, top = committedTop(), ds = state.current, cmp = state.committedCompare;
    const w = state.committedWin, a = cmp && compareWindowA(cmp), b = w || state.time && {t0: state.time.min, t1: state.time.max}, q = [`max=${top}`];
    if (cmp) q.push(`t0=${a.t0}`, `t1=${a.t1}`, `t0b=${b.t0}`, `t1b=${b.t1}`); else if (w) q.push(`t0=${w.t0}`, `t1=${w.t1}`);
    const c = new OffscreenCanvas(256, 256).getContext("2d", {willReadFrequently: true});
    c.globalCompositeOperation = "copy";
    const read = (image) => { c.drawImage(image, 0, 0); return c.getImageData(0, 0, 256, 256).data; };
    for (const el of shownTiles()) {
        const r = await fetch(`/tiles/${ds.id}/${el.dataset.tile}.png?${q.join("&")}`);
        if (!r.ok) throw new Error(await r.text());
        const want = read(await createImageBitmap(await r.blob())), got = read(el.firstChild);
        out.tiles++;
        for (let i = 0; i < want.length; i += 4) {
            const d = Math.max(...[0, 1, 2, 3].map((k) => Math.abs(want[i + k] - got[i + k])));
            if (want[i + 3]) out.painted++;
            if (d === 1) { out.off1++; if (cmp || el.parts[0].counts[i / 4] < 4096) out.small++; }
            if (d > 1) { out.worse++; out.example = out.example || [el.dataset.tile, i / 4, [...want.slice(i, i + 4)], [...got.slice(i, i + 4)]]; }
        }
    }
    return out;
})()"""
NUMBERS = r"""(async () => {
    const wa = compareWindowA(), rect = map.getContainer().getBoundingClientRect(), wrong = [];
    const sum = sumOnScreen(), server = (await countBoxes(viewBoxes())).count;
    for (let i = 0; i < 40; i++) {
        const p = L.point(Math.floor(Math.random() * rect.width), Math.floor(Math.random() * rect.height)), here = numbersUnder(p);
        const box = pixelBox(map.containerPointToLayerPoint(p)) || null, want = box && [(await countBoxes([box])).count]; // above and below the map there is none
        if (box && wa) want.push((await countBoxes([box], `&t0=${wa.t0}&t1=${wa.t1}`)).count);
        if (JSON.stringify(here) !== JSON.stringify(want)) wrong.push([p, here, want]);
    }
    return {sum, server, wrong};
})()"""


def compare(painter):
    """All views with one painter -> tiles, painted pixels, those 1 of 255 off, and the painter's name"""
    tiles = painted = off = 0
    with browser.Browser(1100, 760, webgl=painter) as chrome:
        if painter == "software":
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=test_paint.ANY_WEBGL)
        for address in views():
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{port}/{address}")
            chrome.wait(test_paint.SETTLED, timeout=30)
            got, numbers = chrome.js(PIXELS), chrome.js(NUMBERS)
            # The graphics card may be 1 of 255 off from 4,096 points on, but not in a comparison. The loop never is.
            assert got["worse"] == 0 and got["small"] == 0 and (painter != "none" or got["off1"] == 0), (painter, address, got)
            assert numbers["sum"] == numbers["server"] and not numbers["wrong"], (painter, address, numbers)
            tiles, painted, off = tiles + got["tiles"], painted + got["painted"], off + got["off1"]
        assert not test_paint.problems(chrome), chrome.problems()
        name = chrome.js("gl ? gl.getParameter(gl.getExtension('WEBGL_debug_renderer_info').UNMASKED_RENDERER_WEBGL) : 'the loop'")
    return tiles, painted, off, name


def requests():
    time.sleep(0.5)  # the log is written behind the answers
    return (work / "server.log").read_bytes().count(b"gpstiles access:")


SCRUB = r"""(async () => {  // 60 steps of the timeline: how long until all numbers of a step are there, and until it is painted
    const frame = (t0) => new Promise((done) => { const heard = (e) => { if (e.detail.t0 === t0) { removeEventListener("gpstiles:frame", heard); done(e.detail); } };
        addEventListener("gpstiles:frame", heard); });
    const from = document.getElementById("time-from"), to = document.getElementById("time-to"), last = Number(to.max), wide = Math.max(1, Math.round(last / 24));
    const set = (el, value) => { el.value = value; el.dispatchEvent(new Event("input", {bubbles: true})); };
    const ready = [], all = [], start = Math.floor(Math.random() * last / 60);
    let tiles = 0, fetched = 0;
    for (let i = 0; i < 60; i++) {
        const first = start + Math.round((last - wide - last / 60) * i / 60), next = frame(state.time.min + first * state.time.step), asked = performance.now();
        to.value = first + wide;
        state.time.toIdx = first + wide; // one event for both ends, as when the window is dragged
        set(from, first);
        const at = await next;
        all.push(performance.now() - asked); ready.push(at.readyMs); tiles = at.tiles; fetched += at.fetched;
    }
    const p = (list, q) => list.sort((a, b) => a - b)[Math.ceil(q * list.length) - 1];
    return {tiles, fetched, ready: [p(ready, 0.5), p(ready, 0.95)], all: [p(all, 0.5), p(all, 0.95)], kept: keptBytes};
})()"""

try:
    # ---- 1. The same picture and the same numbers, from three painters ----
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for painter, (tiles, painted, off, name) in zip(browser.WEBGL, pool.map(compare, browser.WEBGL)):
            assert (name == "the loop") == (painter == "none") or painter == "card", (painter, name)
            if painter == "card" and (name == "the loop" or "SwiftShader" in name):
                print(f"  SKIPPED (the graphics card: Chrome doesn't use one here, but {name})")
            ok(f"{len(list(views()))} views painted by {name}: {painted:,} colored pixels in {tiles} tiles, none more than 1 of 255 off ({off:,} by 1); "
               "views and pixels under the mouse as the server counts them")

    timed = [file.stem for file in places if meta[file.stem].get("time")]
    with browser.Browser(1440, 900) as chrome:
        # ---- 2. Hover and colors: nothing for the server to do ----
        name, (zoom, lat, lon) = timed[0], places[[file for file in places if file.stem == timed[0]][0]][0]
        chrome.open(f"http://127.0.0.1:{port}/#{name}/{zoom}/{lat}/{lon}")
        chrome.wait(test_paint.SETTLED)
        chrome.wait("document.getElementById('hotspots-list').textContent.length > 20")
        before, seen = requests(), set()
        for i in range(200):
            chrome.mouse("mouseMoved", 330 + 3 * i, 240 + (7 * i) % 400)
            seen.add(chrome.js("document.getElementById('hover').textContent"))
        paints = chrome.js("""(async () => { const times = [];
            for (let i = 0; i < 60; i++) {
                const id = ["palette", "paint-top", "paint-least"][i % 3], el = document.getElementById(id);
                el.value = [["viridis", "ice", "ink", "heat"][(i / 3 | 0) % 4], 100 - i, i / 3 | 0][i % 3];
                el.dispatchEvent(new Event("input", {bubbles: true}));
                await new Promise((done) => requestAnimationFrame(done)); // the page asked for this frame first
                const wrong = shownTiles().filter((t) => t.look !== shownTiles()[0].look).length, t0 = performance.now();
                for (const t of shownTiles()) t.look = "";
                draw(shownTiles(), committedTop(), false);
                times.push(wrong ? 1e9 : performance.now() - t0);
            }
            return times.sort((a, b) => a - b); })()""")
        assert requests() == before, f"{requests() - before} requests while the mouse moved and the colors changed"
        assert len(seen) > 20, len(seen)
        assert paints[56] <= 16.7, f"the speed goal for new colors, 16.7 ms, is missed on this machine: {paints[-5:]}"
        ok(f"200 moves of the mouse over {name} ({len(seen)} different answers) and 60 changes of the colors: 0 requests; all "
           f"{chrome.js('shownTiles().length')} tiles in new colors take {paints[30]:.1f} ms (p95 {paints[56]:.1f})")
    # ---- 3. The timeline ----
    with browser.Browser(1024, 768) as chrome:
        for name in timed:
            zoom, lat, lon = places[[file for file in places if file.stem == name][0]][0]
            x, y = (lon + 180) / 360 * 2 ** zoom, (1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * 2 ** zoom
            x, y = round(x), math.floor(y) + 0.5 if zoom else 0.5  # 4 x 3 whole tiles on the screen
            place = f"{zoom}/{math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * y / 2 ** zoom))))}/{x / 2 ** zoom * 360 - 180}"
            chrome.open("about:blank")
            chrome.open(f"http://127.0.0.1:{port}/#{name}/{place}")
            chrome.wait(test_paint.SETTLED, timeout=30)
            runs = [chrome.js(SCRUB) for _ in range(scrubs if name == timed[0] else 1)]
            for run in runs:
                assert run["tiles"] == 12 and run["kept"] <= 32 << 20, run
                assert name != timed[0] or run["ready"][1] <= 16.7, f"the speed goal for the timeline, 16.7 ms, is missed on this machine: {run}"
            ready, painted = [[f"{statistics.median(r[k][i] for r in runs):.1f}" for i in (0, 1)] for k in ("ready", "all")]
            ok(f"the timeline of {name} ({meta[name]['points']:,} points), {len(runs)} x 60 steps of 12 tiles: the numbers are there after {ready[0]} ms "
               f"(p95 {ready[1]}, the slowest run {max(r['ready'][1] for r in runs):.1f}), painted after {painted[0]} ms (p95 {painted[1]}); {runs[-1]['kept'] / 2**20:.1f} MiB kept")
        chrome.call("HeapProfiler.collectGarbage")
        heap = {name: chrome.call("Runtime.getHeapUsage").get(name, 0) / 2**20 for name in ("usedSize", "backingStorageSize")}
        assert heap["usedSize"] < 40 and heap["backingStorageSize"] < 64, heap
        ok(f"the page's memory after that: {heap['usedSize']:.0f} MiB of objects, {heap['backingStorageSize']:.0f} MiB of numbers and pixels")

    # ---- 4. Numbers against pictures ----
    def tiles_of(zoom, lat, lon):
        n, x, y = 2 ** zoom, (lon + 180) / 360 * 2 ** zoom, (1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * 2 ** zoom
        return sorted({(zoom, i % n, j) for i in range(int(x - 2.8), int(x + 2.8) + 1) for j in range(max(0, int(y - 1.8)), min(n - 1, int(y + 1.8)) + 1)})

    def cost(file, place, kind):
        tiles = [f"/tiles/{file.stem}/{z}/{x}/{y}.{kind}" for z, x, y in tiles_of(*place)]
        for path in tiles:
            get(path)  # the file's pages are in memory for both
        answers = [get(path) for path in tiles]
        ms = [float(a.getheader("Server-Timing").split("dur=")[1].split(",")[0].split(";")[0]) for a, _ in answers]
        return sum(len(body) for _, body in answers), sum(ms)
    total = {"png": [0, 0], "counts": [0, 0]}
    for file, where in places.items():
        for place in where:
            one = {kind: cost(file, place, kind) for kind in total}
            for kind in total:
                total[kind] = [a + b for a, b in zip(total[kind], one[kind])]
            print(f"      {file.stem} zoom {place[0]}: {one['png'][0] / 1000:,.0f} kB and {one['png'][1]:.1f} ms as pictures, {one['counts'][0] / 1000:,.0f} kB and {one['counts'][1]:.1f} ms as numbers")
    bytes_, ms = (total["counts"][i] / total["png"][i] for i in (0, 1))
    assert bytes_ <= 1.35 and ms <= 1.6, f"the numbers cost more than planned: {bytes_:.2f} times the bytes, {ms:.2f} times the time"
    ok(f"exact numbers cost {bytes_:.2f} times the bytes of the pictures and {ms:.2f} times the server's time")
finally:
    server.terminate()
    server.wait(10)
PY
echo "step-46.sh: PASSED"

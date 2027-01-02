#!/bin/bash
# step-50.sh: validates Step 50 (points with values: gpstiles import --value, --category) on the world's earthquakes since 1900 and on a day of NOAA's
# ship positions, and with STEP50_LARGE=1 on five months of them, 1.2 billion (one to two hours, and 90 GB of disk for a while):
#   - files whose points have no values are, byte for byte, the ones that the program wrote before there were any
#   - import counts the same missing, unreadable, too large and rounded values as DuckDB does in the raw files
#   - 10,000 random questions about the earthquakes, 1,000 map tiles and hundreds of lists of points: a box or a polygon, a time, and conditions on none
#     to all of the columns; what they add up to, by name or by span of time. DuckDB answers from the raw files, gpstiles from four kinds of files,
#     through HTTP, in Python and in DuckDB's own SQL; no answer may differ. And 3,000 questions about the ships
#   - an average over the ships of a view takes less than 20 ms (STEP50_TIMES=0: only told, not checked)
#   - the browser reader gives the server's answers, from a web server of which every tenth answer is wrong; and in Chrome the map page of a folder of
#     files shows and says the same as gpstiles' own
# Needs data/build/tdrive-timed.pts, data/raw/usgs/, data/raw/ais/, data/tools/venv/ with DuckDB, NumPy and PyArrow, and for the last one node, and
# emcc or Docker (each SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step50.XXXXXX") || exit 1
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$work"' EXIT
values_tools

# ---- Files without values ----
plain_files "without values"

# ---- The earthquakes ----
if [ -z "$python" ] || [ ! -f data/raw/usgs/MANIFEST.txt ]; then
    echo "  SKIPPED (no data/raw/usgs, or no data/tools/venv with duckdb, numpy and pyarrow): the earthquakes"
else
    raw=$(ls data/raw/usgs/usgs-*.csv)
    columns=(--lon-col longitude --lat-col latitude --time-col time --value mag=mag:2:-2..10 --value depth=depth:1:-10..800 --category net=net --category scale=magType)
    # shellcheck disable=SC2086
    "$gps" import "${columns[@]}" -o "$work/quakes.pts" $raw > "$work/quakes.txt" || fail "importing the earthquakes"
    "$gps" build --time-step 65536 --seconds -o "$work/quakes.gpt2" "$work/quakes.pts" > /dev/null &&
        "$gps" build --time-step 65536 --seconds --by-time -o "$work/quakes_t.gpt2" "$work/quakes.pts" > /dev/null &&
        "$gps" build --time-step 86400 -o "$work/steps.gpt2" "$work/quakes.pts" > /dev/null || fail "building the earthquakes"
    # And one file for each of the parts that the raw files are, by years, put together by a manifest
    mkdir "$work/years" && for part in $raw; do
        name=$(basename "$part" .csv)
        "$gps" import "${columns[@]}" -o "$work/years/$name.pts" "$part" > /dev/null &&
            "$gps" build --grid 0:43200 --seconds -o "$work/years/$name.gpt2" "$work/years/$name.pts" > /dev/null || fail "building the earthquakes of $name"
    done
    "$gps" manifest add "$work/years/years.gpsm" "$work"/years/usgs-*.gpt2 > /dev/null && "$gps" merge --rollup "$work/years/years.gpsm" > /dev/null ||
        fail "putting the earthquakes' years together"
    for file in quakes.gpt2 quakes_t.gpt2 steps.gpt2 years/years.gpsm; do "$gps" verify "$work/$file" > /dev/null || fail "verify $file"; done
    ok "$(sed -n 's/^.*imported=\([0-9]*\).*/\1/p' "$work/quakes.txt") earthquakes with magnitude, depth, network and scale: $("$gps" info "$work/quakes.gpt2" | sed -n 's/^values_bytes=//p') bytes for them"
    compare quakes 2500 "$work/quakes.gpt2" "$work/quakes_t.gpt2" "$work/steps.gpt2" "$work/years/years.gpsm"
fi

# ---- A day of ships ----
raw=data/raw/ais/AIS_2023_01_01.zip
columns=(--lon-col LON --lat-col LAT --time-col BaseDateTime --value speed=SOG:1:0..102.2 --value length=Length:0:1..500 --category type=VesselType --category status=Status)
if [ -z "$python" ] || [ ! -f $raw ]; then
    echo "  SKIPPED (no data/raw/ais, or no data/tools/venv with duckdb, numpy and pyarrow): the ships"
else
    unzip -p $raw | "$gps" import "${columns[@]}" -o "$work/ships.pts" /dev/stdin > "$work/ships.txt" || fail "importing a day of ships"
    "$gps" build --time-step 300 -o "$work/ships.gpt2" "$work/ships.pts" > /dev/null &&
        "$gps" build --time-step 300 --by-time -o "$work/ships_t.gpt2" "$work/ships.pts" > /dev/null &&
        "$gps" build --time-step 60 --seconds --by-time -o "$work/ships_s.gpt2" "$work/ships.pts" > /dev/null || fail "building a day of ships"
    for file in ships.gpt2 ships_t.gpt2 ships_s.gpt2; do "$gps" verify "$work/$file" > /dev/null || fail "verify $file"; done
    ok "$(sed -n 's/^.*imported=\([0-9]*\).*/\1/p' "$work/ships.txt") ship positions with speed, length, type and status: $("$gps" info "$work/ships.gpt2" | sed -n 's/^values_bytes=//p') bytes for them"
    compare ships 1000 "$work/ships.gpt2" "$work/ships_t.gpt2" "$work/ships_s.gpt2"
    "$python" -B - "$gps" "$ROOT" "${STEP50_TIMES:-1}" "$work/ships.gpt2" "$work/ships_t.gpt2" << 'PY' || fail "see above"
import pathlib, statistics, sys, time

program, root, timed, files = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3] == "1", sys.argv[4:]
sys.path[:0] = [str(root / "tests/validate")]
import online

for file in files:
    name = pathlib.Path(file).name.split(".")[0]
    server = online.Native(program, file)
    q, said, late = online.Values(server, name, 50), [], []
    for what, ask in (("all ships' average speed in a view", lambda: f"/values?bbox={q.view()}&of=speed"),
                      ("tankers' and cargo ships' speed in a view", lambda: f"/values?bbox={q.view()}&of=speed&where=type:70,71,79,80,89"),
                      ("speed by type in a view", lambda: f"/values?bbox={q.view()}&of=speed&by=type"),
                      ("speed in a view for each hour", lambda: f"/values?bbox={q.view()}&of=speed&every=3600"),
                      ("moving ships of an hour in a view", lambda: "/values?bbox={}&of=speed&where=speed:0.5..&t0={}&t1={}".format(q.view(), *(q.first + 36000 + d for d in (0, 3599)))),
                      ("a map tile of average speeds", lambda: "/tiles/{}/{}/{}/{}.counts?of=speed".format(name, *q.tile()))):
        took = []
        for _ in range(60):
            path = ask()
            path = path if path.startswith("/tiles") else f"/api/datasets/{name}{path}"
            for again in range(2):
                begin = time.perf_counter()
                status, _, body = server.get(path)
                last = (time.perf_counter() - begin) * 1000
            assert status == 200, (path, status, body[:200])
            took.append(last)
        took.sort()
        half, most = statistics.median(took), took[int(0.95 * len(took))]
        said.append(f"{what} {half:.1f} ms ({most:.1f})")
        if half > 20:
            late.append(said[-1])
    server.close()
    print(f"  ok  {name}: half of the answers took at most, and 95 in 100 (in brackets): " + "; ".join(said), flush=True)
    assert not (timed and late), ("more than 20 ms", late)
PY
    rm -f "$work/ships.duckdb"
fi

# ---- Five months of ships ----
if [ "${STEP50_LARGE:-0}" = 1 ] && [ -n "$python" ] && [ "$(ls data/raw/ais/AIS_2023_*.zip 2> /dev/null | wc -l)" -eq 151 ]; then
    rm -f "$work"/ships*.gpt2 "$work/ships.pts"
    five_months ships 300 "--by-time" "--seconds" "${columns[@]}"
fi

# ---- The browser reader ----
wasm=1
command -v node > /dev/null || wasm=0
if [ $wasm = 1 ] && { [ ! -f wasm/dist/gpstiles.wasm ] || [ -n "$(find wasm/gpsw.c wasm/exports.txt src -newer wasm/dist/gpstiles.wasm | head -1)" ]; }; then
    wasm=0
    for pause in 0 5; do # Docker that has just woken up refuses the first time
        sleep $pause
        make --no-print-directory -s wasm > "$work/log" 2>&1 && wasm=1 && break
    done
fi
if [ $wasm = 0 ] || [ ! -f data/raw/ais/AIS_2023_01_01.zip ]; then
    echo "  SKIPPED (no node, no emcc and no Docker for make wasm, or no data/raw/ais): the browser reader"
    echo "step-50.sh: PASSED"
    exit 0
fi
python3 -B - "$work" "$ROOT" << 'PY' || fail "see above"
import collections, concurrent.futures, csv, io, pathlib, subprocess, sys, time, urllib.parse, zipfile

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "tests/validate"), str(root / "tests/e2e")]
import browser, online, test_paint

BIN, SITE, PART = root / "build/gpstiles", work / "site", 6 * 3600
DATA = {"day": "data/day.gpt2", "both": "data/both.gpt2", "parts": "data/parts/parts.gpsm"}
COLUMNS = ("--lon-col", "LON", "--lat-col", "LAT", "--time-col", "BaseDateTime", "--value", "speed=SOG:1:0..102.2", "--value", "length=Length:0:1..500",
           "--category", "type=VesselType", "--category", "status=Status")


def run(*args):
    done = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    assert done.returncode == 0, (args, done.stderr[-500:])
    return done.stdout


# Every tenth ship position of the day, whole and in four parts of six hours
folder = work / "day"
folder.mkdir()
with zipfile.ZipFile(root / "data/raw/ais/AIS_2023_01_01.zip") as z, z.open(z.namelist()[0]) as raw:
    lines = io.TextIOWrapper(raw, "utf-8", newline="").read().splitlines()
some = lines[1::10]
at = lines[0].split(",").index("BaseDateTime")
quarters = collections.defaultdict(list)
for line in some:
    quarters[int(line.split(",")[at][11:13]) // 6].append(line)
for name, part in (("day", some), *((f"part{k}", part) for k, part in sorted(quarters.items()))):
    (folder / f"{name}.csv").write_text("\n".join([lines[0], *part]) + "\n")
    run(BIN, "import", *COLUMNS, "-o", folder / f"{name}.pts", folder / f"{name}.csv")
    run(BIN, "build", "--grid", "1672531200:60", "-o", folder / f"{name}.gpt2", folder / f"{name}.pts")
run(BIN, "build", "--grid", "1672531200:300", "--seconds", "--by-time", "-o", folder / "both.gpt2", folder / "day.pts")
run(BIN, "manifest", "add", folder / "parts.gpsm", *(folder / f"part{k}.gpt2" for k in sorted(quarters)))
run(sys.executable, "-I", "-B", root / "tools/site.py", SITE, *(folder / f for f in ("day.gpt2", "both.gpt2", "parts.gpsm")), "--gpstiles", BIN)


total = online.like_the_server(BIN, SITE, DATA, 500)
assert total["same"] == 1800 and total["values"] > 1500 and total["wrong answers of the server"] > 100 and total["refused at first"] <= 36, total
print(f"  ok  the browser reader: {total['same']:,} answers about {len(some):,} ships' values are the server's, from one file, one that is also by time and knows the seconds, "
      f"and {len(quarters)} parts of the day; {total['wrong answers of the server']} answers of the web server were wrong, {total['refused at first']} questions had to be asked twice")

# ---- Chrome: the map page of that folder beside gpstiles' own ----
if not browser.available():
    print("  SKIPPED (no Google Chrome): the page of the browser reader")
    raise SystemExit(0)
LOOK = f"""const digest = (all) => {{ let h = 0; for (const n of all) h = (Math.imul(h, 31) + (n % 4294967296) + Math.floor(n / 4294967296) * 7) | 0; return h; }};
window.settled = () => {test_paint.SETTLED} && !!state.hist && (state.current.remote || !state.values.on || !!state.hist.said) && /[0-9]/.test($("in-view").textContent);
window.look = () => {{ const size = map.getSize(), of = state.values.of, at = map.getPixelBounds().min, out = {{size: [size.x, size.y], corner: [at.x, at.y], scale: committedScale(), points: sumOnScreen(), sum: of ? String(sumOnScreen("sums")) : ""}};
  for (const id of ["in-view-of-label", "in-view-of", "in-view", "legend-title", "legend-min", "legend-mid", "legend-max", "values-of", "values-only"]) out[id] = $(id).textContent;
  [out.line, out.peak] = $("insight-line").textContent.split(" · Peak ");
  const tiles = collectCurrentTiles(map.getZoom()).map(({{el, tileKey}}) => [tileKey, el.parts[0]]).sort(([a], [b]) => (a < b ? -1 : 1));
  out.tiles = tiles.map(([key, {{counts, sums}}]) => `${{key}} ${{digest(counts)}} ${{of ? digest(sums) : ""}}`);
  out.colored = tiles.reduce((all, [, {{counts}}]) => all + counts.reduce((n, count) => n + (count > 0), 0), 0);
  return out; }};"""
FRAME = "document.getElementById('map-frame').contentWindow"


def pages(name):
    here, web, c = online.Native(BIN, SITE / DATA[name]), online.Web(SITE), collections.Counter()
    q = online.Values(here, name, 77)
    with browser.Browser(1300, 900, webgl="software") as a, browser.Browser(1300, 900, webgl="software") as b:
        for page in (a, b):
            page.call("Page.addScriptToEvaluateOnNewDocument", source=LOOK)
        for i in range(24):
            only = {column: q.condition(column) for column in q.rng.sample(list(q.columns), (0, 1, 1, 2, 3)[i % 5])}
            of = q.rng.choice([*q.numbers, None]) if only else q.rng.choice(list(q.numbers))
            ask = {**({"where": ";".join(f"{k}:{v}" for k, v in only.items())} if only else {}), **({"of": of} if of else {}), **({"sum": 1} if of and i % 4 == 0 else {})}
            if i % 3 == 0:
                first = q.first + 300 * q.rng.randrange(200)
                ask.update(t0=first, t1=first + 300 * q.rng.randrange(1, 80) - 1)
            (lon, lat), said = q.rng.choice(q.places), []
            address = f"#{name}/{q.rng.choice((2, 4, 6, 9, 11))}/{lat:.5f}/{lon:.5f}?{urllib.parse.urlencode(ask)}"
            for page, url, of_page in ((b, web.url("index.html"), FRAME + "."), (a, f"http://127.0.0.1:{here.port}/", "")):
                page.open("about:blank")
                page.open(url + address)
                page.wait(f"{of_page}settled()", 60)
                said.append(page.js(f"{of_page}look()"))
                if page is b:  # its map has a bar above it, whose height changes while it loads: then the map moves by a pixel or two
                    a.call("Emulation.setDeviceMetricsOverride", width=said[0]["size"][0], height=said[0]["size"][1], deviceScaleFactor=1, mobile=False)
                elif said[0]["corner"] != said[1]["corner"]:
                    page.js(f"map.panBy({[x - y for x, y in zip(said[0]['corner'], said[1]['corner'])]}, {{animate: false}}); 0")
                    page.wait("settled()")
                    time.sleep(0.2)
                    page.wait("settled()")
                    said[1] = page.js("look()")
            theirs, mine = said
            peaks = theirs.pop("peak", ""), mine.pop("peak", "")
            assert theirs == mine, (address, [(k, mine[k], theirs[k]) for k in mine if mine[k] != theirs[k]])
            assert (not peaks[0] or peaks[0].endswith(" (all points)")) and "all" not in peaks[1], (address, peaks)  # whose peak it is: the reader's chart is that of all points
            c.update(pages=1, colored=mine["colored"], chosen=mine["colored"] > 0 and bool(only))
        for page in (a, b):
            log = [e for e in page.log if "openstreetmap" not in e.get("url", "") and "a status of 499" not in e.get("text", "")] + page.errors
            assert not log, log
    here.close(), web.close()
    return c


with concurrent.futures.ThreadPoolExecutor(3) as pool:
    total = sum(pool.map(pages, DATA), collections.Counter())
assert total["pages"] == 72 and total["chosen"] >= 20 and total["colored"] > 50000, total
print(f"  ok  Chrome: {total['pages']} times the map page from a folder of files shows and says what gpstiles' own does, under random choices of values, conditions and times: "
      f"{total['colored']:,} colored pixels' numbers, the scale and the legend, and how many points are in view with which average or sum")
PY
echo "step-50.sh: PASSED"

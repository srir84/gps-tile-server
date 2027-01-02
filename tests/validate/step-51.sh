#!/bin/bash
# step-51.sh: validates Step 51 (whose points: gpstiles build --tracks) on a day of NOAA's ship positions, and with STEP51_LARGE=1 on five months of them, 1.2 billion
# (about an hour, and 150 GB of disk for a while):
#   - files without tracks are, byte for byte, the ones that the program wrote before there were any
#   - random questions about a box or a polygon, a time, and conditions on none to all of the columns: how many different ships there were, in all, for each type, each
#     hour and each pixel; which ones had the most points; and the tracks of those that meet the conditions, whole or with one point in so many seconds. DuckDB answers
#     from the raw file, gpstiles from three kinds of files, over HTTP, in Python and in DuckDB's own SQL; no answer may differ
#   - every ship's track of the day, one after the other: DuckDB puts the raw rows in the same order
#   - the questions that the plan for this step set itself, about the day each in less than 20 ms (STEP51_TIMES=0, and five months: only told, not checked)
#   - in Chrome, the map page lists the ships that DuckDB finds in the view, and draws those points of a ship that DuckDB lists
#   - the browser reader tells the same numbers of different ships as the server, from a web server of which every tenth answer is wrong
# Needs data/build/tdrive-timed.pts, data/raw/ais/, data/tools/venv/ with DuckDB, NumPy and PyArrow, Chrome, and for the last one node, and emcc or Docker (each SKIPPED
# without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step51.XXXXXX") || exit 1
folder=$work # all of it: during the five months $work is a folder in it
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$folder"' EXIT
export GPSTILES_TIMES=${STEP51_TIMES:-1}
values_tools
plain_files "without tracks"

raw=data/raw/ais/AIS_2023_01_01.zip
columns=(--lon-col LON --lat-col LAT --time-col BaseDateTime --category ship=MMSI:1000000 --value speed=SOG:1:0..102.2 --category type=VesselType --category status=Status)
if [ -z "$python" ] || [ ! -f $raw ]; then
    echo "  SKIPPED (no data/raw/ais, or no data/tools/venv with duckdb, numpy and pyarrow): the ships"
    echo "step-51.sh: PASSED"
    exit 0
fi

# ---- A day of ships ----
unzip -p $raw > "$work/day.csv" || fail "unzip $raw"
"$gps" import "${columns[@]}" -o "$work/fleet.pts" "$work/day.csv" > "$work/fleet.txt" || fail "importing a day of ships"
"$gps" build --time-step 300 --tracks ship -o "$work/fleet.gpt2" "$work/fleet.pts" > /dev/null &&
    "$gps" build --time-step 60 --tracks ship --by-time -o "$work/fleet_t.gpt2" "$work/fleet.pts" > /dev/null || fail "building a day of ships"
# And in four parts of six hours, put together by a manifest: each has other ships, so a ship has another number in each
mkdir "$work/parts" &&
    awk -F, -v dir="$work/parts" 'NR == 1 { for (k = 0; k < 4; k++) print > (dir "/part" k ".csv"); next } { print > (dir "/part" int(substr($2, 12, 2) / 6) ".csv") }' "$work/day.csv" || fail "cutting the day in four"
for k in 0 1 2 3; do
    "$gps" import "${columns[@]}" -o "$work/parts/part$k.pts" "$work/parts/part$k.csv" > /dev/null &&
        "$gps" build --grid 1672531200:300 --tracks ship -o "$work/parts/part$k.gpt2" "$work/parts/part$k.pts" > /dev/null || fail "building part $k"
done
"$gps" manifest add "$work/parts/parts.gpsm" "$work"/parts/part[0-3].gpt2 > /dev/null && "$gps" merge --rollup "$work/parts/parts.gpsm" > /dev/null || fail "putting the parts together"
for file in fleet.gpt2 fleet_t.gpt2 parts/parts.gpsm; do "$gps" verify "$work/$file" > /dev/null || fail "verify $file"; done
rm -f "$work"/day.csv "$work"/parts/part[0-3].*
ok "$(sed -n 's/^.*imported=\([0-9]*\).*/\1/p' "$work/fleet.txt") positions of $(sed -n 's/^column=ship .*names=//p' "$work/fleet.txt") ships: $(wc -c < "$work/fleet.gpt2" | tr -d ' ') bytes," \
    "$("$gps" info "$work/fleet.gpt2" | sed -n 's/^tracks_bytes=//p') of them for the tracks"
compare fleet 1000 "$work/fleet.gpt2" "$work/fleet_t.gpt2" "$work/parts/parts.gpsm"
planned "$work/fleet.gpt2" "$work/fleet_t.gpt2" "$work/parts/parts.gpsm"

# ---- Chrome: the ships in a view, and their tracks ----
"$python" -B - "$work" "$ROOT" << 'PY' || fail "see above"
import collections, pathlib, random, sys, urllib.parse
from types import SimpleNamespace

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "tests/validate"), str(root / "tests/e2e")]
import duckdb
import test_paint, test_seconds, test_tracks_page, values_duckdb

if not test_paint.browser.available():
    print("  SKIPPED (no Google Chrome): the map page")
    raise SystemExit(0)
con = duckdb.connect(str(work / "fleet.duckdb"), read_only=True, config=values_duckdb.LIMITS)
in_order = values_duckdb.Asker(con, "fleet", 0, 1).in_tracks


class Raw:
    """What the page's test asks its own ships for, from DuckDB's table of the raw rows"""
    first, last = con.execute("SELECT min(t), max(t) FROM points").fetchone()

    @staticmethod
    def track(name, t0, t1, every):
        meant = f"ship = '{name}' AND t BETWEEN {t0} AND {t1}"
        return ([SimpleNamespace(x=x, y=y, time=t) for x, y, t, *_ in con.execute(in_order(meant, every, t0)).fetchall()], con.execute(f"SELECT count(*) FROM points WHERE {meant}").fetchone()[0])


class Page(test_tracks_page.Page):
    def names_in_view(self):
        zoom, (left, top, right, bottom), window, across = self.chrome.js("map.getZoom()"), test_paint.view(self.chrome), self.window(), 256 << self.chrome.js("map.getZoom()")
        when = f"AND t BETWEEN {window[0]} AND {window[1]}" if window else ""
        return collections.Counter(dict(con.execute(f"""SELECT ship, count(*) FROM points WHERE ((x >> {24 - zoom})::BIGINT - {left} + {4 * across}) % {across} < {min(right - left, across)}
            AND y >> {24 - zoom} BETWEEN {top} AND {bottom - 1} {when} GROUP BY 1""").fetchall()))


rng, seen, drawn, lists = random.Random(51), 0, 0, 0
with test_seconds.Served(work / "fleet.gpt2") as server, test_paint.browser.Browser(1300, 900, webgl="software") as chrome:
    page = Page(chrome, server, Raw(), "fleet")
    for i in range(18):
        near = con.execute("SELECT x, y, t, ship FROM points OFFSET ? LIMIT 1", [rng.randrange(8000000)]).fetchone()
        others = [r[0] for r in con.execute(f"SELECT DISTINCT ship FROM points WHERE abs(x::BIGINT - {near[0]}) < {1 << rng.choice((16, 20, 24))} AND abs(y::BIGINT - {near[1]}) < {1 << 20} ORDER BY hash(ship) LIMIT 40").fetchall()]
        ships = list(dict.fromkeys([near[3], *rng.sample(others, min(len(others), rng.randrange(4)))]))[:4]
        ask = f"track={','.join(ships)}"
        if i % 3:
            t0 = near[2] - near[2] % 300 - 300 * rng.randrange(100)
            ask = f"t0={max(t0, 1672531200)}&t1={min(near[2] - near[2] % 300 + 300 * rng.randrange(1, 100), 1672617600) - 1}&{ask}"
        lat, lon = values_duckdb.math.degrees(values_duckdb.math.atan(values_duckdb.math.sinh(values_duckdb.math.pi * (1 - 2 * (near[1] + 0.5) / 2**32)))), (near[0] + 0.5) / 2**32 * 360 - 180
        page.open(ask, zoom=rng.choice((3, 5, 7, 9, 11, 13)), lat=lat, lon=lon)
        seen += sum(page.check_list(ships).values())
        drawn += page.check_tracks(ships)
        lists += 1
    assert not test_paint.problems(chrome), test_paint.problems(chrome)
assert lists == 18 and seen > 100000 and drawn > 5000, (lists, seen, drawn)
print(f"  ok  the map page in Chrome: {lists} times it lists the ships in the view as DuckDB counts them, {seen:,} positions, and draws the tracks that DuckDB lists, {drawn:,} points")
PY

# ---- Five months of ships ----
if [ "${STEP51_LARGE:-0}" = 1 ] && [ "$(ls data/raw/ais/AIS_2023_*.zip 2> /dev/null | wc -l)" -eq 151 ]; then
    mkdir "$folder/large" && work=$folder/large || exit 1
    five_months fleet 300 "--tracks ship" "--tracks ship" "${columns[@]}"
    rm -rf "$work"
    work=$folder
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
if [ $wasm = 0 ]; then
    echo "  SKIPPED (no node, or no emcc and no Docker for make wasm): the browser reader"
    echo "step-51.sh: PASSED"
    exit 0
fi
unzip -p $raw | awk 'NR == 1 || NR % 10 == 2' > "$work/some.csv" && "$gps" import "${columns[@]}" -o "$work/some.pts" "$work/some.csv" > "$work/log" &&
    "$gps" build --time-step 300 --tracks ship --by-time -o "$work/some.gpt2" "$work/some.pts" > /dev/null &&
    "$gps" build --time-step 60 --tracks ship -o "$work/more.gpt2" "$work/some.pts" > /dev/null &&
    python3 -I -B tools/site.py "$work/site" "$work/some.gpt2" "$work/more.gpt2" --gpstiles "$gps" > /dev/null || fail "making the folder for a web server"
python3 -B - "$work/site" "$ROOT" << 'PY' || fail "see above"
import pathlib, sys

site, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "tests/validate")]
import online

total = online.like_the_server(root / "build/gpstiles", site, {"some": "data/some.gpt2", "more": "data/more.gpt2"}, 5100)
assert total["same"] == 1200 and total["different"] > 300 and total["wrong answers of the server"] > 50 and total["refused at first"] <= 24, total
print(f"  ok  the browser reader: {total['same']:,} answers about every tenth position are the server's, {total['different']} of them how many different ships, types or states there are; "
      f"{total['wrong answers of the server']} answers of the web server were wrong, {total['refused at first']} questions had to be asked twice")
PY
echo "step-51.sh: PASSED"

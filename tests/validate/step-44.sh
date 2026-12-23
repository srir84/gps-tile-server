#!/bin/bash
# step-44.sh: validates Step 44 (Arrow streams, Python in one process, DuckDB):
#   - the library's release package: built twice, the same bytes; unpacked somewhere else, its library and its extension work
#   - the extension's own tests (tests/duckdb/), with every DuckDB there is: data/tools/venv/ and STEP44_DUCKDB="python ..."
#   With T-Drive's 10 million points as one file, as 7 daily segments, and with a rollup:
#   - 2,000 random boxes, polygons and time windows, asked through HTTP, the browser reader (if wasm/dist/ is there), Python and
#     DuckDB, there all in one statement: count, histogram and quantiles are the same everywhere, and what NumPy counts over
#     the .pts file. What one of them refuses, all refuse; with `effort` it is answered
#   - DuckDB joins places with our file, and with the raw points in a table of its own: the same answers
#   - the rows that Python hands out as arrays, as an Arrow stream and as a table, DuckDB's scan and export.csv: the same
#   - rows in Python at least 20 times faster than as CSV from the server
# Needs data/build/ and data/tools/venv/ with DuckDB, NumPy and PyArrow (SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
skip() { echo "  SKIPPED ($*)"; exit 0; }
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step44.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
python=$ROOT/data/tools/venv/bin/python
[ -x "$python" ] && "$python" -I -c 'import duckdb, numpy, pyarrow' 2> /dev/null || python=

for i in 1 2; do
    RELEASE_DUCKDB_PYTHON=${python:-none} SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test "$work/release$i" > "$work/log" 2>&1 ||
        fail "tools/release.sh failed: $(tail -5 "$work/log")"
done
said=$(sed -n 's/^release: library: //p' "$work/log")
for f in "$work"/release1/*.tar.gz; do
    cmp -s "$f" "$work/release2/$(basename "$f")" || fail "$(basename "$f") isn't the same when it is built again"
done
echo "  ok  $said, and the same bytes when built again"
[ -n "$python" ] || skip "the rest: no data/tools/venv with duckdb, numpy and pyarrow"

mkdir "$work/release" && for f in "$work"/release1/*.tar.gz; do tar -C "$work/release" -xzf "$f" || fail "can't unpack $f"; done
export GPSTILES_BIN GPSTILES_LIB GPSTILES_EXTENSION
GPSTILES_BIN=$(ls "$work"/release/gpstiles-test-*/gpstiles)
GPSTILES_LIB=$(ls "$work"/release/*/lib/libgpstiles.1.dylib "$work"/release/*/lib/libgpstiles.so.1 2> /dev/null)
GPSTILES_EXTENSION=$(ls "$work"/release/*/duckdb/gpstiles.duckdb_extension)
mkdir -p build
for p in "$python" ${STEP44_DUCKDB:-}; do
    said=$("$p" -B tests/duckdb/test_duckdb.py 2>&1) || fail "tests/duckdb/test_duckdb.py with $p: $(grep -v ^PASS <<< "$said" | tail -15)"
    echo "  ok  $("$p" -I -c 'import duckdb; print("DuckDB", duckdb.__version__)'): $(tail -1 <<< "$said")"
done

[ -f data/build/tdrive-timed.pts ] || skip "the rest: no data/build/tdrive-timed.pts"
cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"
wasm=1
command -v node > /dev/null || wasm=0
if [ $wasm = 1 ] && { [ ! -f wasm/dist/gpstiles.wasm ] || [ -n "$(find wasm/gpsw.c wasm/exports.txt src -newer wasm/dist/gpstiles.wasm | head -1)" ]; }; then
    { docker info > /dev/null 2>&1 && make --no-print-directory -s wasm > /dev/null 2>&1; } || wasm=0
fi
[ $wasm = 1 ] || echo "  SKIPPED (no node, or wasm/dist can't be built): the browser reader"

"$python" -I -B - "$work" "$ROOT" $wasm <<'PY' || fail "see above"
import collections, concurrent.futures, csv, http.client, io, json, math, os, pathlib, queue, random, statistics, subprocess, sys, time
import duckdb
import numpy as np
import pyarrow as pa

work, root, with_browser = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3] == "1"
sys.path[:0] = [str(root / "python" / "src"), str(root / "tests" / "validate")]
import gpstiles
import points as truth
from points import DAY, FIRST

BIN, POINTS, STEP, ASKED = os.environ["GPSTILES_BIN"], root / "data/build/tdrive-timed.pts", 10, 2000
LIMIT = 85.05112877980659


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stderr.strip()}")


one, days = work / "one.gpt2", [FIRST + i * DAY for i in range(8)]
run(work / "split", POINTS, work / "day", *days)
parts = [work / f"day{i:02d}.gpt2" for i in range(7)]
with concurrent.futures.ThreadPoolExecutor(5) as pool:
    reading = pool.submit(truth.Points, POINTS, FIRST, STEP)
    list(pool.map(lambda f: run(BIN, "build", "--grid", f"{FIRST}:{STEP}", "-o", *f), [(one, POINTS), *((p, p.with_suffix(".pts")) for p in parts)]))
    pts = reading.result()
segs, rolled = work / "days.gpsm", work / "rolled.gpsm"
for m in (segs, rolled):
    run(BIN, "manifest", "add", m, *parts)
run(BIN, "merge", "--rollup", rolled)
paths = {"one": one, "days": segs, "rolled": rolled}
ours = {name: gpstiles.open(p) for name, p in paths.items()}
sql = duckdb.connect(config={"allow_unsigned_extensions": True})
sql.execute(f"LOAD '{os.environ['GPSTILES_EXTENSION']}'")


class Browser:
    """The browser reader, without a browser: tests/wasm/ask.mjs."""

    def __init__(self):
        self.process = subprocess.Popen(["node", root / "tests/wasm/ask.mjs", *paths.values()], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def get(self, path):
        print(path, file=self.process.stdin, flush=True)
        r = json.loads(self.process.stdout.readline())
        return r["status"], r["body"].encode("latin-1")


def text(v):
    return ",".join(np.format_float_positional(x, trim="0") for x in np.ravel(v))


# ---- 2,000 questions, everywhere ----
rng = random.Random(4444)
# Two of them with a comb of 31 teeth through the whole city, whose sides cut more squares than anybody looks at without `effort`.
comb = [(116.15, 39.75), *((116.16 + 0.008 * i, 40.05 if i % 2 else 39.8) for i in range(62)), (116.66, 39.75)]
asked = [(i, w, sorted(rng.sample(range(FIRST - DAY, FIRST + 8 * DAY), rng.choice((2, 9, 65)))), [0.5, rng.random()])
         for i, w in enumerate([{"poly": comb}, {"poly": comb, "t0": FIRST + DAY, "t1": FIRST + 3 * DAY}, *truth.questions(pts, rng, ASKED - 2)])]
browsers, refused = queue.SimpleQueue(), collections.defaultdict(list)
for _ in range(6 if with_browser else 0):
    browsers.put(Browser())


def check(question):
    """Asks the server, the browser reader and Python. Returns what is true."""
    i, w, edges, shares = question
    at = np.sort(pts.time[pts.asked(w)])
    n = len(at)
    hist = np.diff(np.searchsorted(at, edges, side="left")).tolist()
    half = [int(at[max(1, n - math.floor(n - n * q)) - 1]) for q in shares] if n else None
    url = "&".join(f"{k}={text(v)}" if k in ("bbox", "poly") else f"{k}={v}" for k, v in w.items())
    if "poly" not in w and "bbox" not in w:
        url = f"bbox=-180,{-LIMIT},180,{LIMIT}&{url}".rstrip("&")
    browser = browsers.get() if with_browser else None
    try:
        for name, ds in ours.items():
            path = f"/api/datasets/{name}/count?{url}"
            c = http.client.HTTPConnection("127.0.0.1", server.port, timeout=60)
            c.request("GET", path)
            r = c.getresponse()
            web = r.status, r.read()
            c.close()
            assert browser is None or browser.get(path) == web, (name, w, web)
            if web[0] == 422:
                refused[name].append(i)
                for ask in (ds.count, lambda **k: ds.histogram(edges=edges, **k), lambda **k: ds.quantiles(shares, **k)):
                    try:
                        raise AssertionError((name, w, edges, ask(**w)))
                    except gpstiles.LimitError:
                        pass
                more = {"effort": 1000}
            else:
                assert web[0] == 200 and json.loads(web[1])["count"] == n, (name, w, n, web)
                more = {}
            assert ds.count(**w, **more) == n, (name, w, n)
            assert ds.histogram(edges=edges, **w, **more).counts.tolist() == hist, (name, w)
            q = ds.quantiles(shares, **w, **more)
            assert (q.astype("int64").tolist() == half) if n else np.isnat(q).all(), (name, w, q, half)
    finally:
        if browser is not None:
            browsers.put(browser)
    return n, hist, half


with gpstiles.serve(*paths.values()) as server:
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        true = list(pool.map(check, asked))
    full = sum(n > 0 for n, *_ in true)
    assert full > 0.6 * ASKED and 0 < len(refused["one"]) < 0.05 * ASKED, (full, {k: len(v) for k, v in refused.items()})
    print(f"  ok  {ASKED:,} questions to one file, 7 days, and 7 days with a rollup: HTTP, {'the browser reader, ' if with_browser else ''}Python and NumPy agree ({full:,} "
          f"not empty, up to {max(n for n, *_ in true):,} points; too much work for {len(refused['one'])}, {len(refused['days'])} and {len(refused['rolled'])}: refused by all, right with `effort`)")

    # the same in SQL: a table of questions
    utc = lambda s: f"make_timestamp({s}::BIGINT * 1000000)"
    sql.execute("CREATE TABLE q (i INTEGER, bbox DOUBLE[], poly DOUBLE[][], t0 BIGINT, t1 BIGINT, edges BIGINT[], shares DOUBLE[])")
    sql.executemany("INSERT INTO q VALUES (?, ?, ?, ?, ?, ?, ?)",
                    [(i, list(w["bbox"]) if "bbox" in w else None, [list(c) for c in w["poly"]] if "poly" in w else None, w.get("t0"), w.get("t1"), edges, shares)
                     for i, w, edges, shares in asked])
    spent = {}
    for name, path in paths.items():
        t = time.perf_counter()
        for place, chosen in (("bbox", "poly IS NULL"), ("poly", "poly IS NOT NULL")):
            count = f"CASE WHEN {place} IS NULL AND t0 IS NULL THEN gpstiles_count($1) WHEN {place} IS NULL THEN gpstiles_count($1, {utc('t0')}, {utc('t1')}) " \
                    f"WHEN t0 IS NULL THEN gpstiles_count($1, {place}) ELSE gpstiles_count($1, {place}, {utc('t0')}, {utc('t1')}) END"
            quantile = count.replace("gpstiles_count(", "gpstiles_quantile(").replace("($1)", "($1, shares)").replace("($1, make", "($1, shares, make") \
                            .replace(f"($1, {place}", f"($1, {place}, shares")
            assert quantile.count("shares") == 4, quantile
            moments = f"list_transform(edges, lambda e: {utc('e')})"
            hist = f"CASE WHEN t0 IS NOT NULL THEN NULL WHEN {place} IS NULL THEN gpstiles_histogram($1, {moments}) ELSE gpstiles_histogram($1, {place}, {moments}) END"
            got = sql.execute(f"SELECT i, {count}, list_transform({quantile}, lambda t: epoch(t)::BIGINT), {hist} FROM q WHERE {chosen} AND i NOT IN (SELECT unnest($2::INTEGER[]))",
                              [str(path), refused[name]]).fetchall()
            assert len(got) > 0.6 * ASKED / 3
            for i, n, half, h in got:
                assert n == true[i][0] and half == true[i][2] and (h is None or h == true[i][1]), (name, asked[i], n, half, true[i])
        spent[name] = time.perf_counter() - t
        for i in refused[name]:
            w = asked[i][1]
            window = "".join(f", {k} := {utc(w[k])}" for k in ("t0", "t1") if k in w)
            try:
                sql.execute("SELECT gpstiles_count(?, ?::DOUBLE[][])", [str(path), w["poly"]]).fetchall() if not window else \
                    sql.execute(f"SELECT gpstiles_count(?, ?::DOUBLE[][], {utc(w['t0'])}, {utc(w['t1'])})", [str(path), w["poly"]]).fetchall()
                raise AssertionError((name, w))
            except duckdb.Error as e:
                assert "effort" in str(e), e
            assert sql.execute(f"SELECT count(*) FROM gpstiles_scan(?, poly := ?::DOUBLE[][]{window}, effort := 1000)", [str(path), w["poly"]]).fetchall() == [(true[i][0],)]
    print(f"  ok  the same in DuckDB, as two statements over a table of questions: count, quantiles, histograms ({', '.join(f'{ASKED / s:,.0f}' for s in spent.values())} questions a second)")

    # ---- joins: our file, and the raw points in a table of DuckDB's own ----
    sql.register("raw_points", pa.table({"x": pts.x, "y": pts.y, "t": pts.time}))
    sql.execute("CREATE TABLE raw AS SELECT * FROM raw_points")
    places = [(i, *truth.to_world(b[0], b[3]), *truth.to_world(b[2], b[1]), list(b)) for i, b in enumerate(w["bbox"] for _, w, *_ in asked[:1000] if "bbox" in w)][:60]
    sql.execute("CREATE TABLE place (i INTEGER, x0 BIGINT, y0 BIGINT, x1 BIGINT, y1 BIGINT, bbox DOUBLE[])")
    sql.executemany("INSERT INTO place VALUES (?, ?, ?, ?, ?, ?)", places)
    want = sql.execute("SELECT i, count(*), epoch(quantile_disc(make_timestamp(t * 1000000), 0.9))::BIGINT FROM raw JOIN place ON x BETWEEN x0 AND x1 AND y BETWEEN y0 AND y1 GROUP BY i ORDER BY i").fetchall()
    for path in paths.values():
        assert want == sql.execute("FROM (SELECT i, gpstiles_count(?, bbox) AS n, epoch(gpstiles_quantile(?, bbox, 0.9))::BIGINT FROM place) WHERE n > 0 ORDER BY i", [str(path)] * 2).fetchall()
        assert sql.execute("SELECT date_trunc('hour', time) AS h, count(*) FROM gpstiles_scan(?, bbox := [116.3, 39.9, 116.4, 40.0]) GROUP BY h ORDER BY h", [str(path)]).fetchall() == \
            sql.execute("SELECT date_trunc('hour', make_timestamp(t * 1000000)) AS h, count(*) FROM raw WHERE x BETWEEN ? AND ? AND y BETWEEN ? AND ? GROUP BY h ORDER BY h",
                        [truth.to_world(116.3, 40.0)[0], truth.to_world(116.4, 40.0)[0], truth.to_world(116.3, 40.0)[1], truth.to_world(116.3, 39.9)[1]]).fetchall()
    print(f"  ok  {len(places)} places joined with our file = the same places joined with the raw points in DuckDB's own table: count and quantile_disc; and a count by the hour")

    # ---- rows ----
    pairs, ratio = 0, []
    for i, w, *_ in asked:
        if not 0 < true[i][0] <= (20000 if "poly" in w else 300000) or i in refused["one"] + refused["days"]:  # the server exports no big polygons
            continue
        for name in ("one", "days"):
            rows = ours[name].rows(**w)
            t = [time.perf_counter()]
            arrays = rows.to_numpy()
            t.append(time.perf_counter())
            wire = server.export_csv(dataset_id=name, limit=300000, include_time=True, **(w if "poly" in w else {"bbox": (-180, -LIMIT, 180, LIMIT), **w}))
            parsed = list(csv.reader(io.StringIO(wire)))[1:]
            t.append(time.perf_counter())
            assert len(parsed) == true[i][0], (name, w)
            told = {"lon": np.array([float(r[0]) for r in parsed]), "lat": np.array([float(r[1]) for r in parsed]),
                    "time": np.array([r[2][:-1] for r in parsed], dtype="datetime64[s]")}
            # Of several segments, the library gives one after the other, and the server all in one order.
            ours_at, told_at = (slice(None) if name == "one" else np.lexsort((r["time"], np.round(r["lat"], 7), np.round(r["lon"], 7))) for r in (arrays, told))
            assert (told["time"][told_at] == arrays["time"][ours_at]).all(), (name, w)
            assert all(np.abs(told[c][told_at] - arrays[c][ours_at]).max() < 6e-10 for c in ("lon", "lat")), (name, w)  # nine digits, or more
            table = pa.table(rows)
            assert table.equals(rows.to_arrow(), check_metadata=True) and all(np.array_equal(table[c].to_numpy().astype(arrays[c].dtype), arrays[c]) for c in arrays), (name, w)
            window = "".join(f", {k} := {utc(w[k])}" for k in ("t0", "t1") if k in w)
            place = next((k for k in ("bbox", "poly") if k in w), None)
            scan = sql.execute(f"SELECT lon, lat, epoch(time)::BIGINT AS time FROM gpstiles_scan(?{f', {place} := ?::DOUBLE[]' + '[]' * (place == 'poly') if place else ''}{window}) ORDER BY row",
                               [str(paths[name])] + ([[list(c) for c in w["poly"]] if place == "poly" else list(w["bbox"])] if place else [])).fetchnumpy()
            assert all(np.array_equal(scan[c], arrays[c].astype(scan[c].dtype)) for c in scan), (name, w)
            if true[i][0] > 20000:
                ratio.append((t[2] - t[1]) / (t[1] - t[0]))
            pairs += 1
        if pairs >= 60:
            break
    assert pairs >= 60 and len(ratio) >= 10
    print(f"  ok  rows of {pairs // 2} questions, twice: arrays, Arrow stream, table, DuckDB's scan and export.csv are the same; into Python {statistics.median(ratio):.0f} times faster than as CSV (median; {min(ratio):.0f} to {max(ratio):.0f})")
    assert statistics.median(ratio) >= 20, sorted(ratio)

while with_browser and not browsers.empty():
    browsers.get().process.terminate()
for ds in ours.values():
    ds.close()
PY
echo "step 44: PASSED"

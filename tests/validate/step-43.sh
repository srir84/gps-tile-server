#!/bin/bash
# step-43.sh: validates Step 43 (libgpstiles, include/gpstiles.h):
#   - installed into a folder of its own with `make install-lib`, found with pkg-config, and used by examples/library/count.c, which
#     then starts without any setting
#   - loaded, used and unloaded 1,000 times (tests/lib/unload.c): nothing piles up
#   With data/build/tdrive-timed.pts and NumPy (SKIPPED without), on T-Drive's 10 million points, as one file, as 7 daily segments,
#   and with a rollup:
#   - all rows, read by 1, 4 and 16 threads together, with batches of three sizes: each exactly once, and always with the same number
#   - 240 random boxes, polygons and time windows, asked by 8 threads at once: count, histogram between arbitrary times, quantiles and
#     every row with its number, compared with what NumPy counts over the .pts file. DuckDB (if data/tools/venv/ has it) gives the
#     same quantiles with quantile_disc()
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
skip() { echo "  SKIPPED ($*)"; exit 0; }
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step43.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s all lib || fail "build failed"

make --no-print-directory -s install-lib PREFIX="$work/usr" || fail "make install-lib failed"
if command -v pkg-config > /dev/null; then
    flags=$(PKG_CONFIG_PATH="$work/usr/lib/pkgconfig" pkg-config --cflags --libs gpstiles) || fail "pkg-config doesn't find the library"
else
    flags="-I$work/usr/include -L$work/usr/lib -Wl,-rpath,$work/usr/lib -lgpstiles"
fi
unset LD_LIBRARY_PATH DYLD_LIBRARY_PATH
# shellcheck disable=SC2086
cc -std=c11 -Wall -Wextra -Werror -o "$work/count" examples/library/count.c $flags || fail "the example doesn't compile"
cc -std=c11 -O2 -Wall -Wextra -Werror -pthread -Iinclude -o "$work/unload" tests/lib/unload.c -ldl -lm || fail "tests/lib/unload.c doesn't compile"
python3 -I -B tests/lib/make_data.py "$work/small" "$ROOT/build/gpstiles" || fail "tests/lib/make_data.py failed"
said=$("$work/count" "$work/small/tiny.gpt2" -180 -85.05112877980659 180 85.05112877980659) || fail "the example, built as the README says, doesn't run"
[ "$(sed -n 2p <<< "$said")" = "in the box: 100" ] || fail "the example says: $said"
echo "  ok  installed, found by $(command -v pkg-config > /dev/null && echo pkg-config || echo "hand (no pkg-config here)"), and a program built with it starts"
"$work/unload" "$work"/usr/lib/libgpstiles.*1* "$work/small" || fail "tests/lib/unload.c failed"

[ -f data/build/tdrive-timed.pts ] || skip "the rest: no data/build/tdrive-timed.pts"
python3 -I -c 'import numpy' 2> /dev/null || skip "the rest: no NumPy"
cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"

GPSTILES_BIN="$ROOT/build/gpstiles" python3 -I -B - "$work" "$ROOT" <<'PY' || fail "see above"
import collections, concurrent.futures, ctypes, json, math, os, pathlib, random, subprocess, sys, time
from fractions import Fraction
import numpy as np

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "tests" / "e2e"), str(root / "tests" / "validate")]
import gpslib
import points as truth

BIN, POINTS = os.environ["GPSTILES_BIN"], root / "data/build/tdrive-timed.pts"
DAY, FIRST, STEP = truth.DAY, truth.FIRST, 10


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stderr.strip()}")
    return r.stdout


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
files = {name: gpslib.Dataset(path) for name, path in (("one", one), ("days", segs), ("rolled", rolled))}
for ds in files.values():
    ds.verify()
    i = ds.info()
    assert (i.points, i.time_min, i.time_max, i.time_step) == (len(pts), pts.time.min(), pts.time.max(), STEP), (i.points, i.time_min, i.time_max)

# ---- the example, compiled with the installed library ----
inside = pts.in_box(116.3, 39.9, 116.4, 40.0)
at = np.sort(pts.time[inside])
want = [f"in the box: {len(at)}", f"half of them came until {at[(len(at) + 1) // 2 - 1]}, 90% until {at[math.ceil(len(at) * 0.9) - 1]}",
        *("  {:.6f} {:.6f}".format(*pts.degrees(k)) for k in np.flatnonzero(inside)[:5])]
assert run(work / "count", one, 116.3, 39.9, 116.4, 40.0).splitlines()[1:] == want, want
print(f"  ok  examples/library/count.c: {len(at):,} points in a box, their quantiles and first rows")


# ---- random questions ----
def scan(ds, w, threads, capacity):
    """All rows and their numbers, in the order of these, read by several threads that have a handle each."""
    lib, handles, most, error = gpslib.Dataset.lib, [ctypes.c_void_p()], ctypes.c_uint64(), gpslib.Error()
    assert lib.gpstiles_scan_open(ds.handle, ctypes.byref(w), ctypes.byref(handles[0]), ctypes.byref(most), ctypes.byref(error)) == 0, error.message
    for _ in range(threads - 1):
        handles.append(ctypes.c_void_p())
        assert lib.gpstiles_scan_fork(handles[0], ctypes.byref(handles[-1]), ctypes.byref(error)) == 0, error.message

    def read(handle):
        x, y, t, row = np.empty(capacity, np.uint32), np.empty(capacity, np.uint32), np.empty(capacity, np.int64), np.empty(capacity, np.uint64)
        b, got, why = gpslib.Batch(struct_size=ctypes.sizeof(gpslib.Batch), capacity=capacity, x=x.ctypes.data, y=y.ctypes.data, time=t.ctypes.data,
                                   row=row.ctypes.data), [], gpslib.Error()
        while (rc := lib.gpstiles_scan_next(handle, ctypes.byref(b), ctypes.byref(why))) == 0:
            assert b.first_row == row[0]
            got.append((b.first_row, x[:b.rows].copy(), y[:b.rows].copy(), t[:b.rows].copy(), row[:b.rows].copy()))
        assert rc == 1, why.message
        return got

    with concurrent.futures.ThreadPoolExecutor(threads) as pool:
        parts = sorted((part for got in pool.map(read, handles) for part in got), key=lambda p: p[0])
    for h in handles:
        lib.gpstiles_scan_close(h)
    columns = [np.concatenate([p[i] for p in parts] or [np.empty(0, np.int64)]).astype(np.int64) for i in (1, 2, 3, 4)]
    assert len(columns[3]) <= most.value and (np.diff(columns[3]) > 0).all()
    return columns


def sorted_rows(columns):
    return [c[np.lexsort((columns[2], columns[1], columns[0]))] for c in columns[:3]]


# ---- every row, by many threads ----
true, whole = [pts.x, pts.y, pts.time], {}
for name, ds in files.items():
    times = []
    for threads, capacity in ((1, 16384), (4, 5000), (16, 65536)):
        t = time.perf_counter()
        got = scan(ds, gpslib.where(), threads, capacity)
        times.append(time.perf_counter() - t)
        whole.setdefault(name, got)
        assert np.array_equal(got[3], np.arange(len(pts))) and all(np.array_equal(g, w) for g, w in zip(got, whole[name])), (name, threads)
    got, want = (whole[name][:3], true) if name == "one" else (sorted_rows(whole[name]), sorted_rows(true))
    assert all(np.array_equal(g, t) for g, t in zip(got, want)), name
    print(f"  ok  {name}: all {len(pts):,} rows, each once and with the same number with 1, 4 and 16 threads ({', '.join(f'{len(pts) / t / 1e6:.0f}' for t in times)} million a second, Python's copies included)")


tables = collections.Counter()
quantiles_seen = []


def check(question):
    w, seed = question
    rng = random.Random(seed)
    rows = np.flatnonzero(pts.asked(w))
    at = np.sort(pts.time[rows])
    edges = sorted(rng.sample(range(FIRST - DAY, FIRST + 8 * DAY), rng.choice((2, 8, 169, 4097))))
    hist = np.diff(np.searchsorted(at, edges, side="left")).tolist()
    written = ["0", "1", "0.5", "0.07", "0.55", *(f"0.{rng.randrange(10**d):0{d}d}" for d in rng.choices((2, 3, 6), k=rng.choice((0, 3, 61))))]
    shares, n = [float(q) for q in written], len(at)
    want = [int(at[max(1, math.ceil(Fraction(q) * n)) - 1]) for q in written] if n else None  # exactly
    where = gpslib.where(**w)
    for name, ds in files.items():
        try:
            assert ds.count(where) == n, (name, w)
            assert ds.histogram(edges, where) == hist, (name, w)
            assert ds.quantiles(shares, where) == want, (name, w)
            if n < 400000:
                got, true = scan(ds, where, rng.choice((1, 1, 3)), rng.choice((333, 2048, 30000))), [pts.x[rows], pts.y[rows], pts.time[rows]]
                assert all(np.array_equal(g, all_of_them[got[3]]) for g, all_of_them in zip(got, whole[name])), (name, w)
                if name == "one":
                    assert np.array_equal(got[3], rows), w
                else:
                    got, true = sorted_rows(got), sorted_rows(true)
                assert all(np.array_equal(g, t) for g, t in zip(got, true)), (name, w)
                tables["rows"] += n
                tables["scans"] += 1
        except gpslib.Refused as e:
            assert e.code == -6, (name, w, e)
            more = gpslib.where(**w, effort=1000)  # more work than the server would do: then it is answered
            assert ds.count(more) == n and ds.histogram(edges, more) == hist and ds.quantiles(shares, more) == want, (name, w)
            tables["effort"] += 1
    if 0 < n < 200000 and "poly" not in w:
        quantiles_seen.append((written, at, want))
    return n


# A comb of 31 teeth through the whole city, whose sides cut more squares than the server looks at
comb = [(116.15, 39.75), *((116.16 + 0.008 * i, 40.05 if i % 2 else 39.8) for i in range(62)), (116.66, 39.75)]
asked = [({"poly": comb}, 0), ({"poly": comb, "t0": FIRST + DAY, "t1": FIRST + 3 * DAY}, 1), *((w, i) for i, w in enumerate(truth.questions(pts, random.Random(4343), 238)))]
with concurrent.futures.ThreadPoolExecutor(8) as pool:
    counts = list(pool.map(check, asked))
full = sum(n > 0 for n in counts)
assert full > 0.6 * len(asked) and tables["scans"] > 300 and tables["effort"] == 6, (full, tables)
print(f"  ok  {len(asked)} boxes, polygons and time windows by 8 threads, on one file, 7 days, and 7 days with a rollup: count, histogram between "
      f"2 to 4,097 arbitrary times and quantiles are what NumPy finds ({full} not empty, up to {max(counts):,} points; a comb with 31 teeth is refused, and right with `effort`)")
print(f"  ok  {tables['scans']} scans of them: {tables['rows']:,} rows with place, time and number, the same as in the .pts file")

venv = root / "data/tools/venv/bin/python"
if venv.exists() and subprocess.run([venv, "-I", "-c", "import duckdb"], capture_output=True).returncode == 0:
    # With shares that are written as decimals DuckDB computes exactly, too; as DOUBLEs, versions before 2.0.1 make 0.55 of 100 the 56th
    ask = "import duckdb, json, sys\nfor line in sys.stdin:\n    q, t = json.loads(line)\n    print(json.dumps(duckdb.execute('SELECT quantile_disc(t, [' + ', '.join(f'{x}::DECIMAL(7,6)' for x in q) + ']) FROM (SELECT unnest(?::BIGINT[]) t)', [t]).fetchone()[0]))\n"
    some = sorted(quantiles_seen, key=lambda s: len(s[1]))[-60:]
    said = subprocess.run([venv, "-c", ask], input="".join(json.dumps((q, t.tolist())) + "\n" for q, t, _ in some), capture_output=True, text=True, check=True)
    assert [json.loads(line) for line in said.stdout.splitlines()] == [want for *_, want in some]
    print(f"  ok  DuckDB's quantile_disc() gives the same {sum(len(q) for q, *_ in some):,} quantiles")
else:
    print("  SKIPPED (no DuckDB in data/tools/venv): quantile_disc()")

for ds in files.values():
    ds.__exit__()
PY

echo "step 43: PASSED"

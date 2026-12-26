#!/bin/bash
# step-49.sh: validates Step 49 (files that know each point's second: gpstiles build --seconds) on the Beijing taxis, and with STEP49_LARGE=1 on New
# York's 668 million points and 1.2 billion ships, too (about 20 minutes, and 14 GB of disk for a while):
#   - without --seconds the file is, byte for byte, the one that the program wrote before there were seconds; with it the same and one part more
#   - 600 boxes and 18 tiles whose windows begin and end at any second, answered from the raw files (bench/queries.py; New York's by DuckDB): by
#     place, by time and as the program chooses, and the boxes through HTTP, every answer is right
#   - windows of whole steps take no longer than if the file didn't know the seconds (STEP49_TIMES=0: only told, not checked)
#   - step 44's 2,000 questions with files that know the seconds: the server, the browser reader, Python and DuckDB give NumPy's answers from the raw
#     points: counts, histograms with edges at any second, quantiles, rows
#   - the browser reader gives the server's answers, from a web server of which every tenth answer is wrong
# The first four need data/build/, the fourth also data/tools/venv/ with DuckDB, NumPy and PyArrow, the last one node, and emcc or Docker (SKIPPED
# without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step49.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s build/gpstiles build/demo-gen || fail "make failed"

if [ -f data/build/tdrive-timed.pts ]; then
    # shellcheck disable=SC2046
    cc -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc -o "$work/two_orders" tests/bench/two_orders.c $(ls build/obj/src/*.o | grep -v '/main\.o$') build/obj/www.o -lz -lm -lpthread ||
        fail "can't build tests/bench/two_orders.c"
    python3 -B - "$work" "$ROOT" "${STEP49_LARGE:-0}" "${STEP49_TIMES:-1}" <<'PY' || fail "see above"
import concurrent.futures, hashlib, http.client, json, pathlib, re, statistics, struct, subprocess, sys, time

work, root, large, timed = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3] == "1", sys.argv[4] == "1"
program, data = root / "build/gpstiles", root / "data/build"


def ok(text):
    print(f"  ok  {text}", flush=True)


def run(*args):
    done = subprocess.run([program, *map(str, args)], capture_output=True, text=True)
    assert done.returncode == 0, (args, done.stderr[-500:])
    return done.stdout


def verified(file):
    """How long `verify` takes, and the most memory it has, in MiB"""
    linux, begin = sys.platform != "darwin", time.monotonic()
    done = subprocess.run(["/usr/bin/time", "-v" if linux else "-l", program, "verify", file], capture_output=True, text=True)
    assert done.returncode == 0 and "seconds=yes" in done.stdout, (done.stdout, done.stderr[-500:])
    n = int(re.search(r"Maximum resident set size \(kbytes\): (\d+)" if linux else r"(\d+)\s+maximum resident set size", done.stderr).group(1))
    return time.monotonic() - begin, n / 1024 if linux else n / 2**20


def sections(file):
    """{name: (offset, size)} of the parts that stand between the points by place and the time index, and where the index begins"""
    with open(file, "rb") as f:
        head = f.read(512)
    records = [struct.unpack_from("<4sIQQ", head, 408 + 24 * i) for i in range(4)]
    return {name.decode(): (at, size) for name, _, at, size in records if size}, struct.unpack_from("<Q", head, 344)[0]


def same(one, at_one, other, at_other, size):
    with open(one, "rb") as a, open(other, "rb") as b:
        a.seek(at_one), b.seek(at_other)
        while size > 0:
            n = min(size, 1 << 24)
            if a.read(n) != b.read(n):
                return False
            size -= n
    return True


def questions(step, name):
    asked = json.loads((root / f"bench/results/step{step}/queries_{name}.json").read_text())
    boxes = [q for q in asked["queries"] if q["class"] in asked["classes"]]
    lines = [f"{q['class']} box {q['x0']} {q['y0']} {q['x1']} {q['y1']} {q['gpstiles_t0']} {q['gpstiles_t1']} {q['expected_count']}" for q in boxes]
    lines += [f"tile_{q['class'][-2:]} tile {q['z']} {q['x']} {q['y']} {q['gpstiles_t0']} {q['gpstiles_t1']} {q['expected_count']}" for q in asked["tile_queries"]]
    assert len(boxes) == 600 and len(lines) == 618, (name, len(lines))
    return asked, "\n".join(lines) + "\n"


def times(file, lines, *steps):
    """For each kind of question, a row for each one: 1 if the program asks by time; ms by place, by time, and as it chooses. Wrong answers end this."""
    done = subprocess.run([work / "two_orders", file, *steps], input=lines, capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    kinds = {}
    for line in done.stdout.splitlines():
        kind, by_time, *ms = line.split()
        kinds.setdefault(kind, []).append((int(by_time), *map(float, ms[:3])))
    assert sum(map(len, kinds.values())) == 618, done.stdout[-300:]
    return kinds


def any_second(name, file, step):
    """Windows that begin and end at any second, and then windows of whole steps, with the seconds and as if there were none."""
    asked, lines = questions(49, name)
    cut = sum(q["gpstiles_t0"] % step != asked["time_min"] % step for q in asked["queries"] if q["class"] in asked["classes"])
    assert asked["time_step"] == 1 and cut > 500, (name, cut)
    parts, (_, whole) = times(file, lines), questions(47, name)
    runs = {know: [] for know in ((), ("steps",))}
    for know in ((), ("steps",), ("steps",), ()):
        runs[know].append(times(file, whole, *know))
    print(f"      {name}: ms for a question (median), by place, by time and as the program chooses: a window that cuts steps; one of whole steps; the same if the file had no seconds")
    for kind, rows in parts.items():
        shown = [[statistics.median(r[k] for r in rows) for k in (1, 2, 3)]]
        for know in ((), ("steps",)):
            best = [[min(r[i][k] for r in (once[kind] for once in runs[know])) for i in range(len(rows))] for k in (1, 2, 3)]
            shown.append([statistics.median(b) for b in best] + [sum(map(sum, best))])
        print(f"        {kind:10}" + "   ".join("".join(f"{v:9.3f}" for v in s[:3]) for s in shown) + f"   {sum(r[0] for r in rows):3} of {len(rows)} by time")
        with_them, without = shown[1][3], shown[2][3]
        assert not timed or with_them <= 1.2 * without + 0.03 * len(rows), (name, kind, "whole steps are slower in a file that knows the seconds", with_them, without)
    ok(f"{name}: 600 boxes and 18 tiles, {cut} of them from the middle of a step: by place, by time and as the program chooses, as many points as in the raw data")
    return asked


def through_http(name, asked, *files):
    server = subprocess.Popen([program, "serve", "--port", "0", *files], stdout=subprocess.PIPE, text=True)
    try:
        port = int(server.stdout.readline().rsplit(":", 1)[1].split("/")[0])
        line = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        for q in asked["queries"]:
            for file in files:
                line.request("GET", f"/api/datasets/{file.stem}/count?bbox={q['west']},{q['south']},{q['east']},{q['north']}&t0={q['gpstiles_t0']}&t1={q['gpstiles_t1']}")
                answer = line.getresponse()
                body = json.loads(answer.read())
                assert answer.status == 200 and body["count"] == q["expected_count"], (q, file, body)
                if answer.will_close:
                    line.close()
        ok(f"{name} through HTTP: the {len(asked['queries'])} boxes, the right numbers from {len(files)} files")
    finally:
        server.terminate()
        server.wait()


before = "58a09fd20516154757a8ef0053ea9510a4e03a56d68cbf3590e8c803b8fc3f54"  # build --time-step 10 of these points by step 38's program
steps, exact, both = (work / f"{n}.gpt2" for n in ("steps", "exact", "both"))
with concurrent.futures.ThreadPoolExecutor(3) as pool:
    list(pool.map(lambda job: run("build", "--time-step", 10, *job[1:], "-o", job[0], data / "tdrive-timed.pts"), ((steps,), (exact, "--seconds"), (both, "--seconds", "--by-time"))))
assert hashlib.sha256(steps.read_bytes()).hexdigest() == before, "without --seconds the file isn't what it was"
(parts, index), (none, index_before) = sections(exact), sections(steps)
at, size = parts["SECS"]
assert none == {} and size == -(-10064891 // 8184) * 4096 and same(steps, 512, exact, 512, index_before - 512) and same(steps, index_before, exact, index, steps.stat().st_size - index_before), (parts, none)
ok(f"without --seconds the same bytes as before step 49; with it one part more, {size:,} bytes, {8 * size / 10064891:.2f} bits a point: {steps.stat().st_size:,} bytes become {exact.stat().st_size:,}")
told = [dict(line.split("=", 1) for line in run("info", f).splitlines()) for f in (steps, exact)]
assert (int(told[0]["time_max"]) - 1201959045) % 10 == 0 and told[1]["time_max"] == "1202492359" and int(told[1]["seconds_bytes"]) == size, told
took, used = zip(*(verified(f) for f in (exact, both)))
assert used[0] <= 9.0 and used[1] <= 13.0, used  # measured: 7.4 and 11.2
ok(f"verify: {took[0]:.1f} s and {used[0]:.1f} MiB of memory, with the points by time {took[1]:.1f} s and {used[1]:.1f} MiB")
through_http("tdrive", any_second("tdrive", both, 10), exact, both)

ships = sorted((data / "ais-timed").glob("AIS_2023_*.pts"))
for name, step, points in (("nyc", 1800, [data / "nyc-taxi-timed.pts"]), ("ais", 300, ships)) if large else ():
    if not points or not points[0].exists():
        print(f"  SKIPPED ({name}: no points in data/build)")
        continue
    file, begin = work / f"{name}.gpt2", time.time()
    run("build", "--time-step", step, "--seconds", "--by-time", "-o", file, *points)
    size = {k: v[1] for k, v in sections(file)[0].items()}
    ok(f"{name}: build --seconds --by-time in {time.time() - begin:.0f} s, {file.stat().st_size:,} bytes, {size['SECS']:,} of them for the seconds and {size['TORD']:,} for the points by time")
    took, used = verified(file)
    ok(f"{name}: verify in {took:.0f} s, with {used:.0f} MiB of memory")
    through_http(name, any_second(name, file, step), file)
    file.unlink()
PY
else
    echo "  SKIPPED (no data/build/tdrive-timed.pts): the raw data's answers, by place and by time"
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

# ---- Every program ----
python=$ROOT/data/tools/venv/bin/python
if [ ! -f data/build/tdrive-timed.pts ] || ! "$python" -I -c 'import duckdb, numpy, pyarrow' 2> /dev/null; then
    echo "  SKIPPED (no data/build/tdrive-timed.pts, or no data/tools/venv with duckdb, numpy and pyarrow): the same answers in every program"
else
    make --no-print-directory -s build/gpstiles lib duckdb PYTHON="$python" > "$work/log" 2>&1 || fail "make lib duckdb: $(tail -3 "$work/log")"
    cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"
    GPSTILES_BIN=$ROOT/build/gpstiles GPSTILES_LIB=$(ls "$ROOT"/build/lib/libgpstiles.1.dylib "$ROOT"/build/lib/libgpstiles.so.1 2> /dev/null) \
        GPSTILES_EXTENSION=$ROOT/build/duckdb/gpstiles.duckdb_extension "$python" -I -B tests/validate/everywhere.py "$work" "$ROOT" $wasm seconds || fail "see above"
fi

if [ $wasm = 0 ]; then
    echo "  SKIPPED (no node, or no emcc and no Docker for make wasm): the browser reader"
    echo "step-49.sh: PASSED"
    exit 0
fi
python3 -B - "$work" "$ROOT" <<'PY' || fail "see above"
import collections, concurrent.futures, csv, io, pathlib, struct, subprocess, sys

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / "tests/validate")]
import online

BIN, SITE, PART = root / "build/gpstiles", work / "site", 6 * 3600
DATA = {"flights": "data/flights.gpt2", "both": "data/both.gpt2", "parts": "data/parts/parts.gpsm"}


def run(*args):
    done = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    assert done.returncode == 0, (args, done.stderr[-500:])
    return done.stdout


# The flights of a day, with steps of half an hour: one file, one that has them by time as well, and one for each quarter of the day
rows = list(csv.reader(io.StringIO(run(root / "build/demo-gen", "--count", 300_000, "--seed", 49))))[1:]
first = min(int(r[2]) for r in rows) // PART * PART
quarters = collections.defaultdict(list)
for r in rows:
    quarters[(int(r[2]) - first) // PART].append(r)
folder = work / "flights"
folder.mkdir()
for name, some in (("flights", rows), *((f"part{k}", part) for k, part in sorted(quarters.items()))):
    (folder / f"{name}.csv").write_text("".join(",".join(r) + "\n" for r in some))
    run(BIN, "import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "-o", folder / f"{name}.pts", folder / f"{name}.csv")
    run(BIN, "build", "--grid", f"{first}:1800", "--seconds", "-o", folder / f"{name}.gpt2", folder / f"{name}.pts")
run(BIN, "build", "--grid", f"{first}:1800", "--seconds", "--by-time", "-o", folder / "both.gpt2", folder / "flights.pts")
run(BIN, "manifest", "add", folder / "parts.gpsm", *(folder / f"part{k}.gpt2" for k in sorted(quarters)))
run(sys.executable, "-I", "-B", root / "tools/site.py", SITE, *(folder / f for f in ("flights.gpt2", "both.gpt2", "parts.gpsm")), "--gpstiles", BIN)
parts = {}  # where the seconds are in each file on the web server
for f in (SITE / "data").rglob("*.gpt2"):
    name, _, at, size = struct.unpack_from("<4sIQQ", f.read_bytes(), 408 + 24 * (f.name == "both.gpt2"))
    assert name == b"SECS", (f, name)
    parts["/" + str(f.relative_to(SITE))] = (at, at + size)


def ask(job):
    name, seed, tight = job
    here, web, c = online.Native(BIN, SITE / DATA[name]), online.Web(SITE), collections.Counter()
    q, reader = online.Questions(here, name, seed), online.Reader(**({"KEEP": 1, "MOST": 6, "STORE": 3} if tight else {}))
    web.tell(faults=0.1, seed=seed)
    for i in range(0, 200, 10):
        if i % 40 == 0:
            if i > 0:
                reader.close_dataset(name)
            said = reader.open(web.url(DATA[name]))
            assert not said["errors"], said
        paths = [q.one() for _ in range(10)]
        for path, got in zip(paths, reader.view(paths) if tight else [reader.get(p) for p in paths]):
            want = here.get(path)
            if got["status"] in (500, 502, 503, 504) and want[0] == 200:  # one part was refused three or five times in a row: the page says so, and it can be asked again
                c["refused at first"] += 1
                got = reader.get(path)
            assert online.same(want, got), (name, path, want[0], want[2][:200], got["status"], got["body"][:200])
            c["same"] += 1
    told = web.tell()
    c["wrong answers of the server"] = sum(v for k, v in told["faults"].items() if k != "store")
    c["fetched seconds"] = sum(p in parts and a < parts[p][1] and b >= parts[p][0] for p, a, b, _ in told["asked"] if b is not None and b - a < 1 << 20)
    for p in (reader, here, web):
        p.close()
    return c


with concurrent.futures.ThreadPoolExecutor(9) as pool:
    total = sum(pool.map(ask, ((name, 490 + 7 * k, k % 2 == 1) for k in range(3) for name in DATA)), collections.Counter())
assert total["same"] == 1800 and total["fetched seconds"] > 100 and total["wrong answers of the server"] > 100 and total["refused at first"] <= 36, total
print(f"  ok  the browser reader: {total['same']:,} answers for windows at any second are the server's, from one file, one that is also by time, and {len(quarters)} parts of a day; "
      f"{total['fetched seconds']} times it fetched a piece of the seconds, {total['wrong answers of the server']} answers of the web server were wrong, "
      f"{total['refused at first']} questions had to be asked twice")
PY
echo "step-49.sh: PASSED"

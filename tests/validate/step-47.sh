#!/bin/bash
# step-47.sh: validates Step 47 (the points once more in the order of time) on the Beijing taxis, and with STEP47_LARGE=1 on New York's
# 668 million and on 1.2 billion ships, too (about 15 minutes and 18 GB of disk for a while):
#   - `build --by-time` adds the points by time and changes nothing else; `merge --by-time` adds the same bytes to a file that is there
#   - 600 boxes and 18 tiles that the program's choice wasn't tuned with, answered from the raw points: by place, by time and as the
#     program chooses, every answer is right; 400 more tiles, the same pixels both ways; what the choice loses against the faster way;
#     an hour of a city is asked by time, except where so few points are that by place is faster
#   - the same boxes through HTTP, from a file with these points and one without
#   - `gpstiles verify` needs at most 8 MiB for these 10 million points, and 10 MiB with the points by time
#   - every unit test with buffers of 256 bytes, so that each block crosses a buffer's edge, under AddressSanitizer
#   - the race against ClickHouse (bench/step47.py): its own test; that every published result came to its end with the right answers and within the
#     limits; that the tables in bench/README.md, the table, the picture and the numbers in README.md are those of the results
# All but the last two need data/build/ (SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step47.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s build/gpstiles || fail "make failed"
python3 bench/step47.py selftest > "$work/selftest" 2>&1 || fail "bench/step47.py selftest: $(tail -3 "$work/selftest")"
ok "the race's own test: $(tail -1 "$work/selftest")"
python3 tools/gen_race_chart.py --check || fail "README.md or its picture don't fit the race's results"
python3 -B - "$ROOT" <<'PY' || fail "the race's published results: see above"
import json, pathlib, subprocess, sys

root = pathlib.Path(sys.argv[1])
results = root / "bench/results/step47"
points = {"nyc": 668475278, "ais": 1216355854}
runs = 0
for name, count in points.items():
    asked = json.loads((results / f"queries_{name}.json").read_text())
    final = json.loads((results / f"race_{name}.json").read_text())["runs"]
    for r in final:
        what = (name, r["variant"])
        assert r["status"] == "ok" and r["questions"] == "step47" and r["manifest_sha256"] == asked["manifest_sha256"], what
        assert (r["cap_bytes"], r["swap_bytes"], r["cpus"], r["oom_kill_count"]) == (4 << 30, 0, 4, 0), what
        assert r["parity"]["ok"] and r["parity"]["count_mismatches"] == 0, what
        by_class = r["held_out"]["by_class"]
        assert list(by_class) == asked["classes"] and len(by_class) == 6, what
        for c in by_class.values():
            assert (c["warm_ok"], c["warm_censored"], c["cold_ok"], c["cold_censored"]) == (100, 0, 20, 0), what
        if r["engine"].startswith("clickhouse"):
            assert (r["rows"], r["active_parts"], r["optimize_final_ok"], r["every"]) == (count, 1, True, 0), what
            assert all(sum(p["reads"].values()) == 100 and all(" by " in key for key in p["reads"]) for p in r["plans"].values()), what
        else:
            assert (r["parity"]["tiles_verified"], r["parity"]["pixel_mismatches"], r["cache_mib"]) == (18, 0, 64), what
    own = [r["variant"] for r in final if not r["engine"].startswith("clickhouse")]
    assert len(own) >= 4 and len(final) - len(own) >= 2, (name, own)
    assert any("+place" in r["variant"] for r in final), name
    runs += len(final)
    # the tables that raced are the best of those that were tried, for each kind of question
    tried = [r for r in json.loads((results / f"explored_{name}.json").read_text())["runs"] if r["status"] == "ok" and "note" not in r and not r.get("replaced")]
    raced = {r["variant"] for r in final}
    for c in asked["classes"]:
        best = min(tried, key=lambda r: r["by_class"][c]["warm_ms"]["p50"])
        close = [r["variant"] for r in tried if r["by_class"][c]["warm_ms"]["p50"] <= 1.1 * best["by_class"][c]["warm_ms"]["p50"]]
        assert raced & set(close), (name, c, "the best table didn't race", close)
text = (root / "bench/README.md").read_text()
for files in (("race_nyc", "race_ais"), ("explored_nyc", "explored_ais")):
    told = subprocess.run([sys.executable, "-B", root / "bench/step47.py", "table", *(results / f"{f}.json" for f in files)], capture_output=True, text=True, check=True).stdout
    for part in told.strip().split("\n\n"):
        assert part in text, f"bench/README.md doesn't have this table:\n{part}"
print(f"  ok  the race: {runs} runs, each with 600 warm and 120 cold answers, all right; README.md and bench/README.md say what the results say")
PY

small="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
for name in GPT2_SINGLE_PASS_MAX_BYTES WM_SINGLE_PASS_MAX_META GPT2_STAGE_SIZE WM_OPEN_STAGE_SIZE; do small="$small -D$name=256"; done
small="$small -DWM_TELL_MOST=2" # what is read ahead of the time index is said two pieces at a time
make --no-print-directory -s -j4 B="$work/small" MODE_FLAGS="$small" "$work/small/tests/unit" > "$work/make" 2>&1 || fail "the build with small buffers: $(tail -3 "$work/make")"
ASAN_OPTIONS=detect_stack_use_after_return=0 "$work/small/tests/unit" > "$work/unit" 2>&1 ||
    fail "the unit tests with small buffers: $(grep -m 5 -E '^FAIL|ERROR|SUMMARY' "$work/unit")"
ok "with buffers of 256 bytes, under AddressSanitizer: $(tail -1 "$work/unit")"

if [ ! -f data/build/tdrive-timed.pts ]; then
    echo "  SKIPPED (no data/build/tdrive-timed.pts)"
    echo "step-47.sh: PASSED"
    exit 0
fi
# shellcheck disable=SC2046
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc -o "$work/two_orders" tests/bench/two_orders.c $(ls build/obj/src/*.o | grep -v '/main\.o$') build/obj/www.o -lz -lm -lpthread ||
    fail "can't build tests/bench/two_orders.c"

python3 -B - "$work" "$ROOT" "${STEP47_LARGE:-0}" <<'PY' || fail "see above"
import concurrent.futures, http.client, json, os, pathlib, re, statistics, struct, subprocess, sys, time

work, root, large = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3] == "1"
program, data = root / "build/gpstiles", root / "data/build"


def ok(text):
    print(f"  ok  {text}", flush=True)


def run(*args):
    done = subprocess.run([program, *map(str, args)], capture_output=True, text=True)
    assert done.returncode == 0, (args, done.stderr[-500:])
    return done.stdout


def most_memory(*args):
    """The most memory that the program had, in MiB."""
    linux = sys.platform != "darwin"
    done = subprocess.run(["/usr/bin/time", "-v" if linux else "-l", program, *map(str, args)], capture_output=True, text=True)
    assert done.returncode == 0, done.stderr[-500:]
    n = int(re.search(r"Maximum resident set size \(kbytes\): (\d+)" if linux else r"(\d+)\s+maximum resident set size", done.stderr).group(1))
    return n / 1024 if linux else n / 2**20


def section(file):
    """Where the points by time lie in the file, and the time index: (offset, size, offset)"""
    with open(file, "rb") as f:
        head = f.read(512)
    flags, (off, size), (index,) = struct.unpack_from("<I", head, 20)[0], struct.unpack_from("<QQ", head, 416), struct.unpack_from("<Q", head, 344)
    return (off, size, index) if flags & 8 else (index, 0, index)


def same(one, at_one, other, at_other, size):
    with open(one, "rb") as a, open(other, "rb") as b:
        a.seek(at_one), b.seek(at_other)
        while size > 0:
            n = min(size, 1 << 24)
            if a.read(n) != b.read(n):
                return False
            size -= n
    return True


def questions(name):
    asked = json.loads((root / f"bench/results/step47/queries_{name}.json").read_text())
    lines = [f"{q['class']} box {q['x0']} {q['y0']} {q['x1']} {q['y1']} {q['gpstiles_t0']} {q['gpstiles_t1']} {q['expected_count']}"
             for q in asked["queries"] if q["class"] in asked["classes"]]
    lines += [f"{q['class'][:5]}{q['class'][-3:]} tile {q['z']} {q['x']} {q['y']} {q['gpstiles_t0']} {q['gpstiles_t1']} {q['expected_count']}" for q in asked["tile_queries"]]
    for i, q in enumerate([q for q in asked["queries"] if q["class"] in asked["classes"]][::6]):  # the tile around a box, larger and smaller ones
        z = (4, 8, 11, 13, 15)[i % 5]
        lines += [f"{name} tile {z} {(q['x0'] + q['x1']) // 2 >> 32 - z} {(q['y0'] + q['y1']) // 2 >> 32 - z} {q['gpstiles_t0']} {q['gpstiles_t0'] + seconds - 1} -"
                  for name, seconds in (("tile_hour", 3600), ("tile_day", 86400), ("tile_week", 604800), ("tile_month", 2592000))]
    assert len(lines) == 1018, len(lines)
    return asked, "\n".join(lines) + "\n"


def both_ways(name, file):
    asked, lines = questions(name)
    done = subprocess.run([work / "two_orders", file], input=lines, capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    ways = {}
    for line in done.stdout.splitlines():
        kind, by_time, *ms = line.split()
        ways.setdefault(kind, []).append((int(by_time), *map(float, ms)))
    assert sum(map(len, ways.values())) == 1018, done.stdout[-300:]
    print(f"      {name}: ms for a question (median): by place, by time, as chosen; how many were asked by time; reads, and waits for a disk")
    for kind, rows in ways.items():
        middle = [statistics.median(r[k] for r in rows) for k in (1, 2, 3)]
        best, chosen = sum(min(r[1:3]) for r in rows), sum(r[3] for r in rows)
        print(f"        {kind:10} {middle[0]:8.3f} {middle[1]:8.3f} {middle[2]:8.3f}   {sum(r[0] for r in rows):3} of {len(rows)}   the choice takes {100 * (chosen / best - 1):+.0f} %"
              f"   by place {statistics.median(r[4] for r in rows):.0f} and {statistics.median(r[5] for r in rows):.0f},"
              f" by time {statistics.median(r[6] for r in rows):.0f} and {statistics.median(r[7] for r in rows):.0f}")
        assert chosen <= 1.25 * best + 0.01 * len(rows), (name, kind, chosen, best)
        if not kind.startswith("tile"):  # the first read, the points, and by place each level of the time index; now and then one more
            assert max(r[5] for r in rows) <= 40 and max(r[7] for r in rows) <= 4, (kind, max(r[5] for r in rows), max(r[7] for r in rows))
    least = 80 if name == "tdrive" else 100  # T-Drive is small: some of its hours have so few points that by place is faster
    for kind in ("city_1h", "wide_1h"):
        place, chosen = (statistics.median(r[k] for r in ways[kind]) for k in (1, 3))
        by_time = sum(r[0] for r in ways[kind])
        assert by_time >= least and chosen * 1.5 < place, (name, kind, by_time, place, chosen)
    ok(f"{name}: 600 boxes and 18 tiles, each by place, by time and as the program chooses: as many points as in the raw data. "
       "400 more tiles: the same pixels each way")
    return asked


def through_http(name, once, twice, asked):
    server = subprocess.Popen([program, "serve", "--port", "0", "--cache-mib", "0", once, twice], stdout=subprocess.PIPE, text=True)
    try:
        port = int(server.stdout.readline().rsplit(":", 1)[1].split("/")[0])
        line = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        took = {}
        for q in asked["queries"]:
            for file in (once, twice):
                begin = time.perf_counter()
                line.request("GET", f"/api/datasets/{file.stem}/count?bbox={q['west']},{q['south']},{q['east']},{q['north']}&t0={q['gpstiles_t0']}&t1={q['gpstiles_t1']}")
                answer = line.getresponse()
                body = json.loads(answer.read())
                took.setdefault((q["class"], file), []).append((time.perf_counter() - begin) * 1e3)
                assert answer.status == 200 and body["count"] == q["expected_count"], (q, file, body)
                if answer.will_close:
                    line.close()
        hour = [statistics.median(took["city_1h", file]) for file in (once, twice)]
        ok(f"{name} through HTTP: the {len(asked['queries'])} boxes, the same answers · an hour of a city: {hour[0]:.2f} ms, with the points by time {hour[1]:.2f} ms")
    finally:
        server.terminate()
        server.wait()


once, twice, added = (work / f"{n}.gpt2" for n in ("once", "twice", "added"))
with concurrent.futures.ThreadPoolExecutor(2) as pool:
    list(pool.map(lambda job: run("build", "--time-step", 10, *job), ((("-o", once, data / "tdrive-timed.pts"), ("--by-time", "-o", twice, data / "tdrive-timed.pts")))))
run("merge", "--by-time", "-o", added, once)
assert twice.stat().st_size == added.stat().st_size and same(twice, 0, added, 0, twice.stat().st_size), "merge --by-time writes another file"
off, size, index = section(twice)
index_once = section(once)[2]
assert same(once, 512, twice, 512, index_once - 512) and same(once, index_once, twice, index, once.stat().st_size - index_once), "other bytes before or behind the section"
ok(f"build --by-time: the same file and {size:,} bytes in it, {8 * size / 10064891:.1f} bits a point; {once.stat().st_size:,} bytes become {twice.stat().st_size:,}. "
   "merge --by-time makes the same of a file that is there")
told = [run("verify", f) for f in (once, twice)]
assert "by_time_superblocks" not in told[0] and "by_time_superblocks" in told[1], told
memory = [most_memory("verify", f) for f in (once, twice)]
assert memory[0] <= 8.0 and memory[1] <= 10.0, memory
ok(f"verify: {memory[0]:.1f} MiB of memory, with the points by time {memory[1]:.1f}")
through_http("tdrive", once, twice, both_ways("tdrive", twice))
if large:
    for name, make in (("nyc", ("build", "--time-step", 1800, "--by-time", "-o", work / "nyc.gpt2", data / "nyc-taxi-timed.pts")),
                       ("ais", ("merge", "--by-time", "-o", work / "ais.gpt2", data / "ais-2023-timed.gpt2"))):
        if not pathlib.Path(make[-1]).exists():
            print(f"  SKIPPED ({make[-1]} isn't there)")
            continue
        begin = time.time()
        run(*make)
        ok(f"{name}: {make[0]} --by-time in {time.time() - begin:.0f} s, {(work / f'{name}.gpt2').stat().st_size:,} bytes")
        both_ways(name, work / f"{name}.gpt2")
        (work / f"{name}.gpt2").unlink()
PY
echo "step-47.sh: PASSED"

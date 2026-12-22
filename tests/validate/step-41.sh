#!/bin/bash
# step-41.sh: validates Step 41 (.gpsm repair: smaller segments, commits that don't reread history, an optional rollup):
#   - every golden file, read by the independent Python reader (tools/format_ref.py)
#   - T-Drive's 10 million points as one file, as 7 daily segments, and as those with a rollup give the same answers to 600
#     random questions over HTTP: tiles, counts, histograms, polygons, hotspots, exports, for all kinds of time windows
#   - each day's time index has at most 15 bits, not the 16 of the whole week; gpstiles verify checks 10 million points in
#     seconds (it took 85 s when it looked up the time of each repeated position on its own)
#   - STEP41_LARGE=1 (about 15 minutes, 40 GB of disk in build/validate/step-41, kept for the next run):
#     NYC's 668 million taxi rides as 28 monthly segments take no more disk than one file, and with a rollup a map of all time
#     is as fast; adding a day to five months of ships (1.2 billion points) reads less than 1% of them; and in a month of daily
#     files that moves on day by day for four months, few commits have to read everything
# Needs data/build/ (SKIPPED without). The splitter tests/bench/split_pts.c shares no code with gpstiles.
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step41.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

make --no-print-directory -s build/gpstiles build/tests/gpstiles-fi || fail "build failed"
python3 -I -B tools/format_ref.py test tests/golden/format > "$work/ref.txt" 2>&1 & # at the same time as the rest
ref=$!
golden() { wait "$ref" || fail "the Python reader disagrees: $(tail -5 "$work/ref.txt")"; ok "$(tail -1 "$work/ref.txt")"; }

[ -f data/build/tdrive-timed.pts ] || { golden; echo "  SKIPPED (no data/build/tdrive-timed.pts)"; exit 0; }
cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"

STEP41_LARGE="${STEP41_LARGE:-0}" python3 -I -B - "$work" <<'PY' || fail "see above"
import calendar, concurrent.futures, http.client, json, math, os, pathlib, random, re, shutil, statistics, subprocess, sys, threading, time

work, data = pathlib.Path(sys.argv[1]), pathlib.Path("data/build")
BIN, FI = "build/gpstiles", "build/tests/gpstiles-fi"


def run(*args, env=None):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stderr.strip()}")
    return r.stdout + (r.stderr if env else "")


def info(path):
    return dict(line.split("=", 1) for line in run(BIN, "info", path).splitlines() if "=" in line)


def segments(folder, pts, edges, anchor, step, jobs=4):
    """One segment per piece of time between the edges that has points. Kept while the program and the points stay the same."""
    folder.mkdir(parents=True, exist_ok=True)
    stamp, done = f"{os.stat(BIN).st_mtime_ns} {os.stat(pts).st_mtime_ns} {edges} {anchor} {step}", folder / "done"
    names = [folder / f"part{i:02d}.gpt2" for i in range(len(edges) - 1)]
    if not done.exists() or done.read_text() != stamp:
        counts = [int(n) for n in run(work / "split", pts, folder / "part", *edges).split()]
        for name, count in zip(names, counts, strict=True):
            name.unlink(missing_ok=True)
            if count == 0:
                name.with_suffix(".pts").unlink()
        full = [(name, count) for name, count in zip(names, counts) if count > 0]
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            list(pool.map(lambda f: run(BIN, "build", "--grid", f"{anchor}:{step}", "-o", f[0], f[0].with_suffix(".pts")), full))
        for name, count in full:
            assert int(info(name)["points"]) == count, name
            name.with_suffix(".pts").unlink()
        done.write_text(stamp)
    return [name for name in names if name.exists()]


def manifest(path, names, rollup=False):
    shutil.rmtree(path.parent, ignore_errors=True)
    path.parent.mkdir(parents=True)
    run(BIN, "manifest", "add", path, *names)
    if rollup:
        run(BIN, "merge", "--rollup", path)
    return path


class Server:
    def __init__(self, files):
        self.process = subprocess.Popen([BIN, "serve", "--port", "0", "--cache-mib", "256", *map(str, files)],
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        port = next((m[1] for line in self.process.stdout if (m := re.search(r"127\.0\.0\.1:(\d+)", line))), None)
        assert port, "the server didn't start"
        self.port, self.mine = int(port), threading.local()

    def get(self, path, dataset):
        if not hasattr(self.mine, "connection"):  # one per thread
            self.mine.connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=300)
        start = time.perf_counter()
        self.mine.connection.request("GET", path.replace("{}", dataset))
        r = self.mine.connection.getresponse()
        body = r.read().replace(f'"{dataset}"'.encode(), b'"X"')
        return (time.perf_counter() - start) * 1000, (r.status, r.getheader("x-points"), body)


def tile_of(lon, lat, z):
    y = (1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2
    return int((lon + 180) / 360 * 2**z), int(y * 2**z)


def questions(rng, n, box, t0, t1, edges, step):
    """Random questions about places in the box: some about all time, some about windows that begin or end with a segment."""
    for i in range(n):
        lon, lat = rng.uniform(box[0], box[2]), rng.uniform(box[1], box[3])
        size = 10 ** rng.uniform(-3, 0)
        west, south, east, north = lon - size, lat - size, lon + size, lat + size
        a, b = sorted(rng.choice([rng.randrange(t0, t1), rng.choice(edges), rng.choice(edges) - step, t0, t1]) for _ in "ab")
        when = rng.choice(["", f"t0={a}&t1={b}", f"t0={t0}&t1={t1}", f"t0={t0 - 999}&t1={b}", f"t0={a}&t1={t1 + 999}"])
        area = rng.choice([f"bbox={west:.6f},{south:.6f},{east:.6f},{north:.6f}",
                           f"poly={west:.6f},{lat:.6f},{lon:.6f},{south:.6f},{east:.6f},{north:.6f},{lon:.6f},{north:.6f}"])
        kind, z = i % 6, rng.randrange(0, 19)
        x, y = tile_of(lon, lat, z)
        if kind < 2:
            yield f"/tiles/{{}}/{z}/{x}/{y}.{('png', 'counts')[kind]}?{when}".rstrip("?")
        elif kind == 2:
            yield f"/api/datasets/{{}}/count?{area}&{when}".rstrip("&")
        elif kind == 3:
            yield f"/api/datasets/{{}}/histogram?{area}&bins={rng.choice([64, 128, 256])}"
        elif kind == 4:
            yield f"/api/datasets/{{}}/hotspots?bbox={west:.6f},{south:.6f},{east:.6f},{north:.6f}&k=3&{when}".rstrip("&")
        else:
            yield f"/api/datasets/{{}}/export.csv?{area}&limit=300&include_time=1&{when}".rstrip("&")


def same_answers(server, ids, asked):
    """Asks each dataset the same. A server may say that a question is too much work (422), but not that often. Counts the
    questions whose answer isn't empty, so that the test can't pass on nothing."""
    full = refused = 0
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        everything = list(pool.map(lambda q: {i: server.get(q, i)[1] for i in ids}, asked))
    for q, answers in zip(asked, everything, strict=True):
        given = {i: a for i, a in answers.items() if a[0] != 422}
        refused += len(given) < len(ids)
        for i, a in given.items():
            first = next(iter(given.values()))
            assert a[0] == 200 and a == first, f"{i} differs: {q}\n{first[:2]} {first[2][:300]}\n{a[:2]} {a[2][:300]}"
            full += i == ids[0] and b'"count":0' not in a[2] and a[1] != "0" and len(a[2]) > 40
    assert full > len(asked) / 2 and refused < len(asked) / 20, f"{len(asked)} questions: {full} not empty, {refused} refused"
    return f"{len(asked)} questions, the same answers ({full} not empty, {refused} refused)"


def whole_time(server, ids, box, zooms):
    """Median time of tiles and counts of all time, in ms: per dataset, over places in the box."""
    rng, times = random.Random(41), {i: [] for i in ids}
    for z in zooms:
        for _ in range(12):
            x, y = tile_of(rng.uniform(box[0], box[2]), rng.uniform(box[1], box[3]), z)
            for i in ids:
                q = f"/tiles/{{}}/{z}/{x}/{y}.counts"
                server.get(q, i)
                times[i].append(statistics.median(server.get(q, i)[0] for _ in range(5)))
    return [statistics.geometric_mean(times[i]) for i in ids]


def commit_reads(path, add, names):
    """Bytes `manifest add` read of the segments that were already there (counted at the system calls)."""
    env = dict(os.environ, GPSTILES_FAULT="count")
    count = lambda *a: int(re.search(r"pread_bytes=(\d+)", run(FI, "manifest", "add", *a, env=env))[1])
    alone = path.parent.parent / "alone" / "x.gpsm"
    shutil.rmtree(alone.parent, ignore_errors=True)
    alone.parent.mkdir()
    base = count(alone, add)
    manifest(path, names)
    start = time.perf_counter()
    return count(path, add) - base, sum(os.path.getsize(n) for n in names), time.perf_counter() - start


# T-Drive: UTC days of February 2008
DAY, FIRST = 86400, calendar.timegm((2008, 2, 2, 0, 0, 0))
days = [FIRST + i * DAY for i in range(8)]
one = work / "one.gpt2"
with concurrent.futures.ThreadPoolExecutor(3) as pool:
    whole = pool.submit(run, BIN, "build", "--grid", f"{FIRST}:10", "-o", one, data / "tdrive-timed.pts")
    parts = segments(work / "days", data / "tdrive-timed.pts", days, FIRST, 10)
    segs = pool.submit(manifest, work / "a" / "segs.gpsm", parts)
    roll = pool.submit(manifest, work / "b" / "roll.gpsm", parts, rollup=True)
    segs, roll, _ = segs.result(), roll.result(), whole.result()
bits = [int(info(p)["time_bits"]) for p in parts]
assert max(bits) <= 15 and int(info(one)["time_bits"]) == 16, bits


def verify(path):
    start = time.perf_counter()
    return run(BIN, "verify", path), time.perf_counter() - start


with concurrent.futures.ThreadPoolExecutor(2) as pool:
    (_, took), (told, _) = pool.map(verify, [one, roll])
assert took < 20, f"verify took {took:.0f} s"
assert "rollup_segments=7" in told, told
server = Server([one, segs, roll])
try:
    box, t = (116.2, 39.8, 116.6, 40.05), info(one)
    asked = list(questions(random.Random(4141), 600, box, int(t["time_min"]), int(t["time_max"]), days, 10))
    full = same_answers(server, ["one", "segs", "roll"], asked)
    ms = whole_time(server, ["one", "segs", "roll"], box, range(4, 18, 2))
finally:
    server.process.terminate()
print(f"  ok  T-Drive as one file, 7 days, and 7 days with a rollup: {full}")
print(f"  ok  time bits per day {bits} (the week: 16); verify {took:.1f} s; tiles of all time {ms[0]:.2f} / {ms[1]:.2f} / {ms[2]:.2f} ms")

if os.environ["STEP41_LARGE"] != "1":
    print("  SKIPPED (NYC and AIS: STEP41_LARGE=1)")
    sys.exit(0)

keep = pathlib.Path("build/validate/step-41")


def ships():
    """AIS: 150 days of 2023 in weeks, then `manifest add` of day 151."""
    days = sorted((data / "ais-timed").glob("AIS_2023_*.pts"))
    assert len(days) == 151, len(days)
    first, folder = calendar.timegm((2023, 1, 1, 0, 0, 0)), keep / "ais"
    folder.mkdir(parents=True, exist_ok=True)
    pieces = [days[:150][i:i + 7] for i in range(0, 150, 7)] + [days[150:]]
    names = [folder / f"week{i:02d}.gpt2" for i in range(len(pieces))]
    stamp, done = f"{os.stat(BIN).st_mtime_ns} {[len(p) for p in pieces]}", folder / "done"
    if not done.exists() or done.read_text() != stamp:
        with concurrent.futures.ThreadPoolExecutor(3) as pool:
            list(pool.map(lambda w: run(BIN, "build", "--grid", f"{first}:300", "-o", w[0], *w[1]), zip(names, pieces)))
        done.write_text(stamp)
    read, history, took = commit_reads(keep / "ais-a" / "ships.gpsm", names[-1], names[:-1])
    total = int(info(keep / "ais-a" / "ships.gpsm")["points"])
    assert total == 1216355854, total
    assert read < history / 100, f"adding a day read {read:,} B of {history:,} B"
    return (f"adding a day to {len(names) - 1} weeks of ships ({total:,} points) read {read / 1e6:.1f} MB of {history / 1e9:.2f} GB "
            f"({100 * read / history:.2f}%), {took:.1f} s in all")


def rolling_month():
    """AIS: the last 30 days, day by day: each day one is added and one dropped. How many commits had to read all points?"""
    days = sorted((data / "ais-timed").glob("AIS_2023_*.pts"))
    first, folder = calendar.timegm((2023, 1, 1, 0, 0, 0)), keep / "ais-days"
    folder.mkdir(parents=True, exist_ok=True)
    names = [folder / f"day{i:03d}.gpt2" for i in range(len(days))]
    stamp, done = f"{os.stat(BIN).st_mtime_ns} {len(days)}", folder / "done"
    if not done.exists() or done.read_text() != stamp:
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(lambda d: run(BIN, "build", "--grid", f"{first}:300", "-o", d[0], d[1]), zip(names, days)))
        done.write_text(stamp)
    window = manifest(keep / "ais-b" / "month.gpsm", names[:30])
    env, took, full = dict(os.environ, GPSTILES_FAULT="count"), {"add": [], "drop": []}, []
    for k in range(30, len(days)):
        size = sum(os.path.getsize(n) for n in names[k - 29:k + 1])
        for step, args in (("add", [names[k]]), ("drop", ["--before", first + (k - 29) * DAY])):
            start = time.perf_counter()
            read = int(re.search(r"pread_bytes=(\d+)", run(FI, "manifest", step, window, *args, env=env))[1])
            (full if read > size / 2 else took[step]).append(time.perf_counter() - start)
    run(BIN, "verify", window)
    commits = 2 * (len(days) - 30)
    assert int(info(window)["segments"]) == 30 and len(full) < commits / 10, f"{len(full)} of {commits} commits read everything"
    return (f"a month of daily files that moves on for {len(days) - 30} days ({int(info(window)['points']):,} points at the end): {len(full)} of "
            f"{commits} commits read everything ({statistics.median(full):.1f} s, at most {max(full):.1f} s); else adding a day takes "
            f"{statistics.median(took['add']):.2f} s and dropping one {statistics.median(took['drop']):.2f} s")


# NYC: the months from January 2009 to May 2011, in steps of 30 minutes. (2,090 rides of 2011 have wrong dates; no ride in
# March 2011.) The ships are done at the same time, but nothing else runs while tiles are timed.
months = [calendar.timegm((2009 + i // 12, 1 + i % 12, 1, 0, 0, 0)) for i in range(30)]
one = data / "nyc-taxi-timed.gpt2"
with concurrent.futures.ThreadPoolExecutor(3) as pool:
    ais = pool.submit(ships)
    parts = segments(keep / "nyc", data / "nyc-taxi-timed.pts", months, months[0], 1800, jobs=3)
    assert len(parts) == 28, len(parts)
    segs = pool.submit(manifest, keep / "nyc-a" / "segs.gpsm", parts)
    roll = pool.submit(manifest, keep / "nyc-b" / "roll.gpsm", parts, rollup=True)
    segs, roll, ais = segs.result(), roll.result(), ais.result()
size, whole = int(info(segs)["bytes"]), os.path.getsize(one)
bits = sorted({int(info(p)["time_bits"]) for p in parts})
assert size <= whole and max(bits) <= 12, f"{size} B in months, {whole} B in one file, bits {bits}"
server = Server([one, segs, roll])
try:
    box, t = (-74.03, 40.68, -73.85, 40.85), info(one)
    asked = list(questions(random.Random(4142), 300, box, int(t["time_min"]), int(t["time_max"]), months, 1800))
    full = same_answers(server, [one.stem, "segs", "roll"], asked)
    ms = whole_time(server, [one.stem, "segs", "roll"], box, range(6, 18, 2))
finally:
    server.process.terminate()
print(f"  ok  NYC as one file, {len(parts)} months, and with a rollup: {full}")
print(f"  ok  {size:,} B in months ({bits} time bits), {whole:,} B in one file, rollup {int(info(roll)['rollup_bytes']):,} B more; "
      f"tiles of all time {ms[0]:.2f} / {ms[1]:.2f} / {ms[2]:.2f} ms")
assert ms[2] <= 1.10 * ms[0] + 0.1, f"tiles of all time: {ms} ms"
print(f"  ok  {ais}")
print(f"  ok  {rolling_month()}")
PY
golden
echo "step 41: PASSED"

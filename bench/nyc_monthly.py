# bench/nyc_monthly.py: zero-code NYC Taxi 668M monthly vs monolith ABBA proof (Step 35, binding
# GO/NO-GO gate for Step 38 epoch segments). Run "smoke" locally, "oracle" in data/tools/venv,
# then "proof" inside bench/Dockerfile.gpstiles with --cpus 4 --memory 4g --memory-swap 4g.
import bisect
import calendar
import collections
import contextlib
import hashlib
import http.client
import json
import math
import os
from pathlib import Path
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

EPOCH, LAST, STEP, N = 1230768000, 1304984438, 1800, 668475278
STARTS = [calendar.timegm((2009 + i // 12, 1 + i % 12, 1, 0, 0, 0)) for i in range(30)]
G = "build/gpstiles"
RECORD = struct.Struct("<Qq")


def require(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def prepare():
    sys.path.insert(0, str(Path("bench").resolve()))
    import queries
    m = json.loads(Path("bench/results/step30/queries_nyc.json").read_bytes())
    queries.validate_manifest(m)
    require((m["time_min"], m["time_max"], m["time_step"], m["raw_valid_count"]) ==
            (EPOCH, LAST, STEP, N), "wrong dataset")
    tests, controls, extra = [], [], []
    for q in m["queries"]:
        box = ",".join(f"{q[k]:.6f}" for k in ("west", "south", "east", "north"))
        a, b = q["gpstiles_t0"], q["gpstiles_t1"]
        if q["window"] == "full":
            a = b = None
        item = [q["class"], box, a, b, q["expected_count"]]
        (controls if q["class"].startswith("ctrl_") else tests).append(item)
        if q["class"] == "wide_1h":
            bounds = [int(q[k]) for k in ("x0", "x1", "y0", "y1")]
            extra.append((["wide_full", box, None, None], bounds))
            extra.append((["wide_30d", box, a, a + 30 * 86400 - 1], bounds))
            i = int(q["id"].split("__")[1])
            if i < 23:
                edge = STARTS[i + 1]
                extra.append((["boundary_1h", box, edge - STEP, edge + STEP - 1], bounds))
    require((len(tests), len(controls), len(extra)) == (600, 20, 223), "incomplete manifest")
    return m, tests, controls, extra


def extra_counts(db, cte, extra):
    for start in range(0, len(extra), 50):
        batch = extra[start:start + 50]
        terms, args = [], []
        for (_, _, a, b), bounds in batch:
            cond = "wx BETWEEN ? AND ? AND wy BETWEEN ? AND ?"
            args.extend(bounds)
            if a is not None:
                cond += " AND ts BETWEEN ? AND ?"
                args.extend((a, b))
            terms.append("count(*) FILTER (WHERE " + cond + ")")
        sql = cte + " SELECT " + ",".join(terms) + " FROM valid_pts"
        counts = db.execute(sql, args).fetchone()
        for (item, _), count in zip(batch, counts, strict=True):
            yield item + [count]


def oracle():
    import duckdb
    m, tests, controls, extra = prepare()
    import queries
    raw = Path("data/raw/nyc-taxi")
    files = [[str(raw / f"yellow_tripdata_{y}-{k:02d}.parquet") for k in range(1, 13)]
             for y in (2009, 2010)]
    cte = queries.build_nyc_duckdb_points_cte(*files)
    with duckdb.connect() as db:
        db.execute("SET TimeZone='UTC'; SET threads=4; SET preserve_insertion_order=false; SET memory_limit='4GB'; SET enable_progress_bar=false")
        stats = db.execute(cte + "SELECT count(*),min(ts),max(ts) FROM valid_pts").fetchone()
        require(stats == (N, EPOCH, LAST), stats)
        tests.extend(extra_counts(db, cte, extra))
    print(json.dumps(dict(tests=tests, controls=controls, source=m["oracle_sha256"])))


def header(n):
    h = struct.pack("<8sIIQ", b"GPSTPTT\0", 1, 16, n)
    return h + struct.pack("<I8x", zlib.crc32(h))


def split(src, work, n, last):
    # First quantize on the original grid. Even a sparse month's first row
    # now sets an epoch congruent to the monolith's epoch modulo STEP.
    outputs, counts = {}, collections.Counter()
    low, high = last, EPOCH
    with src.open("rb") as f, contextlib.ExitStack() as stack:
        require(os.fstat(f.fileno()).st_size == 36 + 16 * n and f.read(36) == header(n), "bad timed input")
        while chunk := f.read(8 << 20):
            for key, t in RECORD.iter_unpack(chunk):
                if t < EPOCH or t > last:
                    raise ValueError("timestamp out of range")
                low, high = min(low, t), max(high, t)
                q = t - (t - EPOCH) % STEP
                i = bisect.bisect_right(STARTS, q) - 1
                if i not in outputs:
                    path = work / f"m{i:02d}.pts"
                    outputs[i] = stack.enter_context(path.open("xb", buffering=1 << 20))
                    outputs[i].write(header(0))
                outputs[i].write(RECORD.pack(key, q))
                counts[i] += 1
        require((low, high, sum(counts.values())) == (EPOCH, last, n), "split lost records")
        for i, f in outputs.items():
            f.seek(0)
            f.write(header(counts[i]))
    return counts


def build(src, dest, n):
    subprocess.run([G, "build", "--mem", "1536M", "--time-step", "1800", "-o", dest, src],
                   check=True, stdout=sys.stderr, timeout=3600)
    info = subprocess.check_output([G, "verify", dest], text=True, timeout=1800)
    require({f"points={n}", "checksums=verified", "time=yes"} <= set(info.split()), info)
    print(info.strip(), file=sys.stderr)


@contextlib.contextmanager
def server(files):
    with subprocess.Popen([G, "serve", "--port", "0", "--cache-mib", "64", *files],
                          stdout=subprocess.PIPE) as p:
        try:
            require(select.select([p.stdout], [], [], 120)[0], "server startup timeout")
            line = p.stdout.readline().decode().strip()
            match = re.fullmatch(r"gpstiles serve: http://127\.0\.0\.1:(\d+)/", line)
            require(match, line)
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", int(match[1]), timeout=60)) as c:
                yield c
        finally:
            if p.poll() is None:
                p.terminate()
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                raise


def measure(c, files, item):
    group, box, a, b, expected = item
    begin = time.perf_counter_ns()
    total = fanout = 0
    timings = []
    for path in files:
        if a is not None and path.stem != "mono":
            i = int(path.stem[1:])
            if STARTS[i] > b or STARTS[i + 1] <= a:
                continue
        target = f"/api/datasets/{path.stem}/count?bbox={box}"
        if a is not None:
            target += f"&t0={a}&t1={b}"
        c.request("GET", target)
        r = c.getresponse()
        data = r.read()
        require(r.status == 200, (target, r.status, data[:160]))
        body = json.loads(data)
        require(body["id"] == path.stem and type(body["count"]) is int, body)
        timings.append(r.getheader("Server-Timing", ""))
        total += body["count"]
        fanout += 1
    elapsed = (time.perf_counter_ns() - begin) / 1e6
    require(total == expected and elapsed < 60000, (group, box, a, b, expected, total, elapsed))
    # Decode diagnostics outside the timer. Logical latency includes all HTTP round trips.
    work_ms, reads = 0.0, 0
    for value in timings:
        timing = re.match(r'q;dur=([0-9.]+), reads;desc="([0-9]+)"', value)
        require(timing, value)
        work_ms += float(timing[1])
        reads += int(timing[2])
    return elapsed, fanout, work_ms, reads


def gate(group, ratios):
    if group in ("city_1h", "wide_1h", "local_1h"):
        return ratios[0] <= 0.50 and ratios[1] <= 0.75
    return ratios[0] <= 1.10 and ratios[1] <= 1.15


def resources():
    cg = Path("/sys/fs/cgroup")
    peak = int((cg / "memory.peak").read_text())
    events = dict(line.split() for line in (cg / "memory.events").read_text().splitlines())
    require(0 < peak <= 2**32 and int((cg / "memory.max").read_text()) == 2**32 and
            int((cg / "memory.swap.max").read_text()) == 0 and int(events["oom_kill"]) == 0, (events, peak))
    return peak


def compare(arms, tests, controls, smoke=False):
    samples = collections.defaultdict(list)
    for run, arm in enumerate("AB" if smoke else "ABBA"):
        files = arms[arm]
        if not smoke:
            ev = json.loads(subprocess.check_output(["evict_check", "evict", *sum(arms.values(), [])], timeout=120))
            require(ev["total_pages"] > 0 and ev["resident_pages"] == 0, ev)
            print(json.dumps(dict(arm=arm, run=run, eviction=ev)), flush=True)
        with server(files) as c:
            for item in controls:
                measure(c, files, item)
            order = sorted(range(len(tests)), key=lambda j: hashlib.sha256(f"nyc|{run // 2}|{j}".encode()).digest())
            for j in order:
                ms, fan, work_ms, reads = measure(c, files, tests[j])
                group = tests[j][0]
                samples[arm, group].append(ms)
                print(json.dumps(dict(arm=arm, run=run, index=j, group=group, ms=ms, fanout=fan, worker_ms=work_ms, reads=reads)))
            if smoke:
                continue
        print(json.dumps(dict(peak_bytes=resources())), flush=True)
    if smoke:
        return 0
    ok = True
    for group in sorted({row[0] for row in tests}):
        stats = []
        for arm in "AB":
            s = sorted(samples[arm, group])
            require(len(s) == (46 if group == "boundary_1h" else 200), (group, len(s)))
            stats.append([s[math.ceil(len(s) * p) - 1] for p in (0.5, 0.95)])
        ratios = [b / a for a, b in zip(*stats)]
        ok &= gate(group, ratios)
        print(json.dumps(dict(group=group, mono_ms=stats[0], monthly_ms=stats[1],
                              ratios=ratios, passed=gate(group, ratios))))
    print(json.dumps(dict(passed=ok)), flush=True)
    return 0 if ok else 1


def run(work, src, tests, controls, n, last, smoke=False):
    mono = work / "mono.gpt2"
    build(src, mono, n)
    counts = split(src, work, n, last)
    require(0 < len(counts) <= 32, "dataset cap")
    files = []
    for i in sorted(counts):
        path = work / f"m{i:02d}.pts"
        files.append(path.with_suffix(".gpt2"))
        build(path, files[-1], counts[i])
        path.unlink()  # only the temporary split made here
    print(json.dumps(dict(points_per_month=counts, mono_bytes=mono.stat().st_size,
                          monthly_bytes=sum(p.stat().st_size for p in files))), flush=True)
    return compare({"A": [mono], "B": files}, tests, controls, smoke)


def smoke_test():
    # catches: month-local epoch drift, double counting at midnight, omitted fanout and a permissive wide gate.
    import duckdb
    _, _, _, extra = prepare()
    with duckdb.connect() as db:
        probe = "WITH valid_pts(wx,wy,ts) AS (VALUES (1,1,1),(2,2,2))"
        rows = list(extra_counts(db, probe, [(["probe", "", 1, 1], [1, 2, 1, 2])]))
        require(rows[0][-1] == 1 and len(extra) == 223, "oracle time filter")
    require(not gate("wide_full", [1, 1.16]) and not gate("city_1h", [0.51, 0.6])
            and gate("wide_full", [1, 1]) and gate("wide_1h", [0.4, 0.7]), "gate")
    edge = STARTS[1]
    stamps = [EPOCH, edge - 1, edge + 17, edge + 1801, LAST]
    box = "-180,-85,180,85"
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        src = work / "tiny.pts"
        src.write_bytes(header(len(stamps)) + b"".join(RECORD.pack(3 << 62, t) for t in stamps))
        tests = [["wide_full", box, None, None, 5], ["boundary_1h", box, edge - STEP, edge + STEP - 1, 2],
                 ["edge", box, edge, edge, 1], ["gap", box, edge + 1, edge + 1799, 0],
                 ["last", box, LAST - LAST % STEP, LAST, 1]]
        run(work, src, tests, [], len(stamps), LAST, True)
    print("smoke passed, synthetic only")


if __name__ == "__main__":
    if sys.argv[1:] == ["smoke"]:
        smoke_test()
    elif sys.argv[1:] == ["oracle"]:
        oracle()
    elif sys.argv[1:] == ["proof"]:
        G = "/usr/local/bin/gpstiles"
        payload = sys.stdin.buffer.read()
        data = json.loads(payload)
        require(len(data["tests"]) == 823 and len(data["controls"]) == 20 and
                data["source"] == "1180ec0bc36ebe8c7a0249dbc724c91dde9ccef5a9191a770295463cd6709212",
                "wrong manifest")
        print(json.dumps(dict(oracle_sha256=hashlib.sha256(payload).hexdigest(),
                              binary_sha256=hashlib.sha256(Path(G).read_bytes()).hexdigest(),
                              peak_bytes=resources())), flush=True)
        with tempfile.TemporaryDirectory(dir="/work") as tmp:
            work = Path(tmp)
            src = work / "input.pts"
            shutil.copyfile("/nyc.pts", src)
            sys.exit(run(work, src, data["tests"], data["controls"], N, LAST))
    else:
        sys.exit("use smoke, oracle or proof")

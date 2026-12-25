"""Compare ClickHouse layouts on boxes whose answers come from the raw data.
Explore shares a staging table and asks step 30's boxes. Final measures a direct
load on step 47's boxes, which nothing was tuned with, and restarts for each cold
one. Gpstiles asks a .gpt2 file the same questions in the same way as final.
"""
import argparse
import hashlib
import inspect
import json
import os
import pathlib
import re
import secrets
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import engines
import step30
from config import (
    CLICKHOUSE_IMAGE, LOCAL_GPSTILES_V2_IMAGE, align_time_window, atomic_write_text, box_morton_ranges,
    check_paths_no_alias, docker_cap_flags, morton_encode, nearest_rank_percentiles, parse_mem_cap,
)
from engines import ROOT, bench_labels, run_cmd
from queries import ensure_raw_oracle_bin, sha256_shuffle, validate_manifest

QUIET_MS = 1.0  # ClickHouse answers SELECT 1 in 0.5 to 0.7 ms (half of 200) if nothing else wants the processors.
POINTS = {
    "tdrive": "tdrive-timed.pts",
    "nyc": "nyc-taxi-timed.pts",
    "ais": "ais-timed/AIS_2023_*.pts",
}
FROZEN = {name: HERE / "results" / name for name in ("step30", "step47")}
CAP = parse_mem_cap("4g")
CPUS = 4
LIMITS = dict(max_memory_usage=CAP * 3 // 4, max_bytes_before_external_sort=CAP * 3 // 8,
              max_bytes_before_external_group_by=CAP * 3 // 8, max_threads=CPUS)
BASE = dict(**LIMITS, use_query_cache=0, analyze_index_with_space_filling_curves=1,
            use_query_condition_cache=0, use_uncompressed_cache=0, optimize_move_to_prewhere=1, log_queries=0)
PROFILES = {
    "base": {},
    "one": {"max_threads": 1},                 # Is parallel work worth it for one box?
    "cache": {"use_uncompressed_cache": 1},    # Reuse decoded blocks across boxes.
    "where": {"optimize_move_to_prewhere": 0},  # Compare reading all columns together.
    "condition": {"use_query_condition_cache": 1},  # Reuse granule decisions on repeat scans.
    "direct": {"optimize_use_projections": 0},  # The program knows that its window is short: no plan by place is looked for.
}
MORTON = "mortonEncode(x, y)"
ORDERS = {
    "time": f"(ts, {MORTON})",                  # Cluster points by the exact second.
    "time64": f"(ts, {MORTON})",                # Keep step 30's eight-byte time as a control.
    "hour": f"(toStartOfHour(ts), {MORTON}, ts)",  # Group nearby points within each hour.
    "day": f"(toDate(ts), {MORTON}, ts)",       # And within each day, for windows of a day.
    "bucket": f"(bucket, {MORTON})",            # Keep just the precision in the gpstiles file.
    "place": MORTON,                            # Let the planner infer Morton ranges from x,y.
}
# Several time steps come together, sorted by place: seconds.
SPANS = {"": 0, "hour": 3600, "day": 86400}
ORDERS.update({"bucket" + name: f"(intDiv(bucket, {{steps}}), {MORTON}, bucket)" for name, span in SPANS.items() if span})
# Two columns: the time step and the Morton code, as a .gpt2 has them. The query names the ranges of codes that cover the box.
ORDERS.update({"code" + name: "(intDiv(bucket, {steps}), m, bucket)" if span else "(bucket, m)" for name, span in SPANS.items()})
# The same two access paths as a .gpt2 with --by-time: a time order and, as a projection, one by place.
ORDERS.update({order + "+place": key for order, key in ORDERS.items() if order not in ("time64", "place")})
CODECS = {
    "delta": "Delta, ZSTD(1)",  # Differences between neighbors.
    "t64": "T64, ZSTD(1)",      # Bit packing within blocks.
    "z1": "ZSTD(1)",            # Baseline without a transform.
    "z3": "ZSTD(3)",            # Compare a higher compression level.
    "dd": "Delta, ZSTD(1)",     # Change only time to differences of differences.
    "lz4": "LZ4",               # ClickHouse's default: larger, faster to unpack.
    "dlz4": "Delta, LZ4",       # The same on differences.
    "tlz4": "T64, LZ4",         # And on packed bits.
}
# Compare the default mark spacing with two finer indexes for small boxes.
GRANULARITIES = ("8192", "2048", "1024")
DEFAULTS = ["time-" + codec for codec in CODECS]
STAGE = "CREATE TABLE bench.stage (x UInt32, y UInt32, ts Int64) ENGINE = MergeTree ORDER BY tuple()"
# pts2bin writes 24 bytes. Decode the old Morton field only on the wire.
SOURCE = "input('x UInt32, y UInt32, unused UInt64, ts Int64')"


def frozen(dataset, questions):
    m = json.loads((FROZEN[questions] / f"queries_{dataset}.json").read_text(encoding="utf-8"))
    validate_manifest(m)
    if (m["dataset"], len(m["classes"]), m["per_class"], m["cold_per_class"]) != (dataset, 6, 100, 20):
        raise ValueError(f"unexpected workload of {questions}")
    return m


def bucket_window(m, q):
    origin, step = m["time_min"], m["time_step"]
    lo, hi = q["sql_start"], q["sql_end"]
    align_time_window(origin, m["time_max"], step, lo, hi)
    if (m["time_max"] - origin) // step >= 65536 or (hi - origin) // step > 65536:
        raise ValueError("time range exceeds UInt16 buckets")
    return (lo - origin) // step, (hi - origin) // step


def variant(name, m):
    """Parse ORDER[-CODEC][-GRANULARITY][-small][-PROFILE] into a reproducible plan."""
    fields = name.split("-")
    order = fields.pop(0)
    by_time, _, by_place = order.partition("+")
    codec = fields.pop(0) if fields and fields[0] in CODECS else "delta"
    gran = fields.pop(0) if fields and fields[0] in GRANULARITIES else "8192"
    small = bool(fields) and fields[0] == "small" and bool(fields.pop(0))
    profile = fields.pop(0) if fields else "base"
    if fields or order not in ORDERS or profile not in PROFILES:
        raise ValueError(f"unknown variant {name!r}, see bench/README.md")
    xy = CODECS[codec]
    tc = "DoubleDelta, ZSTD(1)" if codec == "dd" else xy
    column, typ, expr = "ts", "Int64", "ts"
    key = ORDERS[order]
    code = by_time.startswith("code")
    if by_time.startswith("bucket") or code:
        for q in m["queries"]:
            bucket_window(m, q)
        column, typ = "bucket", "UInt16"
        span = SPANS[by_time.removeprefix("bucket").removeprefix("code")]
        key = key.format(steps=max(1, span // int(m["time_step"])))
        expr = f"accurateCast(intDiv(ts - {int(m['time_min'])}, {int(m['time_step'])}), 'UInt16')"
    elif order != "time64":
        if not 0 <= m["time_min"] <= m["time_max"] < 2**32:
            raise ValueError("time outside DateTime range")
        typ, expr = "DateTime('UTC')", "toDateTime(ts, 'UTC')"
    if code:
        place, order_by_place, columns, select = "m", "m", f"m UInt64 CODEC({xy})", f"{MORTON}, {expr}"
    else:
        place, order_by_place, columns, select = "x, y", MORTON, f"x UInt32 CODEC({xy}), y UInt32 CODEC({xy})", f"x, y, {expr}"
    projection = f", PROJECTION by_place (SELECT {place}, {column} ORDER BY {order_by_place})" if by_place else ""
    ddl = (f"CREATE TABLE bench.t ({columns}, {column} {typ} CODEC({tc}){projection}) ENGINE = MergeTree ORDER BY {key} "
           f"SETTINGS index_granularity = {gran}, min_bytes_for_wide_part = 0"
           # As gpstiles serve: the index is in memory before the first question, not read while it is asked.
           ", primary_key_lazy_load = 0, prewarm_mark_cache = 1"
           # A block of compressed data for each mark: nothing beside the marks that were chosen is unpacked.
           + (f", min_compress_block_size = {4 * int(gran)}" if small else ""))
    return dict(variant=name, order=order, ddl=ddl, select=select, settings={**BASE, **PROFILES[profile]})


def question(m, q, order):
    x0, y0, x1, y1 = (int(q[k]) for k in ("x0", "y0", "x1", "y1"))
    code = order.startswith("code")
    if code:  # the ranges only hold what can be in the box; every second bit of a code is its x, the others its y
        ranges = " OR ".join(f"m BETWEEN {a} AND {b}" for a, b in box_morton_ranges(x0, y0, x1, y1, max_ranges=32))
        sql = (f"SELECT count() FROM bench.t WHERE ({ranges}) "
               f"AND bitAnd(m, {morton_encode(2**32 - 1, 0)}) BETWEEN {morton_encode(x0, 0)} AND {morton_encode(x1, 0)} "
               f"AND bitAnd(m, {morton_encode(0, 2**32 - 1)}) BETWEEN {morton_encode(0, y0)} AND {morton_encode(0, y1)}")
    else:
        table = "bench.stage" if order == "stage" else "bench.t"
        sql = f"SELECT count() FROM {table} WHERE x BETWEEN {x0} AND {x1} AND y BETWEEN {y0} AND {y1}"
    if q["window"] == "full":
        return sql
    if code or order.startswith("bucket"):
        lo, hi = bucket_window(m, q)
        return f"{sql} AND bucket >= {lo} AND bucket < {hi}"
    return f"{sql} AND ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}"


def examples(m, order):
    return {c: question(m, next(q for q in m["queries"] if q["class"] == c), order)
            for c in m["classes"]}


def insert_sql(plan, every):
    if plan is None:
        sample = f" WHERE cityHash64(x, y, ts) % {every} = 0" if every > 1 else ""
        return f"INSERT INTO bench.stage SELECT x, y, ts FROM {SOURCE}{sample} FORMAT RowBinary"
    source = "bench.stage" if every else SOURCE + " FORMAT RowBinary"
    return f"INSERT INTO bench.t SELECT {plan['select']} FROM {source}"


def client():
    """Executed in the sibling container. Only the HTTP round trip is timed."""
    import http.client
    import json
    import sys
    import time
    import urllib.parse

    spec = json.load(sys.stdin)
    conn = http.client.HTTPConnection(spec["host"], 8123, timeout=spec["timeout"])
    path = "/?" + urllib.parse.urlencode(spec["settings"])
    headers = {"X-ClickHouse-User": "bench", "X-ClickHouse-Key": spec["password"],
               "Connection": "keep-alive"}
    results = []
    for key, sql, expected in spec["jobs"]:
        start = time.perf_counter()
        conn.request("POST", path, body=sql.encode(), headers=headers)
        response = conn.getresponse()
        body = response.read().decode("utf-8", "replace").strip()
        ms = (time.perf_counter() - start) * 1000
        if response.status != 200 or body.startswith("Code: "):
            sys.exit(f"{key} HTTP {response.status}: {body[:400]}")
        if expected is not None and body != str(expected):
            sys.exit(f"COUNT MISMATCH {key}: got {body[:200]}, expected {expected}")
        results.append((body, ms))
    conn.close()
    print(json.dumps(results))


CLIENT_CODE = inspect.getsource(client) + "\nclient()"


def batch(env, jobs, settings=BASE, timeout=60):
    spec = dict(host=env["server"], password=env["password"], settings=settings,
                jobs=jobs, timeout=timeout)
    r = run_cmd(["docker", "exec", "-i", env["client"], "python3", "-I", "-B", "-c", CLIENT_CODE],
                input_bytes=json.dumps(spec).encode(), timeout=min(7200, len(jobs) * timeout + 30),
                redact=[env["password"]])
    results = json.loads(r.stdout)
    if len(results) != len(jobs):
        raise RuntimeError(f"client returned {len(results)} of {len(jobs)} responses")
    return results


def sql(env, query, timeout=60):
    return batch(env, [("sql", query, None)], timeout=timeout)[0][0]


def stream(env, paths, statement, timeout):
    args = [ensure_raw_oracle_bin(), "pts2bin", "--format", "rowbinary", *map(str, paths)]
    cmd = ["docker", "exec", "-i", env["server"], "clickhouse-client", "--user", "bench",
           "--max_insert_block_size=1048576", "--max_insert_threads=1",
           *[f"--{k}={v}" for k, v in LIMITS.items()], "--query", statement]
    # clickhouse-client reads CLICKHOUSE_PASSWORD from the server container's environment.
    with tempfile.TemporaryFile() as errors, subprocess.Popen(
            args, stdout=subprocess.PIPE, stderr=errors) as producer:
        try:
            with producer.stdout:
                result = subprocess.run(cmd, stdin=producer.stdout, capture_output=True, timeout=timeout)
            if result.returncode:
                raise RuntimeError(result.stderr.decode("utf-8", "replace")[-1000:])
            if producer.wait(timeout=30):
                errors.seek(0)
                raise RuntimeError(errors.read().decode("utf-8", "replace")[-500:])
        finally:
            if producer.poll() is None:
                producer.kill()


def cleanup(env):
    # A failed create may leave a resource behind. Only remove our own labelled names.
    for kind, roles, flags in (("container", ["evict", "query", "ingest", "client"], ["-f", "-v"]),
                               ("network", ["net"], []), ("volume", ["data"], [])):
        for role in roles:
            name = env["prefix"] + role
            try:
                field = ".Config.Labels" if kind == "container" else ".Labels"
                r = run_cmd(["docker", kind, "inspect", "-f",
                             '{{index ' + field + ' "gpstiles-bench-run"}}', name],
                            timeout=10, check=False)
                if r.stdout.decode().strip() == env["id"]:
                    run_cmd(["docker", kind, "rm", *flags, name], timeout=30)
            except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
                print(f"cleanup failed for {name}: {exc}", file=sys.stderr)


def memory(env, row, ingest=False):
    cg, _ = engines.read_container_cgroup_and_proc(env["server"])
    if not cg or cg["memory_max_bytes"] != CAP or cg["swap_max_bytes"] != 0:
        raise RuntimeError(f"missing or wrong cgroup limits: {cg}")
    key = "ingest_memory_peak_bytes" if ingest else "memory_peak_bytes"
    row[key] = max(row.get(key, 0), cg["memory_peak_bytes"])
    if cg["oom_kill_count"]:
        row["oom_kill_count"] = cg["oom_kill_count"]
        raise RuntimeError("cgroup reported OOM kill")
    if not ingest:
        ps = engines.read_all_matching_proc_status(env["server"], "clickhouse")
        for key in ("vm_hwm_bytes", "rss_anon_bytes"):
            row[key] = max(row.get(key, 0), ps[key])


def ready(env, row, ingest=False):
    engines._wait_http_in_net(env["client"], env["server"], 8123, path="/ping", timeout_s=180)
    memory(env, row, ingest)


def start(env, row, ingest):
    role = "ingest" if ingest else "query"
    env["server"] = env["prefix"] + role
    # Pass the generated secret through the environment, never in argv or JSON output.
    r = subprocess.run(
        ["docker", "run", "--pull=never", "-d", "--name", env["server"], *bench_labels(env["id"]),
         *docker_cap_flags("4g", cpus=CPUS, network=env["net"]), "--pids-limit=4096",
         "-e", "CLICKHOUSE_USER=bench", "-e", "CLICKHOUSE_PASSWORD", "-e", "CLICKHOUSE_DB=bench",
         *([] if ingest else ["-e", "CLICKHOUSE_DO_NOT_CHOWN=1"]),
         "--mount", f"type=volume,source={env['vol']},target=/var/lib/clickhouse", env["image"]],
        env={**os.environ, "CLICKHOUSE_PASSWORD": env["password"]}, capture_output=True, timeout=60)
    if r.returncode:
        raise RuntimeError(r.stderr.decode("utf-8", "replace"))
    ready(env, row, ingest)


def setup(env, row):
    for key, image in (("image", CLICKHOUSE_IMAGE), ("helper", LOCAL_GPSTILES_V2_IMAGE)):
        env[key] = engines.image_digest(image)
        if not env[key]:
            raise RuntimeError(f"need local Docker image {image}")
    row["image_digest"] = env["image"]
    row["client_image_digest"] = env["helper"]
    engines.create_internal_network(env["net"], env["id"])
    engines.create_volume(env["vol"], env["id"])
    label = run_cmd(["docker", "volume", "inspect", "-f",
                     '{{index .Labels "gpstiles-bench-run"}}', env["vol"]], timeout=10)
    if label.stdout.decode().strip() != env["id"]:
        raise RuntimeError("volume name already in use")
    env["client"] = env["prefix"] + "client"
    run_cmd(["docker", "run", "--pull=never", "--name", env["client"], *bench_labels(env["id"]),
             "-d", "--network", env["net"], "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
             "--pids-limit=128", "--entrypoint", "sleep", env["helper"], "infinity"], timeout=60)
    start(env, row, True)
    row["engine_version"] = sql(env, "SELECT version()")


def loaded(env, row):
    """The table is there with its index and the marks of all columns in memory, as gpstiles has its directory. A projection's
    index, too; its marks come with the first question that uses it (`cold` asks one before)."""
    tables = ["parts"] + (["projection_parts"] if "+" in row["order"] else [])
    where = "WHERE database = 'bench' AND table = 't' AND active"
    query = "SELECT " + ", ".join(f"(SELECT (count(), sum(primary_key_bytes_in_memory)) FROM system.{t} {where})" for t in tables)
    query += ", (SELECT value FROM system.metrics WHERE metric = 'MarkCacheFiles')"
    for _ in range(150):
        *parts, marks = (int(n) for n in re.findall(r"\d+", sql(env, query)))
        if all(n == 1 for n in parts[::2]) and all(parts[1::2]) and marks >= (2 if row["order"].startswith("code") else 3):
            row["primary_key_bytes_in_memory"] = sum(parts[1::2])
            return
        time.sleep(0.2)
    raise RuntimeError(f"the index isn't in memory: {parts} (parts, bytes of keys) of {tables}, {marks} files of marks")


def stop(env, remove=False):
    run_cmd(["docker", "stop", "-t", "30", env["server"]], timeout=60)
    if remove:
        run_cmd(["docker", "rm", "-v", env["server"]], timeout=30)


def evict(env, row, phase):
    """Nothing of the table is left in the page cache. With the server running it may just have read a page: once more, then."""
    # engines.evict_volume_paths hard-codes a different container prefix.
    name = env["prefix"] + "evict"
    for _ in range(3):
        r = run_cmd(["docker", "run", "--pull=never", "--rm", "--name", name, *bench_labels(env["id"]),
                     "--network", "none", "--user", "101", "--cap-drop", "ALL", "--pids-limit=64",
                     "--security-opt", "no-new-privileges",
                     "--mount", f"type=volume,source={env['vol']},target=/target,readonly",
                     "--entrypoint", "sh", env["helper"], "-c",
                     "find /target/store -type f -size +0c -print0 > /tmp/list && "
                     "/usr/local/bin/evict_check evict-null < /tmp/list"], timeout=180)
        ev = json.loads(r.stdout)
        if int(ev["resident_pages"]) == 0:
            break
    if int(ev["total_pages"]) <= 0 or int(ev["resident_pages"]) != 0:
        raise RuntimeError(f"eviction failed: {ev}")
    for key in ("total_pages", "resident_pages"):
        row[f"{phase}_{key}"] = int(ev[key])


def load(env, paths, row, statement, table):
    row["failed_stage"] = "ingest"
    started = time.monotonic()

    def remaining():
        seconds = row["ingest_timeout_sec"] - (time.monotonic() - started)
        if seconds <= 0:
            raise TimeoutError("ingest deadline")
        return seconds

    if paths:
        stream(env, paths, statement, remaining())
    else:
        sql(env, statement, remaining())
    if table == "t":
        row["failed_stage"] = "merge"
        merges = "SELECT count() FROM system.merges WHERE database='bench' AND table='t'"
        while int(sql(env, merges, remaining())):
            time.sleep(0.5)
        row["failed_stage"] = "OPTIMIZE FINAL"
        sql(env, "OPTIMIZE TABLE bench.t FINAL", remaining())
        while int(sql(env, merges, remaining())):
            time.sleep(0.5)
        row["optimize_final_ok"] = True
    row["ingest_sec"] = round(time.monotonic() - started, 4)
    memory(env, row, ingest=True)


def storage(env, row, expected):
    where = " WHERE database='bench' AND table='t' AND active"
    for prefix in (["", "projection_"] if "+" in row["order"] else [""]):
        parts = "system." + prefix + "parts"
        stats = sql(env, f"SELECT sum(rows), count(), sum(bytes_on_disk) FROM {parts}" + where)
        count, active, size = map(int, stats.split())
        if count != expected or not size:
            raise RuntimeError(f"COUNT MISMATCH {parts}: {stats}, expected {expected} rows")
        if active != 1:
            raise RuntimeError(f"{active} parts are left after OPTIMIZE FINAL: {stats}")
        row[prefix + "active_parts"] = active
        # system.parts already includes all projection files in bytes_on_disk.
        row[prefix + "disk_bytes"] = size
        columns = sql(env, f"SELECT column, sum(column_bytes_on_disk) FROM {parts}_columns"
                      + where + " GROUP BY column")
        row[prefix + "column_bytes"] = {k: int(v) for k, v in (s.split() for s in columns.splitlines())}
    row["rows"] = expected


def plan_of(text):
    """What EXPLAIN says: the table or projection that is read, the columns of its key that are used, granules read and all."""
    read = re.search(r"ReadFromMergeTree \((?:bench\.)?(\w+)\)", text)
    keys = re.search(r"PrimaryKey\s+Keys:\s*(.*?)\s*Condition:", text, re.S)
    granules = re.findall(r"Granules:\s*(\d+)\s*/\s*(\d+)", text)
    if not (read and keys and granules):
        raise RuntimeError("ClickHouse doesn't use the key: " + text[-600:])
    return read[1], re.sub(r"\s*\n\s*", ", ", keys[1]), int(granules[-1][0]), int(granules[-1][1])


def explain(env, m, row, main):
    """The plan of every question, and in full that of the first of each class. Asked before anything is timed."""
    # Disable deferred index reads and cached conditions to see the primary key decision.
    settings = dict(row["settings"], use_skip_indexes_on_data_read=0, use_query_condition_cache=0)
    jobs = [(q["id"], "EXPLAIN indexes = 1 " + question(m, q, row["order"]), None) for q in main]
    found = {c: [] for c in m["classes"]}
    row["explain"] = {}
    for q, (text, _) in zip(main, batch(env, jobs, settings)):
        found[q["class"]].append(plan_of(text))
        row["explain"].setdefault(q["class"], text)
    row["plans"] = {}
    for c, plans in found.items():
        reads = {}
        for read, keys, _, _ in plans:
            what = f"{read} by {keys}"
            reads[what] = reads.get(what, 0) + 1
        read = sorted(p[2] for p in plans)
        row["plans"][c] = dict(reads=reads, granules_p50=read[len(read) // 2], granules_most=read[-1], granules_all=plans[0][3])
        # A table whose key isn't used would be a slow rival by mistake.
        if any(p[2] >= p[3] for p in plans) or (row["order"] == "place" and any("mortonEncode" not in p[1] for p in plans)):
            raise RuntimeError(f"{c}: ClickHouse reads everything: {row['plans'][c]}")


def warm(env, m, row, main, answers):
    """All questions. Returns what one takes that needs no data, and {id: ms}."""
    def job(q):
        return q["id"], question(m, q, row["order"]), answers[q["id"]]

    controls = [q for q in m["queries"] if q["class"] in m["control_classes"]]
    jobs = [job(q) for q in controls + main] + [("nothing", "SELECT 1", 1)] * 200
    results = batch(env, jobs, row["settings"], timeout=row["warm_timeout_sec"])
    return nearest_rank_percentiles([ms for _, ms in results[-200:]]), {q["id"]: ms for q, (_, ms) in zip(main, results[len(controls):])}


def passes(ask, most, wait=30):
    """All questions, and all of them again as long as something else keeps the machine busy (then even one that needs no data takes longer
    than QUIET_MS): at most `most` times. Returns the least disturbed pass and the others."""
    done = [ask()]
    while done[-1][0]["p50"] > QUIET_MS and len(done) < most:
        time.sleep(wait)
        done.append(ask())
    best = min(done, key=lambda one: one[0]["p50"])
    return best, [one for one in done if one is not best]


def cold(env, m, row):
    """A restart for each question. Then one that isn't timed, of the same class, so that whatever ClickHouse loads on its first use is
    there; and only then the data leaves the page cache."""
    samples, others = {}, {c: [q for q in m["queries"] if q["class"] == c and not q.get("cold_sample")] for c in m["classes"]}
    for q in m["queries"]:
        if not q.get("cold_sample"):
            continue
        row["failed_stage"] = "cold " + q["id"]
        stop(env)
        run_cmd(["docker", "start", env["server"]], timeout=60)
        ready(env, row)
        loaded(env, row)
        other = others[q["class"]][len(samples) % 20]
        batch(env, [(other["id"], question(m, other, row["order"]), other["expected_count"])], row["settings"], timeout=row["cold_timeout_sec"])
        evict(env, row, "cold")
        job = (q["id"], question(m, q, row["order"]), q["expected_count"])
        samples[q["id"]] = batch(env, [job], row["settings"], timeout=row["cold_timeout_sec"])[0][1]
        memory(env, row)
        if len(samples) % 20 == 0:
            print(f"{row['variant']}: {len(samples)}/120 cold", file=sys.stderr, flush=True)
    return samples


def measure(env, m, row, paths, main, answers, count):
    final = row["suite"] == "held_out"
    row["failed_stage"] = "CREATE"
    sql(env, row["ddl"])
    load(env, paths if final else None, row, insert_sql(row, row["every"]), "t")
    row["failed_stage"] = "storage"
    storage(env, row, count)
    # A new server, and nothing in the page cache: neither the load nor another variant's questions leave anything behind.
    row["failed_stage"] = "pre-warm eviction"
    stop(env, remove=True)
    evict(env, row, "pre_warm")
    start(env, row, False)
    loaded(env, row)
    row["failed_stage"] = "EXPLAIN"
    explain(env, m, row, main)
    row["failed_stage"] = "warm"
    (row["nothing_ms"], warm_ms), others = passes(lambda: warm(env, m, row, main, answers), row["passes"])
    row["disturbed"] = [dict(nothing_ms=nothing_ms["p50"], by_class={c: {p: v for p, v in nearest_rank_percentiles(
        [ms[q["id"]] for q in main if q["class"] == c]).items() if p in ("p50", "p95")} for c in m["classes"]}) for nothing_ms, ms in others]
    memory(env, row)
    if final:
        row["rss_scope"] = "all clickhouse processes (query-only container)"
        cold_ms = cold(env, m, row)
        row["held_out"] = summary = step30._summarize_heldout_classes(m, warm_ms, cold_ms, {})
        row["cold_ms"] = summary["aggregate_cold_ms"]
        row["warm_ms"] = summary["aggregate_warm_ms"]
        row["status"] = step30._heldout_terminal_status(summary, {}, m)
    else:
        row["by_class"] = {c: {"warm_ms": nearest_rank_percentiles(
            [warm_ms[q["id"]] for q in main if q["class"] == c])} for c in m["classes"]}
        row["warm_ms"] = nearest_rank_percentiles(list(warm_ms.values()))
        row["failed_stage"] = "drop"
        sql(env, "DROP TABLE bench.t SYNC")
        row["status"] = "ok"
    row["parity"] = dict(kind="count", ok=row["status"] == "ok", count_mismatches=0)
    del row["failed_stage"]


def stage(env, m, paths, main, every, row):
    row["failed_stage"] = "stage"
    sql(env, STAGE)
    load(env, paths, row, insert_sql(None, every), "stage")
    row["stage_sec"] = row.pop("ingest_sec")
    row["failed_stage"] = "staging counts"
    count = int(sql(env, "SELECT count() FROM bench.stage"))
    if count == 0 or (every == 1 and count != m["raw_valid_count"]):
        raise RuntimeError(f"COUNT MISMATCH staging rows: {count}")
    if every == 1:
        return count, {q["id"]: q["expected_count"] for q in m["queries"]}
    jobs = [(q["id"], question(m, q, "stage"), None) for q in m["queries"]]
    return count, {q["id"]: int(body) for q, (body, _) in zip(m["queries"], batch(env, jobs))}


def failure(env, row, exc):
    msg = str(exc).replace(env["password"], "<redacted>")
    if isinstance(exc, subprocess.TimeoutExpired):
        msg = f"timeout after {exc.timeout}s"
    status = "error"
    if "COUNT MISMATCH" in msg:
        row["parity"] = dict(kind="count", ok=False, count_mismatches=1)
    elif "MEMORY_LIMIT_EXCEEDED" in msg or "Code: 241" in msg:
        status = "memory_limit"
    elif "NOT_ENOUGH_SPACE" in msg or "No space left on device" in msg:
        status = "disk_limit"
    elif isinstance(exc, TimeoutError) or re.search(r"timeout|timed out|TIMEOUT_EXCEEDED", msg, re.I):
        status = ("ingest_timeout" if row["failed_stage"] in ("ingest", "merge", "OPTIMIZE FINAL")
                  else "query_timeout")
    if "server" in env:
        try:
            kills = step30._read_container_ev(env["server"])["oom_kill"]
            if kills or step30._inspect_oom_killed(env["server"]):
                row["oom_kill_count"] = max(kills, 1)
        except (OSError, subprocess.TimeoutExpired):
            pass
    if row["oom_kill_count"]:
        status = "oom_killed"
    row.update(status=status, error=msg[-800:])
    print(f"{row['variant']} {row['failed_stage']} {status}: {row['error']}", file=sys.stderr)


def points_fingerprint(paths):
    """Use step 30's file sizes and edge slices for the .pts inputs alone."""
    h = hashlib.sha256()
    for path in paths:
        size = path.stat().st_size
        h.update(f"pts:{path.name}:{size}:".encode())
        with path.open("rb") as f:
            h.update(f.read(65536))
            if size > 65536:
                f.seek(-65536, os.SEEK_END)
                h.update(f.read())
        h.update(b"\x00")
    return h.hexdigest()[:16]


def run(args, m, plans):
    paths = sorted((ROOT / "data/build").glob(POINTS[args.dataset]))
    out = args.out.resolve()
    if out.suffix.lower() != ".json" or FROZEN["step30"] in out.parents:
        raise ValueError("use a new .json path outside bench/results/step30")
    check_paths_no_alias([("out", out)], [("points", p) for p in paths] +
                         [("frozen", p) for folder in FROZEN.values() for p in folder.glob("queries_*.json")])
    main = sha256_shuffle([q for q in m["queries"] if q["class"] in m["classes"]],
                          m["seed"], "warm_order_" + args.dataset)
    doc = dict(mode=args.cmd, dataset=args.dataset, runs=[])
    fingerprint = hashlib.sha256(engines.compute_bench_fingerprint().encode())
    fingerprint.update(pathlib.Path(__file__).read_bytes())
    base = dict(suite="explore" if args.every else "held_out", dataset=m["dataset_label"],
                manifest_sha256=m["manifest_sha256"], oracle_sha256=m["oracle_sha256"],
                questions=args.questions, cap_bytes=CAP, cpus=CPUS, swap_bytes=0, oom_kill_count=0, every=args.every,
                bench_sha=fingerprint.hexdigest()[:16], input_sha=points_fingerprint(paths),
                ingest_timeout_sec=3600, warm_timeout_sec=60, cold_timeout_sec=180, passes=args.passes,
                answer_source="stage" if args.every > 1 else "frozen")
    if args.every:
        doc.update(stage_ddl=STAGE, stage_insert=insert_sql(None, args.every))
    count = m["raw_valid_count"]
    answers = {q["id"]: q["expected_count"] for q in m["queries"]}
    for group in ([plans] if args.every else [[p] for p in plans]):
        rid = engines.new_run_id()
        prefix = "gpst-s47-" + rid + "-"
        env = dict(id=rid, prefix=prefix, net=prefix + "net", vol=prefix + "data",
                   password=secrets.token_hex(16))
        try:
            for i, plan in enumerate(group):
                row = dict(base, **plan, engine="clickhouse_" + plan["variant"],
                           sql=examples(m, plan["order"]), failed_stage="setup")
                doc["runs"].append(row)
                print(f"{args.dataset}: {plan['variant']}", file=sys.stderr, flush=True)
                try:
                    if not paths:
                        raise ValueError("no data/build/" + POINTS[args.dataset])
                    if i == 0:
                        setup(env, row)
                        if args.every:
                            count, answers = stage(env, m, paths, main, args.every, row)
                            for key in ("image_digest", "client_image_digest", "engine_version", "stage_sec"):
                                base[key] = row[key]
                    measure(env, m, row, paths, main, answers, count)
                except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as exc:
                    stopped = row["failed_stage"] in ("setup", "stage", "staging counts")
                    failure(env, row, exc)
                    if stopped:
                        break
                    if args.every:  # the others can still be tried
                        sql(env, "DROP TABLE IF EXISTS bench.t SYNC")
                atomic_write_text(out, json.dumps(doc, indent=2) + "\n")
        except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as exc:
            print(f"{args.dataset}: the server is gone: {exc}", file=sys.stderr)
        finally:
            cleanup(env)
            atomic_write_text(out, json.dumps(doc, indent=2) + "\n")
    return int(any(r["status"] != "ok" for r in doc["runs"]))


def nothing():
    """Executed in the sibling container: 200 boxes without a point, what a request takes before any data is touched."""
    import http.client
    import json
    import sys
    import time

    host, path = json.load(sys.stdin)
    conn, took = http.client.HTTPConnection(host, 8080, timeout=60), []
    for _ in range(200):
        start = time.perf_counter()
        conn.request("GET", path, headers={"Host": "127.0.0.1", "Connection": "keep-alive"})
        response = conn.getresponse()
        body = response.read()
        took.append((time.perf_counter() - start) * 1000)
        if response.status != 200 or json.loads(body)["count"] != 0:
            sys.exit(f"HTTP {response.status}: {body[:400]}")
    print(json.dumps(took))


NOTHING_CODE = inspect.getsource(nothing) + "\nnothing()"


def own_nothing(path, m, rid, image):
    net, name = f"gpst-s47-{rid}-net", f"gpst-s47-{rid}-own"
    engines.create_internal_network(net, rid)
    helper = engines.start_client_container(net, rid, image)
    run_cmd(["docker", "run", "--pull=never", "-d", "--name", name, *bench_labels(rid),
             *docker_cap_flags("4g", cpus=CPUS, network=net, harden=True, pids_limit=4096),
             *engines.ro_file_mount(path, "/data/ds.gpt2"), image,
             "serve", "--host", "0.0.0.0", "--port", "8080", "/data/ds.gpt2"], timeout=60)
    engines._wait_http_in_net(helper, name, 8080)
    # In the Antarctic: around 0,0 taxis have broken positions.
    ask = f"/api/datasets/ds/count?bbox=-150,-80,-149.999,-79.999&t0={m['time_min']}&t1={m['time_max']}"
    r = run_cmd(["docker", "exec", "-i", helper, "python3", "-I", "-B", "-c", NOTHING_CODE],
                input_bytes=json.dumps([name, ask]).encode(), timeout=120)
    return nearest_rank_percentiles(json.loads(r.stdout))


def own(args, m):
    """Step 30's own run of gpstiles, unchanged, on a file built from the same points."""
    out, path, pixels = args.out.resolve(), args.file.resolve(), args.pixels.resolve()
    if out.suffix.lower() != ".json" or FROZEN["step30"] in out.parents:
        raise ValueError("use a new .json path outside bench/results/step30")
    check_paths_no_alias([("out", out)], [("file", path), ("pixels", pixels)])
    images, _ = engines.ensure_images({"gpstiles_v2"})
    image, runs = images["gpstiles_v2"], []
    for mib in args.cache_mib or [64]:
        rid = engines.new_run_id()
        print(f"{args.dataset}: gpstiles, {path.name}, {mib} MiB", file=sys.stderr, flush=True)
        try:
            row = step30.run_heldout_gpstiles("gpstiles_v2", path, m, pixels, "4g", CPUS, rid, image, image, cache_mib=mib)
            row["nothing_ms"] = own_nothing(path, m, rid, image)
        finally:
            engines.cleanup_run_resources(rid)
        runs.append(dict(row, variant=args.label or "gpstiles", file=path.name, program=engines.compute_v2_src_fingerprint(), questions=args.questions,
                         every=0, warm_timeout_sec=60, cold_timeout_sec=180))
        atomic_write_text(out, json.dumps(dict(mode=args.cmd, dataset=args.dataset, runs=runs), indent=2) + "\n")
    return int(any(r["status"] != "ok" or not r["parity"]["ok"] for r in runs))


def table(documents):
    """A table for each set of questions, limits and kind of run: rows in one table can be compared."""
    groups = {}
    for doc in documents:
        for row in doc["runs"]:
            if row["suite"] not in ("explore", "held_out"):
                continue
            key = (row["dataset"], row["suite"], row.get("stage", ""), row.get("every", 0), row.get("questions", "step30"), row["manifest_sha256"], row["cap_bytes"], row["cpus"])
            groups.setdefault(key, []).append(row)
    if not groups:
        raise ValueError("no explore or held_out runs")

    def pair(ms):
        return f"{ms['p50']:.2f} / {ms['p95']:.2f}" if ms else "—"

    lines = []
    for (dataset, suite, stage, every, questions, _, cap, cpus), rows in groups.items():
        classes = list(dict.fromkeys(c for r in rows for c in r.get("held_out", r).get("by_class", {})))
        for phase in (["warm", "cold"] if suite == "held_out" else ["warm"]):
            what = [dataset, stage, f"1/{every} of the rows" if every > 1 else "", f"questions of {questions}", f"{cap >> 30} GiB, {cpus} CPUs", phase]
            lines.append("**" + " · ".join(w for w in what if w) + ": p50 / p95 in ms**\n")
            headers = ["Table or file", "Disk (GB)", "Memory (MiB)", "No question", *(f"`{c}`" for c in classes)]
            lines.append("| " + " | ".join(headers) + " |")
            lines.append("|---|" + "---:|" * (len(headers) - 1))
            for row in rows:
                label = row.get("variant") or row["engine"]
                if row.get("cache_mib"):
                    label += f" ({row['cache_mib']} MiB cache)"
                if row["status"] != "ok":
                    label += f": {row['status']}"
                if row.get("note"):
                    label += f" ({row['note']})"
                fields = [label, f"{row['disk_bytes'] / 1e9:.2f}" if row.get("disk_bytes") else "—",
                          str(row["rss_anon_bytes"] >> 20) if row.get("rss_anon_bytes") else "—", pair(row.get("nothing_ms") if phase == "warm" else None)]
                by_class = row.get("held_out", row).get("by_class", {})
                lines.append("| " + " | ".join(fields + [pair(by_class.get(c, {}).get(phase + "_ms")) for c in classes]) + " |")
            lines.append("")
    return "\n".join(lines)


def selftest():
    """catches: a stored Morton column, wrong bucket boundaries and swapped table percentiles."""
    if not __debug__:
        raise ValueError("selftest needs Python assertions enabled")
    n = 0
    for dataset, questions in ((d, s) for d in POINTS for s in FROZEN if (FROZEN[s] / f"queries_{d}.json").is_file()):
        m = frozen(dataset, questions)
        for order in ORDERS:
            for codec in CODECS:
                for gran in GRANULARITIES:
                    for profile in (*PROFILES, "small-base"):
                        plan = variant(f"{order}-{codec}-{gran}-{profile}", m)
                        ddl = plan["ddl"]
                        assert (f", min_compress_block_size = {4 * int(gran)}" in ddl) == (profile == "small-base")
                        assert "primary_key_lazy_load = 0, prewarm_mark_cache = 1" in ddl
                        code = order.startswith("code")
                        assert ("UInt64" in ddl) == code and ddl.count("CODEC(") == (2 if code else 3)
                        assert ddl.count("m UInt64 CODEC(" + CODECS[codec] + ")" if code else "UInt32 CODEC(" + CODECS[codec] + ")") == (1 if code else 2)
                        assert f"index_granularity = {gran}," in ddl
                        assert ("PROJECTION by_place" in ddl) == ("+place" in order)
                        assert ("bucket UInt16" in ddl) == (code or "bucket" in order)
                        assert ("ts Int64" in ddl) == (order == "time64")
                        assert ("DoubleDelta" in ddl) == (codec == "dd")
                        assert ORDERS[order].startswith("(intDiv") or "ORDER BY " + ORDERS[order] + " SETTINGS" in ddl
                        assert ("ts DateTime('UTC')" in ddl) == (order != "time64" and not code and "bucket" not in order)
                        assert plan["settings"]["use_query_cache"] == 0
                        n += 1
        # catches: losing the 8-byte wire field and shifting the timestamp into the wrong column.
        assert "x UInt32, y UInt32, unused UInt64, ts Int64" in insert_sql(None, 50)
        assert "cityHash64(x, y, ts) % 50 = 0" in insert_sql(None, 50)
        assert "FROM bench.stage" in insert_sql(variant("hour", m), 1)
        assert "FORMAT RowBinary" in insert_sql(variant("place", m), 0)
        assert "ORDER BY mortonEncode(x, y) SETTINGS" in variant("place", m)["ddl"]
        assert "(toStartOfHour(ts), mortonEncode(x, y), ts)" in variant("hour", m)["ddl"]
        assert "(toDate(ts), mortonEncode(x, y), ts)" in variant("day", m)["ddl"]
        assert "x UInt32 CODEC(LZ4)" in variant("day-lz4-2048-small", m)["ddl"] and "ts DateTime('UTC') CODEC(Delta, LZ4)" in variant("day-dlz4", m)["ddl"]
        assert "ORDER BY (bucket, mortonEncode(x, y))" in variant("bucket", m)["ddl"]
        assert "(m UInt64 CODEC(Delta, ZSTD(1)), bucket UInt16 CODEC(Delta, ZSTD(1))) ENGINE = MergeTree ORDER BY (bucket, m) " in variant("code", m)["ddl"]
        assert f"ORDER BY (intDiv(bucket, {86400 // m['time_step']}), m, bucket) " in variant("codeday", m)["ddl"]
        assert f"ORDER BY (intDiv(bucket, {3600 // m['time_step']}), mortonEncode(x, y), bucket) " in variant("buckethour", m)["ddl"]
        assert "PROJECTION by_place (SELECT m, bucket ORDER BY m)" in variant("code+place", m)["ddl"]
        assert "SELECT mortonEncode(x, y), accurateCast(" in insert_sql(variant("codehour", m), 1)
        for order, column in (("time", "ts"), ("hour", "ts"), ("day", "ts"), ("bucket", "bucket")):
            assert f"PROJECTION by_place (SELECT x, y, {column} ORDER BY mortonEncode(x, y))" in variant(order + "+place", m)["ddl"]
        for q in m["queries"]:
            lo, hi = bucket_window(m, q)
            assert m["time_min"] + lo * m["time_step"] == q["sql_start"]
            assert m["time_min"] + hi * m["time_step"] == q["sql_end"]
            if q["window"] != "full":
                assert question(m, q, "bucket") == question(m, q, "bucketday") and question(m, q, "bucket").endswith(f"bucket >= {lo} AND bucket < {hi}")
                assert question(m, q, "codeday+place").endswith(f"bucket >= {lo} AND bucket < {hi}")
        # catches: ranges or masks that leave out a corner of the box, or take in a point beside it.
        for q in m["queries"][::7]:
            text = question(m, q, "code")
            ranges = [tuple(map(int, r)) for r in re.findall(r"m BETWEEN (\d+) AND (\d+)", text)]
            tests = [tuple(map(int, t)) for t in re.findall(r"bitAnd\(m, (\d+)\) BETWEEN (\d+) AND (\d+)", text)]
            assert ranges and len(tests) == 2
            xs, ys = ((q[a] - 1, q[a], (q[a] + q[b]) // 2, q[b], q[b] + 1) for a, b in (("x0", "x1"), ("y0", "y1")))
            for x, y in ((x, y) for x in xs for y in ys if 0 <= x < 2**32 and 0 <= y < 2**32):
                p = morton_encode(x, y)
                got = any(a <= p <= b for a, b in ranges) and all(a <= p & mask <= b for mask, a, b in tests)
                assert got == (q["x0"] <= x <= q["x1"] and q["y0"] <= y <= q["y1"]), (q["id"], x, y)

    # catches: a plan by time alone taken for one by place, and a projection that no question uses.
    text = """ReadFromMergeTree (by_place)
      Parts: 1 | Granules: 1
      Indexes:
        PrimaryKey
          Keys:
            bucket
            mortonEncode(x, y)
          Condition: true
          Parts: 1/1
          Granules: 3/2930"""
    assert plan_of(text) == ("by_place", "bucket, mortonEncode(x, y)", 3, 2930)

    # catches: rounding to the Unix epoch or rejecting the last UInt16 bucket.
    m = dict(time_min=17, time_step=10, time_max=655376)
    assert bucket_window(m, dict(sql_start=27, sql_end=47)) == (1, 3)
    assert bucket_window(m, dict(sql_start=655367, sql_end=655377)) == (65535, 65536)
    for start, end in [(20, 47), (27, 48), (7, 27), (27, 27), (17, 655387)]:
        try:
            bucket_window(m, dict(sql_start=start, sql_end=end))
        except ValueError:
            continue
        raise AssertionError((start, end))

    # catches: combining sampled and final rows, hiding failures or showing warm numbers as cold.
    classes = {"wide_1d": dict(warm_ms=dict(p50=2, p95=5), cold_ms=dict(p50=8, p95=11))}
    row = dict(dataset="test", variant="time", status="ok", disk_bytes=1234 * 10**7, rss_anon_bytes=5 << 20, nothing_ms=dict(p50=3, p95=4), manifest_sha256="a", cap_bytes=CAP, cpus=4)
    md = table([dict(runs=[dict(row, suite="explore", every=10, by_class=classes),
                           dict(row, suite="held_out", held_out=dict(by_class=classes)),
                           dict(row, suite="held_out", status="memory_limit")])])
    assert "1/10" in md and md.count("| time | 12.34 | 5 | 3.00 / 4.00 | 2.00 / 5.00 |") == 2, md
    assert md.count("8.00 / 11.00") == 1 and "time: memory_limit" in md
    # catches: rows that were asked other questions, or had less memory, in one table with the others.
    both = [dict(row, suite="held_out", held_out=dict(by_class=classes), **other) for other in ({}, dict(manifest_sha256="b"), dict(cap_bytes=2 << 30), dict(cpus=1), dict(stage="2"))]
    assert table([dict(runs=both)]).count("warm: p50") == 5

    # catches: a disturbed pass that counts although a quieter one was made, passes that nobody hears of, and going on after a quiet one.
    for took, most, best in (([2.0, 1.5, 0.6, 0.5], 9, 0.6), ([2.0, 1.5, 1.7], 3, 1.5), ([3.0], 1, 3.0), ([0.9], 5, 0.9)):
        left = list(took)
        one, rest = passes(lambda: (dict(p50=left.pop(0)), "answers"), most, wait=0)
        assert one[0]["p50"] == best and sorted([best] + [r[0]["p50"] for r in rest]) == sorted(took[:len(rest) + 1]) and left == took[len(rest) + 1:], (took, one, rest)
    print(f"selftest passed: {n} plans, the questions, bucket boundaries and tables")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("selftest")
    sub.add_parser("table").add_argument("files", type=pathlib.Path, nargs="+")
    for cmd in ("explore", "final"):
        p = sub.add_parser(cmd)
        p.add_argument("--dataset", choices=POINTS, required=True)
        p.add_argument("--variant", action="append", required=cmd == "final",
                       help="ORDER[-CODEC][-GRANULARITY][-small][-PROFILE], repeat to compare")
        p.add_argument("--dry-run", action="store_true")
        p.add_argument("--out", type=pathlib.Path)
        p.add_argument("--questions", choices=FROZEN, default="step47" if cmd == "final" else "step30")
        if cmd == "explore":
            p.add_argument("--every", type=int, default=1)
        else:
            p.set_defaults(every=0)
        p.add_argument("--passes", type=int, default=1, help=f"ask all questions up to so many times, until one without data takes at most {QUIET_MS} ms (default 1)")
    p = sub.add_parser("gpstiles")
    p.add_argument("--dataset", choices=POINTS, required=True)
    p.add_argument("--file", type=pathlib.Path, required=True, help="a .gpt2 of the dataset")
    p.add_argument("--pixels", type=pathlib.Path, required=True, help="its tiles' pixels from bench/queries.py --pixels-out")
    p.add_argument("--label", help="the row's name in the table")
    p.add_argument("--cache-mib", type=int, action="append", help="gpstiles serve's --cache-mib, repeat to compare (default 64)")
    p.add_argument("--questions", choices=FROZEN, default="step47")
    p.add_argument("--out", type=pathlib.Path, required=True)
    args = parser.parse_args(argv)
    if args.cmd == "selftest":
        return selftest()
    if args.cmd == "table":
        print(table([json.loads(p.read_text(encoding="utf-8")) for p in args.files]))
        return 0
    if args.cmd == "explore" and not 1 <= args.every < 2**64:
        parser.error("--every must be a positive UInt64")
    m = frozen(args.dataset, args.questions)
    if args.cmd == "gpstiles":
        return own(args, m)
    plans = [variant(name, m) for name in args.variant or DEFAULTS]
    if args.dry_run:
        if args.every:
            print(STAGE + ";", insert_sql(None, args.every) + ";", sep="\n")
        for plan in plans:
            print("--", plan["variant"], json.dumps(plan["settings"]))
            print(plan["ddl"] + ";", insert_sql(plan, args.every) + ";",
                  "OPTIMIZE TABLE bench.t FINAL;", sep="\n")
            for c, query in examples(m, plan["order"]).items():
                print(query + "; -- " + c)
        return 0
    if not args.out:
        parser.error("--out is required unless --dry-run")
    return run(args, m, plans)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, KeyError, ValueError) as error:
        sys.exit(str(error))

#!/usr/bin/env python3
"""step48.py: how many points has each zone in each time step? What `gpstiles zones` counted, against other programs that count the same points.

  duckdb  --pts FILE.pts --zones SET.gpzone --table DATA.SET.gpzt --out FILE.json
          all points in DuckDB: its spatial join (extension "spatial") finds each point's zones. Needs duckdb, numpy and pyarrow, 10 bytes of
          disk for each point, and about 20 GB of memory for a billion of them.
  postgis --pts FILE.pts --zones SET.gpzone --every N --gpstiles PROGRAM --out FILE.json
          every N-th point in PostGIS, in Docker, against a table that gpstiles makes of the same points. Needs numpy.
  serve   --data FILE.gpt2 --set SET --gpstiles PROGRAM --out FILE.json
          how long gpstiles serve takes for the numbers of all zones in 64 bins of time, asked over HTTP one after the other.

Points and zones are read from the files here, by the words of docs/FORMAT.md (numpy, tools/format_ref.py): what gpstiles makes of them is only
in the table that is checked. All coordinates are world units, whole numbers below 2^32, so doubles hold them exactly, and a point on a border
is on it for every program: ST_Covers counts it, like gpstiles.
"""
import argparse, hashlib, http.client, json, os, pathlib, platform, random, statistics, struct, subprocess, sys, tempfile, time, zlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import format_ref  # noqa: E402

POSTGIS = "gpstiles-bench-postgis:pg16.16-p3.7.0"
EXTRA = 3  # columns before the zones: all points, those in any zone, those in several


def say(text):
    print(f"{time.strftime('%H:%M:%S')}  {text}", flush=True)


def even_bits(np, v):
    """The bits 0, 2, 4, ... of each number, close together."""
    v = v & np.uint64(0x5555555555555555)
    for shift, mask in ((1, 0x3333333333333333), (2, 0x0F0F0F0F0F0F0F0F), (4, 0x00FF00FF00FF00FF), (8, 0x0000FFFF0000FFFF), (16, 0x00000000FFFFFFFF)):
        v = (v | v >> np.uint64(shift)) & np.uint64(mask)
    return v.astype(np.uint32)


def points_of(np, path, every=1, piece=1 << 24):
    """The points of a .pts with times, piece by piece: x, y, time."""
    with open(path, "rb") as f:
        head = f.read(36)
    version, record, count, crc = struct.unpack_from("<IIQI", head, 8)
    assert head[:8] == b"GPSTPTT\0" and (version, record) == (1, 16) and zlib.crc32(head[:24]) == crc, "not a .pts with times"
    rows = np.memmap(path, dtype=[("code", "<u8"), ("time", "<i8")], mode="r", offset=36, shape=(count,))
    for at in range(0, count, piece * every):
        part = rows[at : at + piece * every : every]
        code = np.array(part["code"])
        yield even_bits(np, code), even_bits(np, code >> np.uint64(1)), np.array(part["time"])


def shapes_as_wkb(zones):
    """A MultiPolygon for each zone, None for one without a polygon."""
    for polygons in zones["shapes"]:
        out = [struct.pack("<BII", 1, 6, len(polygons))]
        for rings in polygons:
            out.append(struct.pack("<BII", 1, 3, len(rings)))
            for ring in rings:
                closed = [*ring, ring[0]]
                out.append(struct.pack(f"<I{2 * len(closed)}d", len(closed), *(float(v) for corner in closed for v in corner)))
        yield b"".join(out) if polygons else None


def table_of(np, path):
    """A .gpzt as a matrix: numbers[column][step - base]."""
    data = path.read_bytes()
    size, sections = struct.unpack_from("<QI", data, 48)
    assert data[:16] == b"GPSSIDE1\1\0\0\0GPZT" and size == len(data) and sections == 3 and zlib.crc32(data[:508]) == struct.unpack_from("<I", data, 508)[0]
    epoch, step, first, last, zones = struct.unpack_from("<q4I", data, 160)
    columns, blocks, base = zones + EXTRA, last // 64 - first // 64 + 1 if step else 0, first - first % 64
    rows, width = struct.unpack_from("<Q", data, 120)[0], 24 + 8 * columns
    numbers = np.zeros((columns, max(1, blocks * 64)), np.int64)
    for b in range(blocks + 1):  # the last row is only about the totals of all blocks
        row = data[rows + b * width : rows + (b + 1) * width]
        at, length, crc = struct.unpack_from("<QII", row)
        totals = np.frombuffer(row, "<u8", columns, 16)
        assert len(row) == width and zlib.crc32(data[16:32] + data[572:576] + row[:-4]) == struct.unpack_from("<I", row, width - 4)[0], f"row {b}"
        if not blocks:
            numbers[:, 0] = totals
        assert (totals == numbers[:, : max(1, b * 64)].sum(axis=1)).all(), f"totals of row {b}"
        if b == blocks:
            break
        block = data[at : at + length]
        assert zlib.crc32(block) == crc, f"block {b}"
        cells, cell, value, shift = np.zeros(columns * 64, np.int64), 0, 0, 0
        for byte in block:
            value |= (byte & 127) << shift
            shift += 7
            if byte < 128:
                if value & 1:
                    cell += value >> 1
                else:
                    cells[cell] = value >> 1
                    cell += 1
                value = shift = 0
        assert cell == columns * 64, f"block {b}"
        numbers[:, b * 64 : (b + 1) * 64] = cells.reshape(columns, 64)
    return {"epoch": epoch, "step": step, "base": base, "first": first, "last": last, "numbers": numbers, "zone": data[512 : 512 + struct.unpack_from("<Q", data, 80)[0]],
            "bytes": len(data), "count": struct.unpack_from("<Q", data, 32)[0]}


def compare(np, table, zone, step, n, all_points, several=None):
    """The other program's numbers (zone -1: points in no zone) against the table. How many numbers were compared, or an error."""
    want = np.zeros_like(table["numbers"])
    column = np.where(zone < 0, 0, zone + EXTRA)
    np.add.at(want, (column, step - table["base"]), n)
    none = want[0].copy()
    want[0] = all_points
    want[1] = all_points - none
    got = table["numbers"]
    if several is not None:
        want[2] = several
    for c in range(len(want)):
        if (c != 2 or several is not None) and (want[c] != got[c]).any():
            k = int(np.flatnonzero(want[c] != got[c])[0])
            raise SystemExit(f"DIFFERENT: column {c}, step {k + table['base']}: {int(want[c][k])}, and gpstiles has {int(got[c][k])}; "
                             f"{int((want != got).sum())} numbers in all")
    # Points in several zones, if the other program didn't count them: they are what the zones' sum has too much, if none is in more than two.
    twice = want[EXTRA:].sum(axis=0) - want[1]
    assert ((got[2] <= twice) & ((got[2] > 0) == (twice > 0))).all(), "points in several zones"
    return int(want.size - (several is None) * want.shape[1]), int(twice.sum())


def on_borders(np, zones, x, y):
    """How many of the points lie on a corner, and how many on an edge that runs straight north or east: these take only a comparison."""
    corners, edges = set(), set()
    for ring in (ring for polygons in zones["shapes"] for rings in polygons for ring in rings):
        corners.update(ring)
        edges.update((min(a, b), max(a, b)) for a, b in zip(ring, ring[1:] + ring[:1]) if a[0] == b[0] or a[1] == b[1])
    place = x.astype(np.uint64) << np.uint64(32) | y
    corner = np.isin(place, np.array([a << 32 | b for a, b in corners], np.uint64))
    edge = np.zeros(len(x), bool)
    by_x, by_y = np.argsort(x, kind="stable"), np.argsort(y, kind="stable")
    for (x0, y0), (x1, y1) in edges:
        order, along, other, at, lo, hi = (by_x, x, y, x0, y0, y1) if x0 == x1 else (by_y, y, x, y0, x0, x1)
        first, last = np.searchsorted(along, at, sorter=order), np.searchsorted(along, at, "right", sorter=order)
        there = order[first:last]
        edge[there[(other[there] >= lo) & (other[there] <= hi)]] = True
    return {"on_a_corner": int(corner.sum()), "on_a_straight_edge": int((edge & ~corner).sum())}


def about(np, zones, table):
    return {"zones": zones["count"], "polygons": zones["polygons"], "corners": zones["corners"], "zv": zones["zv"], "points": table["count"],
            "in_a_zone": int(table["numbers"][1].sum()), "steps": int(table["last"] - table["first"] + 1), "table_bytes": table["bytes"],
            "computer": f"{platform.machine()}, {os.cpu_count()} processors, {platform.system()} {platform.release()}"}


def write(args, result):
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=1) + "\n")
    say(f"{args.out}: {json.dumps({k: v for k, v in result.items() if not isinstance(v, (dict, list))})}")


def windows(first, last, n, seed="gpstiles step 48: windows of time"):
    """Spans of steps, from an hour or so to all of them, on a scale on which each length is as likely as its double."""
    rng, all_steps = random.Random(seed), last - first + 1
    for _ in range(n):
        length = min(all_steps, max(64, round(2 ** rng.uniform(6, all_steps.bit_length()))))
        at = first + rng.randrange(all_steps - length + 1)
        yield at, at + length - 1


def quick(ms):
    ms = sorted(ms)
    return {"p50_ms": round(statistics.median(ms), 3), "p95_ms": round(ms[-(-95 * len(ms) // 100) - 1], 3), "max_ms": round(ms[-1], 3), "questions": len(ms)}


def with_duckdb(args):
    import duckdb
    import numpy as np
    import pyarrow as pa

    zones, table = format_ref.decode_zones(args.zones.read_bytes()), table_of(np, args.table)
    assert table["zone"] == args.zones.read_bytes(), "the table is about other zones"
    say(f"{zones['count']} zones with {zones['corners']:,} corners, {table['count']:,} points, {table['last'] - table['first'] + 1:,} steps")
    with tempfile.TemporaryDirectory(dir=args.work, prefix="step48.") as work:
        db = duckdb.connect(f"{work}/points.duckdb", config={"extension_directory": str(args.extensions)} if args.extensions else {})
        db.execute(f"INSTALL spatial; LOAD spatial; SET temp_directory = '{work}/tmp'; SET preserve_insertion_order = false")
        db.execute("CREATE TABLE shapes (zone INTEGER, shape GEOMETRY)")
        for i, shape in enumerate(shapes_as_wkb(zones)):
            if shape:
                db.execute("INSERT INTO shapes SELECT ?, ST_GeomFromWKB(?::BLOB)", [i, shape])
        invalid = db.execute("SELECT count(*) FROM shapes WHERE NOT ST_IsValid(shape)").fetchone()[0]
        db.execute("CREATE TABLE points (x UINTEGER, y UINTEGER, step USMALLINT)")
        start, all_points = time.monotonic(), np.zeros(table["numbers"].shape[1], np.int64)
        for x, y, when in points_of(np, args.pts):
            step = (when - table["epoch"]) // table["step"]
            all_points += np.bincount(step - table["base"], minlength=len(all_points))
            piece = pa.table({"x": x, "y": y, "step": step.astype(np.uint16)})  # noqa: F841 (the query names it)
            db.execute("INSERT INTO points SELECT * FROM piece")
        db.execute("CHECKPOINT")
        load = time.monotonic() - start
        say(f"loaded in {load:.0f} s, {os.path.getsize(f'{work}/points.duckdb') / 1e9:.1f} GB; {invalid} shapes that DuckDB calls invalid")
        join = "SELECT zone, step, count(*) AS n FROM points LEFT JOIN shapes ON ST_Covers(shape, ST_Point(x, y)) GROUP BY ALL"
        plan = db.execute(f"EXPLAIN {join}").fetchall()[0][1]
        assert "spatial join" in plan.lower().replace("_", " "), plan  # DuckDB 1 writes SPATIAL_JOIN
        seconds = []
        for _ in range(args.runs):
            start = time.monotonic()
            db.execute(f"CREATE OR REPLACE TABLE answer AS {join}")
            seconds.append(round(time.monotonic() - start, 2))
            say(f"all points and all zones: {seconds[-1]} s")
        found = db.execute("SELECT coalesce(zone, -1) AS zone, step, n FROM answer").fetchnumpy()
        numbers, twice = compare(np, table, found["zone"].astype(np.int64), found["step"].astype(np.int64), found["n"].astype(np.int64), all_points)
        say(f"{numbers:,} numbers are the same")
        # Its own table of the same numbers, asked again and again. Sorted, so that a window of time is a part of it.
        db.execute("CREATE TABLE sorted AS SELECT zone, step, n FROM answer WHERE zone IS NOT NULL ORDER BY step, zone; DROP TABLE answer; CHECKPOINT")
        asked = []
        for lo, hi in windows(table["first"], table["last"], 100):
            length = -(-(hi - lo + 1) // 64)
            start = time.perf_counter()
            db.execute(f"SELECT zone, (step - {lo}) // {length} AS bin, sum(n) FROM sorted WHERE step BETWEEN {lo} AND {hi} GROUP BY ALL ORDER BY ALL").fetchall()
            asked.append(1e3 * (time.perf_counter() - start))
        write(args, {**about(np, zones, table), "table_sha256": hashlib.sha256(args.table.read_bytes()).hexdigest(), "program": f"DuckDB {duckdb.__version__}, spatial "
                     + db.execute("SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'spatial'").fetchone()[0],
                     "load_s": round(load, 1), "join_s": seconds, "numbers_compared": numbers, "different": 0, "counted_twice": twice,
                     "from_its_own_table": quick(asked), "query": join})


def with_postgis(args):
    import numpy as np

    zones = format_ref.decode_zones(args.zones.read_bytes())
    with tempfile.TemporaryDirectory(dir=args.work, prefix="step48.") as folder:
        work, name = pathlib.Path(folder), f"gpstiles-step48-{os.getpid()}"
        run = lambda *a, **k: subprocess.run([str(x) for x in a], check=True, capture_output=True, **k).stdout
        parts = [part for part in points_of(np, args.pts, args.every)]
        x, y, when = (np.concatenate(column) for column in zip(*parts))
        code = np.zeros(len(x), np.uint64)
        for bit in range(32):
            one = np.uint64(1)
            code |= ((x.astype(np.uint64) >> np.uint64(bit)) & one) << np.uint64(2 * bit) | ((y.astype(np.uint64) >> np.uint64(bit)) & one) << np.uint64(2 * bit + 1)
        records = np.empty(len(x), dtype=[("code", "<u8"), ("time", "<i8")])
        records["code"], records["time"] = code, when
        head = struct.pack("<8sIIQ", b"GPSTPTT\0", 1, 16, len(x))
        (work / "sample.pts").write_bytes(head + struct.pack("<I", zlib.crc32(head)) + bytes(8) + records.tobytes())
        (work / "areas.gpzone").write_bytes(args.zones.read_bytes())
        run(args.gpstiles, "build", "--time-step", args.time_step, "-o", work / "sample.gpt2", work / "sample.pts")
        run(args.gpstiles, "zones", work / "sample.gpt2", work / "areas.gpzone")
        table = table_of(np, work / "sample.gpt2.areas.gpzt")
        step = (when - table["epoch"]) // table["step"]
        say(f"{len(x):,} points, {zones['count']} zones")
        sql = lambda text, **k: run("docker", "exec", "-i", name, "psql", "-U", "postgres", "-v", "ON_ERROR_STOP=1", "-qAtc", text, **k).decode()
        run("docker", "run", "-d", "--rm", "--name", name, "--shm-size=2g", "-e", "POSTGRES_HOST_AUTH_METHOD=trust", POSTGIS, "-c", "shared_buffers=4GB",
            "-c", "maintenance_work_mem=2GB", "-c", "max_wal_size=16GB", "-c", "fsync=off", "-c", "max_parallel_workers_per_gather=8", "-c", "max_parallel_workers=8")
        try:
            for _ in range(120):  # it starts twice: the second time for good
                if subprocess.run(["docker", "exec", name, "psql", "-h", "127.0.0.1", "-U", "postgres", "-c", "CREATE EXTENSION IF NOT EXISTS postgis"], capture_output=True).returncode == 0:
                    break
                time.sleep(0.5)
            sql("CREATE UNLOGGED TABLE raw (id int, x float8, y float8, step int); CREATE UNLOGGED TABLE shapes (zone int, shape geometry)")
            start = time.monotonic()
            rows = np.empty(len(x), dtype=[("columns", ">i2"), ("a", ">i4"), ("id", ">i4"), ("b", ">i4"), ("x", ">f8"), ("c", ">i4"), ("y", ">f8"), ("d", ">i4"), ("step", ">i4")])
            rows["columns"], rows["a"], rows["b"], rows["c"], rows["d"] = 4, 4, 8, 8, 4
            rows["id"], rows["x"], rows["y"], rows["step"] = np.arange(len(x)), x, y, step
            sql("COPY raw FROM STDIN (FORMAT binary)", input=b"PGCOPY\n\xff\r\n\0" + bytes(8) + rows.tobytes() + b"\xff\xff")
            for i, shape in enumerate(shapes_as_wkb(zones)):
                if shape:
                    sql("COPY shapes FROM STDIN", input=f"{i}\t{shape.hex()}\n".encode())
            sql("CREATE UNLOGGED TABLE points AS SELECT id, ST_MakePoint(x, y) AS place, step FROM raw")
            sql("CREATE INDEX ON points USING gist (place)")
            sql("ANALYZE points")
            load = time.monotonic() - start
            say(f"loaded and indexed in {load:.0f} s")
            start = time.monotonic()
            sql("CREATE UNLOGGED TABLE found AS SELECT zone, id, step FROM shapes JOIN points ON ST_Covers(shape, place)")
            found = sql("SELECT zone, step, count(*) FROM found GROUP BY 1, 2")
            seconds = time.monotonic() - start
            say(f"each point's zones: {seconds:.1f} s")
            zones_of = sql("SELECT step, count(*), count(*) FILTER (WHERE n > 1) FROM (SELECT step, count(*) AS n FROM found GROUP BY id, step) AS point GROUP BY 1")
            version = sql("SELECT split_part(version(), ' ', 2) || ', PostGIS ' || postgis_lib_version() || ', GEOS ' || postgis_geos_version()").strip()
            invalid = int(sql("SELECT count(*) FROM shapes WHERE NOT ST_IsValid(shape)"))
        finally:
            subprocess.run(["docker", "rm", "-f", name], capture_output=True)
        found, zones_of = (np.array([[int(v) for v in line.split("|")] for line in lines.splitlines()], np.int64).reshape(-1, 3) for lines in (found, zones_of))
        all_points = np.bincount(step - table["base"], minlength=table["numbers"].shape[1])
        none, several = all_points.copy(), np.zeros(len(all_points), np.int64)
        none[zones_of[:, 0] - table["base"]] -= zones_of[:, 1]
        several[zones_of[:, 0] - table["base"]] = zones_of[:, 2]
        steps = np.arange(len(none)) + table["base"]
        numbers, twice = compare(np, table, np.concatenate([found[:, 0], np.full(len(none), -1)]), np.concatenate([found[:, 1], steps]), np.concatenate([found[:, 2], none]),
                                 all_points, several)
        say(f"{numbers:,} numbers are the same")
        write(args, {**about(np, zones, table), **on_borders(np, zones, x, y), "program": f"PostgreSQL {version}", "every": args.every, "load_s": round(load, 1), "join_s": round(seconds, 2),
                     "numbers_compared": numbers, "different": 0, "counted_twice": twice, "invalid_shapes": invalid})


def with_serve(args):
    log = subprocess.Popen([args.gpstiles, "serve", "--port", "0", "--cache-mib", str(args.cache_mib), args.data], stdout=subprocess.PIPE, text=True)
    try:
        line = http.client.HTTPConnection("127.0.0.1", int(log.stdout.readline().rsplit(":", 1)[1].split("/")[0]), timeout=60)

        def get(path):
            for again in (False, True):
                try:
                    start = time.perf_counter()
                    line.request("GET", path)
                    answer = line.getresponse()
                    body = answer.read()
                    assert answer.status == 200, (path, answer.status, body[:200])
                    return body, 1e3 * (time.perf_counter() - start)
                except (http.client.RemoteDisconnected, ConnectionError):  # after 100 questions, or 2 seconds without one
                    line.close()
                    assert not again, path

        about_it = json.loads(get("/api/datasets")[0])["datasets"][0]
        when, name = about_it["time"], about_it["id"]
        url = f"/api/datasets/{name}/zonal?zones={args.set}"
        steps = (when["max"] - when["min"]) // when["step"]
        result = {"program": f"gpstiles {subprocess.run([args.gpstiles, '--version'], capture_output=True, text=True).stdout.split()[1]}", "points": about_it["points"],
                  "zones": len(json.loads(get(url)[0])["counts"]), "steps": steps + 1}
        ask = lambda lo, hi: get(f"{url}&t0={when['min'] + lo * when['step']}&t1={when['min'] + (hi + 1) * when['step'] - 1}&every={-(-(hi - lo + 1) // 64) * when['step']}")
        ask(0, steps)
        result["all_of_the_time_in_64_bins"] = quick([ask(0, steps)[1] for _ in range(100)])
        result["windows_in_64_bins"] = quick([ask(*w)[1] for w in windows(0, steps, 100)])
        result["one_number_for_each_zone"] = quick([get(url)[1] for _ in range(100)])
        result["answer_bytes"] = len(ask(0, steps)[0])
        write(args, result)
    finally:
        log.terminate()
        log.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = p.add_subparsers(dest="command", required=True)
    for name in ("duckdb", "postgis", "serve"):
        c = commands.add_parser(name)
        c.add_argument("--out", type=pathlib.Path, required=True)
        if name != "serve":
            c.add_argument("--pts", type=pathlib.Path, required=True)
            c.add_argument("--zones", type=pathlib.Path, required=True)
            c.add_argument("--work", type=pathlib.Path, help="a folder for large files")
        if name == "duckdb":
            c.add_argument("--table", type=pathlib.Path, required=True)
            c.add_argument("--extensions", type=pathlib.Path, help="where DuckDB keeps its extensions")
            c.add_argument("--runs", type=int, default=2)
        else:
            c.add_argument("--gpstiles", type=pathlib.Path, default=ROOT / "build/gpstiles")
        if name == "postgis":
            c.add_argument("--every", type=int, default=1)
            c.add_argument("--time-step", type=int, required=True)
        if name == "serve":
            c.add_argument("--data", type=pathlib.Path, required=True)
            c.add_argument("--set", required=True)
            c.add_argument("--cache-mib", type=int, default=64)
    args = p.parse_args()
    {"duckdb": with_duckdb, "postgis": with_postgis, "serve": with_serve}[args.command](args)


if __name__ == "__main__":
    main()

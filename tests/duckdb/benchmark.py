"""Time full DuckDB statements on the two local datasets, with one warm-up per query."""
import statistics
import time

import duckdb
import numpy as np


def measure(db, sql, threads):
    db.execute(f"SET threads={threads}")
    result = db.execute(sql).fetchone()
    samples = []
    for _ in range(5):
        start = time.perf_counter()
        db.execute(sql).fetchall()
        samples.append((time.perf_counter() - start) * 1000)
    print(f"{threads} threads, median {statistics.median(samples):.2f} ms, {result}, {sql}", flush=True)


def bench(db, name, box, window):
    file = f"'data/build/{name}-timed.gpt2'"
    rng = np.random.default_rng(44)
    west, south, east, north = window
    x, y = rng.uniform([west, south], [east, north], (263, 2)).T
    boxes = np.column_stack((x, y, x + .025, y + .025))
    db.execute("create or replace temp table zones as select unnest(range(263)) id, "
               "unnest(?::double[][]) bbox", [boxes.tolist()])
    db.execute(f"create or replace temp table sources as select unnest(range(263)) id, {file} as path")
    scan = f"gpstiles_scan({file},bbox:={box})"
    measure(db, f"select count(*) from {scan}", 8)
    measure(db, "select sum(gpstiles_count(path,bbox)) from sources join zones using(id)", 8)
    for threads in (1, 8):
        measure(db, f"select avg(lon) from {scan}", threads)
    if name == "tdrive":
        measure(db, f"select count(*), max(time) from {file}", 8)


if __name__ == "__main__":
    with duckdb.connect(config={"allow_unsigned_extensions": True}) as con:
        con.execute("LOAD 'build/duckdb/gpstiles.duckdb_extension'")
        bench(con, "tdrive", [115, 39, 118, 41], [116.1, 39.7, 116.65, 40.1])
        bench(con, "ais-2023", [-74.1, 40.55, -73.9, 40.70], [-74.25, 40.4, -73.75, 40.9])

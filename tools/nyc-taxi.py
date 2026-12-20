"""nyc-taxi.py: TLC's yellow-taxi Parquet files (2009–2010: the years whose trips still have places) → CSV rows
"lon,lat" (or "lon,lat,ts" with --with-time) on stdout, a header, then each file's pickups and then its dropoffs
(DESIGN §12.6, step 14; §12.9, step 30). Needs DuckDB: run it with data/tools/venv/bin/python. A missing place prints
as an empty field (a malformed row for import). The output must be a pipe: DuckDB writes each COPY to /dev/stdout
from its start, so into a file the second would overwrite the first. A converter that stops early (a bad file) exits
non-zero, but import only sees the rows end: check both (pipefail).
Usage: data/tools/venv/bin/python tools/nyc-taxi.py [--with-time] FILE.parquet... | gpstiles import --lon-col 1 --lat-col 2 [--time-col 3] --skip 1 -o nyc.pts /dev/stdin"""
import os
import stat
import sys

import duckdb

COLUMNS = [("Start_Lon", "Start_Lat", "End_Lon", "End_Lat"),  # 2009
           ("pickup_longitude", "pickup_latitude", "dropoff_longitude", "dropoff_latitude")]  # 2010
TIME_COLUMNS = [
    ("Start_Lon", "Start_Lat", "Trip_Pickup_DateTime", "End_Lon", "End_Lat", "Trip_Dropoff_DateTime"),  # 2009
    ("pickup_longitude", "pickup_latitude", "pickup_datetime",
     "dropoff_longitude", "dropoff_latitude", "dropoff_datetime"),  # 2010
]


def main():
    args = sys.argv[1:]
    with_time = False
    if args and args[0] == "--with-time":
        with_time = True
        args = args[1:]
    if args and args[0] == "--":
        args = args[1:]
    if not args:
        sys.exit(__doc__.splitlines()[-1])
    if not stat.S_ISFIFO(os.fstat(sys.stdout.fileno()).st_mode):
        sys.exit("nyc-taxi: write to a pipe (| gpstiles import ... /dev/stdin): into a file, DuckDB's writes overwrite each other")
    db = duckdb.connect()
    db.sql("SET TimeZone = 'UTC'")
    db.sql("SET threads TO 2")  # keep the Mac light
    db.sql("SET preserve_insertion_order = false")  # the rows' order doesn't matter to import: 1.5 GB of memory less
    sys.stdout.write("lon,lat,ts\n" if with_time else "lon,lat\n")
    sys.stdout.flush()
    col_specs = TIME_COLUMNS if with_time else COLUMNS
    for path in args:
        names = {row[0] for row in db.sql("DESCRIBE SELECT * FROM read_parquet(?)", params=[path]).fetchall()}
        cols = next((c for c in col_specs if set(c) <= names), None)
        if cols is None:
            sys.exit(f"nyc-taxi: {path} has no pickup and dropoff places (TLC's files from 2011 on hold zone numbers)")
        # Doubles as DuckDB writes them: the shortest text that reads back as the same number.
        if with_time:
            pairs = (cols[:3], cols[3:])
            for lon, lat, ts in pairs:
                ts_expr = (
                    f'COALESCE(STRFTIME(TRY_CAST("{ts}" AS TIMESTAMP), \'%Y-%m-%dT%H:%M:%SZ\'), '
                    f'CAST("{ts}" AS VARCHAR))'
                )
                db.sql(f'COPY (SELECT "{lon}", "{lat}", {ts_expr} FROM read_parquet(?)) TO \'/dev/stdout\' (HEADER false)',
                       params=[path])
        else:
            for lon, lat in (cols[:2], cols[2:]):
                db.sql(f'COPY (SELECT "{lon}", "{lat}" FROM read_parquet(?)) TO \'/dev/stdout\' (HEADER false)',
                       params=[path])
    sys.stdout.flush()


if __name__ == "__main__":
    main()

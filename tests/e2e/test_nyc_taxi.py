"""tools/nyc-taxi.py (step 14): TLC's Parquet files → `lon,lat` rows for `gpstiles import`. Tiny Parquet files made by
DuckDB with the 2009 and 2010 column names and the places DESIGN §8 sorts apart. Needs DuckDB in data/tools/venv
(not part of the program): SKIPPED without it."""
import json
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
VENV_PYTHON = ROOT / "data" / "tools" / "venv" / "bin" / "python"
CONVERTER = ROOT / "tools" / "nyc-taxi.py"

# 8 trips: pickups with every kind of place, dropoffs all on the map (one at 120° E, 10° N). Per file: rows 16, imported 10, (0,0) 1,
# off the map 2 (just past 180, 1e308), malformed 3 (NULL, NaN, infinity).
PICKUPS = ["-73.98, 40.75", "0, 0", "NULL, 40.7", "'NaN'::DOUBLE, 1", "'inf'::DOUBLE, 1",
           "-180, 85.05112877980659", "180.0000001, 0", "1e308, 1"]
MAKE = """
import duckdb, json, sys
out, names, pickups = sys.argv[1], sys.argv[2].split(","), json.loads(sys.argv[3])
# The first dropoff is (120, 10): read the wrong way round it is off the map (latitude 120).
rows = " UNION ALL ".join(f"SELECT {p}, {'120, 10' if i == 0 else f'-73.9 + {i} / 1000, 40.7'}" for i, p in enumerate(pickups))
path = out.replace("'", "''")  # a quote in the path doubled, as SQL wants it (Codex, step 14)
duckdb.sql(f"COPY (SELECT * FROM ({rows}) t({', '.join(names)})) TO '{path}' (FORMAT parquet)")
"""


def make(path, names):
    subprocess.run([str(VENV_PYTHON), "-I", "-c", MAKE, str(path), ",".join(names), json.dumps(PICKUPS)],
                   check=True, capture_output=True, timeout=60)


def convert_and_import(tmp, files):
    convert = subprocess.Popen([str(VENV_PYTHON), "-I", str(CONVERTER), *map(str, files)], stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    result = subprocess.run([os.environ["GPSTILES_BIN"], "import", "--lon-col", "1", "--lat-col", "2", "--skip", "1",
                             "-o", str(pathlib.Path(tmp) / "out.pts"), "/dev/stdin"], stdin=convert.stdout,
                            capture_output=True, text=True, timeout=60)
    convert.stdout.close()
    return convert.wait(timeout=60), convert.stderr.read().decode(), result


def test_the_converter_keeps_every_place_of_both_years():
    """catches: a pickup or dropoff column dropped or swapped, a year's column names not found, a NULL, NaN or infinite place imported, or a file left out (step 14)"""
    if not VENV_PYTHON.exists():
        return "SKIPPED: no DuckDB in data/tools/venv"
    with tempfile.TemporaryDirectory() as tmp:
        y2009, y2010 = pathlib.Path(tmp) / "2009.parquet", pathlib.Path(tmp) / "2010.parquet"
        make(y2009, ["Start_Lon", "Start_Lat", "End_Lon", "End_Lat"])
        make(y2010, ["pickup_longitude", "pickup_latitude", "dropoff_longitude", "dropoff_latitude"])
        status, error, result = convert_and_import(tmp, [y2009, y2010])
        assert status == 0 and result.returncode == 0, (status, error, result)
        assert result.stdout == "rows=32 imported=20 skipped_zero=2 skipped_out_of_range=4 skipped_malformed=6\n", result.stdout


def test_the_converter_refuses_a_file_and_a_year_without_places():
    """catches: output to a file, where DuckDB's second write overwrites the first and half the rows go (Claude skeptic, step 14), or a 2011-on file (zone numbers, no places) converted to nothing without a word"""
    if not VENV_PYTHON.exists():
        return "SKIPPED: no DuckDB in data/tools/venv"
    with tempfile.TemporaryDirectory() as tmp:
        y2009 = pathlib.Path(tmp) / "2009.parquet"
        make(y2009, ["Start_Lon", "Start_Lat", "End_Lon", "End_Lat"])
        with open(pathlib.Path(tmp) / "out.csv", "w") as out:
            r = subprocess.run([str(VENV_PYTHON), "-I", str(CONVERTER), str(y2009)], stdout=out, stderr=subprocess.PIPE,
                               timeout=60)
        assert r.returncode != 0 and b"pipe" in r.stderr, r
        zones = pathlib.Path(tmp) / "2011.parquet"
        make(zones, ["PULocationID", "x", "DOLocationID", "y"])
        status, error, _ = convert_and_import(tmp, [zones])
        assert status != 0 and "zone numbers" in error, (status, error)


def test_the_converter_with_time_emits_2009_and_2010_timestamps():
    """catches: tools/nyc-taxi.py --with-time breaking 2009/2010 TIMESTAMP/TIMESTAMPTZ columns under non-UTC TZ, shifting or rounding sub-second timestamps, or disagreeing with bench/queries.py DuckDB oracle SQL (step 30)"""
    if not VENV_PYTHON.exists():
        return "SKIPPED: no DuckDB in data/tools/venv"
    import struct
    make_t = """
import duckdb, sys
out, c0, c1, c2, c3, c4, c5, use_tz = sys.argv[1:9]
path = out.replace("'", "''")
db = duckdb.connect()
db.sql("SET TimeZone = 'UTC'")
if use_tz == "1":
    # 2010 file uses TIMESTAMPTZ (with fractional second .750 to catch rounding vs flooring!) + a NULL timestamp row
    db.sql(f\"\"\"COPY (
        SELECT -73.98::DOUBLE AS "{c0}", 40.75::DOUBLE AS "{c1}", TIMESTAMPTZ '2010-01-01 00:29:59.750+00' AS "{c2}",
               -73.99::DOUBLE AS "{c3}", 40.72::DOUBLE AS "{c4}", TIMESTAMPTZ '2010-01-01 00:35:00+00' AS "{c5}"
        UNION ALL
        SELECT -73.97::DOUBLE, 40.76::DOUBLE, NULL::TIMESTAMPTZ,
               -73.96::DOUBLE, 40.77::DOUBLE, TIMESTAMPTZ '2010-01-01 00:40:00+00'
    ) TO '{path}' (FORMAT parquet)\"\"\")
else:
    # 2009 file uses TIMESTAMP (with fractional second .750)
    db.sql(f\"\"\"COPY (
        SELECT -73.98::DOUBLE AS "{c0}", 40.75::DOUBLE AS "{c1}", TIMESTAMP '2009-01-01 00:29:59.750' AS "{c2}",
               -73.99::DOUBLE AS "{c3}", 40.72::DOUBLE AS "{c4}", TIMESTAMP '2009-01-01 00:35:00' AS "{c5}"
    ) TO '{path}' (FORMAT parquet)\"\"\")
"""
    with tempfile.TemporaryDirectory() as tmp:
        y09 = pathlib.Path(tmp) / "2009t.parquet"
        y10 = pathlib.Path(tmp) / "2010t.parquet"
        subprocess.run([str(VENV_PYTHON), "-I", "-c", make_t, str(y09),
                        "Start_Lon", "Start_Lat", "Trip_Pickup_DateTime",
                        "End_Lon", "End_Lat", "Trip_Dropoff_DateTime", "0"], check=True, capture_output=True)
        subprocess.run([str(VENV_PYTHON), "-I", "-c", make_t, str(y10),
                        "pickup_longitude", "pickup_latitude", "pickup_datetime",
                        "dropoff_longitude", "dropoff_latitude", "dropoff_datetime", "1"], check=True, capture_output=True)
        # Run converter under non-UTC TZ=America/New_York to prove SET TimeZone='UTC' prevents host-TZ drift/offsets!
        env_ny = {**os.environ, "TZ": "America/New_York"}
        conv = subprocess.Popen([str(VENV_PYTHON), "-I", str(CONVERTER), "--with-time", str(y09), str(y10)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env_ny)
        pts = pathlib.Path(tmp) / "timed.pts"
        imp = subprocess.run([os.environ["GPSTILES_BIN"], "import", "--lon-col", "1", "--lat-col", "2",
                              "--time-col", "3", "--skip", "1", "-o", str(pts), "/dev/stdin"],
                             stdin=conv.stdout, capture_output=True, text=True, timeout=60)
        conv.stdout.close()
        rc = conv.wait(timeout=60)
        assert rc == 0 and imp.returncode == 0, (rc, conv.stderr.read().decode(), imp)
        assert "rows=6 imported=5 skipped_zero=0 skipped_out_of_range=0 skipped_malformed=1" in imp.stdout, imp.stdout
        raw = pts.read_bytes()
        assert len(raw) == 36 + 5 * 16 and raw[:8] == b"GPSTPTT\0"
        got_ts = sorted(ts for _, ts in struct.iter_unpack("<Qq", raw[36:]))
        # 2009-01-01 00:29:59.750 MUST floor to 1230769799 (NOT round to 1230769800!), 00:35:00 = 1230770100;
        # 2010-01-01 00:29:59.750 MUST floor to 1262305799, 00:35:00 = 1262306100, 00:40:00 = 1262306400.
        want_ts = [1230769799, 1230770100, 1262305799, 1262306100, 1262306400]
        assert got_ts == want_ts, (got_ts, want_ts)

        # Also verify bench/queries.py's production DuckDB oracle CTE agrees 100% on schemas, half-open window count, and z=12 tile + pixel bins!
        ora_check = f"""
import duckdb, sys
sys.path.insert(0, {str(ROOT / "bench")!r})
import config, queries
db = duckdb.connect()
db.sql("SET TimeZone = 'UTC'")
cte = queries.build_nyc_duckdb_points_cte([sys.argv[1]], [sys.argv[2]])
rows = db.sql(cte + " SELECT wx, wy, ts FROM valid_pts ORDER BY ts").fetchall()
assert len(rows) == 5, rows
assert [r[2] for r in rows] == {want_ts!r}, rows
# Verify exact z=12 tile AND 256x256 pixel coordinates for (-73.98, 40.75) at ts=1230769799
wx0, wy0, ts0 = rows[0]
exp_wx = config.point_world_x(-73.98)
exp_wy = config.world_y(40.75)
assert (wx0, wy0) == (exp_wx, exp_wy), ((wx0, wy0), (exp_wx, exp_wy))
assert (wx0 >> 20, wy0 >> 20) == (1206, 1539), (wx0 >> 20, wy0 >> 20)
px0, py0 = (wx0 >> 12) & 255, (wy0 >> 12) & 255
assert (px0, py0) == ((exp_wx >> 12) & 255, (exp_wy >> 12) & 255), (px0, py0)
# Half-open window [1230768000, 1230769800) includes 00:29:59.750 (1230769799) and excludes 00:35:00 (1230770100)!
c_win = db.sql(cte + " SELECT count(*) FROM valid_pts WHERE ts >= 1230768000 AND ts < 1230769800").fetchall()[0][0]
assert int(c_win) == 1, c_win
"""
        r_ora = subprocess.run([str(VENV_PYTHON), "-I", "-c", ora_check, str(y09), str(y10)],
                               capture_output=True, text=True, env=env_ny, timeout=60)
        assert r_ora.returncode == 0, (r_ora.stdout, r_ora.stderr)

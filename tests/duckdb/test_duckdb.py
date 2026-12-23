"""The DuckDB extension against the points themselves (step 44). After `make all duckdb`, with a Python that has duckdb and numpy:
python -B tests/duckdb/test_duckdb.py. A released one: GPSTILES_BIN=.../gpstiles GPSTILES_EXTENSION=.../gpstiles.duckdb_extension."""
import collections
import concurrent.futures
import datetime as dt
import math
import os
from pathlib import Path
import re
import resource
import shutil
import stat
import struct
import subprocess
import tempfile
import threading
import time
import traceback

import duckdb
import numpy as np

ROOT = Path(__file__).resolve().parents[2]
PROGRAM = Path(os.environ.get("GPSTILES_BIN") or ROOT / "build/gpstiles").resolve()
LOAD = f"LOAD '{Path(os.environ.get('GPSTILES_EXTENSION') or ROOT / 'build/duckdb/gpstiles.duckdb_extension').resolve()}'"
LIMIT = 85.05112877980659
WORLD = 2**32
BOX = [-20, -10, 30, 15]
RING = [[-20, -10], [30, -10], [30, 15], [-20, 15]]
EPOCH = dt.datetime(1970, 1, 1)


def timestamp(t):
    return EPOCH + dt.timedelta(seconds=float(t))


def wkb(order="<", srid=None, ring=RING, holes=0, kind=3):
    header = struct.pack(order + "BI", int(order == "<"), kind | (0x20000000 if srid else 0))
    if srid:
        header += struct.pack(order + "I", srid)
    return header + struct.pack(order + "II", 1 + holes, len(ring) + 1) + b"".join(
        struct.pack(order + "dd", *pair) for pair in ring + [ring[0]])


def units(lon, lat):
    x = np.floor((np.asarray(lon) + 180) * WORLD / 360)
    y = np.floor((1 - np.arcsinh(np.tan(np.radians(lat))) / np.pi) * WORLD / 2)
    return x.clip(0, WORLD - 1).astype("int64"), y.clip(0, WORLD - 1).astype("int64")


def z_order(x, y):
    """The order of a file's rows: the bits of y and x in turn, y first."""
    code = np.zeros(len(x), dtype=np.uint64)
    for bit in range(32):
        for v, at in ((x, 0), (y, 1)):
            code |= ((np.asarray(v, dtype=np.uint64) >> np.uint64(bit)) & np.uint64(1)) << np.uint64(2 * bit + at)
    return code


def inside(box):
    west, south, east, north = box
    left, bottom = units(west, south)
    right, top = units(east, north)
    return (left <= X) & (X <= right) & (top <= Y) & (Y <= bottom)


def cli(*args):
    subprocess.run([PROGRAM, *args], check=True, cwd=work, stdout=subprocess.DEVNULL)


def build(name, rows, *options, timed=True):
    raw = work / "points.raw"
    if timed:
        rows.tofile(raw)
    else:
        np.column_stack([rows.lon, rows.lat]).tofile(raw)
    cli("import", "--strict", "--raw", "24" if timed else "16", "-o", "points.pts", raw)
    cli("build", "--tmp", ".", *options, "-o", name + ".gpt2", "points.pts")


def generate():
    rng = np.random.default_rng(44)
    rows = np.rec.fromarrays([rng.uniform(-179, 179, 16384), rng.uniform(-80, 80, 16384),
                              rng.integers(-5000, 5001, 16384)], names="lon,lat,t")
    for i, (lon, lat) in enumerate(RING + [[180, LIMIT], [-180, -LIMIT], [179.99999999, 5],
                                          [10, 0], [0, 10], [1, 1], [1, 1], [-20, 3]]):
        rows[i] = lon, lat, i - 5
    build("one", rows, "--time-step", "1")
    build("big", np.tile(rows, 64), "--time-step", "1")
    later = rows.copy()
    later.t += 1000
    build("later", later, "--time-step", "1")
    build("plain", rows[:100], timed=False)
    build("empty", rows[:0])
    some = rows[:100].copy()
    some.t = np.arange(1, 101)
    build("hundred", some, "--time-step", "1")
    some.t[:50] = -11676096000 + np.arange(50)  # in the year 1600
    build("ancient", some, "--time-step", "200000")
    for i, part in enumerate([rows[rows.t < 0], rows[rows.t >= 0]]):
        build(f"part{i}", part, "--grid", "0:1")
    cli("manifest", "add", "many.gpsm", "part0.gpt2", "part1.gpt2")
    shutil.copy(work / "many.gpsm", work / "rolled.gpsm")
    cli("merge", "--rollup", "rolled.gpsm")
    for i in range(40):
        some.t = i * 65536 + np.arange(100)
        build(f"slot{i}", some, "--grid", "0:1")
    cli("manifest", "add", "wide.gpsm", *(f"slot{i}.gpt2" for i in range(40)))
    return rows


def path(name):
    return str(work / name)


def query(sql, *args):
    return con.execute(sql, args).fetchall()


def one(sql, *args):
    result, = query(sql, *args)
    return result[0] if len(result) == 1 else result


def refuses(message, sql, *args):
    try:
        query(sql, *args)
    except duckdb.Error as exc:
        assert message.lower() in str(exc).lower(), (message, str(exc))
    else:
        raise AssertionError(f"expected {message!r} from {sql}")


def test_scan():
    """catches: missing or duplicated batches, swapped projected columns or a row's number given to another row, across
    segment and rollup boundaries."""
    for file in files:
        # A row's number says where it is: by segment, place and time.
        order = np.lexsort((T, z_order(X, Y), T >= 0 if file != files[0] else T * 0))
        result = query(f'select y, "row", x, epoch_us(time), lon, lat from \'{file}\'')
        y, ids, x, times, lon, lat = map(np.array, zip(*result))
        assert sorted(ids) == list(range(len(T)))
        assert np.all(x == X[order][ids]) and np.all(y == Y[order][ids]) and np.all(times == T[order][ids] * 1000000)
        np.testing.assert_allclose(lon, (x + .5) * 360 / WORLD - 180, rtol=0, atol=1e-12)
        np.testing.assert_allclose(lat, np.degrees(np.arctan(np.sinh(np.pi * (1 - 2 * (y + .5) / WORLD)))),
                                   rtol=0, atol=1e-12)
        assert one("select count(*) from gpstiles_scan(?)", file) == len(T)
        assert one("select gpstiles_count(?)", file) == len(T)
        some = query('select "row", x, y, epoch(time)::bigint from gpstiles_scan(?, bbox:=?)', file, BOX)
        assert len(some) == inside(BOX).sum()
        assert all((u, v, t) == (X[order[i]], Y[order[i]], T[order[i]]) for i, u, v, t in some)


def test_info():
    """catches: reporting rollup points twice, invented timestamps, or returning index bounds instead of actual data."""
    sizes = sum((work / f"part{i}.gpt2").stat().st_size for i in range(2))
    for i, file in enumerate(files):
        meta = con.execute("from gpstiles_info(?)", [file])
        names = [d[0] for d in meta.description]
        row, = meta.fetchall()
        m = dict(zip(names, row))
        assert names == ["points", "bytes", "west", "south", "east", "north", "time_min", "time_max", "time_step", "segments",
                         "generation", "fingerprint"] and m["points"] == len(T)
        assert m["time_step"] == 1 and (m["time_min"], m["time_max"]) == (timestamp(T.min()), timestamp(T.max()))
        assert m["segments"] == (2 if i else 1) and m["generation"] == i
        assert re.fullmatch("[0-9a-f]{32}", m["fingerprint"])
        if i == 2:
            assert m["bytes"] > sizes
        else:
            assert m["bytes"] == (Path(file).stat().st_size if i == 0 else sizes)
        np.testing.assert_allclose([m[k] for k in ("west", "south", "east", "north")],
                                   [-180, -LIMIT, 180, LIMIT], rtol=0, atol=1e-7)
    assert one("select points, west is null, time_min, time_max, time_step from gpstiles_info(?)", plain) == (
        100, False, None, None, None)
    assert one("select points, west, south, east, north, time_min, time_step from gpstiles_info(?)",
               path("empty.gpt2")) == (0, None, None, None, None, None, None)


def test_plain():
    """catches: shifting row/x/y after omitting time, or silently allowing time filters on untimed files."""
    result = con.execute("from gpstiles_scan(?)", [plain])
    assert [d[0] for d in result.description] == ["row", "lon", "lat", "x", "y"]
    assert sorted((x, y) for _, _, _, x, y in result.fetchall()) == sorted(zip(X[:100], Y[:100]))
    assert one("select gpstiles_count(?,?)", plain, BOX) == inside(BOX)[:100].sum()
    assert query("from gpstiles_scan(?)", path("empty.gpt2")) == []
    for sql in ("from gpstiles_scan(?, t1:=epoch_ms(0))", "from gpstiles_tile(?,0,0,0,t0:=epoch_ms(0))",
                "from gpstiles_scan(?, t0:=timestamp '-infinity')", "select gpstiles_count(?, timestamp '-infinity', timestamp 'infinity')",
                "select gpstiles_quantile(?,.5)", "select gpstiles_histogram(?,[epoch_ms(0),epoch_ms(1)])"):
        refuses("no times", sql, plain)


def test_edges():
    """catches: dropping boundary points, failing to wrap 180, or clamping a pole to the wrong world row."""
    for b in (BOX, [-180, -LIMIT, -180, LIMIT], [180, -LIMIT, 180, LIMIT],
              [-180, LIMIT, 180, LIMIT], [-180, -LIMIT, 180, -LIMIT], [-20, -10, -20, -10]):
        mask = inside(b)
        assert mask.any()
        assert one("select gpstiles_count(?,?)", file, b) == mask.sum()
        assert sorted(query("select x,y from gpstiles_scan(?,bbox:=?)", file, b)) == sorted(zip(X[mask], Y[mask]))


def test_windows():
    """catches: truncating fractional pre-epoch seconds toward zero, or making the upper time bound exclusive."""
    for lo, hi in [(-1, -1), (-2.75, -.1), (-.1, .6), (.1, .99), (2, 1), (1.01, 3.01), (-5000, 5000)]:
        times = (T >= lo) & (T <= hi)
        a, b = timestamp(lo), timestamp(hi)
        assert one("select gpstiles_count(?,?,?)", file, a, b) == times.sum()
        assert one("select count(*) from gpstiles_scan(?,t0:=?,t1:=?)", file, a, b) == times.sum()
        assert one("select count(*) from gpstiles_scan(?,t0:=?)", file, a) == (T >= lo).sum()
        assert one("select count(*) from gpstiles_scan(?,t1:=?)", file, b) == (T <= hi).sum()
    assert one("select gpstiles_count(?,timestamp '-infinity',timestamp 'infinity')", file) == len(T)
    assert one("select gpstiles_count(?,timestamp 'infinity',timestamp 'infinity')", file) == 0


def test_moments():
    """catches: a TIMESTAMPTZ read in the session's own zone, nanoseconds that are cut off, or a text, a number or bytes taken
    for a time (1970, or another hour), by a table function or a scalar one."""
    count = "select count(*) from gpstiles_scan(?,{0}:={1})"
    ends = "timestamp '-infinity'", "timestamp 'infinity'"
    try:
        for zone in ("UTC", "America/Chicago", "Asia/Kolkata"):
            con.execute(f"set timezone='{zone}'")
            for t, first, last in [("timestamptz '1970-01-01 01:00:00+00'", 3600, 3600), ("timestamptz '1970-01-01 01:00:00+01'", 0, 0),
                                   ("to_timestamp(1000)", 1000, 1000), ("timestamp '1970-01-01 01:00:00'", 3600, 3600),
                                   ("date '1970-01-01'", 0, 0), ("date '1970-01-02'", 86400, 86400), ("date '1969-12-31'", -86400, -86400),
                                   ("timestamp '1969-12-31 23:59:58.5'", -1, -2),
                                   ("timestamp_s '1970-01-01 00:16:40'", 1000, 1000), ("timestamp_ms '1969-12-31 23:59:59.999'", 0, -1),
                                   ("timestamp_ns '1970-01-01 00:00:00.000000001'", 1, 0), ("timestamp_ns '1969-12-31 23:59:59.999999999'", 0, -1),
                                   ("timestamp_ns '1970-01-01 00:16:40.5'", 1001, 1000), ("timestamp_ms '1970-01-01 00:16:40.5'", 1001, 1000),
                                   ("timestamptz '1970-01-01 00:16:40.5+00'", 1001, 1000),
                                   ("timestamp '-infinity'", -5000, -6000), ("timestamptz 'infinity'", 6000, 5000),
                                   ("date '-infinity'", -5000, -6000), ("date '5000000-01-01'", 6000, 5000), ("epoch_ms(-1000)", -1, -1)]:
                later, earlier = T[T >= first], T[T <= last]
                assert one(count.format("t0", t), file) == len(later), (zone, t)
                assert one(count.format("t1", t), file) == len(earlier), (zone, t)
                assert one(f"select gpstiles_count(?,{t},{ends[1]})", file) == len(later), (zone, t)
                assert one(f"select gpstiles_count(?,{ends[0]},{t})", file) == len(earlier), (zone, t)
                assert one(f"select gpstiles_quantile(?,0.,{t},{ends[1]})", file) == (timestamp(later.min()) if len(later) else None)
                assert one(f"select gpstiles_quantile(?,1.,{ends[0]},{t})", file) == (timestamp(earlier.max()) if len(earlier) else None)
                kind = "timestamptz" if t.startswith("to_") else "timestamp" if t.startswith("epoch") else t.split()[0]
                end = "make_timestamp_ns(9000000000000000000)" if kind == "timestamp_ns" else f"{kind} 'infinity'"
                if "infinity" not in t and "5000000" not in t:
                    assert one(f"select gpstiles_histogram(?,[{t},{end}])", file) == [len(later)], (zone, t)
            assert one("select time from gpstiles_scan(?) where epoch(time) = 0 limit 1", file) == EPOCH
            for t in ("'yesterday'", "''", "'1970-01-01'", "'1970-01-01 01:00:00+01:00'", "'1970-01-01T::ZZ'", "'1970-01-01'::blob", "0",
                      "1000", "1.5", "true", "time '10:00'", "[1]"):
                refuses("must be timestamps", count.format("t0", t), file)
                refuses("must be timestamps", count.format("t1", t), file)
                refuses("must be timestamps", f"select gpstiles_count(?,{t},{ends[1]})", file)
                refuses("must be timestamps", f"select gpstiles_quantile(?,.5,{ends[0]},{t})", file)
                refuses("must be a list of timestamps", f"select gpstiles_histogram(?,[{t},{t}])", file)
            for edges in ("1", "timestamp '1970-01-01'", "[[timestamp '1970-01-01']]"):
                refuses("", f"select gpstiles_histogram(?,{edges})", file)
    finally:
        con.execute("set timezone='UTC'")
    # The smallest number of nanoseconds is a time in 1677, not the beginning of all times. (DuckDB 1 can't print it: hence "as n".)
    old, first = path("ancient.gpt2"), "make_timestamp_ns(-9223372036854775808)"
    assert one("select count(*) from gpstiles_scan(?)", old) == 100
    assert one(count.format("t0", first), old) == one(f"select gpstiles_count(?,{first},{ends[1]}) as n", old) == 50
    assert one(count.format("t1", first), old) == one(f"select gpstiles_count(?,{ends[0]},{first}) as n", old) == 50


def test_places_and_quantiles():
    """catches: wrong byte order, ignored SRID, different count and scan polygons, or continuous quantiles."""
    for p in files:
        for place in [BOX, RING, RING + [RING[0]], wkb(), wkb(">"), wkb("<", 4326), wkb(">", 4326), None]:
            mask = inside(BOX) if place is not None else np.ones(len(T), dtype=bool)
            if place is not None:
                name = "wkb" if isinstance(place, bytes) else "bbox" if place == BOX else "poly"
                assert one("select gpstiles_count(?,?)", p, place) == mask.sum()
                sql = f"select epoch(time)::bigint from gpstiles_scan(?,{name}:=?,effort:=2)"
                assert sorted(t for t, in query(sql, p, place)) == sorted(T[mask])
            for window in (False, True):
                extra = [timestamp(-300), timestamp(999)] if window else []
                suffix = ",?,?" if window else ""
                selected = np.sort(T[mask & (T >= -300) & (T <= 999)] if window else T[mask])
                if place is not None:
                    assert one(f"select gpstiles_count(?,?{suffix})", p, place, *extra) == len(selected)
                q = [.75, 1., 0., .5, .5]
                want = [timestamp(selected[max(0, math.ceil(x * len(selected)) - 1)]) for x in q]
                where = [] if place is None else [place]
                sql = f"select gpstiles_quantile(?{',?' * len(where)},?{suffix})"
                assert one(sql, p, *where, q, *extra) == want
                assert one(sql, p, *where, .5, *extra) == want[-1]
    for q in (.3, [.1, .9]):
        assert one("select gpstiles_quantile(?,[60,60,60,60],?)", file, q) is None
    # Shares as they are written: a double holds a little more than 0.55, and still it is the 55th of 100.
    hundred, shares = path("hundred.gpt2"), [i / 100 for i in range(101)]
    assert one("select gpstiles_quantile(?,?)", hundred, shares) == [timestamp(max(1, i)) for i in range(101)]
    for n in (7, 25, 50, 99, 100):
        for q in ("0.07", "0.14", "0.28", "0.29", "0.55", "0.56", "0.57", "0.9", "0.95", "0.999"):
            ours, theirs = one(f"select gpstiles_quantile(?,{q},timestamp '1970-01-01',?),quantile_disc(time,{q}) "
                               "from gpstiles_scan(?,t1:=?)", hundred, timestamp(n), hundred, timestamp(n))
            assert ours == theirs, (n, q)


def test_too_much_work():
    """catches: part of a polygon's points taken for all of them, `effort` that doesn't reach the library, or a refusal that
    doesn't say what to do."""
    rng, n = np.random.default_rng(5), 800_000
    x, y = np.linspace(1_000_000_000, 1_900_000_000, 60).astype("int64"), np.where(np.arange(60) % 2, 1_200_000_000, 2_000_000_000)
    side, along = rng.integers(0, 59, n), rng.uniform(0, 1, n)  # a comb, and nearly every point lies next to one of its sides
    px, py = ((c[side] + along * (c[side + 1] - c[side])).astype("int64") + rng.integers(-9, 10, n) for c in (x, y))
    x, y = np.append(x, [x[-1], x[0]]), np.append(y, [2_100_000_000] * 2)
    odd, on = np.zeros(n, dtype=bool), np.zeros(n, dtype=bool)
    for x1, y1, x2, y2 in zip(x, y, np.roll(x, -1), np.roll(y, -1)):
        left = (x2 - x1) * (py - y1) - (y2 - y1) * (px - x1)
        on |= (left == 0) & (px >= min(x1, x2)) & (px <= max(x1, x2)) & (py >= min(y1, y2)) & (py <= max(y1, y2))
        odd ^= ((y1 > py) != (y2 > py)) & ((left > 0) == (y2 > y1))
    degrees = lambda x, y: ((x + .5) / WORLD * 360 - 180, np.degrees(np.arctan(np.sinh(np.pi * (1 - 2 * (y + .5) / WORLD)))))
    build("comb", np.rec.fromarrays([*degrees(px, py), np.arange(n)], names="lon,lat,t"), "--time-step", "60")
    comb, ring = path("comb.gpt2"), np.column_stack(degrees(x, y)).tolist()
    for place in (ring, wkb(ring=ring)):
        name = "poly" if place is ring else "wkb"
        for ask in ("count(?,?)", "quantile(?,?,.5)", "histogram(?,?,[epoch_ms(0),epoch_ms(1000)])"):
            refuses("gpstiles_scan() takes a higher effort", "select gpstiles_" + ask, comb, place)
        refuses("a higher effort", f"select count(*) from gpstiles_scan(?,{name}:=?)", comb, place)
        assert one(f"select count(*) from gpstiles_scan(?,{name}:=?,effort:=100)", comb, place) == (odd | on).sum() > n // 4


def test_histograms():
    """catches: losing subsecond bins, counting an upper edge twice, or overwriting earlier LIST child buffers."""
    for p in files:
        for place in (BOX, RING, wkb(">"), None):
            times = T if place is None else T[inside(BOX)]
            for edges in ([-5000, -4.1, -4, -.9, 0, .1, .2, .3, 1, 5000], [.1, .2], [-.5, -.25, 0]):
                expected = [int(((times >= a) & (times < b)).sum()) for a, b in zip(edges, edges[1:])]
                where = [] if place is None else [place]
                assert one(f"select gpstiles_histogram(?{',?' * len(where)},?)", p, *where, list(map(timestamp, edges))) == expected
    assert one("select gpstiles_histogram(?,['-infinity','infinity']::timestamp[])", file) == [len(T)]
    # As many edges as there can be, in one list.
    many = [timestamp(i) for i in range(-2048, 2050)]
    assert one("select gpstiles_histogram(?,?)", file, many[:4097]) == [int((T == i).sum()) for i in range(-2048, 2048)]
    refuses("2 to 4,097", "select gpstiles_histogram(?,?)", file, many)
    # Lists of a chunk of 2,048 rows that need more room than DuckDB gives them at first.
    result = query("select i, gpstiles_histogram(?,[epoch_ms(-1),epoch_ms(0),epoch_ms(i*1000),epoch_ms(9000000)]) "
                   "from range(1,3001) r(i)", file)
    before = np.searchsorted(np.sort(T[T >= 0]), np.arange(1, 3001))
    assert sorted(result) == [(i + 1, [0, n, (T >= 0).sum() - n]) for i, n in enumerate(before)]


def test_tiles():
    """catches: transposed tile coordinates, emitting zero cells or stopping after one vector."""
    for p in files:
        for z, x, y in [(0, 0, 0), (2, 1, 2), (24, 0, 0)]:
            xx, yy = X >> (24 - z), Y >> (24 - z)
            for timed in (False, True):
                mask = (xx // 256 == x) & (yy // 256 == y)
                if timed:
                    mask &= (T >= -1000) & (T <= 2000)
                counts = collections.Counter(zip(xx[mask] % 256, yy[mask] % 256))
                window = ",t0:=epoch_ms(-1000500),t1:=epoch_ms(2000999)" if timed else ""
                result = query(f"from gpstiles_tile(?,?,?,?{window})", p, z, x, y)
                assert result == [(a, b, n) for (a, b), n in sorted(counts.items(), key=lambda t: t[0][::-1])]


def test_nulls():
    """catches: a question with an unknown place that is answered for all points, or validity bits leaking across scalar rows."""
    for expr in ("gpstiles_count(NULL)", "gpstiles_count(?, NULL)", "gpstiles_count(?, NULL, epoch_ms(0))",
                 "gpstiles_count(?, epoch_ms(0), NULL)", "gpstiles_count(?, NULL::double[][], NULL, NULL)",
                 "gpstiles_quantile(NULL,.5)", "gpstiles_quantile(?,NULL::double)", "gpstiles_quantile(?,NULL,.5)",
                 "gpstiles_quantile(?,NULL::double[])", "gpstiles_quantile(?,.5,NULL,epoch_ms(0))",
                 "gpstiles_quantile(?,[.5],epoch_ms(0),NULL)", "gpstiles_quantile(?,NULL::blob,[.5],epoch_ms(0),epoch_ms(1))",
                 "gpstiles_histogram(?,NULL::timestamp[])", "gpstiles_histogram(NULL,[epoch_ms(0),epoch_ms(1)])"):
        assert one("select " + expr, *([file] if "?" in expr else [])) is None, expr
    for typ in ("double[]", "double[][]", "blob"):
        assert one(f"select gpstiles_quantile(?,NULL::{typ},1.)", file) is None
        assert one(f"select gpstiles_histogram(?,NULL::{typ},[epoch_ms(0),epoch_ms(1000)])", file) is None
    for col in ("bbox", "wkb", "poly", "t0", "t1"):
        assert one(f"select count(*) from gpstiles_scan(?,{col}:=NULL)", file) == 0, col
    assert query("from gpstiles_tile(?,0,0,0,t1:=NULL)", file) == []
    for col in ("t0", "t1"):  # also if the points have no times
        assert query(f"from gpstiles_scan(?,{col}:=NULL)", plain) == query(f"from gpstiles_tile(?,0,0,0,{col}:=NULL)", plain) == []
    for fn in ("gpstiles_info(NULL)", "gpstiles_scan(NULL)", "gpstiles_tile(NULL,0,0,0)"):
        refuses("path must not be NULL", "from " + fn)
    ends = [timestamp(T.min()), timestamp(T.max())]
    got = query("select i, gpstiles_quantile(?,if(i%2=0,[.0,1.],NULL)), gpstiles_quantile(?,[.0,1.,0.]) from range(2300) t(i)", file, file)
    assert sorted(got) == [(i, None if i % 2 else ends, [*ends, ends[0]]) for i in range(2300)]
    # A place nobody knows, between two that are known.
    got = query("select k, gpstiles_count(?,b), gpstiles_quantile(?,b,1.) from (values (1,?::double[]),(2,NULL),(3,?)) t(k,b)", file, file, BOX, BOX)
    known = (int(inside(BOX).sum()), timestamp(T[inside(BOX)].max()))
    assert sorted(got) == [(1, *known), (2, None, None), (3, *known)]


def test_refusals():
    """catches: invalid arguments silently becoming an unrestricted scan, or a bad row yielding a partial answer."""
    for suffix, message in (("bbox:=[1,2]", "four numbers"), ("bbox:=[2,2,1,1]", "west <="),
                            ("bbox:=[0,0,1,90]", "outside the map"), ("bbox:=[0,NULL,1,2]", "cannot be NULL"),
                            ("poly:=[[1,1],[2,2]]", "corners"), ("poly:=[[1],[2],[3]]", "pair"),
                            ("poly:=[[1,2],[3,4],[NULL,6]]", "cannot be NULL"),
                            ("poly:=[[0,0],[2,2],[0,2],[2,0]]", "cross"),
                            ("bbox:=[1,1,2,2],poly:=[[1,1],[1,2],[2,1]]", "just one"),
                            ("effort:=-1", "effort"), ("effort:=1001", "1,000"), ("effort:=NULL", "effort")):
        refuses(message, f"from gpstiles_scan(?,{suffix})", file)
    for expr, message in (("count(?,[0,1])", "four numbers"), ("count(?,[0,1,NULL,3])", "cannot be NULL"),
                          ("count(?,[[1,2],[2,3],[NULL,4]])", "cannot be NULL"),
                          ("count(?,[[1,1],[2,2],NULL])", "pair"),
                          ("quantile(?,-.1)", "0 to 1"), ("quantile(?,[0,2])", "0 to 1"),
                          ("quantile(?,[]::double[])", "1 to 256"),
                          ("quantile(?,[NULL,.2])", "cannot contain NULL"),
                          ("quantile(?,repeat([.5],257))", "1 to 256"),
                          ("histogram(?,[epoch_ms(1)])", "2 to 4,097"),
                          ("histogram(?,[epoch_ms(1),NULL])", "cannot contain NULL"),
                          ("histogram(?,[epoch_ms(1),epoch_ms(1)])", "strictly increasing")):
        refuses(message, "select gpstiles_" + expr, file)
    for args, message in (("0,0,1", "no such tile"), ("25,1,1", "zoom"), ("1,-1,0", "nonnegative"),
                          ("1,0,NULL", "nonnegative")):
        refuses(message, f"from gpstiles_tile(?,{args})", file)
    refuses("No such file", "select gpstiles_count(?)", path("missing.gpt2"))
    refuses("NUL byte", "select gpstiles_count(?)", file + "\0suffix")
    refuses("four numbers", "select gpstiles_count(?,b) from (values ([1,1,2,2]),([1,2])) z(b)", file)
    refuses("No such file", "select gpstiles_count(p) from (values (?),(?)) z(p)", file, path("none"))


def test_reject_wkb():
    """catches: treating holes or a MultiPolygon as the exterior ring, or reading truncated coordinates."""
    for value, reason in [(wkb(kind=6), "MultiPolygon"), (wkb(kind=0x80000003), "2D"),
                          (wkb(holes=1), "holes"), (wkb(">", 3857), "4326"),
                          (b"", "header"), (b"\x02" + wkb()[1:], "byte order"),
                          (struct.pack("<BII", 1, 3, 0), "empty"), (wkb()[:12], "truncated"),
                          (wkb()[:8], "truncated"), (wkb()[:-1], "length"), (wkb() + b"X", "length"),
                          (wkb()[:-16] + bytes(16), "closed")]:
        refuses(reason, "select gpstiles_count(?,?)", file, value)
        refuses(reason, "from gpstiles_scan(?, wkb:=?)", file, value)


def test_paths():
    """catches: treating UTF-8, quotes or backslashes in a path as escaped bytes, or asking the file of the row before."""
    p = path("café [1] ' \\x31.gpt2")
    shutil.copy(file, p)
    assert one("select points from gpstiles_info(?)", p) == len(T)
    assert one("select gpstiles_count(?)", p) == len(T)

    # Every row can name another file; these two names are equally long.
    parts = [int((T < 0).sum()), int((T >= 0).sum())]
    assert parts[0] != parts[1]
    got = query("select i, gpstiles_count(case when i % 7 < 3 then ? else ? end) from range(5000) t(i)", path("part0.gpt2"), path("part1.gpt2"))
    assert sorted(got) == [(i, parts[i % 7 >= 3]) for i in range(5000)]


def test_dictionary_join():
    """catches: ignoring selection vectors, assuming contiguous LIST offsets, or reusing the first row's polygon."""
    rng = np.random.default_rng(123)
    boxes = []
    rings = []
    expected = []
    for k in range(1000):
        x, y = rng.uniform([-170, -75], [130, 50])
        a, b = [x, y] + rng.uniform([.5, .5], [40, 25])
        boxes.append([x, y, a, b])
        rings.append([[x, y], [a, y], [a, b]])
        mask = inside(boxes[-1])
        left, bottom = units(x, y)
        right, top = units(a, b)
        # Inside the rectangle and on or below the diagonal in map units.
        triangle = (bottom - Y[mask]) * (right - left) <= (X[mask] - left) * (bottom - top)
        expected.append((k, int(mask.sum()), int(triangle.sum())))
    con.execute("create temp table zones as select unnest(range(1000)) k, unnest(?::double[][]) b,"
                " unnest(?::double[][][]) r", [boxes, rings])
    con.execute("create temp table places as select unnest(?) k, ? as p", [rng.permutation(1000).tolist(), file])
    got = query("select k, gpstiles_count(p,b), gpstiles_count(p,r) from places join zones using(k)")
    assert sorted(got) == expected
    # Filter a flat table, repeat a key across chunk boundaries and use a constant path.
    got = query("select i, gpstiles_count(?,b) from range(10000) t(i) join zones on i%1000=k where i%3=1", file)
    assert sorted(got) == [(i, expected[i % 1000][1]) for i in range(1, 10000, 3)]


def test_damage_and_projection():
    """catches: decoding a damaged point block for count(*), or succeeding after the same block fails during scan."""
    broken = path("broken.gpt2")
    data = bytearray(Path(file).read_bytes())
    data[20] ^= 16
    Path(broken).write_bytes(data)
    refuses("damaged", "select gpstiles_count(?)", broken)
    data[20] ^= 16
    data[700] ^= 16
    Path(broken).write_bytes(data)
    assert one("select count(*) from gpstiles_scan(?)", broken) == len(T)
    assert one(f"select count(*) from '{broken}'") == len(T)
    refuses("damaged", "select sum(lon) from gpstiles_scan(?)", broken)


def test_prepared_statements():
    """catches: a prepared statement that runs again and answers for the old file, or for the old and the new one in one row."""
    target = work / "again.gpt2"
    shutil.copy(file, target)
    con.execute(f"prepare rows as select count(*), sum(x), gpstiles_count('{target}') from gpstiles_scan('{target}')")
    con.execute(f"prepare late as select count(*) from gpstiles_scan('{target}', t0 := timestamp '1970-01-01 01:30:00')")
    con.execute(f"prepare cells as select sum(n) from gpstiles_tile('{target}',0,0,0)")
    con.execute(f"prepare about as select points, time_max from gpstiles_info('{target}')")
    second = T >= 0
    for name, mask, shift in (("one", T > -9999, 0), ("part1", second, 0), ("later", T > -9999, 1000)):
        shutil.copy(path(name + ".gpt2"), work / "next")
        (work / "next").replace(target)
        n = int(mask.sum())
        for _ in range(2):
            assert one("execute rows") == (n, int(X[mask].sum()), n)
            assert one("execute late") == (T[mask] + shift >= 5400).sum()
            assert one("execute cells") == n
            assert one("execute about") == (n, timestamp(T.max() + shift))
    shutil.copy(plain, work / "next")  # without times, it has other columns
    (work / "next").replace(target)
    try:
        assert one("execute rows") == (100, int(X[:100].sum()), 100)  # DuckDB 2.0 binds it anew
    except duckdb.Error as exc:
        assert "prepare the statement again" in str(exc)
    assert one("execute about") == (100, None) and one("execute cells") == 100  # whose columns are the same for every file
    for name in ("rows", "late", "cells", "about"):
        con.execute(f"deallocate {name}")

    # A statement that waits keeps nothing open: neither the file that is replaced, nor the times it had.
    before = unlinked_files()
    for i in range(40):
        shutil.copy(file, path(f"waits{i}.gpt2"))
        con.execute(f"prepare waits{i} as select count(*), max(time), sum(x) from gpstiles_scan('{path(f'waits{i}.gpt2')}')")
        assert one(f"execute waits{i}") == (len(T), timestamp(T.max()), X.sum())
    for i in range(40):
        shutil.copy(path("later.gpt2"), work / "next")
        (work / "next").replace(path(f"waits{i}.gpt2"))
        assert one(f"execute waits{i}") == (len(T), timestamp(T.max() + 1000), X.sum())
    assert unlinked_files() == before and open_files() <= 32
    for i in range(40):
        con.execute(f"deallocate waits{i}")
        os.remove(path(f"waits{i}.gpt2"))


def test_replacement():
    """catches: stale file handles or constants folded into a prepared scalar after an atomic rename, and a file that
    was written over in place and is taken for the old one."""
    target = work / "live.gpt2"
    shutil.copy(file, target)
    con.execute(f"prepare live as select gpstiles_count('{target}')")
    assert one("execute live") == len(T)
    assert one(f"select count(*) from '{target}'") == len(T)
    shutil.copy(plain, work / "next")
    (work / "next").replace(target)
    assert one("execute live") == 100
    assert one(f"select count(*) from '{target}'") == 100
    assert one("select time_min from gpstiles_info(?)", str(target)) is None
    # Gone: then there is no answer, though the file is still open.
    target.rename(work / "elsewhere.gpt2")
    refuses("No such file", "execute live")
    refuses("No such file", f"select count(*) from '{target}'")
    (work / "elsewhere.gpt2").rename(target)
    assert one("execute live") == 100
    con.execute("deallocate live")
    # Written over in place: no new inode, the same size, and even the old date.
    shutil.copy(file, target)
    first = one("select time_min from gpstiles_info(?)", str(target))
    before = target.stat()
    time.sleep(.05)  # some file systems' clocks go in steps of milliseconds
    with target.open("r+b") as f:
        f.write((work / "later.gpt2").read_bytes())
    os.utime(target, ns=(before.st_atime_ns, before.st_mtime_ns))
    after = target.stat()
    assert (after.st_ino, after.st_size, after.st_mtime_ns) == (before.st_ino, before.st_size, before.st_mtime_ns)
    assert one("select time_min from gpstiles_info(?)", str(target)) == first + dt.timedelta(seconds=1000)


def test_a_path_that_changes_all_the_time():
    """catches: a file kept under the identity of another one, because the path led elsewhere while it was opened, and answers
    for the wrong one from then on."""
    counts = {}
    names = [os.open(path(n), os.O_RDONLY) for n in ("plain.gpt2", "hundred.gpt2", "part0.gpt2")]
    for fd, n in zip(names, (100, 100, int((T < 0).sum()))):
        counts[fd] = n
    place = os.dup(names[0])
    stop = threading.Event()

    def switch():
        while not stop.is_set():
            for fd in names:
                os.dup2(fd, place)

    try:
        for _ in range(12):
            stop.clear()
            worker = threading.Thread(target=switch)
            worker.start()
            try:
                for _ in range(20):
                    try:
                        assert one("select gpstiles_count(?)", f"/dev/fd/{place}") in counts.values()
                    except duckdb.Error as exc:  # macOS: for a moment it leads nowhere
                        assert "Bad file descriptor" in str(exc), exc
            finally:
                stop.set()
                worker.join()
            for fd in names:
                os.dup2(fd, place)
                has_time = fd != names[0]
                assert one("select points, time_step is not null from gpstiles_info(?)", f"/dev/fd/{place}") == (counts[fd], has_time)
                assert one("select gpstiles_count(?)", f"/dev/fd/{place}") == counts[fd]
                assert one("select count(*) from gpstiles_scan(?)", f"/dev/fd/{place}") == counts[fd]
    finally:
        for fd in (place, *names):
            os.close(fd)


def test_threads_and_limit():
    """catches: consuming a shared handle twice, partial batches on LIMIT, or missing time-only projections."""
    n = 64 * len(T)
    total_lon = ((X + .5) * 360 / WORLD - 180).sum() * 64
    try:
        for threads in (1, 4, 16):
            con.execute(f"set threads={threads}")
            assert len(query("from gpstiles_scan(?) limit 5", big)) == 5
            assert one("select count(*) from gpstiles_scan(?)", big) == n
            assert one("select count(time) from gpstiles_scan(?)", big) == n
            assert math.isclose(one("select sum(lon) from gpstiles_scan(?)", big), total_lon, abs_tol=1e-6)
            assert one('select count(distinct "row"), sum(x), sum(y), sum(epoch_us(time)) from gpstiles_scan(?)',
                       big) == (n, X.sum() * 64, Y.sum() * 64, T.sum() * 64000000)
    finally:
        con.execute("set threads=4")


def test_interrupt():
    """catches: an interrupt leaving an outstanding handle or a cancelled scan poisoning the next query."""
    stop = threading.Event()

    def interrupt():
        while not stop.wait(.02):
            con.interrupt()

    worker = threading.Thread(target=interrupt)
    worker.start()
    try:
        refuses("interrupt", "select sum(sin(lon+i)) from gpstiles_scan(?) cross join range(200) r(i)", big)
    finally:
        stop.set()
        worker.join()
    assert one("select count(time) from gpstiles_scan(?)", big) == 64 * len(T)


def test_concurrent_cursors():
    """catches: one cursor evicting a dataset another uses, or getting its answers, or sharing mutable scalar/scan state between
    threads."""
    parts = [("one", T > -9999), ("part0", T < 0), ("part1", T >= 0)]
    asked = [(p, np.ones(len(T), dtype=bool)) for p in files]
    for i in range(24):
        name, mask = parts[i % 3]
        p = path(f"copy{i}.gpt2")
        shutil.copy(path(name + ".gpt2"), p)
        asked.append((p, mask))
    expected = []
    for _, mask in asked:
        m = mask & inside(BOX)
        expected.append((int(m.sum()), int(X[m].sum()), timestamp(T[m].max())))
    assert len(set(expected)) == 3

    def ask(i):
        with con.cursor() as cursor:
            p = asked[i % len(asked)][0]
            return cursor.execute("select gpstiles_count(?,?), sum(x), gpstiles_quantile(?,?,1.) "
                                  "from gpstiles_scan(?,bbox:=?)", [p, RING, p, wkb(), p, BOX]).fetchone()

    with concurrent.futures.ThreadPoolExecutor(6) as executor:
        assert list(executor.map(ask, range(108))) == [expected[i % len(asked)] for i in range(108)]


    # Many ask for a file at the same time that nobody has asked before: in the end it is open once.
    together = threading.Barrier(8)

    def first(p):
        with con.cursor() as cursor:
            together.wait()
            return cursor.execute("select gpstiles_count(?)", [p]).fetchone()[0]

    with concurrent.futures.ThreadPoolExecutor(8) as executor:
        for i in range(24):
            assert set(executor.map(first, [asked[len(files) + i][0]] * 8)) == {int(parts[i % 3][1].sum())}
            inode = os.stat(asked[len(files) + i][0]).st_ino
            assert [s.st_ino for s in open_now()].count(inode) == 1


def open_now():
    found = []
    for fd in map(int, os.listdir("/dev/fd")):
        try:
            found.append(os.fstat(fd))
        except OSError:
            pass
    return found


def open_files():
    # Match descriptors by inode on both macOS and Linux, including open
    # files with multiple names. The fixtures are all in one directory.
    inodes = {p.stat().st_ino for p in work.iterdir()}
    return sum(s.st_ino in inodes for s in open_now())


def unlinked_files():
    return sum(stat.S_ISREG(s.st_mode) and s.st_nlink == 0 for s in open_now())


def test_idle_limit():
    """catches: LIMIT or cancellation pinning old snapshots past eviction, a store holding over 32 idle files or all the files of
    many .gpsm, one with many segments that is opened anew for every question, or idle files that keep another one from being
    opened."""
    for i in range(40):
        p = path(f"idle{i}.gpt2")
        shutil.copy(plain, p)
        assert len(query("from gpstiles_scan(?) limit 5", p)) == 5
    assert 16 < open_files() <= 32
    limits = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (max(map(int, os.listdir("/dev/fd"))) + 1, limits[1]))
    more = []
    try:
        while True:
            more.append(os.dup(0))
    except OSError:  # not one more
        pass
    try:
        assert one("select gpstiles_count(?)", path("part0.gpt2")) == (T < 0).sum()
    finally:
        resource.setrlimit(resource.RLIMIT_NOFILE, limits)
        for fd in more:
            os.close(fd)
    for i in range(24):
        p = path(f"idle{i}.dat")  # a .gpsm by any other name
        shutil.copy(files[2], p)
        assert one("select gpstiles_count(?)", p) == len(T)
    assert 8 < open_files() <= 32
    for i in range(3):
        assert one("select gpstiles_count(?)", path("wide.gpsm")) == 4000
        assert 40 < open_files() <= 48  # nothing else, but this stays


def test_persistent():
    """catches: LOAD leaving something behind in the user's database, or needing to write to it."""
    db = path("test.db")
    for read_only in (False, True):
        with duckdb.connect(db, read_only=read_only, config={"allow_unsigned_extensions": True}) as disk:
            disk.execute(LOAD)
            assert disk.execute("select sum(x) from gpstiles_scan(?)", [file]).fetchone() == (int(X.sum()),)
            assert disk.execute("select count(*) from duckdb_functions() where function_name like '%gpstiles%' "
                                "and database_name <> 'system'").fetchone() == (0,)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as folder:
        work = Path(folder)
        rows = generate()
        X, Y = units(np.where(rows.lon == 180, -180, rows.lon), rows.lat)
        T = rows.t
        files = [path(f) for f in ("one.gpt2", "many.gpsm", "rolled.gpsm")]
        file, plain, big = files[0], path("plain.gpt2"), path("big.gpt2")
        tests = [(name, fn) for name, fn in globals().items() if name.startswith("test_")]
        failures = 0
        with duckdb.connect(config={"allow_unsigned_extensions": True, "threads": 4}) as con:
            con.execute(LOAD)
            for name, fn in tests:
                try:
                    assert fn.__doc__.startswith("catches:")
                    fn()
                except Exception:
                    failures += 1
                    traceback.print_exc()
                    print("FAIL", name, flush=True)
                else:
                    print("PASS", name, flush=True)
        assert open_files() == 0, "dataset descriptors left after DuckDB closed"
        # After the last database another one can begin.
        with duckdb.connect(config={"allow_unsigned_extensions": True}) as con:
            con.execute(LOAD)
            assert one("select gpstiles_count(?)", file) == len(T) and open_files() > 0
        assert open_files() == 0, "dataset descriptors left after the second DuckDB closed"
        print(f"{len(tests)} tests, {failures} failed")
        raise SystemExit(int(failures != 0))

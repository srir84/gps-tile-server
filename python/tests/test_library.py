"""Tests of the questions that a Dataset answers in this process, through libgpstiles (step 44). The answers are compared with
counts of the points themselves in NumPy, and with DuckDB, pandas and pyarrow where they take the rows."""
from __future__ import annotations

import datetime
import gc
import os
import pathlib
import shutil
import subprocess
import sys
import textwrap
import threading
import time

import numpy as np
import pytest

import gpstiles as gt
from gpstiles import _binary, _lib
from gpstiles._binary import find_binary

N = 300_000
FIRST = 1_700_000_000
WORLD = 2.0 ** 32


def _middle(x: np.ndarray, y: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Longitude and latitude of the middle of a world unit: importing them gives the same unit again."""
    return (np.asarray(x) + 0.5) / WORLD * 360.0 - 180.0, np.degrees(np.arctan(np.sinh(np.pi * (1.0 - 2.0 * (np.asarray(y) + 0.5) / WORLD))))


class Points:
    """Points around three places, many of them on the same spots, over twenty days."""

    def __init__(self, folder: pathlib.Path, seed: int = 1, first: int = FIRST) -> None:
        r = np.random.default_rng(seed)
        place = r.integers(0, 3, N)
        spread = np.array([2 ** 12, 2 ** 20, 2 ** 27])[place]
        self.x = np.array([1_000_000_000, 2_400_000_000, 3_000_000_000])[place] + (r.normal(0, 1, N) * spread).astype(np.int64)
        self.y = np.array([1_600_000_000, 1_500_000_000, 2_000_000_000])[place] + (r.normal(0, 1, N) * spread).astype(np.int64)
        given = first + r.integers(0, 20 * 86400, N)
        self.lon, self.lat = _middle(self.x, self.y)
        self.given = given
        self.path = folder / f"points-{seed}.gpt2"
        gt.from_numpy(self.lon, self.lat, time=given, out=self.path, time_step=60).close()
        self.t = given.min() + (given - given.min()) // 60 * 60  # what a file with a step of a minute keeps

    def segment(self, folder: pathlib.Path) -> pathlib.Path:
        """The same points in a file that a .gpsm takes: its minutes are those of the clock."""
        raw, pts, out = (folder / f"segment-{self.path.stem}{end}" for end in (".bin", ".pts", ".gpt2"))
        row = np.empty(N, dtype=[("lon", "<f8"), ("lat", "<f8"), ("t", "<i8")])
        row["lon"], row["lat"], row["t"] = self.lon, self.lat, self.given
        raw.write_bytes(row.tobytes())
        _cli("import", "--raw", 24, "-o", pts, raw)
        _cli("build", "--grid", "0:60", "-o", out, pts)
        return out

    def inside(self, where: dict) -> np.ndarray:
        m = np.ones(N, dtype=bool)
        if where.get("bbox") is not None:
            x0, y1, x1, y0 = where["units"]
            m &= (self.x >= x0) & (self.x <= x1) & (self.y >= y0) & (self.y <= y1)
        if where.get("poly") is not None:
            m &= _in_ring(self.x, self.y, where["units"])
        if where.get("t0") is not None:
            m &= self.t >= where["t0"]
        if where.get("t1") is not None:
            m &= self.t <= where["t1"]
        return m

    def question(self, r: np.random.Generator) -> dict:
        i, half = int(r.integers(N)), int(2 ** r.uniform(10, 28))
        x, y = int(self.x[i]), int(self.y[i])
        where: dict = {}
        kind = r.integers(3)
        if kind == 1:
            units = (x - half, y + half, x + int(r.integers(half)), y - int(r.integers(half)))
            (w, e), (s, n) = _middle(np.array([units[0], units[2]]), np.array([units[1], units[3]]))
            where = {"bbox": (w, s, e, n), "units": units}
        elif kind == 2:  # a star around the point: its sides never cross
            k = int(r.integers(3, 30))
            angle, far = (np.arange(k) + r.uniform(0, 0.9, k)) / k * 2 * np.pi, r.uniform(0.2, 1, k) * half
            ux, uy = (x + np.cos(angle) * far).astype(np.int64), (y + np.sin(angle) * far).astype(np.int64)
            lon, lat = _middle(ux, uy)
            where = {"poly": list(zip(lon, lat)), "units": (ux, uy)}
        if r.integers(3):
            where["t0"] = int(FIRST + r.integers(-86400, 20 * 86400))
        if r.integers(3):
            where["t1"] = int(where.get("t0", FIRST) + r.integers(0, 10 * 86400))
        return where


def _cli(*args: object) -> None:
    p = subprocess.run([find_binary(), *map(str, args)], capture_output=True, text=True, timeout=120)
    assert p.returncode == 0, p.stderr


def _in_ring(px: np.ndarray, py: np.ndarray, ring: tuple[np.ndarray, np.ndarray]) -> np.ndarray:
    """Even-odd rule in integers, points on a side are inside. Everything is less than 2^31 apart: products fit."""
    rx, ry = ring
    inside, on = np.zeros(px.size, dtype=bool), np.zeros(px.size, dtype=bool)
    near = (px >= rx.min()) & (px <= rx.max()) & (py >= ry.min()) & (py <= ry.max())
    x, y = px[near], py[near]
    a, b = np.zeros(x.size, dtype=bool), np.zeros(x.size, dtype=bool)
    for x1, y1, x2, y2 in zip(rx, ry, np.roll(rx, -1), np.roll(ry, -1)):
        side = (x2 - x1) * (y - y1) - (y2 - y1) * (x - x1)
        b |= (side == 0) & (x >= min(x1, x2)) & (x <= max(x1, x2)) & (y >= min(y1, y2)) & (y <= max(y1, y2))
        a ^= ((y1 > y) != (y2 > y)) & ((side > 0) == (y2 > y1)) & (side != 0)
    inside[near], on[near] = a, b
    return inside | on


@pytest.fixture(scope="module")
def points(tmp_path_factory: pytest.TempPathFactory) -> Points:
    return Points(tmp_path_factory.mktemp("lib"))


def _asked(where: dict) -> dict:
    return {k: v for k, v in where.items() if k != "units"}


def _sorted(*columns: np.ndarray) -> np.ndarray:
    a = np.column_stack([np.asarray(c).astype(np.int64) for c in columns])
    return a[np.lexsort(a.T[::-1])]


def test_answers_are_those_of_a_count_of_the_points(points: Points) -> None:
    """catches: arguments that reach the library in the wrong place or order, a wrong type of a result, or an open end of time
    that isn't open (step 44)"""
    r = np.random.default_rng(44)
    seen = {"none": 0, "some": 0}
    with gt.open(points.path) as ds:
        i = ds.info()
        assert (i.points, i.time_step, i.segments, i.time_min, i.time_max) == (N, 60, 1, points.t.min(), points.t.max())
        assert i.bounds == (points.lon.min(), points.lat.min(), points.lon.max(), points.lat.max())
        for _ in range(150):
            where = points.question(r)
            m, ask = points.inside(where), _asked(where)
            n = int(m.sum())
            seen["some" if n else "none"] += 1
            assert ds.count(**ask) == n, where
            t = np.sort(points.t[m])

            edges = np.unique(r.integers(FIRST - 90000, FIRST + 21 * 86400, int(r.integers(2, 200))))
            if edges.size >= 2:
                h = ds.histogram(edges=edges, **ask)
                assert h.counts.dtype == np.uint64 and np.array_equal(h.counts, np.histogram(t, bins=edges)[0] - (t == edges[-1]).sum()
                                                                      * (np.arange(edges.size - 1) == edges.size - 2)), where
                assert np.array_equal(h.edges, edges.astype("datetime64[s]"))
            q = r.uniform(0, 1, 5)
            got = ds.quantiles(q, **ask)
            want = [t[max(1, n - int(np.floor(n - x * n))) - 1] if n else np.iinfo(np.int64).min for x in q]
            assert got.dtype == "datetime64[s]" and np.array_equal(got.astype(np.int64), want), where

            rows = ds.rows(columns=("row", "x", "y", "time", "lon", "lat"), **ask)
            got = rows.to_numpy(threads=int(r.integers(1, 5)))
            assert len(rows) == n and (np.diff(got["row"].astype(np.int64)) > 0).all()
            assert np.array_equal(_sorted(got["x"], got["y"], got["time"]), _sorted(points.x[m], points.y[m], points.t[m])), where
            lon, lat = _middle(got["x"], got["y"])
            assert np.array_equal(got["lon"], lon) and np.allclose(got["lat"], lat, rtol=0, atol=1e-12)
        assert min(seen.values()) >= 5, seen

        for z, k in ((0, 0), (5, 1), (14, 2), (24, 3)):
            x, y = int(points.x[k]) >> 32 - z, int(points.y[k]) >> 32 - z
            m = (points.x >> 32 - z == x) & (points.y >> 32 - z == y) & (points.t <= FIRST + 5 * 86400)
            want = np.zeros((256, 256), dtype=np.uint64)
            np.add.at(want, ((points.y[m] >> 24 - z) & 255, (points.x[m] >> 24 - z) & 255), 1)
            assert np.array_equal(ds.tile(z, x, y, t1=FIRST + 5 * 86400), want), z


def test_times_as_python_writes_them(points: Points, monkeypatch: pytest.MonkeyPatch, request: pytest.FixtureRequest) -> None:
    """catches: a time in the computer's own zone, one between two seconds that lets in a point too many, bins that don't begin
    with the hour, Monday or month, or edges that are taken from an array as if it were of another type (step 44)"""
    pd = pytest.importorskip("pandas")
    request.addfinalizer(lambda: (monkeypatch.undo(), time.tzset()))
    monkeypatch.setenv("TZ", "Asia/Kolkata")  # in UTC, where tests often run, a local time wouldn't be noticed
    time.tzset()
    utc = datetime.timezone.utc
    moment = datetime.datetime(2023, 11, 20, 3, 4, 13)
    second = int(moment.replace(tzinfo=utc).timestamp())
    with gt.open(points.path) as ds:
        want = int((points.t >= second).sum())
        assert 0 < want < N
        there = datetime.timezone(datetime.timedelta(hours=5, minutes=30))
        for t in (second, np.int64(second), moment, moment.replace(tzinfo=utc), moment.replace(tzinfo=utc).astimezone(there),
                  np.datetime64(moment), np.datetime64(second * 1000, "ms"), np.datetime64(second * 10 ** 9, "ns"), pd.Timestamp(moment)):
            assert ds.count(t0=t) == want, t
        at = int(points.t[7])
        on = int((points.t == at).sum())
        half = datetime.datetime.fromtimestamp(at, utc) + datetime.timedelta(microseconds=1)
        for just_after in (half, np.datetime64(at * 1000 + 1, "ms"), np.datetime64(at * 10 ** 9 + 1, "ns")):
            assert ds.count(t0=at) - ds.count(t0=just_after) == on > 0 and ds.count(t1=just_after) == ds.count(t1=at)
        half = datetime.datetime.fromtimestamp(at, utc) - datetime.timedelta(microseconds=1)
        for just_before in (half, np.datetime64(at * 1000 - 1, "ms"), np.datetime64(at * 10 ** 9 - 1, "ns")):
            assert ds.count(t1=at) - ds.count(t1=just_before) == on and ds.count(t0=just_before) == ds.count(t0=at)
        assert ds.count(t0=10 ** 30) == 0 and ds.count(t0=-10 ** 30, t1=10 ** 30) == N
        for far, unit in ((9 * 10 ** 17, "D"), (9 * 10 ** 18, "Y"), (9 * 10 ** 16, "M")):
            late, early = np.datetime64(far, unit), np.datetime64(-far, unit)
            assert (ds.count(t0=late), ds.count(t1=late), ds.count(t0=early), ds.count(t1=early)) == (0, N, N, 0), late
        assert ds.count(t0=np.datetime64("2023-12")) == (points.t >= 1701388800).sum() == ds.count(t0=np.datetime64("2023-12-01", "W")) - (
            (points.t >= 1701302400) & (points.t < 1701388800)).sum()  # NumPy's week of 2023-12-01 begins on Thursday, the day before
        assert ds.count(t0=at + 1, t1=at) == 0
        for wrong, error in ((1.5, TypeError), ("2023-11-20", TypeError), (True, TypeError), (np.datetime64("NaT", "s"), ValueError), (pd.NaT, ValueError)):
            with pytest.raises(error):
                ds.count(t0=wrong)

        when = pd.Series(1, index=pd.DatetimeIndex(points.t.astype("datetime64[s]")))
        for every, rule in (("hour", "h"), ("day", "D"), ("week", "W-MON"), ("month", "MS"), ("year", "YS"), (7200, "2h"),
                            (datetime.timedelta(days=2), None)):
            h = ds.histogram(every=every)
            assert h.counts.sum() == N and h.counts[0] > 0 and h.counts[-1] > 0, every
            if rule is not None:
                want = when.resample(rule, closed="left", label="left").sum()
                assert np.array_equal(h.edges[:-1], want.index.to_numpy()) and np.array_equal(h.counts, want.to_numpy()), every
        h = ds.histogram(every="hour", t0=moment, t1=moment + datetime.timedelta(hours=2))
        assert h.edges[0] == np.datetime64("2023-11-20T03") and h.edges.size == 4 and h.counts.sum() == ds.count(t0=moment, t1=second + 7200)
        assert ds.histogram(every="hour", t0=second + 10, t1=second).counts.sum() == 0
        assert ds.histogram(every="day", t0=0, t1=5).counts.sum() == 0 == ds.histogram(every="day", t0=2 ** 40).counts.sum()
        with pytest.raises(ValueError, match="28,8.. bins"):
            ds.histogram(every=60)

        # Edges just before and after a full second: a bin begins with the first second that isn't before its edge.
        around = [at - 0.5, at + 0.5, at + 60.5]
        want = [on, int((points.t == at + 60).sum())]
        for edges in ([datetime.datetime.fromtimestamp(t, utc) for t in around], [np.datetime64(int(t * 1000), "ms") for t in around],
                      pd.to_datetime(around, unit="s"), [at, at + 1, at + 61]):
            assert ds.histogram(edges=edges).counts.tolist() == want, edges
        every = np.sort(np.random.default_rng(3).choice(np.arange(FIRST, FIRST + 20 * 86400), 200, replace=False))
        want = np.diff(np.searchsorted(np.sort(points.t), every))
        for edges in (every, every.astype(">i8"), every.astype(np.uint64), every.astype(">u8"), every.astype(np.uint32),
                      np.repeat(every, 3)[::3], every[::-1].copy()[::-1], list(every)):
            assert np.array_equal(ds.histogram(edges=edges).counts, want)
        assert ds.histogram(edges=np.array([0, 2 ** 64 - 1], dtype=np.uint64)).counts.tolist() == [N]
        with pytest.raises(gt.GpstilesError):  # both are later than any time there is
            ds.histogram(edges=np.array([2 ** 63, 2 ** 63 + 1], dtype=np.uint64))
        for some in (every, every.astype("datetime64[s]")):
            with pytest.raises(ValueError, match="masked"):
                ds.histogram(edges=np.ma.masked_array(some, np.arange(200) == 7))
            assert np.array_equal(ds.histogram(edges=np.ma.masked_array(some, False)).counts, want)
        day = np.datetime64("2023-11-20")  # a day is its first second, also at the end
        assert ds.count(t1=day) == (points.t <= 1700438400).sum() == ds.count(t1=1700438400) < ds.count(t1=1700438400 + 86399)


def test_rows_in_other_programs_hands(points: Points) -> None:
    """catches: columns whose type, name or order depends on the way they are read, times that lose their zone, or batches that
    leave rows out (step 44)"""
    pa, pd, duckdb = pytest.importorskip("pyarrow"), pytest.importorskip("pandas"), pytest.importorskip("duckdb")
    x0, x1, y0, y1 = (int(f(c)) for c in (points.x[:9], points.y[:9]) for f in (np.min, np.max))
    (w, e), (s, n) = _middle(np.array([x0, x1]), np.array([y1, y0]))
    m = points.inside({"bbox": 1, "units": (x0, y1, x1, y0)})
    with gt.open(points.path) as ds:
        rows = ds.rows((w, s, e, n), columns=("geometry", "row", "time", "lat", "lon", "x", "y"))
        assert rows.columns == ("lon", "lat", "time", "x", "y", "row", "geometry") and repr(rows).startswith(f"Rows({m.sum():,} points: lon")
        streamed, table = pa.table(rows), rows.to_arrow(threads=3)
        table.validate(full=True)
        assert streamed.equals(table) and streamed.schema.equals(table.schema, check_metadata=True) and len(table) == m.sum() > 100_000
        assert table.schema.field("time").type == pa.timestamp("s", tz="UTC") and table.schema.field("time").metadata == {b"gpstiles:time_step": b"60"}
        got = rows.to_numpy()
        assert np.array_equal(got["geometry"], np.column_stack((got["lon"], got["lat"])))
        batches = list(rows)
        assert len(batches) > 2 and all(list(b) == list(rows.columns) and b["time"].dtype == "datetime64[s]" for b in batches)
        for c in rows.columns:
            assert np.array_equal(np.concatenate([b[c] for b in batches]), got[c]), c
            if c != "geometry":
                assert np.array_equal(table[c].to_numpy(), got[c]), c

        plain = ds.rows((w, s, e, n))
        assert plain.columns == ("lon", "lat", "time")
        frame = plain.to_pandas()
        assert list(frame) == ["lon", "lat", "time"] and str(frame["time"].dtype) == "datetime64[s, UTC]"
        assert np.array_equal(np.sort(frame["time"].astype("int64")), np.sort(points.t[m]))
        said = duckdb.sql("SELECT count(*), min(lon), max(lat), sum(epoch(time)::HUGEINT) FROM plain").fetchall()[0]
        assert said == (m.sum(), points.lon[m].min(), points.lat[m].max(), points.t[m].sum())
        assert duckdb.sql("SELECT count(*) FROM (FROM plain LIMIT 5)").fetchall() == [(5,)]
        with duckdb.connect() as con:  # as in the README: hours in UTC, wherever the session is
            con.execute("SET timezone = 'Asia/Kolkata'")
            hours = con.sql("SELECT date_trunc('hour', time AT TIME ZONE 'UTC') AS hour, count(*) FROM plain GROUP BY hour ORDER BY hour").fetchall()
        h = ds.histogram((w, s, e, n), every="hour")
        assert hours == [(t.item(), c) for t, c in zip(h.edges, h.counts.tolist()) if c]

        # No batch holds more memory than its rows need, whether it fills its room, most of it or little.
        for capacity in (500, 3000, 65536):
            first = 0
            for at, part in plain._read(plain._open()[0], capacity):
                assert all(a.base is None and a.nbytes == a.size * 8 for a in part.values()) and len({a.size for a in part.values()}) == 1
                assert first <= at and part["lon"].size <= capacity and np.array_equal(part["lon"], got["lon"][first:first + part["lon"].size])
                first += part["lon"].size
            assert first == m.sum(), capacity
        with pytest.raises(TypeError, match="to_pandas"):
            pd.DataFrame(plain)
        nothing = ds.rows((w, s, e, n), t1=0)
        assert len(nothing) == 0 == len(pa.table(nothing)) == len(nothing.to_arrow()) == len(nothing.to_pandas()) and list(nothing) == []
        assert nothing.to_numpy()["time"].dtype == "datetime64[s]"
        with pytest.raises(ValueError, match="pandas has no points"):
            rows.to_pandas()
        for wrong in ("lon", (), ("lon", "lon"), ("lon", "speed")):
            with pytest.raises(ValueError, match="columns are a choice of lon, lat, time"):
                ds.rows(columns=wrong)


def test_rows_in_polars_and_geopandas(points: Points) -> None:
    """catches: a type or a CRS that these two read as something else than PyArrow does: the README says that they take rows as
    they are (step 44)"""
    polars, geopandas = pytest.importorskip("polars"), pytest.importorskip("geopandas")
    with gt.open(points.path) as ds:
        got = ds.rows(t0=FIRST + 15 * 86400).to_numpy()
        assert got["lon"].size > 1000
        frame = polars.DataFrame(ds.rows(t0=FIRST + 15 * 86400))
        assert frame.columns == ["lon", "lat", "time"] and frame["time"].dtype.time_zone == "UTC"
        assert all(np.array_equal(frame[c].to_numpy(), got[c]) for c in ("lon", "lat"))
        assert np.array_equal(frame["time"].dt.epoch("s").to_numpy(), got["time"].astype(np.int64))
        places = geopandas.GeoDataFrame.from_arrow(ds.rows(t0=FIRST + 15 * 86400, columns=["time", "geometry"]))
        assert places.crs == "OGC:CRS84" and np.array_equal(places.geometry.x, got["lon"]) and np.array_equal(places.geometry.y, got["lat"])


def _open_files() -> int:
    return len(os.listdir("/dev/fd"))


def test_streams_that_nobody_reads(points: Points) -> None:
    """catches: a stream that is dropped, half read or read after the dataset was closed and that keeps the file open or brings
    Python down, above all when Python ends (step 44)"""
    pa = pytest.importorskip("pyarrow")
    before = _open_files()
    ds = gt.open(points.path)
    rows = ds.rows()
    dropped = [rows.__arrow_c_stream__() for _ in range(300)]
    half = [pa.RecordBatchReader.from_stream(rows) for _ in range(3)]
    batch = half[0].read_next_batch()
    one = next(iter(rows))
    late = iter(rows)
    first = len(next(late)["lon"])
    ds.close()
    with pytest.raises(gt.GpstilesError, match="is closed"):
        ds.count()
    assert half[1].read_all().num_rows == N and sum(len(b["lon"]) for b in late) == N - first < N  # open scans go on
    assert _open_files() > before
    del dropped, half, late
    assert _open_files() == before
    assert np.array_equal(batch.column("lon").to_numpy()[:first], one["lon"])  # a batch has its own memory

    code = """
        import sys
        import gpstiles as gt
        ds = gt.open(sys.argv[1])
        keep = [ds.rows().__arrow_c_stream__() for _ in range(3)]
        sys.keep = keep[1]
        keep.append(keep)
        loops = [iter(ds.rows()) for _ in range(3)]
        for loop in loops:
            next(loop)
        sys.loop = loops[1]
        print(ds.count())
    """
    p = subprocess.run([sys.executable, "-c", textwrap.dedent(code), points.path], capture_output=True, text=True, timeout=60)
    assert (p.returncode, p.stdout, p.stderr) == (0, f"{N}\n", "")


def test_ctrl_c_just_as_a_call_returns(points: Points, monkeypatch: pytest.MonkeyPatch) -> None:
    """catches: a file, a scan or a stream that the library has just opened and that nobody closes, or that is closed twice,
    because Ctrl-C comes before Python has noted down who has it (step 44)"""
    lib, open_now, files = _lib._library(), set(), _open_files()
    real = {name: getattr(lib, f"gpstiles_{name}") for name in ("open", "scan_open", "scan_fork", "close", "scan_close")}

    def opens(name: str) -> object:
        def call(*args: object) -> int:
            rc = real[name](*args)
            open_now.update(a._obj.value for a in args if isinstance(getattr(a, "_obj", None), _lib._Handle) and rc == 0)
            return rc
        return call

    def closes(name: str) -> object:
        def call(at: object) -> None:
            open_now.remove(at.value)
            real[name](at)
        return call

    for name in real:
        monkeypatch.setattr(lib, f"gpstiles_{name}", (closes if "close" in name else opens)(name))
    ask = _lib._call
    for at_call in range(1, 12):
        calls = []

        def interrupted(name: str, *args: object) -> int:
            rc = ask(name, *args)
            calls.append(name)
            if len(calls) == at_call:
                raise KeyboardInterrupt
            return rc

        monkeypatch.setattr(_lib, "_call", interrupted)
        ds = gt.open(points.path)
        try:
            rows = ds.rows(t1=FIRST + 86400)
            capsule = rows.__arrow_c_stream__()
            rows.to_numpy(threads=3)
            whole = True
        except KeyboardInterrupt:
            whole = False
        monkeypatch.setattr(_lib, "_call", ask)
        rows = capsule = None
        gc.collect()
        streamed = "scan_to_arrow" in calls  # its scan is closed by the library itself
        assert len(open_now) <= 1 + streamed, calls  # and the dataset, unless it was still being opened
        ds.close()
        assert len(open_now) == streamed and _open_files() == files, calls
        open_now.clear()
        if at_call == 4:
            assert calls == ["open", "get_info", "scan_open", "scan_to_arrow"]
    assert not whole and len(calls) >= 11 and _lib._streams == {}  # in the threads, too


def test_an_error_does_not_keep_the_file_open(points: Points, tmp_path: pathlib.Path) -> None:
    """catches: a file that stays open after close(), because the traceback of an error still has it (step 44)"""
    before, kept = _open_files(), []
    for ask in (lambda ds: ds.count((1, 0, 0, 1)), lambda ds: ds.histogram(edges=[5, 5]), lambda ds: ds.quantiles(2), lambda ds: list(ds.rows((1, 0, 0, 1))),
                lambda ds: ds.rows((1, 0, 0, 1)).to_numpy(), lambda ds: ds.rows((1, 0, 0, 1)).__arrow_c_stream__()):
        ds = gt.open(points.path)
        with pytest.raises(gt.GpstilesError) as e:
            ask(ds)
        kept.append((e, e.value))
        assert _open_files() > before
        ds.close()
        assert _open_files() == before


def test_threads_close_and_fork(points: Points) -> None:
    """catches: a file that is closed while another thread is reading it, or a child process that goes on with its parent's
    handles and locks (step 44)"""
    for _ in range(10):
        ds, answers, start = gt.open(points.path), [], threading.Barrier(9)

        def ask() -> None:
            start.wait()
            try:
                while True:
                    answers.append(ds.count())
                    answers.append(len(ds.rows(t1=FIRST + 86400, columns=["x"]).to_numpy(threads=2)["x"]) + N - few)
            except gt.GpstilesError as e:
                answers.append(str(e))

        few = int((points.t <= FIRST + 86400).sum())
        threads = [threading.Thread(target=ask) for _ in range(8)]
        for t in threads:
            t.start()
        start.wait()
        while len(answers) < 40:
            pass
        ds.close()
        for t in threads:
            t.join()
        assert set(answers) == {N, f"{points.path.resolve()} is closed"} and answers.count(N) >= 40

    before, ds = _open_files(), gt.open(points.path)
    used = ds._reader.file  # as if another thread were in the middle of a question
    ds.close()
    with pytest.raises(gt.GpstilesError, match="is closed"):
        ds.count()
    assert _open_files() > before and _lib._call("get_info", used, _lib.C.byref(_lib._Info(struct_size=_lib.C.sizeof(_lib._Info)))) == 0
    del used
    assert _open_files() == before

    code = """
        import gc, os, sys
        import gpstiles as gt
        from gpstiles import _lib
        lib, closed = _lib._library(), []
        def noted(f):
            return lambda at: (closed.append(at.value), f(at))
        lib.gpstiles_close, lib.gpstiles_scan_close = noted(lib.gpstiles_close), noted(lib.gpstiles_scan_close)
        ds = gt.open(sys.argv[1])
        rows = ds.rows(columns=["row"])
        n = ds.count()
        loop, stream = iter(rows), rows.__arrow_c_stream__()
        next(loop)
        assert ds._reader._lock.acquire()  # as if another thread were just opening it
        child = os.fork()
        if child == 0:
            del loop, stream  # what belongs to the parent is left alone: another thread might have been using it
            gc.collect()
            if closed or not (ds.count() == n == len(rows.to_numpy(threads=3)["row"])) or len(closed) != 4:
                os._exit(1)
            ds.close()
            os._exit(0 if len(closed) == 5 else 2)
        ds._reader._lock.release()
        assert os.waitpid(child, 0)[1] == 0 and ds.count() == n and not closed
        del loop, stream
        assert len(closed) == 1  # and the stream's own
        print(n)
    """
    p = subprocess.run([sys.executable, "-c", textwrap.dedent(code), points.path], capture_output=True, text=True, timeout=60)
    assert (p.returncode, p.stdout) == (0, f"{N}\n"), p.stderr


def test_ctrl_c_while_threads_read(points: Points) -> None:
    """catches: a scan that goes on after Ctrl-C, or one that is closed under the threads that still read it when somebody
    presses Ctrl-C again (step 44)"""
    code = """
        import concurrent.futures as cf, gc, os, signal, sys, threading, time
        import gpstiles as gt
        from gpstiles import _lib
        ds = gt.open(sys.argv[1])
        n = ds.count()
        files, lib = len(os.listdir("/dev/fd")), _lib._library()
        answer, cancel = _lib._Scan.next, lib.gpstiles_scan_cancel
        calls, ended, noticed, pressed, presses = [], [], 0, 0, 0
        cancelled, left, started, one_by_one = threading.Event(), threading.Event(), threading.Event(), threading.Lock()
        class Pool(cf.ThreadPoolExecutor):
            def map(self, *args):  # one that is only just being started when somebody presses Ctrl-C is nobody's: Python loses it
                results = super().map(*args)
                started.set()
                return results
        def press(times):  # until it is noticed: Python sleeps on if Ctrl-C comes just before its main thread falls asleep
            global pressed
            pressed = max(pressed, times)
            while noticed < times:
                signal.pthread_kill(threading.main_thread().ident, signal.SIGINT)
                time.sleep(0.01)
        def ctrl_c(*_):  # no more often than was asked for: none comes too late, when nobody expects it any more
            global noticed
            if noticed < pressed:
                noticed += 1
                raise KeyboardInterrupt
        def read(scan, batch):
            with one_by_one:
                calls.append(1)
                at = len(calls)
            if presses and at == 6:
                started.wait(20)
                press(1)
            if presses and at >= 6:  # from now on the disk is so slow that only cancelling helps
                if not cancelled.wait(20):
                    print("nobody cancels", flush=True)
                    os._exit(1)
                if presses == 3:
                    press(3)  # now the one who waits for these threads goes away
                    if not left.wait(20):
                        print("nobody leaves", flush=True)
                        os._exit(1)
            rc = answer(scan, batch)  # here the handle must still be there
            ended.append(1)
            return rc
        def cancels(at):
            cancel(at)
            cancelled.set()
            if presses > 1:
                press(2)
        signal.signal(signal.SIGINT, ctrl_c)
        _lib._Scan.next, lib.gpstiles_scan_cancel, cf.ThreadPoolExecutor = read, cancels, Pool
        assert len(ds.rows().to_numpy(threads=4)["lon"]) == n and len(calls) > 12
        for presses in (1, 2, 3):
            noticed = pressed = 0
            for e in (cancelled, left, started):
                e.clear()
            del calls[:], ended[:]
            try:
                ds.rows().to_numpy(threads=4)
                print("not interrupted")
            except KeyboardInterrupt:
                left.set()
            for t in threading.enumerate():
                if t is not threading.current_thread():
                    t.join(20)
            assert noticed == presses and len(calls) <= 5 + 4 and len(ended) < 9, (presses, noticed, len(calls), len(ended))
        presses = 0
        sys.last_exc = sys.last_value = None
        gc.collect()
        assert len(ds.rows().to_numpy(threads=4)["lon"]) == n and len(os.listdir("/dev/fd")) == files
        print(n)
    """
    p = subprocess.run([sys.executable, "-c", textwrap.dedent(code), points.path], capture_output=True, text=True, timeout=60)
    assert (p.returncode, p.stdout, p.stderr) == (0, f"{N}\n", "")


def test_segments_and_files_that_change(points: Points, tmp_path: pathlib.Path) -> None:
    """catches: an open dataset whose answers change when the file does, also in a child process, or a .gpsm that Python can't
    ask (step 44)"""
    slot = 65536 * 60  # a segment has its place in one of these
    more = Points(tmp_path, seed=2, first=(FIRST // slot + 1) * slot + 86400)
    both = tmp_path / "both.gpsm"
    _cli("manifest", "add", both, points.segment(tmp_path))
    with gt.open(both) as old:
        assert old.count() == N
        _cli("manifest", "add", both, more.segment(tmp_path))
        assert old.count() == N == len(old.rows().to_numpy()["lon"]) and old.info().segments == 1
        with gt.open(both) as new:
            i = new.info()
            assert (i.points, i.segments) == (2 * N, 2) and i.generation > old.info().generation and i.fingerprint != old.info().fingerprint
            t = np.concatenate((points.given, more.given)) // 60 * 60
            got = new.rows(columns=("time", "row")).to_numpy(threads=4)
            assert np.array_equal(np.sort(got["time"].astype(np.int64)), np.sort(t)) and np.array_equal(got["row"], np.arange(2 * N))
            assert new.quantiles(0.75).astype(np.int64) == np.sort(t)[int(1.5 * N) - 1]
            h = new.histogram(every="month")
            assert h.counts.sum() == 2 * N and h.counts[0] == (t < 1701388800).sum() and h.edges[1] == np.datetime64("2023-12-01")
        with pytest.raises(gt.SnapshotChanged, match="no longer the file"):  # the file on disk isn't the one that answers
            old.verify()

    copy = tmp_path / "copy.gpt2"
    shutil.copy(points.path, copy)
    with gt.open(copy) as ds:
        assert ds.count() == N and "ok" in ds.verify().lower()
        os.utime(copy, (1, 1))  # another date, or a new file: still the same data
        assert ds.count() == N and "ok" in ds.verify().lower()
        shutil.copy(points.path, tmp_path / "again.gpt2")
        os.replace(tmp_path / "again.gpt2", copy)
        assert ds.count() == N and "ok" in ds.verify().lower()
        copy.unlink()
        with pytest.raises(gt.SnapshotChanged, match="isn't there any more"):
            ds.verify()
        assert ds.count() == N == len(ds.rows().to_numpy()["lon"])

    code = """
        import os, pathlib, sys
        import gpstiles as gt
        from gpstiles import _lib
        live, other = map(pathlib.Path, sys.argv[1:])
        ds = gt.open(live)
        n, loop = ds.count(), iter(ds.rows())
        next(loop)
        def child(ask, says):
            pid = os.fork()
            if pid == 0:
                try:
                    os._exit(0 if ask() == says else 1)
                except gt.GpstilesError as e:
                    os._exit(0 if says in f"{type(e).__name__}: {e}" else 2)
            return os.waitpid(pid, 0)[1]
        assert child(ds.count, n) == 0
        assert child(lambda: next(loop), "belongs to the parent process") == 0
        capsule = ds.rows().__arrow_c_stream__()
        stream, = _lib._streams.values()
        def released():
            global capsule
            del capsule
            return not stream.release
        assert child(released, False) == 0 and released()  # by the parent alone
        os.utime(live, (1, 1))
        assert child(ds.count, n) == 0 == child(lambda: child(ds.count, n), 0)
        assert child(lambda: "ok" in ds.verify().lower(), True) == 0
        os.replace(other, live)
        assert child(ds.count, "SnapshotChanged") == 0 == child(ds.verify, "SnapshotChanged") == child(lambda: child(ds.count, "SnapshotChanged"), 0)
        os.remove(live)
        assert child(ds.count, "SnapshotChanged") == 0 == child(ds.verify, "SnapshotChanged")
        assert ds.count() == n == sum(len(b["lon"]) for b in ds.rows())
        print(sum(len(b["lon"]) for b in loop) < n)
    """
    live, other = tmp_path / "live.gpt2", tmp_path / "other.gpt2"
    live.write_bytes(points.path.read_bytes())
    other.write_bytes(more.path.read_bytes())
    p = subprocess.run([sys.executable, "-c", textwrap.dedent(code), live, other], capture_output=True, text=True, timeout=60)
    assert (p.returncode, p.stdout) == (0, "True\n"), p.stderr


def test_effort_lets_a_polygon_do_more(tmp_path: pathlib.Path) -> None:
    """catches: a polygon that needs too much work and gets a part of its points, or `effort` that doesn't reach the library
    (step 44)"""
    r = np.random.default_rng(5)
    n, teeth = 800_000, 30
    cx = np.linspace(1_000_000_000, 1_900_000_000, 2 * teeth).astype(np.int64)
    cy = np.where(np.arange(2 * teeth) % 2, 1_200_000_000, 2_000_000_000)
    ring = np.append(cx, [cx[-1], cx[0]]), np.append(cy, [2_100_000_000, 2_100_000_000])
    side, along = r.integers(0, 2 * teeth - 1, n), r.uniform(0, 1, n)  # nearly every point is close to a side
    x = (cx[side] + along * (cx[side + 1] - cx[side])).astype(np.int64) + r.integers(-9, 10, n)
    y = (cy[side] + along * (cy[side + 1] - cy[side])).astype(np.int64) + r.integers(-9, 10, n)
    lon, lat = _middle(x, y)
    place = np.column_stack(_middle(*ring))
    want = int(_in_ring(x, y, ring).sum())
    with gt.from_numpy(lon, lat, time=np.arange(n), time_step=60, out=tmp_path / "comb.gpt2") as ds:
        for ask in (lambda **k: ds.count(poly=place, **k), lambda **k: len(ds.rows(poly=place, **k).to_numpy()["lon"]),
                    lambda **k: ds.histogram(poly=place, every="day", **k).counts.sum()):
            with pytest.raises(gt.LimitError, match="polygon .* a higher effort allows more"):
                ask()
            assert ask(effort=100) == want
        assert n // 4 < want < n * 3 // 4


def test_a_file_can_keep_the_seconds(tmp_path: pathlib.Path) -> None:
    """catches: `seconds` that doesn't reach the program from one of the functions that make files, so that times are rounded, or a window that ends
    in the middle of a time step takes all of it (step 49)"""
    pa = pytest.importorskip("pyarrow")
    r = np.random.default_rng(49)
    n = 20_000
    x, y = r.integers(0, 2 ** 32, n), r.integers(2 ** 30, 3 * 2 ** 30, n)
    lon, lat = _middle(x, y)
    t = FIRST + r.integers(0, 5 * 86400, n)
    table = pa.table({"lon": lon, "lat": lat, "time": t})
    pts = tmp_path / "given.pts"
    raw = np.rec.fromarrays([lon, lat, t], dtype=[("lon", "<f8"), ("lat", "<f8"), ("t", "<i8")])
    (tmp_path / "given.bin").write_bytes(raw.tobytes())
    _cli("import", "--raw", 24, "-o", pts, tmp_path / "given.bin")
    made = [lambda **k: gt.from_numpy(lon, lat, time=t, **k), lambda **k: gt.from_arrow(table, time="time", **k), lambda **k: gt.build(pts, **k)]
    for i, make in enumerate(made):
        with make(time_step=3600, seconds=True, out=tmp_path / f"exact-{i}.gpt2") as ds:
            about = ds.info()
            assert (about.time_min, about.time_max, about.time_step) == (t.min(), t.max(), 1)
            rows = ds.rows(columns=["x", "y", "time"]).to_numpy()
            assert sorted(zip(rows["x"].tolist(), rows["y"].tolist(), rows["time"].astype("datetime64[s]").astype(np.int64).tolist())) == sorted(
                zip(x.tolist(), y.tolist(), t.tolist()))
            for t0, t1 in np.sort(r.integers(t.min(), t.max(), (20, 2))).tolist():
                assert ds.count(t0=t0, t1=t1) == ((t >= t0) & (t <= t1)).sum()
            assert int(ds.quantiles(0.5).astype("datetime64[s]").astype(np.int64)) == np.sort(t)[n // 2 - 1]
    with gt.from_numpy(lon, lat, time=t, time_step=3600, out=tmp_path / "steps.gpt2") as ds:
        assert ds.info().time_step == 3600
    with pytest.raises(ValueError, match="needs the points' times"):
        gt.from_numpy(lon, lat, seconds=True)


def test_refusals_say_why(points: Points, tmp_path: pathlib.Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """catches: a wrong question that gets an answer, or an error that doesn't tell what to do (step 44)"""
    ring = [(0, 0), (1, 0), (1, 1)]
    with gt.open(points.path) as ds:
        for error, says, ask in (
                (ValueError, "bbox or poly, not both", lambda: ds.count((0, 0, 1, 1), poly=ring)),
                (ValueError, "4-tuple", lambda: ds.count((0, 0, 1))),
                (ValueError, "longitude without a latitude", lambda: ds.count(poly=[1, 2, 3])),
                (ValueError, "more than 64 corners", lambda: ds.count(poly=[(0, 0)] * 66)),
                (ValueError, "effort is 0 to 1000", lambda: ds.count(poly=ring, effort=1001)),
                (ValueError, "either every or edges", lambda: ds.histogram()),
                (ValueError, "'hour', 'day'", lambda: ds.histogram(every="minute")),
                (ValueError, "whole number of seconds", lambda: ds.histogram(every=0)),
                (ValueError, "whole number of seconds", lambda: ds.histogram(every=1.5)),
                (ValueError, "whole number of seconds", lambda: ds.histogram(every=datetime.timedelta(milliseconds=90_500.5))),
                (ValueError, "2 to 4,097", lambda: ds.histogram(edges=[1])),
                (ValueError, "up to 256", lambda: ds.quantiles([])),
                (ValueError, "no such tile: 3/8/0", lambda: ds.tile(3, 8, 0)),
                (gt.GpstilesError, "each later than|ascend|later", lambda: ds.histogram(edges=[5, 5])),
                (gt.GpstilesError, "0 to 1|between 0 and 1", lambda: ds.quantiles(1.5)),
                (gt.GpstilesError, "west", lambda: ds.count((1, 0, 0, 1))),
                (gt.GpstilesError, "box", lambda: ds.count((float("nan"), 0, 1, 1))),
                (gt.GpstilesError, "cross", lambda: ds.count(poly=[(0, 0), (1, 1), (1, 0), (0, 1)]))):
            with pytest.raises(error, match=says) as e:
                ask()
            assert str(e.value), says

    with pytest.raises(FileNotFoundError):
        gt.open(tmp_path / "none.gpt2")
    gone = tmp_path / "gone.gpt2"
    gone.write_bytes(points.path.read_bytes())
    ds = gt.open(gone)
    gone.unlink()
    with pytest.raises(FileNotFoundError, match="gone.gpt2"):  # it is opened at the first question
        ds.count()
    bad = bytearray(points.path.read_bytes())
    bad[len(bad) // 2] ^= 1
    gone.write_bytes(bad)
    with gt.open(gone) as ds:
        for _ in range(2):  # once it is known to be damaged, it answers nothing more
            with pytest.raises(gt.GpstilesError, match="damaged"):
                ds.rows(columns=("lon", "lat", "time")).to_numpy(threads=3)
        stream_of = ds.rows().__arrow_c_stream__  # the text of an error reaches the reader of a stream, too
        pa = pytest.importorskip("pyarrow")
        with pytest.raises((gt.GpstilesError, OSError, pa.ArrowException), match="damaged"):
            pa.RecordBatchReader._import_from_c_capsule(stream_of()).read_all()

    class Old:  # a library of step 43
        gpstiles_abi_version = staticmethod(lambda: 1)

    monkeypatch.setattr(_lib, "_loaded", None)
    monkeypatch.setattr(_lib.C, "CDLL", lambda path: Old())
    with pytest.raises(gt.GpstilesError, match="older than this package"):
        gt.open(points.path).count()
    monkeypatch.undo()

    plain = gt.from_numpy(points.lon[:100], points.lat[:100], out=tmp_path / "plain.gpt2")
    with plain as ds:
        i = ds.info()
        assert (i.time_min, i.time_max, i.time_step) == (None, None, None) and ds.rows().columns == ("lon", "lat") and ds.count() == 100
        for ask in (lambda: ds.count(t0=1), lambda: ds.histogram(every="day"), lambda: ds.histogram(edges=[1, 2]),
                    lambda: ds.quantiles(0.5), lambda: ds.rows(columns=("time",)), lambda: ds.rows(t1=5).to_numpy()):
            with pytest.raises(gt.GpstilesError, match="no times"):
                ask()
    v1 = gt.from_numpy(points.lon[:100], points.lat[:100], out=tmp_path / "old.gpt", fmt="v1")
    with v1 as ds, pytest.raises(gt.GpstilesError, match="version 1|\\.gpt2"):
        ds.count()


def test_a_package_in_the_repo_finds_what_make_has_built(tmp_path: pathlib.Path) -> None:
    """catches: `pip install -e python` giving a package without its library, or one that takes a build folder that isn't ours
    (step 44)"""
    package = tmp_path / "python" / "src" / "gpstiles"
    package.mkdir(parents=True)
    for file in pathlib.Path(gt.__file__).parent.glob("*.py"):
        (package / file.name).write_bytes(file.read_bytes())
    name = "libgpstiles.1.dylib" if sys.platform == "darwin" else "libgpstiles.so.1"
    (tmp_path / "build" / "lib").mkdir(parents=True)
    (tmp_path / "build" / "lib" / name).write_bytes(_lib.find_library().read_bytes())
    (tmp_path / "build" / "gpstiles").write_bytes(find_binary().read_bytes())
    (tmp_path / "build" / "gpstiles").chmod(0o755)
    code = "from gpstiles import _binary, _lib; print(_binary.find_binary()); print(_lib.find_library())"
    env = {k: v for k, v in os.environ.items() if k not in ("GPSTILES_BIN", "GPSTILES_LIB")} | {"PYTHONPATH": str(tmp_path / "python" / "src")}

    def ask() -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, env=env, cwd=tmp_path / "build" / "lib", timeout=60)

    assert "not found inside package" in ask().stderr
    (tmp_path / "include").mkdir()
    (tmp_path / "include" / "gpstiles.h").write_text("")
    build = (tmp_path / "build").resolve()
    assert ask().stdout.splitlines() == [str(build / "gpstiles"), str(build / "lib" / name)]


def test_a_package_near_the_root(monkeypatch: pytest.MonkeyPatch) -> None:
    """catches: an IndexError in place of what to do, for a package without its files in a folder like /opt/gpstiles (step 44)"""
    monkeypatch.setattr(_binary, "__file__", "/opt/gpstiles/_binary.py")
    monkeypatch.setattr(_lib, "__file__", "/opt/gpstiles/_lib.py")
    for variable, find in (("GPSTILES_BIN", _binary.find_binary), ("GPSTILES_LIB", _lib.find_library)):
        monkeypatch.delenv(variable, raising=False)
        with pytest.raises(gt.GpstilesError, match="not found inside package"):
            find()

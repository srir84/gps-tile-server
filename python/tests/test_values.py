"""Tests of points that have values: numbers and names beside their place and time (step 50), and of their tracks (step 51). The right answers
are worked out here from the rows that went into the files, in whole numbers and with Python's fractions."""
from __future__ import annotations

import csv
import datetime
from decimal import ROUND_HALF_UP, Decimal
from fractions import Fraction
import io
import pathlib
import subprocess

import numpy as np
import pytest

import gpstiles as gt
from gpstiles import _ingest
from gpstiles._binary import find_binary

N = 40_000
FIRST = 1_700_000_040
WORLD = 2.0 ** 32
NAMES = ["Cargo", "Tanker", "a, b", "50% off;", "Fähre", "x:y", "0..5", "any", 'say "hi"', " ", "&zone=+#", None]


def _middle(x: np.ndarray, y: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Longitude and latitude of the middle of a world unit: importing them gives the same unit again."""
    return (np.asarray(x) + 0.5) / WORLD * 360.0 - 180.0, np.degrees(np.arctan(np.sinh(np.pi * (1.0 - 2.0 * (np.asarray(y) + 0.5) / WORLD))))


class Ships:
    """Points around two places over three days. Speeds are given in thousandths and kept in tenths, from 0 to 102.2; depths are whole, from
    -500 to 500. `speed` and `depth` are in units, and -1 stands for none in `kind`."""

    def __init__(self, seed: int = 50) -> None:
        r = np.random.default_rng(seed)
        spread = np.array([2 ** 14, 2 ** 26])[r.integers(0, 2, N)]
        self.x = (2_200_000_000 + r.normal(0, 1, N) * spread).astype(np.int64)
        self.y = (1_500_000_000 + r.normal(0, 1, N) * spread).astype(np.int64)
        self.t = FIRST + r.integers(0, 3 * 86400, N)
        self.lon, self.lat = _middle(self.x, self.y)
        self.thousandths = np.where(r.random(N) < 0.1, r.integers(-3000, 110_000, N), r.integers(0, 12, N) * 1000 + r.integers(0, 4, N) * 50)
        self.no_speed, self.no_depth = r.random(N) < 0.1, r.random(N) < 0.2
        tenths = (np.abs(self.thousandths) + 50) // 100 * np.sign(self.thousandths)  # half a unit goes away from zero
        self.has_speed = ~self.no_speed & (tenths >= 0) & (tenths <= 1022)
        self.speed = np.where(self.has_speed, tenths, 0)
        self.fathoms = r.integers(-600, 600, N)
        self.has_depth = ~self.no_depth & (np.abs(self.fathoms) <= 500)
        self.depth = np.where(self.has_depth, self.fathoms, 0)
        self.kind = r.choice(len(NAMES), N, p=[0.3, 0.2, 0.1, *[0.05] * 8, 0.0])
        self.kind[r.random(N) < 0.1] = len(NAMES) - 1

    def speeds(self) -> np.ndarray:
        return np.where(self.no_speed, np.nan, self.thousandths / 1000)

    def depths(self) -> np.ma.MaskedArray:
        return np.ma.MaskedArray(self.fathoms, mask=self.no_depth)

    def kinds(self) -> np.ndarray:
        return np.array(NAMES, dtype=object)[self.kind]

    def values(self) -> dict:
        return {"speed": gt.Number(self.speeds(), decimals=1, low=0, high=102.2), "kind": gt.Category(self.kinds()),
                "depth": gt.Number(self.depths(), low=-500, high=500)}

    def file(self, path: pathlib.Path, **more: object) -> pathlib.Path:
        gt.from_numpy(self.lon, self.lat, time=self.t, values=self.values(), out=path, **more).close()
        return path

    def question(self, r: np.random.Generator, place: bool = True) -> tuple[dict, np.ndarray]:
        """Arguments for a question, and which points they mean."""
        ask, m = {}, np.ones(N, dtype=bool)
        if place and r.integers(3):
            i, half = int(r.integers(N)), int(2 ** r.uniform(14, 28))
            x0, x1, y0, y1 = int(self.x[i]) - half, int(self.x[i]) + half, int(self.y[i]) - half, int(self.y[i]) + half
            (w, e), (s, n) = _middle(np.array([x0, x1]), np.array([y1, y0]))
            ask["bbox"] = (w, s, e, n)
            m &= (self.x >= x0) & (self.x <= x1) & (self.y >= y0) & (self.y <= y1)
        if r.integers(2):
            a, b = np.sort(FIRST + r.integers(-3600, 3 * 86400 + 3600, 2)).tolist()
            ask |= {"t0": a, "t1": b}
            m &= (self.t >= a) & (self.t <= b)
        where = {}
        for column in r.permutation(["speed", "kind", "depth"])[: r.integers(1, 4)].tolist():
            meets = np.zeros(N, dtype=bool)
            some: list = []
            for _ in range(r.integers(1, 4)):
                if r.integers(6) == 0:
                    some.append(None)
                    meets |= self.kind == len(NAMES) - 1 if column == "kind" else ~(self.has_speed if column == "speed" else self.has_depth)
                elif column == "kind":
                    k = int(r.integers(len(NAMES) - 1))
                    some.append(NAMES[k])
                    meets |= self.kind == k
                else:
                    has, units, ten = (self.has_speed, self.speed, 10) if column == "speed" else (self.has_depth, self.depth, 1)
                    low, high = np.sort(r.integers(-20, 140, 2) if column == "speed" else r.integers(-550, 550, 2)).tolist()
                    low, high = (end if r.integers(4) else None for end in (low, high))
                    ends = tuple(end if end is None else Decimal(end) / ten if r.integers(2) else end / ten for end in (low, high))
                    if low is not None and r.integers(3) == 0:
                        some.append(ends[0])
                        meets |= has & (units == low)
                    else:
                        some.append(ends)
                        meets |= has & (units >= (-10 ** 9 if low is None else low)) & (units <= (10 ** 9 if high is None else high))
            where[column] = some if len(some) > 1 or r.integers(2) else some[0]
            m &= meets
        ask["where"] = where
        return ask, m

    def told(self, m: np.ndarray, of: str) -> tuple:
        """Points, those with a number, and the sum, average, least and most as the nearest floats."""
        has, units, ten = (self.has_speed, self.speed, 10) if of == "speed" else (self.has_depth, self.depth, 1)
        got = units[m & has]
        if got.size == 0:
            return int(m.sum()), 0, 0, None, None, None
        total = int(got.sum())
        return int(m.sum()), got.size, total / ten, total / (ten * got.size), int(got.min()) / ten, int(got.max()) / ten


@pytest.fixture(scope="module")
def ships() -> Ships:
    return Ships()


@pytest.fixture(scope="module")
def file(ships: Ships, tmp_path_factory: pytest.TempPathFactory) -> pathlib.Path:
    return ships.file(tmp_path_factory.mktemp("values") / "ships.gpt2", seconds=True, by_time=True, time_step=60)


def _same(got: gt.Measure, want: tuple) -> None:
    numbers = [None if isinstance(v, float) and v != v else v for v in got[1:7]]
    assert got.different is None and numbers == list(want) and all(type(v) in (int, float, type(None)) for v in numbers), (got, want)


def _group(m: gt.Measure, i: int) -> gt.Measure:
    return gt.Measure(None, *(a[i].item() for a in m[1:7]))


def test_answers_about_values(ships: Ships, file: pathlib.Path) -> None:
    """catches: a condition that says something else than its dict, like a name taken for a range or a tuple for a list; the sum of one group given
    to the next name; an average rounded twice; a cell in the wrong row (step 50)"""
    r = np.random.default_rng(5)
    with gt.open(file) as ds:
        assert list(ds.columns) == ["speed", "kind", "depth"]
        assert ds.columns["speed"] == gt.Column("speed", 1, 0.0, 102.2, None, 0) and ds.columns["depth"] == gt.Column("depth", 0, -500, 500, None, -500)
        assert ds.columns["kind"].names == tuple(sorted(NAMES[:-1], key=str.encode)) and ds.columns["kind"].decimals is None
        for turn in range(120):
            ask, m = ships.question(r)
            bbox, more = ask.get("bbox"), {k: v for k, v in ask.items() if k != "bbox"}
            of = ("speed", "depth")[turn % 2]
            assert ds.count(bbox, **more) == m.sum(), ask
            _same(ds.measure(bbox, of=of, **more), ships.told(m, of))
            by = ds.measure(bbox, of=of, by="kind", **more)
            there = [name for name in [*ds.columns["kind"].names, None] if (m & (ships.kind == NAMES.index(name))).any()]
            assert by.group.tolist() == there
            for i, name in enumerate(there):
                _same(_group(by, i), ships.told(m & (ships.kind == NAMES.index(name)), of))
            only = ds.measure(bbox, by="kind", **more)
            assert (only.points == by.points).all() and only[2:] == (None,) * 6
            step = int(r.choice([3600, 5000, 86400]))
            along = ds.measure(bbox, of=of, every=step if turn % 3 else datetime.timedelta(seconds=step), **more)
            begin = more.get("t0", int(ships.t.min()) // step * step)
            last = min(more.get("t1", 2 ** 40), int(ships.t.max()))
            assert along.group[0] == np.datetime64(begin, "s") and along.group.size == max(0, last - begin) // step + 1, (ask, along.group[:3])
            for i in r.integers(0, along.group.size, 5):
                at = begin + int(i) * step
                _same(_group(along, i), ships.told(m & (ships.t >= at) & (ships.t < at + step), of))
        for t1 in (int(ships.t.max()) + 10 ** 9, int(ships.t.max()) - 5000, int(ships.t.min()) + 7, -2 ** 40):  # without a beginning
            along, begin = ds.measure(every=5000, t1=t1), int(ships.t.min()) // 5000 * 5000
            assert along.group[0] == np.datetime64(begin, "s") and along.points.tolist() == np.bincount((ships.t[ships.t <= t1] - begin) // 5000, minlength=1).tolist(), t1
        for turn in range(40):
            ask, m = ships.question(r, place=False)
            z, i = int(r.integers(2, 14)), int(r.integers(N))
            x, y = int(ships.x[i]) >> 32 - z, int(ships.y[i]) >> 32 - z
            m &= (ships.x >> 32 - z == x) & (ships.y >> 32 - z == y)
            cell = (ships.y >> 24 - z & 255) * 256 + (ships.x >> 24 - z & 255)
            assert (ds.tile(z, x, y, **ask).ravel() == np.bincount(cell[m], minlength=65536)).all()
            of, has, units, ten = (("speed", ships.has_speed, ships.speed, 10), ("depth", ships.has_depth, ships.depth, 1))[turn % 2]
            n, total = (np.bincount(cell[m & has], minlength=65536, weights=w).astype(np.int64) for w in (None, units[m & has]))
            got = ds.tile(z, x, y, of=of, **ask)
            assert (got.with_value.ravel() == n).all() and (got.sum.ravel() == (total / 10 if ten == 10 else total)).all()
            assert got.sum.dtype == (np.float64 if ten == 10 else np.int64)
            assert np.array_equal(got.avg.ravel(), [s / (k * ten) if k else np.nan for s, k in zip(total.tolist(), n.tolist())], equal_nan=True)


def test_rows_with_values_in_other_programs_hands(ships: Ships, file: pathlib.Path) -> None:
    """catches: the value of one column under the name of another, a point without a value that becomes a zero or the last name, types that
    depend on the way rows are read, or rows that don't meet the conditions (step 50)"""
    pa, pd = pytest.importorskip("pyarrow"), pytest.importorskip("pandas")
    r = np.random.default_rng(6)
    names = sorted(NAMES[:-1], key=str.encode)
    with gt.open(file) as ds:
        assert ds.rows().columns == ("lon", "lat", "time")
        for turn in range(12):
            ask, m = ships.question(r)
            bbox = ask.pop("bbox", None)
            rows = ds.rows(bbox, columns=["kind", "x", "depth", "time", "speed", "y"], **ask)
            assert rows.columns == ("time", "x", "y", "speed", "kind", "depth") and len(rows) == m.sum()
            at = np.flatnonzero(m)
            want = sorted((int(ships.t[i]), int(ships.x[i]), int(ships.y[i]), ships.speed[i] / 10 if ships.has_speed[i] else -1.0, str(NAMES[ships.kind[i]]),
                           int(ships.depth[i]) if ships.has_depth[i] else -999) for i in at)
            got = rows.to_numpy(threads=1 + turn % 3)
            assert (got["speed"].dtype, got["kind"].dtype, got["depth"].dtype) == (np.float64, object, np.float64)
            assert sorted(zip(got["time"].astype(np.int64).tolist(), got["x"].tolist(), got["y"].tolist(), np.nan_to_num(got["speed"], nan=-1.0).tolist(),
                              map(str, got["kind"]), np.nan_to_num(got["depth"], nan=-999).tolist())) == want
            table, stream = rows.to_arrow(), pa.table(rows)
            assert table.schema.equals(stream.schema, check_metadata=True) and table.schema.field("speed").nullable and not table.schema.field("x").nullable
            assert table.schema.types[3:] == [pa.float64(), pa.dictionary(pa.int32(), pa.string()), pa.int64()]
            order = [("time", "ascending"), ("x", "ascending"), ("y", "ascending"), ("speed", "ascending"), ("depth", "ascending")]
            assert table.sort_by(order).to_pydict() == stream.sort_by(order).to_pydict()
            assert sorted(zip(*(table[c].cast(pa.int64()).to_pylist() if c == "time" else table[c].fill_null(none).to_pylist() if none else table[c].to_pylist()
                                for c, none in (("time", None), ("x", None), ("y", None), ("speed", -1.0))),
                              (str(v) for v in table["kind"].to_pylist()), table["depth"].fill_null(-999).to_pylist())) == want
            frame = rows.to_pandas()
            assert frame["kind"].cat.categories.tolist() == names and frame["kind"].isna().sum() == sum(row[4] == "None" for row in want)
            assert sorted(frame["kind"].astype(object).where(frame["kind"].notna(), "None")) == sorted(row[4] for row in want)
            part = ds.rows(bbox, columns=["y", *r.permutation(["speed", "kind", "depth"])[: 1 + turn % 2].tolist()], **ask)
            assert pa.table(part).equals(stream.select(part.columns)) and part.to_arrow().equals(table.select(part.columns))
            each = [batch for batch in rows]
            assert sum(b["speed"].size for b in each) == len(want) and all(list(b) == list(rows.columns) for b in each)
        only = ds.rows(columns=["speed"], where={"speed": None}).to_numpy()["speed"]
        assert only.size == (~ships.has_speed).sum() and np.isnan(only).all()
        nobody = ds.rows(columns=["speed", "kind"], where={"speed": (200, None)})
        assert len(nobody) == 0 and nobody.to_numpy()["kind"].size == 0 and nobody.to_arrow().num_rows == 0 and nobody.to_pandas().empty


def test_rows_with_values_in_duckdb_and_polars(ships: Ships, file: pathlib.Path) -> None:
    """catches: a dictionary or a null in the stream that these two read as something else than PyArrow does (step 50)"""
    duckdb, pl = pytest.importorskip("duckdb"), pytest.importorskip("polars")
    with gt.open(file) as ds:
        rows = ds.rows(columns=["speed", "kind", "depth"], where={"depth": [(-100, 100), None]})
        want = ds.measure(of="speed", by="kind", where={"depth": [(-100, 100), None]})
        with duckdb.connect() as con:
            con.register("rows", rows)
            got = con.execute("SELECT kind::VARCHAR, count(*), count(speed), sum(speed::DECIMAL(9, 1))::DOUBLE, min(speed), max(speed) FROM rows GROUP BY 1").fetchall()
        assert {row[0]: row[1:] for row in got} == {name: (want.points[i], want.with_value[i], want.sum[i], want.least[i], want.most[i])
                                                    for i, name in enumerate(want.group.tolist())}
        frame = pl.DataFrame(rows)
        assert frame.height == want.points.sum() and frame["speed"].null_count() == (want.points - want.with_value).sum()
        assert dict(frame["kind"].cast(pl.String).value_counts().iter_rows()) == dict(zip(want.group.tolist(), want.points.tolist()))


def _cli(*args: object) -> str:
    p = subprocess.run([find_binary(), *map(str, args)], capture_output=True, text=True, timeout=120)
    assert p.returncode == 0, p.stderr
    return p.stdout


def _csv_file(folder: pathlib.Path, columns: dict[str, list], options: list[str]) -> tuple[pathlib.Path, str]:
    """A file made by the program itself, from text."""
    text = io.StringIO()
    out = csv.writer(text, lineterminator="\n")
    out.writerow(columns)
    out.writerows(zip(*columns.values()))
    (folder / "rows.csv").write_text(text.getvalue(), encoding="utf-8")
    said = _cli("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "t", *options, "-o", folder / "rows.pts", folder / "rows.csv")
    tracks = ["--tracks", "kind"] if "kind" in columns else []
    _cli("build", "--seconds", "--by-time", *tracks, "--time-step", 60, "-o", folder / "text.gpt2", folder / "rows.pts")
    return folder / "text.gpt2", said


def test_the_same_file_from_every_kind_of_column(ships: Ships, tmp_path: pathlib.Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """catches: a number that arrives a unit off because it was kept in 32 bits or as a decimal, a null that becomes a value, names that are mixed up from
    one batch to the next or that only a dictionary knows, `values`, `by_time`, `seconds` or `tracks` lost on the way (steps 50, 51)"""
    pa, pd, duckdb = (pytest.importorskip(m) for m in ("pyarrow", "pandas", "duckdb"))
    monkeypatch.setattr(_ingest, "_BATCH_ROWS", 2000)
    n = 9000
    lon, lat, t, kinds = ships.lon[:n], ships.lat[:n], ships.t[:n], ships.kinds()[:n].tolist()
    exact = [None if none else Decimal(v).scaleb(-3) for none, v in zip(ships.no_speed[:n].tolist(), ships.thousandths[:n].tolist())]
    fathoms = [None if none else v for none, v in zip(ships.no_depth[:n].tolist(), ships.fathoms[:n].tolist())]
    text, said = _csv_file(tmp_path, {"lon": [repr(v) for v in lon.tolist()], "lat": [repr(v) for v in lat.tolist()], "t": t.tolist(), "speed": exact, "kind": kinds,
                                      "depth": fathoms}, ["--value", "speed=speed:1:0..102.2", "--category", "kind=kind", "--value", "depth=depth:0:-500..500"])
    options = {"seconds": True, "by_time": True, "tracks": "kind", "time_step": 60}
    speed, kind, depth = (gt.Number, {"decimals": 1, "low": 0, "high": Decimal("102.2")}), (gt.Category, {}), (gt.Number, {"low": -500, "high": 500})

    def spec(**source: object) -> dict:
        return {name: make(source[name], **more) for name, (make, more) in (("speed", speed), ("kind", kind), ("depth", depth))}

    def right(ds: gt.Dataset) -> None:
        with ds:
            assert ds.path.read_bytes() == text.read_bytes()
            assert [f"column={name} " + " ".join(f"{k}={v}" for k, v in counts.items()) for name, counts in ds.stats.columns.items()] == said.splitlines()[1:]

    floats = np.array([np.nan if v is None else float(v) for v in exact])
    for i, source in enumerate((
        {"speed": floats, "kind": kinds, "depth": fathoms},
        {"speed": floats.astype("f4"), "kind": np.array([k or "" for k in kinds]), "depth": pd.Series(fathoms, dtype="Int64")},
        {"speed": exact, "kind": pd.Series(kinds, dtype="string"), "depth": pd.Series(fathoms)},
        {"speed": np.ma.masked_invalid(floats), "kind": pd.Categorical(kinds, categories=[*reversed(NAMES[:-1]), "nobody"]), "depth": np.array(fathoms, dtype="f2")},
    )):
        right(gt.from_numpy(lon, lat, t, values=spec(**source), out=tmp_path / f"numpy{i}.gpt2", **options))

    base = {"lon": lon, "lat": lat, "t": t}
    unused = pa.DictionaryArray.from_arrays(pa.array([None if k is None else NAMES.index(k) + 1 for k in kinds], pa.int8()), pa.array(["nobody", *NAMES[:-1]]))

    def numbers(all_of_them: list, kind: object) -> object:
        make = {pa.float16(): np.float16, pa.float32(): float, pa.float64(): float}.get(kind, lambda v: v)
        return pa.array([None if v is None else make(v) for v in all_of_them], kind)

    tables = [pa.table({**base, "speed": numbers(exact, a), "kind": b, "depth": numbers(fathoms, c)}) for a, b, c in (
        (pa.decimal128(9, 3), pa.array(kinds), pa.int16()),
        (pa.float64(), pa.array(kinds, pa.large_string()), pa.int64()),
        (pa.float32(), unused, pa.float32()),
        (pa.decimal128(38, 5), pa.array(kinds).dictionary_encode(), pa.float16()),
        *([(pa.float64(), pa.array(kinds, pa.string_view()), pa.int32())] if hasattr(pa, "string_view") else []),
    )]
    names = spec(speed="speed", kind="kind", depth="depth")
    for i, table in enumerate(tables):
        cut = pa.concat_tables([table.slice(0, 1234), table.slice(1234, 1), table.slice(1235)]).combine_chunks() if i == 0 else table
        pieces = [b for off in range(0, n, 2500) for b in cut.slice(off, 2500).to_batches()]
        right(gt.from_arrow(pieces if i % 2 else cut, time="t", values=names, out=tmp_path / f"arrow{i}.gpt2", **options))
    right(gt.from_arrow(tables[1].to_batches()[0], time="t", values=names, out=tmp_path / "batch.gpt2", **options))  # one, longer than _BATCH_ROWS
    pq = pytest.importorskip("pyarrow.parquet")
    pq.write_table(tables[0].slice(0, 5000), tmp_path / "a.parquet")
    pq.write_table(tables[0].slice(5000), tmp_path / "b.parquet")
    right(gt.from_parquet([tmp_path / "a.parquet", tmp_path / "b.parquet"], time="t", values=names, out=tmp_path / "parquet.gpt2", **options))
    with duckdb.connect() as con:
        con.register("t0", tables[0])
        con.execute("CREATE TYPE kinds AS ENUM ('nobody', 'Cargo', 'Tanker', 'a, b', '50% off;', 'Fähre', 'x:y', '0..5', 'any', 'say \"hi\"', ' ', '&zone=+#')")
        query = "SELECT lon, lat, t, speed, kind::kinds AS kind, depth::SMALLINT AS depth FROM t0"
        right(gt.from_duckdb(query, con, time="t", values=names, out=tmp_path / "duckdb.gpt2", **options))
        right(gt.from_duckdb(con.sql(query), time="t", values=names, out=tmp_path / "relation.gpt2", **options))
    again = gt.build(tmp_path / "rows.pts", out=tmp_path / "built.gpt2", **options)
    with again:
        assert again.path.read_bytes() == text.read_bytes()


def test_whole_numbers_and_booleans_as_names(tmp_path: pathlib.Path) -> None:
    """catches: 1 and True that become one name because Python takes them for the same, 70 and 70.0 that become two, a name that can't be one
    and stops the import, or conditions on such names that ask for something else (step 50)"""
    pa = pytest.importorskip("pyarrow")
    n = 1000
    lon, lat, t = np.linspace(1, 2, n), np.linspace(3, 4, n), FIRST + np.arange(n)
    codes = np.where(np.arange(n) % 5 == 0, np.nan, 70 + np.arange(n) % 3)
    flags = np.arange(n) % 4 == 0
    whole = pa.array([None if c != c else int(c) for c in codes.tolist()], pa.int32())
    by_array = gt.from_numpy(lon, lat, t, out=tmp_path / "array.gpt2", values={"code": gt.Category(codes, most=3), "flag": gt.Category(flags, most=2)})
    for i, code in enumerate((whole, pa.array(codes), pa.array(codes, from_pandas=True))):
        table = pa.table({"lon": lon, "lat": lat, "t": t, "code": code, "flag": flags})
        with gt.from_arrow(table, time="t", out=tmp_path / f"arrow{i}.gpt2", values={"code": gt.Category("code", most=3), "flag": gt.Category("flag", most=2)}) as ds:
            assert ds.path.read_bytes() == by_array.path.read_bytes()
    with by_array as ds:
        assert (ds.columns["code"].names, ds.columns["flag"].names) == (("70", "71", "72"), ("false", "true"))
        assert ds.count(where={"code": 71, "flag": True}) == ((codes == 71) & flags).sum() > 0
        assert ds.count(where={"code": [70, None], "flag": np.False_}) == (((codes == 70) | np.isnan(codes)) & ~flags).sum() > 0
    odd = ["1", True, 1, "true", "a\nb", "x" * 200, "y" * 201, "\ud800", "", None, "\x7f", "\x85", "é" * 100, "é" * 101, "~", "\xa0"] * 100
    lon, lat, t = np.linspace(1, 2, len(odd)), np.linspace(3, 4, len(odd)), FIRST + np.arange(len(odd))
    with gt.from_numpy(lon, lat, t, out=tmp_path / "odd.gpt2", values={"odd": gt.Category(np.array(odd, dtype=object))}) as ds:
        assert ds.columns["odd"].names == ("1", "true", "x" * 200, "~", "\xa0", "é" * 100)
        assert ds.stats.columns["odd"] == {"none": 200, "unreadable": 600, "names": 6}
        assert ds.measure(by="odd").points.tolist() == [200, 200, 100, 100, 100, 100, 800]


def test_numbers_that_a_double_cannot_tell_apart(tmp_path: pathlib.Path) -> None:
    """catches: a sum or an average that is rounded twice, or numbers above 2^53 that go through a double on their way to Arrow (step 50)"""
    pa = pytest.importorskip("pyarrow")
    r = np.random.default_rng(7)
    n, base = 800, 10 ** 16  # more points could add up to more than 64 bits hold
    ids, fine = (base + r.integers(0, 200_000_001, n)).tolist(), (9_007_199_254_740_993 + r.integers(0, 200_000_001, n)).tolist()
    group = r.integers(0, 40, n).tolist()
    _csv_file(tmp_path, {"lon": np.linspace(1, 2, n).tolist(), "lat": np.linspace(3, 4, n).tolist(), "t": (FIRST + np.arange(n)).tolist(), "id": ids,
                         "fine": [Decimal(v).scaleb(-9) for v in fine], "g": group},
              ["--value", f"id=id:0:{base}..{base + 200_000_000}", "--value", "fine=fine:9:9007199.254740993..9007199.454740993", "--category", "g=g:40"])
    with gt.open(tmp_path / "text.gpt2") as ds:
        assert ds.columns["id"].lowest == base and ds.columns["fine"].highest == 9007199.454740993
        rows = ds.rows(columns=["time", "id", "fine", "g"])
        for table in (rows.to_arrow(), pa.table(rows)):
            table = table.sort_by("time")
            assert table["id"].to_pylist() == ids and table["fine"].to_pylist() == [float(Decimal(v).scaleb(-9)) for v in fine]
        some = rows.to_numpy()
        order = np.argsort(some["time"])
        assert some["id"][order].tolist() == [float(v) for v in ids] and some["fine"][order].tolist() == [v / 10 ** 9 for v in fine]
        for column, units, ten in (("id", ids, 1), ("fine", fine, 10 ** 9)):
            m = ds.measure(of=column, by="g")
            for i, name in enumerate(m.group.tolist()):
                mine = [u for u, g in zip(units, group) if str(g) == name]
                assert m.sum[i] == (sum(mine) if ten == 1 else sum(mine) / ten) and m.avg[i] == sum(mine) / (ten * len(mine))
                assert (m.least[i], m.most[i]) == (min(mine) / ten, max(mine) / ten)
            cells = ds.tile(0, 0, 0, of=column)
            assert cells.with_value.sum() == n and np.nanmax(cells.avg) <= max(units) / ten


def test_averages_of_more_points_than_fit_in_31_bits() -> None:
    """catches: an error, or a wrong average, for a map tile that has more than two billion points in one of its cells (step 50)"""
    from gpstiles._counts import CountsTile
    many = np.array([[2 ** 31 + 1, 3, 0], [2 ** 40 + 7, 1, 2 ** 33]], dtype=np.uint64)
    for base, decimals, sums in ((0, 1, [[2 ** 32, 1, 0], [2 ** 33, 9, 5]]), (-50, 1, [[2 ** 34, 1, 0], [2 ** 44, 9, 5]]), (2 ** 61, 6, [[2 ** 62, 1, 0], [1, 9, 2 ** 63]])):
        tile = CountsTile(z=0, x=0, y=0, has_time=False, t0=0, t1=0, points=int(many.sum()), max_cell=int(many.max()), codec=0, raw_len=0, grid=many, decimals=decimals,
                          base=base, sums=np.array(sums, dtype=np.uint64))
        got = tile.mean()
        assert got.dtype == np.float64 and got.shape == many.shape
        for n, more, mean in zip(many.ravel().tolist(), sum(sums, []), got.ravel().tolist()):
            assert float(Fraction(n * base + more, n * 10 ** decimals)) == mean if n else np.isnan(mean), (base, n, more, mean)


def test_segments_with_other_names(ships: Ships, tmp_path: pathlib.Path) -> None:
    """catches: a point of the second segment that gets the name with the first one's number (step 50)"""
    m = tmp_path / "days.gpsm"
    for i, (names, day) in enumerate(((["b", "d"], 0), (["c", "a", "b"], 1))):
        n = 600
        t = FIRST // 86400 * 86400 + day * 86400 + np.arange(n) * 100
        text = io.StringIO()
        out = csv.writer(text, lineterminator="\n")
        out.writerows((1 + j / n, 2, int(t[j]), names[j % len(names)], j) for j in range(n))
        (tmp_path / f"{i}.csv").write_text(text.getvalue())
        _cli("import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "--category", "kind=4", "--value", "n=5:0:0..1000", "-o", tmp_path / f"{i}.pts", tmp_path / f"{i}.csv")
        _cli("build", "--grid", "0:60", "-o", tmp_path / f"{i}.gpt2", tmp_path / f"{i}.pts")
        _cli("manifest", "add", m, tmp_path / f"{i}.gpt2")
    with gt.open(m) as ds:
        assert ds.columns["kind"].names == ("a", "b", "c", "d")
        by = ds.measure(of="n", by="kind")
        assert dict(zip(by.group.tolist(), by.points.tolist())) == {"a": 200, "b": 500, "c": 200, "d": 300}
        rows = ds.rows(columns=["time", "kind", "n"]).to_numpy()
        day = rows["time"].astype(np.int64) >= FIRST // 86400 * 86400 + 86400
        n = rows["n"].astype(np.int64)
        assert (rows["kind"] == np.where(day, np.array(["c", "a", "b"])[n % 3], np.array(["b", "d"])[n % 2])).all()
        assert by.sum.tolist() == [int(n[rows["kind"] == name].sum()) for name in by.group]


def test_a_server_says_the_same(ships: Ships, file: pathlib.Path) -> None:
    """catches: a name with a sign that means something in an address, a parameter of the server that a method leaves out or takes for another (step 50)"""
    r = np.random.default_rng(8)
    with gt.open(file) as ds, ds.serve() as srv:
        version = srv.dataset()["v"]
        for turn in range(40):
            ask, m = ships.question(r)
            bbox, more = ask.pop("bbox", None), ask
            of = ("speed", "depth")[turn % 2]
            want = ds.measure(bbox, of=of, by="kind", **more)
            got = srv.values(bbox, of=of, by="kind", snapshot=version, **more)["groups"]
            assert [(g["name"], g["points"], g["with_value"], g["sum"]) for g in got] == list(zip(want.group.tolist(), want.points.tolist(), want.with_value.tolist(),
                                                                                                want.sum.tolist()))
            for g, avg, least in zip(got, want.avg.tolist(), want.least.tolist()):
                assert (g["avg"] is None) == (avg != avg) and (avg != avg or abs(g["avg"] - avg) < 1e-6 and g["least"] == least)
            along, days = srv.values(bbox, of=of, every=86400, **more)["groups"], ds.measure(bbox, of=of, every=86400, **more)
            assert [(g["start"], g["points"]) for g in along] == list(zip(days.group.astype(np.int64).tolist(), days.points.tolist()))
            assert srv.values(bbox, **more)["points"] == m.sum()
            if bbox is not None:
                assert srv.count(bbox, **more) == m.sum()
                rows = list(csv.reader(io.StringIO(srv.export_csv(bbox, include_values=True, include_time=True, **more))))
                assert rows[0] == ["lon", "lat", "time_utc", "speed", "kind", "depth"] and len(rows) - 1 == m.sum()
                assert sorted(row[4] for row in rows[1:]) == sorted(NAMES[k] or "" for k in ships.kind[m])
            z, i = 6, int(r.integers(N))
            x, y = int(ships.x[i]) >> 26, int(ships.y[i]) >> 26
            tile, here = srv.counts_tile(z, x, y, of=of, v=version, **more), ds.tile(z, x, y, of=of, **more)
            assert (tile.grid == here.with_value).all() and np.array_equal(tile.mean(), here.avg, equal_nan=True)
            assert (srv.counts_tile(z, x, y, **more).grid == ds.tile(z, x, y, **more)).all()
        with pytest.raises(gt.SnapshotChanged):
            srv.values(of="speed", snapshot="0" * len(version))
        with pytest.raises(ValueError, match="a whole number of seconds"):
            srv.values(every=1.9)
        with pytest.raises(TypeError):
            srv.values(by="kind", limit=1.9)


def _order(ships: Ships) -> np.ndarray:
    """The points as tracks: first those without a name, then name by name as their bytes come, and each one's by time and then by place."""
    known = sorted((n for n in NAMES if n is not None), key=str.encode)
    number = np.array([known.index(n) + 1 if n is not None else 0 for n in NAMES])[ships.kind]
    place = np.zeros(N, dtype=np.uint64)
    for bit in range(32):
        place |= (ships.x.astype(np.uint64) >> np.uint64(bit) & np.uint64(1)) << np.uint64(2 * bit)
        place |= (ships.y.astype(np.uint64) >> np.uint64(bit) & np.uint64(1)) << np.uint64(2 * bit + 1)
    return np.lexsort((place, ships.t, number))


def test_tracks(ships: Ships, tmp_path: pathlib.Path) -> None:
    """catches: a ship's track that has another one's points, lacks some, or isn't in the order of time; the first point of an hour that isn't the first one;
    or a number of rows that only the conditions tell, not the hours (step 51)"""
    pa = pytest.importorskip("pyarrow")
    r, order = np.random.default_rng(51), _order(ships)
    with gt.open(ships.file(tmp_path / "tracks.gpt2", tracks="kind", time_step=60)) as ds:
        assert ds.info().tracks == "kind" and ds.info().time_step == 1
        assert ds.tracks().columns == ("lon", "lat", "time", "kind") and len(ds.tracks()) == N
        names = ds.columns["kind"].names
        for i in range(30):
            ask, m = ships.question(r)
            every = None if i % 3 == 0 else int(r.integers(1, 40_000)) if i % 3 == 1 else datetime.timedelta(hours=6)
            seconds = int(every / datetime.timedelta(seconds=1)) if isinstance(every, datetime.timedelta) else every
            some = order[m[order]]
            if seconds is not None:  # the first one of each name in each span
                span = (ships.t[some] - ask.get("t0", 0)) // seconds
                some = some[[k == 0 or (ships.kind[some[k]], span[k]) != (ships.kind[some[k - 1]], span[k - 1]) for k in range(some.size)]]
            rows = ds.tracks(every=every, columns=["x", "y", "time", "row", "kind", "speed", "depth"], **ask)
            assert (every is None) == ("a point every" not in repr(rows))  # to be shown they aren't counted
            got = rows.to_numpy(threads=[None, 1, 4][int(r.integers(3))])
            assert len(rows) == some.size and got["row"].tolist() == list(range(some.size))
            assert (got["time"].astype(np.int64) == ships.t[some]).all() and (got["x"] == ships.x[some]).all() and (got["y"] == ships.y[some]).all()
            assert got["kind"].tolist() == [NAMES[k] for k in ships.kind[some]]
            assert np.array_equal(got["speed"], np.where(ships.has_speed, ships.speed / 10, np.nan)[some], equal_nan=True)
            assert np.array_equal(got["depth"], np.where(ships.has_depth, ships.depth, np.nan)[some], equal_nan=True)
            table = pa.table(rows)  # as a stream, in batches
            assert table["row"].to_pylist() == list(range(some.size)) and table["kind"].to_pylist() == got["kind"].tolist()
            assert table.equals(rows.to_arrow())
        # One ship's way, as many of its points as are wanted.
        k = names.index("Tanker")
        way = next(iter(ds.tracks(where={"kind": "Tanker"})))
        mine = order[ships.kind[order] == NAMES.index("Tanker")]
        assert k >= 0 and (way["time"].astype(np.int64) == ships.t[mine]).all() and set(way["kind"]) == {"Tanker"}


def test_how_many_different_names(ships: Ships, tmp_path: pathlib.Path) -> None:
    """catches: names that are counted once for each of their points or groups, points without one that count as one, or a server that says something else (step 51)"""
    r = np.random.default_rng(52)
    none = len(NAMES) - 1
    for name, more in (("plain", {}), ("tracked", {"tracks": "kind"}), ("timed", {"by_time": True})):
        with gt.open(ships.file(tmp_path / f"{name}.gpt2", seconds=True, time_step=60, **more)) as ds, ds.serve() as srv:
            for _ in range(12):
                ask, m = ships.question(r)
                has = m & (ships.kind != none)
                got = ds.measure(of="kind", **ask)
                assert got == (None, m.sum(), has.sum(), None, None, None, None, np.unique(ships.kind[has]).size)
                start = ask.get("t0", FIRST - FIRST % 86400)
                days = ds.measure(of="kind", every=86400, **ask)
                day = (ships.t - start) // 86400
                assert days.different.tolist() == [np.unique(ships.kind[has & (day == d)]).size for d in range(days.group.size)]
                assert days.with_value.sum() == has.sum() and days.sum is None and days.avg is None
                z, i = 6, int(r.integers(N))
                x, y = int(ships.x[i]) >> 26, int(ships.y[i]) >> 26
                ask, m = ships.question(r, place=False)
                cells = ds.tile(z, x, y, of="kind", **ask)
                inside = m & (ships.x >> 26 == x) & (ships.y >> 26 == y) & (ships.kind != none)
                cell = (ships.y[inside] >> 18 & 255) * 256 + (ships.x[inside] >> 18 & 255)
                pairs = np.unique(cell * 100 + ships.kind[inside])
                assert (cells.different.ravel() == np.bincount(pairs // 100, minlength=65536)).all() and cells.avg is None
                assert (cells.with_value.ravel() == np.bincount(cell, minlength=65536)).all()
                tile = srv.counts_tile(z, x, y, of="kind", **ask)
                assert (tile.sums == cells.different).all() and (tile.grid == cells.with_value).all() and tile.base == 0
            said = srv.values(of="kind")
            assert (said["points"], said["with_value"], said["different"]) == (N, (ships.kind != none).sum(), none)
            count = np.bincount(ships.kind, minlength=none + 1)
            top = srv.values(by="kind", limit=3)  # the points without a name take nobody's place
            assert (top["different"], top["groups_in_all"]) == (none, none + 1) and top["groups"][3]["name"] is None
            assert [g["points"] for g in top["groups"]] == sorted(count[:none].tolist(), reverse=True)[:3] + [count[none]]
            if name == "tracked":
                rows = list(csv.reader(io.StringIO(srv.export_csv(by_track=True, every=datetime.timedelta(hours=1), include_time=True, include_values=True, where={"kind": "Tanker"}))))
                mine = np.unique(ships.t[ships.kind == NAMES.index("Tanker")] // 3600)
                assert len(rows) - 1 == mine.size and rows[0][:3] == ["lon", "lat", "time_utc"]
                with pytest.raises(ValueError, match="a whole number of seconds"):
                    srv.export_csv(by_track=True, every=0.5)
                assert [int(datetime.datetime.fromisoformat(row[2].replace("Z", "+00:00")).timestamp()) // 3600 for row in rows[1:]] == mine.tolist()  # Python 3.10 can't read the Z


def test_refusals_say_what_to_do(ships: Ships, file: pathlib.Path, tmp_path: pathlib.Path) -> None:
    """catches: a wrong question about values, or a wrong description of them, that gets an answer or a file, or an error that doesn't tell what to do
    (step 50)"""
    pa = pytest.importorskip("pyarrow")
    out = tmp_path / "out.gpt2"
    lon, lat, t = np.arange(5.0), np.arange(5.0), FIRST + np.arange(5)
    plain = gt.from_numpy(lon, lat, t, out=tmp_path / "plain.gpt2")
    table = pa.table({"lon": lon, "lat": lat, "t": t, "a": list("vwxyz"), "b": [0.5] * 5, "d": t.astype("M8[s]")})
    with gt.open(file) as ds, plain:
        for error, words, call in (
            (ValueError, "values need the points' times", lambda: gt.from_numpy(lon, lat, out=out, values={"a": gt.Number(lon)})),
            (TypeError, r"is 'a' a gpstiles.Number\(source, decimals=...\) or a gpstiles.Category", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": lon})),
            (ValueError, "'a' wants both low and high", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Number(lon, low=0)})),
            (ValueError, r"'a' must have one value for each point \(5, got shape \(4,\)\)", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Number(lon[1:])})),
            (gt.GpstilesError, "more than 4 different names: v, w, x, y, ...", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Category(list("vwxyz"), most=4)})),
            (gt.GpstilesError, "with 0 to 9 decimals", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Number(lon, decimals=10)})),
            (gt.GpstilesError, "want a range LOW..HIGH, with at most 1 decimals", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Number(lon, 1, 0, 1.25)})),
            (gt.GpstilesError, "a NAME of 1 to 32 of a-z", lambda: gt.from_numpy(lon, lat, t, out=out, values={"Speed": gt.Number(lon)})),
            (gt.GpstilesError, "a NAME of 1 to 32 of a-z", lambda: gt.from_numpy(lon, lat, t, out=out, values={"lon": gt.Number(lon)})),
            (TypeError, "texts, whole numbers or booleans, not 0.5", lambda: gt.from_numpy(lon, lat, t, out=out, values={"a": gt.Category(lon + 0.5)})),
            (TypeError, "texts, whole numbers or booleans, not 0.5", lambda: gt.from_arrow(table, time="t", out=out, values={"a": gt.Category("b")})),
            (TypeError, "texts, whole numbers or booleans, not timestamp", lambda: gt.from_arrow(table, time="t", out=out, values={"a": gt.Category("d")})),
            (KeyError, "column 'c' not found", lambda: gt.from_arrow(table, time="t", out=out, values={"a": gt.Number("c")})),
            (TypeError, "want the name of an Arrow column, not ndarray", lambda: gt.from_arrow(table, time="t", out=out, values={"a": gt.Number(lon)})),
            (ValueError, "by_time=True needs the points' times", lambda: gt.from_numpy(lon, lat, out=out, by_time=True)),
            (gt.GpstilesError, "the points have no column 'typ'", lambda: ds.count(where="typ:Tanker")),
            (gt.GpstilesError, "no point has the name 'Nobody'", lambda: ds.count(where={"kind": "Nobody"})),
            (gt.GpstilesError, "where wants COLUMN:VALUE", lambda: ds.count(where="")),
            (gt.GpstilesError, "'5..1' is no number and no LOW..HIGH", lambda: ds.count(where={"depth": (5, 1)})),
            (ValueError, "no point can meet the empty list of kind", lambda: ds.count(where={"kind": []})),
            (TypeError, "a tuple is a range of numbers", lambda: ds.count(where={"kind": ("Tanker", "Cargo")})),
            (ValueError, "'kind:Tanker;depth' can't be a column", lambda: ds.count(where={"kind:Tanker;depth": 5})),
            (ValueError, "nan isn't a number that a point can have", lambda: ds.count(where={"speed": float("nan")})),
            (ValueError, "has a zero character", lambda: ds.count(where={"kind": "Tanker\0Cargo"})),
            (ValueError, "no column 'wind', only speed, kind, depth", lambda: ds.measure(of="wind")),
            (ValueError, "no column of names 'speed', only kind", lambda: ds.measure(by="speed")),
            (ValueError, "no column 'speed', only their places and times", lambda: plain.tile(0, 0, 0, of="speed")),
            (gt.GpstilesError, "the points have no tracks: gpstiles build makes them with --tracks CATEGORY", lambda: ds.tracks().to_numpy()),
            (ValueError, "tracks: 'b' is no Category in values, only a",
             lambda: gt.from_numpy(lon, lat, t, out=out, tracks="b", values={"a": gt.Category(list("vwxyz")), "b": gt.Number(lon)})),
            (ValueError, "a whole number of seconds", lambda: ds.tracks(every=0)),
            (ValueError, "by or every, not both", lambda: ds.measure(by="kind", every=60)),
            (ValueError, "a whole number of seconds", lambda: ds.measure(every=0.5)),
            (ValueError, "a whole number of seconds", lambda: ds.measure(every=2 ** 64 + 3600)),
            (gt.GpstilesError, "more than 68719476736 seconds", lambda: ds.measure(every=2 ** 36 + 1)),
            (gt.GpstilesError, "65536", lambda: ds.measure(every=1)),
            (gt.GpstilesError, "no values", lambda: plain.count(where={"kind": "Tanker"})),
            *((ValueError, "effort is 0 to 1000", ask) for ask in (lambda: ds.count(effort=1001), lambda: ds.measure(effort=1001), lambda: ds.rows(effort=1001),
                                                                  lambda: ds.tile(0, 0, 0, effort=1001), lambda: ds.tile(0, 0, 0, of="speed", effort=1001))),
            (ValueError, "columns are a choice of lon, .*geometry, speed, kind, depth, not", lambda: ds.rows(columns=["lon", "typ"])),
            (ValueError, "columns are a choice of lon, .*geometry, not", lambda: plain.rows(columns=["speed"])),
        ):
            with pytest.raises(error, match=words):
                call()
            assert not out.exists() and [p.name for p in tmp_path.iterdir()] == ["plain.gpt2"], words
        assert plain.columns == {} and plain.count(where={}) == 4  # (0, 0) isn't a place
        copy = ds.columns
        copy.clear()
        assert len(ds.columns) == 3

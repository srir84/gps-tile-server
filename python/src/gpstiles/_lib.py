"""Asks .gpt2 and .gpsm files inside this process, through libgpstiles and ctypes: no server, no HTTP, no CSV.
The manual of the functions called here is include/gpstiles.h."""
from __future__ import annotations

from collections.abc import Iterable, Iterator, Sequence
import concurrent.futures
import ctypes as C
from dataclasses import dataclass, field
import datetime
import errno
import math
import os
import pathlib
import sys
import threading
from typing import Any, NamedTuple
import weakref

import numpy as np

from ._binary import GpstilesError, built_here
from ._values import Where, average, conditions

Time = int | datetime.datetime | np.datetime64
Shares = float | Sequence[float]

_BBOX, _POLYGON, _TIME, _VALUES = 1, 2, 4, 8
_NUMBERS = 1  # what kind of column; the others have names
_DONE = 1
_NO_TIME, _LIMIT = -7, -6
_PIECE = 262_144  # rows that a scan gives at once at most: arrays of this length never cut a piece
_CACHE_MIB = 256  # enough to read the times of many rows without reading a part of the file twice (gpstiles.h); the library's own 64 aren't
_COLUMNS = {"lon": (1, np.float64), "lat": (2, np.float64), "time": (4, np.int64), "x": (8, np.uint32), "y": (16, np.uint32),
            "row": (32, np.uint64), "geometry": (64, None)}
_FIRST_COLUMN = 128  # and so on, for those of values


class LimitError(GpstilesError):
    """The exact answer needs more work than allowed. A higher `effort` allows more for a polygon, for `measure()` and `tracks()`,
    and for `count()` and `tile()` with `where` or `of`. `histogram()`, `quantiles()` and `rows()` refuse a box only if its edges cut the
    points into millions of runs: ask for its parts."""


class SnapshotChanged(GpstilesError):
    """The file is no longer the version that was asked before."""


class _Error(C.Structure):
    _fields_ = [("code", C.c_int32), ("system_error", C.c_int32), ("message", C.c_char * 248)]


class _Options(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("reserved", C.c_uint32), ("cache_bytes", C.c_uint64), ("cache", C.c_void_p),
                ("known", C.c_void_p)]


class _Where(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("use", C.c_uint32), ("west", C.c_double), ("south", C.c_double), ("east", C.c_double),
                ("north", C.c_double), ("corners", C.POINTER(C.c_double)), ("corner_count", C.c_uint32), ("effort", C.c_uint32),
                ("t0", C.c_int64), ("t1", C.c_int64), ("values", C.c_char_p)]


class _Info(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("has_time", C.c_uint32), ("points", C.c_uint64), ("bytes", C.c_uint64),
                ("west", C.c_double), ("south", C.c_double), ("east", C.c_double), ("north", C.c_double), ("time_min", C.c_int64),
                ("time_max", C.c_int64), ("time_step", C.c_uint32), ("segments", C.c_uint32), ("generation", C.c_uint64),
                ("fingerprint", C.c_char * 40), ("columns", C.c_uint32), ("tracks", C.c_uint32)]


class _Column(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("kind", C.c_uint32), ("name", C.c_char * 40), ("decimals", C.c_uint32), ("names", C.c_uint32),
                ("lowest", C.c_int64), ("highest", C.c_int64)]


class _Measure(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("capacity", C.c_uint32), ("of", C.c_char_p), ("by", C.c_char_p), ("every", C.c_uint64),
                ("sums", C.c_void_p), ("groups", C.c_uint32), ("reserved", C.c_uint32), ("begin", C.c_int64)]


_SUMS = np.dtype([("points", "u8"), ("with_value", "u8"), ("sum", "i8"), ("least", "i8"), ("most", "i8")])


class _Batch(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("capacity", C.c_uint32), ("lon", C.c_void_p), ("lat", C.c_void_p), ("x", C.c_void_p),
                ("y", C.c_void_p), ("time", C.c_void_p), ("row", C.c_void_p), ("rows", C.c_uint32), ("reserved", C.c_uint32),
                ("first_row", C.c_uint64), ("values", C.c_void_p)]


class _ArrowStream(C.Structure):
    pass


_StreamRelease = C.CFUNCTYPE(None, C.POINTER(_ArrowStream))
_ArrowStream._fields_ = [("get_schema", C.c_void_p), ("get_next", C.c_void_p), ("get_last_error", C.c_void_p),
                         ("release", _StreamRelease), ("private_data", C.c_void_p)]


@dataclass(frozen=True)
class Info:
    """What a file is about. Times are Unix seconds (UTC), None if the points have none."""

    points: int
    bytes: int
    bounds: tuple[float, float, float, float] | None  # west, south, east, north; None without points
    time_min: int | None
    time_max: int | None
    time_step: int | None  # seconds; the stored times are rounded down to it. 1 if the file keeps them to the second
    segments: int
    generation: int
    fingerprint: str
    tracks: str | None = None  # the column by whose names Dataset.tracks() goes, if the file has tracks


@dataclass(frozen=True)
class Column:
    """A column of values: numbers from `lowest` to `highest` with so many decimals, or one of `names`."""

    name: str
    decimals: int | None  # None: it has names
    lowest: float | None  # an int without decimals
    highest: float | None
    names: tuple[str, ...] | None  # in the order of their bytes in UTF-8
    _lowest: int = field(default=0, repr=False)  # in units of the last decimal


class Measure(NamedTuple):
    """What is told of a group of points, or of several: then each of these is an array, and pandas.DataFrame(m._asdict()) a table."""

    group: Any  # of `by`, its name, None at the end for points without one; of `every`, when it begins: datetime64[s], UTC
    points: Any
    with_value: Any  # so many of the points have a value in the column. The rest is about these, None without `of`
    sum: Any  # exact: int64 without decimals, else the float64 nearest to it. These four are None for a column of names
    avg: Any  # the float64 nearest to the exact average; as least and most, NaN if no point has a number
    least: Any
    most: Any
    different: Any = None  # how many different names they have, exactly; None for a column of numbers


class Cells(NamedTuple):
    """The numbers in a map tile's 256 x 256 cells, [row from the north, column]."""

    with_value: np.ndarray  # so many points in the cell have one
    sum: Any  # as in Measure
    avg: Any
    different: Any = None


# ---- The library ----

def find_library() -> pathlib.Path:
    """The path of libgpstiles: `GPSTILES_LIB`, the one inside this package, or the one built in the repo around it."""
    override = os.environ.get("GPSTILES_LIB")
    name = "libgpstiles.1.dylib" if sys.platform == "darwin" else "libgpstiles.so.1"
    path = pathlib.Path(override).resolve() if override else pathlib.Path(__file__).resolve().parent / "_bin" / name
    if not override and not path.is_file():
        path = built_here("lib/" + name) or path
    if not path.is_file():
        raise GpstilesError(
            f"GPSTILES_LIB does not exist: {path}" if override
            else f"libgpstiles not found inside package (_bin/{name}). Install a platform wheel or set GPSTILES_LIB.")
    return path


_loading = threading.Lock()
_loaded: C.CDLL | None = None


def _library() -> C.CDLL:
    return _loaded or _load()


def _load() -> C.CDLL:
    global _loaded
    with _loading:
        if _loaded is None:
            lib = C.CDLL(str(find_library()))
            lib.gpstiles_abi_version.restype = C.c_uint32
            if lib.gpstiles_abi_version() != 1:
                raise GpstilesError(f"libgpstiles has ABI {lib.gpstiles_abi_version()}, and this package needs 1")
            handle, handle_out, err = C.c_void_p, C.POINTER(C.c_void_p), C.POINTER(_Error)
            where = C.POINTER(_Where)
            u64_out, i64_out, u32 = C.POINTER(C.c_uint64), C.POINTER(C.c_int64), C.c_uint32
            wanted: tuple[tuple[Any, ...], ...] = (
                    ("open", C.c_char_p, C.POINTER(_Options), handle_out, err),
                    ("get_info", handle, C.POINTER(_Info), err),
                    ("get_column", handle, u32, C.POINTER(_Column), err),
                    ("get_name", handle, u32, u32, C.POINTER(C.c_void_p), C.POINTER(u32), err),
                    ("count", handle, where, u64_out, err),
                    ("time_histogram", handle, where, i64_out, C.c_uint32, u64_out, err),
                    ("time_quantiles", handle, where, C.POINTER(C.c_double), C.c_uint32, i64_out, u64_out, err),
                    ("tile_counts", handle, u32, u32, u32, where, u64_out, u64_out, err),
                    ("tile_sums", handle, u32, u32, u32, where, C.c_char_p, u64_out, i64_out, u64_out, err),
                    ("measure_points", handle, where, C.POINTER(_Measure), err),
                    ("scan_open", handle, where, handle_out, u64_out, err),
                    ("scan_tracks", handle, where, C.c_uint64, handle_out, u64_out, err),
                    ("scan_fork", handle, handle_out, err),
                    ("scan_next", handle, C.POINTER(_Batch), err),
                    ("scan_to_arrow", handle, C.c_uint32, C.c_uint32, C.POINTER(_ArrowStream), err),
                    ("close", handle), ("scan_cancel", handle), ("scan_close", handle))
            for name, *args in wanted:
                f = getattr(lib, "gpstiles_" + name, None)
                if f is None:
                    raise GpstilesError(f"{find_library()} is older than this package: it has no gpstiles_{name}()")
                f.argtypes, f.restype = args, C.c_int if args[-1] is err else None
            _loaded = lib
    return _loaded


def _call(name: str, *args: Any) -> int:
    """Calls gpstiles_<name>(args..., &error), or raises what the error says."""
    why = _Error()
    rc = getattr(_library(), "gpstiles_" + name)(*args, C.byref(why))
    if rc >= 0:
        return rc
    del args  # or an error that somebody keeps would keep the file open
    text = why.message.decode("utf-8", "replace")
    if why.system_error == errno.ENOENT:
        raise FileNotFoundError(errno.ENOENT, text)
    if why.system_error == errno.ENOMEM:
        raise MemoryError(text)
    raise (LimitError if rc == _LIMIT else GpstilesError)(text)


class _Handle(C.c_void_p):
    """Something that the library has opened. The library writes it right into this object, so it has an owner from its first
    moment, also if Ctrl-C comes just as the call returns. It is closed when nobody has the object any more: never while a thread
    is in a call with it, in whatever way the others end. A child process leaves its parent's handles alone."""

    _closed_by = ""

    def __init__(self) -> None:
        super().__init__()
        self._close, self._process = getattr(_library(), self._closed_by), os.getpid()

    def close(self, copy: Any = C.c_void_p, process: Any = os.getpid) -> None:  # their own names: also while Python ends
        at, self.value = copy(self.value), None
        if at and process() == self._process:
            self._close(at)

    __del__ = close


# ---- What Python hands over ----

def _seconds(t: Time, *, up: bool) -> int:
    """Whole Unix seconds. A time without a zone is UTC. Between two seconds: the next one, or the one before."""
    if t != t:  # NaT of NumPy or pandas
        raise ValueError("a time is NaT")
    if isinstance(t, datetime.datetime):
        if t.tzinfo is None:
            t = t.replace(tzinfo=datetime.timezone.utc)
        since = t - datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc)
        whole = since // datetime.timedelta(seconds=1)
        return whole + (up and since % datetime.timedelta(seconds=1) != datetime.timedelta(0))
    if isinstance(t, np.datetime64):  # in Python's own numbers: NumPy's conversions overflow without a word
        unit, per = np.datetime_data(t.dtype)
        ticks = int(t.astype(np.int64)) * per
        one = {"ms": 10 ** 3, "us": 10 ** 6, "ns": 10 ** 9, "ps": 10 ** 12, "fs": 10 ** 15, "as": 10 ** 18}.get(unit)
        if one is not None:
            return -(-ticks // one) if up else ticks // one
        if unit in ("Y", "M"):
            ticks = int(t.astype("datetime64[D]").astype(np.int64)) if abs(ticks) < 10 ** 9 else ticks * 28
            unit = "D"
        return ticks * {"W": 7 * 86400, "D": 86400, "h": 3600, "m": 60, "s": 1}[unit]
    if isinstance(t, (bool, float)) or not hasattr(t, "__index__"):
        raise TypeError(f"a time is an int (Unix seconds), a datetime or a datetime64, not {type(t).__name__}")
    return t.__index__()


def _ring(poly: Any) -> list[float]:
    if len(poly) and isinstance(poly[0], Iterable):
        return [float(x) for lon, lat in poly for x in (lon, lat)]
    if len(poly) % 2:
        raise ValueError("poly has a longitude without a latitude")
    return [float(x) for x in poly]


def _word(s: str) -> bytes:
    """For the library, which reads up to the first zero."""
    if "\0" in s:
        raise ValueError(f"{s!r} has a zero character in it")
    return s.encode()


def make_where(bbox: Sequence[float] | None, poly: Any, t0: Time | None, t1: Time | None, effort: int, where: Where | None = None) -> _Where:
    if bbox is not None and poly is not None:
        raise ValueError("supply bbox or poly, not both")
    if not 0 <= effort <= 1000:
        raise ValueError("effort is 0 to 1000")
    w = _Where(struct_size=C.sizeof(_Where), effort=effort)
    if bbox is not None:
        if len(bbox) != 4:
            raise ValueError("bbox must be a 4-tuple (west, south, east, north)")
        w.west, w.south, w.east, w.north = map(float, bbox)
        w.use |= _BBOX
    if poly is not None:
        ring = _ring(poly)
        if len(ring) > 2 * 65:
            raise ValueError("poly has more than 64 corners, besides the first one repeated at the end")
        w.corners, w.corner_count = (C.c_double * len(ring))(*ring), len(ring) // 2  # the struct keeps the array alive
        w.use |= _POLYGON
    if t0 is not None or t1 is not None:
        w.t0 = -2 ** 63 if t0 is None else max(-2 ** 63, min(2 ** 63 - 1, _seconds(t0, up=True)))
        w.t1 = 2 ** 63 - 1 if t1 is None else max(-2 ** 63, min(2 ** 63 - 1, _seconds(t1, up=False)))
        w.use |= _TIME
    if where is not None and where != {}:
        w.values = _word(conditions(where))
        w.use |= _VALUES
    return w


# ---- Files ----

_readers: weakref.WeakSet[Reader] = weakref.WeakSet()


class _File(_Handle):
    _closed_by = "gpstiles_close"
    columns = 0


class Reader:
    """A file that answers. Any number of threads can use it, and one may close it meanwhile."""

    def __init__(self, path: str | os.PathLike[str], cache_mib: int | None = None) -> None:
        self._path, self._cache_mib = os.fspath(path), cache_mib
        self._lock = threading.Lock()
        self._now: tuple[_File, Info] | None = None  # from the first question on
        self._before: Info | None = None  # in a child process: what its parent had open
        self._closed = False
        self._columns: dict[str, Column] | None = None  # data that change are no longer this reader's
        _readers.add(self)

    def _open(self, known: _File | None = None) -> tuple[_File, Info]:
        """What the path leads to: `known` itself if that is still the same file."""
        file, i = _File(), _Info(struct_size=C.sizeof(_Info))
        options = _Options(struct_size=C.sizeof(_Options), cache_bytes=(self._cache_mib or _CACHE_MIB) << 20, known=known)
        _call("open", os.fsencode(self._path), C.byref(options), C.byref(file))
        _call("get_info", file, C.byref(i))
        timed, file.columns = i.has_time != 0, i.columns
        return file, Info(i.points, i.bytes, (i.west, i.south, i.east, i.north) if i.points else None, i.time_min if timed else None,
                          i.time_max if timed else None, i.time_step if timed else None, i.segments, i.generation,
                          i.fingerprint.decode(), _described(file, i.tracks - 1).name.decode() if i.tracks else None)

    def _again(self, was: Info, known: _File | None = None) -> tuple[_File, Info]:
        try:
            now = self._open(known)
        except FileNotFoundError:
            raise SnapshotChanged(f"{self._path}, which this dataset has open, isn't there any more") from None
        if now[1] != was:
            raise SnapshotChanged(f"{self._path} is no longer the file that this dataset has open")
        return now

    def check(self) -> None:
        """Raises SnapshotChanged if the path leads to other data than those that answer. The same data in a new file, or with a new
        date, are no change."""
        now = self._now
        if now is not None:
            self._again(now[1], now[0])
        elif self._before is not None:
            self._again(self._before)

    def _opened(self) -> tuple[_File, Info]:
        with self._lock:
            if self._closed:
                raise GpstilesError(f"{self._path} is closed")
            if self._now is None:
                self._now = self._open() if self._before is None else self._again(self._before)
            return self._now

    @property
    def file(self) -> _File:
        """For a call: it stays open as long as somebody has it."""
        return self._opened()[0]

    @property
    def info(self) -> Info:
        return self._opened()[1]

    @property
    def columns(self) -> dict[str, Column]:
        file = self.file
        if self._columns is None:
            self._columns = {c.name: c for c in (_column(file, i) for i in range(file.columns))}
        return self._columns

    def close(self) -> None:
        with self._lock:
            self._closed, self._now = True, None


def _forget_after_fork() -> None:
    """A child process doesn't use what its parent has opened, but opens it again: the same data, or it says so."""
    global _loading
    _loading = threading.Lock()
    for r in list(_readers):
        r._lock = threading.Lock()
        if r._now is not None:
            r._now, r._before = None, r._now[1]


os.register_at_fork(after_in_child=_forget_after_fork)


def _in_whole(c: Column, units: np.ndarray) -> np.ndarray:
    """What so many units of a column's last decimal are."""
    return average(units, 1, c.decimals) if c.decimals else units


def _described(file: _File, index: int) -> _Column:
    c = _Column(struct_size=C.sizeof(_Column))
    _call("get_column", file, index, C.byref(c))
    return c


def _column(file: _File, index: int) -> Column:
    c, at, size = _described(file, index), C.c_void_p(), C.c_uint32()
    name = c.name.decode()
    if c.kind == _NUMBERS:
        low, high = (u / 10 ** c.decimals if c.decimals else u for u in (c.lowest, c.highest))
        return Column(name, c.decimals, low, high, None, c.lowest)
    names = []
    for k in range(1, c.names + 1):
        _call("get_name", file, index, k, C.byref(at), C.byref(size))
        names.append(C.string_at(at, size.value).decode())
    return Column(name, None, None, None, tuple(names))


def _values_of(r: Reader, of: str) -> Column:
    c = r.columns.get(of)
    if c is None:
        raise ValueError(f"of: the points have no column {of!r}, only {', '.join(r.columns) or 'their places and times'}")
    return c


def count(r: Reader, w: _Where) -> int:
    n = C.c_uint64()
    _call("count", r.file, C.byref(w), C.byref(n))
    return n.value


def times_within(r: Reader, w: _Where) -> tuple[int, int]:
    """The file's first and last time, or the question's, if they are nearer."""
    i = r.info
    if i.time_min is None or i.time_max is None:
        raise GpstilesError("the points have no times")
    if not w.use & _TIME:
        return i.time_min, i.time_max
    return max(i.time_min, min(w.t0, i.time_max)), min(i.time_max, max(w.t1, i.time_min))


def histogram(r: Reader, w: _Where, edges: Sequence[Time] | np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    if np.ma.is_masked(edges):
        raise ValueError("an edge is masked")
    if isinstance(edges, np.ndarray) and edges.dtype.kind in "iu":
        big = edges.dtype.kind == "u" and edges.dtype.itemsize == 8
        at = np.array(np.minimum(edges, np.uint64(2 ** 63 - 1)) if big else edges, dtype=np.int64, order="C")
    else:  # an edge between two seconds: the times from the next one on are after it
        at = np.array([max(-2 ** 63, min(2 ** 63 - 1, _seconds(e, up=True))) for e in edges], dtype=np.int64)
    if at.ndim != 1 or at.size < 2 or at.size > 4097:
        raise ValueError("edges are 2 to 4,097 times")
    counts = np.empty(at.size - 1, dtype=np.uint64)
    _call("time_histogram", r.file, C.byref(w), at.ctypes.data_as(C.POINTER(C.c_int64)), at.size,
          counts.ctypes.data_as(C.POINTER(C.c_uint64)))
    return at, counts


def quantiles(r: Reader, w: _Where, q: Shares) -> tuple[np.ndarray, int]:
    share = np.atleast_1d(np.asarray(q, dtype=np.float64))
    if share.ndim != 1 or not 1 <= share.size <= 256:
        raise ValueError("q is one share from 0 to 1, or up to 256 of them")
    share = np.ascontiguousarray(share)
    times, n = np.empty(share.size, dtype=np.int64), C.c_uint64()
    _call("time_quantiles", r.file, C.byref(w), share.ctypes.data_as(C.POINTER(C.c_double)), share.size,
          times.ctypes.data_as(C.POINTER(C.c_int64)), C.byref(n))
    return times, n.value


def _tile_exists(z: int, x: int, y: int) -> None:
    if not 0 <= z <= 24 or not 0 <= x < 1 << z or not 0 <= y < 1 << z:
        raise ValueError(f"no such tile: {z}/{x}/{y}")


def tile(r: Reader, w: _Where, z: int, x: int, y: int) -> tuple[np.ndarray, int]:
    _tile_exists(z, x, y)
    grid, total = np.empty((256, 256), dtype=np.uint64), C.c_uint64()
    _call("tile_counts", r.file, z, x, y, C.byref(w), grid.ctypes.data_as(C.POINTER(C.c_uint64)), C.byref(total))
    return grid, total.value


def tile_sums(r: Reader, w: _Where, z: int, x: int, y: int, of: str) -> Cells:
    _tile_exists(z, x, y)
    c, n, sums = _values_of(r, of), np.empty((256, 256), dtype=np.uint64), np.empty((256, 256), dtype=np.int64)
    _call("tile_sums", r.file, z, x, y, C.byref(w), _word(of), n.ctypes.data_as(C.POINTER(C.c_uint64)), sums.ctypes.data_as(C.POINTER(C.c_int64)),
          C.byref(C.c_uint64()))
    return Cells(n, None, None, sums) if c.names is not None else Cells(n, _in_whole(c, sums), average(sums, n, c.decimals))


def measure(r: Reader, w: _Where, of: str | None, by: str | None, every: int | datetime.timedelta | None) -> Measure:
    c = _values_of(r, of) if of is not None else None
    if by is not None and every is not None:
        raise ValueError("ask for by or every, not both")
    names = r.columns[by].names if by is not None and by in r.columns else None
    if by is not None and names is None:
        some = [name for name, known in r.columns.items() if known.names is not None]
        raise ValueError(f"by: the points have no column of names {by!r}, only {', '.join(some) or 'no names at all'}")
    got = np.empty(len(names) + 1 if names is not None else 65_536 if every is not None else 1, dtype=_SUMS)
    m = _Measure(struct_size=C.sizeof(_Measure), capacity=got.size, of=_word(of) if of is not None else None, by=_word(by) if by is not None else None,
                 every=whole_seconds(every) if every is not None else 0, sums=got.ctypes.data)
    _call("measure_points", r.file, C.byref(w), C.byref(m))
    got, group = got[:m.groups], None
    if names is not None:  # those that have points, the ones without a name last
        some = np.flatnonzero(np.roll(got["points"], -1))
        group = np.array([*names, None], dtype=object)[some]
        got = np.roll(got, -1)[some]
    elif every is not None:
        group = (m.begin + np.arange(m.groups) * whole_seconds(every)).astype("datetime64[s]")
    told: list[np.ndarray | None] = [got["points"], None, None, None, None, None, None]
    if c is not None and c.names is not None:
        told[1], told[6] = got["with_value"], got["sum"]
    elif c is not None:
        n = got["with_value"]
        least, most = (np.where(n == 0, math.nan, average(got[end], 1, c.decimals)) for end in ("least", "most"))
        told[1:6] = n, _in_whole(c, got["sum"]), average(got["sum"], n, c.decimals), least, most
    return Measure(group, *(a if a is None or group is not None else a[0].item() for a in told))


def whole_seconds(every: int | datetime.timedelta) -> int:
    step, rest = divmod(every / datetime.timedelta(seconds=1) if isinstance(every, datetime.timedelta) else every, 1)
    if not 1 <= step < 2 ** 63 or rest != 0:
        raise ValueError("every is a whole number of seconds")
    return int(step)


def edges_every(every: str | int | datetime.timedelta, first: int, last: int) -> np.ndarray:
    """Edges of whole hours, days, weeks (from Monday), months, years or steps of so many seconds, in UTC, around the
    times from first to last."""
    last = max(first, last)
    if isinstance(every, str):
        unit = {"hour": "h", "day": "D", "week": "W", "month": "M", "year": "Y"}.get(every)
        if unit is None:
            raise ValueError(f"every is 'hour', 'day', 'week', 'month', 'year', seconds or a timedelta, not {every!r}")
        shift = 4 * 86400 if unit == "W" else 0  # NumPy's weeks begin on the Thursday of 1970-01-01
        a, b = (np.datetime64(t - shift, "s").astype(f"datetime64[{unit}]") for t in (first, last))
        steps = int((b - a).astype(np.int64)) + 2
        if steps > 4097:
            raise ValueError(f"{steps - 1:,} bins, but 4,096 at most: choose longer ones, or a shorter time")
        return (a + np.arange(steps)).astype("datetime64[s]").astype(np.int64) + shift
    step = whole_seconds(every)
    a, steps = first // step, last // step - first // step + 2
    if steps > 4097:
        raise ValueError(f"{steps - 1:,} bins, but 4,096 at most: choose longer ones, or a shorter time")
    return np.arange(a, a + steps, dtype=np.int64) * step


# ---- Rows ----

class _Scan(_Handle):
    """For one thread, which closes it at the end."""

    _closed_by = "gpstiles_scan_close"

    def __init__(self, other: _Scan | None = None) -> None:
        super().__init__()
        if other is not None:
            _call("scan_fork", other, C.byref(self))

    def next(self, batch: _Batch) -> int:
        if os.getpid() != self._process:
            raise GpstilesError("a scan that began before fork() belongs to the parent process: begin another one")
        return _call("scan_next", self, C.byref(batch))


class Rows:
    """The points that answer a question, in the dataset's order or as tracks. No point is read before one of these is used:

    - anything that reads Arrow streams: `polars.DataFrame(rows)`, `pyarrow.table(rows)`, `duckdb.sql("... FROM rows")`, and
      with the column geometry `geopandas.GeoDataFrame.from_arrow(rows)` or `lonboard.viz(rows)`: one thread, 65,536 rows at a time
    - `for batch in rows`: dicts of NumPy arrays, one after the other
    - `to_numpy()`, `to_arrow()`, `to_pandas()`: everything at once, read by several threads, but tracks by one

    Each of them reads from the beginning. `time` is in UTC, rounded down to `info().time_step`. The columns are always in the
    order lon, lat, time, x, y, row, geometry and those of values. A point without a value has null there in Arrow, NaN or None in
    NumPy, and a missing value in pandas. A stream or a loop that began before a fork() belongs to the parent process.
    """

    def __init__(self, reader: Reader, where: _Where, columns: Sequence[str] | None, every: int | None = None) -> None:
        """`every`: None for the dataset's order; else the points come as tracks, or only the first ones of each name in so many seconds."""
        self._time_step, self._every = reader.info.time_step, every
        timed = self._time_step is not None
        names = tuple(("lon", "lat", "time") if timed else ("lon", "lat")) if columns is None else tuple(columns)
        if columns is None and every is not None and reader.info.tracks is not None:
            names = (*names, reader.info.tracks)
        self._values = {} if set(names) <= set(_COLUMNS) else reader.columns  # all that there are
        there = (*_COLUMNS, *self._values)
        if isinstance(columns, str) or not names or len(set(names)) != len(names) or not set(names) <= set(there):
            raise ValueError(f"columns are a choice of {', '.join(there)}, not {columns!r}")
        if "time" in names and not timed:
            raise GpstilesError("the points have no times")
        self.columns = tuple(c for c in there if c in names)
        self._reader, self._where = reader, where
        self._count: int | None = None

    def _open(self) -> tuple[_Scan, int]:
        scan, most = _Scan(), C.c_uint64()
        if self._every is None:
            _call("scan_open", self._reader.file, C.byref(self._where), C.byref(scan), C.byref(most))
        else:
            _call("scan_tracks", self._reader.file, C.byref(self._where), self._every, C.byref(scan), C.byref(most))
        return scan, most.value

    def __len__(self) -> int:
        if self._count is None and not self._every:
            self._count = count(self._reader, self._where)
        elif self._count is None:  # only the tracks themselves tell
            only = Rows(self._reader, self._where, ["row"], self._every)
            self._count = sum(got["row"].size for _, got in only._read(only._open()[0], 65_536))
        return self._count

    def __repr__(self) -> str:
        points = f"{len(self):,} points" if self._count is not None or not self._every else f"a point every {self._every} seconds"
        return f"Rows({points}: {', '.join(self.columns)})"

    def __array__(self, *args: Any, **kwargs: Any) -> Any:  # or pandas.DataFrame(rows) would make a row of each batch
        raise TypeError("rows have several columns: use to_pandas(), to_numpy() or to_arrow()")

    # ---- As NumPy arrays ----

    def _read(self, scan: _Scan, capacity: int) -> Iterator[tuple[int, dict[str, np.ndarray]]]:
        """The batches of one handle, each with the number of its first row and with no more memory than its rows need."""
        room: dict[str, np.ndarray] | None = None
        try:
            while True:
                if room is None:
                    room = {c: np.empty(capacity, kind) for c, kind in self._read_columns().items()}
                    values = (C.c_void_p * len(self._values))(*(room[c].ctypes.data if c in room else None for c in self._values))
                b = _Batch(struct_size=C.sizeof(_Batch), capacity=capacity, values=C.addressof(values) if len(values) else None,
                           **{c: a.ctypes.data for c, a in room.items() if c in _COLUMNS})
                if scan.next(b) == _DONE:
                    return
                if b.rows > capacity // 2:
                    for a in room.values():
                        a.resize(b.rows, refcheck=False)  # in place: gives the rest back
                    yield b.first_row, room
                    room = None
                else:
                    yield b.first_row, {c: a[:b.rows].copy() for c, a in room.items()}
        finally:
            scan.close()

    def _read_columns(self) -> dict[str, Any]:
        """What the library is asked for: for a value, it gives a number that stands for it, 0 for none."""
        wanted = set(self.columns) | ({"lon", "lat"} if "geometry" in self.columns else set())
        return {c: _COLUMNS[c][1] if c in _COLUMNS else np.uint32 for c in wanted - {"geometry"}}

    def _units(self, name: str, got: np.ndarray) -> np.ndarray:
        """A column's numbers in units of their last decimal. What stands for a point without one has no meaning."""
        return got.astype(np.int64) + (self._values[name]._lowest - 1)

    def _present(self, got: dict[str, np.ndarray], named: Any = lambda names, k: np.array([None, *names], dtype=object)[k]) -> dict[str, Any]:
        out = {}
        for c in self.columns:
            if c == "geometry":
                out[c] = np.column_stack((got["lon"], got["lat"]))
            elif c in self._values:
                v = self._values[c]
                out[c] = (named(v.names, got[c]) if v.names is not None else
                          np.where(got[c] == 0, math.nan, average(self._units(c, got[c]), 1, v.decimals)))
            else:
                out[c] = got[c].view("datetime64[s]") if c == "time" else got[c]
        return out

    def __iter__(self) -> Iterator[dict[str, np.ndarray]]:
        for _, got in self._read(self._open()[0], 65_536):
            yield self._present(got)

    def to_numpy(self, threads: int | None = None) -> dict[str, np.ndarray]:
        """A dict with an array for each column: lon, lat float64, time datetime64[s], x, y uint32, row uint64, geometry
        float64 of shape (n, 2), values float64 or objects (texts). Whole numbers above 2**53 are rounded: to_arrow() has them
        as they are. `threads`: by default up to 8, fewer for few rows, and 1 for tracks."""
        return self._present(self._read_all(threads))

    def _read_all(self, threads: int | None) -> dict[str, np.ndarray]:
        scan, most = self._open()
        n = max(1, threads if threads is not None else min(8, os.cpu_count() or 1, most // 25_000) if self._every is None else 1)
        capacity = max(1, min(most, _PIECE))
        if n == 1:
            parts = list(self._read(scan, capacity))
        else:
            scans = [scan, *(_Scan(scan) for _ in range(n - 1))]
            stop, cancel = _Scan(scan), _library().gpstiles_scan_cancel  # a handle that no thread closes
            with concurrent.futures.ThreadPoolExecutor(n) as pool:
                try:
                    parts = [p for part in pool.map(lambda s: list(self._read(s, capacity)), scans) for p in part]
                finally:  # after an error or Ctrl-C the threads end soon; a second Ctrl-C doesn't wait for them
                    cancel(stop)
        parts.sort(key=lambda p: p[0])
        # A column's pieces go as soon as it is put together: at most one column is in memory twice.
        return {c: np.concatenate([got.pop(c) for _, got in parts]) if parts else np.empty(0, kind)
                for c, kind in self._read_columns().items()}

    # ---- As Arrow ----

    def __arrow_c_stream__(self, requested_schema: Any = None) -> Any:
        scan = self._open()[0]
        capsule, stream = _new_stream()
        stream.scan = scan
        bits = {c: bit for c, (bit, _) in _COLUMNS.items()} | {c: _FIRST_COLUMN << i for i, c in enumerate(self._values)}
        _call("scan_to_arrow", scan, sum(bits[c] for c in self.columns), 0, C.byref(stream))
        scan.value = None  # now it is the stream's
        return capsule

    def to_arrow(self, threads: int | None = None) -> Any:
        """A pyarrow.Table (needs pyarrow). `threads` as in to_numpy()."""
        import pyarrow as pa

        got, arrays, fields = self._read_all(threads), [], []

        def column(name: str, kind: Any) -> Any:  # the NumPy array's own memory
            return pa.Array.from_buffers(kind, len(got[name]), [None, pa.py_buffer(got[name])])

        for c in self.columns:  # the same types and metadata as the stream's, from src/arrow.c
            said = None
            if c == "geometry":
                xy = [pa.field("x", pa.float64(), nullable=False), pa.field("y", pa.float64(), nullable=False)]
                a = pa.StructArray.from_arrays([column("lon", pa.float64()), column("lat", pa.float64())], fields=xy)
                said = {"ARROW:extension:name": "geoarrow.point",
                        "ARROW:extension:metadata": '{"crs":"OGC:CRS84","crs_type":"authority_code"}'}
            elif c == "time":
                a = column(c, pa.timestamp("s", tz="UTC"))
                said = {"gpstiles:time_step": str(self._time_step)}
            elif c in self._values:
                v, none = self._values[c], got[c] == 0
                a = (pa.DictionaryArray.from_arrays(pa.array(got[c].astype(np.int32) - 1, mask=none), pa.array(v.names, pa.string()))
                     if v.names is not None else pa.array(_in_whole(v, self._units(c, got[c])), mask=none))
            else:
                a = column(c, pa.from_numpy_dtype(_COLUMNS[c][1]))
            arrays.append(a)
            fields.append(pa.field(c, a.type, nullable=c in self._values, metadata=said))
        return pa.Table.from_arrays(arrays, schema=pa.schema(fields))

    def to_pandas(self, threads: int | None = None) -> Any:
        """A pandas.DataFrame (needs pandas). `threads` as in to_numpy(). Times are in UTC, and names are categories."""
        import pandas as pd

        if "geometry" in self.columns:
            raise ValueError("pandas has no points: ask for lon and lat, or give the rows to geopandas.GeoDataFrame.from_arrow()")
        got = self._present(self._read_all(threads), lambda names, k: pd.Categorical.from_codes(k.astype(np.int32) - 1, list(names)))
        if "time" in got:
            got["time"] = pd.DatetimeIndex(got["time"], tz="UTC")
        return pd.DataFrame(got, copy=False)


# A PyCapsule with a stream that nobody has taken out yet releases it.
_streams: dict[int, _ArrowStream] = {}  # the memory of those in capsules
_Destructor = C.PYFUNCTYPE(None, C.c_void_p)
_new_capsule = C.PYFUNCTYPE(C.py_object, C.c_void_p, C.c_char_p, _Destructor)(("PyCapsule_New", C.pythonapi))
_capsule_pointer = C.PYFUNCTYPE(C.c_void_p, C.c_void_p, C.c_char_p)(("PyCapsule_GetPointer", C.pythonapi))
_STREAM_NAME = b"arrow_array_stream"


def _drop(capsule: int, pointer: Any = _capsule_pointer, streams: Any = _streams, process: Any = os.getpid, ref: Any = C.byref,
          name: bytes = _STREAM_NAME) -> None:
    stream = streams.pop(pointer(capsule, name))
    if stream.release and process() == stream.scan._process:
        stream.scan.value = None  # its handle belongs to the stream from the moment that the library has written the stream
        stream.release(ref(stream))


# A capsule can live longer than this module's names when Python ends: _drop() has its own, and its machine code always stays.
_drop_capsule = _Destructor(_drop)
C.pythonapi.Py_IncRef(C.py_object(_drop_capsule))


def _new_stream() -> tuple[Any, _ArrowStream]:
    """A capsule and the stream in it, still empty."""
    stream = _ArrowStream()
    at = C.addressof(stream)
    _streams[at] = stream
    return _new_capsule(at, _STREAM_NAME, _drop_capsule), stream

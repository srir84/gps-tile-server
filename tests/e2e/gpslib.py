"""Calls libgpstiles (include/gpstiles.h) through ctypes, for tests/e2e/test_library.py and tests/validate/step-43.sh."""
import ctypes as C
import itertools
import os
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = os.environ.get("GPSTILES_BIN", str(ROOT / "build" / "gpstiles"))
PATH = pathlib.Path(BIN).resolve().parent / "lib" / ("libgpstiles.1.dylib" if sys.platform == "darwin" else "libgpstiles.so.1")
BBOX, POLYGON, TIME = 1, 2, 4


class Error(C.Structure):
    _fields_ = [("code", C.c_int32), ("system_error", C.c_int32), ("message", C.c_char * 248)]


class Where(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("use", C.c_uint32), ("west", C.c_double), ("south", C.c_double), ("east", C.c_double),
                ("north", C.c_double), ("corners", C.POINTER(C.c_double)), ("corner_count", C.c_uint32), ("effort", C.c_uint32),
                ("t0", C.c_int64), ("t1", C.c_int64)]


class Info(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("has_time", C.c_uint32), ("points", C.c_uint64), ("bytes", C.c_uint64),
                ("west", C.c_double), ("south", C.c_double), ("east", C.c_double), ("north", C.c_double), ("time_min", C.c_int64),
                ("time_max", C.c_int64), ("time_step", C.c_uint32), ("segments", C.c_uint32), ("generation", C.c_uint64),
                ("fingerprint", C.c_char * 40)]


class Batch(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("capacity", C.c_uint32), ("lon", C.c_void_p), ("lat", C.c_void_p), ("x", C.c_void_p),
                ("y", C.c_void_p), ("time", C.c_void_p), ("row", C.c_void_p), ("rows", C.c_uint32), ("reserved", C.c_uint32),
                ("first_row", C.c_uint64)]


class Refused(Exception):
    """A negative code from the library."""

    def __init__(self, error):
        super().__init__(f"{error.code}: {error.message.decode()}")
        self.code, self.message = error.code, error.message.decode()


def where(bbox=None, poly=None, t0=None, t1=None, effort=0):
    w = Where(struct_size=C.sizeof(Where), effort=effort)
    if bbox is not None:
        w.use |= BBOX
        w.west, w.south, w.east, w.north = bbox
    if poly is not None:
        w.use |= POLYGON
        flat = list(itertools.chain.from_iterable(poly))
        w.corners, w.corner_count = (C.c_double * len(flat))(*flat), len(poly)
    if t0 is not None:
        w.use |= TIME
        w.t0, w.t1 = t0, t1
    return w


class Dataset:
    lib = None

    def __init__(self, path):
        if Dataset.lib is None:
            Dataset.lib = C.CDLL(str(PATH))
        self.handle = C.c_void_p()
        self._call("gpstiles_open", os.fsencode(str(path)), None, C.byref(self.handle))

    @staticmethod
    def _call(name, *args):
        error = Error()  # one for each call: threads share a dataset
        rc = getattr(Dataset.lib, name)(*args, C.byref(error))
        if rc < 0:
            raise Refused(error)
        return rc

    def __enter__(self):
        return self

    def __exit__(self, *_):
        Dataset.lib.gpstiles_close(self.handle)

    def info(self):
        i = Info(struct_size=C.sizeof(Info))
        self._call("gpstiles_get_info", self.handle, C.byref(i))
        return i

    def verify(self):
        self._call("gpstiles_verify", self.handle)

    def count(self, w=None):
        n = C.c_uint64()
        self._call("gpstiles_count", self.handle, C.byref(w or where()), C.byref(n))
        return n.value

    def histogram(self, edges, w=None):
        counts = (C.c_uint64 * (len(edges) - 1))()
        self._call("gpstiles_time_histogram", self.handle, C.byref(w or where()), (C.c_int64 * len(edges))(*edges), len(edges), counts)
        return list(counts)

    def quantiles(self, shares, w=None):
        times, n = (C.c_int64 * len(shares))(), C.c_uint64()
        self._call("gpstiles_time_quantiles", self.handle, C.byref(w or where()), (C.c_double * len(shares))(*shares), len(shares), times, C.byref(n))
        return list(times) if n.value else None

    def tile(self, z, x, y, w=None):
        counts, total = (C.c_uint64 * 65536)(), C.c_uint64()
        self._call("gpstiles_tile_counts", self.handle, z, x, y, C.byref(w or where()), counts, C.byref(total))
        assert sum(counts) == total.value
        return list(counts)

    def rows(self, w=None, time=False, handles=1, capacity=4096):
        """All rows as (lon, lat) or (lon, lat, time), read by `handles` handles in turn and put into the dataset's order."""
        scans, most = [C.c_void_p()], C.c_uint64()
        self._call("gpstiles_scan_open", self.handle, C.byref(w or where()), C.byref(scans[0]), C.byref(most))
        for _ in range(handles - 1):
            scans.append(C.c_void_p())
            self._call("gpstiles_scan_fork", scans[0], C.byref(scans[-1]))
        lon, lat, when = (C.c_double * capacity)(), (C.c_double * capacity)(), (C.c_int64 * capacity)()
        parts, live = [], list(scans)
        try:
            while live:
                for s in list(live):
                    b = Batch(struct_size=C.sizeof(Batch), capacity=capacity, lon=C.addressof(lon), lat=C.addressof(lat),
                              time=C.addressof(when) if time else None)
                    if self._call("gpstiles_scan_next", s, C.byref(b)) == 1:
                        live.remove(s)
                        continue
                    n = b.rows
                    parts.append((b.first_row, list(zip(lon[:n], lat[:n], when[:n]) if time else zip(lon[:n], lat[:n]))))
        finally:
            for s in scans:
                Dataset.lib.gpstiles_scan_close(s)
        parts.sort(key=lambda p: p[0])
        rows = [r for _, part in parts for r in part]
        assert len(rows) <= most.value, (len(rows), most.value)
        return rows

"""Dataset & managed local HTTP Server wrappers (bounded startup timeout, async stderr drain, Jupyter show())."""
from __future__ import annotations

import atexit
from collections import deque
from collections.abc import Iterable
import datetime
from decimal import Decimal
import html
import http.client
import json
import math
import operator
import os
import pathlib
import select
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import weakref
from typing import Any, NamedTuple, Sequence

import numpy as np

from . import _lib
from ._binary import GpstilesError, ImportStats, find_binary, run_cli
from ._lib import SnapshotChanged
from ._counts import CountsTile, decode_counts
from ._values import Where, conditions

# Race-free, multithread-safe Linux parent-death wrapper: spawned via posix_spawn (NO preexec_fn!),
# arms PR_SET_PDEATHSIG=SIGTERM in a fresh single-threaded process, verifies parent PID, then execv()s
# gpstiles in place (preserving PID/PPID with zero resident wrapper process).
_LINUX_PDEATH_EXEC = (
    "import ctypes, os, signal, sys\n"
    "ppid = int(sys.argv[1])\n"
    "try:\n"
    "    ctypes.CDLL(None).prctl(1, int(signal.SIGTERM), 0, 0, 0)\n"
    "except Exception:\n"
    "    pass\n"
    "if os.getppid() != ppid:\n"
    "    os._exit(0)\n"
    "os.execv(sys.argv[2], sys.argv[2:])\n"
)

_SHOW_RETENTION: list[tuple[Dataset, Server]] = []


def _cleanup_show_retention() -> None:
    for ds, srv in list(_SHOW_RETENTION):
        try:
            srv.stop()
        except Exception:
            pass
        try:
            ds.close()
        except Exception:
            pass
    _SHOW_RETENTION.clear()


atexit.register(_cleanup_show_retention)


def _terminate_proc(proc: subprocess.Popen[str]) -> None:
    if proc.poll() is None:
        try:
            proc.terminate()
        except OSError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                proc.wait(timeout=5)
            except OSError:
                pass
    for stream in (proc.stdout, proc.stderr):
        if stream is not None:
            try:
                stream.close()
            except OSError:
                pass


class _HtmlFrame:
    """Minimal notebook-compatible HTML iframe wrapper (strictly HTML-escaped) when IPython is absent."""

    def __init__(self, src: str, width: str | int, height: str | int, server: Server) -> None:
        if not (src.startswith("http://") or src.startswith("https://")):
            raise ValueError(f"iframe src must use http:// or https:// (got {src!r})")
        self.src = src
        self.width = width
        self.height = height
        self.server = server

    def _repr_html_(self) -> str:
        e_src = html.escape(self.src, quote=True)
        e_w = html.escape(str(self.width), quote=True)
        e_h = html.escape(str(self.height), quote=True)
        return (
            f'<iframe src="{e_src}" width="{e_w}" height="{e_h}" '
            f'referrerpolicy="no-referrer" frameborder="0" '
            f'style="border:1px solid #2b3340;border-radius:8px;"></iframe>'
        )

    def __repr__(self) -> str:
        return f"GpstilesFrame(src={self.src!r}, width={self.width!r}, height={self.height!r})"


_Polygon = Sequence[float] | Sequence[Sequence[float]]


def _coordinate(value: float, *, polygon: bool = False) -> str:
    number = float(value)
    if not math.isfinite(number):
        raise ValueError("coordinates must be finite")
    # Expand the shortest round-trip decimal. Fixed precision can move a boundary.
    shortest = str(number)
    text = format(Decimal(shortest), "f").removesuffix(".0")
    if polygon:
        return text[:24]  # the server's longest number; only one near 0 is longer, and loses less than 1e-20 degrees
    # Bbox accepts exponents and has 127 characters for four coordinates and three commas.
    if len(text) > 31:
        return shortest
    return text


def _area_params(bbox: Sequence[float] | None, poly: _Polygon | None, snapshot: str | None) -> dict[str, str]:
    if (bbox is None) == (poly is None):
        raise ValueError("supply exactly one of bbox and poly")
    if bbox is not None:
        if len(bbox) != 4:
            raise ValueError("bbox must be a 4-tuple (west, south, east, north)")
        params = {"bbox": ",".join(_coordinate(x) for x in bbox)}
    else:
        assert poly is not None
        if len(poly) and isinstance(poly[0], Iterable):
            coords = [x for lon, lat in poly for x in (lon, lat)]
        else:
            coords = list(poly)
        if len(coords) > 2 and coords[:2] == coords[-2:]:  # a closed ring, as in GeoJSON
            del coords[-2:]
        if len(coords) < 6 or len(coords) % 2:
            raise ValueError("poly must contain at least three longitude, latitude pairs")
        params = {"poly": ",".join(_coordinate(x, polygon=True) for x in coords)}
    if snapshot is not None:
        params["snapshot"] = snapshot
    return params


def _more_params(t0: int | None, t1: int | None, where: Where | None, of: str | None = None) -> dict[str, str]:
    if (t0 is None) != (t1 is None):
        raise ValueError("t0 and t1 must both be provided or both omitted")
    params = {} if t0 is None or t1 is None else {"t0": str(int(t0)), "t1": str(int(t1))}
    if where is not None and where != {}:
        params["where"] = conditions(where)
    if of is not None:
        params["of"] = of
    return params


class Server:
    """Managed `gpstiles serve` subprocess (context manager with typed HTTP helpers)."""

    def __init__(
        self,
        paths: Sequence[str | os.PathLike[str] | Dataset],
        *,
        port: int = 0,
        host: str = "127.0.0.1",
        cache_mib: int = 64,
        timeout: int = 10,
        start_timeout: float = 15.0,
        cors: str | None = None,
        allow_host: Sequence[str] | str | None = None,
        allow_frame_origin: str | None = None,
        public_cache: bool = False,
        basemap: str | None = None,
        basemap_credit: str | None = None,
    ) -> None:
        if not paths:
            raise ValueError("serve() requires at least one dataset")
        if len(paths) > 32:
            raise ValueError("gpstiles serve supports at most 32 datasets at once")

        resolved: list[str] = []
        for p in paths:
            if isinstance(p, Dataset):
                resolved.append(str(p.path))
            else:
                resolved.append(os.fspath(p))

        cmd = [
            str(find_binary()),
            "serve",
            "--host",
            host,
            "--port",
            str(int(port)),
            "--timeout",
            str(int(timeout)),
            "--cache-mib",
            str(int(cache_mib)),
        ]
        if cors is not None:
            cmd.extend(["--cors", cors])
        if allow_host is not None:
            hosts = [allow_host] if isinstance(allow_host, str) else list(allow_host)
            for h in hosts:
                cmd.extend(["--allow-host", h])
        if allow_frame_origin is not None:
            cmd.extend(["--allow-frame-origin", allow_frame_origin])
        if public_cache:
            cmd.append("--public-cache")
        if basemap is not None:
            cmd.extend(["--basemap", basemap])
        if basemap_credit is not None:
            cmd.extend(["--basemap-credit", basemap_credit])
        cmd.extend(resolved)

        # Never use preexec_fn (unsafe after fork in multithreaded Jupyter/NumPy/PyArrow processes);
        # on Linux, posix_spawn a tiny single-threaded execv trampoline that sets PR_SET_PDEATHSIG=SIGTERM
        # and immediately replaces itself with gpstiles so abrupt SIGKILL of Python cleans up the server.
        spawn_cmd = (
            [sys.executable, "-I", "-B", "-c", _LINUX_PDEATH_EXEC, str(os.getpid()), *cmd]
            if sys.platform.startswith("linux")
            else cmd
        )
        proc = subprocess.Popen(
            spawn_cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert proc.stdout is not None and proc.stderr is not None

        stderr_tail: deque[str] = deque(maxlen=64)

        def _drain_stderr() -> None:
            try:
                for ln in proc.stderr:  # type: ignore[union-attr]
                    stderr_tail.append(ln)
            except (OSError, ValueError):
                pass

        err_thread = threading.Thread(target=_drain_stderr, daemon=True)
        err_thread.start()

        try:
            deadline = time.monotonic() + max(0.5, float(start_timeout))
            line = ""
            fd = proc.stdout.fileno()
            buf = bytearray()
            while True:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise GpstilesError(
                        f"gpstiles serve timed out after {start_timeout:.1f}s waiting for startup banner",
                        stderr="".join(stderr_tail),
                        cmd=cmd,
                    )
                rlist, _, _ = select.select([fd], [], [], min(0.25, rem))
                if not rlist:
                    if proc.poll() is not None:
                        break
                    continue
                ch = os.read(fd, 1)
                if not ch:
                    break
                if ch == b"\n":
                    line = buf.decode("utf-8", errors="replace").strip()
                    break
                buf.extend(ch)
                if len(buf) > 4096:
                    break

            if not line.startswith("gpstiles serve: http://"):
                _terminate_proc(proc)
                err_thread.join(timeout=2)
                err = "".join(stderr_tail)
                raise GpstilesError(
                    f"gpstiles serve failed to start: {err.strip() or line}",
                    returncode=proc.returncode,
                    stderr=err,
                    stdout=line,
                    cmd=cmd,
                )

            self._proc = proc
            self._cmd = tuple(cmd)
            self._connect_host = "127.0.0.1" if host == "0.0.0.0" else host
            self.port = int(line.rsplit(":", 1)[1].rstrip("/"))
            self.url = f"http://{self._connect_host}:{self.port}"
            self.allow_frame_origin = allow_frame_origin
            self.basemap = (basemap, basemap_credit)
            self._requested_port = int(port)
            self._dataset_ids = [pathlib.Path(p).stem for p in resolved]
            self._finalizer = weakref.finalize(self, _terminate_proc, proc)
        except BaseException:
            _terminate_proc(proc)
            err_thread.join(timeout=2)
            raise

    def is_running(self) -> bool:
        return self._proc.poll() is None

    def stop(self) -> None:
        """Stop the gpstiles serve process (idempotent)."""
        if self._finalizer.alive:
            self._finalizer()

    def __enter__(self) -> Server:
        return self

    def __exit__(self, *exc: Any) -> None:
        self.stop()

    def _resolve_id(self, dataset_id: str | None) -> str:
        if dataset_id is not None:
            return dataset_id
        if len(self._dataset_ids) == 1:
            return self._dataset_ids[0]
        raise ValueError(f"dataset_id is required when serving multiple datasets ({self._dataset_ids})")

    def _request(
        self,
        path: str,
        *,
        method: str = "GET",
        headers: dict[str, str] | None = None,
    ) -> tuple[int, dict[str, str], bytes]:
        conn = http.client.HTTPConnection(self._connect_host, self.port, timeout=30)
        try:
            conn.request(method, path, headers=headers or {})
            resp = conn.getresponse()
            body = resp.read()
            hdrs = {k.lower(): v for k, v in resp.getheaders()}
            if resp.status == 409:
                raise SnapshotChanged(f"HTTP 409 for {path}: {body.decode('utf-8', errors='replace').strip()}")
            return resp.status, hdrs, body
        finally:
            conn.close()

    def _get_json(self, path: str) -> Any:
        st, _, body = self._request(path)
        if st != 200:
            raise GpstilesError(f"HTTP {st} for {path}: {body.decode('utf-8', errors='replace').strip()}")
        return json.loads(body)

    def datasets(self) -> list[dict[str, Any]]:
        return list(self._get_json("/api/datasets")["datasets"])

    def dataset(self, dataset_id: str | None = None) -> dict[str, Any]:
        ds_id = self._resolve_id(dataset_id)
        return dict(self._get_json(f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}"))

    def tilejson(self, dataset_id: str | None = None) -> dict[str, Any]:
        ds_id = self._resolve_id(dataset_id)
        return dict(self._get_json(f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}/tilejson.json"))

    def count(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        snapshot: str | None = None,
        t0: int | None = None,
        t1: int | None = None,
        where: Where | None = None,
        dataset_id: str | None = None,
    ) -> int:
        """Count points in bbox or poly. Supply poly as lon, lat pairs or flat coordinates.
        Pass dataset()["v"] as snapshot to raise SnapshotChanged if the version changes.
        `where`: only points with these values, as in Dataset.
        """
        params = _area_params(bbox, poly, snapshot) | _more_params(t0, t1, where)
        ds_id = self._resolve_id(dataset_id)
        q = urllib.parse.urlencode(params)
        return int(self._get_json(f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}/count?{q}")["count"])

    def histogram(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        snapshot: str | None = None,
        bins: int = 64,
        dataset_id: str | None = None,
    ) -> dict[str, Any]:
        """Bin points by time in bbox or poly. Supply poly as lon, lat pairs or flat coordinates.
        Pass dataset()["v"] as snapshot to raise SnapshotChanged if the version changes.
        """
        params = _area_params(bbox, poly, snapshot)
        ds_id = self._resolve_id(dataset_id)
        params["bins"] = str(int(bins))
        q = urllib.parse.urlencode(params)
        return dict(self._get_json(f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}/histogram?{q}"))

    def values(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        of: str | None = None,
        by: str | None = None,
        limit: int | None = None,
        every: int | datetime.timedelta | None = None,
        where: Where | None = None,
        t0: int | None = None,
        t1: int | None = None,
        snapshot: str | None = None,
        dataset_id: str | None = None,
    ) -> dict[str, Any]:
        """What Dataset.measure() tells, as the server's JSON (`/values`): "points", "with_value", "sum", "avg", "least" and "most",
        or for a column of names "different"; or "groups" of them with a "name" or a "start". `limit`: with `by`, only so many
        names, those with the most points first (with `of`, the most that have a value), and last of all the points without a name.
        "different" then tells how many names there are, and "groups_in_all" counts the points without a name, too, if there are any."""
        params = _more_params(t0, t1, where, of)
        if bbox is not None or poly is not None:
            params |= _area_params(bbox, poly, None)
        if snapshot is not None:
            params["snapshot"] = snapshot
        if by is not None:
            params["by"] = by
        if limit is not None:
            params["limit"] = str(operator.index(limit))
        if every is not None:
            params["every"] = str(_lib.whole_seconds(every))
        ds_id = self._resolve_id(dataset_id)
        return dict(self._get_json(f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}/values?{urllib.parse.urlencode(params)}"))

    def counts_tile(
        self,
        z: int,
        x: int,
        y: int,
        *,
        t0: int | None = None,
        t1: int | None = None,
        where: Where | None = None,
        of: str | None = None,
        v: str | None = None,
        dataset_id: str | None = None,
    ) -> CountsTile:
        """The points in each of a map tile's cells. With `of`, a column: those that have a value in it, and what these numbers add
        up to, or how many different names they are."""
        ds_id = self._resolve_id(dataset_id)
        params = _more_params(t0, t1, where, of)
        if v is not None:
            params["v"] = v
        qs = ("?" + urllib.parse.urlencode(params)) if params else ""
        path = f"/tiles/{urllib.parse.quote(ds_id, safe='')}/{int(z)}/{int(x)}/{int(y)}.counts{qs}"
        st, _, body = self._request(path)
        if st != 200:
            raise GpstilesError(f"HTTP {st} for {path}: {body.decode('utf-8', errors='replace').strip()}")
        return decode_counts(body)

    def export_csv(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        snapshot: str | None = None,
        limit: int = 100000,
        t0: int | None = None,
        t1: int | None = None,
        where: Where | None = None,
        include_time: bool = False,
        include_values: bool = False,
        by_track: bool = False,
        every: int | datetime.timedelta | None = None,
        dataset_id: str | None = None,
    ) -> str:
        """Export points as CSV in bbox or poly. Supply poly as lon, lat pairs or flat coordinates.
        Pass dataset()["v"] as snapshot to raise SnapshotChanged if the version changes.
        `by_track`: name by name, as Dataset.tracks() gives them with `every`; then they may also come from everywhere.
        """
        params = _more_params(t0, t1, where)
        if bbox is not None or poly is not None or not by_track:
            params |= _area_params(bbox, poly, None)
        if snapshot is not None:
            params["snapshot"] = snapshot
        if by_track:
            params["order"] = "track"
        if every is not None:
            params["every"] = str(_lib.whole_seconds(every))
        ds_id = self._resolve_id(dataset_id)
        params["limit"] = str(operator.index(limit))
        if include_time:
            params["include_time"] = "1"
        if include_values:
            params["include_values"] = "1"
        q = urllib.parse.urlencode(params)
        path = f"/api/datasets/{urllib.parse.quote(ds_id, safe='')}/export.csv?{q}"
        st, _, body = self._request(path)
        if st != 200:
            raise GpstilesError(f"HTTP {st} for {path}: {body.decode('utf-8', errors='replace').strip()}")
        return body.decode("utf-8")


class Histogram(NamedTuple):
    """counts[i] points have edges[i] <= time < edges[i + 1]."""

    edges: np.ndarray  # datetime64[s], UTC
    counts: np.ndarray  # uint64, one fewer


class Dataset:
    """A `.gpt2` or `.gpsm` file (`.gpt`, version 1: only serve(), show() and verify()).

    count(), measure(), histogram(), quantiles(), tile(), rows() and tracks() are answered in this process, exactly, by any
    number of threads at once. They see the file as it was at the first question; after a fork(), a child process gets SnapshotChanged if
    those data aren't there any more. A place is `bbox` (west, south, east, north) or `poly` (3 to 64 corners as lon, lat pairs, closed or
    not), and without one it is everywhere. `t0` and `t1`, both included, are Unix seconds, datetime or datetime64 objects;
    without a zone they are in UTC, and a datetime64 that is only a day is that day's first second, also as `t1`.

    If the points have values (`columns`), `where` says which ones count: {"type": ["Tanker", "Cargo"], "speed": (0.5, None)}. For
    each of these columns that is a name, a number, a range (low, high) in which None is an open end, None for the points that have no
    value, or a list of these. Or a text, as on the command line and in a map's address: "type:Tanker,Cargo;speed:0.5..".

    A polygon, a question about values, or tracks that need too much work raise LimitError: `effort`, up to 1000, allows so many
    times more.
    """

    def __init__(
        self,
        path: str | os.PathLike[str],
        *,
        stats: ImportStats | None = None,
        cache_mib: int | None = None,
        _owned_tmpdir: tempfile.TemporaryDirectory[str] | None = None,
    ) -> None:
        self.path = pathlib.Path(path).resolve()
        if not self.path.is_file():
            raise FileNotFoundError(f"dataset file not found: {self.path}")
        self.id = self.path.stem
        self.stats = stats
        self._owned_tmpdir = _owned_tmpdir
        self._show_server: Server | None = None
        self._reader = _lib.Reader(self.path, cache_mib)
        if _owned_tmpdir is not None:
            self._tmp_finalizer: weakref.finalize | None = weakref.finalize(self, _owned_tmpdir.cleanup)
        else:
            self._tmp_finalizer = None

    def info(self) -> _lib.Info:
        """How many points, where and when, and the fingerprint of the data."""
        return self._reader.info

    @property
    def columns(self) -> dict[str, _lib.Column]:
        """The values that points have, by their column's name; empty if they have none."""
        return dict(self._reader.columns)

    def count(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        where: Where | None = None,
        effort: int = 1,
    ) -> int:
        """How many points are there."""
        return _lib.count(self._reader, _lib.make_where(bbox, poly, t0, t1, effort, where))

    def measure(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        of: str | None = None,
        by: str | None = None,
        every: int | datetime.timedelta | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        where: Where | None = None,
        effort: int = 1,
    ) -> _lib.Measure:
        """The number of points, and the sum, average, least and most of the column of numbers `of`, or exactly how many `different`
        names they have in the category `of`: over all points of the question, or in groups. `by`: a column of names, for each name that
        some of these points have. `every`: so many seconds or a timedelta; the first group begins at `t0`, or without it at a multiple
        of `every` since 1970, so that days begin at midnight in UTC."""
        return _lib.measure(self._reader, _lib.make_where(bbox, poly, t0, t1, effort, where), of, by, every)

    def histogram(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        every: str | int | datetime.timedelta | None = None,
        edges: Sequence[_lib.Time] | np.ndarray | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        effort: int = 1,
    ) -> Histogram:
        """The points along time, in up to 4,096 bins: `every` "hour", "day", "week" (from Monday), "month", "year", so many
        seconds or a timedelta, all in UTC; or between `edges` of your own. Of points with certain values: measure(every=...)."""
        if (every is None) == (edges is None):
            raise ValueError("supply either every or edges")
        w = _lib.make_where(bbox, poly, t0, t1, effort)
        at, counts = _lib.histogram(self._reader, w,
                                    edges if edges is not None else _lib.edges_every(every, *_lib.times_within(self._reader, w)))
        return Histogram(at.view("datetime64[s]"), counts)

    def quantiles(
        self,
        q: float | Sequence[float] = 0.5,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        effort: int = 1,
    ) -> Any:
        """The first time that a share q of the points has reached: 0.5 is the median. One datetime64, or an array for up to
        256 shares; NaT if there are no points. As SQL's percentile_disc."""
        times, n = _lib.quantiles(self._reader, _lib.make_where(bbox, poly, t0, t1, effort), q)
        out = times.view("datetime64[s]") if n else np.full(times.size, "NaT", dtype="datetime64[s]")
        return out[0] if np.ndim(q) == 0 else out

    def tile(
        self,
        z: int,
        x: int,
        y: int,
        *,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        where: Where | None = None,
        of: str | None = None,
        effort: int = 1,
    ) -> Any:
        """The points in each of the 256 x 256 cells of a map tile: a uint64 array [row from the north, column]. With `of`, a column:
        a gpstiles.Cells, whose `avg` is what the numbers in each cell are on average, and `different` how many names they are."""
        w = _lib.make_where(None, None, t0, t1, effort, where)
        return _lib.tile(self._reader, w, z, x, y)[0] if of is None else _lib.tile_sums(self._reader, w, z, x, y, of)

    def rows(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        columns: Sequence[str] | None = None,
        where: Where | None = None,
        effort: int = 1,
    ) -> _lib.Rows:
        """The points themselves, for Arrow, NumPy, pandas, Polars, DuckDB: see Rows. `columns`: some of "lon", "lat", "time",
        "x", "y" (32-bit positions on the map), "row" (the point's number), "geometry" (GeoArrow points) and those of the points'
        values; by default lon, lat and time."""
        return _lib.Rows(self._reader, _lib.make_where(bbox, poly, t0, t1, effort, where), columns)

    def tracks(
        self,
        bbox: Sequence[float] | None = None,
        *,
        poly: _Polygon | None = None,
        t0: _lib.Time | None = None,
        t1: _lib.Time | None = None,
        every: int | datetime.timedelta | None = None,
        columns: Sequence[str] | None = None,
        where: Where | None = None,
        effort: int = 1,
    ) -> _lib.Rows:
        """The same points, name by name of the category that `info().tracks` names, and each one's in the order of time: where a ship
        was, then the next one. `every`: only the first point of each in so many seconds or a timedelta. `columns` as for rows(); by
        default lon, lat, time and that category; "row" is a point's number in this order. The file must have been made with
        `tracks=`. Quick for a few names, `where={"ship": "367488370"}`, however many points there are."""
        return _lib.Rows(self._reader, _lib.make_where(bbox, poly, t0, t1, effort, where), columns, _lib.whole_seconds(every) if every is not None else 0)

    def verify(self) -> str:
        """Run `gpstiles verify` on the file and return its summary line, or raise GpstilesError. If other data have taken its
        place since the first question, it raises SnapshotChanged: questions are still answered from the old ones."""
        self._reader.check()
        summary = run_cli(["verify", str(self.path)]).stdout.strip()
        self._reader.check()
        return summary

    def serve(
        self,
        *,
        port: int = 0,
        host: str = "127.0.0.1",
        cache_mib: int = 64,
        timeout: int = 10,
        cors: str | None = None,
        allow_host: Sequence[str] | str | None = None,
        allow_frame_origin: str | None = None,
        public_cache: bool = False,
        basemap: str | None = None,
        basemap_credit: str | None = None,
    ) -> Server:
        """Start a managed `gpstiles serve` process serving this dataset. See serve() for `basemap`."""
        return Server(
            [self],
            port=port,
            host=host,
            cache_mib=cache_mib,
            timeout=timeout,
            cors=cors,
            allow_host=allow_host,
            allow_frame_origin=allow_frame_origin,
            public_cache=public_cache,
            basemap=basemap,
            basemap_credit=basemap_credit,
        )

    def show(
        self,
        *,
        height: int | str = 600,
        width: int | str = "100%",
        allow_frame_origin: str | None = "http://localhost:8888",
        port: int = 0,
        basemap: str | None = None,
        basemap_credit: str | None = None,
    ) -> Any:
        """Display the interactive map in a Jupyter / VS Code notebook via an opt-in loopback iframe. See serve() for `basemap`."""
        need_restart = (
            self._show_server is None
            or not self._show_server.is_running()
            or self._show_server.allow_frame_origin != allow_frame_origin
            or self._show_server.basemap != (basemap, basemap_credit)
            or (port != 0 and self._show_server.port != port)
        )
        if need_restart:
            if self._show_server is not None:
                self._show_server.stop()
            self._show_server = self.serve(
                port=port, allow_frame_origin=allow_frame_origin, basemap=basemap, basemap_credit=basemap_credit
            )

        assert self._show_server is not None
        # Retain (self, server) so one-liner `gt.from_numpy(...).show()` in Jupyter keeps the preview
        # server alive until ds.close() or interpreter exit (even when IPython's IFrame drops references).
        _SHOW_RETENTION[:] = [(d, s) for (d, s) in _SHOW_RETENTION if s.is_running() and d is not self]
        _SHOW_RETENTION.append((self, self._show_server))
        src = f"{self._show_server.url}/"
        try:
            from IPython.display import IFrame

            frame = IFrame(src=src, width=width, height=height)
            frame._gpstiles_owner = (self, self._show_server)  # type: ignore[attr-defined]
            return frame
        except ImportError:
            return _HtmlFrame(src=src, width=width, height=height, server=self._show_server)

    def close(self) -> None:
        """Stop any notebook preview server and clean up any temporary directory owned by this Dataset."""
        _SHOW_RETENTION[:] = [(d, s) for (d, s) in _SHOW_RETENTION if d is not self]
        if self._show_server is not None:
            self._show_server.stop()
            self._show_server = None
        self._reader.close()
        if self._tmp_finalizer is not None and self._tmp_finalizer.alive:
            self._tmp_finalizer()

    def __enter__(self) -> Dataset:
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()

    def __repr__(self) -> str:
        return f"Dataset(path={str(self.path)!r}, id={self.id!r})"


def open(path: str | os.PathLike[str], *, cache_mib: int | None = None) -> Dataset:  # noqa: A001
    """Open an existing `.gpt2` or `.gpsm` file (or a `.gpt`). `cache_mib`: the most memory for blocks that were read. By
    default 256, which is always enough."""
    return Dataset(path, cache_mib=cache_mib)


def serve(
    *datasets: str | os.PathLike[str] | Dataset,
    port: int = 0,
    host: str = "127.0.0.1",
    cache_mib: int = 64,
    timeout: int = 10,
    cors: str | None = None,
    allow_host: Sequence[str] | str | None = None,
    allow_frame_origin: str | None = None,
    public_cache: bool = False,
    basemap: str | None = None,
    basemap_credit: str | None = None,
) -> Server:
    """Serve up to 32 datasets together on one managed local `gpstiles serve` port.

    `basemap`: the map's background from another tile server ("https://tiles.example.org/{z}/{x}/{y}.png"), or "none": the
    page then asks no other host for anything. By default it is OpenStreetMap. `basemap_credit`: what the map names as its
    source (the host if not given).
    """
    return Server(
        datasets,
        port=port,
        host=host,
        cache_mib=cache_mib,
        timeout=timeout,
        cors=cors,
        allow_host=allow_host,
        allow_frame_origin=allow_frame_origin,
        public_cache=public_cache,
        basemap=basemap,
        basemap_credit=basemap_credit,
    )

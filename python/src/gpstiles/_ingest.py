"""Streaming NumPy / PyArrow / GeoParquet / DuckDB ingestion into `gpstiles import --raw` + `build`."""
from __future__ import annotations

import json
import math
import operator
import os
import pathlib
import re
import struct
import subprocess
import tempfile
import threading
import uuid
from typing import Any, Callable, Iterable, Iterator, Mapping, Sequence

import numpy as np

from ._binary import GpstilesError, ImportStats, find_binary, parse_import_stats, run_cli
from ._server import Dataset
from ._values import Category, Number, decimal

_INT64_MIN = np.iinfo(np.int64).min
_INT64_MAX = np.iinfo(np.int64).max
_BATCH_ROWS = 1_000_000
_DT64_DIVISORS = {"s": 1, "ms": 1_000, "us": 1_000_000, "ns": 1_000_000_000}
_DT64_MULTS = {"s": 1, "m": 60, "h": 3600, "D": 86400, "W": 7 * 86400}
_UNSET = object()

# Strict WKB / EWKB Point type whitelist: wtype -> (exact_byte_length, has_srid)
_WKB_POINT_SPECS: dict[int, tuple[int, bool]] = {
    1: (21, False),           # ISO/OGC 2D Point
    1001: (29, False),        # ISO Point Z
    2001: (29, False),        # ISO Point M
    3001: (37, False),        # ISO Point ZM
    0x80000001: (29, False),  # EWKB Point Z
    0x40000001: (29, False),  # EWKB Point M
    0xC0000001: (37, False),  # EWKB Point ZM
    0x20000001: (25, True),   # EWKB 2D Point + SRID
    0xA0000001: (33, True),   # EWKB Point Z + SRID
    0x60000001: (33, True),   # EWKB Point M + SRID
    0xE0000001: (41, True),   # EWKB Point ZM + SRID
}


def _missing(v: Any) -> bool:
    return v is None or type(v).__name__ == "NAType" or isinstance(v, (float, np.floating)) and v != v


def _to_f64_1d(arr: Any, name: str) -> np.ndarray:
    """Convert a 1D array-like (including None / MaskedArray of ints) to little-endian float64 with nulls -> NaN."""
    if isinstance(arr, np.ma.MaskedArray):
        mask = np.ma.getmaskarray(arr)
        vals = np.asarray(arr.data, dtype="<f8")
        if vals.ndim != 1:
            raise ValueError(f"{name} must be 1-dimensional (got shape {vals.shape})")
        if np.any(mask):
            vals = vals.copy()
            vals[mask] = np.nan
        return vals
    a = np.asarray(arr)
    if a.ndim != 1:
        raise ValueError(f"{name} must be 1-dimensional (got shape {a.shape})")
    if len(a) == 0:
        return np.empty(0, dtype="<f8")
    if a.dtype == object:
        return np.array([np.nan if _missing(v) else float(v) for v in a], dtype="<f8")
    return np.asarray(a, dtype="<f8")


def _numpy_time_to_i64_sec(arr: Any) -> np.ndarray:
    """Convert a 1D timestamp array (datetime64 any unit/endian or int epoch seconds; NaT/None/mask -> INT64_MIN)."""
    if isinstance(arr, np.ma.MaskedArray):
        mask = np.ma.getmaskarray(arr)
        sec = _numpy_time_to_i64_sec(np.asarray(arr.data))
        if np.any(mask):
            sec = sec.copy()
            sec[mask] = _INT64_MIN
        return sec

    a = np.asarray(arr)
    if a.ndim != 1:
        raise ValueError(f"time must be 1-dimensional (got shape {a.shape})")
    if len(a) == 0:
        return np.empty(0, dtype="<i8")

    if a.dtype == object:
        out = np.empty(len(a), dtype="<i8")
        for idx, val in enumerate(a):
            if val is None:
                out[idx] = _INT64_MIN
            elif isinstance(val, (bool, np.bool_)):
                raise TypeError("time cannot contain booleans")
            elif isinstance(val, (int, np.integer)):
                iv = int(val)
                out[idx] = iv if _INT64_MIN < iv <= _INT64_MAX else _INT64_MIN
            elif isinstance(val, np.datetime64):
                out[idx] = _numpy_time_to_i64_sec(np.array([val]))[0]
            else:
                raise TypeError(f"unsupported time element type: {type(val).__name__}")
        return out

    if np.issubdtype(a.dtype, np.datetime64):
        # Normalize byte order to native/little-endian BEFORE viewing raw int64 ticks (handles >M8[ns]!).
        a_le = a.astype(a.dtype.newbyteorder("<"), copy=False)
        unit, step = np.datetime_data(a_le.dtype)
        nat = np.isnat(a_le)
        raw = a_le.view("<i8")
        if unit in _DT64_DIVISORS:
            div = _DT64_DIVISORS[unit]
            if step == 1:
                sec = (raw // div).astype("<i8", copy=False)
            else:
                sec = np.empty(len(raw), dtype="<i8")
                for i in range(len(raw)):
                    if nat[i]:
                        sec[i] = _INT64_MIN
                    else:
                        v = (int(raw[i]) * step) // div
                        sec[i] = v if _INT64_MIN < v <= _INT64_MAX else _INT64_MIN
                return sec
        elif unit in _DT64_MULTS:
            mult = _DT64_MULTS[unit] * step
            lim_hi = _INT64_MAX // mult
            lim_lo = -(_INT64_MAX // mult)
            bad = nat | (raw > lim_hi) | (raw < lim_lo)
            safe = np.where(bad, np.int64(0), raw)
            sec = (safe * np.int64(mult)).astype("<i8", copy=False)
            if np.any(bad):
                sec = sec.copy()
                sec[bad] = _INT64_MIN
            return sec
        else:
            # Coarse calendar units (Y, M): strictly bound before casting to datetime64[s] so
            # extreme years/months never wrap mod 2^64 into valid timestamps!
            sec = np.full(len(a_le), _INT64_MIN, dtype="<i8")
            max_abs = (200_000_000 if unit == "Y" else 2_400_000_000) // max(1, step)
            valid_idx = np.nonzero((~nat) & (raw >= -max_abs) & (raw <= max_abs))[0]
            if len(valid_idx) > 0:
                conv = a_le[valid_idx].astype("datetime64[s]").view("<i8")
                sec[valid_idx] = conv
            return sec
        if np.any(nat):
            sec = sec.copy()
            sec[nat] = _INT64_MIN
        return sec

    if np.issubdtype(a.dtype, np.timedelta64):
        raise TypeError(f"time cannot be timedelta64 (got {a.dtype})")

    if a.dtype == np.bool_ or np.issubdtype(a.dtype, np.floating):
        raise TypeError(f"time must be integer Unix seconds or datetime64 (got {a.dtype})")

    if np.issubdtype(a.dtype, np.unsignedinteger):
        over = a > np.uint64(_INT64_MAX)
        sec = a.astype("<i8")
        if np.any(over):
            sec = sec.copy()
            sec[over] = _INT64_MIN
        return sec

    if np.issubdtype(a.dtype, np.signedinteger):
        return np.asarray(a, dtype="<i8")

    raise TypeError(f"unsupported time dtype: {a.dtype}")


def _pack_batch(lon: np.ndarray, lat: np.ndarray, ts: np.ndarray | None, *values: np.ndarray) -> bytes:
    """Records of doubles, with the time as an integer (FORMAT.md §2.4)."""
    fields = [lon, lat] if ts is None else [lon, lat, ts, *values]
    rec = np.empty(len(lon), dtype=[(str(i), "<i8" if i == 2 else "<f8") for i in range(len(fields))])
    for i, field in enumerate(fields):
        rec[str(i)] = field
    return rec.tobytes()


# ---- Columns of values ----

def _name(v: Any) -> str | None:
    """What a value of a category is called; None if there is none."""
    if isinstance(v, str) or v is None:
        return v
    if isinstance(v, (bool, np.bool_)):
        return "true" if v else "false"
    if _missing(v):
        return None
    if isinstance(v, (int, np.integer)) or isinstance(v, (float, np.floating)) and v.is_integer():  # 70.0: pandas' whole number
        return str(int(v))
    raise TypeError(f"the names of a category are texts, whole numbers or booleans, not {v!r}")


class _Names(dict):
    """The number that stands for each name of a category in the importer's records: 1 for the first name that comes, 0 for none, and
    infinity for a text that can't be a name (FORMAT.md §2.4)."""

    _PLAIN = re.compile("[^\0-\x1f\x7f-\x9f\ud800-\udfff]+")

    def __init__(self, column: str, most: int) -> None:
        super().__init__({None: 0.0, "": 0.0})
        self.column, self.most, self.all = column, operator.index(most), []

    def __missing__(self, name: str) -> float:
        number = math.inf
        if self._PLAIN.fullmatch(name) and len(name.encode()) <= 200:
            if len(self.all) == self.most:
                raise GpstilesError(f"column {self.column} has more than {self.most} different names: {', '.join(self.all[:5])}, ...")
            self.all.append(name)
            number = float(len(self.all))
        self[name] = number
        return number

    def of_array(self, a: np.ndarray) -> np.ndarray:
        texts = a.tolist()
        return np.fromiter(map(self.__getitem__, texts if a.dtype.kind == "U" else map(_name, texts)), "<f8", len(texts))

    def of_arrow(self, col: Any, pa: Any) -> np.ndarray:
        is_ = pa.types
        if is_.is_null(col.type):
            return np.zeros(len(col), "<f8")
        if not is_.is_dictionary(col.type):
            if "string" in str(col.type):
                col = col.cast(pa.large_string())  # of all the kinds of strings, one that can be encoded
            elif not (is_.is_integer(col.type) or is_.is_boolean(col.type) or is_.is_floating(col.type)):
                raise TypeError(f"the names of a category are texts, whole numbers or booleans, not {col.type}")
            col = col.dictionary_encode()
        names = [_name(v) for v in col.dictionary.to_pylist()] + [None]  # the last one for nulls
        at = col.indices.cast(pa.int64()).fill_null(len(names) - 1).to_numpy(zero_copy_only=False)
        numbers = np.zeros(len(names), "<f8")
        for i in np.flatnonzero(np.bincount(at, minlength=len(names))).tolist():  # not a dictionary's names that no row has
            numbers[i] = self[names[i]]
        return numbers[at]


def _as_written(x: np.ndarray, was: np.dtype, decimals: int) -> np.ndarray:
    """In 32 bits, 12.3 is 12.30000019. Here it is 12.3 again: the shortest number, with at least so many decimals, that is the
    same one in the type that it was kept in."""
    if was.kind != "f" or was.itemsize >= 8:
        return x
    x, left = x.copy(), np.flatnonzero(np.isfinite(x))
    with np.errstate(over="ignore"):
        for k in range(decimals, 10):
            near = np.rint(x[left] * 10.0**k) / 10.0**k
            same = near.astype(was) == x[left].astype(was)
            x[left[same]] = near[same]
            left = left[~same]
    return x


class _Columns:
    """The columns of values that a file gets."""

    def __init__(self, values: Mapping[str, Number | Category] | None, time: Any) -> None:
        self.all = dict(values or {})
        if self.all and time is None:
            raise ValueError("values need the points' times: give time, too")
        for name, v in self.all.items():
            if not isinstance(v, (Number, Category)):
                raise TypeError(f"values: is {name!r} a gpstiles.Number(source, decimals=...) or a gpstiles.Category(source)?")
            if isinstance(v, Number) and (v.low is None) != (v.high is None):
                raise ValueError(f"values: {name!r} wants both low and high, or neither")
        self.names = {name: _Names(name, v.most) for name, v in self.all.items() if isinstance(v, Category)}

    def of_array(self, name: str, a: np.ndarray) -> np.ndarray:
        """The importer's field for a part of a column."""
        v = self.all[name]
        return self.names[name].of_array(a) if isinstance(v, Category) else _as_written(_to_f64_1d(a, name), a.dtype, v.decimals)

    def of_arrow(self, name: str, col: Any, pa: Any) -> np.ndarray:
        v, col = self.all[name], _unwrap_extension(col, pa)
        if isinstance(v, Category):
            return self.names[name].of_arrow(col, pa)
        was = {"halffloat": "f2", "float": "f4"}.get(str(col.type), "f8")
        return _as_written(_arrow_col_to_f64(col, pa), np.dtype(was), v.decimals)

    def options(self, names: pathlib.Path) -> list[str]:
        out = []
        for field, (name, v) in enumerate(self.all.items(), 4):
            if isinstance(v, Category):
                out += ["--category", f"{name}={field}:{operator.index(v.most)}"]
            else:
                span = "" if v.low is None else f":{decimal(v.low)}..{decimal(v.high)}"
                out += ["--value", f"{name}={field}:{operator.index(v.decimals)}{span}"]
        return [*out, "--names", str(names)] if self.names else out

    def write_names(self, path: pathlib.Path) -> None:
        """When the last record is on its way: the importer reads them after it."""
        path.write_bytes("".join("".join(f"{n}\n" for n in names.all) + "\n" for names in self.names.values()).encode())


def _check_out_path(
    out: str | os.PathLike[str] | None,
    *,
    fmt: str,
    overwrite: bool,
) -> tuple[pathlib.Path, tempfile.TemporaryDirectory[str] | None]:
    if out is None:
        owned_tmpdir = tempfile.TemporaryDirectory(prefix="gpstiles-ds-")
        ext = "gpt2" if fmt == "v2" else "gpt"
        # Unique valid server ID ([a-z0-9_-]{1..32}) so multiple temp datasets can be served together!
        uid = f"ds_{uuid.uuid4().hex[:12]}"
        return pathlib.Path(owned_tmpdir.name) / f"{uid}.{ext}", owned_tmpdir
    out_path = pathlib.Path(out)
    if (out_path.exists() or out_path.is_symlink()) and not overwrite:
        raise FileExistsError(f"output already exists (pass overwrite=True to replace): {out_path}")
    return out_path, None


def _publish_built_file(staged_path: pathlib.Path, out_path: pathlib.Path, *, overwrite: bool) -> None:
    """Publish a staged .gpt/.gpt2 file atomically; overwrite=False uses kernel-atomic os.link()."""
    if overwrite:
        os.replace(staged_path, out_path)
        return
    try:
        os.link(staged_path, out_path)
    except FileExistsError:
        raise FileExistsError(f"output already exists (pass overwrite=True to replace): {out_path}") from None
    os.unlink(staged_path)


def _stream_import_and_build(
    batches: Iterable[tuple[Any, ...]],
    *,
    has_time: bool,
    columns: _Columns | None = None,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    strict: bool = False,
    overwrite: bool = False,
    fmt: str = "v2",
    _after_batch: Callable[[int, subprocess.Popen[bytes]], None] | None = None,
) -> Dataset:
    """Stream (lon, lat, ts|None, a field for each of the columns...) NumPy batches into `import --raw` -> `build` atomically."""
    if fmt not in ("v1", "v2"):
        raise ValueError(f"format must be 'v1' or 'v2' (got {fmt!r})")
    if has_time and fmt != "v2":
        raise ValueError("timed datasets require format='v2'")
    if (seconds or by_time) and not has_time:
        raise ValueError(f"{'seconds' if seconds else 'by_time'}=True needs the points' times")
    columns = columns or _Columns(None, None)
    if tracks is not None and tracks not in columns.names:
        raise ValueError(f"tracks: {tracks!r} is no Category in values, only {', '.join(columns.names) or 'none at all'}")

    out_path, owned_tmpdir = _check_out_path(out, fmt=fmt, overwrite=overwrite)
    pts_dir_obj = tempfile.TemporaryDirectory(prefix="gpstiles-pts-", dir=str(tmp) if tmp is not None else None)
    try:
        pts_path = pathlib.Path(pts_dir_obj.name) / "ingest.pts"
        names_path = pathlib.Path(pts_dir_obj.name) / "names.txt"
        rec_size = str(8 * len(columns.all) + (24 if has_time else 16))
        imp_cmd = [str(find_binary()), "import", "--raw", rec_size, *columns.options(names_path)]
        if strict:
            imp_cmd.append("--strict")
        imp_cmd.extend(["-o", str(pts_path), "/dev/stdin"])

        proc = subprocess.Popen(
            imp_cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None

        stderr_chunks: list[bytes] = []

        def _drain_stderr() -> None:
            try:
                while True:
                    chunk = proc.stderr.read(65536)  # type: ignore[union-attr]
                    if not chunk:
                        break
                    stderr_chunks.append(chunk)
            except (OSError, ValueError):
                pass

        err_thread = threading.Thread(target=_drain_stderr, daemon=True)
        err_thread.start()

        rows_sent = 0
        pipe_broken = False
        try:
            for lon_b, lat_b, ts_b, *fields in batches:
                if has_time and ts_b is None:
                    raise ValueError("timed stream received a batch without timestamps")
                if not has_time and ts_b is not None:
                    raise ValueError("untimed stream received unexpected timestamps")
                n = len(lon_b)
                if len(lat_b) != n or (ts_b is not None and len(ts_b) != n):
                    raise ValueError("lon, lat, and time must have the same length")
                for off in range(0, n, _BATCH_ROWS):
                    end = min(off + _BATCH_ROWS, n)
                    raw = _pack_batch(lon_b[off:end], lat_b[off:end], ts_b[off:end] if ts_b is not None else None, *(f[off:end] for f in fields))
                    if raw:
                        try:
                            proc.stdin.write(raw)
                        except BrokenPipeError:
                            pipe_broken = True
                            break
                        rows_sent += end - off
                if _after_batch is not None:
                    _after_batch(rows_sent, proc)
                if pipe_broken:
                    break
            if columns.names:
                columns.write_names(names_path)
        except BaseException:
            try:
                proc.stdin.close()
            except OSError:
                pass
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
            err_thread.join(timeout=5)
            for stream in (proc.stdout, proc.stderr):
                try:
                    stream.close()
                except OSError:
                    pass
            raise
        finally:
            try:
                proc.stdin.close()
            except OSError:
                pass

        try:
            stdout_bytes = proc.stdout.read()
        finally:
            try:
                proc.stdout.close()
            except OSError:
                pass
        rc = proc.wait()
        err_thread.join(timeout=10)
        try:
            proc.stderr.close()
        except OSError:
            pass
        stdout_txt = stdout_bytes.decode("utf-8", errors="replace")
        stderr_txt = b"".join(stderr_chunks).decode("utf-8", errors="replace")

        if rc != 0:
            detail = stderr_txt.strip() or stdout_txt.strip() or f"exit code {rc}"
            raise GpstilesError(
                f"gpstiles import --raw {rec_size} failed ({rc}): {detail}",
                returncode=rc,
                stderr=stderr_txt,
                stdout=stdout_txt,
                cmd=imp_cmd,
            )
        if pipe_broken:
            raise GpstilesError(
                f"stream pipe closed early by gpstiles import after {rows_sent} rows",
                returncode=rc,
                stderr=stderr_txt,
                stdout=stdout_txt,
                cmd=imp_cmd,
            )

        stats: ImportStats = parse_import_stats(stdout_txt)
        accounted = stats.imported + stats.skipped_zero + stats.skipped_out_of_range + stats.skipped_malformed
        if stats.rows != rows_sent or accounted != rows_sent:
            raise GpstilesError(
                f"stream truncation detected: sent {rows_sent} rows, gpstiles imported/accounted "
                f"rows={stats.rows} (sum={accounted})",
                returncode=rc,
                stderr=stderr_txt,
                stdout=stdout_txt,
                cmd=imp_cmd,
            )

        build_args = ["build", "--format", fmt, "--mem", str(mem)]
        if tmp is not None:
            build_args.extend(["--tmp", str(tmp)])
        if time_step is not None:
            build_args.extend(["--time-step", str(int(time_step))])
        if seconds:
            build_args.append("--seconds")
        if by_time:
            build_args.append("--by-time")
        if tracks is not None:
            build_args.extend(["--tracks", tracks])
        if owned_tmpdir is not None:
            build_args.extend(["-o", str(out_path), str(pts_path)])
            run_cli(build_args)
        else:
            stage_parent = out_path.parent if str(out_path.parent) else pathlib.Path(".")
            with tempfile.TemporaryDirectory(prefix=".gpstiles-stage-", dir=str(stage_parent)) as sdir:
                staged_path = pathlib.Path(sdir) / out_path.name
                build_args.extend(["-o", str(staged_path), str(pts_path)])
                run_cli(build_args)
                _publish_built_file(staged_path, out_path, overwrite=overwrite)

        ds = Dataset(out_path, stats=stats, _owned_tmpdir=owned_tmpdir)
        owned_tmpdir = None
        return ds
    finally:
        pts_dir_obj.cleanup()
        if owned_tmpdir is not None:
            owned_tmpdir.cleanup()


def _resolve_field_index(schema: Any, name: str) -> int:
    """Resolve a single unambiguous Arrow column name, raising KeyError/ValueError instead of returning -1."""
    if not isinstance(name, str):
        raise TypeError(f"want the name of an Arrow column, not {type(name).__name__}")
    matches = [i for i, fname in enumerate(schema.names) if fname == name]
    if not matches:
        raise KeyError(f"column {name!r} not found in Arrow schema (available: {list(schema.names)})")
    if len(matches) > 1:
        raise ValueError(f"ambiguous duplicate column {name!r} in Arrow schema")
    return matches[0]


def _unwrap_extension(col: Any, pa: Any) -> Any:
    if isinstance(col.type, pa.ExtensionType):
        return col.storage
    return col


def _arrow_col_to_f64(col: Any, pa: Any) -> np.ndarray:
    """Convert an Arrow array to float64 with nulls -> NaN (handles pa.null() cleanly)."""
    col = _unwrap_extension(col, pa)
    if pa.types.is_null(col.type):
        return np.full(len(col), np.nan, dtype="<f8")
    if col.null_count == 0 and pa.types.is_float64(col.type):
        return np.asarray(col.to_numpy(zero_copy_only=False), dtype="<f8")
    if pa.types.is_decimal(col.type):
        col = col.cast(pa.string())  # Arrow itself makes 0.35000000000000003 of 0.35
    fcol = col.cast(pa.float64())
    if fcol.null_count > 0:
        null_mask = fcol.is_null().to_numpy(zero_copy_only=False)
        vals = np.asarray(fcol.fill_null(0.0).to_numpy(zero_copy_only=False), dtype="<f8").copy()
        vals[null_mask] = np.nan
        return vals
    return np.asarray(fcol.to_numpy(zero_copy_only=False), dtype="<f8")


def _arrow_time_to_i64_sec(col: Any, pa: Any) -> np.ndarray:
    """Convert an Arrow timestamp / date / integer / null column to floor-divided Unix int64 seconds."""
    col = _unwrap_extension(col, pa)
    t = col.type
    if pa.types.is_null(t):
        return np.full(len(col), _INT64_MIN, dtype="<i8")
    null_mask = col.is_null().to_numpy(zero_copy_only=False) if col.null_count > 0 else None

    if pa.types.is_timestamp(t):
        unit = t.unit
        raw = np.asarray(col.cast(pa.int64()).fill_null(0).to_numpy(zero_copy_only=False), dtype=np.int64)
        div = _DT64_DIVISORS[unit]
        sec = (raw // div).astype("<i8", copy=False) if div != 1 else raw.astype("<i8", copy=False)
    elif pa.types.is_date32(t):
        raw = np.asarray(col.cast(pa.int32()).fill_null(0).to_numpy(zero_copy_only=False), dtype=np.int64)
        sec = (raw * 86400).astype("<i8", copy=False)
    elif pa.types.is_date64(t):
        raw = np.asarray(col.cast(pa.int64()).fill_null(0).to_numpy(zero_copy_only=False), dtype=np.int64)
        sec = (raw // 1000).astype("<i8", copy=False)
    elif pa.types.is_signed_integer(t):
        sec = np.asarray(col.cast(pa.int64()).fill_null(0).to_numpy(zero_copy_only=False), dtype="<i8")
    elif pa.types.is_unsigned_integer(t):
        if pa.types.is_uint64(t):
            raw_u = np.asarray(col.fill_null(0).to_numpy(zero_copy_only=False), dtype=np.uint64)
            over = raw_u > np.uint64(_INT64_MAX)
            sec = raw_u.astype("<i8").copy()
            if np.any(over):
                sec[over] = _INT64_MIN
        else:
            sec = np.asarray(col.cast(pa.int64()).fill_null(0).to_numpy(zero_copy_only=False), dtype="<i8")
    else:
        raise TypeError(f"unsupported Arrow time column type: {t}")

    if null_mask is not None and np.any(null_mask):
        sec = sec.copy()
        sec[null_mask] = _INT64_MIN
    return sec


def _decode_wkb_point_column(col: Any, pa: Any) -> tuple[np.ndarray, np.ndarray]:
    """Strictly decode a GeoParquet WKB Point binary column (or GeoArrow Point struct) into (lon, lat) float64."""
    col = _unwrap_extension(col, pa)
    t = col.type
    if pa.types.is_null(t):
        n = len(col)
        return np.full(n, np.nan, dtype="<f8"), np.full(n, np.nan, dtype="<f8")
    if pa.types.is_struct(t):
        names = [f.name for f in t]
        if "x" not in names or "y" not in names:
            raise TypeError(f"GeoArrow struct geometry column must contain 'x' and 'y' fields (got {names})")
        import pyarrow.compute as pc

        lon = _arrow_col_to_f64(pc.struct_field(col, "x"), pa)
        lat = _arrow_col_to_f64(pc.struct_field(col, "y"), pa)
        if col.null_count > 0:
            nm = col.is_null().to_numpy(zero_copy_only=False)
            lon = lon.copy()
            lat = lat.copy()
            lon[nm] = np.nan
            lat[nm] = np.nan
        return lon, lat

    if not (pa.types.is_binary(t) or pa.types.is_large_binary(t) or pa.types.is_fixed_size_binary(t)):
        raise TypeError(f"geometry column must be WKB binary or GeoArrow {{x, y}} struct (got {t})")

    n = len(col)
    lon = np.full(n, np.nan, dtype="<f8")
    lat = np.full(n, np.nan, dtype="<f8")
    for i, b in enumerate(col.to_pylist()):
        if not b or len(b) < 21:
            continue
        order = b[0]
        if order == 1:
            endian = "<"
        elif order == 0:
            endian = ">"
        else:
            continue
        (wtype,) = struct.unpack_from(endian + "I", b, 1)
        spec = _WKB_POINT_SPECS.get(wtype)
        if spec is None:
            continue
        want_len, has_srid = spec
        if len(b) != want_len:
            continue
        off = 5
        if has_srid:
            (srid,) = struct.unpack_from(endian + "I", b, 5)
            if srid not in (0, 4326):
                continue
            off = 9
        x, y = struct.unpack_from(endian + "dd", b, off)
        lon[i] = x
        lat[i] = y
    return lon, lat


def _validate_geoparquet_crs(geo_meta: Any, geom_col: str) -> None:
    """Validate GeoParquet CRS metadata: allow omitted (OGC:CRS84) or WGS84/EPSG:4326; reject null & projected CRS."""
    if not isinstance(geo_meta, dict):
        return
    cols = geo_meta.get("columns")
    if not isinstance(cols, dict):
        return
    col_meta = cols.get(geom_col)
    if not isinstance(col_meta, dict):
        return
    if "crs" not in col_meta:
        return  # GeoParquet 1.1.0 spec default: omitted `crs` means OGC:CRS84 (WGS84 lon/lat degrees)
    crs = col_meta["crs"]
    if crs is None:
        raise ValueError(
            f"GeoParquet column {geom_col!r} specifies explicit crs: null (unknown/arbitrary CRS); "
            "assign or reproject to EPSG:4326 / OGC:CRS84 before ingesting"
        )
    if isinstance(crs, dict):
        crs_type = str(crs.get("type", ""))
        crs_id = crs.get("id")
        if isinstance(crs_id, dict):
            auth = str(crs_id.get("authority", "")).upper()
            code = str(crs_id.get("code", "")).upper()
            if (auth == "OGC" and code == "CRS84") or (auth == "EPSG" and code == "4326"):
                return
            raise ValueError(
                f"GeoParquet column {geom_col!r} uses unsupported CRS {auth}:{code} "
                "(gpstiles expects WGS84 lon/lat degrees: OGC:CRS84 or EPSG:4326)"
            )
        if crs_type == "GeographicCRS" and str(crs.get("name", "")).strip().upper() in (
            "WGS 84",
            "WGS 84 (CRS84)",
            "WGS84",
        ):
            return
        raise ValueError(
            f"GeoParquet column {geom_col!r} uses non-WGS84 CRS ({crs.get('name', crs_type)!r}); "
            "reproject to EPSG:4326 / OGC:CRS84 before ingesting"
        )
    if isinstance(crs, str):
        up = crs.strip().upper()
        if any(tok in up for tok in ("PROJCRS", "PROJCS", "COMPOUNDCRS")):
            raise ValueError(f"GeoParquet column {geom_col!r} uses projected/compound CRS string: {crs!r}")
        exact_ok = {
            "OGC:CRS84",
            "CRS84",
            "EPSG:4326",
            "URN:OGC:DEF:CRS:OGC:1.3:CRS84",
            "URN:OGC:DEF:CRS:EPSG::4326",
        }
        if up in exact_ok:
            return
        # Allow WKT1/WKT2 geographic CRS whose root is GEOGCS/GEOGCRS with exact EPSG:4326 or OGC:CRS84 root ID.
        if up.startswith(("GEOGCS[", "GEOGCRS[")) and (
            up.endswith('AUTHORITY["EPSG","4326"]]')
            or up.endswith('ID["EPSG",4326]]')
            or up.endswith('ID["OGC","CRS84"]]')
        ):
            return
        raise ValueError(f"GeoParquet column {geom_col!r} uses unsupported CRS string: {crs!r}")
    raise ValueError(f"GeoParquet column {geom_col!r} has invalid CRS metadata type: {type(crs).__name__}")


def _extract_arrow_schema_and_batches(
    source: Any, pa: Any, *, on_schema: Callable[[Any], None] | None = None
) -> tuple[Any | None, Iterator[Any]]:
    if isinstance(source, pa.RecordBatch):
        return source.schema, iter([source])
    if isinstance(source, pa.Table):
        return source.schema, iter(source.to_batches(max_chunksize=_BATCH_ROWS))
    if isinstance(source, pa.RecordBatchReader):
        return source.schema, iter(source)
    if hasattr(source, "__arrow_c_stream__"):
        reader = pa.RecordBatchReader.from_stream(source)
        return reader.schema, iter(reader)
    if isinstance(source, Iterable):
        def _iter_many() -> Iterator[Any]:
            for item in source:
                sub_schema, sub = _extract_arrow_schema_and_batches(item, pa, on_schema=on_schema)
                if sub_schema is not None and on_schema is not None:
                    on_schema(sub_schema)
                yield from sub
        return None, _iter_many()
    raise TypeError(f"unsupported Arrow input type: {type(source).__name__}")


def from_numpy(
    lon: Any,
    lat: Any,
    time: Any | None = None,
    *,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    values: Mapping[str, Number | Category] | None = None,
    strict: bool = False,
    overwrite: bool = False,
    fmt: str = "v2",
) -> Dataset:
    """Build a `.gpt2` (or `.gpt`) Dataset directly from NumPy arrays, or from what NumPy makes arrays of, such as pandas' columns.
    `values`: {"speed": gpstiles.Number(array, decimals=1), "ship": gpstiles.Category(array)} gives the points these, too, and
    `tracks`="ship" keeps them once more ship by ship, for Dataset.tracks()."""
    columns = _Columns(values, time)
    lon_a = _to_f64_1d(lon, "lon")
    lat_a = _to_f64_1d(lat, "lat")
    ts_a = _numpy_time_to_i64_sec(time) if time is not None else None
    if len(lon_a) != len(lat_a) or (ts_a is not None and len(ts_a) != len(lon_a)):
        raise ValueError("lon, lat, and time must have the same length")
    arrays = {name: v.source if isinstance(v.source, np.ma.MaskedArray) else np.asarray(v.source) for name, v in columns.all.items()}
    for name, a in arrays.items():
        if a.shape != lon_a.shape:
            raise ValueError(f"values: {name!r} must have one value for each point ({len(lon_a)}, got shape {a.shape})")

    def _parts() -> Iterator[tuple[Any, ...]]:  # so that only a part of the values is there twice
        for off in range(0, len(lon_a), _BATCH_ROWS):
            some = slice(off, off + _BATCH_ROWS)
            yield (lon_a[some], lat_a[some], None if ts_a is None else ts_a[some], *(columns.of_array(name, a[some]) for name, a in arrays.items()))

    return _stream_import_and_build(
        _parts(),
        has_time=ts_a is not None,
        columns=columns,
        out=out,
        mem=mem,
        tmp=tmp,
        time_step=time_step,
        seconds=seconds,
        by_time=by_time,
        tracks=tracks,
        strict=strict,
        overwrite=overwrite,
        fmt=fmt,
    )


def from_arrow(
    source: Any,
    *,
    lon: str | None = "lon",
    lat: str | None = "lat",
    geometry: str | None = None,
    time: str | None = None,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    values: Mapping[str, Number | Category] | None = None,
    strict: bool = False,
    overwrite: bool = False,
    fmt: str = "v2",
    _after_batch: Callable[[int, subprocess.Popen[bytes]], None] | None = None,
) -> Dataset:
    """Stream a PyArrow Table, RecordBatchReader, RecordBatch, or Arrow C-stream into a Dataset. `values`: {"speed":
    gpstiles.Number("SOG", decimals=1), "type": gpstiles.Category("VesselType")} gives the points these of the source's columns, too."""
    columns = _Columns(values, time)
    try:
        import pyarrow as pa
    except ImportError as exc:
        raise ImportError("pyarrow is required for from_arrow() — install `pip install 'gpstiles[arrow]'`") from exc

    if geometry is None and (lon is None or lat is None):
        raise ValueError("specify either (lon, lat) column names or geometry='...'")

    def _validate_schema(schema: Any) -> tuple[int | None, int | None, int | None, int | None, list[int]]:
        if geometry is not None:
            g_idx = _resolve_field_index(schema, geometry)
            lon_idx = lat_idx = None
        else:
            assert lon is not None and lat is not None
            g_idx = None
            lon_idx = _resolve_field_index(schema, lon)
            lat_idx = _resolve_field_index(schema, lat)
        t_idx = _resolve_field_index(schema, time) if time is not None else None
        return g_idx, lon_idx, lat_idx, t_idx, [_resolve_field_index(schema, v.source) for v in columns.all.values()]

    known_schema, batch_iter = _extract_arrow_schema_and_batches(source, pa, on_schema=_validate_schema)

    # Validate columns immediately even for 0-row tables/readers!
    if known_schema is not None:
        _validate_schema(known_schema)

    def _gen() -> Iterator[tuple[Any, ...]]:
        for batch in batch_iter:
            g_idx, lon_idx, lat_idx, t_idx, v_idx = _validate_schema(batch.schema)
            if g_idx is not None:
                lon_b, lat_b = _decode_wkb_point_column(batch.column(g_idx), pa)
            else:
                assert lon_idx is not None and lat_idx is not None
                lon_b = _arrow_col_to_f64(batch.column(lon_idx), pa)
                lat_b = _arrow_col_to_f64(batch.column(lat_idx), pa)
            ts_b = _arrow_time_to_i64_sec(batch.column(t_idx), pa) if t_idx is not None else None
            yield (lon_b, lat_b, ts_b, *(columns.of_arrow(name, batch.column(i), pa) for name, i in zip(columns.all, v_idx)))

    return _stream_import_and_build(
        _gen(),
        has_time=time is not None,
        columns=columns,
        out=out,
        mem=mem,
        tmp=tmp,
        time_step=time_step,
        seconds=seconds,
        by_time=by_time,
        tracks=tracks,
        strict=strict,
        overwrite=overwrite,
        fmt=fmt,
        _after_batch=_after_batch,
    )


def from_parquet(
    paths: str | os.PathLike[str] | Sequence[str | os.PathLike[str]],
    *,
    lon: Any = _UNSET,
    lat: Any = _UNSET,
    geometry: str | None = None,
    time: str | None = None,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    values: Mapping[str, Number | Category] | None = None,
    strict: bool = False,
    overwrite: bool = False,
    fmt: str = "v2",
) -> Dataset:
    """Stream one or more Parquet / GeoParquet files (with column projection & GeoParquet CRS check)."""
    try:
        import glob as _glob
        import pyarrow.dataset as ds
    except ImportError as exc:
        raise ImportError("pyarrow is required for from_parquet() — install `pip install 'gpstiles[arrow]'`") from exc

    if isinstance(paths, (str, os.PathLike)):
        s = os.fspath(paths)
        if any(ch in s for ch in "*?["):
            matched = sorted(_glob.glob(s, recursive=True))
            if not matched:
                raise FileNotFoundError(f"no Parquet files matched pattern: {s}")
            src: Any = matched
        else:
            src = s
    else:
        src = [os.fspath(p) for p in paths]

    dataset = ds.dataset(src, format="parquet")
    schema = dataset.schema
    schema_names = set(schema.names)

    # Parse GeoParquet `geo` metadata if present (for primary_column discovery & CRS enforcement).
    geo_meta: dict[str, Any] | None = None
    if schema.metadata and b"geo" in schema.metadata:
        try:
            geo_meta = json.loads(schema.metadata[b"geo"].decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            geo_meta = None

    explicit_lon_lat = (lon is not _UNSET) or (lat is not _UNSET)
    lon_name = "lon" if lon is _UNSET else lon
    lat_name = "lat" if lat is _UNSET else lat

    if geometry is None and not explicit_lon_lat:
        if "lon" not in schema_names or "lat" not in schema_names:
            primary = geo_meta.get("primary_column") if isinstance(geo_meta, dict) else None
            if isinstance(primary, str) and primary in schema_names:
                geometry = primary
            elif "geometry" in schema_names:
                geometry = "geometry"

    if geometry is not None:
        _resolve_field_index(schema, geometry)
        if geo_meta is not None:
            _validate_geoparquet_crs(geo_meta, geometry)
        # Validate every individual Parquet file's GeoParquet CRS metadata so mixed-CRS globs
        # (e.g. file1=EPSG:4326 + file2=EPSG:3857) cannot silently slip past dataset.schema!
        for frag in dataset.get_fragments():
            fmeta = frag.physical_schema.metadata
            if fmeta and b"geo" in fmeta:
                try:
                    fgeo = json.loads(fmeta[b"geo"].decode("utf-8"))
                except (ValueError, UnicodeDecodeError):
                    fgeo = None
                if fgeo is not None:
                    _validate_geoparquet_crs(fgeo, geometry)
        cols = [geometry]
    else:
        if not isinstance(lon_name, str) or not isinstance(lat_name, str):
            raise ValueError("specify either string (lon, lat) column names or geometry='...'")
        _resolve_field_index(schema, lon_name)
        _resolve_field_index(schema, lat_name)
        cols = [lon_name, lat_name]

    more = [name for name in (time, *(v.source for v in _Columns(values, time).all.values())) if name is not None]
    for name in more:
        _resolve_field_index(schema, name)
    cols = list(dict.fromkeys(cols + more))  # a column can be there for two purposes, but is read once

    scanner = dataset.scanner(columns=cols, batch_size=_BATCH_ROWS)
    return from_arrow(
        scanner.to_batches(),
        lon=lon_name,
        lat=lat_name,
        geometry=geometry,
        time=time,
        out=out,
        mem=mem,
        tmp=tmp,
        time_step=time_step,
        seconds=seconds,
        by_time=by_time,
        tracks=tracks,
        values=values,
        strict=strict,
        overwrite=overwrite,
        fmt=fmt,
    )


def from_duckdb(
    query_or_rel: Any,
    con: Any | None = None,
    *,
    lon: str | None = "lon",
    lat: str | None = "lat",
    geometry: str | None = None,
    time: str | None = None,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    values: Mapping[str, Number | Category] | None = None,
    strict: bool = False,
    overwrite: bool = False,
    fmt: str = "v2",
) -> Dataset:
    """Stream a DuckDB SQL query or DuckDBPyRelation into a Dataset via Arrow RecordBatchReader."""
    try:
        import duckdb
    except ImportError as exc:
        raise ImportError("duckdb is required for from_duckdb() — install `pip install 'gpstiles[duckdb]'`") from exc

    if isinstance(query_or_rel, str):
        owned_con = con is None
        conn = duckdb.connect() if con is None else con
        try:
            rel = conn.sql(query_or_rel)
            reader = _duckdb_to_reader(rel)
            return from_arrow(
                reader,
                lon=lon,
                lat=lat,
                geometry=geometry,
                time=time,
                out=out,
                mem=mem,
                tmp=tmp,
                time_step=time_step,
                seconds=seconds,
                by_time=by_time,
                tracks=tracks,
                values=values,
                strict=strict,
                overwrite=overwrite,
                fmt=fmt,
            )
        finally:
            if owned_con:
                conn.close()
    else:
        reader = _duckdb_to_reader(query_or_rel)
        return from_arrow(
            reader,
            lon=lon,
            lat=lat,
            geometry=geometry,
            time=time,
            out=out,
            mem=mem,
            tmp=tmp,
            time_step=time_step,
            seconds=seconds,
            by_time=by_time,
            tracks=tracks,
            values=values,
            strict=strict,
            overwrite=overwrite,
            fmt=fmt,
        )


def _duckdb_to_reader(rel: Any) -> Any:
    if hasattr(rel, "to_arrow_reader"):
        return rel.to_arrow_reader(_BATCH_ROWS)
    if hasattr(rel, "fetch_arrow_reader"):
        return rel.fetch_arrow_reader(_BATCH_ROWS)
    if hasattr(rel, "record_batch"):
        return rel.record_batch(_BATCH_ROWS)
    if hasattr(rel, "fetch_record_batch"):
        return rel.fetch_record_batch(_BATCH_ROWS)
    return rel


def build(
    pts_files: str | os.PathLike[str] | Sequence[str | os.PathLike[str]],
    *,
    out: str | os.PathLike[str] | None = None,
    mem: str = "1G",
    tmp: str | os.PathLike[str] | None = None,
    time_step: int | None = None,
    seconds: bool = False,
    by_time: bool = False,
    tracks: str | None = None,
    fmt: str = "v2",
    overwrite: bool = False,
) -> Dataset:
    """Build a `.gpt2` (or `.gpt`) Dataset from one or more existing `.pts` files."""
    if isinstance(pts_files, (str, os.PathLike)):
        inputs = [os.fspath(pts_files)]
    else:
        inputs = [os.fspath(p) for p in pts_files]
    if not inputs:
        raise ValueError("build() requires at least one .pts file")

    out_path, owned_tmpdir = _check_out_path(out, fmt=fmt, overwrite=overwrite)
    args = ["build", "--format", fmt, "--mem", str(mem)]
    if tmp is not None:
        args.extend(["--tmp", str(tmp)])
    if time_step is not None:
        args.extend(["--time-step", str(int(time_step))])
    if seconds:
        args.append("--seconds")
    if by_time:
        args.append("--by-time")
    if tracks is not None:
        args.extend(["--tracks", tracks])
    try:
        if owned_tmpdir is not None:
            run_cli([*args, "-o", str(out_path), *inputs])
        else:
            stage_parent = out_path.parent if str(out_path.parent) else pathlib.Path(".")
            with tempfile.TemporaryDirectory(prefix=".gpstiles-stage-", dir=str(stage_parent)) as sdir:
                staged_path = pathlib.Path(sdir) / out_path.name
                run_cli([*args, "-o", str(staged_path), *inputs])
                _publish_built_file(staged_path, out_path, overwrite=overwrite)
        ds = Dataset(out_path, _owned_tmpdir=owned_tmpdir)
        owned_tmpdir = None
        return ds
    finally:
        if owned_tmpdir is not None:
            owned_tmpdir.cleanup()

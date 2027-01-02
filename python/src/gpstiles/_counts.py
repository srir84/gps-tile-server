"""Strict fail-closed GPSCNT1 numerical .counts tile decoder (docs/FORMAT.md §5)."""
from __future__ import annotations

from dataclasses import dataclass
import struct
import zlib

import numpy as np

from ._binary import GpstilesError
from ._values import average

COUNTS_MAGIC = b"GPSCNT1\x00"
COUNTS_HEADER_SIZE = 80
COUNTS_CELL_ORDER_MORTON = 1
COUNTS_CODEC_RAW = 0
COUNTS_CODEC_ZLIB = 1
COUNTS_ZLIB_THRESHOLD = 64
COUNTS_FLAG_TIME = 1
COUNTS_FLAG_SUMS = 2  # with what the points' values add up to (FORMAT.md §5.3)
COUNTS_MIN_RAW = 3
COUNTS_MAX_RAW = 655360
COUNTS_MAX_BODY = 1048576
COUNTS_PIXELS = 65536
COUNTS_MAX_VALUE = 0xFFFFFFFE  # a value is at most so much more than the base


def _build_morton_lut() -> np.ndarray:
    c = np.arange(COUNTS_PIXELS, dtype=np.uint32)
    px = c & 0x5555
    px = (px | (px >> 1)) & 0x3333
    px = (px | (px >> 2)) & 0x0F0F
    px = (px | (px >> 4)) & 0x00FF
    py = (c >> 1) & 0x5555
    py = (py | (py >> 1)) & 0x3333
    py = (py | (py >> 2)) & 0x0F0F
    py = (py | (py >> 4)) & 0x00FF
    return (py * 256 + px).astype(np.int32)


_MORTON_TO_RM = _build_morton_lut()


@dataclass(frozen=True)
class CountsTile:
    """Decoded GPSCNT1 256x256 exact count grid (`grid[py, px]`, dtype `uint64`)."""

    z: int
    x: int
    y: int
    has_time: bool
    t0: int
    t1: int
    points: int
    max_cell: int
    codec: int
    raw_len: int
    grid: np.ndarray  # shape (256, 256), dtype uint64, row-major [py, px]
    decimals: int = 0  # these three only of a tile that was asked for with of=COLUMN:
    base: int = 0  # the values of a pixel's points add up to (grid * base + sums) / 10**decimals
    sums: np.ndarray | None = None  # like grid. Of a column of names: how many different ones each pixel's points have

    def mean(self) -> np.ndarray:
        """The average value of each pixel's points, for a column of numbers: the nearest float64; NaN where there are none.
        For a column of names it means nothing: there `sums` says how many different ones each pixel has."""
        if self.sums is None:
            raise GpstilesError("this tile has no values: ask for a column with of=")
        far = self.max_cell * (abs(self.base) + COUNTS_MAX_VALUE) >= 1 << 63
        grid, sums = (a.astype(object if far else np.int64) for a in (self.grid, self.sums))
        return average(grid * self.base + sums, self.grid, self.decimals)


def _number(raw: bytes, pos: int) -> tuple[int, int]:
    """The canonical unsigned LEB128 number at `pos`, and where the next one begins."""
    value = 0
    for i in range(min(10, len(raw) - pos)):
        byte = raw[pos + i]
        value |= (byte & 127) << 7 * i
        if byte < 128:
            if value >> 64 or (i and byte == 0):
                raise GpstilesError("GPSCNT1 a LEB128 number that isn't canonical or has more than 64 bits")
            return value, pos + i + 1
    raise GpstilesError("GPSCNT1 truncated or overlong LEB128 number")


def decode_counts(data: bytes | bytearray | memoryview) -> CountsTile:
    """Decode and strictly validate a GPSCNT1 `.counts` payload into a (256, 256) uint64 NumPy array."""
    mv = memoryview(data).cast("B")
    n = len(mv)
    if n < COUNTS_HEADER_SIZE:
        raise GpstilesError(f"GPSCNT1 truncated header ({n} < {COUNTS_HEADER_SIZE})")
    if mv[:8].tobytes() != COUNTS_MAGIC:
        raise GpstilesError("GPSCNT1 bad magic")

    hdr_bytes = mv[:76].tobytes()
    (stored_hcrc,) = struct.unpack_from("<I", mv, 76)
    if (zlib.crc32(hdr_bytes) & 0xFFFFFFFF) != stored_hcrc:
        raise GpstilesError("GPSCNT1 header CRC-32 mismatch")

    hdr_sz, cell_order, codec, z, flags = struct.unpack_from("<HBBBB", mv, 8)
    if hdr_sz != COUNTS_HEADER_SIZE:
        raise GpstilesError(f"GPSCNT1 bad header_size {hdr_sz}")
    if cell_order != COUNTS_CELL_ORDER_MORTON:
        raise GpstilesError(f"GPSCNT1 unsupported cell_order {cell_order}")
    if codec not in (COUNTS_CODEC_RAW, COUNTS_CODEC_ZLIB):
        raise GpstilesError(f"GPSCNT1 unsupported codec {codec}")
    if z > 24:
        raise GpstilesError(f"GPSCNT1 invalid zoom {z}")
    if flags & ~(COUNTS_FLAG_TIME | COUNTS_FLAG_SUMS):
        raise GpstilesError(f"GPSCNT1 unknown flags {flags:#x}")
    summed, decimals = bool(flags & COUNTS_FLAG_SUMS), mv[14]
    (base,) = struct.unpack_from("<q", mv, 68)
    if mv[15] != 0 or (not summed and (decimals != 0 or base != 0)):
        raise GpstilesError("GPSCNT1 non-zero reserved bytes")
    if decimals > 9 or abs(base) > 1 << 62:
        raise GpstilesError(f"GPSCNT1 values with {decimals} decimals, counted from {base}")

    x, y, t0, t1, points, max_cell, raw_len, raw_crc, body_len = struct.unpack_from("<IIqqQQIII", mv, 16)
    if (x >> z) != 0 or (y >> z) != 0:
        raise GpstilesError(f"GPSCNT1 tile coordinates out of range for z={z}: ({x}, {y})")

    has_time = bool(flags & COUNTS_FLAG_TIME)
    if not has_time:
        if t0 != 0 or t1 != 0:
            raise GpstilesError("GPSCNT1 untimed tile has non-zero t0/t1")
    elif t0 > t1:
        raise GpstilesError(f"GPSCNT1 invalid time range t0={t0} > t1={t1}")

    if n != COUNTS_HEADER_SIZE + body_len:
        raise GpstilesError(f"GPSCNT1 length mismatch ({n} != {COUNTS_HEADER_SIZE + body_len})")
    if raw_len < COUNTS_MIN_RAW or raw_len > COUNTS_MAX_RAW * (1 + summed):
        raise GpstilesError(f"GPSCNT1 raw_len {raw_len} out of bounds")
    want_codec = COUNTS_CODEC_ZLIB if raw_len > COUNTS_ZLIB_THRESHOLD else COUNTS_CODEC_RAW
    if codec != want_codec:
        raise GpstilesError(f"GPSCNT1 non-deterministic codec {codec} != {want_codec} for raw_len={raw_len}")

    if codec == COUNTS_CODEC_RAW:
        if body_len != raw_len:
            raise GpstilesError("GPSCNT1 raw codec body_len != raw_len")
        raw = mv[COUNTS_HEADER_SIZE:].tobytes()
    else:
        if body_len == 0 or body_len > COUNTS_MAX_BODY * (1 + summed):
            raise GpstilesError(f"GPSCNT1 zlib body_len {body_len} out of bounds")
        body = mv[COUNTS_HEADER_SIZE:].tobytes()
        dobj = zlib.decompressobj()
        try:
            raw = dobj.decompress(body, raw_len + 1)
        except zlib.error as exc:
            raise GpstilesError(f"GPSCNT1 zlib inflate error: {exc}") from exc
        if dobj.unconsumed_tail or len(raw) > raw_len:
            raise GpstilesError("GPSCNT1 inflated length exceeds raw_len")
        if not dobj.eof:
            raise GpstilesError("GPSCNT1 incomplete zlib stream")
        if dobj.unused_data:
            raise GpstilesError("GPSCNT1 trailing bytes after zlib stream")
        if len(raw) != raw_len:
            raise GpstilesError(f"GPSCNT1 inflated length {len(raw)} != raw_len {raw_len}")

    if (zlib.crc32(raw) & 0xFFFFFFFF) != raw_crc:
        raise GpstilesError("GPSCNT1 raw_crc32 mismatch")

    # Decode canonical LEB128/RLE token stream directly into Morton array, then permute once to (256, 256).
    morton_vals = np.zeros(COUNTS_PIXELS, dtype=np.uint64)
    pos = 0
    cell = 0
    total = 0
    mx = 0
    prev_zrun = False
    rlen = len(raw)
    u64_max = (1 << 64) - 1

    while pos < rlen and not (summed and cell == COUNTS_PIXELS):
        b = raw[pos]
        pos += 1
        if b < 0x80:
            tok = b
        else:
            tok, pos = _number(raw, pos - 1)

        if tok == 0:
            raise GpstilesError("GPSCNT1 forbidden zero token")
        if tok & 1:
            zrun = tok >> 1
            if zrun == 0 or prev_zrun or zrun > COUNTS_PIXELS - cell:
                raise GpstilesError("GPSCNT1 invalid or adjacent zero-run token")
            cell += zrun
            prev_zrun = True
        else:
            cnt = tok >> 1
            if cnt == 0 or cell >= COUNTS_PIXELS or total > u64_max - cnt:
                raise GpstilesError("GPSCNT1 invalid count token or overflow")
            morton_vals[cell] = cnt
            total += cnt
            if cnt > mx:
                mx = cnt
            cell += 1
            prev_zrun = False

    if cell != COUNTS_PIXELS or total != points or mx != max_cell:
        raise GpstilesError(
            f"GPSCNT1 cell/point/max mismatch (cells={cell}, sum={total}/{points}, max={mx}/{max_cell})"
        )

    flat = np.empty(COUNTS_PIXELS, dtype=np.uint64)
    flat[_MORTON_TO_RM] = morton_vals
    sums = None
    if summed:  # one number for each cell with points, in the same order
        cells = np.flatnonzero(morton_vals)
        found = np.empty(len(cells), dtype=np.uint64)
        for i, cnt in enumerate(morton_vals[cells].tolist()):
            total, pos = _number(raw, pos)
            if total > cnt * COUNTS_MAX_VALUE:
                raise GpstilesError(f"GPSCNT1 {cnt} points can't add up to {total}")
            found[i] = total
        if pos != rlen:
            raise GpstilesError("GPSCNT1 more sums than pixels with points")
        sums = np.zeros(COUNTS_PIXELS, dtype=np.uint64)
        sums[_MORTON_TO_RM[cells]] = found
        sums = sums.reshape((256, 256))
    return CountsTile(
        z=z,
        x=x,
        y=y,
        has_time=has_time,
        t0=t0,
        t1=t1,
        points=points,
        max_cell=max_cell,
        codec=codec,
        raw_len=raw_len,
        grid=flat.reshape((256, 256)),
        decimals=decimals,
        base=base,
        sums=sums,
    )

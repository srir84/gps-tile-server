#!/usr/bin/env python3
"""gen_golden_format.py: deterministic generator for tests/golden/format/ (Step 32).
Builds valid .pts/.gpt/.gpt2 fixtures using build/gpstiles and applies single-defect
mutations (recomputing outer CRCs where needed so each negative vector reaches its
exact target validation check, never failing on an accidental earlier CRC check).
"""
import decimal
import importlib.util
import json
import pathlib
import random
import struct
import subprocess
import tempfile
import types
import zlib

import format_ref

ROOT = pathlib.Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location("make_site", ROOT / "tools" / "site.py")  # not "site": Python has its own
make_site = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(make_site)
BIN = ROOT / "build" / "gpstiles"
OUT = ROOT / "tests" / "golden" / "format"


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def repair_gpt2_hdr_crc(buf: bytearray) -> None:
    buf[16:20] = b"\x00\x00\x00\x00"
    struct.pack_into("<I", buf, 16, crc32(bytes(buf[:512])))


def repair_gpt2_dir_and_hdr(buf: bytearray) -> None:
    dir_off, pidx_off = struct.unpack_from("<QQ", buf, 312)
    struct.pack_into("<I", buf, 336, crc32(bytes(buf[dir_off:pidx_off])))
    repair_gpt2_hdr_crc(buf)


def repair_gpt2_pidx_and_hdr(buf: bytearray) -> None:
    pidx_count = struct.unpack_from("<Q", buf, 288)[0]
    pidx_off = struct.unpack_from("<Q", buf, 320)[0]
    pidx_end = pidx_off + 32 * pidx_count
    struct.pack_into("<I", buf, 340, crc32(bytes(buf[pidx_off:pidx_end])) if pidx_count else 0)
    repair_gpt2_hdr_crc(buf)


def repair_gpt2_wm_meta_and_hdr(buf: bytearray) -> None:
    count = struct.unpack_from("<Q", buf, 24)[0]
    wm_off, wm_bytes = struct.unpack_from("<QQ", buf, 344)
    wm_bits = struct.unpack_from("<I", buf, 376)[0]
    lpl = count // 448 + 1
    cpl = (lpl + 63) // 64
    lines_bytes = wm_bits * lpl * 64
    crcs_off = wm_off + 192 + lines_bytes
    ones_off = crcs_off + wm_bits * cpl * 4
    mc = zlib.crc32(bytes(buf[wm_off : wm_off + 192]), 0)
    mc = zlib.crc32(bytes(buf[crcs_off:ones_off]), mc)
    mc = zlib.crc32(bytes(buf[ones_off : wm_off + wm_bytes]), mc) & 0xFFFFFFFF
    struct.pack_into("<I", buf, 372, mc)
    repair_gpt2_hdr_crc(buf)


def with_time_index(gpt2: bytes, slot_buckets: list, step: int, t_max: int, bits: int, base: int, flags: int = 7) -> bytes:
    """The same points with another time index, written from FORMAT.md 4.5 and 4.6 alone: `slot_buckets` holds each point's
    bucket counted from the slot's start, `bits` and `base` say how to store them. For up to 447 points: one line per level."""
    b = bytearray(gpt2)
    n = struct.unpack_from("<Q", b, 24)[0]
    wm_off = struct.unpack_from("<Q", b, 344)[0]
    anchor, slot, t_data_min = struct.unpack_from("<qqq", b, 380)
    assert n == len(slot_buckets) <= 447
    t_epoch = anchor + slot * 65536 * step + base * step
    seq = [v - base for v in slot_buckets]
    zeros, lines, crcs, ones = [0] * 16, b"", b"", b""
    for lv in range(bits):
        level = [(v >> (bits - 1 - lv)) & 1 for v in seq]
        word = sum(bit << i for i, bit in enumerate(level))
        line = struct.pack("<Q", 0) + word.to_bytes(56, "little")
        lines += line
        crcs += struct.pack("<I", crc32(line))
        ones += struct.pack("<H", sum(level))
        zeros[lv] = n - sum(level)
        seq = [v for v, bit in zip(seq, level) if not bit] + [v for v, bit in zip(seq, level) if bit]
    head = b"GPSTWM1\0" + struct.pack("<IIQQqqI12x16Q", 448, 64, n, 1, t_epoch, t_max, (t_max - t_epoch) // step, *zeros)
    wm = head + lines + crcs + ones
    b[wm_off:] = wm
    struct.pack_into("<I", b, 20, flags)
    struct.pack_into("<Q", b, 328, wm_off + len(wm))
    struct.pack_into("<QqIII", b, 352, len(wm), t_epoch, step, crc32(head + crcs + ones), bits)
    repair_gpt2_hdr_crc(b)
    return bytes(b)


def for64_block(keys: list) -> bytes:
    """FORMAT.md 4.2: up to 4,096 ascending keys."""
    subs = []
    for i in range(0, len(keys), 64):
        k = keys[i : i + 64]
        width = (k[-1] - k[0]).bit_length()
        packed = sum((v - k[0]) << (width * j) for j, v in enumerate(k[1:]))
        subs.append(struct.pack("<QB", k[0], width) + packed.to_bytes(((len(k) - 1) * width + 7) // 8, "little"))
    offs, at = b"", 2 * len(subs)
    for s in subs:
        offs += struct.pack("<H", at)
        at += len(s)
    return offs + b"".join(subs)


def points_by_time(lists: list, start: int, change=lambda tables: None):
    """FORMAT.md 4.8.2: the section TORD, which begins at `start`, for the codes of each bucket, and its CRC-32. `change` may spoil
    the tables before that is made."""
    blocks = [codes[i : i + 4096] for codes in lists for i in range(0, len(codes), 4096)]
    raw = [for64_block(b) for b in blocks]
    tables = types.SimpleNamespace(first=[b[0] for b in blocks], offs=[start], crcs=[crc32(r) for r in raw], ends=[])
    for r in raw:
        tables.offs.append(tables.offs[-1] + len(r))
    for codes in lists:
        tables.ends.append(len(codes) + (tables.ends[-1] if tables.ends else 0))
    change(tables)
    n = len(blocks)
    packed = struct.pack(f"<{n}Q{n + 1}Q{n}I{len(lists)}Q", *tables.first, *tables.offs, *tables.crcs, *tables.ends)
    return b"".join(raw) + packed, crc32(packed)


def points_seconds(buckets: list, seconds: list, step: int, bits: int, change=lambda payloads: None, number=lambda k: k, crc_of_all=lambda crc: crc):
    """FORMAT.md 4.9: the section SECS for these points, by place, and its CRC-32. The rest may spoil it."""
    width = (step - 1).bit_length()
    per_chunk = 4092 * 8 // width
    lowest = sorted(range(len(buckets)), key=lambda i: int(format(buckets[i], f"0{bits}b")[::-1], 2))
    payloads = [sum(seconds[i] << (width * k) for k, i in enumerate(lowest[at : at + per_chunk])).to_bytes(4092, "little") for at in range(0, len(lowest), per_chunk)]
    change(payloads)
    crc = crc_of_all(crc32(b"".join(struct.pack("<I", crc32(p)) for p in payloads)))
    return b"".join(p + struct.pack("<I", crc32(p + struct.pack("<II", crc, number(k)))) for k, p in enumerate(payloads)), crc


def columns_list(columns) -> bytes:
    """FORMAT.md 4.10.1: the list of columns, with zeros for its CRC-32. A column is (name, kind, lowest, most, decimals, names)."""
    records, texts = b"", b""
    for name, kind, lowest, most, decimals, names in columns:
        packed = names_of(*names)
        records += struct.pack("<32sqIIIBB10x", name.encode(), lowest, most, len(names), len(packed), kind, decimals)
        texts += packed
    data = records + texts
    data += bytes(-len(data) % 8)
    return struct.pack("<4xIII", len(columns), 16 + len(data), 0) + data


def points_values(columns, orders, start: int, head=lambda first: None, blocks=lambda page, made: None, pages=lambda payloads: None, number=lambda k: k,
                  crc_of_all=lambda crc: crc, gap=b"", behind=b""):
    """FORMAT.md 4.10: the section VALS that begins at `start`, and its CRC-32. `orders`: the superblocks by place and those by time, each a list of its
    points' numbers (a tuple with one for each column). The rest may spoil it: the list of columns, a page's blocks (pairs of an entry and bytes), the
    pages, or bytes before the first block and behind the last one."""
    first = bytearray(columns_list(columns))
    head(first)
    return lanes(first, [], [c[1] == 2 for c in columns], orders, start, blocks, pages, number, crc_of_all, gap, behind)


def points_tracks(columns, who: int, points, start: int, head=lambda first: None, begins=lambda begin: None, own=lambda payloads: None, rows=lambda its: None,
                  blocks=lambda page, made: None, pages=lambda payloads: None, number=lambda k: k, crc_of_all=lambda crc: crc, gap=b"", behind=b""):
    """FORMAT.md 4.11: the section TRAK that begins at `start`, and its CRC-32. `points`: each one's code, second counted from the file's first, and
    numbers. The rest may spoil it: the head, where the names begin, the pages that say so, the points' numbers in their order, and as in points_values()."""
    names, first = len(columns[who][5]), bytearray(struct.pack("<4xIQ", who, 0))
    head(first)
    in_order = sorted(points, key=lambda p: (p[2][who], p[1], p[0], p[2]))
    begin = [sum(p[2][who] < n for p in in_order) for n in range(names + 1)]
    begin += [len(in_order)] * (-(names + 1) % 510 + 1)
    begins(begin)
    first_pages = [bytearray(struct.pack("<511Q4x", *begin[at : at + 511])) for at in range(0, names + 1, 510)]
    own(first_pages)
    its = [[second + 1, *format_ref.split_xy(code), *numbers[:who], *numbers[who + 1 :]] for code, second, numbers in in_order]
    rows(its)
    categories = [False] * 3 + [c[1] == 2 for i, c in enumerate(columns) if i != who]
    return lanes(first, first_pages, categories, [[its[at : at + 4096] for at in range(0, len(its), 4096)]], start, blocks, pages, number, crc_of_all, gap, behind)


def lanes(first: bytearray, own: list, categories: list, orders, start: int, blocks, pages, number, crc_of_all, gap: bytes, behind: bytes):
    """What VALS and TRAK have in common: a head, pages of their own, and then for each order pages and blocks of numbers."""
    parts = [(order[at : at + 170], c) for order in orders for at in range(0, len(order), 170) for c in range(len(categories))]
    at, payloads, data = start + len(first) + 4096 * (len(own) + len(parts)) + len(gap), [], gap
    for page, (some, c) in enumerate(parts):
        made = [format_ref.pack_values([point[c] for point in block], categories[c]) for block in some]
        blocks(page, made)
        payloads.append(bytearray((struct.pack("<Q", at) + b"".join(entry for entry, _ in made)).ljust(4092, b"\0")))
        data += b"".join(block for _, block in made)
        at += sum(len(block) for _, block in made)
    pages(payloads)
    chunks = [bytes(first[4:]), *map(bytes, own), *map(bytes, payloads)]
    crc = crc_of_all(crc32(b"".join(struct.pack("<I", crc32(c)) for c in chunks)))
    stored = [struct.pack("<I", crc32(c + struct.pack("<II", crc, number(k)))) for k, c in enumerate(chunks)]
    return stored[0] + chunks[0] + b"".join(c + end for c, end in zip(chunks[1:], stored[1:])) + data + behind, crc


def set_bits_of(buckets: list, point: int, second: int):
    """For points_seconds(): this point gets this second, of 6 bits; the ten points' buckets have 4."""
    lowest = sorted(range(len(buckets)), key=lambda i: int(format(buckets[i], "04b")[::-1], 2))

    def change(payloads):
        at = 6 * lowest.index(point)
        payloads[0] = (int.from_bytes(payloads[0], "little") & ~(63 << at) | second << at).to_bytes(4092, "little")
    return change


def with_flag(gpt2: bytes, flag: int) -> bytes:
    b = bytearray(gpt2)
    struct.pack_into("<I", b, 20, struct.unpack_from("<I", b, 20)[0] | flag)
    repair_gpt2_hdr_crc(b)
    return bytes(b)


def with_sections(gpt2: bytes, *sections) -> bytes:
    """FORMAT.md 4.8.1: the same file with sections: pairs of a name and what makes its bytes and CRC-32 from its place."""
    pidx_count, = struct.unpack_from("<Q", gpt2, 288)
    pidx_off, = struct.unpack_from("<Q", gpt2, 320)
    wm_off, = struct.unpack_from("<Q", gpt2, 344)
    out, records = gpt2[: pidx_off + 32 * pidx_count], b""
    for name, make in sections:
        out += bytes(-len(out) % 64)
        data, crc = make(len(out))
        records += struct.pack("<4sIQQ", name, crc, len(out), len(data))
        out += data
    b = bytearray(out)
    if wm_off:
        b += bytes(-len(b) % 64)
        struct.pack_into("<Q", b, 344, len(b))
        b += gpt2[wm_off:]
    struct.pack_into("<I", b, 20, struct.unpack_from("<I", b, 20)[0] | 8)
    struct.pack_into("<Q", b, 328, len(b))
    b[408 : 408 + len(records)] = records
    repair_gpt2_hdr_crc(b)
    return bytes(b)


def sidecar_pages(side: bytes) -> list:
    """(table 0..2, where ROOT has its CRC-32, where it begins, its size) of each page of a sidecar with one file."""
    root = struct.unpack_from("<Q", side, 64 + 24 + 8)[0]
    at = root + 8 + 64 + 512 + 192 * (struct.unpack_from("<I", side, root + 8 + 64 + 20)[0] & 1)
    out = []
    for table, (entry, extra) in enumerate(((20, 8), (32, 0), (6, 0))):
        per_page, pages, off = struct.unpack_from("<IIQ", side, root + 8 + 16 + 16 * table)
        for i in range(pages):
            out.append((table, at, off + i * (per_page * entry + extra), per_page * entry + extra))
            at += 12
    return out


class Pieces:
    """A sidecar taken apart. bytes() puts it together again, whatever was changed, with the offsets and checksums that belong to it.
    files: for each its fingerprint, its headers and three tables with their pages and what each starts with. A table that is `like`
    another one has no pages of its own, and says that it lies where that one does. cut: the last thing done to ROOT."""

    def __init__(self, side: bytes) -> None:
        self.start = bytearray(side[:64])
        places = (struct.unpack_from("<QQ", side, 72 + 24 * i) for i in range(struct.unpack_from("<I", side, 56)[0]))
        self.mani, root, self.hist, *zones, _ = (bytearray(side[off : off + size]) for off, size in places)
        self.zones = zones[0] if zones else None
        self.first, self.files, self.cut = root[:8], [], lambda root: root
        n = struct.unpack_from("<I", root)[0]
        at = 8 + 64 * n
        for i in range(n):
            size = 512 + 192 * (struct.unpack_from("<I", root, at + 20)[0] & 1)
            self.files.append(types.SimpleNamespace(fp=root[8 + 64 * i : 24 + 64 * i], heads=root[at : at + size], tables=[]))
            at += size
        for i, f in enumerate(self.files):
            for k, (entry, extra) in enumerate(((20, 8), (32, 0), (6, 0))):
                per_page, pages, off = struct.unpack_from("<IIQ", root, 24 + 64 * i + 16 * k)
                size = per_page * entry + extra
                f.tables.append(types.SimpleNamespace(per_page=per_page, off=off, like=None, pages=[bytearray(side[off + j * size : off + j * size + size]) for j in range(pages)],
                                                      starts=[struct.unpack_from("<Q", root, at + 12 * j + 4)[0] for j in range(pages)]))
                at += 12 * pages

    def __bytes__(self) -> bytes:
        tables = [t for f in self.files for t in f.tables]

        def root() -> bytes:
            places = (f.fp + b"".join(struct.pack("<IIQ", t.per_page, len(t.pages), (t.like or t).off) for t in f.tables) for f in self.files)
            records = (struct.pack("<IQ", crc32(bytes(page)), start) for t in tables for page, start in zip(t.pages, t.starts))
            return bytes(self.cut(bytes(self.first) + b"".join(places) + b"".join(f.heads for f in self.files) + b"".join(records)))

        zones = [] if self.zones is None else [(b"ZSET", self.zones)]
        begin, pages = 512 + len(self.mani) + len(root()) + len(self.hist) + sum(len(z) for _, z in zones), b""
        for t in sorted((t for t in tables if t.pages and not t.like), key=lambda t: t.off):
            t.off = begin + len(pages)
            pages += b"".join(t.pages)
        out, at = self.start.ljust(512, b"\0"), 512
        for i, (name, part) in enumerate([(b"MANI", self.mani), (b"ROOT", root()), (b"HIST", self.hist), *zones, (b"PAGE", pages)]):
            struct.pack_into("<4sIQQ", out, 64 + 24 * i, name, 0, at, len(part))
            out += part
            at += len(part)
        struct.pack_into("<Q", out, 48, len(out))
        struct.pack_into("<I", out, 56, 4 + len(zones))
        return repair_sidecar_sections(out)


def repair_sidecar(buf: bytearray) -> bytes:
    """All checksums of a sidecar with one file, from the pages up to the header."""
    for _, at, off, size in sidecar_pages(buf):
        struct.pack_into("<I", buf, at, crc32(bytes(buf[off : off + size])))
    return repair_sidecar_sections(buf)


def repair_sidecar_sections(buf: bytearray) -> bytes:
    for i in range(min(struct.unpack_from("<I", buf, 56)[0], 5)):
        off, size = struct.unpack_from("<QQ", buf, 64 + 24 * i + 8)
        struct.pack_into("<I", buf, 64 + 24 * i + 4, crc32(bytes(buf[off : off + size])))
    struct.pack_into("<I", buf, 508, crc32(bytes(buf[:508])))
    return bytes(buf)


def encode_leb128(v: int) -> bytes:
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def names_of(*texts) -> bytes:
    """The names in a .gpzone: an id and a name for each zone."""
    return b"".join(encode_leb128(len(t)) + t for t in (t if isinstance(t, bytes) else t.encode() for t in texts))


def shapes_of(*zones):
    """The shapes in a .gpzone, and how many polygons, rings and corners they have. zones[zone][polygon][ring] is a list of corners."""
    out, last, counts = b"", (0, 0), [0, 0, 0]
    for polygons in zones:
        out += encode_leb128(len(polygons))
        counts[0] += len(polygons)
        for rings in polygons:
            out += encode_leb128(len(rings))
            counts[1] += len(rings)
            for ring in rings:
                out += encode_leb128(len(ring))
                counts[2] += len(ring)
                for corner in ring:
                    for v, before in zip(corner, last):
                        out += encode_leb128(2 * (v - before) if v >= before else 2 * (before - v) - 1)
                    last = corner
    return out, counts


def seal_zones(head: bytes) -> bytes:
    return head[:60] + struct.pack("<I", crc32(head[:60]))


def zones_file(names: bytes, shapes, zones: int, change=lambda head: None) -> bytes:
    """A .gpzone. `change` gets the header as a list: version, zones, polygons, rings, corners, two sizes, two checksums."""
    coded, counts = shapes
    head = [1, zones, *counts, len(names), len(coded), crc32(names), crc32(coded)]
    change(head)
    return seal_zones(b"GPSZONE1" + struct.pack("<9I", *head) + bytes(20)) + names + coded


class ZoneTable:
    """A .gpzt taken apart: head, zone, blocks, rows ([place, size, checksum, a total for each column.., number]). bytes() puts it together with the places,
    sizes and checksums that belong to what is in it. `late(rows)` can change the rows after that, but before they get their own checksums."""

    def __init__(self, data: bytes) -> None:
        self.head, zones, self.late = bytearray(data[:512]), struct.unpack_from("<I", data, 180)[0], lambda rows: None
        _, zone_size, data_at, _, rows_at, _ = struct.unpack_from("<QQ8xQQ8xQQ", data, 72)
        self.zone, size = data[512 : 512 + zone_size], 24 + 8 * (zones + 3)
        self.rows = [list(struct.unpack_from(f"<QII{zones + 3}QI", data, at)) for at in range(rows_at, len(data), size)]
        self.blocks = [data[at : at + n] for at, n, *_ in self.rows[:-1]]

    def __bytes__(self) -> bytes:
        at, coded = 512 + len(self.zone), b""
        for row, block in zip(self.rows, [*self.blocks, b""]):
            row[:3] = at, len(block), crc32(block)
            at += len(block)
        self.late(self.rows)
        for row in self.rows:
            one = struct.pack(f"<QII{len(row) - 4}QI", *row)
            coded += one + struct.pack("<I", crc32(bytes(self.head[16:32]) + self.zone[60:64] + one))
        at = 512
        for i, part in enumerate((self.zone, b"".join(self.blocks), coded)):
            struct.pack_into("<IQQ", self.head, 68 + 24 * i, crc32(part), at, len(part))
            at += len(part)
        struct.pack_into("<Q", self.head, 48, at)
        return seal_table(bytes(self.head) + self.zone + b"".join(self.blocks) + coded)


def seal_table(data: bytes) -> bytes:
    return data[:508] + struct.pack("<I", crc32(data[:508])) + data[512:]


def rewrite_pyramid_blob(raw: bytes, target_z: int, new_blob: bytes) -> bytes:
    """Replace the single pyramid blob at zoom target_z in a single-tile-per-zoom .gpt2,
    shifting subsequent pyramid blobs/directory/pidx and repairing all offsets & CRCs."""
    buf = bytearray(raw)
    block_count, pidx_count = struct.unpack_from("<QQ", buf, 280)
    pyr_off, dir_off, pidx_off = struct.unpack_from("<QQQ", buf, 304)
    pidx_end = pidx_off + 32 * pidx_count
    assert pidx_end == len(buf), "helper expects untimed .gpt2"
    entries = [list(struct.unpack_from("<QQQII", buf, pidx_off + 32 * i)) for i in range(pidx_count)]

    # Blobs are laid out in zoom-descending order (z = 24..0)
    by_z = sorted(range(pidx_count), key=lambda idx: (-(entries[idx][0] >> 48), entries[idx][0]))
    new_pyr = bytearray()
    for idx in by_z:
        tk, foff, tpts, clen, bcrc = entries[idx]
        z = tk >> 48
        blob = new_blob if z == target_z else bytes(buf[foff : foff + clen])
        entries[idx][1] = pyr_off + len(new_pyr)
        entries[idx][3] = len(blob)
        entries[idx][4] = crc32(blob)
        new_pyr.extend(blob)

    dir_bytes = bytes(buf[dir_off:pidx_off])
    new_pidx = bytearray()
    for e in entries:
        new_pidx.extend(struct.pack("<QQQII", *e))

    new_dir_off = pyr_off + len(new_pyr)
    new_pidx_off = new_dir_off + len(dir_bytes)
    out = bytearray(buf[:pyr_off]) + new_pyr + bytearray(dir_bytes) + new_pidx
    struct.pack_into("<QQQ", out, 312, new_dir_off, new_pidx_off, len(out))
    repair_gpt2_dir_and_hdr(out)
    repair_gpt2_pidx_and_hdr(out)
    return bytes(out)


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    for old in OUT.iterdir():
        if old.is_file():
            old.unlink()

    cases = []

    def add(name, filename, kind, expect, data, **extra):
        (OUT / filename).write_bytes(data)
        rec = {"name": name, "file": filename, "kind": kind, "expect": expect}
        rec.update(extra)
        cases.append(rec)

    with tempfile.TemporaryDirectory(prefix="gen_golden_") as td:
        tmp = pathlib.Path(td)

        # ---- 1. Untimed .pts (4 vectors) ----
        add("pts_untimed_empty", "pts_untimed_empty.pts", "pts", "ok", b"", format="pts_untimed", count=0, codes=[])

        r16_3 = tmp / "r16_3.bin"
        r16_3.write_bytes(
            struct.pack("<dd", -74.006, 40.7128)
            + struct.pack("<dd", 116.397, 39.908)
            + struct.pack("<dd", 2.3522, 48.8566)
        )
        p_u3 = tmp / "u3.pts"
        subprocess.run([str(BIN), "import", "--raw", "16", "--strict", "-o", str(p_u3), str(r16_3)], check=True, stdout=subprocess.DEVNULL)
        u3_bytes = p_u3.read_bytes()
        u3_codes = list(struct.unpack("<3Q", u3_bytes))
        add("pts_untimed_3pts", "pts_untimed_3pts.pts", "pts", "ok", u3_bytes, format="pts_untimed", count=3, codes=u3_codes)

        # Valid 40-byte untimed .pts whose first 36 bytes form a valid 0-count timed header!
        r24_0 = tmp / "r24_0.bin"
        r24_0.write_bytes(b"")
        p_t0 = tmp / "t0.pts"
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_t0), str(r24_0)], check=True, stdout=subprocess.DEVNULL)
        t0_bytes = p_t0.read_bytes()
        u40_bytes = t0_bytes + b"\x11\x22\x33\x44"
        u40_codes = list(struct.unpack("<5Q", u40_bytes))
        add("pts_untimed_40b_magic", "pts_untimed_40b_magic.pts", "pts", "ok", u40_bytes, format="pts_untimed", count=5, codes=u40_codes)
        add("pts_untimed_bad_len", "pts_untimed_bad_len.pts", "pts", "err", b"\x00" * 12, error_match="neither 8*N")

        # ---- 2. Timed .pts (8 vectors) ----
        add("pts_timed_empty", "pts_timed_empty.pts", "pts", "ok", t0_bytes, format="pts_timed", count=0, codes=[], times=[])

        r24_3 = tmp / "r24_3.bin"
        r24_3.write_bytes(
            struct.pack("<ddq", -74.006, 40.7128, -2208574800)
            + struct.pack("<ddq", 116.397, 39.908, 0)
            + struct.pack("<ddq", 2.3522, 48.8566, 1704067200)
        )
        p_t3 = tmp / "t3.pts"
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_t3), str(r24_3)], check=True, stdout=subprocess.DEVNULL)
        t3_bytes = p_t3.read_bytes()
        t3_codes = [struct.unpack_from("<Qq", t3_bytes, 36 + 16 * i)[0] for i in range(3)]
        t3_times = [struct.unpack_from("<Qq", t3_bytes, 36 + 16 * i)[1] for i in range(3)]
        add("pts_timed_3pts", "pts_timed_3pts.pts", "pts", "ok", t3_bytes, format="pts_timed", count=3, codes=t3_codes, times=t3_times)

        b = bytearray(t0_bytes); b[0] = ord("X")
        add("pts_bad_magic", "pts_bad_magic.pts", "pts_timed", "err", bytes(b), error_match="magic")

        b = bytearray(t0_bytes); struct.pack_into("<I", b, 8, 9); struct.pack_into("<I", b, 24, crc32(bytes(b[:24])))
        add("pts_bad_version", "pts_bad_version.pts", "pts_timed", "err", bytes(b), error_match="version")

        b = bytearray(t3_bytes); b[24] ^= 0xFF
        add("pts_bad_crc", "pts_bad_crc.pts", "pts_timed", "err", bytes(b), error_match="CRC-32")

        b = bytearray(t0_bytes); b[28] = 1
        add("pts_bad_reserved", "pts_bad_reserved.pts", "pts_timed", "err", bytes(b), error_match="reserved")

        add("pts_truncated", "pts_truncated.pts", "pts_timed", "err", t3_bytes[:-4], error_match="does not match file size")

        # Valid 1-record timed .pts header CRC, record ts = INT64_MIN (out of [IMPORT_TIME_MIN, IMPORT_TIME_MAX])
        b = bytearray(36 + 16)
        b[0:8] = b"GPSTPTT\x00"
        struct.pack_into("<IIQ", b, 8, 1, 16, 1)
        struct.pack_into("<I", b, 24, crc32(bytes(b[:24])))
        struct.pack_into("<Qq", b, 36, t3_codes[0], -(1 << 63))
        add("pts_timed_bad_ts", "pts_timed_bad_ts.pts", "pts_timed", "err", bytes(b), error_match="timestamp")

        # ---- 3. .gpt v1 (6 vectors) ----
        g1_0 = tmp / "g1_0.gpt"
        subprocess.run([str(BIN), "build", "--format", "v1", "-o", str(g1_0), str(tmp / "empty_u.pts")] if False else [str(BIN), "import", "--raw", "16", "-o", str(tmp / "empty_u.pts"), str(r24_0)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--format", "v1", "-o", str(g1_0), str(tmp / "empty_u.pts")], check=True, stdout=subprocess.DEVNULL)
        add("gpt_v1_empty", "gpt_v1_empty.gpt", "gpt", "ok", g1_0.read_bytes(), format="gpt_v1", count=0, codes=[])

        r16_4 = tmp / "r16_4.bin"
        r16_4.write_bytes(
            struct.pack("<dd", -74.006, 40.7128)
            + struct.pack("<dd", -74.006, 40.7128)
            + struct.pack("<dd", 116.397, 39.908)
            + struct.pack("<dd", 2.3522, 48.8566)
        )
        p_u4 = tmp / "u4.pts"
        subprocess.run([str(BIN), "import", "--raw", "16", "-o", str(p_u4), str(r16_4)], check=True, stdout=subprocess.DEVNULL)
        g1_4 = tmp / "g1_4.gpt"
        subprocess.run([str(BIN), "build", "--format", "v1", "-o", str(g1_4), str(p_u4)], check=True, stdout=subprocess.DEVNULL)
        g1_4_bytes = g1_4.read_bytes()
        g1_4_codes = list(struct.unpack_from("<4Q", g1_4_bytes, 256))
        add("gpt_v1_4pts", "gpt_v1_4pts.gpt", "gpt", "ok", g1_4_bytes, format="gpt_v1", count=4, codes=g1_4_codes)

        b = bytearray(g1_4_bytes); b[0] = ord("X")
        add("gpt_bad_magic", "gpt_bad_magic.gpt", "gpt", "err", bytes(b), error_match="magic")

        b = bytearray(g1_4_bytes); struct.pack_into("<I", b, 8, 99)
        add("gpt_bad_version", "gpt_bad_version.gpt", "gpt", "err", bytes(b), error_match="version")

        b = bytearray(g1_4_bytes); struct.pack_into("<Q", b, 40, 9999)
        add("gpt_bad_stats", "gpt_bad_stats.gpt", "gpt", "err", bytes(b), error_match="max_pixel_count")

        b = bytearray(g1_4_bytes)
        c0, c1 = struct.unpack_from("<2Q", b, 256)
        c3 = struct.unpack_from("<Q", b, 256 + 24)[0]
        struct.pack_into("<Q", b, 256, c3)
        struct.pack_into("<Q", b, 256 + 24, c0)
        add("gpt_unsorted", "gpt_unsorted.gpt", "gpt", "err", bytes(b), error_match="not sorted")

        # ---- 4. .gpt2 v2 (23 vectors) ----
        g2_0 = tmp / "g2_0.gpt2"
        subprocess.run([str(BIN), "build", "--format", "v2", "-o", str(g2_0), str(tmp / "empty_u.pts")], check=True, stdout=subprocess.DEVNULL)
        add("gpt2_empty", "gpt2_empty.gpt2", "gpt2", "ok", g2_0.read_bytes(), format="gpt2", count=0, codes=[])

        # 65-pt untimed .gpt2 (2 FOR-64 sub-blocks: 64 + 1, with non-zero trailing pad bits in sub-block 0)
        r16_65 = tmp / "r16_65.bin"
        r16_65.write_bytes(b"".join(struct.pack("<dd", -74.0 + i * 0.01, 40.7 + (i % 7) * 0.01) for i in range(65)))
        p_u65 = tmp / "u65.pts"
        subprocess.run([str(BIN), "import", "--raw", "16", "-o", str(p_u65), str(r16_65)], check=True, stdout=subprocess.DEVNULL)
        g2_65 = tmp / "g2_65.gpt2"
        subprocess.run([str(BIN), "build", "--format", "v2", "-o", str(g2_65), str(p_u65)], check=True, stdout=subprocess.DEVNULL)
        g2_65_bytes = g2_65.read_bytes()
        g2_65_codes = sorted(struct.unpack("<65Q", p_u65.read_bytes()))
        add("gpt2_untimed_65pts", "gpt2_untimed_65pts.gpt2", "gpt2", "ok", g2_65_bytes, format="gpt2", count=65, codes=g2_65_codes)

        # 10-pt timed .gpt2 with WM (buckets spanning 0..8 -> max_bucket=8, wm_bits=4)
        wm_pts = [(-74.0 + i * 0.02, 40.7 + (i % 3) * 0.02, 1700000000 + (i % 9) * 60) for i in range(10)]
        r24_10 = tmp / "r24_10.bin"
        r24_10.write_bytes(b"".join(struct.pack("<ddq", *p) for p in wm_pts))
        p_t10 = tmp / "t10.pts"
        subprocess.run([str(BIN), "import", "--raw", "24", "-o", str(p_t10), str(r24_10)], check=True, stdout=subprocess.DEVNULL)
        g2_wm = tmp / "g2_wm.gpt2"
        subprocess.run([str(BIN), "build", "--format", "v2", "--time-step", "60", "-o", str(g2_wm), str(p_t10)], check=True, stdout=subprocess.DEVNULL)
        g2_wm_bytes = g2_wm.read_bytes()
        # Sort (code, ts) ascending to derive expected Morton codes & buckets
        raw_t10 = p_t10.read_bytes()
        pairs = sorted(struct.unpack_from("<Qq", raw_t10, 36 + 16 * i) for i in range(10))
        wm_codes = [c for c, _ in pairs]
        wm_buckets = [(ts - 1700000000) // 60 for _, ts in pairs]
        add(
            "gpt2_timed_wm",
            "gpt2_timed_wm.gpt2",
            "gpt2",
            "ok",
            g2_wm_bytes,
            format="gpt2",
            count=10,
            codes=wm_codes,
            buckets=wm_buckets,
        )

        # 131,072 identical-point dense-pyramid .gpt2 (~24 KiB on disk, 32 superblocks + 25 real pyramid tiles!)
        # Choose a non-zero pixel cell (cell > 1 at z=0) so every blob has a leading zero-run > 1!
        r16_pyr = tmp / "r16_pyr.bin"
        r16_pyr.write_bytes(struct.pack("<dd", 116.397, 39.908) * 131072)
        p_pyr = tmp / "pyr.pts"
        subprocess.run([str(BIN), "import", "--raw", "16", "-o", str(p_pyr), str(r16_pyr)], check=True, stdout=subprocess.DEVNULL)
        g2_pyr = tmp / "g2_pyr.gpt2"
        subprocess.run([str(BIN), "build", "--format", "v2", "-o", str(g2_pyr), str(p_pyr)], check=True, stdout=subprocess.DEVNULL)
        g2_pyr_bytes = g2_pyr.read_bytes()
        pyr_code = struct.unpack_from("<Q", p_pyr.read_bytes(), 0)[0]
        add(
            "gpt2_pyr_131072",
            "gpt2_pyr_131072.gpt2",
            "gpt2",
            "ok",
            g2_pyr_bytes,
            format="gpt2",
            count=131072,
            pidx_count=25,
            constant_code=pyr_code,
        )

        # ---- Negative .gpt2 vectors (single-defect, outer CRCs repaired!) ----
        b = bytearray(g2_65_bytes); b[0] = ord("X")
        add("gpt2_bad_magic", "gpt2_bad_magic.gpt2", "gpt2", "err", bytes(b), error_match="magic")

        b = bytearray(g2_65_bytes); struct.pack_into("<I", b, 8, 3); repair_gpt2_hdr_crc(b)
        add("gpt2_bad_version", "gpt2_bad_version.gpt2", "gpt2", "err", bytes(b), error_match="version")

        b = bytearray(g2_65_bytes); struct.pack_into("<I", b, 20, 2); repair_gpt2_hdr_crc(b)
        add("gpt2_unknown_flag", "gpt2_unknown_flag.gpt2", "gpt2", "err", bytes(b), error_match="unknown .gpt2 flag")

        b = bytearray(g2_65_bytes); b[400] = 0x5A; repair_gpt2_hdr_crc(b)
        add("gpt2_bad_reserved", "gpt2_bad_reserved.gpt2", "gpt2", "err", bytes(b), error_match="reserved")

        b = bytearray(g2_65_bytes); b[16] ^= 0xFF
        add("gpt2_bad_hdr_crc", "gpt2_bad_hdr_crc.gpt2", "gpt2", "err", bytes(b), error_match="header CRC-32")

        b = bytearray(g2_65_bytes); b[336] ^= 0xFF; repair_gpt2_hdr_crc(b)
        add("gpt2_bad_dir_crc", "gpt2_bad_dir_crc.gpt2", "gpt2", "err", bytes(b), error_match="directory CRC-32")

        b = bytearray(g2_65_bytes); b[520] ^= 0x01
        add("gpt2_bad_sb_crc", "gpt2_bad_sb_crc.gpt2", "gpt2", "err", bytes(b), error_match="superblock 0 CRC-32")

        # Non-zero FOR-64 trailing padding bit in sub-block 0 (with block_crc, dir_crc, hdr_crc all repaired!)
        b = bytearray(g2_65_bytes)
        rel0, rel1 = struct.unpack_from("<2H", b, 512)
        bw0 = b[512 + rel0 + 8]
        rem_bits = (63 * bw0) % 8
        assert rem_bits != 0, f"expected non-byte-aligned sub-block 0 (bw={bw0})"
        b[512 + rel1 - 1] |= 1 << rem_bits
        dir_off = struct.unpack_from("<Q", b, 312)[0]
        sb0_end = struct.unpack_from("<Q", b, dir_off + 16)[0]
        struct.pack_into("<I", b, dir_off + 24, crc32(bytes(b[512:sb0_end])))
        repair_gpt2_dir_and_hdr(b)
        add("gpt2_bad_for64_pad", "gpt2_bad_for64_pad.gpt2", "gpt2", "err", bytes(b), error_match="trailing padding bits")

        # Non-minimal FOR-64 bit width bw in sub-block 1 (m=1, bw=0 -> set bw=1 with 0 extra payload bytes! Still len=9!)
        b = bytearray(g2_65_bytes)
        b[512 + rel1 + 8] = 1  # sub-block 1 has m=1 key, so payload_bytes is still 0, but minimal bw is 0 != 1!
        struct.pack_into("<I", b, dir_off + 24, crc32(bytes(b[512:sb0_end])))
        repair_gpt2_dir_and_hdr(b)
        add("gpt2_bad_for64_bw", "gpt2_bad_for64_bw.gpt2", "gpt2", "err", bytes(b), error_match="non-canonical FOR-64 bit width")

        # Pyramid negative vectors derived from g2_pyr_131072.gpt2:
        b = bytearray(g2_pyr_bytes); b[340] ^= 0xFF; repair_gpt2_hdr_crc(b)
        add("gpt2_bad_pidx_crc", "gpt2_bad_pidx_crc.gpt2", "gpt2", "err", bytes(b), error_match="pyramid index CRC-32")

        # Root tile z=0 cell for pyr_code
        z0_cell = (pyr_code >> 48) & 0xFFFF
        assert z0_cell >= 2 and z0_cell < 65534
        # 1) Non-canonical LEB128 (trailing 0x00 on count or zrun token)
        overlong_zrun = bytes([(z0_cell << 1 | 1) & 0x7F | 0x80, ((z0_cell << 1 | 1) >> 7) & 0x7F | 0x80, 0x00])
        if ((z0_cell << 1 | 1) >> 7) == 0:
            overlong_zrun = bytes([(z0_cell << 1 | 1) | 0x80, 0x00])
        else:
            # Make exact 1-byte overlong version of the canonical encoding: set continuation bit on last byte + append 0x00
            canon = bytearray(encode_leb128((z0_cell << 1) | 1))
            canon[-1] |= 0x80
            canon.append(0x00)
            overlong_zrun = bytes(canon)
        bad_leb_blob = overlong_zrun + encode_leb128(131072 << 1) + encode_leb128(((65536 - z0_cell - 1) << 1) | 1)
        add(
            "gpt2_pyr_bad_leb128",
            "gpt2_pyr_bad_leb128.gpt2",
            "gpt2",
            "err",
            rewrite_pyramid_blob(g2_pyr_bytes, 0, bad_leb_blob),
            error_match="non-canonical LEB128",
        )

        # 2) Adjacent zero-run tokens (split leading zrun into 1 + (z0_cell - 1))
        adj_blob = (
            encode_leb128((1 << 1) | 1)
            + encode_leb128(((z0_cell - 1) << 1) | 1)
            + encode_leb128(131072 << 1)
            + encode_leb128(((65536 - z0_cell - 1) << 1) | 1)
        )
        add(
            "gpt2_pyr_adj_zrun",
            "gpt2_pyr_adj_zrun.gpt2",
            "gpt2",
            "err",
            rewrite_pyramid_blob(g2_pyr_bytes, 0, adj_blob),
            error_match="adjacent zero-run",
        )

        # 3) Overlapping pyramid blobs in pidx (point pidx[1] at pidx[0]'s offset + repair pidx_crc & hdr_crc)
        b = bytearray(g2_pyr_bytes)
        pidx_off_p = struct.unpack_from("<Q", b, 320)[0]
        off0 = struct.unpack_from("<Q", b, pidx_off_p + 8)[0]
        struct.pack_into("<Q", b, pidx_off_p + 32 + 8, off0)
        repair_gpt2_pidx_and_hdr(b)
        add("gpt2_pyr_overlap", "gpt2_pyr_overlap.gpt2", "gpt2", "err", bytes(b), error_match="gap or overlap")

        # 4) Missing dense pyramid tile (remove z=24 entry from pidx and trim its leading blob from [pyr_off, dir_off))
        b = bytearray(g2_pyr_bytes)
        pyr_off_p, dir_off_p, pidx_off_p = struct.unpack_from("<QQQ", b, 304)
        # z=24 is pidx[24] AND the VERY FIRST blob at pyr_off_p (zoom-descending layout)!
        tk24, foff24, _, clen24, _ = struct.unpack_from("<QQQII", b, pidx_off_p + 24 * 32)
        assert (tk24 >> 48) == 24 and foff24 == pyr_off_p
        kept_pyr = bytes(b[pyr_off_p + clen24 : dir_off_p])
        dir_b = bytes(b[dir_off_p:pidx_off_p])
        new_pidx_b = bytearray()
        for idx in range(24):
            tk, foff, tpts, clen, bcrc = struct.unpack_from("<QQQII", b, pidx_off_p + idx * 32)
            new_pidx_b.extend(struct.pack("<QQQII", tk, foff - clen24, tpts, clen, bcrc))
        new_dir_off_p = pyr_off_p + len(kept_pyr)
        new_pidx_off_p = new_dir_off_p + len(dir_b)
        m_out = bytearray(b[:pyr_off_p]) + bytearray(kept_pyr) + bytearray(dir_b) + new_pidx_b
        struct.pack_into("<Q", m_out, 288, 24)  # pidx_count = 24
        struct.pack_into("<QQQ", m_out, 312, new_dir_off_p, new_pidx_off_p, len(m_out))
        repair_gpt2_dir_and_hdr(m_out)
        repair_gpt2_pidx_and_hdr(m_out)
        add("gpt2_pyr_missing_tile", "gpt2_pyr_missing_tile.gpt2", "gpt2", "err", bytes(m_out), error_match="missing dense pyramid")

        # ---- Wavelet Matrix negative vectors (derived from g2_wm_bytes) ----
        wm_off = struct.unpack_from("<Q", g2_wm_bytes, 344)[0]
        pidx_off_w = struct.unpack_from("<Q", g2_wm_bytes, 320)[0]
        assert wm_off > pidx_off_w, "expected non-empty pre-WM alignment pad in 10-pt timed .gpt2"

        b = bytearray(g2_wm_bytes); b[wm_off + 200] ^= 0x01
        add("gpt2_bad_wm_crc", "gpt2_bad_wm_crc.gpt2", "gpt2", "err", bytes(b), error_match="WM chunk CRC-32")

        b = bytearray(g2_wm_bytes); b[pidx_off_w] = 0xFF
        add("gpt2_bad_wm_pad", "gpt2_bad_wm_pad.gpt2", "gpt2", "err", bytes(b), error_match="alignment padding before WM")

        # Non-minimal wm_bits: bump wm_bits 4 -> 5, prepend one all-zero MSB level (1 line = 64 B), repair all CRCs!
        b = bytearray(g2_wm_bytes)
        whdr = bytearray(b[wm_off : wm_off + 192])
        old_lines = bytes(b[wm_off + 192 : wm_off + 192 + 4 * 64])
        old_crcs = list(struct.unpack_from("<4I", b, wm_off + 192 + 4 * 64))
        old_ones = list(struct.unpack_from("<4H", b, wm_off + 192 + 4 * 64 + 16))
        old_zeros = list(struct.unpack_from("<16Q", whdr, 64))
        # New level 0 is all zeros (10 zeros, 0 ones, 1 line of 64 zero bytes)
        new_zeros = [10] + old_zeros[:4] + [0] * 11
        struct.pack_into("<16Q", whdr, 64, *new_zeros)
        zero_line = b"\x00" * 64
        new_lines = zero_line + old_lines
        new_crcs = [crc32(zero_line)] + old_crcs
        new_ones = [0] + old_ones
        new_wm = bytes(whdr) + new_lines + struct.pack("<5I", *new_crcs) + struct.pack("<5H", *new_ones)
        wm5 = bytearray(b[:wm_off]) + bytearray(new_wm)
        struct.pack_into("<Q", wm5, 328, len(wm5))
        struct.pack_into("<Q", wm5, 352, len(new_wm))
        struct.pack_into("<I", wm5, 376, 5)  # non-minimal wm_bits=5 for max_bucket=8 (minimal is 4)
        repair_gpt2_wm_meta_and_hdr(wm5)
        add("gpt2_bad_wm_bits", "gpt2_bad_wm_bits.gpt2", "gpt2", "err", bytes(wm5), error_match="max_bucket/wm_bits inconsistent")

        # Endpoint-presence violation: bump t_max by +60 and max_bucket 8 -> 9 (still minimal wm_bits=4), repair CRCs!
        b = bytearray(g2_wm_bytes)
        t_max = struct.unpack_from("<q", b, wm_off + 40)[0]
        struct.pack_into("<q", b, wm_off + 40, t_max + 60)
        struct.pack_into("<I", b, wm_off + 48, 9)
        repair_gpt2_wm_meta_and_hdr(b)
        add("gpt2_bad_wm_endpoint", "gpt2_bad_wm_endpoint.gpt2", "gpt2", "err", bytes(b), error_match="0 points in max_bucket")
        # The same with the largest number that has four bits: a reader sees that no point is above it, but not that none is there.
        struct.pack_into("<q", b, wm_off + 40, t_max + 7 * 60)
        struct.pack_into("<I", b, wm_off + 48, 15)
        repair_gpt2_wm_meta_and_hdr(b)
        add("gpt2_bad_wm_last_step", "gpt2_bad_wm_last_step.gpt2", "gpt2", "err", bytes(b), error_match="0 points in max_bucket")

        # WM prefix1 discontinuity: corrupt line 0 prefix1 from 0 -> 1, repair chunk_crcs[0], wm_crc32, hdr_crc!
        b = bytearray(g2_wm_bytes)
        line0_off = wm_off + 192
        struct.pack_into("<Q", b, line0_off, 1)
        crcs_off = wm_off + 192 + 4 * 64
        struct.pack_into("<I", b, crcs_off, crc32(bytes(b[line0_off : line0_off + 64])))
        repair_gpt2_wm_meta_and_hdr(b)
        add("gpt2_bad_wm_prefix", "gpt2_bad_wm_prefix.gpt2", "gpt2", "err", bytes(b), error_match="prefix1 discontinuity")

        # ---- 5. Numerical .counts tiles (GPSCNT1: C1-C6 and N1-N11; with sums of values C7-C13 and N12-N27) ----
        def pack_counts(z, x, y, flags, t0, t1, points, max_cell, raw_tokens, codec=None, body=None,
                        raw_crc_ov=None, raw_len_ov=None, res14=b"\x00\x00", res68=b"\x00" * 8, bad_hcrc=False):
            rlen = len(raw_tokens) if raw_len_ov is None else raw_len_ov
            rcrc = crc32(raw_tokens) if raw_crc_ov is None else raw_crc_ov
            if codec is None:
                codec = 1 if rlen > 64 else 0
            if body is None:
                body = zlib.compress(raw_tokens, 6) if codec == 1 else raw_tokens
            hdr = bytearray(80)
            hdr[0:8] = b"GPSCNT1\x00"
            struct.pack_into("<HBBBB", hdr, 8, 80, 1, codec, z, flags)
            hdr[14:16] = res14
            struct.pack_into("<IIqqQQIII", hdr, 16, x, y, t0, t1, points, max_cell, rlen, rcrc, len(body))
            hdr[68:76] = res68
            hcrc = crc32(bytes(hdr[:76]))
            if bad_hcrc:
                hcrc ^= 0xFFFFFFFF
            struct.pack_into("<I", hdr, 76, hcrc)
            return bytes(hdr) + body

        # C1: empty tile -> tokens = 81 80 08 ((65536 << 1) | 1), codec=0
        t_c1 = encode_leb128((65536 << 1) | 1)
        assert t_c1 == bytes([0x81, 0x80, 0x08])
        add("counts_c1_empty", "counts_c1_empty.counts", "counts", "ok",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, t_c1), format="counts",
            z=0, x=0, y=0, t0=0, t1=0, count=0, max_cell=0, codec=0)

        # C2: count 1 at Morton cell 0 -> 02 ff ff 07, codec=0
        t_c2 = encode_leb128(1 << 1) + encode_leb128((65535 << 1) | 1)
        assert t_c2 == bytes([0x02, 0xFF, 0xFF, 0x07])
        add("counts_c2_cell0", "counts_c2_cell0.counts", "counts", "ok",
            pack_counts(4, 3, 5, 0, 0, 0, 1, 1, t_c2), format="counts",
            z=4, x=3, y=5, t0=0, t1=0, count=1, max_cell=1, codec=0, nz_sample={"0": 1, "1": 0})

        # C3: count 1 at Morton cell 65535 -> ff ff 07 02, codec=0
        t_c3 = encode_leb128((65535 << 1) | 1) + encode_leb128(1 << 1)
        assert t_c3 == bytes([0xFF, 0xFF, 0x07, 0x02])
        add("counts_c3_cell65535", "counts_c3_cell65535.counts", "counts", "ok",
            pack_counts(4, 15, 15, 0, 0, 0, 1, 1, t_c3), format="counts",
            z=4, x=15, y=15, t0=0, t1=0, count=1, max_cell=1, codec=0, nz_sample={"65535": 1, "0": 0})

        # C4: count 2^62 at Morton cell 0 (10-byte LEB128 = 80*9 + 01), codec=0
        v_c4 = 1 << 62
        t_c4 = encode_leb128(v_c4 << 1) + encode_leb128((65535 << 1) | 1)
        assert len(encode_leb128(v_c4 << 1)) == 10
        add("counts_c4_2p62", "counts_c4_2p62.counts", "counts", "ok",
            pack_counts(0, 0, 0, 0, 0, 0, v_c4, v_c4, t_c4), format="counts",
            z=0, x=0, y=0, t0=0, t1=0, count=v_c4, max_cell=v_c4, codec=0, nz_sample={"0": v_c4})

        # C5: checkerboard / dense pattern (raw_len > 64 -> codec=1 zlib)
        c5_tok = bytearray()
        c5_pts = 0
        for idx in range(64):
            val = idx + 1
            c5_tok += encode_leb128(val << 1)
            if idx < 63:
                c5_tok += encode_leb128((1 << 1) | 1)  # 1 zero between each count
            c5_pts += val
        c5_tok += encode_leb128(((65536 - 127) << 1) | 1)
        assert len(c5_tok) > 64
        add("counts_c5_checkerboard_zlib", "counts_c5_checkerboard_zlib.counts", "counts", "ok",
            pack_counts(8, 100, 120, 0, 0, 0, c5_pts, 64, bytes(c5_tok)), format="counts",
            z=8, x=100, y=120, t0=0, t1=0, count=c5_pts, max_cell=64, codec=1,
            nz_sample={"0": 1, "1": 0, "2": 2, "4": 3, "126": 64, "127": 0})

        # C6: timed tile with pre-1970 t0 and positive t1 echo, codec=1
        add("counts_c6_timed", "counts_c6_timed.counts", "counts", "ok",
            pack_counts(12, 1205, 1539, 1, -2208574800, 1704067200, c5_pts, 64, bytes(c5_tok)), format="counts",
            z=12, x=1205, y=1539, t0=-2208574800, t1=1704067200, count=c5_pts, max_cell=64, codec=1,
            nz_sample={"0": 1, "2": 2, "126": 64, "127": 0})

        # N1-N11: single-defect negative GPSCNT1 vectors (outer CRCs repaired to reach exact target check!)
        n1_tok = encode_leb128((1 << 1) | 1) + encode_leb128((65535 << 1) | 1)
        add("counts_n1_adj_zrun", "counts_n1_adj_zrun.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, n1_tok), error_match="adjacent zero-run")

        n2_tok = b"\x00" + encode_leb128((65536 << 1) | 1)
        add("counts_n2_zero_tok", "counts_n2_zero_tok.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, n2_tok), error_match="forbidden zero token")

        n3_tok = encode_leb128((65535 << 1) | 1)
        add("counts_n3_short_cells", "counts_n3_short_cells.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, n3_tok), error_match="cell/point mismatch")

        n4_tok = bytes([0x82, 0x00]) + encode_leb128((65535 << 1) | 1)  # overlong LEB128 for 2
        add("counts_n4_overlong_leb", "counts_n4_overlong_leb.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 1, 1, n4_tok), error_match="non-canonical LEB128")

        add("counts_n5_bad_raw_crc", "counts_n5_bad_raw_crc.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, t_c1, raw_crc_ov=crc32(t_c1) ^ 1), error_match="raw_crc32 mismatch")

        add("counts_n6_bad_hdr_crc", "counts_n6_bad_hdr_crc.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, t_c1, bad_hcrc=True), error_match="header CRC-32 mismatch")

        # N7: codec=1 zlib body inflates to len(c5_tok) + 1 != raw_len
        n7_body = zlib.compress(bytes(c5_tok) + b"\x00", 6)
        add("counts_n7_bad_inflate_len", "counts_n7_bad_inflate_len.counts", "counts", "err",
            pack_counts(8, 100, 120, 0, 0, 0, c5_pts, 64, bytes(c5_tok), codec=1, body=n7_body),
            error_match="inflated length")

        # N8: codec=1 valid zlib body + 1 trailing junk byte
        n8_body = zlib.compress(bytes(c5_tok), 6) + b"\xFF"
        add("counts_n8_trailing_bytes", "counts_n8_trailing_bytes.counts", "counts", "err",
            pack_counts(8, 100, 120, 0, 0, 0, c5_pts, 64, bytes(c5_tok), codec=1, body=n8_body),
            error_match="trailing bytes")

        # N9: non-zero reserved byte [14]
        add("counts_n9_bad_reserved", "counts_n9_bad_reserved.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 0, 0, t_c1, res14=b"\x01\x00"), error_match="reserved")

        # N10: codec=0 with raw_len > 64 (violates deterministic codec rule!)
        add("counts_n10_wrong_codec", "counts_n10_wrong_codec.counts", "counts", "err",
            pack_counts(8, 100, 120, 0, 0, 0, c5_pts, 64, bytes(c5_tok), codec=0, body=bytes(c5_tok)),
            error_match="non-deterministic codec")

        # N11: a zero run of length 0 between two non-zero cells (every other number is right)
        n11_tok = encode_leb128(3 << 1) + encode_leb128((0 << 1) | 1) + encode_leb128(4 << 1) + encode_leb128((65534 << 1) | 1)
        add("counts_n11_empty_zrun", "counts_n11_empty_zrun.counts", "counts", "err",
            pack_counts(0, 0, 0, 0, 0, 0, 7, 4, n11_tok), error_match="invalid or adjacent zero-run")

        # With what the points' values add up to (FORMAT.md 5.3): one more number for each cell with points, behind all cells.
        def sums_tile(cells, sums, base, decimals, z=6, x=33, y=21, times=None, raw=None, flags=2, res15=0, **lies):
            """`cells` {cell: points}; `raw` instead of the bytes that belong to `sums`; `lies` for pack_counts()."""
            tokens, at = b"", 0
            for cell, n in sorted(cells.items()):
                tokens += (encode_leb128((cell - at) << 1 | 1) if cell > at else b"") + encode_leb128(n << 1)
                at = cell + 1
            tokens += encode_leb128((65536 - at) << 1 | 1) if at < 65536 else b""
            tokens += b"".join(map(encode_leb128, sums)) if raw is None else raw
            t0, t1 = times or lies.pop("times_without_flag", (0, 0))
            return pack_counts(z, x, y, flags | (times is not None), t0, t1, sum(cells.values()), max(cells.values(), default=0), tokens,
                               res14=bytes((decimals, res15)), res68=struct.pack("<q", base), **lies)

        def sums_ok(name, cells, sums, base, decimals, codec=0, times=None):
            t0, t1 = times or (0, 0)
            add(f"counts_{name}", f"counts_{name}.counts", "counts", "ok", sums_tile(cells, sums, base, decimals, times=times), format="counts", z=6, x=33, y=21, t0=t0, t1=t1,
                count=sum(cells.values()), max_cell=max(cells.values(), default=0), codec=codec, base=base, decimals=decimals,
                nz_sample={str(c): cells[c] for c in list(cells)[:5]}, sums_sample={str(c): s for c, s in list(zip(sorted(cells), sums))[:5]})

        most = 0xFFFFFFFE  # a value is at most so much more than the base
        sums_ok("c7_sums", {0: 1, 1: 2}, [0, 5], -50, 1)
        sums_ok("c8_sums_largest", {65535: 3}, [3 * most], -(1 << 62), 9, times=(-5, 1704067200))
        sums_ok("c9_sums_zlib", {7 * i: i % 5 + 1 for i in range(100)}, [i * 1000 % (most * (i % 5 + 1)) for i in range(100)], 1 << 62, 0, codec=1)
        sums_ok("c10_sums_of_no_points", {}, [], 12345, 2)
        # Points in every cell, whose numbers take 983,040 bytes: more than a tile without sums may have. And tokens and sums of 64 bytes together, and of 65.
        sums_ok("c11_sums_everywhere", {c: (1 << 40) + c % 7 for c in range(65536)}, [(1 << 62) + c % 11 * 3 for c in range(65536)], -1, 3, codec=1)
        sums_ok("c12_sums_of_64_bytes", {c: 1 for c in range(30)}, [128, *range(29)], 0, 0)
        sums_ok("c13_sums_of_65_bytes", {c: 1 for c in range(31)}, list(range(31)), 0, 0, codec=1)
        two = {0: 1, 1: 2}
        for name, match, wrong in (
            ("n12_sum_missing", "fewer than cells with points", dict(sums=[0])),
            ("n13_sum_more", "more than cells with points", dict(sums=[0, 5, 0])),
            ("n14_sum_overlong", "isn't canonical", dict(sums=[], raw=b"\x00\x85\x00")),
            ("n15_sum_too_large", "can't add up to", dict(sums=[most + 1, 5])),
            ("n16_sum_cut", "end within a number", dict(sums=[], raw=b"\x00\x85")),
            ("n17_sums_decimals", "sums with 10 decimals", dict(sums=[0, 5], decimals=10)),
            ("n18_sums_base", "counted from 4611686018427387905", dict(sums=[0, 5], base=(1 << 62) + 1)),
            ("n19_base_without_sums", "reserved", dict(sums=[], base=-50, decimals=0, flags=0)),
            ("n20_sums_reserved", "reserved", dict(sums=[0, 5], res15=1)),
            ("n21_unknown_flag", "unknown GPSCNT1 flag", dict(sums=[0, 5], flags=6)),
            ("n22_sums_times", "non-zero t0/t1", dict(sums=[0, 5], times_without_flag=(0, 60))),
            ("n23_sums_crc", "raw_crc32 mismatch", dict(sums=[0, 5], raw_crc_ov=1)),
            ("n24_sums_too_long", "raw_len 1310721 out of bounds", dict(sums=[], raw=bytes(1310721 - 5))),
        ):
            add(f"counts_{name}", f"counts_{name}.counts", "counts", "err", sums_tile(two, **{"base": -50, "decimals": 1, **wrong}), error_match=match)
        # Nothing but the beginning of one number, where the cells' tokens should be: a reader mustn't collect it up to its end.
        add("counts_n25_sums_endless_token", "counts_n25_sums_endless_token.counts", "counts", "err",
            pack_counts(6, 33, 21, 2, 0, 0, 3, 2, b"\x81" * 1310720, res14=bytes((1, 0)), res68=struct.pack("<q", -50)), error_match="GPSCNT1 tokens have a LEB128 number that isn't canonical")
        # Packed or not goes by the bytes of tokens and sums together.
        add("counts_n26_sums_not_packed", "counts_n26_sums_not_packed.counts", "counts", "err", sums_tile({c: 1 for c in range(31)}, list(range(31)), 0, 0, codec=0),
            error_match="non-deterministic codec")
        add("counts_n27_sums_packed", "counts_n27_sums_packed.counts", "counts", "err", sums_tile({c: 1 for c in range(30)}, [128, *range(29)], 0, 0, codec=1),
            error_match="non-deterministic codec")

        # ---- 6. Epoch-slot .gpt2 vectors (Step 38: 1 positive + 3 negative) ----
        # Build a 10-pt segment aligned to grid 1700000000:60 with timestamps starting at +120s (min_bucket=2 > 0!)
        es_pts = [(-74.0 + i * 0.02, 40.7 + (i % 3) * 0.02, 1700000000 + (2 + (i % 7)) * 60) for i in range(10)]
        r24_es = tmp / "r24_es.bin"
        r24_es.write_bytes(b"".join(struct.pack("<ddq", *p) for p in es_pts))
        p_es = tmp / "es.pts"
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_es), str(r24_es)], check=True, stdout=subprocess.DEVNULL)
        g2_es = tmp / "g2_es.gpt2"
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "--slot", "0", "-o", str(g2_es), str(p_es)], check=True, stdout=subprocess.DEVNULL)
        g2_es_bytes = g2_es.read_bytes()
        add("gpt2_epoch_slot_ok", "gpt2_epoch_slot_ok.gpt2", "gpt2", "ok", g2_es_bytes, format="gpt2", count=10, pidx_count=0)

        b = bytearray(g2_es_bytes); struct.pack_into("<I", b, 20, 4); repair_gpt2_hdr_crc(b)
        add("gpt2_unknown_flag_bit2", "gpt2_unknown_flag_bit2.gpt2", "gpt2", "err", bytes(b), error_match="unknown .gpt2 flag")

        b = bytearray(g2_es_bytes); struct.pack_into("<q", b, 380, 1700000060); repair_gpt2_hdr_crc(b)
        add("gpt2_epoch_bad_anchor", "gpt2_epoch_bad_anchor.gpt2", "gpt2", "err", bytes(b), error_match="disagrees with grid_anchor")

        # Claim t_data_min is 1700000060 (min_bucket=1) when WM's smallest bucket is 2 -> 0 points in min_bucket=1!
        b = bytearray(g2_es_bytes); struct.pack_into("<q", b, 396, 1700000060); repair_gpt2_hdr_crc(b)
        add("gpt2_epoch_bad_min_bkt", "gpt2_epoch_bad_min_bkt.gpt2", "gpt2", "err", bytes(b), error_match="min_bucket")

        # ---- 6b. A time index that counts from inside its slot (Step 41: 2 positive + 10 negative) ----
        def slot_file(name, first):
            """Ten points in buckets first..first+6 of slot 0, built by gpstiles, and each point's bucket in the file's order."""
            pts = [(-74.0 + i * 0.02, 40.7 + (i % 3) * 0.02, 1700000000 + (first + (i % 7)) * 60 + 7) for i in range(10)]
            raw, pts_file, out = tmp / f"{name}.bin", tmp / f"{name}.pts", tmp / f"{name}.gpt2"
            raw.write_bytes(b"".join(struct.pack("<ddq", *q) for q in pts))
            subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(pts_file), str(raw)], check=True, stdout=subprocess.DEVNULL)
            subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "-o", str(out), str(pts_file)], check=True, stdout=subprocess.DEVNULL)
            rec = pts_file.read_bytes()[36:]
            order = sorted(struct.unpack_from("<Qq", rec, 16 * i) for i in range(10))
            return out.read_bytes(), [(t - 1700000000) // 60 for _, t in order], max(t for _, t in order)

        # Buckets 1001..1007: 3 bits from base 1000. The builder's file must be byte for byte the one written here from the spec.
        g2, slot_b, t_max = slot_file("local_base", 1001)
        if g2 != with_time_index(g2, slot_b, 60, t_max, bits=3, base=1000):
            raise SystemExit("gpstiles build and FORMAT.md 4.6 disagree")
        add("gpt2_local_base_ok", "gpt2_local_base_ok.gpt2", "gpt2", "ok", g2, format="gpt2", count=10, pidx_count=0)

        # The same points as step 38 wrote them, counted from the slot's start in 10 bits: still valid.
        add("gpt2_epoch_slot_from_start_ok", "gpt2_epoch_slot_from_start_ok.gpt2", "gpt2", "ok",
            with_time_index(g2, slot_b, 60, t_max, bits=10, base=0, flags=3), format="gpt2", count=10, pidx_count=0)

        def bad(name, data, match):
            add(f"gpt2_local_base_{name}", f"gpt2_local_base_{name}.gpt2", "gpt2", "err", data, error_match=match)

        b = bytearray(g2); struct.pack_into("<I", b, 20, 32 + 7); repair_gpt2_hdr_crc(b)
        bad("unknown_flag_bit5", bytes(b), "unknown .gpt2 flag bits")
        b = bytearray(g2); struct.pack_into("<I", b, 20, 5); b[380:404] = bytes(24); repair_gpt2_hdr_crc(b)
        bad("without_slot", bytes(b), "unknown .gpt2 flag combination: LOCAL_WM_BASE")
        b = bytearray(g2); struct.pack_into("<I", b, 20, 3); repair_gpt2_hdr_crc(b)
        bad("not_marked", bytes(b), "disagrees with grid_anchor")
        b = bytearray(g2_es_bytes); struct.pack_into("<I", b, 20, 7); repair_gpt2_hdr_crc(b)
        bad("is_slot_start", bytes(b), "isn't a later bucket")
        b = bytearray(g2)
        wm_off, t_epoch = struct.unpack_from("<Q", b, 344)[0], struct.unpack_from("<q", b, 360)[0]
        struct.pack_into("<q", b, 360, t_epoch + 1); struct.pack_into("<q", b, wm_off + 32, t_epoch + 1); repair_gpt2_wm_meta_and_hdr(b)
        bad("between_buckets", bytes(b), "isn't a later bucket")
        bad("not_a_multiple", with_time_index(g2, slot_b, 60, t_max, bits=3, base=1001), "isn't the one for buckets")
        g2b, slot_b, t_max = slot_file("local_base_wide", 1004)  # 3 bits from 1004 would do
        bad("too_many_bits", with_time_index(g2b, slot_b, 60, t_max, bits=4, base=1000), "isn't the one for buckets")
        # All points in bucket 1001: one bit from 1000 would hold them, but the rule's base for one bucket is that bucket.
        one = [(-74.0 + i * 0.02, 40.7, 1700000000 + 1001 * 60) for i in range(4)] + [(-74.0, 40.7, 1700000000 + 1001 * 60)]
        r24_one, p_one, g2_one = tmp / "one_bit.bin", tmp / "one_bit.pts", tmp / "one_bit.gpt2"
        r24_one.write_bytes(b"".join(struct.pack("<ddq", *q) for q in one))
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_one), str(r24_one)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "-o", str(g2_one), str(p_one)], check=True, stdout=subprocess.DEVNULL)
        t_one = 1700000000 + 1001 * 60
        if g2_one.read_bytes() != with_time_index(g2_one.read_bytes(), [1001] * 5, 60, t_one, bits=1, base=1001):
            raise SystemExit("gpstiles build and FORMAT.md 4.6 disagree about one bucket")
        bad("one_bit_too_early", with_time_index(g2_one.read_bytes(), [1001] * 5, 60, t_one, bits=1, base=1000), "isn't the one for buckets")
        # Its first two points are at one place. The first one later than the second: every checksum holds, the order doesn't.
        b = bytearray(g2_one.read_bytes()); struct.pack_into("<q", b, 396, t_one - 60)
        add("gpt2_times_out_of_order", "gpt2_times_out_of_order.gpt2", "gpt2", "err",
            with_time_index(bytes(b), [1001, 1000, 1001, 1001, 1001], 60, t_one, bits=1, base=1000), error_match="out of time order")
        g2b, slot_b, t_max = slot_file("local_base_end", 65529)  # moved one bucket later: 65530..65536, and a slot has 65536
        b = bytearray(g2b); struct.pack_into("<q", b, 396, struct.unpack_from("<q", b, 396)[0] + 60)
        bad("past_the_slot", with_time_index(bytes(b), [v + 1 for v in slot_b], 60, t_max + 60, bits=4, base=65528), "outside the epoch slot")

        # ---- 6c. Sections, and the points once more in the order of their times (Step 47: 4 positive + 30 negative) ----
        # 4,206 points in minutes 0..9: 4,100 in minute 4 (two blocks), 30 each in minutes 6 and 7, none in minutes 5 and 8.
        minute = [4] * 4100 + [6] * 30 + [7] * 30 + [0, 1, 2, 3, 9, 9] + [3] * 40
        bt_raw, bt_pts, bt_plain, bt_file = (tmp / f"by_time{e}" for e in (".bin", ".pts", ".gpt2", "_too.gpt2"))
        bt_raw.write_bytes(b"".join(struct.pack("<ddq", 13.0 + (i * 37 % 4206) * 1e-5, 52.5 + (i * 91 % 61) * 1e-5, 1700000000 + m * 60 + i % 60 * (m > 0)) for i, m in enumerate(minute)))
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(bt_pts), str(bt_raw)], check=True, stdout=subprocess.DEVNULL)

        def by_time_file(out, *options):
            subprocess.run([str(BIN), "build", *options, "-o", str(out), str(bt_pts)], check=True, stdout=subprocess.DEVNULL)
            return out.read_bytes()

        records = sorted(struct.iter_unpack("<Qq", bt_pts.read_bytes()[36:]))
        lists = [[c for c, ts in records if (ts - 1700000000) // 60 == m] for m in range(10)]
        assert [len(x) for x in lists] == [1, 1, 1, 41, 4100, 0, 30, 30, 0, 2]
        plain = by_time_file(bt_plain, "--time-step", "60")

        def tord(change=lambda tables: None, points=lists):
            return b"TORD", lambda start: points_by_time(points, start, change)

        # The builder's file must be byte for byte the one written here from the spec.
        by_time = by_time_file(bt_file, "--time-step", "60", "--by-time")
        if by_time != with_sections(plain, tord()):
            raise SystemExit("gpstiles build --by-time and FORMAT.md 4.8 disagree")
        add("gpt2_by_time_ok", "gpt2_by_time_ok.gpt2", "gpt2", "ok", by_time, format="gpt2", count=4206, pidx_count=0, sections=["TORD"], without_times=True)
        # In a segment whose time index counts from inside its slot (flags = 15) the buckets are those of the time index.
        segment = by_time_file(tmp / "by_time_seg.gpt2", "--grid", "1699940000:60", "--by-time")
        assert struct.unpack_from("<I", segment, 20)[0] == 15
        before = [[]] * (1000 - format_ref.local_time_base(1000, 1009)[1])
        if segment != with_sections(by_time_file(tmp / "by_time_seg0.gpt2", "--grid", "1699940000:60"), tord(points=before + lists)):
            raise SystemExit("gpstiles build --grid --by-time and FORMAT.md 4.8 disagree")
        add("gpt2_by_time_segment_ok", "gpt2_by_time_segment_ok.gpt2", "gpt2", "ok", segment, format="gpt2", count=4206, pidx_count=0, sections=["TORD"])

        def note(start):  # a section that no program knows
            return b"written by a later version", 12345

        add("gpt2_section_unknown_ok", "gpt2_section_unknown_ok.gpt2", "gpt2", "ok", with_sections(plain, (b"NOTE", note), tord()), format="gpt2", count=4206, sections=["NOTE", "TORD"])
        add("gpt2_section_untimed_ok", "gpt2_section_untimed_ok.gpt2", "gpt2", "ok", with_sections(g2_65_bytes, (b"NOTE", note)), format="gpt2", count=65, sections=["NOTE"])

        # The wrong ones have the ten points of gpt2_timed_wm: minutes 0 to 8, two points in minute 0. Where it can be done, a file
        # breaks a single rule, so that a reader which forgets this rule takes the file.
        few = [[c for c, b in zip(wm_codes, wm_buckets) if b == m] for m in range(9)]
        assert [len(x) for x in few] == [2, 1, 1, 1, 1, 1, 1, 1, 1]
        good = with_sections(g2_wm_bytes, tord(points=few))

        def wrong(name, data, match):
            b = bytearray(data)
            repair_gpt2_hdr_crc(b)
            add(f"gpt2_section_{name}", f"gpt2_section_{name}.gpt2", "gpt2", "err", bytes(b), error_match=match)

        def patched(data, at, new):
            return data[:at] + new + data[at + len(new) :]

        record = good[408:432]
        off, size = struct.unpack_from("<QQ", record, 8)
        wrong("none", patched(g2_wm_bytes, 20, struct.pack("<I", 1 + 8)), "without a section")
        wrong("not_marked", patched(good, 20, struct.pack("<I", 1)), "reserved")
        wrong("bad_name", patched(good, 408, b"TORd"), "section name")
        wrong("after_an_unused_one", patched(good, 408, bytes(24) + record), "section name")
        both = with_sections(g2_wm_bytes, tord(points=few), (b"NOTE", note))
        wrong("gap_in_the_list", patched(both, 432, bytes(24) + both[432:456]), "section name")
        wrong("twice", with_sections(g2_wm_bytes, tord(points=few), tord(points=few)), "repeated section name")
        wrong("unknown_twice", with_sections(g2_wm_bytes, (b"NOTE", note), (b"NOTE", note)), "repeated section name")
        wrong("reserved", patched(good, 504, b"\x01"), "reserved")
        gap = with_sections(g2_wm_bytes, (b"NOTE", lambda start: (bytes(64) + b"this", 1)))
        wrong("not_right_behind", patched(gap, 416, struct.pack("<QQ", off + 64, 4)), "right behind")
        wrong("empty", with_sections(g2_wm_bytes, (b"NOTE", lambda start: (b"", 0))), "right behind")
        wrong("past_the_end", patched(good, 424, struct.pack("<Q", len(good) - off + 1)), "right behind")
        # NOTE's end, counted in 64 bits, is one byte before its beginning: so MORE, and all behind it, seem to be right.
        more = with_sections(g2_wm_bytes, (b"MORE", note))
        wrong("wraps_around", patched(more, 408, struct.pack("<4sIQQ", b"NOTE", 0, off, 2**64 - 1) + more[408:432]), "right behind")
        wrong("untimed", with_sections(g2_65_bytes, tord(points=few)), "without times")
        wrong("bad_pad", patched(good, off - 1, b"\x01"), "padding")
        wrong("bad_pad_behind", patched(good, off + size, b"\x01"), "padding")
        untimed = with_sections(g2_65_bytes, (b"NOTE", note))
        wrong("bad_pad_untimed", patched(untimed, struct.unpack_from("<Q", untimed, 416)[0] - 1, b"\x01"), "padding")
        no_points = with_sections(g2_0.read_bytes(), (b"NOTE", note))
        add("gpt2_section_of_no_points_ok", "gpt2_section_of_no_points_ok.gpt2", "gpt2", "ok", no_points, format="gpt2", count=0, sections=["NOTE"])
        wrong("bad_pad_of_no_points", patched(no_points, struct.unpack_from("<Q", no_points, 416)[0] - 1, b"\x01"), "padding")

        def wrong_order(name, change, match, **more):
            add(f"gpt2_by_time_{name}", f"gpt2_by_time_{name}.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, tord(change, few)), error_match=match, **more)

        def swap(values, i, k):
            values[i], values[k] = values[k], values[i]

        def set_to(values, i, by):
            values[i] += by

        add("gpt2_by_time_no_room_for_buckets", "gpt2_by_time_no_room_for_buckets.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, (b"TORD", lambda start: (bytes(71), 0))), error_match="no room for the buckets")
        tables = struct.pack("<9Q", *(sum(len(x) for x in few[: m + 1]) for m in range(9)))
        add("gpt2_by_time_no_room_for_directory", "gpt2_by_time_no_room_for_directory.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, (b"TORD", lambda start: (bytes(8) + tables, crc32(bytes(8) + tables)))), error_match="no room for the directory")
        wrong_order("ends_descend", lambda t: set_to(t.ends, 5, -2), "numbers of points", without_times=True)
        add("gpt2_by_time_a_point_less", "gpt2_by_time_a_point_less.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, tord(points=[*few[:8], []])), error_match="numbers of points", without_times=True)
        wrong("bad_tables", patched(good, 412, struct.pack("<I", struct.unpack_from("<I", good, 412)[0] ^ 1)), "directory CRC-32")

        def with_gap(before, behind):  # unused bytes before the first superblock or behind the last one, and every table right
            def make(start):
                data, crc = points_by_time(few, start + before)
                tables = 9 * 20 + 8 + 9 * 8
                return bytes(before) + data[:-tables] + bytes(behind) + data[-tables:], crc
            return b"TORD", make

        add("gpt2_by_time_gap_before_the_blocks", "gpt2_by_time_gap_before_the_blocks.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, with_gap(1, 0)), error_match="places of the superblocks")
        add("gpt2_by_time_gap_behind_the_blocks", "gpt2_by_time_gap_behind_the_blocks.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, with_gap(0, 1)), error_match="places of the superblocks")

        # Minute 3 has a superblock of 41 points: 11 to 331 bytes. The next one, of 4,096 points, takes or gives the rest.
        def third(size):
            return tord(lambda t: t.offs.__setitem__(4, t.offs[3] + size))

        for name, size in (("short", 10), ("long", 332)):
            add(f"gpt2_by_time_block_too_{name}", f"gpt2_by_time_block_too_{name}.gpt2", "gpt2", "err", with_sections(plain, third(size)), error_match="superblock 3")
        wrong_order("bad_block_crc", lambda t: set_to(t.crcs, 5, 1), "superblock 5 CRC-32")
        wrong_order("bad_first_key", lambda t: set_to(t.first, 5, -1), "superblock 5 first_key")
        other = [*few[:6], few[7], few[6], few[8]]
        add("gpt2_by_time_other_points", "gpt2_by_time_other_points.gpt2", "gpt2", "err", with_sections(g2_wm_bytes, tord(points=other)), error_match="not the points of each bucket")

        # The first point of minute 6 is counted for the empty minute 5: the same codes one after the other, and other hours.
        moved = [*lists[:5], lists[6][:1], lists[6][1:], *lists[7:]]
        add("gpt2_by_time_other_hour", "gpt2_by_time_other_hour.gpt2", "gpt2", "err", with_sections(plain, tord(points=moved)), error_match="numbers of points")

        first_last = [*lists[:4], lists[4][4:] + lists[4][:4], *lists[5:]]  # minute 4: its first four points in the second block
        add("gpt2_by_time_blocks_descend", "gpt2_by_time_blocks_descend.gpt2", "gpt2", "err", with_sections(plain, tord(points=first_last)), error_match="not the points of each bucket", without_times=True)

        # ---- 6d. The points' seconds (Step 49: 4 positive + 16 negative) ----
        def secs(times, step, bits, epoch=1700000000, **wrong):
            return b"SECS", lambda start: points_seconds([(t - epoch) // step for t in times], [(t - epoch) % step for t in times], step, bits, **wrong)

        def seconds_ok(name, data, want, by_place, **more):
            if data != want:
                raise SystemExit(f"{name}: gpstiles build --seconds and FORMAT.md 4.9 disagree")
            add(f"gpt2_seconds_{name}", f"gpt2_seconds_{name}.gpt2", "gpt2", "ok", data, format="gpt2", count=len(by_place),
                times_crc32=crc32(struct.pack(f"<{len(by_place)}q", *by_place)), **more)

        # 9 bits a number: two chunks, and 3 bits behind the numbers of the first one
        bt_times = [ts for _, ts in records]
        by_five = by_time_file(tmp / "seconds_300.gpt2", "--time-step", "300")
        seconds_ok("ok", by_time_file(tmp / "seconds_300s.gpt2", "--time-step", "300", "--seconds"), with_flag(with_sections(by_five, secs(bt_times, 300, 1)), 16), bt_times,
                   sections=["SECS"], without_times=True)
        # Ten steps in a slot, and the points by time, too: the buckets of the time index's last level aren't in ascending order
        slot0 = by_time_file(tmp / "seconds_slot0.gpt2", "--grid", "1699940000:60")
        base_epoch, = struct.unpack_from("<q", slot0, 360)
        seconds_ok("segment_ok", by_time_file(tmp / "seconds_slot.gpt2", "--grid", "1699940000:60", "--by-time", "--seconds"),
                   with_flag(with_sections(slot0, tord(points=before + lists), secs(bt_times, 60, struct.unpack_from("<I", slot0, 376)[0], epoch=base_epoch)), 16), bt_times, sections=["SECS", "TORD"])
        one = by_time_file(tmp / "seconds_1.gpt2", "--time-step", "1")
        seconds_ok("step_of_one_ok", by_time_file(tmp / "seconds_1s.gpt2", "--time-step", "1", "--seconds"), with_flag(one, 16), bt_times, sections=[])

        # The wrong ones have the points of gpt2_timed_wm, whose first and last times are whole minutes, and other seconds between them.
        def ten(*options, points=wm_pts):
            raw, pts, out = tmp / "ten.bin", tmp / "ten.pts", tmp / "ten.gpt2"
            raw.write_bytes(b"".join(struct.pack("<ddq", *p) for p in points))
            subprocess.run([str(BIN), "import", "--raw", "24", "-o", str(pts), str(raw)], check=True, stdout=subprocess.DEVNULL)
            subprocess.run([str(BIN), "build", *options, "-o", str(out), str(pts)], check=True, stdout=subprocess.DEVNULL)
            data = pts.read_bytes()
            return out.read_bytes(), [t for _, t in sorted(struct.iter_unpack("<Qq", data[36:]))]

        few_times = [1700000000 + 60 * b + (0 if b == 8 else (7 * i + 1) % 60) for i, b in enumerate(wm_buckets)]
        few_times[wm_buckets.index(0)] = 1700000000

        def seconds_bad(name, match, data=g2_wm_bytes, times=few_times, step=60, bits=4, flag=16, **wrong):
            add(f"gpt2_seconds_{name}", f"gpt2_seconds_{name}.gpt2", "gpt2", "err", with_flag(with_sections(data, secs(times, step, bits, **wrong)), flag), error_match=match)

        def longer(payloads):
            payloads.append(bytes(4092))

        def set_bit(at):
            def change(payloads):
                payloads[0] = (int.from_bytes(payloads[0], "little") | 1 << at).to_bytes(4092, "little")
            return change

        few = with_flag(with_sections(g2_wm_bytes, secs(few_times, 60, 4)), 16)
        seconds_ok("few_ok", few, few, few_times, sections=["SECS"], times=few_times)
        add("gpt2_seconds_no_section", "gpt2_seconds_no_section.gpt2", "gpt2", "err", with_flag(g2_wm_bytes, 16), error_match="against the flags")
        seconds_bad("not_marked", "against the flags", flag=0)
        add("gpt2_seconds_without_times", "gpt2_seconds_without_times.gpt2", "gpt2", "err", with_flag(g2_65_bytes, 16), error_match="SECONDS requires WM_TIME")
        seconds_bad("section_without_times", "without times", data=g2_65_bytes, flag=0)
        by_second, second_times = ten("--time-step", "1")
        add("gpt2_seconds_section_of_a_step_of_one", "gpt2_seconds_section_of_a_step_of_one.gpt2", "gpt2", "err",
            with_flag(with_sections(by_second, (b"SECS", lambda start: points_seconds([0] * 10, [0] * 10, 2, 4))), 16), error_match="wrong size")
        long_step, _ = ten("--time-step", "65537")
        seconds_bad("step_too_long", "more than 65536", data=long_step, times=second_times, step=65537, bits=1)
        seconds_bad("a_chunk_more", "wrong size", change=longer)
        seconds_bad("chunk_of_another_place", "chunk 0 CRC-32", number=lambda k: k + 1)
        seconds_bad("bad_crc_of_all", "CRC-32 of all chunks", crc_of_all=lambda crc: crc ^ 1)
        seconds_bad("behind_the_last_point", "behind the last point's", change=set_bit(6 * 10))
        seconds_bad("behind_the_numbers", "behind its last number", data=by_five, times=bt_times, step=300, bits=1, change=set_bit(9 * 3637))
        middle = wm_buckets.index(4)
        seconds_bad("as_large_as_a_step", "as large as the time step", change=set_bits_of(wm_buckets, middle, 60))
        seconds_bad("not_at_the_first", "first or last time", times=[t + (t == 1700000000) for t in few_times])
        seconds_bad("not_at_the_last", "first or last time", times=[t + (t == 1700000480) for t in few_times])
        slot_few, slot_times = ten("--grid", "1699940000:60")
        b = bytearray(slot_few); struct.pack_into("<q", b, 396, 1700000001); repair_gpt2_hdr_crc(b)
        seconds_bad("not_at_the_first_of_a_slot", "first or last time", data=bytes(b), times=slot_times, bits=struct.unpack_from("<I", slot_few, 376)[0], epoch=struct.unpack_from("<q", slot_few, 360)[0])
        same, _ = ten("--time-step", "60", points=[(-74.0, 40.7, 1700000000 + s) for s in (0, 30, 59)])
        seconds_bad("out_of_order", "out of time order", data=same, times=[1700000000, 1700000059, 1700000030], bits=1)

        # ---- 6e. The points' values (Step 50) ----
        rng, epoch = random.Random("gpstiles step 50"), 1700000000
        kinds = ["Tanker", "Cargo", "Pilot boat", "Fähre", 'Tug, or "push boat"', "Cargo 2"]

        def rows_with_values(n, places, seconds):
            """n rows: lon, lat, time, speed, kind and delta, the last three as text."""
            return [(-74.0 + 0.01 * rng.randrange(places), 40.7, epoch + seconds * i // (n - 1), rng.choice(("", "0", str(rng.randrange(1500) / 10))),
                     rng.choice(("", *kinds)), str(rng.randrange(-120, 121) / 100)) for i in range(n)]

        def rows_pts(name, rows, *options):
            table, out = tmp / f"{name}.csv", tmp / f"{name}.pts"
            lines = (",".join('"' + str(f).replace('"', '""') + '"' if "," in str(f) else str(f) for f in row) + "\n" for row in rows)
            table.write_text("lon,lat,time,speed,kind,delta\n" + "".join(lines), encoding="utf-8")
            subprocess.run([str(BIN), "import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *options, "-o", str(out), str(table)], check=True, stdout=subprocess.DEVNULL)
            return out

        def rows_gpt2(name, rows, options, *build):
            out = tmp / f"{name}.gpt2"
            subprocess.run([str(BIN), "build", "--time-step", "60", *build, "-o", str(out), str(rows_pts(name, rows, *options))], check=True, stdout=subprocess.DEVNULL)
            return out.read_bytes()

        def numbers_of(row, columns):
            """FORMAT.md 4.10: what stands for a row's texts. A column is (name, kind, lowest, most, decimals, names) and which text it takes. A number
            outside a column's range is none, like an empty field."""
            out = []
            for (_, kind, lowest, most, decimals, names), text in ((c, row[i]) for c, i in columns):
                if kind == 2:
                    out.append(names.index(text) + 1 if text else 0)
                else:
                    x = int(decimal.Decimal(text).scaleb(decimals)) - lowest + 1 if text else 0
                    out.append(x if 1 <= x <= most else 0)
            return tuple(out)

        def points_of(rows, columns, seconds=False):
            """The points in their order by place: code, time step, second in it (0 if the file doesn't know it) and numbers."""
            codes = format_ref.decode_pts(rows_pts("codes", rows).read_bytes())["codes"]
            return sorted((code, (row[2] - epoch) // 60, (row[2] - epoch) % 60 if seconds else 0, numbers_of(row, columns)) for code, row in zip(codes, rows))

        def values_of(columns, points, by_time=None, **wrong):
            """The section for up to 4,096 points. by_time: the points once more, for a file that has them by time, too."""
            orders = [[[p[3] for p in points]], [[p[3] for p in by_time if p[1] == b] for b in sorted({p[1] for p in by_time or ()})]]
            return b"VALS", lambda start: points_values([c for c, _ in columns], orders, start, **wrong)

        def values_ok(name, data, want, columns, points, **more):
            if data is not None and data != want:
                raise SystemExit(f"{name}: gpstiles build and FORMAT.md 4.10 disagree")
            data = want
            all_numbers = [x for p in points for x in p[3]]
            add(f"gpt2_values_{name}", f"gpt2_values_{name}.gpt2", "gpt2", "ok", data, format="gpt2", count=len(points),
                columns=[{"name": n, "kind": "names" if k == 2 else "numbers", "lowest": low, "most": most, "decimals": d, "names": texts} for (n, k, low, most, d, texts), _ in columns],
                values_crc32=crc32(struct.pack(f"<{len(all_numbers)}I", *all_numbers)),
                times_crc32=crc32(struct.pack(f"<{len(points)}q", *(epoch + 60 * p[1] + p[2] for p in points))), **more)

        sorted_kinds = sorted(kinds, key=str.encode)
        speed, kind, delta = (("speed", 1, 0, 1023, 1, []), 3), (("kind", 2, 1, 9, 0, sorted_kinds), 4), (("delta", 1, -100, 201, 2, []), 5)
        three = ["--value", "speed=speed:1:0..102.2", "--category", "kind=kind:9", "--value", "delta=delta:2:-1..1"]
        rows = rows_with_values(300, 24, 5 * 3600)
        points = points_of(rows, [speed, kind, delta])
        values_ok("ok", rows_gpt2("values_ok", rows, three), with_sections(rows_gpt2("values_no", rows, []), values_of([speed, kind, delta], points)), [speed, kind, delta], points,
                  sections=["VALS"])
        good_pts = (tmp / "values_ok.pts").read_bytes()
        add("pts_values_ok", "pts_values_ok.pts", "pts", "ok", good_pts, format="pts_values", count=300)

        # More than 170 time steps with points: two pages for each column by time. And the points' seconds.
        rows = rows_with_values(300, 9, 4 * 3600 - 1)
        points = points_of(rows, [speed, kind, delta], seconds=True)
        steps, last = [p[1] for p in points], 239
        assert len(set(steps)) > 170
        by_step = [[p[0] for p in points if p[1] == b] for b in range(last + 1)]
        want = with_sections(rows_gpt2("values_no", rows, []), tord(points=by_step), (b"SECS", lambda start: points_seconds(steps, [p[2] for p in points], 60, last.bit_length())),
                             values_of([speed, kind, delta], points, by_time=points))
        values_ok("both_ok", rows_gpt2("both", rows, three, "--by-time", "--seconds"), with_flag(want, 16), [speed, kind, delta], points, sections=["SECS", "TORD", "VALS"], without_times=True)

        # Eight columns that fill all 64 bits, several of them from one column of the table
        eight = [(("a", 1, 0, 255, 1, []), 3), (("b", 1, 200, 255, 1, []), 3), (("c", 1, 400, 255, 1, []), 3), (("d", 1, -100, 255, 2, []), 5), (("e", 1, -120, 255, 2, []), 5),
                 (("f_1", 1, 0, 1023, 1, []), 3), (("kind", 2, 1, 15, 0, sorted_kinds), 4), (("z" * 32, 1, 5, 1023, 1, []), 3)]
        assert sum(c[3].bit_length() for c, _ in eight) == 64
        given = ["--value", "a=speed:1:0..25.4", "--value", "b=speed:1:20..45.4", "--value", "c=speed:1:40..65.4", "--value", "d=delta:2:-1..1.54", "--value", "e=delta:2:-1.2..1.34",
                 "--value", "f_1=speed:1:0..102.2", "--category", "kind=kind:15", "--value", "z" * 32 + "=speed:1:0.5..102.7"]
        rows = rows_with_values(70, 5, 3600)
        points = points_of(rows, eight)
        few_bytes = rows_gpt2("values_no", rows, [])
        values_ok("eight_ok", rows_gpt2("eight", rows, given), with_sections(few_bytes, values_of(eight, points)), eight, points, sections=["VALS"])

        # As large as 70 points' values may be, so that their sum has room in 64 bits: up to `large`
        large = ((1 << 63) - 1) // 70
        far, low = (("speed", 1, large - 1022, 1023, 0, []), 3), large - 1022
        far_rows = [(*row[:3], str(rng.choice((low, large, low + rng.randrange(1023)))), "", "") for row in rows]
        far_points = points_of(far_rows, [far])
        values_ok("large_ok", rows_gpt2("large", far_rows, ["--value", f"speed=speed:0:{low}..{large}"]), with_sections(few_bytes, values_of([far], far_points)), [far], far_points, sections=["VALS"])

        # Blocks without bytes: no point has a speed or a kind, and all have the same delta.
        no_kind = ("kind", 2, 1, 9, 0, []), 4
        same_rows = [(*row[:3], "", "", "0.5") for row in rows]
        same_points = points_of(same_rows, [speed, no_kind, delta])
        values_ok("same_ok", rows_gpt2("same", same_rows, three), with_sections(few_bytes, values_of([speed, no_kind, delta], same_points)), [speed, no_kind, delta], same_points, sections=["VALS"])

        # One point whose numbers begin as far from 0 as they may, on both sides (`gpstiles import` itself takes only smaller ones).
        edges = [(("high", 1, 1 << 62, 2, 0, []), 3), (("low", 1, -(1 << 62), 2, 9, []), 4)]
        edge_rows = [(-74.0, 40.7, epoch, str((1 << 62) + 1), "-4611686018.427387904", "")]
        edge_points = points_of(edge_rows, edges)
        values_ok("edges_ok", None, with_sections(rows_gpt2("values_no", edge_rows, []), values_of(edges, edge_points)), edges, edge_points, sections=["VALS"])

        # 70 names: the set of those in a block has 64 bits, so the 65th name shares one with the first. The points have only some of them, the last one, too.
        ship_types = [str(code) for code in range(100, 170)]
        many = ("type", 2, 1, 70, 0, ship_types), 4
        many_rows = [(*row[:3], "", rng.choice(("", "102", "165", "169")), "") for row in rows]
        many_points = points_of(many_rows, [many])
        assert {p[3][0] for p in many_points} == {0, 3, 66, 70}
        values_ok("many_names_ok", None, with_sections(few_bytes, values_of([many], many_points)), [many], many_points, sections=["VALS"])

        # ---- Wrong ones: these 70 points, in two frames, with a speed, a kind and a delta ----
        few = points_of(rows, [speed, kind, delta])

        def values_bad(name, match, section):
            add(f"gpt2_values_{name}", f"gpt2_values_{name}.gpt2", "gpt2", "err", with_sections(few_bytes, section), error_match=match)

        def put(at, form, *new):
            return lambda raw: struct.pack_into(form, raw, at, *new)

        # The list of columns. The three records begin at 16, 80 and 144.
        kind_names = struct.unpack_from("<I", columns_list([kind[0]]), 16 + 48)[0]
        for name, match, spoil in (
            ("no_columns", "head of the list", put(4, "<I", 0)),
            ("list_reserved", "head of the list", put(12, "<I", 1)),
            ("list_too_long", "head of the list", put(8, "<I", 1 << 20)),
            ("list_of_more_than_16_mib", "head of the list", put(8, "<I", (1 << 24) + 8)),
            ("list_not_of_8_bytes", "head of the list", lambda raw: (raw.extend(bytes(4)), put(8, "<I", len(raw))(raw))),
            ("name_with_a_capital", "wrong name", put(16, "<5s", b"Speed")),
            ("name_begins_with_a_digit", "wrong name", put(16, "<5s", b"5peed")),
            ("name_goes_on_after_its_end", "wrong name", put(16 + 6, "<1s", b"d")),
            ("name_twice", "wrong name", put(144, "<5s", b"speed")),
            ("name_that_all_points_have", "wrong name", put(16, "<5s", b"time\0")),
            ("kind_3", "can't be what", put(16 + 52, "<B", 3)),
            ("numbers_with_names", "can't be what", put(16 + 44, "<I", 1)),
            ("numbers_with_10_decimals", "can't be what", put(16 + 53, "<B", 10)),
            ("numbers_that_begin_too_low", "can't be what", put(16 + 32, "<q", -(1 << 62) - 1)),
            ("numbers_that_begin_too_high", "can't be what", put(16 + 32, "<q", (1 << 62) + 1)),
            ("numbers_without_any", "can't be what", put(16 + 40, "<I", 0)),
            ("sums_too_large", "sum of all points", put(16 + 32, "<q", large - 1022 + 1)),
            ("sums_too_low", "sum of all points", put(16 + 32, "<q", -large - 1)),
            ("category_that_begins_with_2", "can't be what", put(80 + 32, "<q", 2)),
            ("category_with_decimals", "can't be what", put(80 + 53, "<B", 1)),
            ("category_of_1048576", "can't be what", put(80 + 40, "<I", 1048576)),
            ("more_names_than_room", "can't be what", put(80 + 40, "<I", 5)),
            ("record_reserved", "can't be what", put(80 - 1, "<B", 1)),
            ("names_longer_than_their_room", "too long, or empty", put(80 + 48, "<I", kind_names - 1)),
            ("names_shorter_than_their_room", "don't fill their room", put(80 + 48, "<I", kind_names + 1)),
            ("list_padding", "behind the last name", lambda raw: put(len(raw) - 1, "<B", 1)(raw)),
            ("list_with_8_bytes_more", "behind the last name", lambda raw: (raw.extend(bytes(8)), put(8, "<I", len(raw))(raw))),
        ):
            values_bad(name, match, values_of([speed, kind, delta], few, head=spoil))
        for name, match, names in (
            ("names_out_of_order", "out of order", [*sorted_kinds[1::-1], *sorted_kinds[2:]]),
            ("a_name_twice", "out of order", [*sorted_kinds[:5], sorted_kinds[4]]),
            ("name_empty", "too long, or empty", ["", *sorted_kinds[1:]]),
            ("name_of_201_bytes", "too long, or empty", [*sorted_kinds[:5], "z" * 201]),
            ("name_not_utf_8", "isn't UTF-8", [*sorted_kinds[:5], b"\xff"]),
            ("name_with_a_line_break", "control character", [*sorted_kinds[:5], "a\nb"]),
        ):
            values_bad(name, match, values_of([speed, ((*kind[0][:5], names), 4), delta], few))
        nine = [((f"c{i}", 1, 0, 1, 0, []), 0) for i in range(9)]
        values_bad("nine_columns", "head of the list", values_of(nine, [(*p[:3], (0,) * 9) for p in few]))
        wide = [((name, 1, 0, most, 0, []), 0) for name, most in (("a", 2**32 - 1), ("b", 2**32 - 1), ("c", 1))]
        values_bad("more_than_64_bits", "more than 64 bits", values_of(wide, few))

        # Checksums, and what the pages say. Page 0 is about the speeds, page 1 about the kinds, page 2 about the deltas.
        all_three = [speed, kind, delta]
        values_bad("list_crc", "chunk 0 CRC-32", values_of(all_three, few, number=lambda k: k + 1))
        values_bad("page_of_another_place", "chunk 2 CRC-32", values_of(all_three, few, number=lambda k: k + (k == 2)))
        values_bad("crc_of_all", "CRC-32 of all chunks", values_of(all_three, few, crc_of_all=lambda crc: crc ^ 1))
        name, make = values_of(all_three, few)
        values_bad("no_room_for_the_pages", "no room for the pages", (name, lambda start: (make(start)[0][: len(columns_list([c for c, _ in all_three])) + 3 * 4096 - 1], make(start)[1])))

        def on_page(k, at, form, *new):
            return lambda payloads: struct.pack_into(form, payloads[k], at, *new)

        def in_entry(k, at, form, *new):
            return on_page(k, 8 + at, form, *new)

        right = [format_ref.pack_values([p[3][i] for p in few], i == 1) for i in range(3)]
        entries = [struct.unpack("<HHIIIQ", entry) for entry, _ in right]
        assert all(e[0] for e in entries) and entries[0][1] and entries[1][1]
        for name, match, spoil in (
            ("page_for_blocks_elsewhere", "don't begin where", lambda payloads: put(0, "<Q", struct.unpack_from("<Q", payloads[1])[0] + 1)(payloads[1])),
            ("page_with_a_block_more", "more behind its last block", on_page(0, 8 + 24 + 16, "<Q", 1)),
            ("page_reserved", "more behind its last block", on_page(0, 4088, "<I", 1)),
            ("more_without_a_value_than_points", "a block that can't be", in_entry(0, 2, "<H", 71)),
            ("least_above_most", "a block that can't be", in_entry(0, 8, "<I", entries[0][3] + 1024)),
            ("a_number_above_the_columns", "a block that can't be", in_entry(2, 12, "<I", 202)),
            ("a_number_without_a_name", "a block that can't be", in_entry(1, 12, "<I", 7)),
            ("another_none", "isn't what its numbers make", in_entry(0, 2, "<H", entries[0][1] + 1)),
            ("another_sum", "isn't what its numbers make", in_entry(0, 16, "<Q", entries[0][5] + 1)),
            ("another_set", "isn't what its numbers make", in_entry(1, 16, "<Q", entries[1][5] ^ 1)),
            ("another_most", "isn't what its numbers make", in_entry(2, 12, "<I", entries[2][4] - 1)),
            ("block_crc", "CRC-32 mismatch, or is outside", in_entry(0, 4, "<I", entries[0][2] ^ 1)),
        ):
            values_bad(name, match, values_of(all_three, few, pages=spoil))
        values_bad("gap_before_the_blocks", "don't begin where", values_of(all_three, few, gap=b"\0"))
        # Numbers up to 2^32 - 1, and among them, with everything else as it should be, one that is five larger: in 32 bits it would be 4.
        widest = [("wide", 1, -2147483647, 2**32 - 1, 0, []), 32],
        largest = [(*p[:3], (2**32 - 1 if i < 64 else 1,)) for i, p in enumerate(few)]
        beyond = bytes([3]) + bytes(-(-len(few) // 64) - 1) + (2**32 - 2).to_bytes(4 * -(-len(few) // 64), "little") + b"".join((bit << 40).to_bytes(8, "little") for bit in (1, 0, 1))
        sum_of_all = sum(p[3][0] for p in largest) + 5
        values_bad("a_number_beyond_32_bits", "more than 32 bits", values_of(widest, largest, blocks=lambda page, made: made.__setitem__(
            0, (struct.pack("<HHIIIQ", len(beyond), 0, crc32(beyond), 1, 2**32 - 1, sum_of_all), beyond))))
        values_bad("a_page_too_many", "don't begin where", values_of(all_three, few, gap=bytes(4096)))
        values_bad("a_byte_behind_the_blocks", "goes on behind the last block", values_of(all_three, few, behind=b"\0"))

        def other_block(page, change, points=few, columns=all_three):
            """One block with other bytes, and the entry that belongs to them."""
            def blocks(k, made):
                if k == page:
                    entry, block = made[0]
                    block = change(bytearray(block))
                    made[0] = struct.pack("<HHIIIQ", len(block), *struct.unpack_from("<H", entry, 2), crc32(block), *struct.unpack_from("<IIQ", entry, 8)), block
            return values_of(columns, points, blocks=blocks)

        def flip(at, bit):
            return lambda block: (block.__setitem__(at, block[at] ^ 1 << bit), bytes(block))[1]

        # The speeds' block: two bytes for the widths, then 2 * 10 bits for the bases in 3 bytes, then the words: 8 bytes each for the first 64 points, 1 for the other 6
        assert (entries[0][4] - entries[0][3]).bit_length() == 10
        width = right[0][1][1] & 127
        for name, match, change in (
            ("width_of_33_bits", "shorter than its frames", lambda block: (block.__setitem__(1, block[1] & 128 | 33), bytes(block) + bytes(33 - width))[1]),
            ("width_with_bit_6", "shorter than its frames", flip(1, 6)),
            ("width_a_bit_more_than_needed", "isn't what its numbers make", lambda block: (block.__setitem__(1, block[1] + 1), bytes(block) + b"\0")[1]),
            ("bases_padding", "isn't what its numbers make", flip(4, 7)),
            ("bits_behind_the_last_point", "isn't what its numbers make", flip(-1, 6)),
            ("block_with_a_byte_more", "longer than its frames", lambda block: bytes(block) + b"\0"),
            ("block_with_a_byte_less", "shorter than its frames", lambda block: bytes(block[:-1])),
        ):
            values_bad(name, match, other_block(0, change))
        # A frame that is marked as one with points without a value, and has none: as if there were a 71st point.
        full = sorted((*p[:3], (p[3][0], p[3][1], p[3][2] or 1)) for p in few)
        values_bad("mixed_without_one", "isn't what its numbers make", other_block(2, lambda block: format_ref.pack_values([p[3][2] for p in full] + [0], False)[1], points=full))
        values_bad("the_same_and_stored", "isn't what its numbers make", other_block(2, lambda block: bytes(2), points=same_points, columns=[speed, no_kind, delta]))
        values_bad("different_and_not_stored", "isn't what its numbers make", other_block(0, lambda block: b""))

        # Points in a wrong order, and other values by time
        twins = [(-74.0, 40.7, epoch, "1", "Cargo", "0"), (-74.0, 40.7, epoch, "1", "Tanker", "0"), (-74.0, 40.7, epoch + 60, "1", "Cargo", "0")]
        twin_points, twin_bytes = points_of(twins, all_three), rows_gpt2("values_no", twins, [])
        add("gpt2_values_out_of_order", "gpt2_values_out_of_order.gpt2", "gpt2", "err", with_sections(twin_bytes, values_of(all_three, [twin_points[i] for i in (1, 0, 2)])), error_match="points 0 and 1 are out of order")
        by_minute = tord(points=[[p[0] for p in twin_points if p[1] == b] for b in (0, 1)])
        swapped = [(*p[:3], q[3]) for p, q in zip(twin_points, (twin_points[i] for i in (0, 2, 1)))]
        add("gpt2_values_others_by_time", "gpt2_values_others_by_time.gpt2", "gpt2", "err", with_sections(twin_bytes, by_minute, values_of(all_three, twin_points, by_time=swapped)),
            error_match="have others than by place")

        def begins_outside(payloads):  # the kinds by time: their second block is where it was, but the first one would lie before the file
            place, size = struct.unpack_from("<QH", payloads[4])
            struct.pack_into("<QH", payloads[4], 0, (place + size - 65535) % 2 ** 64, 65535)

        add("gpt2_values_page_begins_outside", "gpt2_values_page_begins_outside.gpt2", "gpt2", "err",
            with_sections(twin_bytes, by_minute, values_of(all_three, twin_points, by_time=twin_points, pages=begins_outside)), error_match="don't begin where")
        add("gpt2_values_without_times", "gpt2_values_without_times.gpt2", "gpt2", "err", with_sections(g2_65_bytes, values_of(all_three, few[:65])), error_match="without times")

        # ---- 6f. The points name by name (Step 51) ----
        def since_first(points):
            """The points as points_tracks() takes them, from (code, step of 60 s, second in it, numbers)."""
            return [(code, 60 * step + second, numbers) for code, step, second, numbers in points]

        def tracks_of(columns, who, points, **wrong):
            return b"TRAK", lambda start: points_tracks([c for c, _ in columns], who, since_first(points), start, **wrong)

        def seconds_of(points):
            return b"SECS", lambda start: points_seconds([p[1] for p in points], [p[2] for p in points], 60, max(1, max(p[1] for p in points).bit_length()))

        def tracks_ok(name, data, want, columns, who, points, **more):
            if data is not None and data != want:
                raise SystemExit(f"{name}: gpstiles build --tracks and FORMAT.md 4.11 disagree")
            numbers = sorted(p[3][who] for p in points)
            add(f"gpt2_tracks_{name}", f"gpt2_tracks_{name}.gpt2", "gpt2", "ok", want, format="gpt2", count=len(points), tracks=columns[who][0][0],
                begins_crc32=crc32(struct.pack(f"<{len(columns[who][0][5]) + 2}Q", *(sum(x < n for x in numbers) for n in range(len(columns[who][0][5]) + 2)))), **more)

        # Some points have the same name and second, some of those the same place, too, and one pair everything but the speed.
        rows = rows_with_values(300, 24, 5 * 3600)
        rows += [(-74.0 + 0.01 * i, 40.7, epoch + 7201, speed_of, "Tanker", delta_of) for i, speed_of, delta_of in ((3, "1", "0"), (1, "9", "0"), (1, "2", "0"), (1, "2", "0.5"), (2, "", "0"))]
        points = points_of(rows, all_three, seconds=True)
        plain = rows_gpt2("values_no", rows, [])
        want = with_flag(with_sections(plain, seconds_of(points), values_of(all_three, points), tracks_of(all_three, 1, points)), 16)
        tracks_ok("ok", rows_gpt2("tracks", rows, three, "--tracks", "kind"), want, all_three, 1, points, sections=["SECS", "TRAK", "VALS"])
        by_step = [[p[0] for p in points if p[1] == b] for b in range(max(p[1] for p in points) + 1)]
        want = with_flag(with_sections(plain, tord(points=by_step), seconds_of(points), values_of(all_three, points, by_time=points), tracks_of(all_three, 1, points)), 16)
        tracks_ok("and_by_time_ok", rows_gpt2("tracks", rows, three, "--tracks", "kind", "--by-time"), want, all_three, 1, points, sections=["SECS", "TORD", "TRAK", "VALS"], without_times=True)

        # A first page that the names just fill, and one name more. Only a few of them have points, not the first and not the last.
        for names in 509, 510:
            texts = [f"{n:03}" for n in range(names)]
            several = [(("name", 2, 1, 1023, 0, texts), 4)]
            name_rows = [(*row[:3], "", rng.choice(("", "004", "300", "507")), "") for row in rows[:70]]
            name_points = points_of(name_rows, several, seconds=True)
            want = with_flag(with_sections(rows_gpt2("values_no", name_rows, []), seconds_of(name_points), values_of(several, name_points), tracks_of(several, 0, name_points)), 16)
            tracks_ok(f"{names}_names_ok", None, want, several, 0, name_points, sections=["SECS", "TRAK", "VALS"])
        two_pages, two_pages_bytes = (several, name_points), rows_gpt2("values_no", name_rows, [])

        # A category without a name, and the longest time that tracks can have: in steps of 65,536 s
        no_names = points_of([(*row[:4], "", row[5]) for row in rows[:70]], [no_kind, delta], seconds=True)
        few_bytes = rows_gpt2("values_no", rows[:70], [])
        tracks_ok("without_a_name_ok", None, with_flag(with_sections(few_bytes, seconds_of(no_names), values_of([no_kind, delta], no_names), tracks_of([no_kind, delta], 0, no_names)), 16),
                  [no_kind, delta], 0, no_names, sections=["SECS", "TRAK", "VALS"])
        for name, span in ("longest_ok", 2**32 - 2), ("too_long", 2**32 - 1):
            ends = [(-74.0, 40.7, 0, "", "Cargo", ""), (-73.5, 40.7, span, "", "Tanker", "")]
            only_kind = [(("kind", 2, 1, 255, 0, ["Cargo", "Tanker"]), 4)]
            pts, out = rows_pts("tracks_ends", ends, "--category", "kind=kind"), tmp / "tracks_ends.gpt2"
            subprocess.run([str(BIN), "build", "--time-step", "65536", "-o", str(out), str(rows_pts("tracks_no", ends))], check=True, stdout=subprocess.DEVNULL)
            codes = format_ref.decode_pts(pts.read_bytes())["codes"]
            both = [(codes[0], 0, 0, (1,)), (codes[1], 65535, span - 65535 * 65536, (2,))]
            want = with_flag(with_sections(out.read_bytes(), (b"SECS", lambda start: points_seconds([0, 65535], [0, both[1][2]], 65536, 16)), values_of(only_kind, both),
                                           (b"TRAK", lambda start: points_tracks([only_kind[0][0]], 0, [(codes[0], 0, (1,)), (codes[1], min(span, 2**32 - 2), (2,))], start))), 16)
            made = subprocess.run([str(BIN), "build", "--time-step", "65536", "--tracks", "kind", "-o", str(out), str(pts)], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            if name == "too_long":
                assert made.returncode == 2 and "more than 4294967294 seconds" in made.stderr, made
                add("gpt2_tracks_too_long", "gpt2_tracks_too_long.gpt2", "gpt2", "err", want, error_match="more than 2^32 - 2 seconds")
            elif made.returncode != 0 or out.read_bytes() != want:
                raise SystemExit("gpstiles build --tracks and FORMAT.md 4.11 disagree about the longest time")
            else:
                add("gpt2_tracks_longest_ok", "gpt2_tracks_longest_ok.gpt2", "gpt2", "ok", want, format="gpt2", count=2, tracks="kind", begins_crc32=crc32(struct.pack("<4Q", 0, 0, 1, 2)))

        # ---- Wrong ones: 70 points and the five alike ----
        rows = [*rows[:70], *rows[-5:], (-74.0, 40.7, epoch + 5 * 3600, "1", sorted_kinds[-1], "0")]
        few, few_bytes = points_of(rows, all_three, seconds=True), rows_gpt2("values_no", rows, [])
        in_order = sorted(since_first(few), key=lambda p: (p[2][1], p[1], p[0], p[2]))
        begin = [sum(p[2][1] < n for p in in_order) for n in range(8)]
        alike = next(i for i, p in enumerate(in_order) if p[1] == 7201)  # the five begin here, in the order of their places and values
        assert [p[1] for p in in_order[alike : alike + 5]] == [7201] * 5 and in_order[alike][0] == in_order[alike + 1][0] == in_order[alike + 2][0] < in_order[alike + 3][0]

        def tracks_bad(name, match, sections=None, flag=16, **wrong):
            sections = sections or (seconds_of(few), values_of(all_three, few), tracks_of(all_three, 1, few, **wrong))
            add(f"gpt2_tracks_{name}", f"gpt2_tracks_{name}.gpt2", "gpt2", "err", with_flag(with_sections(few_bytes, *sections), flag), error_match=match)

        tracks_bad("without_values", "without the points' seconds or values", (seconds_of(few), tracks_of(all_three, 1, few)))
        tracks_bad("without_seconds", "without the points' seconds or values", (values_of(all_three, few), tracks_of(all_three, 1, few)), flag=0)
        tracks_bad("by_no_column", "names no category", head=put(4, "<I", 3))
        tracks_bad("by_numbers", "names no category", head=put(4, "<I", 2))
        tracks_bad("head_reserved", "names no category", head=put(15, "<B", 1))
        tracks_bad("head_crc", "chunk 0 CRC-32", number=lambda k: k + (k == 0))
        tracks_bad("begins_crc", "chunk 1 CRC-32", number=lambda k: k + (k == 1))
        tracks_bad("page_crc", "chunk 4 CRC-32", number=lambda k: k + (k == 4))
        tracks_bad("crc_of_all", "CRC-32 of all chunks", crc_of_all=lambda crc: crc ^ 1)
        name, make = tracks_of(all_three, 1, few)
        tracks_bad("no_room_for_the_pages", "no room for the pages", (seconds_of(few), values_of(all_three, few), (name, lambda start: (make(start)[0][: 16 + 6 * 4096 - 1], make(start)[1]))))
        tracks_bad("only_a_head", "no room for the pages", (seconds_of(few), values_of(all_three, few), (name, lambda start: (make(start)[0][:16], make(start)[1]))))
        tracks_bad("first_name_begins_late", "don't begin behind each other", begins=lambda begin: begin.__setitem__(0, 1))
        tracks_bad("a_name_begins_too_early", "don't begin behind each other", begins=lambda begin: begin.__setitem__(3, begin[2] - 1))
        tracks_bad("page_reserved", "don't begin behind each other", own=lambda payloads: put(4088, "<I", 1)(payloads[0]))
        tracks_bad("last_name_ends_early", "doesn't end behind the last point", begins=lambda begin: [begin.__setitem__(n, len(few) - 1) for n in range(7, 511)])
        tracks_bad("last_name_ends_late", "doesn't end behind the last point", begins=lambda begin: [begin.__setitem__(n, len(few) + 1) for n in range(7, 511)])
        tracks_bad("behind_the_last_point", "doesn't end behind the last point", begins=lambda begin: [begin.__setitem__(n, len(few) + 1) for n in range(9, 511)])
        tracks_bad("behind_the_last_name", "doesn't end behind the last point", begins=lambda begin: begin.__setitem__(slice(7, 9), [len(few) - 1] * 2))
        # The last point as one of the 22nd name, of six: only that has a bit more, which belongs to the speed, and the speed has it already.
        assert in_order[-1][2][:2] == (11, 6)
        tracks_bad("last_name_goes_on_unseen", "doesn't end behind the last point", begins=lambda begin: begin.__setitem__(slice(7, 23), [len(few) - 1] * 16))
        columns, named = two_pages
        for name, match, spoil in (("second_page_begins_early", "don't begin behind each other", lambda payloads: put(0, "<Q", 69)(payloads[1])),
                                   ("second_page_is_missing", "no room for the pages", lambda payloads: payloads.pop())):
            add(f"gpt2_tracks_{name}", f"gpt2_tracks_{name}.gpt2", "gpt2", "err",
                with_flag(with_sections(two_pages_bytes, seconds_of(named), values_of(columns, named), tracks_of(columns, 0, named, own=spoil)), 16), error_match=match)

        def swap_points(i, k):
            return lambda its: its.__setitem__(slice(None), [its[k if j == i else i if j == k else j] for j in range(len(its))])

        def set_number(i, column, by):
            return lambda its: its[i].__setitem__(column, its[i][column] + by)

        assert in_order[begin[2]][1] < in_order[begin[2] + 1][1]  # two seconds of one name
        tracks_bad("a_point_of_another_name", "out of order", begins=lambda begin: begin.__setitem__(3, begin[3] + 1))
        tracks_bad("seconds_out_of_order", "out of order", rows=swap_points(begin[2], begin[2] + 1))
        tracks_bad("places_out_of_order", "out of order", rows=swap_points(alike + 2, alike + 3))
        tracks_bad("values_out_of_order", "out of order", rows=swap_points(alike, alike + 1))
        tracks_bad("a_point_without_a_second", "has no second", rows=lambda its: its[begin[1]].__setitem__(0, 0))
        # The page says that each point of the block has a second, but one has none.
        tracks_bad("a_second_that_is_missing", "isn't what its numbers make", rows=lambda its: its[begin[1]].__setitem__(0, 0),
                   blocks=lambda page, made: page == 0 and made.__setitem__(0, (made[0][0][:2] + bytes(2) + made[0][0][4:], made[0][1])))
        tracks_bad("another_second", "these are other points", rows=set_number(begin[2] - 1, 0, 1) if in_order[begin[2] - 1][1] < 60 * 299 else set_number(begin[1], 0, 1))
        tracks_bad("another_place", "these are other points", rows=set_number(begin[3], 1, 1))
        tracks_bad("another_value", "these are other points", rows=set_number(begin[3], 4, 1))
        tracks_bad("a_second_after_the_last_one", "a block that can't be", rows=lambda its: its[-1].__setitem__(0, 2 + max(p[1] for p in in_order)))
        tracks_bad("gap_before_the_blocks", "don't begin where", gap=b"\0")
        tracks_bad("a_byte_behind_the_blocks", "goes on behind the last block", behind=b"\0")
        tracks_bad("another_none", "isn't what its numbers make", pages=lambda payloads: put(8 + 2, "<H", 1)(payloads[0]))

        # ---- .pts with values: a right one with other bytes, and the header's and the list's checksums made anew ----
        head_size, record, list_at = 60, 24, 60 + 24 * 300
        empty_pts = rows_pts("values_empty", [], *three).read_bytes()
        add("pts_values_empty", "pts_values_empty.pts", "pts", "ok", empty_pts, format="pts_values", count=0, codes=[])
        first, last_time = struct.unpack_from("<qq", good_pts, 24)
        for name, match, spoil in (
            ("version_3", "version 3", put(8, "<I", 3)),
            ("records_of_16_bytes", "with records of 16", put(12, "<I", 16)),
            ("a_point_more", "don't match the file's size", put(16, "<Q", 301)),
            ("reserved", "reserved bytes", put(48, "<Q", 1)),
            ("first_time", "aren't those of the points", put(24, "<q", first - 1)),
            ("last_time", "aren't those of the points", put(32, "<q", last_time - 1)),
            ("a_wrong_list", "can't be what its record says", put(list_at + 16 + 52, "<B", 3)),
            ("a_number_without_a_name", "column kind doesn't have", put(head_size + 16, "<Q", 7 << 8)),
            ("a_number_above_the_columns", "column delta doesn't have", put(head_size + 16, "<Q", 202)),
            ("bits_above_the_columns", "bits above", put(head_size + 16, "<Q", 1 << 63)),
        ):
            b = bytearray(good_pts)
            spoil(b)
            struct.pack_into("<I", b, list_at, crc32(bytes(b[list_at + 4 :])))
            struct.pack_into("<I", b, 56, crc32(bytes(b[:56])))
            add(f"pts_values_{name}", f"pts_values_{name}.pts", "pts_timed", "err", bytes(b), error_match=match)
        for name, match, at in (("header_crc", "header CRC-32", 56), ("list_crc", "list of columns has a CRC-32", list_at)):
            add(f"pts_values_{name}", f"pts_values_{name}.pts", "pts_timed", "err", good_pts[:at] + bytes([good_pts[at] ^ 1]) + good_pts[at + 1 :], error_match=match)

        # ---- 7. Binary .gpsm manifests (steps 38 and 41) ----
        def repair_man_crcs(buf: bytearray, repair_entries: bool = True) -> bytes:
            entries_end = len(buf) - (format_ref.NOTES_SIZE if struct.unpack_from("<I", buf, 20)[0] & 2 else 0)
            if repair_entries and entries_end > 512:
                struct.pack_into("<I", buf, 40, crc32(bytes(buf[512:entries_end])))
            if entries_end < len(buf):
                struct.pack_into("<I", buf, 320, crc32(bytes(buf[entries_end:])))
            buf[16:20] = b"\x00\x00\x00\x00"
            struct.pack_into("<I", buf, 16, crc32(bytes(buf[:512])))
            return bytes(buf)

        # Build two disjoint epoch-slot segments in different slots on grid 1700000000:60 (slot 0 and slot 1)
        slot1_ep = 1700000000 + 65536 * 60
        es2_pts = [(2.3 + i * 0.02, 48.8 + (i % 3) * 0.02, slot1_ep + (5 + (i % 5)) * 60) for i in range(8)]
        r24_es2 = tmp / "r24_es2.bin"
        r24_es2.write_bytes(b"".join(struct.pack("<ddq", *p) for p in es2_pts))
        p_es2 = tmp / "es2.pts"
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_es2), str(r24_es2)], check=True, stdout=subprocess.DEVNULL)
        g2_es2 = tmp / "g2_es2.gpt2"
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "--slot", "1", "-o", str(g2_es2), str(p_es2)], check=True, stdout=subprocess.DEVNULL)
        g2_es2_local = tmp / "g2_es2_local.gpt2"  # buckets 5..9, counted from 4
        g2_es2_local.write_bytes(g2_es2.read_bytes())
        # The vectors below hold this segment as step 38 wrote it: counted from the slot's start.
        order = sorted(struct.unpack_from("<Qq", p_es2.read_bytes(), 36 + 16 * i) for i in range(8))
        g2_es2.write_bytes(with_time_index(g2_es2.read_bytes(), [(t - slot1_ep) // 60 for _, t in order], 60, max(t for _, t in order), bits=4, base=0, flags=3))

        def without_notes(man: pathlib.Path) -> bytes:
            """A manifest as step 38 wrote it. Most vectors are like that: they stay small, and it stays valid."""
            b = bytearray(man.read_bytes()[: -format_ref.NOTES_SIZE])
            struct.pack_into("<I", b, 20, struct.unpack_from("<I", b, 20)[0] & ~2)
            b[320:324] = bytes(4)
            return repair_man_crcs(b)

        def codes_of(*pts_files) -> list:
            return sorted(struct.unpack_from("<Q", f.read_bytes(), at)[0] for f in pts_files for at in range(36, f.stat().st_size, 16))

        man_dir = tmp / "man_gen"
        man_dir.mkdir()
        man_path = man_dir / "demo.gpsm"
        subprocess.run([str(BIN), "manifest", "add", str(man_path), str(g2_es)], check=True, stdout=subprocess.DEVNULL)
        man1_bytes, notes_bytes = without_notes(man_path), man_path.read_bytes()
        format_ref.check_notes(format_ref.decode_manifest(notes_bytes)["notes"], codes_of(p_es))
        add("manifest_1seg_notes", "manifest_1seg_notes.gpsm", "manifest", "ok", notes_bytes,
            format="manifest", count=10, generation=1, seg_count=1, grid_anchor=1700000000, grid_step=60, has_notes=1)
        add("manifest_1seg", "manifest_1seg.gpsm", "manifest", "ok", man1_bytes,
            format="manifest", count=10, generation=1, seg_count=1, grid_anchor=1700000000, grid_step=60)

        subprocess.run([str(BIN), "manifest", "add", str(man_path), str(g2_es2)], check=True, stdout=subprocess.DEVNULL)
        man2_bytes = without_notes(man_path)
        add("manifest_2seg_multislot", "manifest_2seg_multislot.gpsm", "manifest", "ok", man2_bytes,
            format="manifest", count=18, generation=2, seg_count=2, grid_anchor=1700000000, grid_step=60)

        man_local = man_dir / "local.gpsm"  # an entry holds the slot's start, whatever its segment counts from
        subprocess.run([str(BIN), "manifest", "add", str(man_local), str(g2_es), str(g2_es2_local)], check=True, stdout=subprocess.DEVNULL)
        add("manifest_2seg_local_base", "manifest_2seg_local_base.gpsm", "manifest", "ok", without_notes(man_local),
            format="manifest", count=18, generation=1, seg_count=2, grid_anchor=1700000000, grid_step=60)

        # A rollup over the first and last of three segments: the middle one was added after it.
        g2_es3 = tmp / "g2_es3.gpt2"
        p_es3 = tmp / "es3.pts"
        r24_es3 = tmp / "r24_es3.bin"
        r24_es3.write_bytes(b"".join(struct.pack("<ddq", lon, lat, ts + 65536 * 60) for lon, lat, ts in es2_pts[:5]))
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_es3), str(r24_es3)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "-o", str(g2_es3), str(p_es3)], check=True, stdout=subprocess.DEVNULL)
        man_roll = man_dir / "roll.gpsm"
        subprocess.run([str(BIN), "manifest", "add", str(man_roll), str(g2_es), str(g2_es3)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "merge", "--rollup", str(man_roll)], check=True, stdout=subprocess.DEVNULL)
        roll_bytes = without_notes(man_roll)
        add("manifest_2seg_rollup", "manifest_2seg_rollup.gpsm", "manifest", "ok", roll_bytes,
            format="manifest", count=15, generation=2, seg_count=2, rollup_covers=3)
        subprocess.run([str(BIN), "manifest", "add", str(man_roll), str(g2_es2_local)], check=True, stdout=subprocess.DEVNULL)
        add("manifest_3seg_rollup_of_two", "manifest_3seg_rollup_of_two.gpsm", "manifest", "ok", without_notes(man_roll),
            format="manifest", count=23, generation=3, seg_count=3, rollup_covers=5)
        format_ref.check_notes(format_ref.decode_manifest(man_roll.read_bytes())["notes"], codes_of(p_es, p_es2, p_es3))
        add("manifest_3seg_rollup_notes", "manifest_3seg_rollup_notes.gpsm", "manifest", "ok", man_roll.read_bytes(),
            format="manifest", count=23, generation=3, seg_count=3, rollup_covers=5, has_notes=1)

        # More places than the notes can list, some of them with several points.
        p_many, r24_many, g2_many = tmp / "many.pts", tmp / "many.bin", tmp / "many.gpt2"
        places = [(5.0 + (i * i % 131) * 0.01, 45.0 + (i * i % 131) * 0.003) for i in range(200)]
        r24_many.write_bytes(b"".join(struct.pack("<ddq", *at, 1700000000 + (1000 + i % 50) * 60) for i, at in enumerate(places)))
        subprocess.run([str(BIN), "import", "--raw", "24", "--strict", "-o", str(p_many), str(r24_many)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "-o", str(g2_many), str(p_many)], check=True, stdout=subprocess.DEVNULL)
        man_many = man_dir / "many.gpsm"
        subprocess.run([str(BIN), "manifest", "add", str(man_many), str(g2_es), str(g2_many)], check=True, stdout=subprocess.DEVNULL)
        notes = format_ref.decode_manifest(man_many.read_bytes())["notes"]
        format_ref.check_notes(notes, codes_of(p_es, p_many))
        assert len(notes["zooms"][24]["pixels"]) == format_ref.NOTES_PIXELS and notes["zooms"][24]["rest"] > 0
        add("manifest_2seg_notes_many_places", "manifest_2seg_notes_many_places.gpsm", "manifest", "ok", man_many.read_bytes(),
            format="manifest", count=210, generation=1, seg_count=2, grid_anchor=1700000000, grid_step=60, has_notes=1)

        # Single-defect negative manifest vectors (each targeting one exact validation rule!)
        add("manifest_n01_short", "manifest_n01_short.gpsm", "manifest", "err", man1_bytes[:511], error_match="shorter than 512")

        b = bytearray(man1_bytes); b[0] = ord("X")
        add("manifest_n02_bad_magic", "manifest_n02_bad_magic.gpsm", "manifest", "err", bytes(b), error_match="magic")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 8, 2)
        add("manifest_n03_bad_version", "manifest_n03_bad_version.gpsm", "manifest", "err", repair_man_crcs(b), error_match="version")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 12, 256)
        add("manifest_n04_bad_hdr_size", "manifest_n04_bad_hdr_size.gpsm", "manifest", "err", repair_man_crcs(b), error_match="header_size")

        b = bytearray(man1_bytes); b[16] ^= 0xFF
        add("manifest_n05_bad_hdr_crc", "manifest_n05_bad_hdr_crc.gpsm", "manifest", "err", bytes(b), error_match="header CRC-32")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 20, 4)
        add("manifest_n06_unknown_flags", "manifest_n06_unknown_flags.gpsm", "manifest", "err", repair_man_crcs(b), error_match="flags")

        b = bytearray(man1_bytes); b[511] = 1
        add("manifest_n07_bad_reserved", "manifest_n07_bad_reserved.gpsm", "manifest", "err", repair_man_crcs(b), error_match="reserved")

        b = bytearray(man1_bytes); struct.pack_into("<Q", b, 24, 0)
        add("manifest_n08_gen_zero", "manifest_n08_gen_zero.gpsm", "manifest", "err", repair_man_crcs(b), error_match="generation")

        b = bytearray(man1_bytes[:512]); struct.pack_into("<I", b, 32, 0)
        add("manifest_n09_seg_zero", "manifest_n09_seg_zero.gpsm", "manifest", "err", repair_man_crcs(b, False), error_match="seg_count")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 32, 65)
        add("manifest_n10_seg_65", "manifest_n10_seg_65.gpsm", "manifest", "err", repair_man_crcs(b), error_match="seg_count")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 36, 64)
        add("manifest_n11_bad_entry_size", "manifest_n11_bad_entry_size.gpsm", "manifest", "err", repair_man_crcs(b), error_match="entry_size")

        b = bytearray(man1_bytes) + b"\x00"
        add("manifest_n12_len_mismatch", "manifest_n12_len_mismatch.gpsm", "manifest", "err", bytes(b), error_match="length")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 40, struct.unpack_from("<I", b, 40)[0] ^ 1)
        add("manifest_n13_bad_entries_crc", "manifest_n13_bad_entries_crc.gpsm", "manifest", "err", repair_man_crcs(b, False), error_match="entries CRC-32")

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 44, 0)
        add("manifest_n14_grid_step_zero", "manifest_n14_grid_step_zero.gpsm", "manifest", "err", repair_man_crcs(b), error_match="grid")

        b = bytearray(man1_bytes); struct.pack_into("<Q", b, 56, 0)
        add("manifest_n15_total_pts_zero", "manifest_n15_total_pts_zero.gpsm", "manifest", "err", repair_man_crcs(b), error_match="total_points")

        b = bytearray(man1_bytes); struct.pack_into("<qq", b, 296, 1700001000, 1700000000)
        add("manifest_n16_bad_time_span", "manifest_n16_bad_time_span.gpsm", "manifest", "err", repair_man_crcs(b), error_match="time span")

        b = bytearray(man1_bytes); struct.pack_into("<Q", b, 96, 999999)
        add("manifest_n17_bad_stats", "manifest_n17_bad_stats.gpsm", "manifest", "err", repair_man_crcs(b), error_match="max_pixel_count")

        b = bytearray(man1_bytes); struct.pack_into("<q", b, 512 + 8, 1700000060)
        add("manifest_n18_bad_slot_epoch", "manifest_n18_bad_slot_epoch.gpsm", "manifest", "err", repair_man_crcs(b), error_match="t_epoch disagrees")

        b = bytearray(man1_bytes); struct.pack_into("<q", b, 512 + 16, 1700000121)
        add("manifest_n19_misaligned_q", "manifest_n19_misaligned_q.gpsm", "manifest", "err", repair_man_crcs(b), error_match="misaligned")

        # Overlap: make entry 1's slot_index=0 and t_data_min_q <= entry 0's t_data_max_q
        b = bytearray(man2_bytes)
        e0_max = struct.unpack_from("<q", b, 512 + 24)[0]
        struct.pack_into("<qqqq", b, 512 + 128, 0, 1700000000, e0_max, e0_max + 60)
        struct.pack_into("<q", b, 304, e0_max + 60)
        add("manifest_n20_overlap", "manifest_n20_overlap.gpsm", "manifest", "err", repair_man_crcs(b), error_match="overlap")

        b = bytearray(man1_bytes)
        b[512 + 64 : 512 + 128] = b"../evil.gpt2".ljust(64, b"\x00")
        add("manifest_n21_unsafe_filename", "manifest_n21_unsafe_filename.gpsm", "manifest", "err", repair_man_crcs(b), error_match="unsafe filename")

        b = bytearray(man2_bytes)
        b[512 + 128 + 64 : 512 + 256] = b[512 + 64 : 512 + 128]
        add("manifest_n22_dup_filename", "manifest_n22_dup_filename.gpsm", "manifest", "err", repair_man_crcs(b), error_match="duplicate segment filename")

        b = bytearray(man1_bytes)
        b[512 + 127] = 1  # non-zero byte after NUL terminator in filename[64]
        add("manifest_n23_fn_pad_nonzero", "manifest_n23_fn_pad_nonzero.gpsm", "manifest", "err", repair_man_crcs(b), error_match="filename padding")

        def bad_rollup(vector: str, match: str, **fields) -> None:
            """The rollup's entry of roll_bytes with some fields changed."""
            r = bytearray(roll_bytes)
            for field, value in fields.items():
                at, fmt = {"covers": (0, "<Q"), "reserved": (31, "<B"), "count": (32, "<Q"), "size": (40, "<Q"), "name": (64, "64s")}[field]
                struct.pack_into(fmt, r, 512 + 2 * 128 + at, value)
            add(f"manifest_{vector}", f"manifest_{vector}.gpsm", "manifest", "err", repair_man_crcs(r), error_match=match)

        b = bytearray(man1_bytes); struct.pack_into("<I", b, 20, 1)
        add("manifest_n24_rollup_missing", "manifest_n24_rollup_missing.gpsm", "manifest", "err", repair_man_crcs(b), error_match="length")
        bad_rollup("n25_rollup_of_one", "fewer than two", covers=1, count=10)
        bad_rollup("n26_rollup_of_none", "fewer than two", covers=0, count=0)
        bad_rollup("n27_rollup_of_a_third", "don't exist", covers=7)
        bad_rollup("n28_rollup_count", "sum of its segments", count=16)
        bad_rollup("n29_rollup_reserved", "reserved", reserved=1)
        bad_rollup("n30_rollup_size", "file_size", size=511)
        bad_rollup("n31_rollup_unsafe_name", "unsafe filename", name=b"../r.gpt2")
        bad_rollup("n32_rollup_named_as_segment", "segment's filename", name=bytes(roll_bytes[512 + 64 : 512 + 128]))

        def bad_notes(vector: str, match: str, *changes) -> None:
            """The notes of notes_bytes with some numbers changed: each (index, value)."""
            r = bytearray(notes_bytes)
            for index, value in changes:
                struct.pack_into("<Q", r, 640 + 8 * index, value)
            add(f"manifest_{vector}", f"manifest_{vector}.gpsm", "manifest", "err", repair_man_crcs(r), error_match=match)

        b = bytearray(notes_bytes); b[-1] ^= 1
        add("manifest_n33_notes_crc", "manifest_n33_notes_crc.gpsm", "manifest", "err", bytes(b), error_match="notes CRC-32")
        b = bytearray(man1_bytes); struct.pack_into("<I", b, 20, 2); b[16:20] = bytes(4); struct.pack_into("<I", b, 16, crc32(bytes(b[:512])))
        add("manifest_n34_notes_missing", "manifest_n34_notes_missing.gpsm", "manifest", "err", bytes(b), error_match="length")
        b = bytearray(notes_bytes); b[324] = 1
        add("manifest_n35_notes_reserved", "manifest_n35_notes_reserved.gpsm", "manifest", "err", repair_man_crcs(b), error_match="reserved")
        word = struct.unpack_from(f"<{format_ref.NOTES_SIZE // 8}Q", notes_bytes, 640)
        zoom = format_ref.NOTES_ZOOM_SIZE // 8
        rest = zoom * 20  # zoom 20: ten pixels with a point each, and places that aren't used
        pixel, points = rest + 1, rest + 1 + format_ref.NOTES_PIXELS
        bad_notes("n36_notes_pixels_out_of_order", "out of order", (pixel, word[pixel + 1]), (pixel + 1, word[pixel]))
        bad_notes("n37_notes_pixel_outside", "outside the world", (pixel + 9, 1 << 56))
        bad_notes("n38_notes_gap", "gap", (points + 4, 0))
        bad_notes("n39_notes_too_many_points", "more points", (points, 2))
        bad_notes("n40_notes_peak", "max_pixel_count", (points, 2), (pixel + 9, 0), (points + 9, 0))
        bad_notes("n41_notes_rest", "could be the densest", (rest, 2))
        edge = zoom * 25
        bad_notes("n42_notes_edge_outside", "outside the world", (edge, 65281))
        bad_notes("n43_notes_edge_elsewhere", "isn't in a noted bucket", (edge + 1, 1), *((edge + 2 + k, 0) for k in range(256)))
        bad_notes("n44_notes_edge_wrong", "disagrees with view_box", (edge, word[edge] + 1))
        # Contradictions that leave the statistics as they are: a later commit would build on them.
        bad_notes("n45_notes_pixel_not_inside", "around them", (pixel - zoom + 9, word[pixel - zoom + 9] + 1))
        bad_notes("n46_notes_points_left_over", "aren't in a noted pixel", (pixel + 9, 0), (points + 9, 0))
        bad_notes("n47_notes_rest_too_large", "aren't in a noted pixel", (rest, 1))
        near = [edge + 2 + k for k in range(256) if word[edge + 2 + k]]  # move a point between two buckets inside the box
        bad_notes("n48_notes_edges_disagree", "differently", (near[-1], word[near[-1]] - 1), (near[-1] - 1, word[near[-1] - 1] + 1))

        # ---- 8. Sidecars .gpri (step 45) ----
        # reader: what the browser reader does with a wrong one. "open": it refuses it. "use": it opens it, and refuses what it
        # reads from the wrong page. "trusts": it can't see it from the pages that a question needs, and answers all the same.
        # "repeats": it can't see it, either, and a histogram of all points is wrong then (docs/FORMAT.md 7.6).
        def sidecar_of(path: pathlib.Path, *entries: int, histograms=lambda h: h) -> bytes:
            plain = make_site.sidecar
            make_site.sidecar = lambda parts, fp, count, size, manifest, hist, zones: plain(parts, fp, count, size, manifest, histograms(hist), entries, zones)
            try:  # small pages: small vectors with many of them
                return make_site.Dataset(str(BIN), path).sidecar
            finally:
                make_site.sidecar = plain

        parents = {}  # sidecar -> the data that it belongs to, and for a .gpsm {a name in it: that file here}

        def add_sidecar(name: str, path: pathlib.Path, *entries: int, **extra) -> bytes:
            side = sidecar_of(path, *entries)
            if "parent" in extra:
                parents[side] = {k: extra[k] for k in ("parent", "names", "tables") if k in extra}
            add(name, f"{name}.gpri", "sidecar", "ok", side, format="sidecar", **extra)
            return side

        untimed = add_sidecar("sidecar_untimed", OUT / "gpt2_untimed_65pts.gpt2", 2, 3, 64, count=65, files=1, pages=1, parent="gpt2_untimed_65pts.gpt2")
        timed = add_sidecar("sidecar_timed", OUT / "gpt2_timed_wm.gpt2", 2, 3, 64, count=10, files=1, pages=1 + 4, parent="gpt2_timed_wm.gpt2")
        dense = add_sidecar("sidecar_dense", OUT / "gpt2_pyr_131072.gpt2", 5, 4, 64, count=131072, files=1, pages=7 + 7, parent="gpt2_pyr_131072.gpt2")
        add_sidecar("sidecar_empty", OUT / "gpt2_empty.gpt2", 2, 3, 64, count=0, files=1, pages=0, parent="gpt2_empty.gpt2")
        levels = [struct.unpack_from("<I", p.read_bytes(), 376)[0] for p in (g2_es, g2_es2_local, g2_es3)]  # wm_bits
        without = man_dir / "without.gpsm"  # its notes would be most of the sidecar
        without.write_bytes(without_notes(man_roll))
        named = format_ref.decode_manifest(without.read_bytes())
        belong = {}
        for e, golden in zip([*named["entries"], named["rollup"]], ("gpt2_segment_1", "gpt2_segment_2", "gpt2_segment_3", "gpt2_rollup_of_1_and_3")):
            belong[e["filename"]] = f"{golden}.gpt2"
            data = (man_dir / e["filename"]).read_bytes()
            add(golden, f"{golden}.gpt2", "gpt2", "ok", data, format="gpt2", count=e["count"])
        rolled = add_sidecar("sidecar_manifest", without, 1, 1, 64, count=23, files=4, pages=3 + sum(levels) + 1,
                             parent="manifest_3seg_rollup_of_two.gpsm", names=belong)

        # Eight superblocks and a time index of two chunks on each level. Few places: then the points take little room.
        raw_l, pts_l, g2_l = tmp / "l.bin", tmp / "l.pts", OUT / "gpt2_two_chunks.gpt2"
        raw_l.write_bytes(b"".join(struct.pack("<ddq", i % 8 * 10 + 5, i % 8 * 5 + 5, 1700000000 + i * 31 % 900) for i in range(30000)))
        subprocess.run([str(BIN), "import", "--raw", "24", "-o", str(pts_l), str(raw_l)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--time-step", "60", "-o", str(g2_l), str(pts_l)], check=True, stdout=subprocess.DEVNULL)
        add("gpt2_two_chunks", g2_l.name, "gpt2", "ok", g2_l.read_bytes(), format="gpt2", count=30000, pidx_count=0)
        long = add_sidecar("sidecar_long", g2_l, 3, 1, 64, count=30000, files=1, pages=3 + 4, parent=g2_l.name)
        add_sidecar("sidecar_larger_pages", g2_l, 8, 1, 128, count=30000, files=1, pages=1 + 4, parent=g2_l.name)
        other = bytearray(dense)  # the directory before the pyramid's index
        at = struct.unpack_from("<Q", dense, 64 + 24 + 8)[0] + 8 + 16
        (_, n_dir, dir_at), (_, n_tiles, tiles_at) = (struct.unpack_from("<IIQ", dense, at + 16 * k) for k in (0, 1))
        size_dir, size_tiles = n_dir * (5 * 20 + 8), n_tiles * 4 * 32
        assert tiles_at + size_tiles == dir_at and dir_at + size_dir == len(dense)
        other[tiles_at:] = dense[dir_at:] + dense[tiles_at:dir_at]
        struct.pack_into("<Q", other, at + 8, tiles_at)
        struct.pack_into("<Q", other, at + 16 + 8, tiles_at + size_dir)
        add("sidecar_other_order", "sidecar_other_order.gpri", "sidecar", "ok", repair_sidecar_sections(other), format="sidecar", count=131072,
            files=1, pages=7 + 7, parent="gpt2_pyr_131072.gpt2")
        # Points for 67 chunks: two pages on each level. The file itself would be too large for this folder.
        raw_v, pts_v, g2_v = tmp / "v.bin", tmp / "v.pts", tmp / "v.gpt2"
        raw_v.write_bytes(b"".join(struct.pack("<ddq", i % 8 * 10 + 5, i % 8 * 5 + 5, 1700000000 + i * 31 % 900) for i in range(1_900_000)))
        subprocess.run([str(BIN), "import", "--raw", "24", "-o", str(pts_v), str(raw_v)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(BIN), "build", "--time-step", "60", "-o", str(g2_v), str(pts_v)], check=True, stdout=subprocess.DEVNULL)
        add_sidecar("sidecar_two_pages_a_level", g2_v, 204, 128, 64, count=1_900_000, files=1, pages=3 + 2 + 2 * 4)

        def bad_sidecar(vector: str, match: str, reader: str, side: bytes, *changes, repair=repair_sidecar, cut: int = 0) -> None:
            """A sidecar with some bytes changed: each (offset, new bytes)."""
            b, name = bytearray(side), f"sidecar_{vector}"
            for off, new in changes:
                assert b[off : off + len(new)] != new, name
                b[off : off + len(new)] = new
            wrong = repair(b) if repair else bytes(b)
            add(name, f"{name}.gpri", "sidecar", "err", wrong[: len(wrong) - cut], error_match=match, reader=reader, **parents[side])

        def flip(side: bytes, off: int) -> tuple:
            return off, bytes([side[off] ^ 1])

        root, hist, page = (struct.unpack_from("<Q", timed, 64 + 24 * i + 8)[0] for i in (1, 2, 3))
        table = root + 8 + 16  # the record of the directory
        bad_sidecar("n01_short", "shorter than 512", "open", timed, repair=None, cut=len(timed) - 511)
        bad_sidecar("n02_magic", "magic", "open", timed, (7, b"2"))
        bad_sidecar("n03_header_crc", "header CRC-32", "open", timed, flip(timed, 40), repair=None)
        bad_sidecar("n04_version", "version", "open", timed, (8, struct.pack("<I", 2)))
        bad_sidecar("n05_kind", "kind", "open", timed, (12, b"GPRJ"))
        bad_sidecar("n06_reserved", "reserved", "open", timed, (400, b"\1"))
        bad_sidecar("n07_reserved_count", "reserved", "open", timed, (60, b"\1"))
        bad_sidecar("n08_six_sections", "sections", "open", timed, (56, struct.pack("<I", 6)))
        bad_sidecar("n09_cut_off", "size", "use", timed, repair=None, cut=1)
        bad_sidecar("n10_section_name", "isn't where", "open", timed, (64 + 24, b"ROOF"))
        bad_sidecar("n11_section_gap", "isn't where", "open", timed, (64 + 48 + 8, struct.pack("<Q", hist + 1)))
        bad_sidecar("n12_root_crc", "ROOT CRC-32", "open", timed, flip(timed, root + 100), repair=None)
        bad_sidecar("n13_histogram_crc", "HIST CRC-32", "open", timed, flip(timed, hist + 20), repair=None)
        bad_sidecar("n14_two_files", "number of files", "open", timed, (root, struct.pack("<I", 2)))
        bad_sidecar("n15_root_reserved", "number of files", "open", timed, (root + 4, b"\1"))
        bad_sidecar("n16_fingerprint", "another fingerprint", "open", timed, flip(timed, root + 8))
        bad_sidecar("n17_file_header", ".gpt2 header CRC-32", "open", timed, flip(timed, root + 8 + 64 + 40))
        bad_sidecar("n18_count", "count or data size", "open", timed, (32, struct.pack("<Q", 11)))
        bad_sidecar("n19_no_room_in_pages", "leave a gap", "open", timed, (table, struct.pack("<II", 0, 0)), repair=repair_sidecar_sections)
        bad_sidecar("n20_table_outside", "leave a gap", "open", timed, (table + 8, struct.pack("<Q", len(timed) - 8)), repair=repair_sidecar_sections)
        pages = sidecar_pages(timed)
        bad_sidecar("n21_page_crc", "page 0 CRC-32", "use", timed, flip(timed, pages[0][2]), repair=repair_sidecar_sections)
        bad_sidecar("n22_not_filled_up", "filled up with zeros", "trusts", timed, (pages[0][2] + 8, b"\1"))
        bad_sidecar("n23_first_entry", "starts with", "use", timed, flip(timed, pages[0][1] + 4))
        bad_sidecar("n24_another_index", "aren't the file's", "use", timed, flip(timed, pages[0][2] + pages[0][3] - 8))
        bad_sidecar("n25_histogram_total", "doesn't have all points", "open", timed, (hist, struct.pack("<Q", struct.unpack_from("<Q", timed, hist)[0] + 1)))
        wrong = sidecar_of(OUT / "gpt2_timed_wm.gpt2", 2, 3, 64, histograms=lambda h: h[:-8])
        parents[wrong] = parents[timed]
        bad_sidecar("n26_histogram_size", "have 3576 bytes", "open", wrong, repair=None)
        page_size, whole_size = struct.unpack_from("<Q", dense, 64 + 72 + 16)[0], struct.unpack_from("<Q", dense, 48)[0]
        longer = dense + bytes(8)
        parents[longer] = parents[dense]
        bad_sidecar("n27_more_than_pages", "don't fill PAGE", "open", longer, (64 + 72 + 16, struct.pack("<Q", page_size + 8)),
                    (48, struct.pack("<Q", whole_size + 8)))
        tiles = [p for p in sidecar_pages(dense) if p[0] == 1]
        bad_sidecar("n28_tile_elsewhere", "aren't the file's", "use", dense, flip(dense, tiles[1][2] + 15))
        pages = sidecar_pages(long)
        times = [p for p in pages if p[0] == 2]
        bad_sidecar("n29_ones_before", "time index page 1 starts", "open", long, flip(long, times[1][1] + 4))
        bad_sidecar("n30_block_ends", "doesn't go on", "use", long, flip(long, pages[1][2] + 3 * 8))
        bad_sidecar("n31_manifest_crc", "MANI CRC-32", "open", rolled, flip(rolled, 600), repair=None)
        wrong = sidecar_of(OUT / "gpt2_untimed_65pts.gpt2", 2, 3, 64, histograms=lambda h: struct.pack("<Q", 65).ljust(512, b"\0") * 7)
        parents[wrong] = parents[untimed]
        bad_sidecar("n32_times_without_times", "points without times", "open", wrong, repair=None)
        wrong = sidecar_of(g2_l, 3, 1, 1)
        parents[wrong] = parents[long]
        bad_sidecar("n33_one_chunk_in_a_page", "pages of 1 chunks", "open", wrong, repair=None)
        root = struct.unpack_from("<Q", untimed, 64 + 24 + 8)[0]
        bad_sidecar("n34_empty_table_elsewhere", "without pages", "open", untimed, (root + 8 + 32 + 8, struct.pack("<Q", 512)))
        bad_sidecar("n35_ones_dont_add_up", "aren't the file's", "use", long, flip(long, times[0][2] + 4 * 64))
        counts = struct.unpack_from("<448Q", timed, hist)

        def moved(to: int, first: int) -> tuple:
            """One point in bin 0 of the histogram that begins with number `first` goes to bin `to`."""
            return tuple((hist + 8 * (first + i), struct.pack("<Q", counts[first + i] + d)) for i, d in ((0, -1), (to, 1)))

        assert counts[0] > 1 and not any(counts[20:64]) and counts[1]
        bad_sidecar("n36_histogram_too_late", "outside the data's time", "repeats", timed, *moved(63, 0))
        bad_sidecar("n37_histograms_disagree", "disagrees with the one of 64", "repeats", timed, *moved(1, 64))
        same_size = sidecar_of(OUT / "gpt2_pyr_131072.gpt2", 14, 9, 64)  # three pages of 288 bytes for each table
        parents[same_size] = parents[dense]
        at = struct.unpack_from("<Q", same_size, 64 + 24 + 8)[0] + 8 + 16
        bad_sidecar("n38_tables_overlap", "overlap or leave a gap", "open", same_size, (at + 8, bytes(same_size[at + 16 + 8 : at + 16 + 16])),
                    repair=repair_sidecar_sections)
        b, at = bytearray(untimed), root + 8 + 64 + 512 + 12  # one page more: its record comes after the only one there is
        b[at:at] = bytes(12)
        struct.pack_into("<IIQ", b, root + 8 + 16 + 32, 64, 1, len(b))
        b += bytes(6 * 64)
        directory_at = struct.unpack_from("<Q", b, root + 8 + 16 + 8)[0] + 12
        for off, value in ((48, len(b)), (64 + 24 + 16, at + 12 - root), (64 + 48 + 8, at + 12), (64 + 72 + 8, at + 12),
                           (64 + 72 + 16, len(b) - at - 12), (root + 8 + 16 + 8, directory_at)):
            struct.pack_into("<Q", b, off, value)
        parents[bytes(b)] = parents[untimed]
        bad_sidecar("n39_time_index_of_no_times", "time index has 1 pages", "open", bytes(b))
        bad_sidecar("n40_blob_one_byte_further", "aren't the file's", "use", dense, flip(dense, tiles[1][2] + 8))
        last = pages[2][2] + 8  # the second entry of the directory's last page: the last superblock's first key
        bad_sidecar("n41_key_too_large", "aren't the file's", "use", long, (last, b"\xff" * 8))

        def file_header(side: bytes, i: int) -> int:
            """Where the header of file i lies."""
            at = struct.unpack_from("<Q", side, 64 + 24 + 8)[0]
            at += 8 + 64 * struct.unpack_from("<I", side, at)[0]
            for _ in range(i):
                at += 512 + 192 * (struct.unpack_from("<I", side, at + 20)[0] & 1)
            return at

        def bad_file_header(vector: str, match: str, side: bytes, i: int, off: int, new: bytes) -> None:
            """A sidecar whose copy of file i's header, or of its time index's, isn't as FORMAT.md 4 says, but has the right checksums."""
            at = file_header(side, i)

            def repair(b: bytearray) -> bytes:
                struct.pack_into("<I", b, at + 16, 0)
                struct.pack_into("<I", b, at + 16, crc32(bytes(b[at : at + 512])))
                return repair_sidecar_sections(b)

            bad_sidecar(vector, match, "open", side, (at + off, new), repair=repair)

        bad_file_header("n42_header_reserved", "reserved bytes in .gpt2 header", timed, 0, 400, b"\1")
        bad_file_header("n43_time_header_reserved", "reserved bytes in WM header", timed, 0, 512 + 60, b"\1")
        bad_file_header("n44_last_bucket", "max_bucket", timed, 0, 512 + 48, bytes([timed[file_header(timed, 0) + 512 + 48] - 1]))
        bad_sidecar("n45_manifest_data_size", "data size isn't the files'", "open", rolled, (40, struct.pack("<Q", struct.unpack_from("<Q", rolled, 40)[0] + 1)),
                    repair=repair_sidecar_sections)
        bad_sidecar("n46_manifest_count", "isn't the manifest's", "open", rolled, (32, struct.pack("<Q", 24)), repair=repair_sidecar_sections)
        first_time = struct.unpack_from("<q", rolled, file_header(rolled, 0) + 396)[0]
        bad_file_header("n47_segment_begins_later", "other times than the manifest", rolled, 0, 396, struct.pack("<q", first_time + 60))

        # One for each rule that no example above breaks alone. These have the right size and checksums everywhere.
        def header_crc(b: bytearray) -> bytes:
            struct.pack_into("<I", b, 508, crc32(bytes(b[:508])))
            return bytes(b)

        def sections(*of: tuple) -> bytes:
            return b"".join(struct.pack("<4sIQQ", name, 0, off, size) for name, (off, size) in zip((b"MANI", b"ROOT", b"HIST", b"PAGE"), of))

        bad_sidecar("n48_sections_wrap_below_the_first", "size mismatch", "open", timed, (48, struct.pack("<Q", 100)),
                    (64, sections((512, 2**64 - 412), (100, 0), (100, 0), (100, 0))), repair=header_crc)
        bad_sidecar("n49_sections_wrap_around", "isn't where", "open", timed, (64, sections((512, 0), (512, 2**64 - 12), (500, 0), (500, len(timed) - 500))),
                    repair=header_crc)
        longer = timed + bytes(8)
        parents[longer] = parents[timed]
        bad_sidecar("n50_more_than_its_sections", "don't fill the file", "open", longer, (48, struct.pack("<Q", len(longer))), repair=header_crc)

        def wrong_sidecar(vector: str, match: str, reader: str, side: bytes, change) -> None:
            p, name = Pieces(side), f"sidecar_{vector}"
            assert bytes(p) == side, name
            change(p, *p.files[0].tables)
            add(name, f"{name}.gpri", "sidecar", "err", bytes(p), error_match=match, reader=reader, **parents[side])

        def put(page: bytearray, form: str, off: int, *values: int) -> None:
            assert struct.unpack_from(form, page, off) != values
            struct.pack_into(form, page, off, *values)

        def without_pages(p: Pieces) -> None:
            p.hist = b""
            for t in (t for f in p.files for t in f.tables):
                t.per_page, t.off, t.pages, t.starts = 0, 0, [], []

        def no_pages(t) -> None:
            t.per_page, t.off, t.pages, t.starts = 0, 0, [], []

        def one_less(t) -> None:
            t.pages.pop(), t.starts.pop()

        def one_more(t, times: int = 1) -> None:
            t.pages += t.pages[-1:] * times
            t.starts += t.starts[-1:] * times

        def swap(of: list, a: int, b: int) -> None:
            assert of[a] != of[b]
            of[a], of[b] = of[b], of[a]

        def histogram(p: Pieces, *changes: tuple) -> None:
            for i, by in changes:
                struct.pack_into("<Q", p.hist, 8 * i, struct.unpack_from("<Q", p.hist, 8 * i)[0] + by)

        def n51(p, directory, tiles, times):  # 20 times this and 8 are 12 in 32 bits
            directory.per_page, directory.pages = 214748365, [bytearray(12)]
        wrong_sidecar("n51_page_size_wraps_around", "leave a gap", "open", timed, n51)
        empty = (OUT / "sidecar_empty.gpri").read_bytes()
        parents[empty] = {"parent": "gpt2_empty.gpt2"}
        wrong_sidecar("n52_room_for_entries_but_no_pages", "directory has 0 pages of 2", "open", empty, lambda p, directory, *_: setattr(directory, "per_page", 2))
        wrong_sidecar("n53_no_place_but_an_offset", "time index without pages", "open", untimed, lambda p, d, t, times: setattr(times, "off", 512))
        wrong_sidecar("n54_root_ends_in_a_file_header", "number of files", "open", empty, lambda p, *_: setattr(p, "cut", lambda root: root[:-12]))

        def n55(p, *_):
            without_pages(p)
            p.cut = lambda root: root[:8]
        wrong_sidecar("n55_root_without_its_files", "number of files", "open", rolled, n55)

        def n56(p, *_):
            without_pages(p)
            p.cut = lambda root: root[: 8 + 4 * 64 + len(p.files[0].heads)]
        wrong_sidecar("n56_root_with_one_header_of_four", "number of files", "open", rolled, n56)
        wrong_sidecar("n57_one_page_not_in_the_root", "root ends too early", "open", untimed, lambda p, *_: setattr(p, "cut", lambda root: root[:-12]))
        wrong_sidecar("n58_more_in_the_root", "trailing bytes", "open", untimed, lambda p, *_: setattr(p, "cut", lambda root: root + bytes(12)))

        def n59(p, directory, tiles, times):
            tiles.like, tiles.pages, tiles.starts = directory, directory.pages, [0, *tiles.starts[1:]]
        wrong_sidecar("n59_two_tables_in_one_place", "overlap or leave a gap", "open", same_size, n59)
        wrong_sidecar("n60_histogram_wraps_around", "of 64 bins doesn't have all points", "open", timed, lambda p, *_: histogram(p, (0, 2**63), (1, 2**63)))
        for number, bins, first in ((61, 64, 0), (62, 128, 64), (63, 256, 192)):
            wrong_sidecar(f"n{number}_a_point_missing_in_{bins}_bins", f"of {bins} bins doesn't have all points", "open", timed,
                          lambda p, *_, first=first: histogram(p, (first, -1)))
        wrong_sidecar("n64_directory_page_missing", "directory has 2 pages", "open", long, lambda p, directory, *_: one_less(directory))
        wrong_sidecar("n65_pyramid_page_missing", "pyramid index has 6 pages", "open", dense, lambda p, d, tiles, _: one_less(tiles))
        wrong_sidecar("n66_no_directory", "directory has 0 pages", "open", untimed, lambda p, directory, *_: no_pages(directory))
        wrong_sidecar("n67_no_pyramid_index", "pyramid index has 0 pages", "open", dense, lambda p, d, tiles, _: no_pages(tiles))
        wrong_sidecar("n68_directory_starts_descend", "directory page 1 starts", "open", long, lambda p, directory, *_: swap(directory.starts, 1, 2))
        wrong_sidecar("n69_pyramid_starts_later", "pyramid index page 0 starts", "open", dense, lambda p, d, tiles, _: tiles.starts.__setitem__(0, 1))
        wrong_sidecar("n70_pyramid_starts_descend", "pyramid index page 1 starts", "open", dense, lambda p, d, tiles, _: swap(tiles.starts, 1, 2))
        # A page of `long`'s directory: three first keys, four offsets, three checksums. Its blocks have 1,114 to 1,153 bytes, the last one 231.
        offs = struct.unpack_from("<9Q", g2_l.read_bytes(), struct.unpack_from("<Q", g2_l.read_bytes(), 312)[0] + 8 * 8)
        wrong_sidecar("n71_first_block_begins_later", "aren't the file's", "use", long, lambda p, directory, *_: put(directory.pages[0], "<Q", 24, 520))
        wrong_sidecar("n72_last_block_ends_later", "aren't the file's", "use", long, lambda p, directory, *_: put(directory.pages[2], "<Q", 24 + 16, offs[8] + 8))
        wrong_sidecar("n73_block_too_short", "aren't the file's", "use", long, lambda p, directory, *_: put(directory.pages[1], "<Q", 24 + 8, offs[3] + 8))
        wrong_sidecar("n74_block_ends_before_it_begins", "aren't the file's", "use", long, lambda p, directory, *_: put(directory.pages[1], "<Q", 24 + 8, offs[5] + 8))

        def n75(p, directory, *_):
            a, b = struct.unpack_from("<2Q", directory.pages[1], 8)
            put(directory.pages[1], "<2Q", 8, b, a)
        wrong_sidecar("n75_first_keys_descend", "aren't the file's", "use", long, n75)
        wrong_sidecar("n76_pyramid_page_starts_earlier", "pyramid index page 1 starts", "use", dense, lambda p, d, tiles, _: tiles.starts.__setitem__(1, tiles.starts[1] - 1))
        wrong_sidecar("n77_tile_of_the_next_page", "aren't the file's", "use", dense, lambda p, d, tiles, _: put(tiles.pages[0], "<Q", 3 * 32, tiles.starts[1]))
        wrong_sidecar("n78_first_blob_too_short", "aren't the file's", "use", dense, lambda p, d, tiles, _: put(tiles.pages[0], "<I", 24, 8))
        wrong_sidecar("n79_times_without_an_index", "time index has 0 pages", "open", timed, lambda p, d, t, times: no_pages(times))
        wrong_sidecar("n80_a_page_too_many_for_its_levels", "time index has 5 pages", "open", timed, lambda p, d, t, times: one_more(times))
        wrong_sidecar("n81_twice_the_pages", "time index has 8 pages", "open", timed, lambda p, d, t, times: one_more(times, 4))

        def n82(p, d, t, times):  # the second chunk has 1,328 bits
            for page in times.pages:
                first, second = struct.unpack_from("<2H", page, 4 * 64)
                if first + second >= 1400 + 700:
                    return put(page, "<2H", 4 * 64, first + second - 1400, 1400)
            raise AssertionError("no level has enough 1-bits")
        wrong_sidecar("n82_more_ones_than_bits", "aren't the file's", "use", long, n82)
        wrong_sidecar("n83_second_half_of_the_fingerprint", "another fingerprint", "open", timed, lambda p, *_: put(p.files[0].fp, "<Q", 8, 1))
        wrong_sidecar("n84_count_without_times", "count or data size", "open", untimed, lambda p, *_: put(p.start, "<Q", 32, 66))
        third = struct.unpack_from("<Q", dense, tiles[0][2] + 2 * 32 + 8)[0]  # where the pixels of zoom 2 begin; behind them come those of zoom 1
        wrong_sidecar("n85_blobs_overlap", "aren't the file's", "use", dense, lambda p, d, tiles, _: put(tiles.pages[0], "<Q", 2 * 32 + 8, third + 1))

        # ---- 9. Zones .gpzone and their tables .gpzt (step 48) ----
        # What the program has to do with a file is in its name. zones_ok, zones_bad: it reads them or not. table_of_X: the table of X.gpt2.
        # table_open: it doesn't open it for its data. table_use: it doesn't answer from it. table_shapes: it doesn't give the zones in it.
        # table_verify: only counting the points again finds it.
        a, m = 2**31, 2**32 - 1
        spots = [(a + dx, a + dy) for dx in (-9, -4, 0, 1, 4, 9) for dy in (-9, -4, 0, 1, 4, 9)] + [(0, 0), (m, 0), (0, m), (m, m), (a, 0), (5, 5)]
        raw = [(sum((x >> i & 1) << 2 * i | (y >> i & 1) << 2 * i + 1 for i in range(32)), 1_700_000_000 + 60 * (60 + (37 * i) % 141) + i % 60)
               for i, (x, y) in enumerate(spots * 3)]
        records = b"".join(struct.pack("<Qq", *r) for r in raw)
        pts = tmp / "zone_points.pts"
        head = struct.pack("<8sIIQ", b"GPSTPTT\0", 1, 16, len(raw))
        pts.write_bytes(head + struct.pack("<I8x", crc32(head)) + records)
        subprocess.run([str(BIN), "build", "--grid", "1700000000:60", "-o", str(tmp / "points.gpt2"), str(pts)], check=True, stdout=subprocess.DEVNULL)
        add("gpt2_zone_points", "gpt2_zone_points.gpt2", "gpt2", "ok", (tmp / "points.gpt2").read_bytes(), format="gpt2", count=len(raw), pidx_count=0)

        def square(x0, y0, x1, y1):
            return [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]

        town = [  # around the points: two squares with one edge in common, one of them with a hole; a second part and an area over both; nothing
            [[square(a - 9, a - 9, a, a + 4)]],
            [[square(a, a - 9, a + 9, a + 9), square(a + 1, a - 4, a + 4, a + 1)]],
            [[[(a - 4, a), (a + 4, a - 4), (a + 9, a + 9)]], [square(0, 0, 5, 5)], [[(m, 0), (m, m), (a, a - 9)]]],
            [[square(0, 0, m, m)]],
            [],
            [[[(100, 200), (200, 200), (200, 139)]]],
        ]
        labels = ["west", 'Old "Town" \\ Harbor', "east", "Zürich, 東京 \U0001f695", "3", "", "world", "", "no polygons", "", "no points", "nothing, at all"]
        dots = 0
        while (512 + len(zones_file(names_of(*labels), shapes_of(*town), 6))) % 256 != 2:
            labels[5 + 2 * (dots % 3)] += "."  # so that a table's rows begin with the byte that its last block ends with (see below)
            dots += 1
        good = zones_file(names_of(*labels), shapes_of(*town), 6)
        add("zones_ok_town", "zones_ok_town.gpzone", "zones", "ok", good, format="zones", count=6, polygons=7, rings=8, corners=29, zone_ids=labels[::2],
            zone_names=labels[1::2])
        longest = "\u6771" * 21 + "x", "\U0001f695" * 50  # 64 and 200 bytes
        add("zones_ok_longest_names", "zones_ok_longest_names.gpzone", "zones", "ok", zones_file(names_of(*longest), shapes_of([]), 1), format="zones", count=1,
            polygons=0, rings=0, corners=0, zone_ids=[longest[0]], zone_names=[longest[1]])
        most = zones_file(names_of(*("a", "") * 4096), shapes_of(*[[]] * 4096), 4096)
        add("zones_ok_most", "zones_ok_most.gpzone", "zones", "ok", most, format="zones", count=4096)

        def bad_zones(vector: str, match: str, data: bytes) -> None:
            add(f"zones_bad_{vector}", f"zones_bad_{vector}.gpzone", "zones", "err", data, error_match=match)

        def changed(field: int, value: int) -> bytes:
            return zones_file(names_of(*labels), shapes_of(*town), 6, lambda head: head.__setitem__(field, value if value >= 0 else head[field] ^ 1))

        bad_zones("short", "shorter than 64", good[:63])
        bad_zones("magic", "magic", seal_zones(b"GPSZONE2" + good[8:]) + good[64:])
        bad_zones("header_crc", "header CRC-32", good[:60] + bytes([good[60] ^ 1]) + good[61:])
        bad_zones("version", "version 2", changed(0, 2))
        bad_zones("reserved", "reserved", seal_zones(good[:44] + b"\1" + good[45:]) + good[64:])
        bad_zones("reserved_last", "reserved", seal_zones(good[:59] + b"\1" + good[60:]) + good[64:])
        bad_zones("none", "0 zones", zones_file(b"", (b"", (0, 0, 0)), 0))
        bad_zones("one_too_many", "4097 zones", zones_file(names_of(*("a", "") * 4097), shapes_of(*[[]] * 4097), 4097))
        bad_zones("longer", "size mismatch", good + b"\0")
        bad_zones("cut", "size mismatch", good[:-1])
        both = lambda head: (head.__setitem__(5, head[5] + 2**31), head.__setitem__(6, head[6] + 2**31))
        bad_zones("sizes_around_32_bits", "size mismatch", zones_file(names_of(*labels), shapes_of(*town), 6, both))
        bad_zones("names_crc", "names CRC-32", changed(7, -1))
        bad_zones("shapes_crc", "shapes CRC-32", changed(8, -1))

        def with_names(names: bytes) -> bytes:
            return zones_file(names, shapes_of([]), 1)

        bad_zones("id_empty", "id has 0 bytes", with_names(names_of("", "name")))
        bad_zones("id_too_long", "id has 65 bytes", with_names(names_of("i" * 65, "name")))
        bad_zones("name_too_long", "name has 201 bytes", with_names(names_of("id", "n" * 201)))
        bad_zones("name_goes_on", "end within name", with_names(b"\2id\xc8\1name"))
        bad_zones("names_end_early", "end within a number", with_names(names_of("id")))
        bad_zones("names_go_on", "go on after", with_names(names_of("id", "name") + b"\0"))
        bad_zones("names_size_not_canonical", "canonical", with_names(b"\2id\x84\0name"))
        for vector, text in (("overlong_2", b"\xc0\xaf"), ("overlong_2_last", b"\xc1\xbf"), ("overlong_3", b"\xe0\x9f\xbf"), ("overlong_4", b"\xf0\x8f\xbf\xbf"),
                             ("surrogate", b"\xed\xa0\x80"), ("beyond", b"\xf4\x90\x80\x80"), ("five", b"\xf8\x88\x80\x80\x80"), ("stray", b"a\x80"),
                             ("cut", b"\xe6\x9d"), ("no_continuation", b"\xc3a"), ("second_continuation", b"\xe6\x9da")):
            bad_zones(f"utf8_{vector}", "name isn't UTF-8", with_names(names_of("id", text)))
        bad_zones("utf8_in_id", "id isn't UTF-8", with_names(names_of(b"\xff", "name")))
        for vector, text in (("0", "\0"), ("1f", "a\x1f"), ("7f", "\x7f"), ("80", "\x80"), ("9f", "\x9f")):
            bad_zones(f"control_{vector}", "control character", with_names(names_of("id", text)))

        def with_shapes(coded: bytes, *counts: int) -> bytes:
            return zones_file(names_of("id", ""), (coded, counts), 1)

        ring = [(5, 5), (9, 5), (9, 9)]
        coded = shapes_of([[ring]])[0]  # 1 polygon, 1 ring, 3 corners, 10 10  8 0  0 8
        bad_zones("two_corners", "a ring with 2", with_shapes(*(lambda c, n: (c, *n))(*shapes_of([[ring[:2]]]))))
        bad_zones("west_of_the_world", "outside the world", with_shapes(b"\1\1\3\1" + coded[4:], 1, 1, 3))
        bad_zones("north_of_the_world", "outside the world", with_shapes(b"\1\1\3\x0a\1" + coded[5:], 1, 1, 3))
        bad_zones("east_of_the_world", "outside the world", with_shapes(b"\1\1\3" + encode_leb128(2**33) + coded[4:], 1, 1, 3))
        bad_zones("south_of_the_world", "outside the world", with_shapes(b"\1\1\3\x0a" + encode_leb128(2**33) + coded[5:], 1, 1, 3))
        bad_zones("a_step_around_64_bits", "outside the world", with_shapes(coded[:-1] + encode_leb128(2**64 - 2), 1, 1, 3))
        bad_zones("a_number_of_65_bits", "canonical", with_shapes(coded[:-1] + b"\x88" + b"\x80" * 8 + b"\2", 1, 1, 3))
        bad_zones("a_number_not_canonical", "canonical", with_shapes(coded[:-1] + b"\x88\0", 1, 1, 3))
        bad_zones("shapes_end_early", "end within a number", with_shapes(coded[:-1], 1, 1, 3))
        bad_zones("shapes_go_on", "go on after", with_shapes(coded + b"\0", 1, 1, 3))
        for i, what in enumerate(("polygon", "ring", "corner")):
            counts = [1, 1, 3]
            counts[i] += 1
            bad_zones(f"one_{what}_missing", "not what the header says", with_shapes(coded, *counts))
            counts[i] -= 2
            bad_zones(f"one_{what}_more", "not what the header says", with_shapes(coded, *counts))
            counts[i] = m
            bad_zones(f"billions_of_{what}s", "not what the header says", with_shapes(coded, *counts))
            claims = [1, 1, 3]
            claims[i] = m
            bad_zones(f"claims_billions_of_{what}s", "end within a number", with_shapes(b"".join(encode_leb128(n) for n in claims) + coded[3:], 1, 1, 3))

        zone_dir = tmp / "zones"
        zone_dir.mkdir()
        (zone_dir / "town.gpzone").write_bytes(good)

        def table_of(name: str) -> bytes:
            (zone_dir / f"{name}.gpt2").write_bytes((OUT / f"{name}.gpt2").read_bytes())
            subprocess.run([str(BIN), "zones", f"{name}.gpt2", "town.gpzone"], check=True, stdout=subprocess.DEVNULL, cwd=zone_dir)
            return (zone_dir / f"{name}.gpt2.town.gpzt").read_bytes()

        for name, count, blocks, step, first, last in (("gpt2_zone_points", 126, 4, 60, 60, 200), ("gpt2_untimed_65pts", 65, 0, 0, 0, 0),
                                                       ("gpt2_empty", 0, 0, 0, 0, 0), ("gpt2_timed_wm", 10, 1, 60, 0, 8),
                                                       ("gpt2_local_base_ok", 10, 1, 60, 1001, 1007), ("gpt2_by_time_segment_ok", 4206, 1, 60, 1000, 1009),
                                                       ("gpt2_pyr_131072", 131072, 0, 0, 0, 0)):
            made = table_of(name)
            add(f"table_of_{name}", f"table_of_{name}.gpzt", "zone_table", "ok", made, format="zone_table", count=count, zones=6, blocks=blocks,
                step=step, first=first, last=last, answer_crc32=crc32(format_ref.zonal_text(format_ref.decode_zone_table(made), "d", "s").encode()),
                parent=f"{name}.gpt2")
        timed, untimed = ((OUT / f"table_of_{name}.gpzt").read_bytes() for name in ("gpt2_zone_points", "gpt2_untimed_65pts"))

        def bad_table(vector: str, match: str, data: bytes, parent: str = "gpt2_zone_points") -> None:
            add(f"table_{vector}", f"table_{vector}.gpzt", "zone_table", "err", bytes(data), error_match=match, parent=f"{parent}.gpt" + "2" * (parent != "gpt_v1_4pts"))

        def in_head(at: int, new: bytes, data: bytes = timed) -> bytes:
            return seal_table(data[:at] + new + data[at + len(new) :])

        bad_table("open_short", "shorter than 512", timed[:511])
        bad_table("open_only_its_header", "size mismatch", timed[:512])
        bad_table("open_magic", "magic", in_head(7, b"2"))
        bad_table("open_header_crc", "header CRC-32", timed[:508] + bytes([timed[508] ^ 1]) + timed[509:])
        bad_table("open_version", "version 2", in_head(8, b"\2"))
        bad_table("open_kind", "kind b'GPZU'", in_head(15, b"U"))
        bad_table("open_longer", "size mismatch", timed + b"\0")
        bad_table("open_size", "size mismatch", in_head(48, struct.pack("<Q", len(timed) + 1)))
        bad_table("open_bytes_behind_the_rows", "don't fill the file", in_head(48, struct.pack("<Q", len(timed) + 1), timed + b"\0"))
        bad_table("open_sections", "size mismatch", in_head(56, b"\4"))
        for at in (60, 63, 136, 159, 188, 507):
            bad_table(f"open_reserved_{at}", "reserved", in_head(at, b"\1"))
        bad_table("open_numbers", "numbers of kind 1", in_head(184, b"\1"))
        for i, name in enumerate(("zone", "data", "rows")):
            off, length = struct.unpack_from("<QQ", timed, 72 + 24 * i)
            bad_table(f"open_{name}_name", "isn't where it must be", in_head(64 + 24 * i, b"ELSE"))
            bad_table(f"open_{name}_later", "isn't where it must be", in_head(72 + 24 * i, struct.pack("<Q", off + 1)))
            bad_table(f"open_{name}_shorter", "", in_head(80 + 24 * i, struct.pack("<Q", length - 1)))
            cases[-1]["error_match"] = ("section ZONE CRC-32", "section DATA CRC-32", "section ROWS CRC-32")[i]
        bad_table("open_first_after_last", "impossible times", in_head(172, struct.pack("<2I", 200, 199)))
        small, small_first = (OUT / "table_of_gpt2_timed_wm.gpzt").read_bytes(), struct.pack("<2I", 9, 8)
        bad_table("open_first_after_last_in_one_block", "impossible times", in_head(172, small_first, small), "gpt2_timed_wm")
        bad_table("open_last_too_large", "impossible times", in_head(172, struct.pack("<2I", 65536 + 60, 65536 + 200)))
        bad_table("open_before_the_year_1", "impossible times", in_head(160, struct.pack("<q", -62135596801)))
        bad_table("open_after_the_year_9999", "impossible times", in_head(160, struct.pack("<q", 253402300800)))
        bad_table("open_untimed_epoch", "impossible times", in_head(160, b"\1", untimed), "gpt2_untimed_65pts")
        bad_table("open_untimed_last", "impossible times", in_head(176, b"\1", untimed), "gpt2_untimed_65pts")
        bad_table("open_a_block_less", "rows have", in_head(176, struct.pack("<I", 191)))
        t = ZoneTable(timed)
        t.zone = zones_file(names_of(*labels, "7", ""), shapes_of(*town, []), 7)
        bad_table("open_more_zones", "says 6 zones and has 7", bytes(t))
        for vector, match, zone in (("header", "header CRC-32", good[:60] + bytes([good[60] ^ 1]) + good[61:]), ("version", "version 2", changed(0, 2)),
                                    ("names_crc", "names CRC-32", changed(7, -1)), ("name", "id has 0 bytes", zones_file(names_of("", *labels[1:]), shapes_of(*town), 6))):
            t = ZoneTable(timed)
            t.zone = zone
            bad_table(f"open_zones_{vector}", match, bytes(t))
        t = ZoneTable(timed)
        t.zone = good + b"\0"
        bad_table("open_a_byte_behind_the_zones", "size mismatch", bytes(t))
        t = ZoneTable(timed)
        t.zone = changed(8, -1)
        bad_table("verify_shapes_crc", "shapes CRC-32", bytes(t))
        at = 512 + len(good) - 1
        bad_table("shapes_damaged", "section ZONE CRC-32", timed[:at] + bytes([timed[at] ^ 1]) + timed[at + 1 :])

        def table_with(change, late=lambda rows: None) -> bytes:
            t = ZoneTable(timed)
            t.late = late
            change(t)
            return bytes(t)

        columns, rows_at = 3 + len(town), struct.unpack_from("<Q", timed, 120)[0]
        row = 24 + 8 * columns
        for i in (0, 1, 4):
            at = rows_at + i * row + 40
            b = bytearray(timed)
            b[at] ^= 1  # with the right checksum of the section, which nobody looks at who needs only one row
            struct.pack_into("<I", b, 116, crc32(bytes(b[rows_at:])))
            bad_table(f"use_row_{i}_crc", f"row {i} CRC-32", seal_table(bytes(b)))

        def of_other_data(at) -> bytes:
            """A table that is right in itself, but another file's."""
            t = ZoneTable(timed)
            t.head[at] ^= 1
            return bytes(t)

        def of_other_zones() -> bytes:
            t = ZoneTable(timed)
            moved = [[list(ring) for ring in polygons] for polygons in town]
            moved[0][0][0] = [(x - (x == a), y) for x, y in moved[0][0][0]]  # the square's east edge one unit further west: the points on it aren't in it any more
            t.zone = zones_file(names_of(*labels), shapes_of(*moved), 6)
            return bytes(t)

        def with_row_of(other) -> bytes:
            """Row 1 of another table: the same but for its checksum, which is right there."""
            b, at = bytearray(timed), rows_at + row
            assert other[at : at + row - 4] == timed[at : at + row - 4] and other[at : at + row] != timed[at : at + row]
            b[at : at + row] = other[at : at + row]
            struct.pack_into("<I", b, 116, crc32(bytes(b[rows_at:])))
            return seal_table(bytes(b))

        bad_table("use_row_of_other_data", "row 1 CRC-32", with_row_of(of_other_data(16)))
        bad_table("use_row_of_other_data_2", "row 1 CRC-32", with_row_of(of_other_data(31)))
        bad_table("use_row_of_other_zones", "row 1 CRC-32", with_row_of(of_other_zones()))
        bad_table("use_row_number", "row 1 has another number", table_with(lambda t: None, lambda rows: rows[1].__setitem__(-1, 2)))
        bad_table("use_block_crc", "block 1 CRC-32", table_with(lambda t: None, lambda rows: rows[1].__setitem__(2, rows[1][2] ^ 1)))
        first, last_block = ZoneTable(timed).blocks[0], ZoneTable(timed).blocks[3]
        assert first[0] == good[-1] and last_block[-1] == timed[rows_at] and last_block[-2] & 128

        def begins_in_the_zones(rows) -> None:
            rows[0][:3] = 512 + len(good) - 1, len(first), crc32(first)

        def ends_in_the_rows(rows) -> None:
            rows[3][1:3] = len(last_block), crc32(last_block)

        def one_byte_less(rows) -> None:
            rows[3][1:3] = len(last_block), crc32(last_block)
            rows[4][0] -= 1

        bad_table("verify_a_byte_behind_the_blocks", "don't fill DATA", table_with(lambda t: t.blocks.__setitem__(3, last_block + b"\0"), one_byte_less))
        # Each is a right block, but its first or last byte belongs to another section.
        bad_table("use_block_begins_in_the_zones", "block 0 isn't where", table_with(lambda t: t.blocks.__setitem__(0, first[1:]), begins_in_the_zones))
        bad_table("use_block_ends_in_the_rows", "block 3 isn't where", table_with(lambda t: t.blocks.__setitem__(3, last_block[:-1]), ends_in_the_rows))
        bad_table("use_block_behind_the_rows", "block 2 isn't where", table_with(lambda t: None, lambda rows: rows[2].__setitem__(0, 2**63)))

        def tokens(change) -> bytes:
            """The table with another block 1: change(its bytes) gives the new ones."""
            return table_with(lambda t: t.blocks.__setitem__(1, change(t.blocks[1])))

        last_run = len(ZoneTable(timed).blocks[1]) - 1  # where the last token begins
        while ZoneTable(timed).blocks[1][last_run - 1] & 128:
            last_run -= 1
        run = format_ref._leb128(ZoneTable(timed).blocks[1], last_run, "")[0]
        assert run % 2 == 1 and run > 128 and ZoneTable(timed).blocks[1][0] % 2 == 0
        bad_table("use_token_0", "for nothing", tokens(lambda b: b[:last_run] + encode_leb128(run - 2) + b"\0"))
        bad_table("use_token_1", "for nothing", tokens(lambda b: b"\1" + b))
        bad_table("use_two_runs", "two runs", tokens(lambda b: b[:last_run] + encode_leb128(run - 2) + b"\3"))
        bad_table("use_too_few_numbers", "numbers, not", tokens(lambda b: b[:last_run]))
        bad_table("use_a_run_too_long", "numbers, not", tokens(lambda b: b[:last_run] + encode_leb128(run + 2)))
        bad_table("use_a_number_too_many", "numbers, not", tokens(lambda b: b + b"\2"))
        bad_table("use_a_token_cut", "end within a number", tokens(lambda b: b[:-1] + bytes([b[-1] | 128])))
        bad_table("use_a_token_not_canonical", "canonical", tokens(lambda b: b[:-1] + bytes([b[-1] | 128, 0])))
        bad_table("use_an_empty_block", "numbers, not", tokens(lambda b: b""))

        bad_table("open_fingerprint", "other data", of_other_data(16))
        bad_table("open_fingerprint_2", "other data", of_other_data(24))
        bad_table("open_count", "all points", in_head(32, struct.pack("<Q", 127)))
        bad_table("open_data_bytes", "other data", in_head(40, bytes([timed[40] ^ 1])))
        bad_table("open_epoch", "other data", in_head(160, struct.pack("<q", 1_700_000_060)))
        bad_table("open_step", "other data", in_head(168, struct.pack("<I", 61)))
        bad_table("open_first", "none at its first", in_head(172, struct.pack("<I", 59)))
        bad_table("open_last", "none at its first", in_head(176, struct.pack("<I", 201)))
        for i, name in ((1, "data"), (2, "rows")):
            bad_table(f"verify_{name}_crc", f"section {name.upper()} CRC-32", in_head(68 + 24 * i, bytes([timed[68 + 24 * i] ^ 1])))
        bad_table("use_totals", "row 1 has other totals", table_with(lambda t: t.rows[1].__setitem__(5, t.rows[1][5] + 1)))
        bad_table("use_totals_that_fall", "row 2 has other totals", table_with(lambda t: t.rows[2].__setitem__(3, t.rows[1][3])))
        bad_table("use_last_totals", "row 4 has other totals", table_with(lambda t: t.rows[4].__setitem__(7, t.rows[4][7] - 1)))
        bad_table("verify_last_row_with_a_block", "last row has a block", table_with(lambda t: None, lambda rows: rows[4].__setitem__(2, 1)))

        def moved_blocks() -> bytes:
            t = ZoneTable(timed)
            first, second = t.blocks[0], t.blocks[1]
            start = t.rows[0][0]
            t.blocks[:2] = second, first

            def late(rows) -> None:
                rows[0][:3] = start + len(second), len(first), crc32(first)
                rows[1][:3] = start, len(second), crc32(second)

            t.late = late
            return bytes(t)

        bad_table("verify_blocks_in_another_order", "block 0 isn't where", moved_blocks())
        bad_table("verify_other_shapes", "other numbers", of_other_zones())
        cells = format_ref.decode_zone_table(timed)["numbers"]
        world = 3 + labels[::2].index("world")

        def with_more(*more: tuple[int, int, int]) -> bytes:
            """The table with so many more points (column, step, how many) in block 1, and in the totals behind it."""
            t, numbers, block, zeros = ZoneTable(timed), [dict(n) for n in cells], b"", 0
            for c, k, n in more:
                numbers[c][k] = numbers[c].get(k, 0) + n
                for r in t.rows[2:]:
                    r[3 + c] = (r[3 + c] + n) % 2**64
            for n in (numbers[c].get(s, 0) for c in range(columns) for s in range(64, 128)):
                if n:
                    block += (encode_leb128(2 * zeros + 1) if zeros else b"") + encode_leb128(2 * n)
                zeros = 0 if n else zeros + 1
            t.blocks[1] = block + (encode_leb128(2 * zeros + 1) if zeros else b"")
            return bytes(t)

        def one_later(k: int, *changed: int) -> bytes:
            """The table with one point of step k, which is in block 1 like the next one, a step later: in these columns."""
            return with_more(*((c, k + later, 2 * later - 1) for c in changed for later in (0, 1)))

        alone = next(k for k in range(64, 127) if cells[world].get(k) and k not in cells[2])  # its points are in no other zone
        bad_table("use_a_point_later_in_points", "impossible numbers", one_later(alone, 0))
        bad_table("use_a_point_later_in_zones", "impossible numbers", one_later(next(k for k in range(64, 127) if cells[3].get(k)), 3))
        bad_table("use_a_point_later_in_any_zone", "impossible numbers", one_later(alone, 1))
        twice = next(k for k in range(64, 127) if cells[2].get(k) and cells[0].get(k + 1, 0) > cells[2].get(k + 1, 0))
        bad_table("use_a_point_later_in_several_zones", "impossible numbers", one_later(twice, 2))
        bad_table("verify_a_point_later", "other numbers", one_later(alone, 0, 1, world))
        # Two points at one step, each of them in the same two zones: but only one in several.
        assert [c.get(64) for c in cells] == [c.get(65) for c in cells] and cells[2].get(64) == 1
        together = [(c, 64 + later, 1 - 2 * later) for c in range(columns) if cells[c].get(64) for later in (0, 1)]
        bad_table("use_too_few_points_in_several_zones", "impossible numbers", with_more(*together, (2, 64, -1)))
        # Sums that go once around 64 bits and are right behind the block.
        k = next(k for k in range(64, 125) if cells[0].get(k + 2))
        block = with_more((0, k, 2**63 - 1 - cells[0].get(k, 0)), (0, k + 1, 2**63 - 1 - cells[0].get(k + 1, 0)), (0, k + 2, 2 + cells[0].get(k, 0) + cells[0].get(k + 1, 0)))
        bad_table("use_sums_beyond_64_bits", "other totals", block)
        t = ZoneTable(untimed)  # one row, and no block to compare it with
        for c in (0, 1, world):
            t.rows[0][3 + c] -= 1
        bad_table("use_a_point_less_than_there_are", "all points", bytes(t), "gpt2_untimed_65pts")
        # Of a file that has no fingerprint: 4 points in 288 bytes.
        t = ZoneTable(untimed)
        t.head[16:48] = struct.pack("<4Q", 0, 0, 4, 288)
        t.rows[0][3:-1] = 4, 4, 0, *(4 * (c == world) for c in range(3, columns))
        bad_table("open_of_a_gpt", "only a .gpt2", bytes(t), "gpt_v1_4pts")

        # Sidecars that list sets of zones. tables: those that belong into the folder, too, by the name of their set.
        (zone_dir / "gpt2_zone_points.gpt2.0_a-z.gpzt").write_bytes(table_of("gpt2_zone_points"))
        tables = {name: "table_of_gpt2_zone_points.gpzt" for name in ("0_a-z", "town")}
        listed = add_sidecar("sidecar_zones", zone_dir / "gpt2_zone_points.gpt2", 2, 3, 64, count=126, files=1, pages=1 + 8, parent="gpt2_zone_points.gpt2",
                             tables=tables, zones=[[name, format_ref.decode_zones(good)["zv"], 6, len(good)] for name in tables])

        def wrong_zones(vector: str, match: str, change) -> None:
            """change(the records) gives others."""
            wrong_sidecar(vector, match, "open", listed, lambda p, *_: setattr(p, "zones", bytearray(change(bytes(p.zones)))))

        def with_record(at: int, new: bytes):
            """The second record with other bytes."""
            return lambda zones: zones[: 64 + at] + new + zones[64 + at + len(new) :]

        wrong_zones("n86_zones_without_a_set", "have 0 bytes", lambda zones: b"")
        wrong_zones("n87_zones_with_half_a_set", "have 96 bytes", lambda zones: zones[:96])
        wrong_zones("n88_zones_65_sets", "have 4160 bytes", lambda zones: b"".join(b"%032d" % i + zones[32:64] for i in range(65)))
        wrong_zones("n89_zones_without_a_name", "can't have the name", lambda zones: bytes(32) + zones[32:])
        wrong_zones("n90_zones_with_a_capital_letter", "can't have the name", with_record(3, b"N"))
        wrong_zones("n91_zones_whose_name_goes_on", "can't have the name", with_record(5, b"a"))
        wrong_zones("n92_zones_of_the_same_name", "in the order of their names", lambda zones: zones[64:] * 2)
        wrong_zones("n93_zones_in_another_order", "in the order of their names", lambda zones: zones[64:] + zones[:64])
        wrong_zones("n94_zones_none", "with 0 zones", with_record(48, struct.pack("<I", 0)))
        wrong_zones("n95_zones_4097", "with 4097 zones", with_record(48, struct.pack("<I", 4097)))
        wrong_zones("n96_zones_in_64_bytes", "in 64 bytes", with_record(52, struct.pack("<I", 64)))
        wrong_zones("n97_zones_in_more_than_16_mib", "in 16777217 bytes", with_record(52, struct.pack("<I", (16 << 20) + 1)))
        wrong_zones("n98_zones_reserved", "reserved bytes in sidecar zones", with_record(63, b"\1"))
        at = struct.unpack_from("<Q", listed, 72 + 72)[0]
        bad_sidecar("n99_zones_crc", "ZSET CRC-32", "open", listed, flip(listed, at + 40), repair=None)
        without = (OUT / "sidecar_timed.gpri").read_bytes()  # zones
        bad_sidecar("n100_a_fifth_section_that_isnt_there", "isn't where", "open", without, (56, struct.pack("<I", 5)))
        bad_sidecar("n101_zones_named_as_pages", "isn't where", "open", listed, (64 + 72, b"PAGE"), (64 + 96, b"ZSET"))
        bad_sidecar("n102_reserved_behind_four_sections", "reserved", "open", without, (160, b"\1"))
        bad_sidecar("n103_reserved_behind_five_sections", "reserved", "open", listed, (184, b"\1"))

        # The same as seeds for tests/fuzz/fuzz_sidecar.c, each with its files.
        seeds = ROOT / "tests" / "fuzz" / "corpus" / "sidecar"
        seeds.mkdir(parents=True, exist_ok=True)

        def seed(name: str, side: bytes, *files: pathlib.Path, how: int = 0, start: int | None = None) -> None:
            """start: where the target's random numbers begin, and so which questions it asks."""
            data = [side, *(f.read_bytes() for f in files)]
            sizes = [len(d) for d in data] + [0] * (4 - len(data))
            (seeds / f"seed_{name}.bin").write_bytes(struct.pack("<4IQB7x", *sizes, len(name) if start is None else start, how) + b"".join(data))

        seed("zones", listed, OUT / "gpt2_zone_points.gpt2", OUT / "table_of_gpt2_zone_points.gpzt")
        seed("zones_damaged", listed, OUT / "gpt2_zone_points.gpt2", OUT / "table_use_block_crc.gpzt")
        seed("zones_start", listed, OUT / "gpt2_zone_points.gpt2", OUT / "table_of_gpt2_zone_points.gpzt", how=2)
        lies = bytearray((OUT / "sidecar_timed.gpri").read_bytes())
        for bins in 0, 64, 192:  # a point in the next bin of time in each histogram: no reader can see that (docs/FORMAT.md §7.6). One question is about it.
            at = struct.unpack_from("<Q", lies, 64 + 2 * 24 + 8)[0] + 8 * bins
            here, there = struct.unpack_from("<2Q", lies, at)
            struct.pack_into("<2Q", lies, at, here - 1, there + 1)
        seed("histogram_lies", repair_sidecar(lies), OUT / "gpt2_timed_wm.gpt2", start=225)
        table = table_of("gpt2_zone_points")
        for name, other in ("cut_short", table[:-250]), ("longer", table + bytes(100)):  # than it says itself. The first question is about all points.
            (zone_dir / name).write_bytes(other)
            seed(f"zones_{name}", listed, OUT / "gpt2_zone_points.gpt2", zone_dir / name, start=8)
        for c in cases:
            if c["kind"] == "sidecar" and "parent" in c and "names" not in c and "tables" not in c and c.get("reader") in (None, "use"):
                seed(c["name"].removeprefix("sidecar_"), (OUT / c["file"]).read_bytes(), OUT / c["parent"])
                if c["name"] in ("sidecar_timed", "sidecar_dense"):
                    seed(c["name"].removeprefix("sidecar_") + "_plain", b"", OUT / c["parent"], how=1)
        two = man_dir / "two.gpsm"  # two segments and their rollup
        two.write_bytes(roll_bytes)
        named = format_ref.decode_manifest(roll_bytes)
        for name, how in ("manifest", 0), ("manifest_start", 2):
            seed(name, sidecar_of(two, 1, 1, 64), *(man_dir / e["filename"] for e in [*named["entries"], named["rollup"]]), how=how)
        for name in "ok", "segment_ok", "step_of_one_ok":  # files that know their points' seconds
            seed(f"seconds_{name.removesuffix('_ok')}", sidecar_of(OUT / f"gpt2_seconds_{name}.gpt2", 1, 1, 64), OUT / f"gpt2_seconds_{name}.gpt2")
        for name in "ok", "both_ok", "eight_ok":  # and points with values
            seed(f"values_{name}", sidecar_of(OUT / f"gpt2_values_{name}.gpt2", 1, 1, 64), OUT / f"gpt2_values_{name}.gpt2")
        seed("values_plain", b"", OUT / "gpt2_values_both_ok.gpt2", how=1)

        # Files with values as seeds for tests/fuzz/fuzz_gpt2.c, too, behind 16 bytes that choose its questions.
        rng = random.Random("gpstiles step 50: seeds")
        many = rows_with_values(5000, 300, 5 * 3600)
        one_kind = [(*row[:4], "Cargo", row[5]) for row in many[:900]]
        files = {name: (OUT / f"gpt2_values_{name}.gpt2").read_bytes() for name in ("ok", "both_ok", "eight_ok", "large_ok", "same_ok")}
        files |= {"one_name": rows_gpt2("one_kind", one_kind, three), "two_blocks": rows_gpt2("many", many, three), "two_blocks_by_time": rows_gpt2("many_t", many[:4200], three, "--time-step", "1800", "--by-time", "--seconds")}
        for name, data in files.items():
            for turn in range(2):
                (ROOT / "tests/fuzz/corpus/gpt2" / f"seed_values_{name}_{turn}.bin").write_bytes(bytes([0, 5 + 4 * turn, turn]) + rng.randbytes(13) + data)
        # And files with tracks.
        files = {name: (OUT / f"gpt2_tracks_{name}_ok.gpt2").read_bytes() for name in ("and_by_time", "510_names", "without_a_name", "longest")}
        files |= {"two_blocks": rows_gpt2("tracked", many, three, "--tracks", "kind"), "two_blocks_by_time": rows_gpt2("tracked_t", many[:4200], three[2:4], "--time-step", "1800", "--by-time", "--tracks", "kind")}
        for name, data in files.items():
            assert len(data) <= 131072, name  # as much as the target reads
            for turn in range(2):
                (ROOT / "tests/fuzz/corpus/gpt2" / f"seed_tracks_{name}_{turn}.bin").write_bytes(bytes([0, 3 + 5 * turn, turn]) + rng.randbytes(13) + data)

    (OUT / "manifest.json").write_text(json.dumps({"cases": cases}, indent=2) + "\n", encoding="utf-8")
    print(f"gen_golden_format: wrote {len(cases)} vectors to {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

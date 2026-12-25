#!/usr/bin/env python3
"""gen_golden_format.py: deterministic generator for tests/golden/format/ (Step 32).
Builds valid .pts/.gpt/.gpt2 fixtures using build/gpstiles and applies single-defect
mutations (recomputing outer CRCs where needed so each negative vector reaches its
exact target validation check, never failing on an accidental earlier CRC check).
"""
import importlib.util
import json
import pathlib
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
        self.mani, root, self.hist, _ = (bytearray(side[off : off + size]) for off, size in (struct.unpack_from("<QQ", side, 72 + 24 * i) for i in range(4)))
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

        begin, pages = 512 + len(self.mani) + len(root()) + len(self.hist), b""
        for t in sorted((t for t in tables if t.pages and not t.like), key=lambda t: t.off):
            t.off = begin + len(pages)
            pages += b"".join(t.pages)
        out, at = self.start.ljust(512, b"\0"), 512
        for i, (name, part) in enumerate(zip((b"MANI", b"ROOT", b"HIST", b"PAGE"), (self.mani, root(), self.hist, pages))):
            struct.pack_into("<4sIQQ", out, 64 + 24 * i, name, 0, at, len(part))
            out += part
            at += len(part)
        struct.pack_into("<Q", out, 48, len(out))
        return repair_sidecar_sections(out)


def repair_sidecar(buf: bytearray) -> bytes:
    """All checksums of a sidecar with one file, from the pages up to the header."""
    for _, at, off, size in sidecar_pages(buf):
        struct.pack_into("<I", buf, at, crc32(bytes(buf[off : off + size])))
    return repair_sidecar_sections(buf)


def repair_sidecar_sections(buf: bytearray) -> bytes:
    for i in range(4):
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

        b = bytearray(t0_bytes); struct.pack_into("<I", b, 8, 2); struct.pack_into("<I", b, 24, crc32(bytes(b[:24])))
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

        # WM prefix1 discontinuity: corrupt line 0 prefix1 from 0 -> 1, repair chunk_crcs[0], wm_crc32, hdr_crc!
        b = bytearray(g2_wm_bytes)
        line0_off = wm_off + 192
        struct.pack_into("<Q", b, line0_off, 1)
        crcs_off = wm_off + 192 + 4 * 64
        struct.pack_into("<I", b, crcs_off, crc32(bytes(b[line0_off : line0_off + 64])))
        repair_gpt2_wm_meta_and_hdr(b)
        add("gpt2_bad_wm_prefix", "gpt2_bad_wm_prefix.gpt2", "gpt2", "err", bytes(b), error_match="prefix1 discontinuity")

        # ---- 5. Numerical .counts tiles (GPSCNT1: 6 positive C1-C6 + 11 negative N1-N11) ----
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

        b = bytearray(g2); struct.pack_into("<I", b, 20, 16 + 7); repair_gpt2_hdr_crc(b)
        bad("unknown_flag_bit4", bytes(b), "unknown .gpt2 flag bits")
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
        # "repeats": it can't see it, either, and a histogram of all points is wrong then (docs/FORMAT.md 7.5).
        def sidecar_of(path: pathlib.Path, *entries: int, histograms=lambda h: h) -> bytes:
            plain = make_site.sidecar
            make_site.sidecar = lambda parts, fp, count, size, manifest, hist: plain(parts, fp, count, size, manifest, histograms(hist), entries)
            try:  # small pages: small vectors with many of them
                return make_site.Dataset(str(BIN), path).sidecar
            finally:
                make_site.sidecar = plain

        parents = {}  # sidecar -> the data that it belongs to, and for a .gpsm {a name in it: that file here}

        def add_sidecar(name: str, path: pathlib.Path, *entries: int, **extra) -> bytes:
            side = sidecar_of(path, *entries)
            if "parent" in extra:
                parents[side] = {k: extra[k] for k in ("parent", "names") if k in extra}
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
        bad_sidecar("n08_five_sections", "sections", "open", timed, (56, struct.pack("<I", 5)))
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

        # The same as seeds for tests/fuzz/fuzz_sidecar.c, each with its files.
        seeds = ROOT / "tests" / "fuzz" / "corpus" / "sidecar"
        seeds.mkdir(parents=True, exist_ok=True)

        def seed(name: str, side: bytes, *files: pathlib.Path, plain: int = 0) -> None:
            data = [side, *(f.read_bytes() for f in files)]
            sizes = [len(d) for d in data] + [0] * (4 - len(data))
            (seeds / f"seed_{name}.bin").write_bytes(struct.pack("<4IQB7x", *sizes, len(name), plain) + b"".join(data))

        for c in cases:
            if c["kind"] == "sidecar" and "parent" in c and "names" not in c and c.get("reader") in (None, "use"):
                seed(c["name"].removeprefix("sidecar_"), (OUT / c["file"]).read_bytes(), OUT / c["parent"])
                if c["name"] in ("sidecar_timed", "sidecar_dense"):
                    seed(c["name"].removeprefix("sidecar_") + "_plain", b"", OUT / c["parent"], plain=1)
        two = man_dir / "two.gpsm"  # two segments and their rollup
        two.write_bytes(roll_bytes)
        named = format_ref.decode_manifest(roll_bytes)
        seed("manifest", sidecar_of(two, 1, 1, 64), *(man_dir / e["filename"] for e in [*named["entries"], named["rollup"]]))

    (OUT / "manifest.json").write_text(json.dumps({"cases": cases}, indent=2) + "\n", encoding="utf-8")
    print(f"gen_golden_format: wrote {len(cases)} vectors to {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

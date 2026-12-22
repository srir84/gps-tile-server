#!/usr/bin/env python3
"""gen_golden_format.py: deterministic generator for tests/golden/format/ (Step 32).
Builds valid .pts/.gpt/.gpt2 fixtures using build/gpstiles and applies single-defect
mutations (recomputing outer CRCs where needed so each negative vector reaches its
exact target validation check, never failing on an accidental earlier CRC check).
"""
import json
import pathlib
import struct
import subprocess
import tempfile
import zlib

import format_ref

ROOT = pathlib.Path(__file__).resolve().parents[1]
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

        # ---- 5. Numerical .counts tiles (GPSCNT1: 6 positive C1-C6 + 10 negative N1-N10) ----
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

        # N1-N10: single-defect negative GPSCNT1 vectors (outer CRCs repaired to reach exact target check!)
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

        b = bytearray(g2); struct.pack_into("<I", b, 20, 15); repair_gpt2_hdr_crc(b)
        bad("unknown_flag_bit3", bytes(b), "unknown .gpt2 flag bits")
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

    (OUT / "manifest.json").write_text(json.dumps({"cases": cases}, indent=2) + "\n", encoding="utf-8")
    print(f"gen_golden_format: wrote {len(cases)} vectors to {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

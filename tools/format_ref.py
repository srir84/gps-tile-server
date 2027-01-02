#!/usr/bin/env python3
"""format_ref.py: independent stdlib-only reference decoder and verifier for docs/FORMAT.md
(.pts untimed/timed/with values, .gpt v1, .gpt2 v2 including FOR-64, sparse pyramid, and GPSTWM1 WM, .counts, .gpsm, .gpri sidecars, .gpzone and .gpzt).
Compatible with Python 3.9+ (including macOS /usr/bin/python3).
Usage:
  python3 -I -B tools/format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2|counts|manifest|sidecar|zones|zone_table]
  python3 -I -B tools/format_ref.py test tests/golden/format
"""
import collections
import json
import pathlib
import re
import struct
import sys
import types
import zlib

IMPORT_TIME_MIN = -62135596800
IMPORT_TIME_MAX = 253402300799
PTS_TIMED_MAGIC = b"GPSTPTT\x00"
GPT_V1_MAGIC = b"GPSTILE\x00"
GPT2_MAGIC = b"GPSTILE2"
WM_MAGIC = b"GPSTWM1\x00"
COUNTS_MAGIC = b"GPSCNT1\x00"
MANIFEST_MAGIC = b"GPSMAN1\x00"
SIDECAR_MAGIC = b"GPSSIDE1"
ZONES_MAGIC = b"GPSZONE1"

VALID_KINDS = ("auto", "pts", "pts_timed", "pts_untimed", "gpt", "gpt2", "counts", "manifest", "sidecar", "zones", "zone_table")


class FormatError(ValueError):
    """Raised when a binary artifact violates docs/FORMAT.md."""


if hasattr(int, "bit_count"):
    def popcount64(x: int) -> int:
        return x.bit_count()
else:
    def popcount64(x: int) -> int:
        return bin(x).count("1")


def u32_crc(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def squeeze(code: int) -> int:
    b = code & 0x5555555555555555
    b = (b | (b >> 1)) & 0x3333333333333333
    b = (b | (b >> 2)) & 0x0F0F0F0F0F0F0F0F
    b = (b | (b >> 4)) & 0x00FF00FF00FF00FF
    b = (b | (b >> 8)) & 0x0000FFFF0000FFFF
    b = (b | (b >> 16)) & 0x00000000FFFFFFFF
    return b


def split_xy(code: int):
    return squeeze(code), squeeze(code >> 1)


def bucket_of_rank(hist, rank: int) -> int:
    seen = 0
    for b in range(65535):
        seen += hist[b]
        if seen > rank:
            return b
    return 65535


def compute_view_box(count: int, hx, hy, div: int):
    if count == 0:
        return (0, 0, 0, 0)
    cut = count // div
    vx0 = bucket_of_rank(hx, cut) << 16
    vy0 = bucket_of_rank(hy, cut) << 16
    vx1 = (bucket_of_rank(hx, count - 1 - cut) << 16) | 0xFFFF
    vy1 = (bucket_of_rank(hy, count - 1 - cut) << 16) | 0xFFFF
    return (vx0, vy0, vx1, vy1)


def check_stats_basic(count: int, bounds, view_box, max_px):
    min_x, min_y, max_x, max_y = bounds
    vmin_x, vmin_y, vmax_x, vmax_y = view_box
    if count == 0:
        if any(v != 0 for v in bounds) or any(v != 0 for v in view_box) or any(v != 0 for v in max_px):
            raise FormatError("non-zero stats for empty dataset")
        return
    if min_x > max_x or min_y > max_y or vmin_x > vmax_x or vmin_y > vmax_y:
        raise FormatError("inverted bounds or view_box")
    for z in range(25):
        if max_px[z] == 0 or max_px[z] > count:
            raise FormatError(f"max_pixel_count[{z}] out of range")
        if z > 0 and max_px[z] > max_px[z - 1]:
            raise FormatError(f"max_pixel_count[{z}] grew above zoom {z - 1}")


def check_stats_exact(codes, bounds, view_box, max_px, allow_legacy_1pct: bool):
    n = len(codes)
    if n == 0:
        return
    min_x = 0xFFFFFFFF
    min_y = 0xFFFFFFFF
    max_x = 0
    max_y = 0
    hx = [0] * 65536
    hy = [0] * 65536
    cur_pix = [-1] * 25
    cur_same = [0] * 25
    best_px = [0] * 25

    for c in codes:
        x = squeeze(c)
        y = squeeze(c >> 1)
        if x < min_x:
            min_x = x
        if x > max_x:
            max_x = x
        if y < min_y:
            min_y = y
        if y > max_y:
            max_y = y
        hx[x >> 16] += 1
        hy[y >> 16] += 1
        for z in range(25):
            pix = c >> (48 - 2 * z)
            if pix == cur_pix[z]:
                s = cur_same[z] + 1
            else:
                cur_pix[z] = pix
                s = 1
            cur_same[z] = s
            if s > best_px[z]:
                best_px[z] = s

    if (min_x, min_y, max_x, max_y) != tuple(bounds):
        raise FormatError("header bounds disagree with decoded points")
    for z in range(25):
        if best_px[z] != max_px[z]:
            raise FormatError(f"header max_pixel_count[{z}]={max_px[z]} disagrees with points ({best_px[z]})")
    vb5 = compute_view_box(n, hx, hy, 20)
    if tuple(view_box) != vb5:
        if allow_legacy_1pct:
            vb1 = compute_view_box(n, hx, hy, 100)
            if tuple(view_box) == vb1:
                return
        raise FormatError(f"header view_box {tuple(view_box)} disagrees with points ({vb5})")


def _decode_pts_timed(data: bytes) -> dict:
    nbytes = len(data)
    if nbytes < 36:
        raise FormatError("timed .pts shorter than 36-byte header")
    if data[:8] != PTS_TIMED_MAGIC:
        raise FormatError("bad timed .pts magic")
    ver, rec_sz, count, crc, res = struct.unpack_from("<IIQIQ", data, 8)
    if ver != 1:
        raise FormatError(f"unsupported timed .pts version {ver}")
    if rec_sz != 16:
        raise FormatError(f"unsupported timed .pts record_size {rec_sz}")
    if res != 0:
        raise FormatError("non-zero reserved bytes in timed .pts header")
    if crc != u32_crc(data[:24]):
        raise FormatError("timed .pts header CRC-32 mismatch")
    if nbytes != 36 + 16 * count:
        raise FormatError("timed .pts count does not match file size")
    codes = []
    times = []
    for i in range(count):
        c, ts = struct.unpack_from("<Qq", data, 36 + 16 * i)
        if ts < IMPORT_TIME_MIN or ts > IMPORT_TIME_MAX:
            raise FormatError(f"timed .pts timestamp {ts} out of range at record {i}")
        codes.append(c)
        times.append(ts)
    return {"format": "pts_timed", "count": count, "codes": codes, "times": times}


def _decode_pts_values(data: bytes) -> dict:
    """Version 2: each point also has values."""
    if len(data) < 60:
        raise FormatError(".pts with values shorter than 60-byte header")
    if data[:8] != PTS_TIMED_MAGIC:
        raise FormatError("bad timed .pts magic")
    if struct.unpack_from("<I", data, 56)[0] != u32_crc(data[:56]):
        raise FormatError(".pts with values: header CRC-32 mismatch")
    version, record, count, first, last, size, zero = struct.unpack_from("<IIQqqQQ", data, 8)
    if version != 2 or record != 24:
        raise FormatError(f"unsupported .pts version {version} with records of {record} bytes")
    if zero:
        raise FormatError("non-zero reserved bytes in the header of a .pts with values")
    if len(data) != 60 + 24 * count + size:
        raise FormatError(".pts with values: count and list don't match the file's size")
    raw = data[60 + 24 * count :]
    columns = decode_columns(raw, sorted_names=False)
    if u32_crc(raw[4:]) != struct.unpack_from("<I", raw)[0]:
        raise FormatError(".pts with values: the list of columns has a CRC-32 mismatch")
    points = [struct.unpack_from("<QqQ", data, 60 + 24 * i) for i in range(count)]
    times = [t for _, t, _ in points]
    if (first, last) != ((min(times), max(times)) if points else (0, 0)) or not IMPORT_TIME_MIN <= first <= last <= IMPORT_TIME_MAX:
        raise FormatError(".pts with values: the header's first and last time aren't those of the points, or can't be")
    values = [split_values(v, columns) for _, _, v in points]
    return {"format": "pts_values", "count": count, "codes": [c for c, _, _ in points], "times": times, "columns": columns, "values": values}


def _decode_pts_untimed(data: bytes) -> dict:
    nbytes = len(data)
    if nbytes % 8 != 0:
        raise FormatError("untimed .pts size is not a multiple of 8")
    count = nbytes // 8
    codes = list(struct.unpack(f"<{count}Q", data)) if count else []
    return {"format": "pts_untimed", "count": count, "codes": codes}


def _valid_timed_pts_header(data: bytes):
    if len(data) < 36 or data[:8] != PTS_TIMED_MAGIC:
        return None
    ver, rec_sz, count, crc, res = struct.unpack_from("<IIQIQ", data, 8)
    if ver == 1 and rec_sz == 16 and res == 0 and crc == u32_crc(data[:24]):
        return count
    return None


def decode_pts(data: bytes, force_kind: str = "pts") -> dict:
    if force_kind == "pts_timed":
        return _decode_pts_values(data) if data[8:12] == b"\2\0\0\0" else _decode_pts_timed(data)
    if force_kind == "pts_untimed":
        return _decode_pts_untimed(data)
    # Regular-file disambiguation matching docs/FORMAT.md §2.2 and src/main.c:cmd_build:
    # untimed .pts is always 8*N (len % 8 == 0); timed .pts is always 36 + 16*N or, with values, 60 + 24*N + 8*L (len % 8 == 4).
    nbytes = len(data)
    if nbytes % 8 == 0:
        return _decode_pts_untimed(data)
    if nbytes % 8 == 4 and nbytes >= 36:
        return decode_pts(data, "pts_timed")
    raise FormatError(".pts length is neither 8*N (untimed) nor valid 36+16*N (timed)")


def decode_gpt_v1(data: bytes) -> dict:
    if len(data) < 256:
        raise FormatError(".gpt shorter than 256 bytes")
    if data[:8] != GPT_V1_MAGIC:
        raise FormatError("bad .gpt v1 magic")
    ver, hdr_sz, count = struct.unpack_from("<IIQ", data, 8)
    if ver != 1:
        raise FormatError(f"unsupported .gpt version {ver}")
    if hdr_sz != 256:
        raise FormatError(f"bad .gpt header_size {hdr_sz}")
    if len(data) != 256 + 8 * count:
        raise FormatError(".gpt file length mismatch")
    bounds = struct.unpack_from("<4I", data, 24)
    max_px = struct.unpack_from("<25Q", data, 40)
    view_box = struct.unpack_from("<4I", data, 240)
    check_stats_basic(count, bounds, view_box, max_px)
    codes = list(struct.unpack_from(f"<{count}Q", data, 256)) if count else []
    for i in range(1, count):
        if codes[i] < codes[i - 1]:
            raise FormatError(f".gpt codes not sorted at index {i}")
    check_stats_exact(codes, bounds, view_box, max_px, allow_legacy_1pct=True)
    return {
        "format": "gpt_v1",
        "count": count,
        "bounds": list(bounds),
        "view_box": list(view_box),
        "max_pixel_count": list(max_px),
        "codes": codes,
    }


def decode_for64_super(sb: bytes, n: int) -> list:
    if not (1 <= n <= 4096):
        raise FormatError("invalid FOR-64 superblock key count")
    nsb = (n + 63) // 64
    if len(sb) < 2 * nsb:
        raise FormatError("superblock shorter than rel_offs table")
    rel_offs = struct.unpack_from(f"<{nsb}H", sb, 0)
    if rel_offs[0] != 2 * nsb:
        raise FormatError("bad rel_offs[0] in FOR-64 superblock")
    out = []
    prev_last = 0
    for s in range(nsb):
        off = rel_offs[s]
        nxt = rel_offs[s + 1] if s + 1 < nsb else len(sb)
        if nxt < off or nxt > len(sb):
            raise FormatError("non-monotonic or out-of-bounds rel_offs")
        sub = sb[off:nxt]
        m = min(64, n - 64 * s)
        if len(sub) < 9:
            raise FormatError("FOR-64 sub-block shorter than 9 bytes")
        base, bw = struct.unpack_from("<QB", sub, 0)
        if bw > 64:
            raise FormatError(f"invalid FOR-64 bit width {bw}")
        if s > 0 and base < prev_last:
            raise FormatError("FOR-64 sub-block base decreased")
        payload_bytes = ((m - 1) * bw + 7) // 8 if (m > 1 and bw > 0) else 0
        if len(sub) != 9 + payload_bytes:
            raise FormatError("FOR-64 sub-block byte length mismatch")
        packed = sub[9:]
        used_bits = (m - 1) * bw
        rem_bits = used_bits % 8
        if rem_bits != 0 and (packed[-1] >> rem_bits) != 0:
            raise FormatError("non-zero trailing padding bits in FOR-64 sub-block")
        packed_int = int.from_bytes(packed, "little") if packed else 0
        mask = (1 << bw) - 1 if bw > 0 else 0
        out.append(base)
        prev_d = 0
        max_d = 0
        for j in range(m - 1):
            d = (packed_int >> (j * bw)) & mask if bw > 0 else 0
            if d < prev_d:
                raise FormatError("FOR-64 deltas not non-decreasing")
            if base + d > 0xFFFFFFFFFFFFFFFF:
                raise FormatError("FOR-64 base + delta uint64 overflow")
            out.append(base + d)
            prev_d = d
            if d > max_d:
                max_d = d
        need_bw = max_d.bit_length()
        if bw != need_bw:
            raise FormatError(f"non-canonical FOR-64 bit width {bw} (minimal {need_bw})")
        prev_last = base + max_d
    return out


def decode_pyramid_blob(blob: bytes, expected_points: int, max_px_z: int) -> dict:
    """Returns dict {cell_index: count} for all non-zero pixels after full canonical check."""
    nz = {}
    pos = 0
    cell = 0
    total = 0
    prev_was_zrun = False
    blen = len(blob)
    if blen == 0 or blen > 655360:
        raise FormatError("pyramid blob length out of bounds")
    while pos < blen:
        val = 0
        shift = 0
        start = pos
        while True:
            if pos >= blen or (pos - start) >= 10:
                raise FormatError("truncated or overlong LEB128 in pyramid blob")
            b = blob[pos]
            pos += 1
            if (pos - start) == 10 and b > 1:
                raise FormatError("10-byte LEB128 overflow in pyramid blob")
            val |= (b & 0x7F) << shift
            if (b & 0x80) == 0:
                if (pos - start) > 1 and b == 0:
                    raise FormatError("non-canonical LEB128 trailing zero byte")
                break
            shift += 7
        if val == 0:
            raise FormatError("forbidden zero token in pyramid blob")
        if val & 1:
            zrun = val >> 1
            if zrun == 0 or prev_was_zrun or cell + zrun > 65536:
                raise FormatError("invalid or adjacent zero-run token in pyramid blob")
            cell += zrun
            prev_was_zrun = True
        else:
            cnt = val >> 1
            if cnt == 0 or cell >= 65536 or cnt > max_px_z:
                raise FormatError("invalid count token in pyramid blob")
            nz[cell] = cnt
            cell += 1
            total += cnt
            prev_was_zrun = False
    if cell != 65536 or total != expected_points:
        raise FormatError(f"pyramid blob cell/point mismatch (cells={cell}, total={total}, want={expected_points})")
    return nz


def _wm_rank1(lv_lines, pos: int) -> int:
    li = pos // 448
    off = pos % 448
    p1, ws = lv_lines[li]
    wi = off >> 6
    bi = off & 63
    r = p1
    for k in range(wi):
        r += popcount64(ws[k])
    if bi:
        r += popcount64(ws[wi] & ((1 << bi) - 1))
    return r


def decode_wm_header(section: bytes, n: int, hdr_t_epoch: int, hdr_t_step: int, hdr_wm_bits: int):
    """The 192 bytes before the time index's lines, and what can be checked with them and the file's header."""
    if len(section) < 192:
        raise FormatError("WM section shorter than 192 bytes")
    if section[:8] != WM_MAGIC:
        raise FormatError("bad WM magic")
    line_bits, chunk_lines, wm_n, lpl, t_min, t_max, max_bucket = struct.unpack_from("<IIQQqqI", section, 8)
    if line_bits != 448 or chunk_lines != 64:
        raise FormatError("invalid WM line_bits or chunk_lines")
    if wm_n != n or n == 0:
        raise FormatError("WM point count mismatch")
    if lpl != (n // 448) + 1:
        raise FormatError("WM lines_per_level mismatch")
    if t_min != hdr_t_epoch or not (IMPORT_TIME_MIN <= t_min <= t_max <= IMPORT_TIME_MAX):
        raise FormatError("WM t_min/t_max invalid")
    want_max_bucket = (t_max - hdr_t_epoch) // hdr_t_step
    min_bits = max(1, max_bucket.bit_length())
    if want_max_bucket > 65535 or max_bucket != want_max_bucket or max_bucket >= (1 << hdr_wm_bits) or hdr_wm_bits != min_bits:
        raise FormatError(
            f"WM max_bucket/wm_bits inconsistent (max_bucket={max_bucket}, want={want_max_bucket}, wm_bits={hdr_wm_bits}, minimal={min_bits})"
        )
    if section[52:64] != b"\x00" * 12:
        raise FormatError("non-zero reserved bytes in WM header")
    zeros = list(struct.unpack_from("<16Q", section, 64))
    for lv in range(16):
        if lv < hdr_wm_bits:
            if zeros[lv] > n:
                raise FormatError("WM zeros[lv] > n")
        elif zeros[lv] != 0:
            raise FormatError("non-zero unused WM zeros entry")
    return t_min, t_max, max_bucket, zeros


TIMES_MOST = 100_000  # points: the times of more would take minutes here


def decode_wm(
    section: bytes,
    n: int,
    hdr_t_epoch: int,
    hdr_t_step: int,
    hdr_wm_bits: int,
    hdr_wm_crc32: int,
    min_bucket: int = 0,
) -> dict:
    t_min, t_max, max_bucket, zeros = decode_wm_header(section, n, hdr_t_epoch, hdr_t_step, hdr_wm_bits)
    lpl = n // 448 + 1
    cpl = (lpl + 63) // 64
    lines_bytes = hdr_wm_bits * lpl * 64
    crcs_bytes = hdr_wm_bits * cpl * 4
    ones_bytes = hdr_wm_bits * cpl * 2
    if len(section) != 192 + lines_bytes + crcs_bytes + ones_bytes:
        raise FormatError("WM section byte length mismatch")

    crcs_off = 192 + lines_bytes
    ones_off = crcs_off + crcs_bytes
    meta_crc = zlib.crc32(section[:192], 0)
    meta_crc = zlib.crc32(section[crcs_off:ones_off], meta_crc)
    meta_crc = zlib.crc32(section[ones_off:], meta_crc) & 0xFFFFFFFF
    if meta_crc != hdr_wm_crc32:
        raise FormatError("WM metadata CRC-32 mismatch")

    chunk_crcs = struct.unpack_from(f"<{hdr_wm_bits * cpl}I", section, crcs_off)
    chunk_ones = struct.unpack_from(f"<{hdr_wm_bits * cpl}H", section, ones_off)

    if min_bucket > max_bucket:
        raise FormatError(f"WM min_bucket={min_bucket} exceeds max_bucket={max_bucket}")
    levels = []
    a0, b0 = 0, n
    am, bm = 0, n
    for lv in range(hdr_wm_bits):
        lv_off = 192 + lv * lpl * 64
        lv_lines = []
        running_ones = 0
        for ci in range(cpl):
            li0 = ci * 64
            cnt_l = min(64, lpl - li0)
            c_start = lv_off + li0 * 64
            c_end = c_start + cnt_l * 64
            chunk = section[c_start:c_end]
            if u32_crc(chunk) != chunk_crcs[lv * cpl + ci]:
                raise FormatError(f"WM chunk CRC-32 mismatch at level={lv} chunk={ci}")
            ch_ones = 0
            for j in range(cnt_l):
                li = li0 + j
                p1, w0, w1, w2, w3, w4, w5, w6 = struct.unpack_from("<8Q", chunk, j * 64)
                if p1 != running_ones:
                    raise FormatError(f"WM prefix1 discontinuity at level={lv} line={li}")
                ws = (w0, w1, w2, w3, w4, w5, w6)
                if li == lpl - 1:
                    valid_bits = n - li * 448
                    for wk in range(7):
                        lo_b = wk * 64
                        if lo_b >= valid_bits:
                            if ws[wk] != 0:
                                raise FormatError("non-zero WM tail padding word")
                        elif lo_b + 64 > valid_bits:
                            keep = valid_bits - lo_b
                            if (ws[wk] >> keep) != 0:
                                raise FormatError("non-zero WM tail padding bits")
                pc = (
                    popcount64(w0)
                    + popcount64(w1)
                    + popcount64(w2)
                    + popcount64(w3)
                    + popcount64(w4)
                    + popcount64(w5)
                    + popcount64(w6)
                )
                running_ones += pc
                ch_ones += pc
                lv_lines.append((p1, ws))
            if ch_ones != chunk_ones[lv * cpl + ci]:
                raise FormatError(f"WM chunk_ones mismatch at level={lv} chunk={ci}")
        if running_ones != n - zeros[lv]:
            raise FormatError(f"WM total ones mismatch at level={lv}")

        # Exact bucket-domain & endpoint-presence check matching src/verify.c (O(1) per level).
        r1_a0 = _wm_rank1(lv_lines, a0)
        r1_b0 = _wm_rank1(lv_lines, b0)
        bit_0 = (min_bucket >> (hdr_wm_bits - 1 - lv)) & 1
        if bit_0 == 0:
            a0 -= r1_a0
            b0 -= r1_b0
        else:
            if (b0 - a0) != (r1_b0 - r1_a0):
                raise FormatError(f"WM contains bucket strictly below min_bucket={min_bucket} at level={lv}")
            a0 = zeros[lv] + r1_a0
            b0 = zeros[lv] + r1_b0

        r1_am = _wm_rank1(lv_lines, am)
        r1_bm = _wm_rank1(lv_lines, bm)
        bit_m = (max_bucket >> (hdr_wm_bits - 1 - lv)) & 1
        if bit_m == 0:
            if r1_bm != r1_am:
                raise FormatError(f"WM contains bucket strictly above max_bucket={max_bucket} at level={lv}")
            am -= r1_am
            bm -= r1_bm
        else:
            am = zeros[lv] + r1_am
            bm = zeros[lv] + r1_bm
        levels.append(lv_lines)

    if b0 <= a0:
        raise FormatError(f"WM has 0 points in min_bucket={min_bucket} (contradicts t_min/t_data_min)")
    if bm <= am:
        raise FormatError(f"WM has 0 points in max_bucket={max_bucket} (contradicts t_max)")

    buckets = None
    if n <= TIMES_MOST:
        buckets = []
        for orig_pos in range(n):
            pos = orig_pos
            sym = 0
            for lv in range(hdr_wm_bits):
                li = pos // 448
                off = pos % 448
                p1, ws = levels[lv][li]
                wi = off >> 6
                bi = off & 63
                bit = (ws[wi] >> bi) & 1
                r1 = p1
                for k in range(wi):
                    r1 += popcount64(ws[k])
                if bi:
                    r1 += popcount64(ws[wi] & ((1 << bi) - 1))
                if bit:
                    sym = (sym << 1) | 1
                    pos = zeros[lv] + r1
                else:
                    sym = sym << 1
                    pos = pos - r1
            buckets.append(sym)

    return {
        "t_min": t_min,
        "t_max": t_max,
        "t_epoch": hdr_t_epoch,
        "t_step": hdr_t_step,
        "wm_bits": hdr_wm_bits,
        "max_bucket": max_bucket,
        "zeros": zeros[:hdr_wm_bits],
        "buckets": buckets,
    }


def _verify_pyramid_against_codes(codes, pidx_entries, data, pyr_off, dir_off, pyr_thresh, max_px):
    """Enforce root coverage, zoom-descending contiguity, completeness, and pixel-exactness vs superblocks."""
    n = len(codes)
    if not pidx_entries:
        if n >= pyr_thresh:
            raise FormatError("missing pyramid entries when count >= pyr_thresh")
        if pyr_off != dir_off:
            raise FormatError("non-empty pyramid data when pidx_count == 0")
        return

    # 1. Root coverage & zoom-descending exact contiguity across [pyr_off, dir_off)
    if pidx_entries[0][0] != 0 or pidx_entries[0][2] != n:
        raise FormatError("pidx[0] must be root tile 0/0/0 with tile_points == count")

    by_zoom = [[] for _ in range(25)]
    for tk, foff, tpts, clen, bcrc in pidx_entries:
        z = tk >> 48
        by_zoom[z].append((tk, foff, tpts, clen, bcrc))

    cursor = pyr_off
    for z in range(24, -1, -1):
        for tk, foff, tpts, clen, bcrc in by_zoom[z]:
            if foff != cursor or clen > dir_off - cursor:
                raise FormatError(f"pyramid blob gap or overlap at zoom {z} tile_key={tk} (off={foff}, want={cursor})")
            cursor += clen
    if cursor != dir_off:
        raise FormatError(f"pyramid blobs end at {cursor}, expected dir_off={dir_off}")

    # 2. Decode every blob and verify CRC + canonical LEB128/RLE
    decoded_by_tk = {}
    for tk, foff, tpts, clen, bcrc in pidx_entries:
        z = tk >> 48
        blob = data[foff : foff + clen]
        if u32_crc(blob) != bcrc:
            raise FormatError(f"pyramid blob CRC-32 mismatch for tile_key={tk}")
        decoded_by_tk[tk] = (tpts, decode_pyramid_blob(blob, tpts, max_px[z]))

    # 3. Single lockstep pass per zoom over sorted codes: verify completeness & exact pixel counts!
    matched = 0
    for z in range(25):
        tile_shift = 64 - 2 * z
        cell_shift = 48 - 2 * z
        i = 0
        while i < n:
            pref = codes[i] >> tile_shift if tile_shift < 64 else 0
            j = i + 1
            while j < n and (codes[j] >> tile_shift if tile_shift < 64 else 0) == pref:
                j += 1
            cnt = j - i
            tk = (z << 48) | pref
            if cnt >= pyr_thresh:
                if tk not in decoded_by_tk:
                    raise FormatError(f"missing dense pyramid tile_key={tk} (points={cnt} >= {pyr_thresh})")
                exp_pts, blob_nz = decoded_by_tk[tk]
                if exp_pts != cnt:
                    raise FormatError(f"pyramid tile_points mismatch for tile_key={tk} (pidx={exp_pts}, actual={cnt})")
                want_nz = {}
                for k in range(i, j):
                    cell = (codes[k] >> cell_shift) & 0xFFFF
                    want_nz[cell] = want_nz.get(cell, 0) + 1
                if blob_nz != want_nz:
                    raise FormatError(f"pyramid pixel counts disagree with superblocks for tile_key={tk}")
                matched += 1
            elif tk in decoded_by_tk:
                raise FormatError(f"spurious pyramid tile_key={tk} with {cnt} < pyr_thresh")
            i = j

    if matched != len(pidx_entries):
        raise FormatError(f"spurious pyramid entries not present in point data ({matched} vs {len(pidx_entries)})")


def local_time_base(first: int, last: int) -> tuple:
    """FORMAT.md 4.6: (wm_bits, base) for data in the slot's buckets first..last."""
    for bits in range(1, 17):
        base = first - first % 2 ** (bits - 1)
        if last - base < 2 ** bits:
            return bits, base
    raise FormatError(f"no local time base for buckets {first}..{last}")


def _mix64(x: int) -> int:
    x ^= x >> 30
    x = x * 0xBF58476D1CE4E5B9 & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 27
    x = x * 0x94D049BB133111EB & 0xFFFFFFFFFFFFFFFF
    return x ^ x >> 31


def _hash_words(words, a: int, b: int):
    """The two halves of a fingerprint (docs/FORMAT.md 4.7) after some 64-bit words."""
    for v in words:
        a = _mix64(a ^ v)
        b = _mix64(b + v + 0x9E3779B97F4A7C15 & 0xFFFFFFFFFFFFFFFF)
    return a, b


def _end_hash(a: int, b: int):
    return _mix64(a ^ b >> 13), _mix64(b ^ (a << 7 & 0xFFFFFFFFFFFFFFFF))


def gpt2_fingerprint(head: bytes, first_keys, block_offs, block_crcs, pidx: bytes, time_head: bytes, chunk_crcs, chunk_ones):
    words = [*struct.unpack("<64Q", head), len(first_keys)]
    for key, crc, a, b in zip(first_keys, block_crcs, block_offs, block_offs[1:]):
        words += (key, crc << 32 | b - a)
    words.append(len(pidx) // 32)
    for key, _, _, size, crc in struct.iter_unpack("<QQQII", pidx):
        words += (key, crc << 32 | size)
    if not time_head:
        return _end_hash(*_hash_words([*words, 0], 0xCBF29CE484222325, 0x243F6A8885A308D3))
    count, epoch, step, bits = struct.unpack_from("<Q", head, 24)[0], *struct.unpack_from("<QI4xI", head, 360)
    times = [count, epoch, step, bits, struct.unpack_from("<I", time_head, 48)[0], *struct.unpack_from(f"<{bits}Q", time_head, 64)]
    times += [crc << 32 | ones for crc, ones in zip(chunk_crcs, chunk_ones)]
    times = _hash_words(times, 0x517CC1B727220A95, 0x9E3779B97F4A7C15)
    return _end_hash(*_hash_words([*words, 1, *times], 0xCBF29CE484222325, 0x243F6A8885A308D3))


def manifest_fingerprint(data: bytes, seg_count: int, entries: int):
    words = [*struct.unpack_from("<64Q", data), seg_count]
    for i in range(entries):
        e = struct.unpack_from("<8Q", data, 512 + 128 * i)
        words += (e[0], *e[2:])  # all but t_epoch
    return _end_hash(*_hash_words(words, 0x736F6D6570736575, 0x646F72616E646F6D))


def decode_gpt2_header(data: bytes, size: int) -> types.SimpleNamespace:
    """The first 512 bytes of a .gpt2 of `size` bytes, and what can be checked with them alone."""
    if len(data) < 512:
        raise FormatError(".gpt2 shorter than 512 bytes")
    if data[:8] != GPT2_MAGIC:
        raise FormatError("bad .gpt2 magic")
    ver, hdr_sz, hdr_crc, flags, count = struct.unpack_from("<IIIIQ", data, 8)
    if ver != 2:
        raise FormatError(f"unsupported .gpt2 version {ver}")
    if hdr_sz != 512:
        raise FormatError(f"bad .gpt2 header_size {hdr_sz}")
    hdr_zero = bytearray(data[:512])
    hdr_zero[16:20] = b"\x00\x00\x00\x00"
    if hdr_crc != u32_crc(bytes(hdr_zero)):
        raise FormatError(".gpt2 header CRC-32 mismatch")
    if (flags & ~31) != 0:
        raise FormatError(f"unknown .gpt2 flag bits {flags:#x}")
    has_wm = (flags & 1) != 0
    has_slot = (flags & 2) != 0
    has_local_base = (flags & 4) != 0
    if has_slot and not has_wm:
        raise FormatError("unknown .gpt2 flag combination: EPOCH_SLOT requires WM_TIME")
    if has_local_base and not has_slot:
        raise FormatError("unknown .gpt2 flag combination: LOCAL_WM_BASE requires EPOCH_SLOT")
    knows_seconds = (flags & 16) != 0
    if knows_seconds and not has_wm:
        raise FormatError("unknown .gpt2 flag combination: SECONDS requires WM_TIME")
    has_sections = (flags & 8) != 0
    if any(data[404 if has_slot else 380 : 408]) or any(data[504 if has_sections else 408 : 512]):
        raise FormatError("non-zero reserved bytes in .gpt2 header")

    bounds = struct.unpack_from("<4I", data, 32)
    view_box = struct.unpack_from("<4I", data, 48)
    max_px = struct.unpack_from("<25Q", data, 64)
    check_stats_basic(count, bounds, view_box, max_px)

    (
        sb_keys,
        sub_keys,
        pyr_thresh,
        block_count,
        pidx_count,
        sb_off,
        pyr_off,
        dir_off,
        pidx_off,
        file_size,
        dir_crc,
        pidx_crc,
        wm_off,
        wm_bytes,
        t_epoch,
        t_step,
        wm_crc,
        wm_bits,
    ) = struct.unpack_from("<IIQQQQQQQQIIQQqIII", data, 264)

    if sb_keys != 4096 or sub_keys != 64:
        raise FormatError("unsupported sb_keys/sub_keys")
    if not (4096 <= pyr_thresh <= 131072):
        raise FormatError(f"pyr_thresh {pyr_thresh} out of bounds")
    exp_blocks = (count + 4095) // 4096 if count > 0 else 0
    if block_count != exp_blocks:
        raise FormatError("block_count mismatch")
    max_pidx = (count // pyr_thresh) * 25
    if pidx_count > max_pidx:
        raise FormatError(f"pidx_count {pidx_count} exceeds max_pidx {max_pidx}")
    if (count < pyr_thresh and pidx_count != 0) or (count >= pyr_thresh and pidx_count == 0):
        raise FormatError("pidx_count inconsistent with count and pyr_thresh")
    if sb_off != 512 or file_size != size or file_size >= 1 << 63:
        raise FormatError("sb_off or file_size mismatch")
    if not (512 <= pyr_off <= dir_off <= pidx_off <= file_size):
        raise FormatError("section offsets out of order")
    if pidx_off != dir_off + 20 * block_count + 8:
        raise FormatError("directory byte length mismatch")
    pidx_end = pidx_off + 32 * pidx_count
    if pidx_end > file_size:
        raise FormatError("pyramid index past EOF")

    sections, before_wm, gaps = {}, pidx_end, []
    if has_sections:
        records = [data[408 + 24 * i : 432 + 24 * i] for i in range(4)]
        while records and not any(records[-1]):
            records.pop()
        if not records:
            raise FormatError("a list of sections without a section")
        for record in records:
            name, crc, off, length = struct.unpack("<4sIQQ", record)
            if not all(65 <= c <= 90 for c in name) or name in sections:
                raise FormatError(f"bad or repeated section name {name!r}")
            if off != (before_wm + 63) // 64 * 64 or length == 0 or off + length > file_size:
                raise FormatError(f"section {name.decode()} isn't right behind the part before it")
            gaps.append((before_wm, off, name.decode()))
            before_wm = off + length
            sections[name] = types.SimpleNamespace(crc=crc, off=off, end=before_wm)
        if (b"TORD" in sections or b"SECS" in sections or b"VALS" in sections) and not has_wm:
            raise FormatError("points by time, their seconds, or values in a file without times")
        if b"TRAK" in sections and not (knows_seconds and b"VALS" in sections):
            raise FormatError("tracks in a file without the points' seconds or values")

    if not has_wm:
        if any(v != 0 for v in (wm_off, wm_bytes, t_epoch, t_step, wm_crc, wm_bits)):
            raise FormatError("non-zero WM header fields without WM flag")
        if before_wm != file_size:
            raise FormatError("trailing bytes after pyramid index")
    else:
        if count == 0 or not (1 <= wm_bits <= 16) or t_step == 0:
            raise FormatError("invalid WM header parameters")
        if knows_seconds and t_step > 65536:
            raise FormatError("a time step of more than 65536 seconds, and the points' seconds")
        secs = sections.get(b"SECS")
        if (secs.end - secs.off if secs else 0) != (seconds_size(count, t_step) if knows_seconds else 0):
            raise FormatError("the section with the points' seconds has a wrong size, or is or isn't there against the flags")
        exp_wm_off = (before_wm + 63) & ~63
        gaps.append((before_wm, exp_wm_off, "WM"))
        if wm_off != exp_wm_off or wm_off + wm_bytes != file_size:
            raise FormatError("WM offset/size mismatch")
        lines = count // 448 + 1
        if wm_bytes != 192 + wm_bits * (64 * lines + 6 * ((lines + 63) // 64)):
            raise FormatError("WM section byte length mismatch")

    epoch_slot = None
    min_bucket = 0
    if has_slot:
        grid_anchor, slot_index, t_data_min = struct.unpack_from("<qqq", data, 380)
        if not (IMPORT_TIME_MIN <= grid_anchor <= IMPORT_TIME_MAX):
            raise FormatError("epoch-slot grid_anchor out of range")
        slot_start = grid_anchor + slot_index * 65536 * t_step
        if not (IMPORT_TIME_MIN <= slot_start <= IMPORT_TIME_MAX):
            raise FormatError("epoch-slot start out of range: t_epoch disagrees with grid_anchor/slot_index/t_step")
        if not has_local_base and slot_start != t_epoch:
            raise FormatError("epoch-slot t_epoch disagrees with grid_anchor/slot_index/t_step")
        if has_local_base and (t_epoch <= slot_start or (t_epoch - slot_start) % t_step != 0):
            raise FormatError("local time base isn't a later bucket of the epoch slot")
        if t_data_min < t_epoch or t_data_min > IMPORT_TIME_MAX:
            raise FormatError("epoch-slot t_data_min out of range")
        min_bucket = (t_data_min - t_epoch) // t_step
        if (t_data_min - slot_start) // t_step > 65535:
            raise FormatError("epoch-slot min_bucket exceeds 65535")
        epoch_slot = {
            "grid_anchor": grid_anchor,
            "slot_index": slot_index,
            "start": slot_start,
            "t_data_min": t_data_min,
            "min_bucket": min_bucket,
        }
    return types.SimpleNamespace(
        flags=flags, count=count, bounds=bounds, view_box=view_box, max_px=max_px, pyr_thresh=pyr_thresh, block_count=block_count,
        pidx_count=pidx_count, pyr_off=pyr_off, dir_off=dir_off, pidx_off=pidx_off, pidx_end=pidx_end, file_size=file_size, dir_crc=dir_crc,
        pidx_crc=pidx_crc, wm_off=wm_off, t_epoch=t_epoch, t_step=t_step, wm_crc=wm_crc, wm_bits=wm_bits, has_wm=has_wm,
        has_local_base=has_local_base, min_bucket=min_bucket, epoch_slot=epoch_slot, sections=sections, gaps=gaps, knows_seconds=knows_seconds)


def check_slot_times(h, t_max: int) -> None:
    """What a file with an epoch slot says about its times, against the last of them."""
    if h.epoch_slot is None:
        return
    if h.epoch_slot["t_data_min"] > t_max:
        raise FormatError("epoch-slot t_data_min exceeds WM t_max")
    if h.has_local_base:
        start = h.epoch_slot["start"]
        first, last = (h.epoch_slot["t_data_min"] - start) // h.t_step, (t_max - start) // h.t_step
        if last > 65535:
            raise FormatError("local time base: the last bucket lies outside the epoch slot")
        if (h.wm_bits, (h.t_epoch - start) // h.t_step) != local_time_base(first, last):
            raise FormatError(f"local time base isn't the one for buckets {first}..{last}")


def decode_gpt2(data: bytes) -> dict:
    h = decode_gpt2_header(data, len(data))
    flags, count, bounds, view_box, max_px, block_count, pidx_count = h.flags, h.count, h.bounds, h.view_box, h.max_px, h.block_count, h.pidx_count
    pyr_thresh, pyr_off, dir_off = h.pyr_thresh, h.pyr_off, h.dir_off
    for start, end, name in h.gaps:
        if any(data[start:end]):
            raise FormatError(f"non-zero alignment padding before {name}")

    # Directory validation
    dir_bytes = data[dir_off : h.pidx_off]
    if u32_crc(dir_bytes) != h.dir_crc:
        raise FormatError("directory CRC-32 mismatch")
    first_keys = struct.unpack_from(f"<{block_count}Q", dir_bytes, 0) if block_count else ()
    block_offs = struct.unpack_from(f"<{block_count + 1}Q", dir_bytes, 8 * block_count)
    block_crcs = struct.unpack_from(f"<{block_count}I", dir_bytes, 8 * (2 * block_count + 1)) if block_count else ()
    if block_offs[0] != 512 or block_offs[block_count] != pyr_off:
        raise FormatError("block_offs endpoints mismatch")

    codes = []
    prev_last = 0
    for b in range(block_count):
        bo0, bo1 = block_offs[b], block_offs[b + 1]
        if bo1 <= bo0 or bo1 > pyr_off:
            raise FormatError(f"invalid superblock offset at {b}")
        sb = data[bo0:bo1]
        if u32_crc(sb) != block_crcs[b]:
            raise FormatError(f"superblock {b} CRC-32 mismatch")
        bn = min(4096, count - 4096 * b)
        bkeys = decode_for64_super(sb, bn)
        if bkeys[0] != first_keys[b]:
            raise FormatError(f"superblock {b} first_key mismatch")
        if b > 0 and bkeys[0] < prev_last:
            raise FormatError(f"superblock {b} decreased across block boundary")
        prev_last = bkeys[-1]
        codes.extend(bkeys)

    check_stats_exact(codes, bounds, view_box, max_px, allow_legacy_1pct=False)

    # Pyramid index + blobs validation
    pidx_bytes = data[h.pidx_off : h.pidx_end]
    pidx_entries = []
    if pidx_count == 0:
        if h.pidx_crc != 0 or pyr_off != dir_off:
            raise FormatError("non-empty pyramid data when pidx_count == 0")
    else:
        if u32_crc(pidx_bytes) != h.pidx_crc:
            raise FormatError("pyramid index CRC-32 mismatch")
        prev_tk = -1
        for p in range(pidx_count):
            tk, foff, tpts, clen, bcrc = struct.unpack_from("<QQQII", pidx_bytes, 32 * p)
            if tk <= prev_tk:
                raise FormatError("pyramid index not strictly sorted")
            prev_tk = tk
            if (tk >> 53) != 0:
                raise FormatError(f"invalid tile_key upper bits in pidx[{p}]")
            z = tk >> 48
            pref = tk & ((1 << 48) - 1)
            if z > 24 or (z < 24 and (pref >> (2 * z)) != 0):
                raise FormatError(f"invalid zoom/prefix in pidx[{p}] (z={z}, pref={pref})")
            if tpts < pyr_thresh or tpts > count:
                raise FormatError("pyramid entry tile_points out of range")
            if clen == 0 or clen > 655360 or foff < pyr_off or foff + clen > dir_off:
                raise FormatError("pyramid blob out of bounds")
            pidx_entries.append((tk, foff, tpts, clen, bcrc))

    _verify_pyramid_against_codes(codes, pidx_entries, data, pyr_off, dir_off, pyr_thresh, max_px)

    wm_info, columns, values, tracks = None, None, None, None
    if h.has_wm:
        wm_info = decode_wm(data[h.wm_off :], count, h.t_epoch, h.t_step, h.wm_bits, h.wm_crc, min_bucket=h.min_bucket)
        times = wm_info["buckets"]  # None for more than 100,000 points: `gpstiles verify` checks their order too
        if b"SECS" in h.sections:
            wm_info["seconds"] = decode_seconds(data, h, times, wm_info["t_max"])
        elif times is not None:
            wm_info["seconds"] = [0] * count  # or it doesn't know them: wm_info["knows_seconds"]
        wm_info["knows_seconds"] = h.knows_seconds
        for i in range(1, count if times is not None else 1):
            if codes[i] == codes[i - 1] and (times[i], wm_info["seconds"][i]) < (times[i - 1], wm_info["seconds"][i - 1]):
                raise FormatError(f"points {i - 1} and {i} at one place are out of time order")
        check_slot_times(h, wm_info["t_max"])
        by_time = decode_by_time(data, h.sections[b"TORD"], codes, times, wm_info["max_bucket"]) if b"TORD" in h.sections else []
        if b"VALS" in h.sections:
            columns, values, again = decode_values(data, h, [min(4096, count - at) for at in range(0, count, 4096)], by_time)
            for i in range(1, count if times is not None else 1):
                if (codes[i], times[i], wm_info["seconds"][i]) == (codes[i - 1], times[i - 1], wm_info["seconds"][i - 1]) and values[i] < values[i - 1]:
                    raise FormatError(f"values: points {i - 1} and {i} are out of order")
            if by_time and times is not None and again != [values[i] for i in sorted(range(count), key=lambda i: times[i])]:
                raise FormatError("values: the points by time have others than by place")
            if b"TRAK" in h.sections:
                first = h.epoch_slot["t_data_min"] if h.epoch_slot else h.t_epoch
                points = None if times is None else [(h.t_epoch + b * h.t_step + s - first + 1, c, v) for b, s, c, v in zip(times, wm_info["seconds"], codes, values)]
                tracks = decode_tracks(data, h, columns, wm_info["t_max"] - first, points)

    return {
        "format": "gpt2",
        "flags": flags,
        "count": count,
        "bounds": list(bounds),
        "view_box": list(view_box),
        "max_pixel_count": list(max_px),
        "block_count": block_count,
        "pidx_count": pidx_count,
        "codes": codes,
        "wm": wm_info,
        "epoch_slot": h.epoch_slot,
        "sections": sorted(name.decode() for name in h.sections),
        "columns": columns,
        "values": values,
        "tracks": tracks,
        "times_read": wm_info is None or wm_info["buckets"] is not None,
        "times": [h.t_epoch + b * h.t_step + s for b, s in zip(wm_info["buckets"], wm_info["seconds"])] if wm_info and wm_info["buckets"] else None,
    }


def seconds_size(count: int, step: int) -> int:
    """The bytes of the section SECS."""
    chunks = 0 if step == 1 else -(-count // (4092 * 8 // (step - 1).bit_length()))
    if chunks > 1 << 32:
        raise FormatError("seconds: more than 2^32 chunks")
    return chunks * 4096


def decode_seconds(data: bytes, h, times, t_max: int):
    """The points' seconds within their time steps, by place; or None if `times` is (then only the chunks are checked here)."""
    section, width = h.sections[b"SECS"], (h.t_step - 1).bit_length()
    per_chunk = 4092 * 8 // width
    payload_crcs, lowest_first = b"", []
    for number, at in enumerate(range(section.off, section.end, 4096)):
        payload, (stored,) = data[at : at + 4092], struct.unpack_from("<I", data, at + 4092)
        if u32_crc(payload + struct.pack("<II", section.crc, number)) != stored:
            raise FormatError(f"seconds: chunk {number} CRC-32 mismatch")
        payload_crcs += struct.pack("<I", u32_crc(payload))
        bits = int.from_bytes(payload, "little")
        lowest_first += [bits >> (width * k) & ((1 << width) - 1) for k in range(per_chunk)]
        if bits >> (width * per_chunk):
            raise FormatError(f"seconds: chunk {number} has bits behind its last number")
    if u32_crc(payload_crcs) != section.crc:
        raise FormatError("seconds: the CRC-32 of all chunks isn't the record's")
    if any(lowest_first[h.count :]):
        raise FormatError("seconds: a number behind the last point's")
    if max(lowest_first) >= h.t_step:
        raise FormatError("seconds: one as large as the time step")
    if times is None:
        return None
    # The order of the time index's last level: the buckets by their numbers with the bits reversed, a bucket's points by place
    reverse = [int(format(b, f"0{h.wm_bits}b")[::-1], 2) for b in range(max(times) + 1)]
    seconds = [0] * h.count
    for i, second in zip(sorted(range(h.count), key=lambda i: reverse[times[i]]), lowest_first):
        seconds[i] = second
    all_times = [h.t_epoch + b * h.t_step + s for b, s in zip(times, seconds)]
    if min(all_times) != (h.epoch_slot["t_data_min"] if h.epoch_slot else h.t_epoch) or max(all_times) != t_max:
        raise FormatError("seconds: the first or last time isn't the header's")
    return seconds


def decode_columns(data: bytes, sorted_names: bool) -> list:
    """The list of columns (§4.10), all but its CRC-32."""
    if len(data) < 16:
        raise FormatError("values: no room for the list of columns")
    count, size, zero = struct.unpack_from("<III", data, 4)
    if not 1 <= count <= 8 or size != len(data) or size % 8 or not 16 + 64 * count <= size <= 1 << 24 or zero:
        raise FormatError("values: the head of the list of columns is wrong")
    at, columns = 16 + 64 * count, []
    for i in range(count):
        name, lowest, most, names, names_bytes, kind, decimals, zeros = struct.unpack_from("<32sqIIIBB10s", data, 16 + 64 * i)
        name = name.rstrip(b"\0")
        taken = {"lon", "lat", "time", "time_utc", "x", "y", "row", "geometry", *(c["name"] for c in columns)}
        if not re.fullmatch(rb"[a-z][a-z0-9_]*", name) or name.decode() in taken:
            raise FormatError(f"values: a wrong name, or one that another column has: {name!r}")
        numbers = kind == 1 and abs(lowest) <= 1 << 62 and most >= 1 and decimals <= 9 and names == names_bytes == 0
        category = kind == 2 and lowest == 1 and names <= most and 1 <= most <= 1048575 and decimals == 0
        if not (numbers or category) or any(zeros):
            raise FormatError(f"values: column {name.decode()} can't be what its record says")
        end, texts, room = at + names_bytes, [], data[: at + names_bytes]
        for _ in range(names):
            length, at = _leb128(room, at, "values: names")
            if not 1 <= length <= 200 or at + length > len(room):
                raise FormatError("values: a name is too long, or empty")
            texts.append(data[at : at + length])
            plain_text(texts[-1], "value's name")
            at += length
        if at != end:
            raise FormatError("values: the names don't fill their room")
        if sorted_names and any(b <= a for a, b in zip(texts, texts[1:])):
            raise FormatError("values: names out of order, or one twice")
        columns.append({"name": name.decode(), "kind": "names" if category else "numbers", "lowest": lowest, "most": most, "decimals": decimals,
                        "names": [t.decode() for t in texts]})
    if len(data) - at >= 8 or any(data[at:]):
        raise FormatError("values: more behind the last name than zeros up to a multiple of 8")
    if sum(c["most"].bit_length() for c in columns) > 64:
        raise FormatError("values: the columns together take more than 64 bits")
    return columns


def largest_number(column: dict) -> int:
    return len(column["names"]) if column["kind"] == "names" else column["most"]


def split_values(joined: int, columns: list) -> tuple:
    """A point's numbers, from the one that has them side by side: the first column's is the highest."""
    numbers = []
    for column in reversed(columns):
        width = column["most"].bit_length()
        numbers.insert(0, joined & (1 << width) - 1)
        joined >>= width
        if numbers[0] > largest_number(column):
            raise FormatError(f"values: a number that column {column['name']} doesn't have")
    if joined:
        raise FormatError("values: bits above those of the columns")
    return tuple(numbers)


def pack_values(numbers: list, category: bool) -> tuple:
    """A block of values: its entry in the page, and its bytes."""
    some = [x for x in numbers if x]
    least, most = min(some, default=0), max(some, default=0)
    total = sum({1 << (x - 1) % 64 for x in some}) if category else sum(some)
    block = b""
    if min(numbers) != max(numbers):
        base_bits, widths, bases, words = (most - least).bit_length(), b"", 0, b""
        for f, at in enumerate(range(0, len(numbers), 64)):
            frame = numbers[at : at + 64]
            base, mixed = min((x for x in frame if x), default=0), 0 in frame
            y = [x - base + mixed if x else 0 for x in frame]
            width = max(y).bit_length()
            widths += bytes([width + 128 * mixed])
            bases |= (base - least if base else 0) << base_bits * f
            for j in range(width):
                words += sum((v >> j & 1) << k for k, v in enumerate(y)).to_bytes(-(-len(frame) // 8), "little")
        block = widths + bases.to_bytes(-(-len(widths) * base_bits // 8), "little") + words
    return struct.pack("<HHIIIQ", len(block), len(numbers) - len(some), u32_crc(block), least, most, total), block


def unpack_values(block: bytes, n: int, least: int, most: int) -> list:
    """The `n` numbers of a block."""
    if not block:
        return [least] * n
    frames, base_bits = -(-n // 64), (most - least).bit_length()
    at = frames + -(-frames * base_bits // 8)
    bases, numbers = int.from_bytes(block[frames:at], "little"), []
    for f in range(frames):
        points = min(64, n - 64 * f)
        width, mixed, size = block[f] & 127, block[f] >> 7, -(-points // 8)
        if width > 32 or at + width * size > len(block):
            raise FormatError("values: a block is shorter than its frames")
        words = [int.from_bytes(block[at + size * j : at + size * (j + 1)], "little") for j in range(width)]
        base = least + (bases >> base_bits * f & (1 << base_bits) - 1)
        for k in range(points):
            y = sum((w >> k & 1) << j for j, w in enumerate(words))
            numbers.append(base + y - mixed if y or not mixed else 0)
        at += width * size
    if max(numbers) >= 1 << 32:
        raise FormatError("values: a number of more than 32 bits")
    if at != len(block):
        raise FormatError("values: a block is longer than its frames")
    return numbers


def decode_values(data: bytes, h, by_place: list, by_time: list) -> tuple:
    """The section VALS: its columns, and for each point by place, then for each by time, its numbers. by_place and by_time: how many points
    each superblock has."""
    section = h.sections[b"VALS"]
    size = struct.unpack_from("<I", data, section.off + 8)[0] if section.end - section.off >= 16 else 0
    head = data[section.off : min(section.off + size, section.end)]
    columns = decode_columns(head, sorted_names=True)
    if any(h.count * c["most"] >= 1 << 64 or h.count * max(abs(c["lowest"]), abs(c["lowest"] + c["most"] - 1)) >= 1 << 63 for c in columns):
        raise FormatError("values: a sum of all points could be too large")
    return columns, *decode_lanes(data, section, "values", head, 0, columns, (by_place, by_time))


def decode_lanes(data: bytes, section, what: str, head: bytes, own: int, columns: list, by: tuple) -> list:
    """Behind `head`, which is chunk 0, and `own` other pages: pages and blocks of numbers (§4.10). For each order in `by`, which says how many points
    each superblock has: every point's numbers."""
    pages = section.off + len(head) + 4096 * own
    blocks = pages + 4096 * len(columns) * sum(-(-len(order) // 170) for order in by)
    if blocks > section.end:
        raise FormatError(f"{what}: no room for the pages")
    payload_crcs = b""
    chunks = [(head[4:], head[:4])] + [(data[at : at + 4092], data[at + 4092 : at + 4096]) for at in range(section.off + len(head), blocks, 4096)]
    for number, (payload, stored) in enumerate(chunks):
        if struct.pack("<I", u32_crc(payload + struct.pack("<II", section.crc, number))) != stored:
            raise FormatError(f"{what}: chunk {number} CRC-32 mismatch")
        payload_crcs += struct.pack("<I", u32_crc(payload))
    if u32_crc(payload_crcs) != section.crc:
        raise FormatError(f"{what}: the CRC-32 of all chunks isn't the record's")
    at, page, orders = blocks, pages, []
    for order in by:
        numbers = [[] for _ in columns]
        for first in range(0, len(order), 170):
            for column, its in zip(columns, numbers):
                if struct.unpack_from("<Q", data, page)[0] != at:
                    raise FormatError(f"{what}: a page's blocks don't begin where those before it end")
                if any(data[page + 8 + 24 * len(order[first : first + 170]) : page + 4092]):
                    raise FormatError(f"{what}: a page has more behind its last block")
                for k, n in enumerate(order[first : first + 170]):
                    entry = data[page + 8 + 24 * k : page + 32 + 24 * k]
                    size, none, crc, least, most, _ = struct.unpack("<HHIIIQ", entry)
                    block = data[at : at + size]
                    if at + size > section.end or u32_crc(block) != crc:
                        raise FormatError(f"{what}: a block has a CRC-32 mismatch, or is outside the section")
                    if none > n or least > most or most > largest_number(column):
                        raise FormatError(f"{what}: a page describes a block that can't be")
                    its += unpack_values(block, n, least, most)
                    if pack_values(its[-n:], column["kind"] == "names") != (entry, block):
                        raise FormatError(f"{what}: a block isn't what its numbers make")
                    at += size
                page += 4096
        orders.append(list(zip(*numbers)))
    if at != section.end:
        raise FormatError(f"{what}: the section goes on behind the last block")
    return orders


def decode_tracks(data: bytes, h, columns: list, span: int, points) -> dict:
    """The section TRAK (§4.11): every point once more, name by name of one category. span: seconds from the first to the last point; points: for each
    one by place its second, code and numbers, or None for a large file (then only their bytes are checked here)."""
    section = h.sections[b"TRAK"]
    if section.end - section.off < 16:
        raise FormatError("tracks: no room for the head")
    who, zeros = struct.unpack_from("<IQ", data, section.off + 4)
    if who >= len(columns) or columns[who]["kind"] != "names" or zeros:
        raise FormatError("tracks: the head names no category, or isn't zero behind it")
    if span > (1 << 32) - 2:
        raise FormatError("tracks: more than 2^32 - 2 seconds from the first to the last point")
    names = len(columns[who]["names"])
    own = -(-(names + 1) // 510)
    lanes = [{"name": name, "kind": "numbers", "most": most} for name, most in (("second", span + 1), ("x", (1 << 32) - 1), ("y", (1 << 32) - 1))]
    its, = decode_lanes(data, section, "tracks", data[section.off : section.off + 16], own, lanes + columns[:who] + columns[who + 1 :], ([min(4096, h.count - at) for at in range(0, h.count, 4096)],))
    if any(row[0] == 0 for row in its):
        raise FormatError("tracks: a point has no second")
    begins = [0]
    for k in range(own):
        page = section.off + 16 + 4096 * k
        begin = struct.unpack_from("<511Q", data, page)
        if begin[0] != begins[-1] or any(b < a for a, b in zip(begin, begin[1:])) or any(data[page + 4088 : page + 4092]):
            raise FormatError("tracks: a page's names don't begin behind each other, or not where the page before says")
        begins += begin[1:]
    if any(b != h.count for b in begins[names + 1 :]):
        raise FormatError("tracks: the last name doesn't end behind the last point")
    if points is not None:
        numbers = [n for n in range(names + 1) for _ in range(begins[n], begins[n + 1])]
        by_track = []
        for n, (second, x, y, *others) in zip(numbers, its):
            code = sum((x >> i & 1) << 2 * i | (y >> i & 1) << 2 * i + 1 for i in range(32))
            by_track.append((n, second, code, (*others[:who], n, *others[who:])))
        if by_track != sorted(by_track):
            raise FormatError("tracks: the points are out of order")
        if by_track != sorted((v[who], second, code, v) for second, code, v in points):
            raise FormatError("tracks: these are other points than by place")
    return {"by": columns[who]["name"], "begins": begins[: names + 2]}


def decode_by_time(data: bytes, section, codes, times, max_bucket: int) -> list:
    """The points once more, bucket by bucket: each has whole superblocks of its own, with the same points as by place. For more than
    TIMES_MOST points `times` is None: then only their order is checked here, and `gpstiles verify` compares them with those by place.
    Returns how many points each superblock has."""
    want = [[] for _ in range(max_bucket + 1)]
    for code, bucket in zip(codes, times or ()):
        want[bucket].append(code)
    table = section.end - 8 * len(want)
    if table < section.off:
        raise FormatError("points by time: no room for the buckets")
    ends = struct.unpack_from(f"<{len(want)}Q", data, table)
    sizes = [b - a for a, b in zip((0, *ends), ends)]
    if (sizes != [len(bucket) for bucket in want]) if times is not None else (min(sizes) < 0 or ends[-1] != len(codes)):
        raise FormatError("points by time: the buckets' numbers of points are wrong")
    in_block = [min(4096, size - at) for size in sizes for at in range(0, size, 4096)]
    n = len(in_block)
    directory = table - 20 * n - 8
    if directory < section.off:
        raise FormatError("points by time: no room for the directory")
    if u32_crc(data[directory : section.end]) != section.crc:
        raise FormatError("points by time: directory CRC-32 mismatch")
    first_keys = struct.unpack_from(f"<{n}Q", data, directory)
    offs = struct.unpack_from(f"<{n + 1}Q", data, directory + 8 * n)
    crcs = struct.unpack_from(f"<{n}I", data, directory + 16 * n + 8)
    if offs[0] != section.off or offs[-1] != directory or any(b <= a for a, b in zip(offs, offs[1:])):
        raise FormatError("points by time: wrong places of the superblocks")
    keys = []
    for b in range(n):
        if u32_crc(data[offs[b] : offs[b + 1]]) != crcs[b]:
            raise FormatError(f"points by time: superblock {b} CRC-32 mismatch")
        keys += decode_for64_super(data[offs[b] : offs[b + 1]], in_block[b])
        if keys[-in_block[b]] != first_keys[b]:
            raise FormatError(f"points by time: superblock {b} first_key mismatch")
    for end, size, bucket in zip(ends, sizes, want):
        if keys[end - size : end] != (bucket if times is not None else sorted(keys[end - size : end])):
            raise FormatError("points by time: not the points of each bucket in their order by place")
    return in_block


def _tokens_end(raw: bytes) -> int:
    """Where the tokens of the 65,536 cells end, if something stands behind them. (Whether they are right is decode_pyramid_blob()'s business.)"""
    at = cell = 0
    while cell < 65536 and at < len(raw):
        token, at = _leb128(raw, at, "GPSCNT1 tokens")
        cell += token >> 1 if token & 1 else 1
    return at


def decode_counts(data: bytes) -> dict:
    if len(data) < 80:
        raise FormatError("GPSCNT1 shorter than 80-byte header")
    if data[:8] != COUNTS_MAGIC:
        raise FormatError("bad GPSCNT1 magic")
    hdr_sz = struct.unpack_from("<H", data, 8)[0]
    if hdr_sz != 80:
        raise FormatError(f"bad GPSCNT1 header_size {hdr_sz}")
    stored_hcrc = struct.unpack_from("<I", data, 76)[0]
    if stored_hcrc != u32_crc(data[:76]):
        raise FormatError("GPSCNT1 header CRC-32 mismatch")
    cell_order, codec, z, flags = data[10], data[11], data[12], data[13]
    if cell_order != 1:
        raise FormatError(f"unsupported GPSCNT1 cell_order {cell_order}")
    if codec not in (0, 1):
        raise FormatError(f"unsupported GPSCNT1 codec {codec}")
    if z > 24:
        raise FormatError(f"invalid GPSCNT1 zoom {z}")
    if (flags & ~3) != 0:
        raise FormatError(f"unknown GPSCNT1 flag bits {flags:#x}")
    times, decimals, base = 2 if flags & 2 else 1, data[14], struct.unpack_from("<q", data, 68)[0]
    if data[15] != 0 or (times == 1 and (decimals != 0 or base != 0)):
        raise FormatError("non-zero reserved bytes in GPSCNT1 header")
    if decimals > 9 or abs(base) > 1 << 62:
        raise FormatError(f"GPSCNT1 sums with {decimals} decimals, counted from {base}")
    x, y, t0, t1, points, max_cell, raw_len, raw_crc, body_len = struct.unpack_from("<IIqqQQIII", data, 16)
    if (x >> z) != 0 or (y >> z) != 0:
        raise FormatError("GPSCNT1 x/y out of bounds for zoom")
    if (flags & 1) == 0:
        if t0 != 0 or t1 != 0:
            raise FormatError("non-zero t0/t1 on untimed GPSCNT1 tile")
    elif t0 > t1:
        raise FormatError("GPSCNT1 t0 > t1")
    if len(data) != 80 + body_len:
        raise FormatError("GPSCNT1 file length != 80 + body_len")
    if not (3 <= raw_len <= 655360 * times):
        raise FormatError(f"GPSCNT1 raw_len {raw_len} out of bounds")
    want_codec = 1 if raw_len > 64 else 0
    if codec != want_codec:
        raise FormatError(f"GPSCNT1 non-deterministic codec {codec} for raw_len={raw_len} (want {want_codec})")

    body = data[80:]
    if codec == 0:
        if body_len != raw_len:
            raise FormatError("GPSCNT1 codec=0 body_len != raw_len")
        raw = body
    else:
        if body_len == 0 or body_len > 1048576 * times:
            raise FormatError("GPSCNT1 zlib body_len out of bounds")
        dobj = zlib.decompressobj()
        try:
            raw = dobj.decompress(body, raw_len + 1)
        except zlib.error as exc:
            raise FormatError(f"GPSCNT1 corrupt zlib stream: {exc}") from exc
        if dobj.unconsumed_tail or len(raw) > raw_len:
            raise FormatError(f"GPSCNT1 inflated length exceeds raw_len ({raw_len})")
        if not dobj.eof:
            raise FormatError("GPSCNT1 truncated zlib stream")
        if dobj.unused_data:
            raise FormatError("GPSCNT1 trailing bytes after zlib stream")
        if len(raw) != raw_len:
            raise FormatError(f"GPSCNT1 inflated length {len(raw)} != raw_len {raw_len}")

    if u32_crc(raw) != raw_crc:
        raise FormatError("GPSCNT1 raw_crc32 mismatch")

    end = _tokens_end(raw) if times == 2 else raw_len
    nz = decode_pyramid_blob(raw[:end], points, 0x7FFFFFFFFFFFFFFF)
    actual_max = max(nz.values()) if nz else 0
    if actual_max != max_cell:
        raise FormatError(f"GPSCNT1 max_cell mismatch (hdr={max_cell}, actual={actual_max})")
    sums = {}
    for cell, n in nz.items() if times == 2 else ():
        if end == raw_len:
            raise FormatError("GPSCNT1 sums: fewer than cells with points")
        sums[cell], end = _leb128(raw, end, "GPSCNT1 sums")
        if sums[cell] > n * 0xFFFFFFFE:
            raise FormatError(f"GPSCNT1 sums: {n} points can't add up to {sums[cell]}")
    if end != raw_len:
        raise FormatError("GPSCNT1 sums: more than cells with points")

    return {
        "format": "counts",
        "z": z,
        "x": x,
        "y": y,
        "flags": flags,
        "codec": codec,
        "t0": t0,
        "t1": t1,
        "count": points,
        "max_cell": max_cell,
        "raw_len": raw_len,
        "body_len": body_len,
        "nz_morton": nz,
        "decimals": decimals,
        "base": base,
        "sums_morton": sums,
    }


def _valid_manifest_filename(name: str) -> bool:
    if len(name) < 6 or len(name) >= 64 or not name.endswith(".gpt2") or name[0] == "." or ".." in name:
        return False
    for ch in name:
        if not (ch.isalnum() or ch in "._-"):
            return False
    return True


NOTES_PIXELS = 64  # listed per zoom
NOTES_ZOOM_SIZE = 8 + 16 * NOTES_PIXELS
NOTES_SIZE = 25 * NOTES_ZOOM_SIZE + 4 * 258 * 8


def decode_notes(raw: bytes, count: int, view_box, max_px) -> dict:
    """A manifest's notes (FORMAT.md 6.4), which must lead to the statistics in its header."""
    zooms, edges = [], []
    for z in range(25):
        rest, *words = struct.unpack_from(f"<{1 + 2 * NOTES_PIXELS}Q", raw, NOTES_ZOOM_SIZE * z)
        pixels, counts = words[:NOTES_PIXELS], words[NOTES_PIXELS:]
        used = counts.index(0) if 0 in counts else NOTES_PIXELS
        if any(counts[used:]) or any(pixels[used:]):
            raise FormatError(f"notes: a gap between the pixels of zoom {z}")
        if any(a >= b for a, b in zip(pixels[: used - 1], pixels[1:used])) or any(p >> 2 * (z + 8) for p in pixels):
            raise FormatError(f"notes: pixels of zoom {z} out of order, or outside the world")
        if sum(counts) > count:
            raise FormatError(f"notes: zoom {z} has more points than the manifest")
        if max(counts) != max_px[z]:
            raise FormatError(f"notes: the densest pixel of zoom {z} disagrees with max_pixel_count")
        if rest > max_px[z]:
            raise FormatError(f"notes: a pixel of zoom {z} that isn't noted could be the densest")
        others = count - sum(counts)
        if rest > others or (rest == 0) != (others == 0):
            raise FormatError(f"notes: rest {rest} at zoom {z}, but {others} points aren't in a noted pixel")
        inside = collections.Counter()  # of each pixel of the zoom before: the points of the noted ones in it
        for pixel, n in zip(pixels[:used], counts[:used]):
            inside[pixel >> 2] += n
        if z > 0 and any(n > zooms[-1]["pixels"].get(pixel, zooms[-1]["rest"]) for pixel, n in inside.items()):
            raise FormatError(f"notes: pixels of zoom {z} have more points than the one of zoom {z - 1} around them")
        zooms.append({"rest": rest, "pixels": dict(zip(pixels[:used], counts[:used]))})
    for e, edge in enumerate(("left", "top", "right", "bottom")):
        first, before, *near = struct.unpack_from("<258Q", raw, 25 * NOTES_ZOOM_SIZE + 2064 * e)
        if first > 65536 - 256:
            raise FormatError(f"notes: buckets of the {edge} edge outside the world")
        if before + sum(near) > count:
            raise FormatError(f"notes: the {edge} edge has more points than the manifest")
        rank = count // 20 if e < 2 else count - 1 - count // 20
        seen, bucket = before, None
        for i, n in enumerate(near):
            seen += n
            if before <= rank < seen:
                bucket = first + i
                break
        if bucket is None:
            raise FormatError(f"notes: the {edge} edge isn't in a noted bucket")
        if view_box[e] != (bucket << 16) + (0 if e < 2 else 0xFFFF):
            raise FormatError(f"notes: the {edge} edge disagrees with view_box")
        edges.append({"first": first, "before": before, "near": near})
    for a, b in ((edges[0], edges[2]), (edges[1], edges[3])):  # points before a bucket, counted from either edge of the axis
        a, b = sorted((a, b), key=lambda e: e["first"])
        end = a["first"] + 256
        before = lambda e, bucket: e["before"] + sum(e["near"][: bucket - e["first"]])
        if any(before(a, i) != before(b, i) for i in range(b["first"], end + 1)) or before(a, end) > before(b, max(end, b["first"])):
            raise FormatError("notes: two edges count the same buckets differently")
    return {"zooms": zooms, "edges": edges}


def check_notes(notes: dict, codes) -> None:
    """Counts the points of all segments one by one: is every number in the notes true?"""
    for z, zoom in enumerate(notes["zooms"]):
        points = collections.Counter(c >> (48 - 2 * z) for c in codes)
        if any(points.pop(pixel, 0) != n for pixel, n in zoom["pixels"].items()):
            raise FormatError(f"notes: wrong count for a pixel of zoom {z}")
        if max(points.values(), default=0) > zoom["rest"]:
            raise FormatError(f"notes: a denser pixel of zoom {z} isn't noted")
    for e, edge in enumerate(notes["edges"]):
        points = collections.Counter(squeeze(c >> e % 2) >> 16 for c in codes)
        if edge["before"] != sum(n for b, n in points.items() if b < edge["first"]) or any(
            points[edge["first"] + i] != n for i, n in enumerate(edge["near"])
        ):
            raise FormatError(f"notes: wrong count for a bucket at edge {e}")


def decode_manifest(data: bytes) -> dict:
    if len(data) < 512:
        raise FormatError("manifest shorter than 512-byte header")
    if data[:8] != MANIFEST_MAGIC:
        raise FormatError("bad manifest magic")
    ver, hdr_sz, hdr_crc, flags = struct.unpack_from("<IIII", data, 8)
    if ver != 1:
        raise FormatError(f"unsupported manifest version {ver}")
    if hdr_sz != 512:
        raise FormatError(f"bad manifest header_size {hdr_sz}")
    hz = bytearray(data[:512])
    hz[16:20] = b"\x00\x00\x00\x00"
    if hdr_crc != u32_crc(bytes(hz)):
        raise FormatError("manifest header CRC-32 mismatch")
    if flags & ~3:
        raise FormatError(f"unknown manifest flags {flags:#x}")
    has_notes = flags >> 1
    if any(data[324 if has_notes else 320 : 512]):
        raise FormatError("non-zero reserved bytes in manifest header")

    generation, seg_count, entry_size, entries_crc, grid_step, grid_anchor, total_points = struct.unpack_from(
        "<QIIIIqQ", data, 24
    )
    bounds = struct.unpack_from("<4I", data, 64)
    view_box = struct.unpack_from("<4I", data, 80)
    max_px = struct.unpack_from("<25Q", data, 96)
    t_min_q, t_max_q, total_bytes = struct.unpack_from("<qqQ", data, 296)

    if generation == 0:
        raise FormatError("manifest generation must be >= 1")
    if not (1 <= seg_count <= 64):
        raise FormatError(f"manifest seg_count {seg_count} out of range")
    if entry_size != 128:
        raise FormatError(f"bad manifest entry_size {entry_size}")
    entries_end = 512 + 128 * (seg_count + (flags & 1))
    want_len = entries_end + NOTES_SIZE * has_notes
    if len(data) != want_len:
        raise FormatError(f"manifest byte length {len(data)} != {want_len}")
    if u32_crc(data[512:entries_end]) != entries_crc:
        raise FormatError("manifest entries CRC-32 mismatch")
    if has_notes and u32_crc(data[entries_end:]) != struct.unpack_from("<I", data, 320)[0]:
        raise FormatError("manifest notes CRC-32 mismatch")
    if grid_step == 0 or not (IMPORT_TIME_MIN <= grid_anchor <= IMPORT_TIME_MAX):
        raise FormatError("invalid manifest grid anchor or step")
    if total_points == 0:
        raise FormatError("manifest total_points must be >= 1")
    if not (IMPORT_TIME_MIN <= t_min_q <= t_max_q <= IMPORT_TIME_MAX):
        raise FormatError("invalid manifest time span")
    check_stats_basic(total_points, bounds, view_box, max_px)
    notes = decode_notes(data[entries_end:], total_points, view_box, max_px) if has_notes else None

    entries = []
    seen_names = set()
    sum_pts = 0
    sum_bytes = 0
    for i in range(seg_count):
        off = 512 + 128 * i
        slot_index, t_epoch, t_dmin, t_dmax, cnt, fsize, fp1, fp2 = struct.unpack_from("<qqqqQQQQ", data, off)
        want_ep = grid_anchor + slot_index * 65536 * grid_step
        if want_ep < IMPORT_TIME_MIN or want_ep > IMPORT_TIME_MAX or want_ep != t_epoch:
            raise FormatError(f"manifest segment {i} t_epoch disagrees with grid/slot")
        if t_dmin < t_epoch or t_dmin > t_dmax or t_dmax > IMPORT_TIME_MAX:
            raise FormatError(f"manifest segment {i} time range out of slot bounds")
        dmin = t_dmin - t_epoch
        dmax = t_dmax - t_epoch
        if (dmin % grid_step) != 0 or (dmax % grid_step) != 0 or (dmax // grid_step) > 65535:
            raise FormatError(f"manifest segment {i} quantized timestamps misaligned or > 65535 buckets")
        if cnt == 0 or fsize < 512 or fsize > (1 << 63) - 1:
            raise FormatError(f"manifest segment {i} invalid count or file_size")
        sum_pts += cnt
        sum_bytes += fsize
        if i == 0 and t_dmin != t_min_q:
            raise FormatError("manifest t_min_q disagrees with segment 0")
        if i > 0:
            prev = entries[-1]
            if slot_index < prev["slot_index"] or t_dmin <= prev["t_data_max_q"]:
                raise FormatError(f"manifest segments {i - 1} and {i} overlap or are out of order")
        if i + 1 == seg_count and t_dmax != t_max_q:
            raise FormatError("manifest t_max_q disagrees with last segment")
        raw_fn = data[off + 64 : off + 128]
        nul = raw_fn.find(0)
        if nul < 0:
            raise FormatError(f"manifest segment {i} filename not NUL-terminated")
        if raw_fn[nul:] != b"\x00" * (64 - nul):
            raise FormatError(f"manifest segment {i} non-zero filename padding")
        try:
            fname = raw_fn[:nul].decode("ascii")
        except UnicodeDecodeError as exc:
            raise FormatError(f"manifest segment {i} unsafe filename") from exc
        if not _valid_manifest_filename(fname):
            raise FormatError(f"manifest segment {i} unsafe filename")
        if fname in seen_names:
            raise FormatError("duplicate segment filename in manifest")
        seen_names.add(fname)
        entries.append(
            {
                "slot_index": slot_index,
                "t_epoch": t_epoch,
                "t_data_min_q": t_dmin,
                "t_data_max_q": t_dmax,
                "count": cnt,
                "file_size": fsize,
                "fp1": fp1,
                "fp2": fp2,
                "filename": fname,
            }
        )

    if sum_pts != total_points:
        raise FormatError("manifest total_points mismatch vs sum of segments")
    if sum_bytes != total_bytes:
        raise FormatError("manifest total_bytes mismatch vs sum of segments")

    rollup = None
    if flags & 1:
        entry = data[512 + 128 * seg_count : entries_end]
        covers, cnt, fsize, fp1, fp2 = struct.unpack("<Q24x4Q", entry[:64])
        covered = [e for i, e in enumerate(entries) if covers >> i & 1]
        if len(covered) < 2 or covers >> seg_count:
            raise FormatError("rollup covers fewer than two segments, or some that don't exist")
        if any(entry[8:32]):
            raise FormatError("non-zero reserved bytes in rollup entry")
        if cnt != sum(e["count"] for e in covered):
            raise FormatError("rollup count isn't the sum of its segments'")
        if not 512 <= fsize < 1 << 63:
            raise FormatError("invalid rollup file_size")
        name, _, padding = entry[64:].partition(b"\x00")
        if len(name) == 64 or any(padding) or not name.isascii() or not _valid_manifest_filename(name.decode("ascii")):
            raise FormatError("rollup has an unsafe filename")
        if name.decode("ascii") in seen_names:
            raise FormatError("rollup has a segment's filename")
        rollup = {"covers": covers, "count": cnt, "file_size": fsize, "fp1": fp1, "fp2": fp2, "filename": name.decode("ascii")}

    return {
        "format": "manifest",
        "rollup_covers": rollup["covers"] if rollup else 0,
        "rollup": rollup,
        "notes": notes,
        "has_notes": has_notes,
        "generation": generation,
        "seg_count": seg_count,
        "grid_anchor": grid_anchor,
        "grid_step": grid_step,
        "count": total_points,
        "total_bytes": total_bytes,
        "t_min_q": t_min_q,
        "t_max_q": t_max_q,
        "entries": entries,
    }


def _sidecar_table(name: str, page: bytes, page_off: int, record: bytes, pages_root: bytes, entries: int, sizes, levels: int = 1):
    """One table of a file, from its pages: its arrays, put together again.
    sizes: the bytes of an entry in each of the page's arrays. levels: each one begins with a new page."""
    per_page, pages, off = struct.unpack("<IIQ", record)
    if (per_page == 0) != (entries == 0) or pages != (levels * -(-entries // per_page) if per_page else 0):
        raise FormatError(f"sidecar {name} has {pages} pages of {per_page} for {levels} x {entries} entries")
    if not pages:
        if off:
            raise FormatError(f"sidecar {name} without pages has an offset")
        return [b"" for _ in sizes]
    if name == "time index" and (per_page % 64 or per_page > 65536):
        raise FormatError(f"sidecar time index has pages of {per_page} chunks")
    page_bytes = sum(per_page * size + extra for size, extra in sizes)
    if page_bytes > 1 << 20:
        raise FormatError(f"sidecar {name} page of more than 1 MiB")
    if off < page_off or off + pages * page_bytes > page_off + len(page):
        raise FormatError(f"sidecar {name} lies outside PAGE")
    arrays, starts, ones = [b"" for _ in sizes], [], 0
    for i in range(pages):
        at = off - page_off + i * page_bytes
        raw = page[at : at + page_bytes]
        crc, start = struct.unpack_from("<IQ", pages_root, 12 * i)
        if u32_crc(raw) != crc:
            raise FormatError(f"sidecar {name} page {i} CRC-32 mismatch")
        in_level = i % (pages // levels)
        used = min(per_page, entries - in_level * per_page)
        at = 0
        for k, (size, extra) in enumerate(sizes):
            if any(raw[at + used * size + extra : at + per_page * size + extra]):
                raise FormatError(f"sidecar {name} page {i} isn't filled up with zeros")
            part = raw[at : at + used * size + extra]
            if extra and in_level and arrays[k][-extra:] != part[:extra]:
                raise FormatError(f"sidecar {name} page {i} doesn't go on where the one before it ends")
            arrays[k] += part[extra if in_level else 0 :]
            at += per_page * size + extra
        if name == "time index":
            first, ones = (ones if in_level else 0), (ones if in_level else 0) + sum(struct.unpack(f"<{used}H", raw[4 * per_page : 4 * per_page + 2 * used]))
        else:
            first = struct.unpack_from("<Q", raw)[0]
        if start != first:
            raise FormatError(f"sidecar {name} page {i} starts with {first}, not {start}")
        starts.append(start)
    return arrays


def _sidecar_histograms(data: bytes, count: int, first: int, last: int) -> None:
    """How many of all points lie in each of 64, 128 and 256 bins of 2^s buckets, where s is the smallest that suffices. first, last: the
    first and the last bucket with a point. The first bin begins at the last multiple of its length before `first`."""
    if len(data) != 8 * (64 + 128 + 256):
        raise FormatError(f"sidecar histograms have {len(data)} bytes")
    numbers, before = struct.unpack("<448Q", data), None
    for bins, at in ((64, 0), (128, 64), (256, 192)):
        counts, shift = numbers[at : at + bins], 0
        while (last >> shift) - (first >> shift) >= bins:
            shift += 1
        used = (last >> shift) - (first >> shift) + 1
        if sum(counts) != count:
            raise FormatError(f"sidecar histogram of {bins} bins doesn't have all points")
        if any(counts[used:]) or not counts[0] or not counts[used - 1]:
            raise FormatError(f"sidecar histogram of {bins} bins has points outside the data's time, or none at one of its ends")
        if before:
            coarser, wider = [0] * len(before[0]), before[1]
            for i, n in enumerate(counts[:used]):
                coarser[((first >> shift) + i >> wider - shift) - (first >> wider)] += n
            if coarser != list(before[0]):
                raise FormatError(f"sidecar histogram of {bins} bins disagrees with the one of {bins // 2}")
        before = counts, shift


def _sidecar_zones(data: bytes) -> list:
    """The sets of zones that the data has: [name, version, how many zones, the size of their .gpzone]."""
    if not data or len(data) % 64 or len(data) > 64 * 64:
        raise FormatError(f"sidecar zones have {len(data)} bytes")
    out = []
    for at in range(0, len(data), 64):
        raw, fp1, fp2, count, size = struct.unpack_from("<32sQQII", data, at)
        name = raw.rstrip(b"\0")
        if not name or any(c not in b"abcdefghijklmnopqrstuvwxyz0123456789-_" for c in name):
            raise FormatError(f"sidecar zones can't have the name {name!r}")
        if out and out[-1][0].encode() >= name:
            raise FormatError("sidecar zones aren't in the order of their names")
        if not 1 <= count <= 4096 or not 64 < size <= 16 << 20:
            raise FormatError(f"sidecar zones with {count} zones in {size} bytes")
        if any(data[at + 56 : at + 64]):
            raise FormatError("non-zero reserved bytes in sidecar zones")
        out.append([name.decode(), f"{fp1:016x}{fp2:016x}", count, size])
    return out


def _first_and_last_bucket(head: bytes, time_head: bytes):
    """Of a file's points, on its time grid: that begins with the file's slot, or without one with its first point."""
    epoch, step = struct.unpack_from("<qI", head, 360)
    last = struct.unpack_from("<I", time_head, 48)[0]
    if not struct.unpack_from("<I", head, 20)[0] & 2:
        return 0, last
    anchor, slot, first = struct.unpack_from("<qqq", head, 380)
    start = anchor + slot * 65536 * step
    return (first - start) // step, (epoch - start) // step + last


def decode_sidecar(data: bytes) -> dict:
    """The whole .gpri, without its data: the indexes in it must have the checksums that the files' own headers say."""
    if len(data) < 512:
        raise FormatError("sidecar shorter than 512-byte header")
    if data[:8] != SIDECAR_MAGIC:
        raise FormatError("bad sidecar magic")
    if u32_crc(data[:508]) != struct.unpack_from("<I", data, 508)[0]:
        raise FormatError("sidecar header CRC-32 mismatch")
    version, kind, fp1, fp2, count, data_bytes, size, sections, reserved = struct.unpack_from("<I4sQQQQQII", data, 8)
    if version != 1 or kind != b"GPRI":
        raise FormatError(f"unsupported sidecar version {version} or kind {kind!r}")
    if sections not in (4, 5) or size != len(data):
        raise FormatError("sidecar sections or size mismatch")
    if reserved or any(data[64 + 24 * sections : 508]):
        raise FormatError("non-zero reserved bytes in sidecar header")
    parts, at = {}, 512
    for i, want in enumerate((b"MANI", b"ROOT", b"HIST", b"ZSET", b"PAGE") if sections == 5 else (b"MANI", b"ROOT", b"HIST", b"PAGE")):
        name, crc, off, length = struct.unpack_from("<4sIQQ", data, 64 + 24 * i)
        if name != want or off != at or off + length > size:
            raise FormatError(f"sidecar section {want.decode()} isn't where it must be")
        parts[want] = data[off : off + length]
        if u32_crc(parts[want]) != crc:
            raise FormatError(f"sidecar section {want.decode()} CRC-32 mismatch")
        at += length
    if at != size or size - len(parts[b"PAGE"]) > 4 << 20:
        raise FormatError("sidecar sections don't fill the file, or its pages begin too late")
    zones = _sidecar_zones(parts[b"ZSET"]) if sections == 5 else []

    manifest, root, page_off = parts[b"MANI"], parts[b"ROOT"], size - len(parts[b"PAGE"])
    named = None
    if manifest:
        man = decode_manifest(manifest)
        named = man["entries"] + ([man["rollup"]] if man["rollup"] else [])
        if man["count"] != count:
            raise FormatError("sidecar count isn't the manifest's")
    files, reserved = struct.unpack_from("<II", root) if len(root) >= 8 else (0, 0)
    if reserved or files != (len(named) if named else 1) or len(root) < 8 + files * 576:
        raise FormatError("sidecar root has the wrong number of files")

    at, heads = 8 + 64 * files, []
    for i in range(files):
        head = root[at : at + 512]
        at += 512
        try:
            h = decode_gpt2_header(head, struct.unpack_from("<Q", head, 328)[0] if len(head) == 512 else 0)
            time_head = root[at : at + 192 * h.has_wm]
            if h.has_wm:
                _, t_max, *_ = decode_wm_header(time_head, h.count, h.t_epoch, h.t_step, h.wm_bits)
                check_slot_times(h, t_max)
        except FormatError as exc:
            raise FormatError(f"sidecar file {i}: {exc}") from exc
        at += len(time_head)
        if named and i < man["seg_count"]:
            slot = h.epoch_slot or dict.fromkeys(("slot_index", "grid_anchor", "start", "t_data_min"), 0)
            times = [t - (t - slot["start"]) % man["grid_step"] for t in (slot["t_data_min"], t_max if h.has_wm else 0)]
            if (slot["slot_index"], slot["grid_anchor"], h.t_step, *times) != (named[i]["slot_index"], man["grid_anchor"], man["grid_step"],
                                                                              named[i]["t_data_min_q"], named[i]["t_data_max_q"]):
                raise FormatError(f"sidecar file {i} has other times than the manifest says")
        elif named and h.has_wm:
            raise FormatError("sidecar has a rollup with times")
        heads.append((h, head, time_head))
    end, extents = page_off, []
    for i in range(3 * files):
        per_page, pages, off = struct.unpack_from("<IIQ", root, 8 + 64 * (i // 3) + 16 + 16 * (i % 3))
        if pages:
            extents.append((off, off + pages * (per_page * (20, 32, 6)[i % 3] + (8, 0, 0)[i % 3])))
    for a, b in sorted(extents):
        if a != end:
            raise FormatError("sidecar tables overlap or leave a gap")
        end = b
    if end != size:
        raise FormatError("sidecar tables don't fill PAGE")
    total = sizes_total = page_count = 0
    for i, (h, head, time_head) in enumerate(heads):
        file_fp1, file_fp2 = struct.unpack_from("<QQ", root, 8 + 64 * i)
        chunks = -(-(h.count // 448 + 1) // 64) if time_head else 0
        if (file_fp1, file_fp2) != ((named[i]["fp1"], named[i]["fp2"]) if named else (fp1, fp2)):
            raise FormatError(f"sidecar file {i} has another fingerprint")
        if named and (h.count, h.file_size) != (named[i]["count"], named[i]["file_size"]):
            raise FormatError(f"sidecar file {i} isn't the one in the manifest")
        tables = []
        for k, (name, entries, sizes, levels) in enumerate((("directory", h.block_count, ((8, 0), (8, 8), (4, 0)), 1), ("pyramid index", h.pidx_count, ((32, 0),), 1),
                                                            ("time index", chunks, ((4, 0), (2, 0)), h.wm_bits or 1))):
            record = root[8 + 64 * i + 16 + 16 * k : 8 + 64 * i + 32 + 16 * k]
            pages = struct.unpack_from("<I", record, 4)[0]
            if at + 12 * pages > len(root):
                raise FormatError("sidecar root ends too early")
            arrays = _sidecar_table(name, parts[b"PAGE"], page_off, record, root[at : at + 12 * pages], entries, sizes, levels)
            at += 12 * pages
            page_count += pages
            tables.append(arrays)
        directory = b"".join(tables[0]) or struct.pack("<Q", 512)  # no superblocks: block_offs[0] alone, which isn't in the sidecar
        if u32_crc(directory) != h.dir_crc or u32_crc(tables[1][0]) != h.pidx_crc or (time_head and u32_crc(time_head + b"".join(tables[2])) != h.wm_crc):
            raise FormatError(f"sidecar indexes of file {i} aren't the file's")
        keys, offs, crcs = (struct.unpack(f"<{len(t) // n}{c}", t) for t, n, c in zip(tables[0], (8, 8, 4), "QQI"))
        ones = (struct.unpack(f"<{len(t) // n}{c}", t) for t, n, c in zip(tables[2], (4, 2), "IH"))
        if gpt2_fingerprint(head, keys, offs, crcs, tables[1][0], time_head, *ones) != (file_fp1, file_fp2):
            raise FormatError(f"sidecar file {i} has another fingerprint than its indexes say")
        total += h.count
        sizes_total += h.file_size
    if at != len(root):
        raise FormatError("trailing bytes in sidecar root")
    if sizes_total != data_bytes or (not named and total != count):
        raise FormatError("sidecar count or data size isn't the files'")
    if named and manifest_fingerprint(manifest, man["seg_count"], files) != (fp1, fp2):
        raise FormatError("sidecar has another fingerprint than its manifest")
    if any(time_head for *_, time_head in heads):
        if named:
            start = named[0]["t_epoch"]
            span = ((man[t] - start) // man["grid_step"] for t in ("t_min_q", "t_max_q"))
        else:
            span = _first_and_last_bucket(*heads[0][1:])
        _sidecar_histograms(parts[b"HIST"], count, *span)
    elif parts[b"HIST"]:
        raise FormatError("sidecar has histograms of points without times")
    return {"format": "sidecar", "count": count, "files": files, "pages": page_count, "data_bytes": data_bytes, "fp1": fp1, "fp2": fp2,
            "manifest": man if named else None, "zones": zones}


def _leb128(data: bytes, at: int, what: str) -> tuple:
    """A canonical LEB128 number, and where the next thing begins."""
    value = 0
    for i in range(10):
        if at + i >= len(data):
            raise FormatError(f"{what} end within a number")
        byte = data[at + i]
        value |= (byte & 127) << 7 * i
        if byte < 128:
            if value >> 64 or (i and not byte):
                break
            return value, at + i + 1
    raise FormatError(f"{what} have a LEB128 number that isn't canonical")


def plain_text(raw: bytes, what: str) -> str:
    """UTF-8 without control characters."""
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise FormatError(f"a {what} isn't UTF-8") from exc
    if any(ord(c) < 32 or 127 <= ord(c) < 160 for c in text):
        raise FormatError(f"a {what} has a control character")
    return text


def decode_zones(data: bytes) -> dict:
    """A .gpzone: shapes[zone][polygon][ring] is a list of corners (x, y)."""
    if len(data) < 64:
        raise FormatError("zones shorter than 64-byte header")
    if data[:8] != ZONES_MAGIC:
        raise FormatError("bad zones magic")
    if u32_crc(data[:60]) != struct.unpack_from("<I", data, 60)[0]:
        raise FormatError("zones header CRC-32 mismatch")
    version, zones, polygons, rings, corners, names_bytes, shapes_bytes, names_crc, shapes_crc = struct.unpack_from("<9I", data, 8)
    if version != 1:
        raise FormatError(f"unsupported zones version {version}")
    if any(data[44:60]):
        raise FormatError("non-zero reserved bytes in zones header")
    if not 1 <= zones <= 4096:
        raise FormatError(f"{zones} zones in one file")
    if 64 + names_bytes + shapes_bytes != len(data) or len(data) > 16 << 20:
        raise FormatError("zones size mismatch")
    names, coded = data[64 : 64 + names_bytes], data[64 + names_bytes :]
    if u32_crc(names) != names_crc:
        raise FormatError("zones names CRC-32 mismatch")
    if u32_crc(coded) != shapes_crc:
        raise FormatError("zones shapes CRC-32 mismatch")

    at, texts = 0, []
    for i in range(2 * zones):
        what, least, most = (("id", 1, 64), ("name", 0, 200))[i % 2]
        size, at = _leb128(names, at, "zones names")
        raw = names[at : at + size]
        at += size
        if not least <= size <= most:
            raise FormatError(f"a zone's {what} has {size} bytes")
        if len(raw) < size:
            raise FormatError(f"zones names end within {what}")
        texts.append(plain_text(raw, f"zone's {what}"))
    if at != len(names):
        raise FormatError("zones names go on after the last zone")

    at, last, found, shapes = 0, (0, 0), [0, 0, 0], []

    def number() -> int:
        nonlocal at
        value, at = _leb128(coded, at, "zones shapes")
        return value

    for _ in range(zones):
        shapes.append([])
        for _ in range(number()):
            shapes[-1].append([])
            for _ in range(number()):
                ring = []
                want = number()
                if want < 3:
                    raise FormatError(f"a ring with {want} corners")
                for _ in range(want):
                    last = tuple(before + (-(d >> 1) - 1 if d & 1 else d >> 1) for before, d in ((last[0], number()), (last[1], number())))
                    if not all(0 <= v < 2**32 for v in last):
                        raise FormatError("a corner outside the world")
                    ring.append(last)
                found[2] += want
                found[1] += 1
                shapes[-1][-1].append(ring)
            found[0] += 1
    if at != len(coded):
        raise FormatError("zones shapes go on after the last zone")
    if found != [polygons, rings, corners]:
        raise FormatError(f"zones have {found} polygons, rings and corners, not what the header says")
    zv = "%016x%016x" % _end_hash(*_hash_words(struct.unpack_from("<8Q", data), 0xCBF29CE484222325, 0x243F6A8885A308D3))
    return {"format": "zones", "count": zones, "polygons": polygons, "rings": rings, "corners": corners, "zv": zv,
            "zone_ids": texts[::2], "zone_names": texts[1::2], "shapes": shapes}


def in_polygon(rings, x: int, y: int) -> bool:
    """FORMAT.md 8.4, with a ray along the column of x."""
    inside = False
    for ring in rings:
        for (ax, ay), (bx, by) in zip(ring, ring[1:] + ring[:1]):
            side = (bx - ax) * (y - ay) - (by - ay) * (x - ax)
            if side == 0 and min(ax, bx) <= x <= max(ax, bx) and min(ay, by) <= y <= max(ay, by):
                return True
            if (ax <= x) != (bx <= x) and (side < 0) == (bx > ax):
                inside = not inside
    return inside


def decode_zone_table(data: bytes) -> dict:
    """A .gpzt alone: numbers[column] has {step: points}. check_zone_table() compares them with the points."""
    if len(data) < 512:
        raise FormatError("zone table shorter than 512-byte header")
    if data[:8] != SIDECAR_MAGIC:
        raise FormatError("bad sidecar magic")
    if u32_crc(data[:508]) != struct.unpack_from("<I", data, 508)[0]:
        raise FormatError("zone table header CRC-32 mismatch")
    version, kind, fp1, fp2, count, data_bytes, size, sections, reserved = struct.unpack_from("<I4sQQQQQII", data, 8)
    epoch, step, first, last, zones, what = struct.unpack_from("<q5I", data, 160)
    if version != 1 or kind != b"GPZT":
        raise FormatError(f"unsupported sidecar version {version} or kind {kind!r}")
    if reserved or any(data[136:160]) or any(data[188:508]):
        raise FormatError("non-zero reserved bytes in zone table header")
    if what:
        raise FormatError(f"zone table with numbers of kind {what}")
    if sections != 3 or size != len(data):
        raise FormatError("zone table sections or size mismatch")
    if not (IMPORT_TIME_MIN <= epoch <= IMPORT_TIME_MAX and first <= last < 65536 if step else epoch == first == last == 0):
        raise FormatError("zone table with impossible times")
    at, parts = 512, []
    for i, want in enumerate((b"ZONE", b"DATA", b"ROWS")):
        name, crc, off, length = struct.unpack_from("<4sIQQ", data, 64 + 24 * i)
        if name != want or off != at or off + length > size:
            raise FormatError(f"zone table section {want.decode()} isn't where it must be")
        if u32_crc(data[off : off + length]) != crc:
            raise FormatError(f"zone table section {want.decode()} CRC-32 mismatch")
        parts.append((off, off + length))
        at += length
    if at != size:
        raise FormatError("zone table sections don't fill the file")
    zone = decode_zones(data[slice(*parts[0])])
    if zone["count"] != zones:
        raise FormatError(f"zone table says {zones} zones and has {zone['count']}")

    columns, begin = zones + 3, first - first % 64
    blocks = last // 64 - first // 64 + 1 if step else 0
    row_bytes, rows = 24 + 8 * columns, data[slice(*parts[2])]
    if len(rows) != (blocks + 1) * row_bytes:
        raise FormatError(f"zone table rows have {len(rows)} bytes, not {blocks + 1} times {row_bytes}")
    numbers, total, end = [{} for _ in range(columns)], [0] * columns, parts[1][0]
    for b in range(blocks + 1):
        row = rows[b * row_bytes : (b + 1) * row_bytes]
        at, length, crc, *before = struct.unpack_from(f"<QII{columns}Q", row)
        if u32_crc(data[16:32] + data[572:576] + row[:-4]) != struct.unpack_from("<I", row, row_bytes - 4)[0]:  # of this data and these zones
            raise FormatError(f"zone table row {b} CRC-32 mismatch")
        if struct.unpack_from("<I", row, row_bytes - 8)[0] != b:
            raise FormatError(f"zone table row {b} has another number")
        if before != total and blocks:
            raise FormatError(f"zone table row {b} has other totals than the blocks before it")
        if at != end or at + length > parts[1][1]:
            raise FormatError(f"zone table block {b} isn't where it must be")
        if b == blocks:
            total = before
            if length or crc:
                raise FormatError("zone table's last row has a block")
            break
        block = data[at : at + length]
        end = at + length
        if u32_crc(block) != crc:
            raise FormatError(f"zone table block {b} CRC-32 mismatch")
        pos = cell = run = 0
        while pos < length:
            token, pos = _leb128(block, pos, f"zone table block {b}: its tokens")
            if token < 2 or token & run:
                raise FormatError(f"zone table block {b} has a token for nothing, or two runs of zeros in a row")
            run = token & 1
            if not run and cell < 64 * columns:
                numbers[cell // 64][begin + 64 * b + cell % 64] = token >> 1
                total[cell // 64] += token >> 1
            cell += token >> 1 if run else 1
        if cell != 64 * columns:
            raise FormatError(f"zone table block {b} has {cell} numbers, not {64 * columns}")
    if end != parts[1][1]:
        raise FormatError("zone table blocks don't fill DATA")
    if not blocks:
        numbers = [{0: n} if n else {} for n in total]
    for k in sorted(set().union(*numbers)):
        every, inside, several, *each = (column.get(k, 0) for column in numbers)
        alone = sum(max(n - several, 0) for n in each)  # points that can't be in a second zone
        if not several <= inside <= every or sum(each) < inside + several or alone > inside - several:
            raise FormatError(f"zone table has impossible numbers at step {k}")
    if total[0] != count or (count and (min(numbers[0]), max(numbers[0])) != (first, last)):
        raise FormatError("zone table hasn't all points, or none at its first or last step")
    return {"format": "zone_table", "count": count, "data_bytes": data_bytes, "fp1": fp1, "fp2": fp2, "epoch": epoch, "step": step, "first": first,
            "last": last, "zones": zones, "blocks": blocks, "numbers": numbers, "zone": zone}


def check_zone_table(table: dict, data: bytes) -> None:
    """Counts the points of the .gpt2 again: each against each edge."""
    if data[:8] != b"GPSTILE2":
        raise FormatError("only a .gpt2 has a fingerprint, and so a zone table")
    g, h = decode_gpt2(data), decode_gpt2_header(data, len(data))
    if not g["times_read"]:
        raise ValueError(f"the times of more than {TIMES_MOST:,} points aren't read here: ask `gpstiles verify`")
    b, directory = h.block_count, data[h.dir_off : h.pidx_off]
    time_head, chunks, times = b"", [(), ()], [0] * g["count"]
    epoch, step = 0, 0
    if g["wm"]:
        time_head, n = data[h.wm_off : h.wm_off + 192], h.wm_bits * -(-(h.count // 448 + 1) // 64)
        chunks = struct.unpack(f"<{n}I", data[len(data) - 6 * n : len(data) - 2 * n]), struct.unpack(f"<{n}H", data[len(data) - 2 * n :])
        step, epoch = h.t_step, h.epoch_slot["start"] if h.epoch_slot else h.t_epoch
        times = [(h.t_epoch - epoch) // step + bucket for bucket in g["wm"]["buckets"]]
    fp = gpt2_fingerprint(data[:512], struct.unpack_from(f"<{b}Q", directory), struct.unpack_from(f"<{b + 1}Q", directory, 8 * b),
                          struct.unpack_from(f"<{b}I", directory, 16 * b + 8), data[h.pidx_off : h.pidx_off + 32 * h.pidx_count], time_head, *chunks)
    if (table["fp1"], table["fp2"], table["count"], table["data_bytes"], table["epoch"], table["step"]) != (*fp, h.count, len(data), epoch, step):
        raise FormatError("zone table belongs to other data")
    want, known = [collections.Counter() for _ in table["numbers"]], {}
    for code, k in zip(g["codes"], times):
        if code not in known:
            x, y = split_xy(code)
            known[code] = [i for i, polygons in enumerate(table["zone"]["shapes"]) if any(in_polygon(rings, x, y) for rings in polygons)]
        inside = known[code]
        for column in (0, *([1] if inside else []), *([2] if len(inside) > 1 else []), *(3 + i for i in inside)):
            want[column][k] += 1
    if [dict(w) for w in want] != table["numbers"]:
        raise FormatError("zone table has other numbers than its points and zones give")


def zonal_text(table: dict, dataset: str, name: str) -> str:
    """What `/api/datasets/DATASET/zonal?zones=NAME&every=STEP` answers from this table (DESIGN 9.2): each step's numbers."""
    first, last, step = table["first"], table["last"], table["step"]
    quoted = lambda text: json.dumps(text, ensure_ascii=False)
    points = [",".join(str(column.get(k, 0)) for k in range(first, last + 1)) for column in table["numbers"]]
    zones = ",".join(f'{{"id":{quoted(i)},"name":{quoted(label)},"points":[{n}]}}' for i, label, n in zip(table["zone"]["zone_ids"], table["zone"]["zone_names"], points[3:]))
    times = f',"start":{table["epoch"] + first * step},"every":{step}' if step else ""
    return (f'{{"id":"{dataset}","zones":"{name}","zv":"{table["zone"]["zv"]}","bins":{last - first + 1}{times},"points":[{points[0]}],"in_any_zone":[{points[1]}],'
            f'"in_several_zones":[{points[2]}],"counts":[{zones}]}}\n')


def decode_auto(data: bytes, kind: str = "auto", filename: str = "") -> dict:
    if kind not in VALID_KINDS:
        raise FormatError(f"unknown --kind {kind!r} (expected one of {', '.join(VALID_KINDS)})")
    if kind in ("pts", "pts_timed", "pts_untimed"):
        return decode_pts(data, force_kind=kind)
    if kind == "gpt":
        return decode_gpt_v1(data)
    if kind == "gpt2":
        return decode_gpt2(data)
    if kind == "counts":
        return decode_counts(data)
    if kind == "manifest":
        return decode_manifest(data)
    if kind == "sidecar":
        return decode_sidecar(data)
    if kind == "zones":
        return decode_zones(data)
    if kind == "zone_table":
        return decode_zone_table(data)
    # Fail-closed auto-dispatch: honor filename suffix if present, else require recognized magic.
    low = filename.lower()
    if low.endswith(".gpt2"):
        return decode_gpt2(data)
    if low.endswith(".gpt"):
        return decode_gpt_v1(data)
    if low.endswith(".pts"):
        return decode_pts(data, force_kind="pts")
    if low.endswith(".counts"):
        return decode_counts(data)
    if low.endswith(".gpsm"):
        return decode_manifest(data)
    if low.endswith(".gpri"):
        return decode_sidecar(data)
    if low.endswith(".gpzone"):
        return decode_zones(data)
    if low.endswith(".gpzt"):
        return decode_zone_table(data)
    if data[:8] == GPT2_MAGIC:
        return decode_gpt2(data)
    if data[:8] == GPT_V1_MAGIC:
        return decode_gpt_v1(data)
    if data[:8] == PTS_TIMED_MAGIC:
        return decode_pts(data, force_kind="pts")
    if data[:8] == COUNTS_MAGIC:
        return decode_counts(data)
    if data[:8] == MANIFEST_MAGIC:
        return decode_manifest(data)
    if data[:8] == SIDECAR_MAGIC:
        return decode_zone_table(data) if data[12:16] == b"GPZT" else decode_sidecar(data)
    if data[:8] == ZONES_MAGIC:
        return decode_zones(data)
    raise FormatError("unrecognized file magic/extension (pass explicit --kind)")


def run_golden_suite(golden_dir: pathlib.Path) -> int:
    global TIMES_MOST
    manifest = json.loads((golden_dir / "manifest.json").read_text(encoding="utf-8"))
    cases = manifest["cases"]
    if not cases:
        raise AssertionError("empty golden manifest")
    passed, usual = 0, TIMES_MOST

    def decode(case) -> dict:
        res = decode_auto((golden_dir / case["file"]).read_bytes(), case["kind"], case["file"])
        if case["kind"] == "zone_table":
            check_zone_table(res, (golden_dir / case["parent"]).read_bytes())
        return res

    runs = [(case, usual) for case in cases]
    # Some a second time, as if they had too many points for their times to be read here.
    runs += [(case, 0) for case in cases if case.get("without_times")]
    for case, TIMES_MOST in runs:
        if case["expect"] == "ok":
            res = decode(case)
            assert res["format"] == case["format"], (case["name"], res["format"], case["format"])
            assert res["count"] == case["count"], (case["name"], res["count"], case["count"])
            if "pidx_count" in case:
                assert res["pidx_count"] == case["pidx_count"], (case["name"], res["pidx_count"], case["pidx_count"])
            if "codes" in case:
                assert res["codes"] == case["codes"], (case["name"], "codes mismatch")
            if "times" in case:
                assert res["times"] == case["times"], (case["name"], "times mismatch")
            if "times_crc32" in case and res["times"] is not None:
                assert zlib.crc32(struct.pack(f"<{res['count']}q", *res["times"])) == case["times_crc32"], (case["name"], "times mismatch")
            if "values_crc32" in case:
                numbers = [x for point in res["values"] for x in point]
                assert zlib.crc32(struct.pack(f"<{len(numbers)}I", *numbers)) == case["values_crc32"], (case["name"], "values mismatch")
            if "tracks" in case:
                begins = res["tracks"]["begins"]
                assert (res["tracks"]["by"], zlib.crc32(struct.pack(f"<{len(begins)}Q", *begins))) == (case["tracks"], case["begins_crc32"]), (case["name"], "tracks")
            if "buckets" in case:
                assert res["wm"] is not None and res["wm"]["buckets"] == case["buckets"], (case["name"], "wm buckets mismatch")
            if "max_cell" in case:
                assert res["max_cell"] == case["max_cell"], (case["name"], res["max_cell"], case["max_cell"])
            if "codec" in case:
                assert res["codec"] == case["codec"], (case["name"], res["codec"], case["codec"])
            for fk in ("z", "x", "y", "t0", "t1", "generation", "seg_count", "grid_anchor", "grid_step", "rollup_covers", "has_notes", "files", "pages", "sections",
                       "polygons", "rings", "corners", "zv", "zone_ids", "zone_names", "zones", "blocks", "step", "first", "last", "columns", "base", "decimals"):
                if fk in case:
                    assert res[fk] == case[fk], (case["name"], fk, res[fk], case[fk])
            if "answer_crc32" in case:
                assert u32_crc(zonal_text(res, "d", "s").encode()) == case["answer_crc32"], (case["name"], "answer")
            for sample, cells in (("nz_sample", "nz_morton"), ("sums_sample", "sums_morton")):
                for k_str, v in case.get(sample, {}).items():
                    assert res[cells].get(int(k_str), 0) == v, (case["name"], cells, k_str, v)
            passed += 1
        else:
            want_sub = case.get("error_match", "")
            assert want_sub, f"negative golden case {case['name']} missing error_match"
            try:
                decode(case)
            except FormatError as err:
                if want_sub.lower() not in str(err).lower():
                    raise AssertionError(
                        f"golden negative case {case['name']} failed with wrong reason: {err!r} (want substring {want_sub!r})"
                    )
                passed += 1
            else:
                raise AssertionError(f"golden negative case {case['name']} was unexpectedly accepted!")
    TIMES_MOST = usual
    assert passed == len(runs)
    print(f"format_ref: {len(cases)}/{len(cases)} golden vectors passed, {passed - len(cases)} of them once more without their times")
    return 0


def main(argv) -> int:
    if len(argv) in (3, 5) and argv[1] == "verify":
        kind = "auto"
        if len(argv) == 5:
            if argv[3] != "--kind" or argv[4] not in VALID_KINDS or argv[4] == "auto":
                sys.stderr.write("usage: format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2|counts|manifest|sidecar|zones|zone_table]\n")
                return 2
            kind = argv[4]
        fp = pathlib.Path(argv[2])
        try:
            res = decode_auto(fp.read_bytes(), kind, fp.name)
        except FormatError as err:
            sys.stderr.write(f"format_ref: error: {err}\n")
            return 1
        note = {"manifest": " (this file alone: its segments weren't read)",
                "zone_table": " (this file alone: the points weren't counted again)"}.get(res["format"], "")
        if not res.get("times_read", True):
            note = f" (the times of more than {TIMES_MOST:,} points aren't read here, nor compared with a second order: ask `gpstiles verify`)"
        print(f"ok format={res['format']} count={res['count']}{note}")
        return 0
    if len(argv) == 3 and argv[1] == "test":
        return run_golden_suite(pathlib.Path(argv[2]))
    sys.stderr.write("usage: format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2|counts|manifest|sidecar|zones|zone_table] | test GOLDEN_DIR\n")
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

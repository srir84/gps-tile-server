#!/usr/bin/env python3
"""format_ref.py: independent stdlib-only reference decoder and verifier for docs/FORMAT.md
(.pts untimed/timed, .gpt v1, and .gpt2 v2 including FOR-64, sparse pyramid, and GPSTWM1 WM).
Compatible with Python 3.9+ (including macOS /usr/bin/python3).
Usage:
  python3 -I -B tools/format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2|counts]
  python3 -I -B tools/format_ref.py test tests/golden/format
"""
import collections
import json
import pathlib
import struct
import sys
import zlib

IMPORT_TIME_MIN = -62135596800
IMPORT_TIME_MAX = 253402300799
PTS_TIMED_MAGIC = b"GPSTPTT\x00"
GPT_V1_MAGIC = b"GPSTILE\x00"
GPT2_MAGIC = b"GPSTILE2"
WM_MAGIC = b"GPSTWM1\x00"
COUNTS_MAGIC = b"GPSCNT1\x00"
MANIFEST_MAGIC = b"GPSMAN1\x00"

VALID_KINDS = ("auto", "pts", "pts_timed", "pts_untimed", "gpt", "gpt2", "counts", "manifest")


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
        return _decode_pts_timed(data)
    if force_kind == "pts_untimed":
        return _decode_pts_untimed(data)
    # Regular-file disambiguation matching docs/FORMAT.md §2.2 and src/main.c:cmd_build:
    # untimed .pts is always 8*N (len % 8 == 0); timed .pts is always 36 + 16*N (len % 8 == 4).
    nbytes = len(data)
    if nbytes % 8 == 0:
        return _decode_pts_untimed(data)
    if nbytes % 8 == 4 and nbytes >= 36:
        return _decode_pts_timed(data)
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


def decode_wm(
    section: bytes,
    n: int,
    hdr_t_epoch: int,
    hdr_t_step: int,
    hdr_wm_bits: int,
    hdr_wm_crc32: int,
    min_bucket: int = 0,
) -> dict:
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
    if n <= 100000:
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


def decode_gpt2(data: bytes) -> dict:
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
    if (flags & ~7) != 0:
        raise FormatError(f"unknown .gpt2 flag bits {flags:#x}")
    has_wm = (flags & 1) != 0
    has_slot = (flags & 2) != 0
    has_local_base = (flags & 4) != 0
    if has_slot and not has_wm:
        raise FormatError("unknown .gpt2 flag combination: EPOCH_SLOT requires WM_TIME")
    if has_local_base and not has_slot:
        raise FormatError("unknown .gpt2 flag combination: LOCAL_WM_BASE requires EPOCH_SLOT")
    if not has_slot:
        if data[380:512] != b"\x00" * 132:
            raise FormatError("non-zero reserved bytes in .gpt2 header")
    else:
        if data[404:512] != b"\x00" * 108:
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
    if sb_off != 512 or file_size != len(data):
        raise FormatError("sb_off or file_size mismatch")
    if not (512 <= pyr_off <= dir_off <= pidx_off <= file_size):
        raise FormatError("section offsets out of order")
    if pidx_off != dir_off + 20 * block_count + 8:
        raise FormatError("directory byte length mismatch")
    pidx_end = pidx_off + 32 * pidx_count
    if pidx_end > file_size:
        raise FormatError("pyramid index past EOF")

    if not has_wm:
        if any(v != 0 for v in (wm_off, wm_bytes, t_epoch, t_step, wm_crc, wm_bits)):
            raise FormatError("non-zero WM header fields without WM flag")
        if pidx_end != file_size:
            raise FormatError("trailing bytes after pyramid index")
    else:
        if count == 0 or not (1 <= wm_bits <= 16) or t_step == 0:
            raise FormatError("invalid WM header parameters")
        exp_wm_off = (pidx_end + 63) & ~63
        if wm_off != exp_wm_off or wm_off + wm_bytes != file_size:
            raise FormatError("WM offset/size mismatch")
        if data[pidx_end:wm_off] != b"\x00" * (wm_off - pidx_end):
            raise FormatError("non-zero alignment padding before WM")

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

    # Directory validation
    dir_bytes = data[dir_off:pidx_off]
    if u32_crc(dir_bytes) != dir_crc:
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
    pidx_bytes = data[pidx_off:pidx_end]
    pidx_entries = []
    if pidx_count == 0:
        if pidx_crc != 0 or pyr_off != dir_off:
            raise FormatError("non-empty pyramid data when pidx_count == 0")
    else:
        if u32_crc(pidx_bytes) != pidx_crc:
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

    wm_info = None
    if has_wm:
        wm_info = decode_wm(data[wm_off:file_size], count, t_epoch, t_step, wm_bits, wm_crc, min_bucket=min_bucket)
        times = wm_info["buckets"]  # None for more than 100,000 points: `gpstiles verify` checks their order too
        for i in range(1, count if times is not None else 1):
            if codes[i] == codes[i - 1] and times[i] < times[i - 1]:
                raise FormatError(f"points {i - 1} and {i} at one place are out of time order")
        if has_slot and epoch_slot["t_data_min"] > wm_info["t_max"]:
            raise FormatError("epoch-slot t_data_min exceeds WM t_max")
        if has_local_base:
            first = (epoch_slot["t_data_min"] - slot_start) // t_step
            last = (wm_info["t_max"] - slot_start) // t_step
            if last > 65535:
                raise FormatError("local time base: the last bucket lies outside the epoch slot")
            if (wm_bits, (t_epoch - slot_start) // t_step) != local_time_base(first, last):
                raise FormatError(f"local time base isn't the one for buckets {first}..{last}")

    return {
        "format": "gpt2",
        "flags": flags,
        "count": count,
        "bounds": list(bounds),
        "view_box": list(view_box),
        "max_pixel_count": list(max_px),
        "block_count": block_count,
        "pidx_count": pidx_count,
        "codes": codes if count <= 100000 else None,
        "wm": wm_info,
        "epoch_slot": epoch_slot,
    }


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
    if (flags & ~1) != 0:
        raise FormatError(f"unknown GPSCNT1 flag bits {flags:#x}")
    if data[14:16] != b"\x00\x00" or data[68:76] != b"\x00" * 8:
        raise FormatError("non-zero reserved bytes in GPSCNT1 header")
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
    if not (3 <= raw_len <= 655360):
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
        if body_len == 0 or body_len > 1048576:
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

    nz = decode_pyramid_blob(raw, points, 0x7FFFFFFFFFFFFFFF)
    actual_max = max(nz.values()) if nz else 0
    if actual_max != max_cell:
        raise FormatError(f"GPSCNT1 max_cell mismatch (hdr={max_cell}, actual={actual_max})")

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
    raise FormatError("unrecognized file magic/extension (pass explicit --kind)")


def run_golden_suite(golden_dir: pathlib.Path) -> int:
    manifest = json.loads((golden_dir / "manifest.json").read_text(encoding="utf-8"))
    cases = manifest["cases"]
    if not cases:
        raise AssertionError("empty golden manifest")
    passed = 0
    for case in cases:
        fp = golden_dir / case["file"]
        raw = fp.read_bytes()
        kind = case["kind"]
        if case["expect"] == "ok":
            res = decode_auto(raw, kind, fp.name)
            assert res["format"] == case["format"], (case["name"], res["format"], case["format"])
            assert res["count"] == case["count"], (case["name"], res["count"], case["count"])
            if "pidx_count" in case:
                assert res["pidx_count"] == case["pidx_count"], (case["name"], res["pidx_count"], case["pidx_count"])
            if "codes" in case:
                assert res["codes"] == case["codes"], (case["name"], "codes mismatch")
            if "times" in case:
                assert res["times"] == case["times"], (case["name"], "times mismatch")
            if "buckets" in case:
                assert res["wm"] is not None and res["wm"]["buckets"] == case["buckets"], (case["name"], "wm buckets mismatch")
            if "max_cell" in case:
                assert res["max_cell"] == case["max_cell"], (case["name"], res["max_cell"], case["max_cell"])
            if "codec" in case:
                assert res["codec"] == case["codec"], (case["name"], res["codec"], case["codec"])
            for fk in ("z", "x", "y", "t0", "t1", "generation", "seg_count", "grid_anchor", "grid_step", "rollup_covers", "has_notes"):
                if fk in case:
                    assert res[fk] == case[fk], (case["name"], fk, res[fk], case[fk])
            if "nz_sample" in case:
                for k_str, v in case["nz_sample"].items():
                    assert res["nz_morton"].get(int(k_str), 0) == v, (case["name"], k_str, v)
            passed += 1
        else:
            want_sub = case.get("error_match", "")
            assert want_sub, f"negative golden case {case['name']} missing error_match"
            try:
                decode_auto(raw, kind, fp.name)
            except FormatError as err:
                if want_sub.lower() not in str(err).lower():
                    raise AssertionError(
                        f"golden negative case {case['name']} failed with wrong reason: {err!r} (want substring {want_sub!r})"
                    )
                passed += 1
            else:
                raise AssertionError(f"golden negative case {case['name']} was unexpectedly accepted!")
    print(f"format_ref: {passed}/{len(cases)} golden vectors passed")
    return 0


def main(argv) -> int:
    if len(argv) in (3, 5) and argv[1] == "verify":
        kind = "auto"
        if len(argv) == 5:
            if argv[3] != "--kind" or argv[4] not in VALID_KINDS or argv[4] == "auto":
                sys.stderr.write("usage: format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2|counts]\n")
                return 2
            kind = argv[4]
        fp = pathlib.Path(argv[2])
        try:
            res = decode_auto(fp.read_bytes(), kind, fp.name)
        except FormatError as err:
            sys.stderr.write(f"format_ref: error: {err}\n")
            return 1
        note = " (this file alone: its segments weren't read)" if res["format"] == "manifest" else ""
        print(f"ok format={res['format']} count={res['count']}{note}")
        return 0
    if len(argv) == 3 and argv[1] == "test":
        return run_golden_suite(pathlib.Path(argv[2]))
    sys.stderr.write("usage: format_ref.py verify FILE [--kind pts|pts_timed|pts_untimed|gpt|gpt2] | test GOLDEN_DIR\n")
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

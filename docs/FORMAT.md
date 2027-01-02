# `gpstiles` Binary File Formats (Frozen Specification)

This document is the authoritative byte-level specification for all `gpstiles` binary formats: `.pts`, `.gpt` (v1), `.gpt2` (v2, including `FOR-64`, sparse Morton pyramid, and the `GPSTWM1\0` Wavelet Matrix), `.counts`, `.gpsm`, the sidecar `.gpri`, zones (`.gpzone`) with their tables (`.gpzt`), and the headerless `import --raw` stream.

Independent reference decoder: [`tools/format_ref.py`](../tools/format_ref.py) (stdlib-only Python 3).  
Golden conformance vectors: [`tests/golden/format/`](../tests/golden/format/).

---

## 0. Freeze & Compatibility Policy

1. **Byte order:** Every multi-byte integer and IEEE-754 binary64 floating-point value is **little-endian**.
2. **Checksums:** Every CRC-32 is standard IEEE 802.3 / zlib `crc32(0, data, len)`.
3. **Immutability of frozen layouts:** Any breaking change to a frozen layout requires a new magic string or format version. Additive extensions use previously zero reserved bits/fields only under an explicit feature flag bit documented in this file.
4. **Fail-closed reader rules:** Conformant readers MUST reject:
   - Unknown magic strings or unsupported version numbers.
   - Unknown flag bits (any bit not defined for that format version).
   - Non-zero reserved bytes or non-zero alignment padding bytes.
   - Non-canonical encodings (non-minimal `FOR-64` bit widths, non-zero trailing padding bits, non-canonical LEB128 varints, adjacent zero-run tokens, zero-length runs, non-monotonic keys/entries).
   - Any CRC-32 mismatch, size mismatch, integer overflow, or out-of-bounds offset.

---

## 1. Point Encoding & Time Domain

- **Valid coordinates:** `-180.0 <= lon <= 180.0` and `-85.05112877980659 <= lat <= 85.05112877980659` (both endpoints inclusive; `NaN` and `±Inf` are invalid).
- **Null-island rule:** Exact `(0.0, 0.0)` (including `-0.0` on either axis) is classified as `skipped_zero` (no GPS fix). Single-axis zeros such as `(0.0, 39.9)` or `(-74.0, 0.0)` are valid points.
- **Web Mercator 32-bit world coordinates** (`WORLD = 2^32 = 4294967296.0`, `PI = 3.14159265358979323846`):
  - `x`: if `lon == 180.0`, `x = 0`; else `x = min(UINT32_MAX, floor((lon + 180.0) / 360.0 * WORLD))`.
  - `y`: `y = clamp(floor((1.0 - asinh(tan(lat * (PI / 180.0))) / PI) / 2.0 * WORLD), 0, UINT32_MAX)` (`0` = north edge; parenthesization `lat * (PI / 180.0)` is significant for exact boundary rounding).
- **64-bit Morton (Z-order) code:** Bit `i` of `x` maps to bit `2*i`; bit `i` of `y` maps to bit `2*i + 1`.
  - At zoom `z` (`0 <= z <= 24`), tile `(tx, ty)` owns the top `2*z` bits (`code >> (64 - 2*z)`), and the pixel inside that tile owns the next `16` bits (`(code >> (48 - 2*z)) & 0xFFFF`), where even bits are pixel `px` (`0..255`) and odd bits are pixel `py` (`0..255`, north-to-south).
- **Valid UTC Unix-second timestamp range:** `IMPORT_TIME_MIN = -62135596800` (`0001-01-01T00:00:00Z`) through `IMPORT_TIME_MAX = 253402300799` (`9999-12-31T23:59:59Z`), signed `int64`.

---

## 2. Intermediate `.pts` Format & `import --raw SIZE`

### 2.1 Untimed `.pts`
- Headerless stream of `N` little-endian `uint64` Morton codes (unsorted).
- Exact byte length: `8 * N` (`size % 8 == 0`).

### 2.2 Timed `.pts` (`GPSTPTT\0`)
- Exact byte length: `36 + 16 * N` (`size % 8 == 4`, strictly disjoint from untimed `.pts`).
- 36-byte header followed by `N` little-endian 16-byte records `(uint64 code, int64 ts)`:

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSTPTT\0"` (`47 50 53 54 50 54 54 00`) |
| 8 | 4 | `u32` | `version` | `1` |
| 12 | 4 | `u32` | `record_size` | `16` |
| 16 | 8 | `u64` | `count` | Exact record count `N`; file size MUST equal `36 + 16 * N` |
| 24 | 4 | `u32` | `header_crc32` | `crc32(0, hdr[0..24))` |
| 28 | 8 | bytes | `reserved` | All `0x00` |

- Each record (`16` bytes): `uint64 code` (offset 0), `int64 ts` (offset 8, MUST lie in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]`).
- **Auto-detection (untimed vs timed `.pts`):** Regular files classify by exact file length (`size % 8 == 4` → timed; `size % 8 == 0` → untimed). Stream readers probe the first 64 bytes and recognize a timed stream iff the full 36-byte header validates AND `(count > 0 || total_length == 36)`, so a valid `8*N` untimed `.pts` (e.g., 40 bytes) whose first 36 bytes happen to form a `0`-count timed header is unambiguously read as untimed. A timed stream whose `count` is above `(2^64 - 1) / 16` is refused: no file has so many bytes.
- A `0`-record timed `.pts` (`36` bytes) builds a valid empty untimed `.gpt2` (`flags = 0`, no WM section).

### 2.3 `.pts` with Values (`GPSTPTT\0`, version 2)
A point can have values beside its place and time: up to eight columns of numbers or names. §4.10 says what a column is, how a value becomes a number, and how all of a point's numbers become one, `values`.

- Exact byte length: `60 + 24 * N + L`, where `L` is a multiple of 8, so again `size % 8 == 4`. A reader of version 1 refuses the file.
- 60-byte header, then `N` little-endian 24-byte records `(uint64 code, int64 ts, uint64 values)`, then `L` bytes, the list of columns:

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | As in §2.2 |
| 8 | 4 | `u32` | `version` | `2` |
| 12 | 4 | `u32` | `record_size` | `24` |
| 16 | 8 | `u64` | `count` | Exact record count `N` |
| 24 | 8 | `i64` | `first` | The earliest point's `ts`, in `[IMPORT_TIME_MIN, last]`. `0` if `N == 0` |
| 32 | 8 | `i64` | `last` | The latest point's `ts`, in `[first, IMPORT_TIME_MAX]`. `0` if `N == 0` |
| 40 | 8 | `u64` | `list` | `L`, a multiple of 8 from `80` (a list has at least one column) to `16777216` |
| 48 | 8 | bytes | `reserved` | All `0x00` |
| 56 | 4 | `u32` | `header_crc32` | `crc32(0, hdr[0..56))` |

- The list is that of §4.10 with two differences: `crc32` is simply `crc32(0, list[4..L))`, and the names of a category are in any order (`import` has them in the order in which they came, and `build` puts them in the order of their bytes). A writer gives each name once; a reader needn't look whether it did.
- `first` and `last` are the times of points. Who takes in all points MUST refuse the file if one lies outside of them, or if none has the one or the other.
- What the numbers mean stands at the end of the file, so `build` doesn't take such a file from a pipe: it refuses a stream that begins with such a header, its checksum included.
- `build` makes one `.gpt2` from several such files if their columns are the same in number, order, name, kind, `lowest`, `most` and `decimals`. The names of their categories may differ: the new file has all of them.

### 2.4 Headerless Binary Input Stream (`gpstiles import --raw SIZE`)
- `--raw 16`: contiguous headerless 16-byte little-endian records `(f64 lon, f64 lat)` → writes untimed `.pts`.
- `--raw 24`: contiguous headerless 24-byte little-endian records `(f64 lon, f64 lat, i64 ts)` → writes timed `.pts`.
- `--raw SIZE`, a multiple of 8 from 32 to 512, with at least one `--value` or `--category`: the 24 bytes of `--raw 24` and then `SIZE / 8 - 3` more `f64` fields → writes a `.pts` with values (§2.3).
- Duplicate `--raw` flags on the CLI are rejected with exit code `2`.
- Classification precedence (note: non-finite IEEE-754 `±Inf` is classified as `skipped_malformed` in `--raw`, unlike decimal overflow such as `1e999` in CSV which parses as `±Inf` and lands in `skipped_out_of_range`; all finite coordinates match CSV identically):
  1. Non-finite `lon`/`lat` (`NaN`, `+Inf`, `-Inf`) → `skipped_malformed`.
  2. (`--raw 24` and more) `ts` outside `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]` (e.g. `INT64_MIN` null sentinel) → `skipped_malformed`.
  3. `(0.0, 0.0)` / `(-0.0, 0.0)` → `skipped_zero`.
  4. Coordinates outside `[-180, 180] × [-85.05112877980659, 85.05112877980659]` → `skipped_out_of_range`.
  5. Otherwise projected via C `geo_world_x/y` → `imported`.
- Any trailing `1..raw_bytes-1` bytes at EOF count as `1` `skipped_malformed` row (causing `--strict` to fail atomically with exit `1`).
- A record's fields are counted from 1: longitude, latitude and time are 1 to 3, so the first value is field 4. `--value NAME=FIELD…` and `--category NAME=FIELD…` say which ones become columns; the others are skipped. The same numbers as text, with at most 15 significant digits, give the same `.pts`, byte for byte, if the names are numbered in the order in which the points first use them. The `.gpt2` built from it is the same however they are numbered, as long as each name has a point.
  - A number `x` becomes the nearest whole number of units, `10^-decimals` each, and a half goes away from zero. An `f64` that is the nearest one to a half counts as this half: with two decimals `1.005` becomes 1.01, as the text does, though the `f64` itself lies a little below it. `NaN` is none; `±Inf` is unreadable, like a text that is no number. A column whose range goes beyond `2^51` units on either side of zero is refused: two of its decimals could share an `f64`.
  - A category's field holds the number of a name, `1` for the first one. `0` and `NaN` are none; anything that isn't a whole number from `0` to the column's `most` is unreadable.
- `--names FILE` gives the names that these numbers stand for, and is needed exactly if there is a `--category`: UTF-8 text with one name a line (LF or CRLF), 1 to 200 bytes each and without control characters. The categories come in the order of their options, and an empty line ends the names of each one. Behind the last category it may be missing, or there may be more of them. The file is read after the last record, so whoever writes the records can collect the names on the way. A name that comes twice, more than `most` of them, a name for a category that isn't there, or a record with a number beyond the last name fails the import with exit `1`.
- Regular-file inputs also verify `ftello(in) == st_size` and unchanged `st_size` after streaming so premature EOF or concurrent truncation never publishes an empty/partial `.pts`.

---

## 3. Legacy Flat Format `.gpt` (v1)

File size MUST equal `256 + 8 * count`.

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSTILE\0"` (`47 50 53 54 49 4C 45 00`) |
| 8 | 4 | `u32` | `version` | `1` (`0` = unfinished placeholder) |
| 12 | 4 | `u32` | `header_size` | `256` |
| 16 | 8 | `u64` | `count` | Number of points `N` |
| 24 | 16 | `4 × u32` | `bounds` | `min_x, min_y, max_x, max_y` (all `0` when `N == 0`; else exact `(min(x), min(y), max(x), max(y))` with `min <= max`, which can be all `0` if every point maps to `(0, 0)`) |
| 40 | 200 | `25 × u64` | `max_pixel_count` | Densest pixel count at zooms `0..24` (all `0` iff `N == 0`; else exact per-zoom maximum `1 <= m[z] <= N` and `m[z] >= m[z+1]`) |
| 240 | 16 | `4 × u32` | `view_box` | 5%-trimmed opening box (`cut = N // 20`, widened to 65,536-unit `x>>16`/`y>>16` buckets; all `0` when `N == 0`; v1 verifier also accepts legacy 1% `cut = N // 100`) |
| 256 | `8 * N` | `N × u64` | `points` | Morton Z-order codes sorted non-decreasing (`codes[i] <= codes[i+1]`) |

---

## 4. Out-of-RAM Compressed Format `.gpt2` (v2)

Exact section order and adjacency (no hidden gaps; `0..63` verified `0x00` alignment bytes ONLY before `wm_off` when bit 0 of `flags` is set, and before each further section when bit 3 is):

```text
[0 .. 512)           512-byte Header
[512 .. pyr_off)     FOR-64 Superblocks (B blocks)
[pyr_off .. dir_off) Sparse Dense-Tile Pyramid Blobs (P blobs, z = 24..0)
[dir_off .. pidx_off)Directory (20*B + 8 bytes)
[pidx_off .. pidx_end)Pyramid Index (32*P bytes; pidx_end = pidx_off + 32*P)
[pidx_end .. rest)   1 to 4 further sections (only when flags & 8, see 4.8; else rest = pidx_end)
[rest .. wm_off)     0..63 zero pad bytes (only when flags & 1; wm_off = (rest + 63) & ~63)
[wm_off .. file_size)Optional Wavelet Matrix section GPSTWM1\0 (only when flags & 1)
```

### 4.1 512-Byte Header

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSTILE2"` (`47 50 53 54 49 4C 45 32`) |
| 8 | 4 | `u32` | `version` | `2` (`0` = unfinished placeholder) |
| 12 | 4 | `u32` | `header_size` | `512` |
| 16 | 4 | `u32` | `header_crc32` | `crc32(0, hdr_with_16_19_zeroed, 512)` |
| 20 | 4 | `u32` | `flags` | Bit 0 (`GPT2_FLAG_WM_TIME = 1`): WM present (requires `N > 0`). Bit 1 (`GPT2_FLAG_EPOCH_SLOT = 2`): epoch-grid aligned segment (REQUIRES bit 0). Bit 2 (`GPT2_FLAG_LOCAL_WM_BASE = 4`): the time index counts from inside the slot, §4.6 (REQUIRES bit 1). Bit 3 (`GPT2_FLAG_SECTIONS = 8`): further sections, §4.8. Bit 4 (`GPT2_FLAG_SECONDS = 16`): the points' seconds are known, §4.9 (REQUIRES bit 0). Bits 5..31 MUST be `0` |
| 24 | 8 | `u64` | `count` | Number of points `N` |
| 32 | 16 | `4 × u32` | `bounds` | `min_x, min_y, max_x, max_y` (all `0` when `N == 0`; else exact point bounds) |
| 48 | 16 | `4 × u32` | `view_box` | `view_min_x, view_min_y, view_max_x, view_max_y` (exact 5%-trimmed `cut = N // 20` 65,536-unit bucket box; all `0` when `N == 0`) |
| 64 | 200 | `25 × u64` | `max_pixel_count` | Densest pixel count for zooms `0..24` (all `0` iff `N == 0`; else exact per-zoom maximum) |
| 264 | 4 | `u32` | `sb_keys` | `4096` |
| 268 | 4 | `u32` | `sub_keys` | `64` |
| 272 | 8 | `u64` | `pyr_thresh` | Dense-tile threshold (`4096 <= pyr_thresh <= 131072`; default `131072`) |
| 280 | 8 | `u64` | `block_count` | `B = ceil(N / 4096)` (`0` iff `N == 0`) |
| 288 | 8 | `u64` | `pidx_count` | `P` (`0` iff `N < pyr_thresh`) |
| 296 | 8 | `u64` | `sb_off` | `512` |
| 304 | 8 | `u64` | `pyr_off` | End of superblocks (`== block_offs[B]`), `>= 512` |
| 312 | 8 | `u64` | `dir_off` | End of pyramid blobs, `>= pyr_off` |
| 320 | 8 | `u64` | `pidx_off` | `dir_off + 20 * B + 8` |
| 328 | 8 | `u64` | `file_size` | Exact total file size (`<= INT64_MAX`) |
| 336 | 4 | `u32` | `dir_crc32` | `crc32(0, file[dir_off .. pidx_off))` |
| 340 | 4 | `u32` | `pidx_crc32` | `crc32(0, file[pidx_off .. pidx_off + 32 * P))` (`0` when `P == 0`) |
| 344 | 8 | `u64` | `wm_off` | `0` if `!(flags & 1)`, else `align64(pidx_off + 32 * P)`, or `align64` of the end of the last further section (§4.8) |
| 352 | 8 | `u64` | `wm_bytes` | `0` if `!(flags & 1)`, else `file_size - wm_off == wm_section_bytes(N, wm_bits)` |
| 360 | 8 | `i64` | `t_epoch` | `0` if `!(flags & 1)`. If `flags & 7` is `1`: the earliest point's timestamp `t_min`, in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]`. If it is `3`: the slot's start `E = A + slot_index * 65536 * t_step`. If it is `7`: `E + base * t_step` with the `base > 0` of §4.6 |
| 368 | 4 | `u32` | `t_step` | `0` if `!(flags & 1)`, else `>= 1`. At most `65536` if `flags & 16` (§4.9) |
| 372 | 4 | `u32` | `wm_crc32` | `0` if `!(flags & 1)`, else `crc32(hdr192 \|\| chunk_crcs \|\| chunk_ones)` |
| 376 | 4 | `u32` | `wm_bits` | `0` if `!(flags & 1)`, else canonical minimal width `max(1, bit_width(max_bucket))` in `1..16` |
| 380 | 8 | `i64` | `grid_anchor` | `0` if `!(flags & 2)`, else global grid anchor `A` in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]` |
| 388 | 8 | `i64` | `slot_index` | `0` if `!(flags & 2)`, else signed 65,536-bucket slot index `k`. The slot starts at `E = A + k * 65536 * t_step`, in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]` and without `i64` overflow |
| 396 | 8 | `i64` | `t_data_min` | `0` if `!(flags & 2)`, else earliest actual data timestamp in `[t_epoch, t_max]` whose floor bucket `min_bucket = floor((t_data_min - t_epoch) / t_step)` is occupied with zero points strictly below `min_bucket` |
| 404 | 4 | bytes | `reserved` | All `0x00` (and bytes `380..403` MUST also be `0x00` whenever `!(flags & 2)`) |
| 408 | 96 | `4 × 24` | `sections` | The list of further sections, §4.8. All `0x00` if `!(flags & 8)` |
| 504 | 8 | bytes | `reserved` | All `0x00` |

### 4.2 `FOR-64` Superblocks (`[512 .. pyr_off)`)
Superblock `b` (`0 <= b < B`) stores `n = min(4096, N - 4096*b)` sorted `uint64` codes across `nsb = ceil(n / 64)` sub-blocks (`1 <= nsb <= 64`):
1. `rel_offs[nsb]` (`nsb × u16` LE): byte offsets of each sub-block from the start of the superblock (`rel_offs[0] == 2 * nsb`, strictly increasing, final sub-block ends at exact superblock byte length `block_offs[b+1] - block_offs[b]`).
2. Sub-block `s` holding `m = min(64, n - 64*s)` sorted keys `k[0..m)`:
   - `base` (`u64` LE): `k[0]`.
   - `bw` (`u8`): exact minimal bit width `bit_width(k[m-1] - k[0])` (`0..64`; `0` iff `m == 1` or all keys equal `base`).
   - `packed` (`ceil((m - 1) * bw / 8)` bytes): `m - 1` deltas `k[j] - base` (`j = 1..m-1`), LSB-first packed; any unused high bits in the final byte MUST be `0`.
   - Canonical checks: `k[0] >= prev_subblock_last`, `k[j] >= k[j-1]`, no `base + delta` wraparound, `max_delta` actually requires `bw` bits (`bw == 0` or `max_delta >= 2^(bw-1)`), and `crc32(0, sb_bytes) == block_crcs[b]`.

### 4.3 Directory (`[dir_off .. pidx_off)`, `20*B + 8` bytes)
Three contiguous little-endian arrays:
1. `first_keys[B]` (`8 * B` bytes, `u64`): first key of superblock `b` (non-decreasing).
2. `block_offs[B + 1]` (`8 * (B + 1)` bytes, `u64`): byte offsets of superblocks (`block_offs[0] == 512`, `block_offs[B] == pyr_off`, each block length in `[for64_min_bytes(n), for64_max_bytes(n)]`).
3. `block_crcs[B]` (`4 * B` bytes, `u32`): CRC-32 of each superblock.

### 4.4 Sparse Dense-Tile Pyramid & Pyramid Index (`[pyr_off .. dir_off)` and `[pidx_off .. pidx_end)`)
- Every tile `(z, tx, ty)` with `count >= pyr_thresh` (and no other tile) MUST have an entry in `pidx` (`32` bytes each, sorted strictly ascending by `tile_key`; when `P > 0`, `pidx[0]` MUST be root tile `0/0/0` with `tile_key == 0` and `tile_points == N`, and `P <= floor(N / pyr_thresh) * 25`):
  - `tile_key` (`u64` at +0): `(uint64(z) << 48) | interleave_2z(tx, ty)` where `(tile_key >> 53) == 0`, `z ∈ [0, 24]`, and `prefix < 4^z`.
  - `file_off` (`u64` at +8): byte offset inside `[pyr_off, dir_off)`.
  - `tile_points` (`u64` at +16): exact total point count (`pyr_thresh <= tile_points <= N`).
  - `comp_len` (`u32` at +24): compressed blob byte length (`1 <= comp_len <= 655360`).
  - `blob_crc32` (`u32` at +28): `crc32(0, blob)`.
- **Blob physical layout:** Blobs in `[pyr_off, dir_off)` MUST be stored contiguously in **zoom-descending (`z = 24` down to `0`), prefix-ascending** order, starting at exact `pyr_off` and ending at exact `dir_off` with zero gaps and zero overlaps.
- **Blob token stream** (covers all `65,536` pixels of the tile in **16-bit Morton cell order** `c = 0..65535`):
  - Sequence of canonical unsigned LEB128 varints (no trailing `0x00` continuation bytes; `<= 10` bytes, value `<= UINT64_MAX`):
    - Even `t = count << 1` (`count >= 1`): emits 1 non-zero cell of value `count` (`t == 0` is forbidden, `count <= max_pixel_count[z]`).
    - Odd `t = (zrun << 1) | 1` (`zrun >= 1`): emits a **maximal** run of `zrun` consecutive zero cells (two odd tokens MUST NOT be adjacent).
  - Total cells emitted MUST equal `65,536`, every cell MUST equal the exact count of superblock codes falling in that pixel, total sum MUST equal `tile_points`, and all `comp_len` bytes MUST be consumed cleanly.

### 4.5 Optional Wavelet Matrix (`GPSTWM1\0`, `[wm_off .. file_size)`)
Present iff `(flags & 1) != 0` (which requires `N > 0`, `wm_bits ∈ [1, 16]`, `t_step >= 1`). `wm_off = (rest + 63) & ~63` with all bytes in `[rest .. wm_off)` equal to `0x00`, where `rest` is the end of the last further section (§4.8), or `pidx_end = pidx_off + 32 * P` where there is none.

Let `L = floor(N / 448) + 1` (`lines_per_level`) and `C = ceil(L / 64)` (`chunks_per_level`):

1. **192-byte WM Header (`[wm_off .. wm_off + 192)`):**

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSTWM1\0"` (`47 50 53 54 57 4D 31 00`) |
| 8 | 4 | `u32` | `line_bits` | `448` |
| 12 | 4 | `u32` | `chunk_lines` | `64` |
| 16 | 8 | `u64` | `n` | Must equal `.gpt2` `count` (`N > 0`) |
| 24 | 8 | `u64` | `lines_per_level` | `floor(N / 448) + 1` |
| 32 | 8 | `i64` | `t_min` | Must equal header `t_epoch` and lie in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]` |
| 40 | 8 | `i64` | `t_max` | `t_min <= t_max <= IMPORT_TIME_MAX` |
| 48 | 4 | `u32` | `max_bucket` | `floor((t_max - t_epoch) / t_step)`; MUST satisfy `max_bucket <= 65535`, `max_bucket < 2^wm_bits`, AND canonical minimal `wm_bits == max(1, bit_width(max_bucket))` (`1` when `max_bucket == 0`) |
| 52 | 12 | bytes | `reserved` | All `0x00` |
| 64 | 128 | `16 × u64` | `zeros[16]` | `zeros[lv] <= N` for `0 <= lv < wm_bits`; `0` for `lv >= wm_bits` |

2. **Point ordering & level permutation algorithm:**
   - Input points `(code, ts)` are sorted ascending by `(code, ts)` (equal Morton codes tie-break ascending by raw `int64` timestamp; points with values are sorted by code, then by the time as far as the file knows it, then by `values`: §4.10). Each point `i ∈ [0, N)` receives quantized bucket `b_0[i] = floor((ts[i] - t_epoch) / t_step) ∈ [0, max_bucket]`.
   - At level `lv` (`0` = MSB bit `wm_bits - 1` down to `wm_bits - 1` = LSB bit `0`), bit `i` of bitvector `lv` is `(b_lv[i] >> (wm_bits - 1 - lv)) & 1`.
   - `zeros[lv]` is the count of `0`-bits in level `lv`. After emitting level `lv`, sequence `b_{lv+1}` is formed by **stable-partitioning** all entries with bit `0` (in original relative order, positions `[0 .. zeros[lv])`) before all entries with bit `1` (in original relative order, positions `[zeros[lv] .. N)`).
   - **Domain & endpoint invariants:** Let `min_bucket = floor((t_data_min - t_epoch) / t_step)` when `(flags & 2) != 0`, else `0`. Every encoded symbol MUST satisfy `min_bucket <= b <= max_bucket` (zero points strictly below `min_bucket` or strictly above `max_bucket`), AND both endpoint buckets `min_bucket` and `max_bucket` MUST appear at least once in `[0, N)`.
3. **Bitvector levels (`wm_bits * L * 64` bytes):**
   - Level `lv` contains `L` 64-byte `wm_line` structs:
     - `prefix1` (`u64` LE): cumulative count of `1`-bits in positions `[0 .. 448 * li)`.
     - `w[7]` (`7 × u64` LE): `448` packed bits (bit `k` of line `li` is `(w[k >> 6] >> (k & 63)) & 1`).
     - Any padding bits at positions `>= N` in the final line MUST be `0`.
     - For `li == 0`: `prefix1 == 0`. For the sentinel position `N`: `rank1(lv, N) == N - zeros[lv]`.
4. **`chunk_crcs` (`wm_bits * C * 4` bytes, `u32` LE):** CRC-32 of each 64-line (4 KiB; last chunk may have fewer lines) chunk.
5. **`chunk_ones` (`wm_bits * C * 2` bytes, `u16` LE):** Exact sum of `1`-bits inside each chunk; for every chunk `ci` in level `lv`, `line[ci*64].prefix1` MUST equal `sum_{j < ci} chunk_ones[lv][j]`, and the chunk's actual `popcount` MUST equal `chunk_ones[lv][ci]`.
6. **Metadata integrity:** `header.wm_crc32` MUST equal `crc32(hdr192 || chunk_crcs || chunk_ones)`.

### 4.6 Local Time Base (`flags & 4`)
With a slot and without this bit (`flags & 7 = 3`) the time index counts its buckets from the slot's start `E`, so a file far into its slot needs up to 16 bits per point even for a few hours of data. With this bit (`flags & 7 = 7`) it counts from bucket `base` of the slot instead: NYC's taxis of January 2010 on the grid `2009-01-01 / 30 min` lie in buckets `17520..19007`, which takes 15 bits from the slot's start and 11 from `base = 17408`.

Let `lo = floor((t_data_min - E) / t_step)` and `hi = floor((t_max - E) / t_step)`, the first and the last bucket of the slot that hold data (`0 <= lo <= hi <= 65535`), and for a width `w` let `start(w) = lo - (lo mod 2^(w - 1))`. Then:

- `wm_bits` is the smallest `w >= 1` with `hi - start(w) < 2^w`, `base = start(wm_bits)` and `t_epoch = E + base * t_step`.
- Every other rule of §4.1 and §4.5 holds unchanged, counted from `t_epoch`: `max_bucket = hi - base`, `min_bucket = lo - base`.
- The bit MUST be set only when `base > 0`. A reader MUST recompute `wm_bits` and `base` from `t_data_min` and `t_max`, and reject a file that differs.
- A writer SHOULD set it whenever `base > 0`. Without it, `t_epoch = E` stays valid for every slot file (all of them before this flag existed).

`base` is a multiple of `2^(wm_bits - 1)` so that a histogram over many segments stays exact and cheap: its bins, `2^s` buckets wide and counted from `E`, never begin inside a node of a segment's index.

### 4.7 Fingerprint

128 bits that say whether two files are the same, without reading all of either: they are computed from the header and the indexes, which have a CRC-32 of every other piece in them. `gpstiles verify` prints them (`fp=`, first `fp1`, then `fp2`, 16 hexadecimal digits each), a `.gpsm` has those of its files (§6.2), and a sidecar those of what it belongs to (§7). They find mistakes, not forgeries: whoever wants two files with the same fingerprint can make them. Further sections (§4.8) are part of it through their records in the header, each with a CRC-32 of its own.

All arithmetic is on `u64` and wraps around. A state `(a, b)` takes one word `v` after the other, and at the end gives the fingerprint:

```text
mix(x):   x ^= x >> 30;  x *= 0xbf58476d1ce4e5b9;  x ^= x >> 27;  x *= 0x94d049bb133111eb;  return x ^ (x >> 31)
take(v):  a = mix(a ^ v);  b = mix(b + v + 0x9e3779b97f4a7c15)
end:      fp1 = mix(a ^ (b >> 13));  fp2 = mix(b ^ (a << 7))
```

| Of | `a`, `b` at the start | The words, in this order |
|---|---|---|
| a `.gpt2` | `0xcbf29ce484222325`, `0x243f6a8885a308d3` | The header as 64 words. `B`. For each superblock: `first_keys[i]`, then `block_crcs[i] << 32 \| (block_offs[i+1] - block_offs[i])`. `P`. For each dense tile: `tile_key`, then `blob_crc32 << 32 \| comp_len`. Without a time index: `0`. With one: `1`, then the `a` and the `b` of its own state (the next row), which has no end step |
| its time index | `0x517cc1b727220a95`, `0x9e3779b97f4a7c15` | `N`, `t_epoch`, `t_step`, `wm_bits`, `max_bucket`, `zeros[0 .. wm_bits)`. For each chunk of each level: `chunk_crc << 32 \| chunk_ones` |
| a `.gpsm` | `0x736f6d6570736575`, `0x646f72616e646f6d` | The header as 64 words. `K`. For each entry, a rollup's last: its first 64 bytes as 8 words, without the second one (`t_epoch`) |
| a `.gpzone` | as a `.gpt2` | The header as 8 words |

### 4.8 Further Sections (`flags & 8`)

A file can carry more than §4.1 to §4.6 describe: up to four sections between the pyramid's index and the time index. A reader that doesn't know one leaves it aside and answers everything as before. So a new kind needs no new version.

**The list** is in the header, bytes `408..503`: four records of 24 bytes.

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 4 | bytes | `name` | Four letters `A` to `Z`. No name twice |
| 4 | 4 | `u32` | `crc32` | Of what the section's own rules say. It MUST vouch for the whole section, at least through other checksums that it covers |
| 8 | 8 | `u64` | `offset` | `align64(pidx_end)` for the first, `align64(offset + size of the one before)` for the others |
| 16 | 8 | `u64` | `size` | `>= 1`; the section ends inside the file |

- `flags & 8` is set exactly when the first record is used. Unused records are all `0x00` and come last.
- The `0..63` bytes before each section are `0x00`. In a file without times the last section ends the file.
- A reader MUST check all of this for every record, also for names that it doesn't know. (One that has only parts of the file, §7.6, can't check the bytes between them.) `gpstiles verify` checks the rest of such a file and then says that it can't be checked: it can't vouch for bytes that it doesn't understand.
- A file without further sections is what it was before this flag existed, byte for byte. Readers from before refuse a file with them (an unknown flag).

**`TORD`: the points once more, in the order of their times** (REQUIRES bit 0). §4.2 has the points in the order of their places. One hour of a large city is spread over all superblocks of the city there, and in `TORD` it lies in one piece. A writer MUST store the same points in both, so a reader may answer a question from either.

Let `M = max_bucket + 1` (§4.5), and `c[k]` the number of points in bucket `k` (`0 <= k < M`), counted from `t_epoch` as in the time index. The section holds, one right behind the other:

1. **Superblocks** as in §4.2: the codes of bucket 0 in ascending order, then those of bucket 1, and so on. Every bucket begins a superblock of its own, and all of its superblocks but the last hold 4,096 codes. So there are `B' = sum of ceil(c[k] / 4096)` superblocks, and none for an empty bucket.
2. **A directory** as in §4.3 (`20 * B' + 8` bytes): `first_keys[B']`, `block_offs[B' + 1]` (from the start of the file; `block_offs[0] == offset`, `block_offs[B']` is where this directory begins), `block_crcs[B']`. `first_keys` don't descend within a bucket.
3. **`ends[M]`** (`8 * M` bytes, `u64`): `ends[k] = c[0] + ... + c[k]`, so `ends[M - 1] == N`.

`crc32` in the record covers the directory and `ends`. `B'` is stored nowhere: a reader finds `ends` at `offset + size - 8 * M` and computes it. The section has no byte beyond these three parts, so a `size` below `8 * M + 20 * B' + 8` is invalid.

When it opens a file, a reader that uses `TORD` checks the tables: the CRC-32, that `ends` doesn't descend and ends with `N`, that each superblock has a length that is possible for its number of codes, and the order of `first_keys`. When it uses a superblock, it checks that against its CRC-32, its encoding, its `first_key` and the next one in the same bucket, which its last code MUST NOT exceed: a reader counts a superblock as a whole when these two are inside a box. What it can't see without reading everything is whether both orders hold the same points.

**The points are those of §4.2 with the times of §4.5.** The pyramid and `TORD` are made from them. A program that writes a new file from this one takes the points from there and makes the others anew. Where `TORD` says something else under right checksums, the file was written wrongly, and a reader that asks `TORD` gives a wrong number. `gpstiles verify` finds that: for each bucket it makes a 64-bit number from the codes in their order, once from either side, and compares the two. Two different lists have the same number by accident once in 2⁶⁴ times; it is no protection against somebody who looks for such lists. A tile's total is known from §4.2 and §4.5 in any case, so a reader SHOULD refuse a tile for which `TORD` gives another. (That doesn't find points in the wrong pixels of the right tile.)

### 4.9 The Points' Seconds (`flags & 16`)

The time index knows in which time step a point is: `b = floor((ts - t_epoch) / t_step)`. With this bit the file knows the rest, too, `s = (ts - t_epoch) mod t_step`, and with it each point's own time `ts = t_epoch + b * t_step + s`. It REQUIRES bit 0 and `t_step <= 65536`.

- With `t_step == 1` there is nothing more to store: every `s` is `0`, and the file MUST NOT have a section `SECS`.
- With a longer step it MUST have one. Without this bit it MUST NOT.

**`SECS`** (§4.8) holds the `N` numbers `s`, each in `R = bit_width(t_step - 1)` bits (`1..16`), one right behind the other, LSB-first packed like the deltas of §4.2: bit `k` of a chunk's `i`-th number (`i` from `0`) is bit `(i * R + k) mod 8` of the chunk's byte `floor((i * R + k) / 8)`. In a file that has `TORD`, too, either section may come first.

**Their order** is that of the time index's lowest level (§4.5), where the walk that finds a point's bucket ends: the buckets by their numbers with the `wm_bits` bits reversed, and the points of a bucket by place (§4.2). With `wm_bits == 3` these are buckets 0, 4, 2, 6, 1, 5, 3, 7. So a reader that knows a point's bucket knows where its second is, and the seconds of one bucket lie in one piece.

**Chunks.** `SECS` is a row of chunks of 4,096 bytes, numbered from `0`. Each holds `V = floor(32736 / R)` numbers in its first 4,092 bytes, then its CRC-32 (`u32`). `offset` is the first chunk's place, and `size == 4096 * ceil(N / V)`: the last chunk is as long as the others. There are at most `2^32` chunks. All bits that hold no point's number are `0`: those behind the `V`-th number of a chunk, and the numbers behind the `N`-th.

**Checksums.** Let `p[j]` be the CRC-32 of the first 4,092 bytes of chunk `j`. The section's `crc32` in the header is the CRC-32 of the list `p[0], p[1], ...` (`u32` each). The CRC-32 at the end of chunk `j` goes over its first 4,092 bytes and then over two more numbers that aren't stored there: the section's `crc32` and `j` (`u32` each). So a chunk of another file, or one from another place, doesn't pass for the right one, although a reader looks at no other chunk.

**What else MUST hold**, and `gpstiles verify` checks:
- every `s < t_step` (a reader that uses a number checks that, too);
- the points of one place and one bucket are in the order of their seconds;
- the earliest point's time is `t_epoch`, or `t_data_min` in a file with an epoch slot (`flags & 2`), and the latest one's is `t_max` (§4.5), to the second. Readers take these two from the header without looking at the points; only `verify` compares them, as it alone compares `TORD` with the points.

**What counts.** A window from `t0` to `t1`, both included, holds the points with `t0 <= ts <= t1`. In a file without this bit a point has the time at which its step begins, `t_epoch + b * t_step`. A `.gpsm` (§6) knows its points' seconds if all of its segments do. If only some do, all points have the times at which their steps begin, so that one rule holds for the whole.

### 4.10 The Points' Values (`VALS`)

Points can have more than a place and a time: a speed, a kind of ship, a fare. The section `VALS` (§4.8; it REQUIRES bit 0) has one to eight columns, each of numbers or of names (a *category*).

**A number for each value.** In the file every value is a whole number `x` from `0` to the column's `most`.
- `0` means that the point has no value here.
- In a column of numbers with `decimals = d`, `x >= 1` stands for `(lowest + x - 1) / 10^d`. With `lowest = -5` and `d = 1`, `1` is -0.5 and `6` is 0.0.
- In a category `x >= 1` stands for its `x`-th name.

**A point's numbers as one.** A column takes `bit_width(most)` bits, and all columns together at most 64. Side by side, the first column in the highest of these bits and zeros above it, they are one number of 64 bits, `values`. It is what `.pts` stores (§2.3), and it completes the order of the points: those with the same code whose time is the same, as far as the file knows it (the bucket, or with bit 4 the second), are in ascending order of `values`. So the same points always make the same file.

The section holds, one right behind the other, the list of columns, pages, and blocks.

**1. The list of columns** (`L` bytes: a multiple of 8, at most `16777216`):

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 4 | `u32` | `crc32` | See *Checksums* |
| 4 | 4 | `u32` | `columns` | `C`, `1 .. 8` |
| 8 | 4 | `u32` | `size` | `L` |
| 12 | 4 | bytes | `reserved` | All `0x00` |
| 16 | `64 * C` | | | A record for each column |

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 32 | bytes | `name` | 1 to 32 of `a-z 0-9 _`, a letter first, then `0x00`. No two columns have the same, and none is called `lon`, `lat`, `time`, `time_utc`, `x`, `y`, `row` or `geometry`: a table of points has these already |
| 32 | 8 | `i64` | `lowest` | Numbers: from `-2^62` to `2^62`. Category: `1` |
| 40 | 4 | `u32` | `most` | Numbers: the largest `x`, `>= 1`. Category: how many names it may have, `1 .. 1048575` |
| 44 | 4 | `u32` | `names` | Category: how many it has, `0 .. most`. Numbers: `0` |
| 48 | 4 | `u32` | `names_bytes` | The size of its names below |
| 52 | 1 | `u8` | `kind` | `1` numbers, `2` category |
| 53 | 1 | `u8` | `decimals` | Numbers: `0 .. 9`. Category: `0` |
| 54 | 10 | bytes | `reserved` | All `0x00` |

Behind the records are the names of the first category, then those of the second, and so on: for each its size in bytes (LEB128, `1 .. 200`) and the name (UTF-8 as in §8.2). A category's names are in ascending order of their bytes, a name before all longer ones that begin with it, and no name comes twice. Then `0 .. 7` bytes `0x00`. A name that no point has is allowed.

No sum may be too large for 64 bits: for each column `N * most` MUST be below `2^64`, and `N` times the larger one of `|lowest|` and `|lowest + most - 1|` below `2^63`.

**2. Blocks.** A column's numbers stand in blocks beside the superblocks: block `b` by place has the numbers of superblock `b` (§4.2), in the order of its points. If the file has `TORD`, there is another block for each of its superblocks. So a column has `B + B'` blocks, and `B' = 0` without `TORD`.

A block of `n <= 4096` numbers is `F = ceil(n / 64)` frames of 64 points (the last one can have fewer). If all its numbers are the same, it has no bytes at all: its entry (below) says everything. Else let `least` and `most` be the smallest and the largest number that isn't `0`. The block is:

1. A byte for each frame: its width `w` (`0 .. 32`) in bits 0 to 5, `0` in bit 6, and in bit 7 whether the frame is *mixed*: at least one of its points has no value.
2. For each frame its base, the smallest of its numbers that isn't `0`, as `base - least` in `bit_width(most - least)` bits (`0` for a frame without values), packed as in §4.9 and filled up with zero bits to `ceil(F * bit_width(most - least) / 8)` bytes.
3. For each frame `w` words. With `y = x - base`, or in a mixed frame `y = x - base + 1` and `y = 0` for a point without a value, `w` is the `bit_width` of the largest `y`. Word `j` holds bit `j` of every `y`: that of the frame's `k`-th point in bit `k`. A word has 8 bytes, or in a last frame with `p < 64` points `ceil(p / 8)`; bits without a point are `0`.

So a condition or a sum is answered for 64 points at a time with a few operations on whole words, and nothing is unpacked.

**3. Pages.** A page of 4,096 bytes describes up to 170 blocks of one column that follow one another in one of the two orders:

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | `u64` | `first` | Where its first block begins in the file. The others follow without gaps |
| 8 | `170 × 24` | | `entries` | All `0x00` behind the last block of the order |
| 4088 | 4 | bytes | `reserved` | All `0x00` |
| 4092 | 4 | `u32` | `crc32` | See *Checksums* |

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 2 | `u16` | `size` | Bytes of the block, at most `16704`. `0` exactly if all its numbers are the same |
| 2 | 2 | `u16` | `none` | Points without a value |
| 4 | 4 | `u32` | `crc32` | Of the block's bytes. `0` if it has none |
| 8 | 4 | `u32` | `least` | The smallest number that isn't `0`, or `0` if all are |
| 12 | 4 | `u32` | `most` | The largest one |
| 16 | 8 | `u64` | `sum` | Numbers: the sum of all. Category: bit `(x - 1) mod 64` is `1` for each `x >= 1` in the block |

Page `floor(b / 170) * C + c` (counted from 0) is about block `b` by place of column `c`. With `P = ceil(B / 170) * C` pages by place, page `P + floor(b / 170) * C + c` is about block `b` by time. The blocks lie in the order of their pages: the first one begins where the last page ends, and the last one ends the section.

**Checksums** are as in §4.9. The list is chunk `0`, without its first four bytes, and the first 4,092 bytes of page `j` are chunk `j + 1`. The section's `crc32` in the header is the CRC-32 of the list of all chunks' CRC-32s (`u32` each). The one that is stored with a chunk goes over the chunk, then over the section's `crc32` and the chunk's number. A page vouches for its blocks.

**What a reader checks.** When it opens the file: the list, and that all pages have room in the section. When it uses a page: its CRC-32, that its reserved bytes are `0x00`, and that its first block begins in the section. When it uses an entry, also if it needs nothing but the entry: that it can be as it is, and that the block lies in the section. When it uses a block: its CRC-32 and its frames; and of each number that goes into its answer, that the column can have it: that it isn't larger than the column's `most`, or in a category than its `names` (with `base` it can be more than 32 bits have room for). For a block of `n` points, `v = n - none` of them with a value, an entry can be as it is if

- `none <= n`, `size <= 16704`, and `crc32` is `0` if `size` is;
- with `v = 0`: `size`, `least`, `most` and `sum` are `0`;
- else: `1 <= least <= most`, `most` is not larger than the column's largest number, and `size` is `0` exactly if `none` is `0` and `least = most`;
- numbers: `sum` is from `(v - 1) * least + most` to `(v - 1) * most + least`;
- category: `sum` has the bits of `least` and of `most`, none that no number between them has, and at most `v` bits; and with `v = 1`, `least = most`.

A block's frames can be as they are if their widths add up to its size, no base is above `most - least`, and no width is above `bit_width(most - least)`, or in a mixed frame `bit_width(most - least + 1)`. With `none = 0` no frame is mixed.

The numbers in a block's bytes can still be others than its entry says. A reader MUST NOT answer with one that the column can't have: a number larger than the column's largest one, or than `names`, is damage. So is an answer about `v` points with a value whose least number comes out as `0`, or whose sum isn't from `(v - 1) * least + most` to `(v - 1) * most + least`, with the least and the largest number of the answer itself. `gpstiles verify` finds every such mistake: it makes each block anew from its numbers and compares it byte for byte with the one in the file, together with its entry, and it checks the order of points with the same code and time. With `TORD` it compares both orders, values included.

### 4.11 Tracks (`TRAK`)

A file has its points by place. With `TRAK` (§4.8) it has them once more, name by name of one category: a ship's number, a taxi's, an animal's. Each name's points are in the order of time, so what one ship did lies in one piece of the file, and a walk over all points meets each ship only once.

A file with `TRAK` MUST know its points' seconds (`flags & 16`, §4.9) and have `VALS` (§4.10), and its last point is at most `2^32 - 2` seconds later than its first one. The points' order is: the number that stands for the name (`0`, no name, comes first), time, code, `values`.

The section holds, one right behind the other:

**1. A head** of 16 bytes: `crc32` (`u32`), the category's place in the list of columns (`u32`, counted from 0), and 8 bytes `0x00`.

**2. Where each name begins.** There are `K = ceil((names + 1) / 510)` pages of 4,096 bytes for the numbers `0 .. names`:

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | `511 × 8` | `u64` | `begin` | On page `k`: how many points come before the first one of the number `510 k`, of `510 k + 1`, up to `510 k + 510`. Behind `names` it is `N` everywhere. So the page of a name also says where the name ends |
| 4088 | 4 | bytes | `reserved` | All `0x00` |
| 4092 | 4 | `u32` | `crc32` | See *Checksums* |

**3. Pages and blocks** as in §4.10, for one order with `ceil(N / 4096)` blocks: each has 4,096 points, the last one what is left. The columns are:

| Column | A point's number in it | Largest |
|---|---|---:|
| second | Its time, counted in seconds from the file's first point, plus 1. Never `0` | the last point's |
| x, y | The `x` and the `y` of its place (§1): the even and the odd bits of its code. `0` is a place here, too, and `none` says how many points have it | `2^32 - 1` |
| all columns of `VALS` in their order, but not the names' own | As there | as there |

**Checksums** are as in §4.10. The head without its first four bytes is chunk `0`, and the first 4,092 bytes of page `j` are chunk `j + 1`, with the `K` pages of part 2 first.

**What a reader checks.** When it opens the file: the head, the time between the first and the last point, and that all pages have room in the section. When it uses a page of part 2: its CRC-32, that its reserved bytes are `0x00`, that its numbers don't descend, that the first one is `0` or, from page 1 on, the last one of the page before, that none is above `N`, and that the last name ends with `N`. For the other pages and the blocks §4.10 holds.

**The points are those of §4.2 with the times of §4.9 and the values of §4.10.** A program that writes a new file from this one takes them from there. `gpstiles verify` also checks what a reader can't see: that the points are in their order, and that they are the same as by place. For the last it makes a 64-bit number of each point's code, second and `values`; those of all points must add up to the same in both orders.

---

## 5. Numerical `.counts` Tile Wire Format (`GPSCNT1`)

Served by `GET/HEAD /tiles/{id}/{z}/{x}/{y}.counts[?t0=&t1=&where=&of=&v=]` with `Content-Type: application/vnd.gpstiles.counts` and **no** `Content-Encoding` header (compression is internal to the format so HTTP proxies never strip or re-encode bytes). Exact byte length MUST equal `80 + body_len`.

### 5.1 80-Byte Little-Endian Header

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSCNT1\0"` (`47 50 53 43 4E 54 31 00`) |
| 8 | 2 | `u16` | `header_size` | `80` |
| 10 | 1 | `u8` | `cell_order` | `1` (16-bit Morton order: even bits `px`, odd bits `py`, `py = 0` north; identical to `.gpt2` pyramid) |
| 11 | 1 | `u8` | `codec` | `0` = raw token stream, `1` = RFC 1950 zlib of token stream. **Deterministic rule:** `codec = (raw_len > 64) ? 1 : 0` |
| 12 | 1 | `u8` | `z` | Tile zoom `0..24` |
| 13 | 1 | `u8` | `flags` | Bit 0 (`HAS_TIME = 1`): time-filtered tile. Bit 1 (`HAS_SUMS = 2`): with what the points' values add up to (§5.3). All other bits MUST be `0` |
| 14 | 1 | `u8` | `decimals` | With `HAS_SUMS` the values' decimals, `0..9`; else `0` |
| 15 | 1 | byte | `reserved` | `0x00` |
| 16 | 4 | `u32` | `x` | Tile X coordinate (`< 2^z`) |
| 20 | 4 | `u32` | `y` | Tile Y coordinate (`< 2^z`) |
| 24 | 8 | `i64` | `t0` | Request `t0` echoed back when `flags & 1` (`t0 <= t1`); `0` when `!(flags & 1)` |
| 32 | 8 | `i64` | `t1` | Request `t1` echoed back when `flags & 1` (`t0 <= t1`); `0` when `!(flags & 1)` |
| 40 | 8 | `u64` | `points` | Exact sum of all `65,536` pixel counts (equals `X-Points`) |
| 48 | 8 | `u64` | `max_cell` | Exact maximum single pixel count across all `65,536` cells |
| 56 | 4 | `u32` | `raw_len` | Uncompressed token stream byte length (`3 <= raw_len <= 655360`; with `HAS_SUMS` `<= 1310720`) |
| 60 | 4 | `u32` | `raw_crc32` | `crc32(0, raw_tokens, raw_len)` |
| 64 | 4 | `u32` | `body_len` | Body length after header (`== raw_len` when `codec == 0`; `1 <= body_len <= 1,048,576` when `codec == 1`, with `HAS_SUMS` `<= 2,097,152`) |
| 68 | 8 | `i64` | `base` | With `HAS_SUMS` what every value is counted from, `-2^62..2^62` (§5.3); else `0` |
| 76 | 4 | `u32` | `header_crc32` | `crc32(0, hdr[0..76))` |

### 5.2 Token Stream & Fail-Closed Rules
- Uses the exact `.gpt2` pyramid token codec (§4.4): canonical unsigned LEB128 varints over all `65,536` Morton cells `c = 0..65535`:
  - Even `t = count << 1` (`1 <= count <= 2^63 - 1`): emits 1 non-zero cell (`t == 0` forbidden).
  - Odd `t = (zrun << 1) | 1` (`zrun >= 1`): emits a **maximal** zero run (adjacent odd tokens forbidden).
- When `codec == 1`, the body MUST be a single complete RFC 1950 zlib stream with zero trailing bytes whose decompressed length equals `raw_len`.
- Dataset color-scale maxima (`max_pixel_count[0..24]`) are intentionally omitted from `GPSCNT1` (published in `/api/datasets/{id}/tilejson.json`) so timed `.counts` tiles remain pure data.
- Conformant readers MUST reject all violations listed above plus `N1–N11` golden vectors (`counts_n1..counts_n11`).

### 5.3 What the Points' Values Add Up To (`HAS_SUMS`)
`?of=COLUMN` names one of the points' columns (§4.10). With one of numbers the tile counts only points that have a number in it, and also says what these numbers add up to, pixel by pixel:

- Each number is `(base + v) / 10^decimals`, with a whole `v` from 0 to 4,294,967,294.
- Directly behind the tokens of the 65,536 cells stands one canonical unsigned LEB128 for each cell that isn't empty, in the same order: the sum of its points' `v`, at most `count * 4,294,967,294` and below `2^64`, so it has ten bytes at most. Here `0` is allowed. Nothing follows, and empty cells have none.
- So the numbers in a cell add up to `(count * base + sum) / 10^decimals`; divided by `count`, that is their average.
- `COLUMN` can also be a category. Then a cell's `count` is how many of its points have a name, and the sum how many different names these are, from 1 to `count`; `base` and `decimals` are `0`. The header doesn't say which kind of column it is: whoever has only the answer can check `sum <= count * 4294967294` as for numbers, and whoever has asked for a category also `1 <= sum <= count`. Such sums of several cells can't be added up: a ship that comes through two of them is in both.
- `raw_len` and `raw_crc32` cover the tokens and the sums. The rule for `codec` stays.
- Readers MUST reject one sum too few or too many, a sum that so many points can't have, `decimals > 9`, a `base` outside of its limits, and either of the two fields without the flag (`counts_n12..counts_n27`). A reader from before this flag refuses such a tile, as it refuses every flag that it doesn't know; it never takes a sum for a count.

---

## 6. Opt-In Segment Manifest Format `.gpsm` (`GPSMAN1\0`)

Opt-in append / retention / rolling-window container referencing `K ∈ [1, 64]` immutable, pairwise time-disjoint `GPT2_FLAG_EPOCH_SLOT` `.gpt2` segment files in the same directory. Single-file `.gpt2` remains the default layout. The segments' entries can be followed by one for a rollup: a file with the points of many segments, without their times, that answers for all of them (§6.3). Notes can come last: they keep the statistics in the header exact when segments come and go (§6.4). Exact byte length MUST equal `512 + 128 * E`, plus `34056` with notes; `E = seg_count`, or `seg_count + 1` with a rollup.

### 6.1 512-Byte Little-Endian Header

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSMAN1\0"` (`47 50 53 4D 41 4E 31 00`) |
| 8 | 4 | `u32` | `version` | `1` |
| 12 | 4 | `u32` | `header_size` | `512` |
| 16 | 4 | `u32` | `header_crc32` | `crc32(0, hdr_with_16_19_zeroed, 512)` |
| 20 | 4 | `u32` | `flags` | Bit 0: a rollup entry follows the segments'. Bit 1: notes follow the entries. All other bits MUST be `0` |
| 24 | 8 | `u64` | `generation` | Monotonic commit generation (`>= 1`) |
| 32 | 4 | `u32` | `seg_count` | Number of segments `K` (`1 <= K <= 64`) |
| 36 | 4 | `u32` | `entry_size` | `128` |
| 40 | 4 | `u32` | `entries_crc32` | `crc32(0, entries[0 .. 128 * E))`, a rollup's entry included |
| 44 | 4 | `u32` | `grid_step` | Global quantization step `S >= 1` (seconds) |
| 48 | 8 | `i64` | `grid_anchor` | Global grid anchor `A` in `[IMPORT_TIME_MIN, IMPORT_TIME_MAX]` |
| 56 | 8 | `u64` | `total_points` | Exact sum of the segments' `count` (`>= 1`), without the rollup's |
| 64 | 16 | `4 × u32` | `bounds` | Global `min_x, min_y, max_x, max_y` across all segments |
| 80 | 16 | `4 × u32` | `view_box` | Global 5%-trimmed opening box across all segments |
| 96 | 200 | `25 × u64` | `max_pixel_count` | The most points in one pixel per zoom `0..24`, over all segments together: exact, and as a rule larger than any segment's own |
| 296 | 8 | `i64` | `t_min_q` | Must equal `entry[0].t_data_min_q` (`>= IMPORT_TIME_MIN`) |
| 304 | 8 | `i64` | `t_max_q` | Must equal `entry[K-1].t_data_max_q` (`<= IMPORT_TIME_MAX`, `>= t_min_q`) |
| 312 | 8 | `u64` | `total_bytes` | Exact sum of the segments' `file_size`, without the rollup's |
| 320 | 4 | `u32` | `notes_crc32` | `crc32(0, notes[0 .. 34056))`; `0` without notes |
| 324 | 188 | bytes | `reserved` | All `0x00` |

### 6.2 128-Byte Segment Entry (`entries[0..K-1]`, starting at offset 512)

Entries MUST be sorted strictly ascending in quantized time with pairwise disjoint intervals (`entry[i].slot_index >= entry[i-1].slot_index` and `entry[i].t_data_min_q > entry[i-1].t_data_max_q`):

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | `i64` | `slot_index` | Signed slot index `k` matching segment header |
| 8 | 8 | `i64` | `t_epoch` | The slot's start: exact `grid_anchor + slot_index * 65536 * grid_step` (also for a segment with `flags & 4`, whose own `t_epoch` is later) |
| 16 | 8 | `i64` | `t_data_min_q` | Quantized minimum timestamp `t_epoch + min_bkt * grid_step` (`min_bkt ∈ [0, 65535]`) |
| 24 | 8 | `i64` | `t_data_max_q` | Quantized maximum timestamp `t_epoch + max_bkt * grid_step` (`max_bkt ∈ [min_bkt, 65535]`) |
| 32 | 8 | `u64` | `count` | Segment point count (`>= 1`) |
| 40 | 8 | `u64` | `file_size` | Segment `.gpt2` byte length (`512 <= file_size <= INT64_MAX`) |
| 48 | 8 | `u64` | `fp1` | First 64-bit word of segment `.gpt2` header fingerprint |
| 56 | 8 | `u64` | `fp2` | Second 64-bit word of segment `.gpt2` header fingerprint |
| 64 | 64 | bytes | `filename` | NUL-terminated basename (all trailing bytes after first `0x00` MUST be `0x00`), `[A-Za-z0-9._-]`, ending in `.gpt2`, not starting with `.`, no `/` or `..`, unique across entries. Committed files use content-addressed `<id>.s<slot>.<fp1>.gpt2` |

**Values (§4.10).** Either none of the segments has any, or all have the same columns in the same order: the same names, kinds, `lowest`, `most` and `decimals`.
- Only the names in a category may differ from file to file. The number that stands for a name holds in its own file only, so what two segments have in common is told by the names. In all segments together a category has at most `most` different ones.
- The limits for sums hold for all segments together, with `total_points` as `N`.
- A reader MUST refuse a manifest whose segments don't keep to this. The manifest itself says nothing about values: a reader finds them in the segments.

### 6.3 Optional Rollup Entry (`entries[K]`, with `flags` bit 0)

A question about all time asks every segment. A rollup is one more `.gpt2` file in the folder, without a time index, that holds exactly the points of some whole segments: a reader asks it in place of those, and the other segments as before. It repeats points, so it is never needed to answer, only to answer sooner.

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | `u64` | `covers` | Bit `i`: the rollup holds the points of `entries[i]`. At least two bits, none at `i >= seg_count` |
| 8 | 24 | bytes | `reserved` | All `0x00` |
| 32 | 8 | `u64` | `count` | Exact sum of the covered segments' `count` |
| 40 | 8 | `u64` | `file_size` | As for a segment |
| 48 | 16 | `2 × u64` | `fp1`, `fp2` | As for a segment |
| 64 | 64 | bytes | `filename` | As for a segment, and not the name of one. Committed files use `<id>.rollup.<fp1>.gpt2` |

- A reader MAY ask the rollup only if the question has no time window, or if the window holds all points of every covered segment. It MUST NOT ask it for times, histograms, values or exports with times.
- The rollup's file MUST be there and match its entry like a segment's, MUST NOT have a time index, and MUST have the bounds that the covered segments have together. `gpstiles verify` also reads all points and compares them with the covered segments'.
- A commit that adds segments keeps the rollup and moves its bits to the segments' new places. A commit after which its points are no longer those of whole segments MUST leave it out: a covered segment was dropped, or joined with one that isn't covered.

### 6.4 Optional Notes (the last 34,056 bytes, with `flags` bit 1)

`view_box` and `max_pixel_count` are about all points together: they don't follow from the segments' own headers, and a new day of data can change them. The notes hold what a writer needs to know about the points it doesn't read: the densest pixels of each zoom, and how many points lie near each edge of the view box. They are 4,257 numbers, all `u64`:

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| `1032 z` | 8 | `rest` | For zoom `z = 0..24`: no pixel that isn't listed has more points than this. At most the number of points that aren't in a listed pixel, and `0` only if there are none |
| `1032 z + 8` | 64 × 8 | `pixel` | Up to 64 pixels, strictly ascending. A pixel's number is the first `2 (z + 8)` bits of its points' codes. `0` where unused |
| `1032 z + 520` | 64 × 8 | `count` | The exact number of points in that pixel, in all segments together. `0`: this place and all after it are unused |
| `25800 + 2064 e` | 8 | `first` | For the left, top, right and bottom edge of `view_box` (`e = 0..3`): the first of 256 buckets of x (`e` even) or y. A bucket is 1/65,536 of the world. At most `65280` |
| `25808 + 2064 e` | 8 | `before` | The exact number of points in all buckets before `first` |
| `25816 + 2064 e` | 256 × 8 | `near` | The exact number of points in each of the 256 buckets |

- The notes MUST lead to the header's statistics. At each zoom the largest `count` is `max_pixel_count[z]`, and `rest` isn't larger. The bucket of the point with `total_points / 20` points before it (left, top) or `total_points - 1 - total_points / 20` (right, bottom) is one of the 256, and is the edge in `view_box`. No zoom's `count` and no edge's buckets add up to more than `total_points`.
- They MUST agree with each other. The listed pixels of zoom `z` that lie in one pixel of zoom `z - 1` have together no more points than that pixel, or than that zoom's `rest` if it isn't listed. Where the buckets of the left and the right edge (or of the top and the bottom) meet or overlap, both count the same; if they don't, no more points lie before the end of the first than before the start of the second.
- A reader that answers questions doesn't need the notes. `gpstiles` checks their checksum and these rules whenever it opens a manifest, and refuses one that breaks them; another reader MAY leave them alone.
- To add a segment, add its points to each noted pixel and bucket, and to `rest` the most points that it has in one pixel that isn't noted. To drop one, take its points away; `rest` stays, unless fewer points than that are left that aren't in a listed pixel. That reads only the segments that come or go. When the result no longer leads to the statistics (`rest` has grown past the densest noted pixel, or an edge has left its 256 buckets), a writer MUST read all points, and notes the 64 densest pixels and the buckets around each edge anew. Which of several equally dense pixels it lists, and where the 256 buckets begin, is up to the writer: `gpstiles` lists the first ones on the curve and puts the edge 128 buckets after `first`.
- That happens again and again, because `rest` grows with every added segment and doesn't fall when one is dropped: with 64 pixels, about every eighth day in a month of daily ship positions that moves on day by day. Where no place repeats (at the finest zoom every pixel holds one or two points) each added segment causes it. The statistics are exact either way; such a commit only takes longer.
- A manifest without notes is valid. `gpstiles` writes them with every commit, and reads all points once for a manifest that has none.
- `gpstiles verify` counts every number in them again. Later commits build on the notes, so if they turn out to be false although their checksum is right, add the segments to a new manifest: its notes come from the points.

A manifest has a fingerprint of its own (§4.7): it changes with every commit that changes an answer.

### 6.5 Open & Durability Contract
- Segment files MUST be opened strictly inside the manifest's pinned directory via `openat(dirfd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)` and verified to be regular files (`S_ISREG`) matching `file_size`, `count`, `fp1`, `fp2`, `grid_anchor`, `grid_step`, `slot_index`, the slot's start, `t_data_min_q`, and `t_data_max_q`.
- Commits (`manifest add/drop`, `merge --compact/--rollup`) and `manifest gc` serialize per manifest directory via an exclusive POSIX `fcntl(F_SETLKW)` write lock on `.gpstiles-manifest.lock`, stage manifest-owned temporary files at mode `0600` (`<base>.mtmp-XXXXXX`) inside the manifest directory, `fsync` each, and read every byte of a staged segment or rollup back and verify it. Only then, with signals held back, the new files get their final names (`renameat`), `fsync(dirfd)` brings all names the new manifest needs to disk, the new `MANIFEST.gpsm` is written, read back and atomically renamed over the old, and `fsync(dirfd)` runs again. If only that last `fsync` fails, the command reports an error although the new manifest is in place; both it and the old one are complete, and no file of either is removed.
- The lock covers the directory that is written to. A manifest that `merge -o` reads from another directory is taken as it is when it is opened. `manifest gc` checks segment reachability across every `*.gpsm` in the directory (by filename and `(dev, ino)`) before removing unreferenced owned orphans or stale `.mtmp-XXXXXX` files.
- The other commands that write files (`import`, `build`, `demo`, `render`, `merge -o OUT.gpt2`) take no lock. They refuse to write over a manifest or a file that a manifest in the same directory names, and to give a file a name of the form `<id>.s<slot>.<fp1>.gpt2` or `<id>.rollup.<fp1>.gpt2`, which are the only names a commit gives.

---

## 7. Sidecar Format `.gpri` (`GPSSIDE1`)

A `.gpt2` or a `.gpsm` can lie on any web server or in object storage: a reader fetches parts of it with HTTP `Range` requests (`tools/site.py`, DESIGN §9.7). For that it has to know where the answer to a question lies, which is what the files' indexes say: the directory (§4.3), the pyramid index (§4.4), and the checksums and 1-bits of the time index's chunks (§4.5). For 1,216,355,854 points in 23 files they have 17 MB, and one CRC-32 covers each of them as a whole.

A sidecar is a copy of these indexes, cut into pages with a CRC-32 each. A reader fetches its start, and then only the pages that a question needs. It only repeats what the data says, so a reader that finds anything wrong with it goes on without it (§7.6). By convention it lies next to the data: `ais.gpsm.gpri` for `ais.gpsm`. All its numbers are little-endian.

```text
[0 .. 512)      512-byte header
MANI            a copy of the .gpsm; empty for a single .gpt2
ROOT            what each file is, and where in the sidecar the pages of its indexes are
HIST            histograms of all points over time; empty without times
ZSET            only if there are any: the sets of zones that lie beside the data
PAGE            the pages
```

### 7.1 512-Byte Header

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSSIDE1"` (`47 50 53 53 49 44 45 31`) |
| 8 | 4 | `u32` | `version` | `1` |
| 12 | 4 | bytes | `kind` | `"GPRI"` (`47 50 52 49`). Other kinds of sidecar will have other names here and the same 64 bytes before their sections |
| 16 | 16 | `2 × u64` | `fp1`, `fp2` | The dataset's fingerprint (§4.7). For a single `.gpt2` it is also the one in `ROOT` |
| 32 | 8 | `u64` | `count` | The dataset's number of points. A rollup repeats some of them: they count once |
| 40 | 8 | `u64` | `data_bytes` | The size of the `.gpt2`. For a `.gpsm`: of all files that it names, a rollup's included |
| 48 | 8 | `u64` | `sidecar_bytes` | The size of the sidecar |
| 56 | 4 | `u32` | `sections` | `4`, or `5` with `ZSET` |
| 60 | 4 | bytes | `reserved` | All `0x00` |
| 64 | `sections × 24` | | `section` | For `MANI`, `ROOT`, `HIST`, `ZSET` if there are zones, and `PAGE`, in this order: its name (4 bytes), its CRC-32 (`u32`), its offset (`u64`) and its size (`u64`). The first one begins at 512, each other one where the one before it ends, and the last one ends with the file. `PAGE` MUST begin at `4194304` or before |
| `64 + sections × 24` | up to 508 | bytes | `reserved` | All `0x00` |
| 508 | 4 | `u32` | `header_crc32` | `crc32(0, sidecar[0 .. 508))` |

### 7.2 `ROOT`

| Bytes | Content |
|---|---|
| 4, 4 | `files` (`u32`, `1..65`): for a `.gpsm` its segments and its rollup, in the order of their entries. Then a `u32` that MUST be `0` |
| `files × 64` | For each file: its fingerprint `fp1`, `fp2` (`2 × u64`; the same as in its entry in the `.gpsm`), and where its three tables are: directory, pyramid index, time index. Each is `per_page` (`u32`), `pages` (`u32`) and `offset` (`u64`, from the start of the sidecar) |
| for each file | The first 512 bytes of the file, and if it has a time index, the first 192 bytes of that |
| `12` for each page | First all pages of file 0 (directory, pyramid index, time index), then those of file 1, and so on. For each its CRC-32 (`u32`) and `starts` (`u64`): the first `first_keys` in it, the first `tile_key` in it, or how many 1-bits its level has before it (`0` for the first page of each level) |

### 7.3 `PAGE`

A page has room for `per_page` entries of its table. All pages of a table have the same size, at most 1 MiB, and lie one after the other. What a table's last page (time index: the last one of each level) doesn't need is `0x00`. The tables can come in any order, and together they fill `PAGE`.

| Table | Entries | A page |
|---|---|---|
| Directory | superblocks | `per_page × u64` `first_keys`, `(per_page + 1) × u64` `block_offs`, `per_page × u32` `block_crcs`. After the last offset of a page comes one more: where the next page's first block begins, or `pyr_off` in the last page. If that has `n < per_page` superblocks, it is the one at place `n`, and zeros follow |
| Pyramid index | dense tiles | `per_page` of the 32-byte entries of §4.4 |
| Time index | chunks | `per_page × u32` `chunk_crcs`, `per_page × u16` `chunk_ones`. The levels follow one another as in §4.5, the most significant bit first, and each begins with a new page. `per_page` is a multiple of 64, at most 65,536 |

- A table without entries has `per_page = pages = offset = 0` (a file without points: its `block_offs[0] = 512` isn't in the sidecar). Any other one has exactly as many pages as its entries need.
- Put together again, the tables MUST have the checksums in the file's own header: `dir_crc32`, `pidx_crc32`, `wm_crc32`. A reader that has only some of the pages can't check that; whoever makes the sidecar MUST have checked the whole file before (`gpstiles verify`).
- `tools/site.py` puts 204 superblocks, 128 tiles or 640 chunks into a page, which are 4 KiB or a little less. It takes twice, four times, … up to 64 times as many as long as the parts before `PAGE` have more than 96 KiB, and the list of pages in `ROOT` more than 32 KiB of that. So the first 128 KiB of a sidecar are enough to open a dataset, whether it has a billion points or 65 files. If the points have values, a reader also fetches the list of their columns (§4.10) from each data file.

### 7.4 `HIST`

Empty if the points have no times. Else 448 numbers (`u64`, 3,584 bytes): how many of all points lie in each of 64 bins of time, then in each of 128, then in each of 256. They are the `counts` that `gpstiles serve` gives for the whole world (DESIGN §9.2), and would take all of the time index to compute.

Which times a bin has follows from the headers. Let `lo` and `hi` be the first and the last bucket with a point:

| Dataset | Buckets are counted from | `lo` | `hi` |
|---|---|---|---|
| `.gpt2` with times and without a slot (`flags & 7 = 1`) | `t_epoch` | `0` | `max_bucket` |
| `.gpt2` with a slot (`flags & 2`) | the slot's start `E` | `floor((t_data_min - E) / t_step)` | `(t_epoch - E) / t_step + max_bucket` |
| `.gpsm` | the first segment's slot, `entry[0].t_epoch` | `(t_min_q - entry[0].t_epoch) / grid_step` | `(t_max_q - entry[0].t_epoch) / grid_step` |

For `n` bins let `s` be the smallest number with `(hi >> s) - (lo >> s) < n`. Then bin `i` has the points of the buckets from `((lo >> s) + i) << s` to the start of the next bin. Every bin after `(hi >> s) - (lo >> s)` is `0`; that one and the first aren't. Each histogram has all `count` points, and what lies in a bin of a coarser one lies in the bins of the finer one that have the same times.

### 7.5 `ZSET`

Which sets of zones (§9) the data has: one record of 64 bytes for each, at most 64 of them, in the order of their names. Without it a reader would have to try names, because a web server lists no folders. A set is only in here if each file with points has its table: the `.gpt2`, or every segment of the `.gpsm`. (A rollup only repeats points, and has none.)

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 32 | bytes | `name` | 1 to 32 of `a-z 0-9 - _`, then `0x00` up to the end. The table of a file is at the file's own address with `.<name>.gpzt` after it. No name comes twice; compared as bytes, each is greater than the one before it |
| 32 | 16 | `2 × u64` | `zv` | The version of the zones: the fingerprint of the `.gpzone`'s header (§8.1) |
| 48 | 4 | `u32` | `zones` | How many zones it has, `1..4096` |
| 52 | 4 | `u32` | `zone_bytes` | The size of the `.gpzone`, `65..16777216` |
| 56 | 8 | bytes | `reserved` | All `0x00` |

A section without records isn't written: then `sections` is `4`.

### 7.6 What a Reader Checks

Nobody needs a sidecar to answer. Whenever one of its rules is broken, its `version` or `kind` is unknown, or it belongs to other data, a reader SHOULD do what it does where there is none: read the indexes in the data. It MUST NOT answer from a mixture. A reader checks:

1. The header by the rules of §7.1, the CRC-32 of `MANI`, `ROOT`, `HIST` and `ZSET`, and the records of `ZSET` by the rules of §7.5.
2. Whether it belongs to the data. For that it fetches the first 512 bytes of the `.gpt2` or `.gpsm` itself, which MUST be those in `ROOT` or `MANI`. They have the checksums of all indexes or entries in them, so then these are the same, too.
3. The files' headers and the `.gpsm` by the rules of §4 and §6. The number of points, the size and the fingerprints MUST agree with them.
4. Each page that it fetches: its CRC-32 in `ROOT`, and that its first entry is the one that `starts` says. `first_keys` MUST NOT descend (they repeat where more than 4,096 points lie at one place), `tile_key` and `block_offs` MUST ascend, from page to page as well, and everything MUST lie where §4 puts it: superblocks between 512 and `pyr_off`, each with a length that is possible, the pyramid's blobs of each zoom one after the other.
5. The data itself, as ever: each superblock, pyramid blob and chunk that it uses, against the CRC-32 in the index, and each piece of the seconds (§4.9) and of the values (§4.10) that it uses, by the checksums there. So data that was replaced in the meantime is refused, not mixed.
6. A table of zones by the rules of §9.4, and that its zones are those in `ZSET`: `zv`, their number and their size. If they aren't, one of both is of another time.

What it can't see without reading much more. For all of this it trusts whoever made the sidecar and the file:

| Not seen | What a wrong one does |
|---|---|
| `starts` of a page that it doesn't fetch; the zeros after a table's last entry | A place is looked for in the wrong page, or a tile is taken for empty; nothing |
| The numbers in `HIST`, beyond their sums | A wrong histogram of all points |
| The fingerprints. They cover the checksums of all indexes, of which a reader sees some | Pieces that the reader kept from another version are taken for this one's, until their CRC-32 is compared |
| For a `.gpsm`: whether the headers of its files are those in `ROOT` | A file that was replaced: its pieces don't fit the checksums |
| Whether the indexes, the pyramid's counts, `t_data_min` and `max_bucket` are those of the points | An empty tile where there are points, or a wrong count |
| Whether an entry of `VALS` says what is in its block (§4.10), where the entry alone gives the answer | A wrong number of points, sum or average |
| `TORD` (§4.8), `TRAK` (§4.11), sections whose names it doesn't know, and the zeros before each section. It uses none of them | Nothing |

`gpstiles verify` finds the last ones, because it reads the whole file.

### 7.7 Changing Data that Others Read

A sidecar belongs to one version of its data, so it has to be made again after every commit to a `.gpsm`, and when zones are added, changed or taken away (`tools/site.py` does). For whoever copies them to a server: first the new `.gpt2` files, which have names that nobody uses yet, and the tables of zones, then the `.gpsm`, and last its `.gpri`. Old files can go when no page is open that still reads them; a reader that misses one opens the dataset again.

---

## 8. Zones `.gpzone` (`GPSZONE1`)

Up to 4,096 areas, the zones: a city's taxi zones, districts, harbors. Each has an id, a name, and any number of polygons, which can have holes. Their corners lie on the same grid of whole numbers as the points (§1), so whether a point is in a zone is decided without rounding (§8.4). `python -m gpstiles.zones` makes such a file from GeoJSON. All its numbers are little-endian; "LEB128" is the canonical unsigned one of §5.2.

```text
[0 .. 64)       header
names           for each zone its id and its name
shapes          for each zone its polygons
```

### 8.1 64-Byte Header

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 8 | bytes | `magic` | `"GPSZONE1"` (`47 50 53 5a 4f 4e 45 31`) |
| 8 | 4 | `u32` | `version` | `1` |
| 12 | 4 | `u32` | `zones` | `1 .. 4096` |
| 16 | 4 | `u32` | `polygons` | Of all zones |
| 20 | 4 | `u32` | `rings` | Of all polygons |
| 24 | 4 | `u32` | `corners` | Of all rings |
| 28 | 4 | `u32` | `names_bytes` | The size of the names |
| 32 | 4 | `u32` | `shapes_bytes` | The size of the shapes. `64 + names_bytes + shapes_bytes` is the file's size, at most 16 MiB |
| 36 | 4 | `u32` | `names_crc32` | |
| 40 | 4 | `u32` | `shapes_crc32` | |
| 44 | 16 | bytes | `reserved` | All `0x00` |
| 60 | 4 | `u32` | `header_crc32` | `crc32(0, file[0 .. 60))` |

The header's fingerprint (§4.7) is the zones' version, `zv` in the server's answers.

### 8.2 Names

For each zone the size of its id in bytes (LEB128, `1 .. 64`), the id, the size of its name (LEB128, `0 .. 200`) and the name. Both are UTF-8 in its shortest form, without surrogates and without control characters (U+0000 to U+001F, U+007F to U+009F). They fill `names_bytes`. A writer gives each zone another id; a reader needn't look whether it did.

### 8.3 Shapes

For each zone the number of its polygons (LEB128, `0` is allowed), for each of these the number of its rings (LEB128), and for each of these the number of its corners (LEB128, at least 3) and the corners, first `x`, then `y`. Each of the two is written as its difference `d` from the same number of the corner before it in the file, also across rings, polygons and zones, and from `0` for the first one: as LEB128 of `2d` if `d >= 0`, or of `-2d - 1`. Every `x` and `y` is in `0 .. 2^32 - 1`. The shapes fill `shapes_bytes`, and have as many polygons, rings and corners as the header says.

From each corner of a ring an edge goes to the next one, and from the last one to the first.

### 8.4 What Is in a Zone

- A point `p` is in a polygon if it is on one of its edges or corners, or if a ray from there to the east crosses its edges an odd number of times. The ray crosses an edge if exactly one of the edge's two ends has a `y` above `p.y`, and `p` is west of it. This counts the edges of all its rings together: so a ring inside another one is a hole.
- A point is in a zone if it is in at least one of its polygons.
- An edge is straight on the map, in the coordinates of §1. The world doesn't go around: an area across 180° of longitude has to be cut there (`--dateline` does).
- All of it can be computed exactly: which side of an edge from `a` to `b` a point `p` is on, is the sign of `(b.x - a.x)(p.y - a.y) - (b.y - a.y)(p.x - a.x)`, which has at most 66 bits.

---

## 9. Tables of Zones `.gpzt` (`GPSSIDE1`)

How many points of a `.gpt2` are in each zone of a `.gpzone` at each step of time. `gpstiles zones` counts them and writes the table beside the data, as `<name of the .gpt2>.<set>.gpzt`; the `<set>` has 1 to 32 of the characters `a-z 0-9 - _`. A question about a window of time needs two rows and two blocks of the table, however many points the window has. A `.gpsm` has a table for each of its segments and none for its rollup. A v1 `.gpt` has no fingerprint, and so can't have a table. All numbers are little-endian; "LEB128" is the canonical unsigned one of §5.2.

```text
[0 .. 512)      512-byte header
ZONE            the .gpzone
DATA            blocks: the numbers of 64 steps each
ROWS            for each block: where it is, and the totals before it
```

### 9.1 512-Byte Header

The first 64 bytes are those of §7.1 with another `kind` and number of sections.

| Offset | Size | Type | Field | Rule |
|---:|---:|---|---|---|
| 0 | 12 | | `magic`, `version` | `"GPSSIDE1"`, `1` |
| 12 | 4 | bytes | `kind` | `"GPZT"` (`47 50 5a 54`) |
| 16 | 16 | `2 × u64` | `fp1`, `fp2` | The fingerprint of the `.gpt2` (§4.7) |
| 32 | 8 | `u64` | `count` | Its number of points |
| 40 | 8 | `u64` | `data_bytes` | Its size |
| 48 | 8 | `u64` | `sidecar_bytes` | The size of the table |
| 56 | 4 | `u32` | `sections` | `3` |
| 60 | 4 | bytes | `reserved` | All `0x00` |
| 64 | 72 | `3 × 24` | `section` | For `ZONE`, `DATA` and `ROWS`, in this order: its name (4 bytes), its CRC-32 (`u32`), its offset (`u64`) and its size (`u64`). The first one begins at 512, each other one where the one before it ends, and the last one ends with the file |
| 136 | 24 | bytes | `reserved` | All `0x00` |
| 160 | 8 | `i64` | `epoch` | When step 0 begins, as §7.4 counts a file's buckets: `t_epoch`, or with a slot the slot's start. In the range of §1. `0` without times |
| 168 | 4 | `u32` | `step` | Seconds: the file's `t_step`. `0`: the points have no times |
| 172 | 4 | `u32` | `first` | The step with the first point, `0` without times |
| 176 | 4 | `u32` | `last` | The step with the last point, `first .. 65535`, `0` without times |
| 180 | 4 | `u32` | `zones` | As in `ZONE` |
| 184 | 4 | `u32` | `numbers` | What is counted. `0`: points. A reader MUST refuse anything else |
| 188 | 320 | bytes | `reserved` | All `0x00` |
| 508 | 4 | `u32` | `header_crc32` | `crc32(0, table[0 .. 508))` |

### 9.2 Columns and Blocks

There are `zones + 3` columns: all points, those in at least one zone, those in more than one, and then each zone in the order of `ZONE`. So `sum of the zones = column 1` exactly if column 2 is `0`, and whoever adds zones up can see what is counted twice.

Block 0 begins with step `first - first mod 64`, and there are `floor(last / 64) - floor(first / 64) + 1` blocks of 64 steps, none without times. A block has the 64 numbers of column 0, then those of column 1, and so on, as LEB128 tokens: `2n` for a number `n > 0`, and `2r + 1` for `r >= 1` numbers in a row that are `0`, also from one column to the next. After a token for zeros comes none for more of them. The tokens give exactly `64 * (zones + 3)` numbers. The blocks lie one after the other and fill `DATA`.

### 9.3 Rows

One for each block and one more, each with `24 + 8 * (zones + 3)` bytes:

| Bytes | Type | Field |
|---:|---|---|
| 8 | `u64` | Where the block begins, from the start of the table |
| 4 | `u32` | Its size |
| 4 | `u32` | Its CRC-32 |
| `8 * (zones + 3)` | `u64` | For each column: the points before the block's first step |
| 4 | `u32` | The row's number, from `0` on |
| 4 | `u32` | `crc32(0, table[16 .. 32) \|\| table[572 .. 576) \|\| the row before this field)` |

The last row has the end of `DATA`, the size `0` and the CRC-32 `0`, and the totals of all points. Without times it is the only one.

A row's CRC-32 begins with the data's fingerprint and the CRC-32 of the zones' header, so that a row belongs to one table only. Whoever fetches a table in parts, while it is being replaced, may get a row of the new one: it has the same size and lies in the same place, and nothing else in it says that it isn't the old one's. (The CRC-32 of the zones' whole header with its own CRC-32 at the end would be no use here: that is the same number for every header.)

### 9.4 Reading

- `before(k)`, how many points a column has before step `k`: none, if `k` isn't after block 0's first step; the last row's total, if `k > last`; else the total in the row of the block that `k` is in, and to it the block's numbers before `k`. From step `i` to step `j`, both included, there are `before(j + 1) - before(i)`. A table without times has only its one row: those are the numbers of all points.
- A table counts whole steps. For data that doesn't know its points' seconds a point has the time at which its step begins, as everywhere (DESIGN §9.2). For data that does (§4.9), it has its own second, which a table doesn't know. So a reader MUST refuse a window that cuts a step between the first and the last point: one whose `t0` isn't a step's first second and lies after the first point's time but not after the last one's, or whose `t1` isn't a step's last second and lies neither before the first point's time nor at or after the last one's. If the answer has several bins, `t0` MUST be a step's first second in any case. A window that begins in the first point's step, but before that point, has the whole step; one that ends there has none of it.
- When it opens a table, a reader checks the header, and `ZONE`'s header and names (§8.1, §8.2). It MUST compare all that the header says about the data with the data: `fp1`, `fp2`, `count`, `data_bytes`, `epoch`, `step`, `first` and `last`. The checksums only say that the header is as it was written: with another `epoch`, right numbers would be given for wrong times.
- Of each row that it uses it checks the number and the CRC-32; and of each block that it uses that it lies in `DATA`, its CRC-32, and that its tokens are as §9.2 says.
- No total is above `count`, neither in a row nor within a block, and the last row's total of column 0 is `count`.
- It MUST NOT hand out numbers that no points can have. In whatever stretch of time it adds up, no column has fewer points before the end than before the start, column 1 has at most those of column 0, and column 2 and each zone at most those of column 1. If it adds up all zones, they have at least column 1 + column 2 together, because each of column 2's points is in two of them. And a zone shares at most column 2's points with others: those that it has beyond that number are in no other zone, and all zones together have at most column 1 - column 2 of such points. Whatever passes these checks could be the numbers of some points.
- If a check fails there is no answer, because nothing else has the numbers. Before it hands out `ZONE` it checks the section's CRC-32.
- What it can't see: whether possible numbers are the right ones, and what is wrong in parts that it doesn't use. `gpstiles verify TABLE.gpzt` counts the points again and compares every byte.

---

## 10. Golden Conformance Vectors

Committed under [`tests/golden/format/`](../tests/golden/format/) with JSON expectations (`manifest.json`), verified independently by both:
- `python3 -I -B tools/format_ref.py test tests/golden/format`
- C unit suite `tests/unit/test_format_golden.c` (part of `make check` / `make sanitize` / `make tsan`).

Of the wrong files with zones, the name says who has to notice it: `zones_bad_…` can't be read, `table_open_…` can't be opened with its data (`parent`), `table_use_…` can be opened but gives no answer, `table_shapes_…` answers but doesn't hand out its zones, and `table_verify_…` is found only by whoever counts the points again. `answer_crc32` of a right table is the CRC-32 of the text that `/zonal` answers for each of its steps (DESIGN §9.2), if the dataset has the name `d` and the set of zones the name `s`.

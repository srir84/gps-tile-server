# Step 21: Optional Wavelet-Matrix time index & browser Time Slider

## Summary

| | |
|---|---|
| **Built** | Optional `import --time-col C` (Unix + ISO-8601 UTC timestamps, 36-byte `GPSTPTT\0` timed `.pts`), parallel 128-bit `(code, ts)` in-place radix sort + out-of-core timed `.gpt2` Wavelet Matrix builder (`--time-step S` or auto-step, 64-byte aligned `GPSTWM1\0`, per-4 KiB chunk CRC-32 + `chunk_ones` popcount anchors), pure-`pread()` level-synchronous dual-path BFS query engine (`src/wm.{h,c}`) with chunk-level I/O coalescing, `wm_select`, batched `0/1 -> 4 -> 7 -> 8` tile refinement and 4-quadrant parallelism, `?t0=&t1=` on tiles/count/CSV, and CSP-clean browser Time Slider (including `<= 700 px` mobile dock) |
| **Status** | approved (2026-12-16) |
| **Blocked on** | nothing |
| **Date** | 2026-12-16 |
| **Agent(s)** | Antigravity (Orchestrator + Builder) · Pre-build council: Claude Opus 5.5, Gemini 4 Neon High, Codex CLI · Reviewers: Codex CLI (`tools/review.sh 21`, rounds 1–2), Claude Opus 5.5 (skeptic, rounds 1–2), Claude Fable 5.2 (security/spec, round 1), Gemini 4 Neon High (Round 1 Judge + Post-Round-2 Sign-Off: `PASS`) |

## In numbers (measured on this Mac: Apple M3 Max, 16 cores, 128 GB, final binary)

| Metric (T-Drive, 10,064,891 pts, 6.2-day span) | Untimed v1 `.gpt` | Untimed v2 `.gpt2` | Timed v2 `.gpt2` (`step=10s`, `bits=16`) |
|---|---:|---:|---:|
| **File size (`B/pt`)** | 76.8 MiB (`8.00 B/pt`) | 33.0 MiB (`3.43 B/pt`) | **54.9 MiB** (`5.72 B/pt`; **28.5% smaller than untimed v1**, WM overhead `+22.0 MiB` = `2.29 B/pt`) |
| **Import time (peak RSS)** | 3.8 s | 3.8 s | **3.86 s** (`2.4 MiB` RSS; `161.0 MB` `.pts`) |
| **Build time — 1-run (peak RSS)** | 0.5 s | 0.6 s | **1.46 s** (`196.0 MiB` RSS) |
| **Build time — `--mem 1M` (runs · peak RSS)** | 0.8 s (`77` runs) | `77` runs (`5 MiB`) | **2.04 s** (`154` runs · **`5.3 MiB`** RSS, byte-identical to 1-run) |
| **Live server peak RSS / `vmmap` regions** | `1` mmap region | `4.3 MiB` / `0` regions | **`6.3 MiB`** / **`0` regions** (zero `mmap` after filtered queries) |
| **HTTP filtered tile `10/843/388` (always-verify CRC)** | n/a | n/a | Day 1: **`22.1 ms`** · 1h rush: **`15.8 ms`** · Head: **`18.3 ms`** · Tail: **`26.9 ms`** |
| **`bench` Day 1 p50 / p99 (`z0`, `z5`, `z10`, `z15`, `z20`)** | n/a | `0.66/0.73` · `5.28/5.96` (`z10`) | `0:2.46/2.81` · `5:9.47/9.95` · `10:16.58/22.08` · `15:6.90/13.54` · `20:0.81/5.18` · **worst p99 (z0–24): `23.04 ms`** |

## Design
- **Timed `.pts` framing (`src/import.{h,c}`, `src/build.{h,c}`):** `gpstiles import --time-col C` parses signed Unix seconds (with floor toward $-\infty$ on negative fractional seconds) and strict ISO-8601 UTC (`YYYY-MM-DD[T ]HH:MM:SS[.frac][Z]`, years `0001..9999`, pure-integer Hinnant civil-day calendar, zero `mktime`/`tzset`). Timed `.pts` starts with a 36-byte CRC-protected `GPSTPTT\0` header followed by `N` packed 16-byte `(uint64_t code, int64_t ts)` records; its size `36 + 16*N ≡ 4 (mod 8)` is mathematically disjoint from untimed `8*N ≡ 0 (mod 8)`, and `build_add_mode()` carries the `fstat` regular-file length classification (or a 40-byte pipe probe resolving 40-byte legacy files that collide with a 36-byte 0-count timed header) directly into the decoder.
- **Parallel 128-bit radix sort & dual-path Wavelet Matrix builder (`src/radix.{h,c}`, `src/wm.{h,c}`, `src/gpt2.{h,c}`):** `radix_sort_pairs()` sorts 16-byte `(code, ts)` pairs in-place via parallel adaptive American Flag Sort (`<= 8` pthreads, `pthread_sigmask` guards, `O(1)`-space heapsort fallback). `gpstiles build` (auto-selecting `.gpt2` for timed `.pts`, rejecting `--format v1` with exit 2) chooses `--time-step S` or auto-step `ceil((t_max - t_min + 1) / 65536)` (`wm_bits = ceil(log2(max_bucket + 1)) <= 16`), writes `0..63` zero alignment pad bytes after `pidx` so `wm_off % 64 == 0`, and emits the `GPSTWM1\0` section (192-byte header, `wm_bits` levels of 64-byte LE `wm_line`s with 448 data bits + 64-bit `prefix1`, `chunk_crcs[]`, `chunk_ones[]` u16 popcount anchors, `wm_crc32 = crc32(hdr192 || chunk_crcs || chunk_ones)`). `wm_write_section()` uses in-RAM ping-pong when `4*N <= mem_budget` and a byte-identical 4-handle streaming partitioner under small `--mem` budgets.
- **Zero-`mmap` pure-`pread()` query engine (`src/wm.c`, `src/gpt2.c`, `src/tilefile.c`, `src/area.c`):**
  - `wm_open()` validates `wm_off % 64 == 0`, timestamp range `IMPORT_TIME_MIN..IMPORT_TIME_MAX`, `t_epoch == t_min`, `wm_crc32` (streamed before allocations), per-chunk `chunk_ones[]` sums (building 64-chunk `super_prefix1[]` anchors in RAM), first/last lines, and `wm_range_count(0, N, max_bucket+1, domain_max) == 0` so no crafted file can contradict the full-window unfiltered fast path.
  - Per-query `wm_cursor` allocates a 64-byte-aligned 256 KiB I/O buffer (`posix_memalign`), verifies every fresh 4 KiB chunk read against `chunk_crcs[]` AND exact line-by-line `prefix1` continuity against `chunk_prefix1 + chunk_ones` (zero stale `chunk_ok` cache), and coalesces endpoints sharing a 4 KiB chunk into a single `pread()`.
  - `wm_range_count_many()` executes a true level-synchronous dual-path BFS (combining non-overlapping `lo`/`hi` subtrees after `d = lcp` in one single downward pass with `level_regressions == 0`), `wm_extract()` extracts matching indices for leaf CSV/pixel cells, and `wm_select()` locates the `k`th occurrence of any bucket in `O(wm_bits)` disk reads + `O(wm_bits * log(cpl))` in-RAM chunk binary search.
  - Filtered tile rendering (`refine_time_cell`) uses batched `0/1 -> 4 -> 7 -> 8` `wm_range_count_many()` pruning (restricting `wm_extract` to cells with `n <= 16`, a **14× speedup** over early `n <= 4096` extraction), plus 4-quadrant parallel workers for dense tiles (`>= 2^20` pts). `src/render.c` stays **100% unchanged** from Step 20 (`step-12:src/render.c` cross-build verified); `render_count_checked_time` and `render_tile_time` are `static inline` wrappers in `src/render.h`.
- **HTTP API & CSP-clean browser Time Slider (`src/server.{h,c}`, `www/index.html`, `www/app.css`, `www/app.js`):**
  - `/api/datasets` & `/api/datasets/{id}` include `"time": {"min", "max", "step", "bits"}` ONLY on timed datasets (untimed `.gpt`/`.gpt2` JSON unchanged).
  - `/tiles/{id}/{z}/{x}/{y}.png`, `/api/datasets/{id}/count`, and `/api/datasets/{id}/export.csv` accept paired integer `?t0=<sec>&t1=<sec>` (strictly rejecting unpaired, reversed, non-integer, duplicate, percent-encoded-NUL, out-of-range, or untimed `?t0`/`?t1` with HTTP 400, while keeping existing `?v=1`/`?x=1` compatibility).
  - `#time-section` stays hidden on untimed datasets, displays dual sliders + UTC range + `All` / `First 25%` / `Last 25%` / `Reset` on timed datasets, docks to the bottom on narrow viewports (`<= 700 px`), invalidates stale box/export state immediately on input, and recovers box count & Export via `boxDirty` if a thumb is dragged away and back within the 150 ms debounce.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/wm.h`, `src/wm.c` | added | Wavelet Matrix binary format (`GPSTWM1\0`), dual-path builder (in-RAM + 4-handle streaming), pure-`pread()` reader, level-synchronous dual-path BFS, chunk-coalesced I/O, `wm_extract`, `wm_select` |
| `src/import.h`, `src/import.c` | changed | Pure-integer Hinnant UTC & signed Unix timestamp parser, 36-byte `GPSTPTT\0` timed `.pts` framing, `import_row_timed`, timed `--polyline` |
| `src/radix.h`, `src/radix.c` | changed | Parallel 128-bit `(code, ts)` in-place adaptive American Flag Sort (`radix_sort_pairs`) with heapsort fallback |
| `src/gpt2.h`, `src/gpt2.c` | changed | `GPT2_FLAG_WM_TIME`, 64-byte aligned zero-padded `wm_off`, timed streaming writer, batched `0/1->4->7->8` timed tile counter + 4-quadrant parallelism |
| `src/build.h`, `src/build.c` | changed | `build_add_mode()` (regular-file length + 40-byte pipe collision disambiguation), timed external merge sort (`build_finish_timed`) |
| `src/tilefile.h`, `src/tilefile.c` | changed | `tilefile_has_time`, `tilefile_wm`, `tilefile_count_tile_time` (upfront arg validation + exact `-1/-2/-3/-4` error mapping), `tilefile_tile_counts_time` |
| `src/render.h` | changed | `static inline` `render_count_checked_time` and `render_tile_time` (`src/render.c` kept 100% unchanged from Step 20) |
| `src/area.h`, `src/area.c` | changed | `area_count_checked_time` and `area_points_checked_time` (pruned quadtree + batched WM queries, `emit == NULL` delegation) |
| `src/server.h`, `src/server.c` | changed | `"time"` JSON metadata on timed datasets only, strict `?t0=&t1=` validation (400 matrix), filtered tiles/count/chunked CSV + corrupt-WM 500 & mid-stream abort |
| `src/main.c` | changed | `import --time-col`, `build --time-step`, `info` `time_*` keys, `count`/`render`/`bench` `--t0 --t1` + consistent exit-2 error handling |
| `www/index.html`, `www/app.css`, `www/app.js` | changed | CSP-clean `#time-section` Time Slider, presets/reset, `boxDirty` drag-away-and-back recovery, `<= 700 px` mobile bottom dock |
| `tests/unit/test_wm.c`, `test_import.c`, `main.c`, `suites.h` | added / changed | 9 new unit test suites across timestamp parsing, WM filter/BFS/select/extract/coalescing/chunk+superchunk boundaries, corrupt/forged-CRC headers, hand-assembled `GPSTWM1\0` fixture, 40-byte legacy collision, and 1.05M 4-quadrant parallel timed render |
| `tests/e2e/test_time.py` | added | 4 E2E suites: CLI timed import/build/pipe/unaligned sub-bucket oracle/0-row/40-byte collision/unwritable `--tmp`; HTTP tile/count/exact Z-order CSV (with duplicates) + 400 error matrix + concurrency; corrupt WM HTTP 500 & mid-stream chunked CSV abort; headless Chrome Time Slider (including drag-away-and-back, pre-1970, `maxBucket===0`, `600x800` narrow viewport) |
| `tests/validate/step-21.sh`, `step-19.sh` | added / changed | New `step-21.sh` (10M T-Drive + 320k streaming fallback, raw-CSV scan oracle with raw `max_pixel_z10` & 50 Morton-order CSV rows, 1-run == `--mem 1M`, `vmmap` 0 regions, corrupt WM 500, `bench --t0 --t1`, Chrome screenshot `build/validate/step-21.png`); updated `step-19.sh` compile line for `src/wm.c` |
| `docs/DESIGN.md`, `docs/diagrams/DESIGN-d2-ce8e24d3.png`, `README.md`, `docs/steps/README.md`, `docs/steps/step-21.md` | changed / added | Re-baked §6 module diagram (replaced `DESIGN-d2-dd10eedf.png`), §9.1–§9.3 exact wire layout (`GPSTPTT\0`, 64B `wm_off`, 192B `GPSTWM1\0`, `chunk_crcs`, `chunk_ones`, `wm_select` complexity), quantized bucket-start docs in `README.md`, Step 21 report |

Review the full change, new files included: `.review/step-21/round-2.diff` plus post-round-2 fixes (`git diff HEAD` + untracked files listed above).

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `timestamps_parse_iso8601_and_signed_unix_strictly` (`test_import.c`) | Leap years (`2000`, `2024`, non-leap `1900`, `2100`), negative fractional floor (`-0.001 -> -1`, `-1.5 -> -2`), year `0001..9999` limits, rejects malformed/overflow/lowercase `t`/`z` | Calendar/leap bug, truncation-toward-zero on pre-1970 fractions, `int64` overflow |
| `import_row_timed_validates_time_before_geo_and_formats_records` (`test_import.c`) | Malformed timestamp checked before `(0,0)` / out-of-range geo; valid timed rows + polylines | Wrong skip counter precedence on bad timestamp at `(0,0)` |
| `wm_params_and_filter_respect_quantized_interval_and_partition_additivity` (`test_wm.c`) | Auto-step `wm_bits <= 16`, closed-interval bucket bounds, sub-step empty `[101,109]`, exact partition additivity `[a,m]+[m+1,b]==[a,b]`, `INT64_MIN`/`INT64_MAX` | Off-by-one bucket mapping, signed overflow, broken partition additivity |
| `wm_roundtrip_boundaries_and_random_queries_match_linear_scan` (`test_wm.c`) | Sizes `1, 2, 447, 448, 449, 896, 4096, 4097, 28671, 28672, 28673, 57344` + `1,835,072` (`super_prefix1[1]`), in-RAM vs streaming byte parity, `wm_range_count_many`, `wm_extract`, `wm_select` (first/mid/last/absent + `UINT16_MAX` guard), `hi=UINT32_MAX`, `wm_cursor_io_reads == wm_bits` (same-chunk coalescing), `wm_cursor_level_regressions == 0` (level-sync BFS) | Chunk/superchunk boundary bugs (`n=28672` sentinel-only chunk), duplicate chunk reads, sequential traversal regression, `wm_select` inversion bug, `UINT32_MAX` wrap |
| `radix_pairs_sorts_128bit_key_value_across_threads` (`test_wm.c`) | 128-bit `(code, ts)` sort across `1/2/4/8` threads, heavy duplicates, negative/extreme timestamps vs `qsort` | Torn `(code, ts)` pair swap, thread race, heavy-bucket degeneration |
| `corrupt_wm_sections_and_bad_headers_are_rejected` (`test_wm.c`) | Non-zero pad byte before `wm_off`, bad flags/`wm_bits`/`t_step`, header/table/chunk CRC flips, out-of-range timestamps, `t_epoch != t_min`, forged-CRC interior `prefix1 ± 1` & non-monotonic `prefix1` & non-zero tail bits, post-first-read in-place chunk corruption & truncation, failing temp factory (`BUILD_TEMP_ERROR` + `errno`), `bucket > max_bucket` push, `tilefile_count_tile_time` bad tile `-1` | CRC bypass, stale `chunk_ok`, subtle interior `prefix1` corruption, temp-file crash, wrong error code |
| `hand_assembled_wm_binary_and_pts_framing_match_design_spec` (`test_wm.c`) | Independently assembled `GPSTWM1\0` binary from `DESIGN.md` byte offsets, forged `max_bucket=2` containing `{0,3,1,2}` rejected at open, 40-byte legacy `.pts` starting with valid 36-byte 0-count timed header decoded as 5 legacy codes | Wire-offset drift vs `DESIGN.md`, contradictory `max_bucket` full-window shortcut, legacy `.pts` misdetection |
| `timed_gpt2_end_to_end_area_render_and_1m_parallel` (`test_wm.c`) | Timed `area_count`/`area_points` (`emit == NULL` + limit stop), tile pixel counts vs linear scan, `1,049,600`-pt 4-quadrant parallel timed render under ASan/UBSan | `emit == NULL` crash, parallel quadrant race, tile/area mismatch |
| `test_time.py` (4 E2E tests) | CLI import/build/pipe/unaligned sub-bucket oracle/0-row/40-byte legacy collision (file + stdin)/unwritable `--tmp`; HTTP `/api/datasets` JSON, exact Z-order CSV (incl. duplicate coords), 400 matrix (`%00`/`%2D`/`INT64_MIN`/`INT64_MAX`), concurrent requests; corrupt WM HTTP 500 + mid-stream chunked CSV abort; Chrome Time Slider (presets, reset, drag-away-and-back, pre-1970, `maxBucket===0`, `600x800` narrow viewport) | End-to-end CLI/HTTP/UI regressions, stale Export link, stuck `…` box count, narrow-viewport slider inaccessible, corrupt HTTP 200 |
| `tests/validate/step-21.sh` | Real 10,064,891-pt T-Drive (and 320k streaming fallback): 1-run == `--mem 1M` (`154` runs, `5 MiB` peak), raw-CSV scan deriving `max_pixel_z10` + 50 Morton-order CSV rows + full RGBA pixels, HTTP peak RSS `< 48 MiB`, `vmmap` `0` regions, corrupt WM 500, `bench --t0 --t1`, mandatory fresh Chrome screenshot `build/validate/step-21.png` | Real-scale accuracy/size/RAM/latency drift, accidental `mmap`, broken UI |

```text
unit        61 passed   0 failed
e2e        168 passed   0 failed
ALL PASSED (build)                                    make check (also TEST_SEED=9 unit: 61 passed 0 failed)
unit        61 passed   0 failed
e2e        168 passed   0 failed
ALL PASSED (build/san)                                make sanitize
check-data: T-Drive (10.1M), GeoLife (24.9M), USGS (4.8M), Porto (83.4M),
            AIS (3 days + 4-run merge), OSM (3 GPX), OpenSky (2 hours),
            GBIF (500k + download.json), NYC (668.5M = DuckDB): ALL PASSED (0 skipped)
Linux GCC 12.2.0 -Werror -D_FILE_OFFSET_BITS=64 -pthread (rust:1-slim-bookworm, read-only):
  GCC12_8_NON_ZLIB_OK (geo.c, for64.c, radix.c, build.c, tilefile.c, area.c, server.c, main.c)
macOS -Wframe-larger-than=8192: FRAME_CHECK_OK=1 (wm.c, import.c, radix.c, gpt2.c, build.c, area.c, tilefile.c, server.c, main.c)
Working-tree step-12:src/render.c cross-build: STEP12_CROSSBUILD_OK
--- tests/validate/step-0a.sh … step-12.sh: ALL PASSED
--- tests/validate/step-19.sh: ALL PASSED (OSM Berlin 2.68B probes=18593 vs 134087, fsync durability OK)
--- tests/validate/step-20.sh: ALL PASSED (T-Drive 0.429x, peak RSS 4.3 MiB, vmmap 0 regions, bench worst p99 11.45 ms)
--- tests/validate/step-5b.sh / make deploy-test: DEPLOY-TEST PASSED
--- tests/validate/step-21.sh (T-Drive, 10,064,891 pts):
  ok  T-Drive (10,064,891 pts) timed .gpt2 built: points=10064891 runs=1 (== --mem 1M points=10064891 runs=154 · --mem 1M peak 5 MiB < 32 MiB) · 57598720 B
  ok  independent raw-CSV scan (10,064,891 pts): time_min=1201959045 time_max=1202492355 step=10s bits=16
  ok  HTTP filtered tiles/count/export matched raw-CSV oracle (day1:22.1ms 1h_rush:15.8ms head:18.3ms tail:26.9ms) · peak RSS 6.3 MiB (< 48 MiB)
  ok  vmmap after filtered queries: v1=1 region, timed .gpt2=0 regions · corrupt WM HTTP 500 · Chrome Time Slider OK (Full=8,529,173 -> First 25%=2,672,219, 0 errors -> build/validate/step-21.png)
  ok  bench timed .gpt2 (Day 1): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:2.46/2.81 5:9.47/9.95 10:16.58/22.08 15:6.90/13.54 20:0.81/5.18 · worst p99: 23.04 ms
--- tests/validate/step-21.sh (320k fallback without data/raw/tdrive_txt):
  ok  320k timed fixture timed .gpt2 built: points=320000 runs=1 (== --mem 1M points=320000 runs=5 · --mem 1M peak 4 MiB < 32 MiB) · 2127040 B
  ok  HTTP filtered tiles/count/export matched raw-CSV oracle (day1:19.6ms 1h_rush:14.3ms head:21.2ms tail:26.2ms) · peak RSS 4.7 MiB (< 48 MiB)
  ok  vmmap after filtered queries: v1=1 region, timed .gpt2=0 regions · corrupt WM HTTP 500 · Chrome Time Slider OK (Full=320,000 -> First 25%=80,104, 0 errors)
  ok  bench timed .gpt2 (Day 1): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:0.72/0.88 5:1.54/11.40 10:14.94/35.40 15:1.41/17.22 20:0.65/6.25 · worst p99: 41.71 ms
```

## Review (Codex)

Run with `tools/review.sh 21` (read-only, fresh context, max 2 rounds). Files in `.review/step-21/`.

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | High #1, `src/build.c:523`, `DESIGN.md:403,748`: 16-bit bucket quantization vs exact raw-second `[t0, t1]` filtering | **Design Decision (left for developer)** — kept 16-bit bucket-start quantization (`q(b) = time_min + b * time_step` in `[t0, t1]`); see **Decisions** below |
| 1 | Medium #2–#4 (`app.js` stale Export link; `wm.c` temp-file `BUILD_READ_ERROR` `strlen(NULL)` crash; `area.c` `emit == NULL` deref) | Fixed & verified in Round 2 |
| 1 | Medium #5–#8 (`wm.c` stale `chunk_ok` reuse; interior `prefix1` drift; `wm_open` invalid timestamps; 64B `wm_off` & `c->io` alignment) | Fixed & verified in Round 2 (removed `chunk_ok`, added `chunk_ones` exact line-by-line check, enforced `IMPORT_TIME_MIN..MAX` & `t_epoch == t_min`, added 0..63 zero pad + `posix_memalign`) |
| 1 | Medium #9 (`wm.c` missing `wm_select`) | Fixed & verified in Round 2 (`wm_select` + multi-chunk tests) |
| 1 | Low #10–#12 (`wm.c` `hi+1` wrap at `UINT32_MAX`; `DESIGN.md` binary offsets; CLI exit 2 on untimed `--t0/--t1`) | Fixed & verified in Round 2 |
| 2 | Medium (partly fixed from R1): `step-21.sh` & `test_time.py` raw-scan `max_pixel_z10`, 50 Morton-order CSV rows, duplicate coords | Fixed post-R2: derived global `max_pixel_z10` and duplicate-preserving top-50 Morton CSV rows purely from raw scan; added 20 duplicate-coord points in both `test_time.py` and `step-21.sh` |
| 2 | Medium (partly fixed from R1): `build.c:175` 40-byte legacy `.pts` starting with 36-byte 0-count timed header | Fixed post-R2: `build_add_mode()` carries `fstat` length class for files and probes 40 bytes on pipes; tested via file & `/dev/stdin` in `test_wm.c` and `test_time.py` |
| 2 | Medium (partly fixed from R1): `wm.c:1568` proof of level-synchronous traversal | Fixed post-R2: `wm_cursor_level_regressions(c) == 0` asserted on diverging window `[1, (1<<wb)-2]` in `test_wm.c` |
| 2 | Medium (new): `app.js:203,213` dragging slider away & back within 150 ms leaves box at `…` / Export hidden | Fixed post-R2: `boxDirty` flag triggers `countBox` on unchanged-window early return; verified in Chrome (`test_time.py` & deliberate break B8) |
| 2 | Medium (new): `wm.c:967` forged `max_bucket < domain_max` could contradict full-window shortcut | Fixed post-R2: `wm_open()` checks `wm_range_count(0, N, max_bucket+1, domain_max) == 0`; tested with `{0,3,1,2}` `max_bucket=2` forged fixture (and B4) |
| 2 | Medium (new): `wm.c:1282,1357,1758` endpoints in same 4 KiB chunk (lines 0 & 10) read/CRC-verified twice | Fixed post-R2: chunk-level coalescing (`ln / WM_CHUNK_LINES > batch_chk_hi`) in `level_rank1_sorted` and `wm_extract`; asserted `wm_cursor_io_reads == wm_bits` (and B5) |
| 2 | Medium (new): `test_wm.c:316` `TEST_SEED=9` `uint16_t(max_b + 1)` wrapped to `0` | Fixed post-R2: guarded `if (max_b < UINT16_MAX)` while preserving `max_b` occurrence check; `TEST_SEED=9 build/tests/unit` passes `61 passed 0 failed` |
| 2 | Low (partly fixed from R1 + 5 new): `step-21.sh` strict Chrome gate, `python3 -I -B`, 320k streaming fallback; `tilefile.c:247` `-1`/`-4` error mapping; `DESIGN.md:476` `wm_select` complexity; `app.css:66` `<= 700 px` bottom dock for Time Slider | All 6 fixed post-R2 and verified (`600x800` Chrome test, 320k fallback `runs=5`, zero `__pycache__`, `tilefile_count_tile_time` `0/1/0 -> -1`) |

**Left for the developer to decide:** Codex High-1 (16-bit bucket quantization vs 32-bit exact raw-second filtering) plus two minor UX/edge choices — all three detailed under **Decisions** below.

## Review (Claude skeptic & Fable security auditor, separate agents)

| Round | Agent & Finding (severity) | What happened |
|---|---|---|
| 1 | Claude Opus 5.5 (`APPROVE`, `high=0 medium=0 low=4`): `gpt2_writer_push_timed` `bucket > max_bucket` guard, `step-21.sh` raw-CSV scan oracle, 0-row timed `.pts` explicit test, `step-12:src/render.c` cross-build verification | All 4 fixed/tested (0-row untimed `.gpt2` behavior documented under **Decisions**) |
| 1 | Claude Fable 5.2 (`REQUEST CHANGES`, `high=1 medium=4 low=10`): 32B->36B timed `.pts` framing disjointness, `wm_open` `t_min..t_max` bounds, `open_run_file_mode` double stderr, `server.c` `%00`/`%2D`/`INT64_MIN`/`INT64_MAX` tests, `DESIGN.md`/`README.md` sync, `#file` badge | All fixed except L9 (`#file` badge `${dataset.id}.gpt` kept for `test_page.py:143` compatibility; see **Decisions**) |
| 2 | Claude Opus 5.5 (`REQUEST CHANGES`, **zero C bugs**, `medium=2 low=2`): M1 `app.js` drag-away-and-back stuck `…`; M2 `test_wm.c` missing 4 KiB chunk (`28671/28672/28673/57344`) & 64-chunk `super_prefix1` (`1,835,072`) boundaries; L3 `README.md:194` `/count` bucket wording; L4 `tilefile.c:247` `-4` I/O mapping | All 4 fixed post-R2 and verified under ASan/UBSan |

## Review (Gemini 4 Neon High Judge & Post-Round-2 Sign-Off)

| Round | Agent & Role | Outcome |
|---|---|---|
| Pre-build | Gemini 4 Neon High (CLI/HTTP/UI/Oracle Architect) | Designed UB-free closed-interval partition-additive bucket filter, Hinnant UTC/Unix parser, HTTP 400 matrix, and CSP-clean browser Time Slider |
| Post-R1 | Gemini 4 Neon High (Independent Judge) | Consolidated all 3 Round 1 reviews into 20 Must-Fixes + 3 Design Decisions |
| Post-R2 | Gemini 4 Neon High (Independent Sign-Off Auditor) | Audited every Round 2 fix directly on disk across all 15 Codex R2 + Opus R2 findings and confirmed all 3 Design Decisions cleanly scoped; issued **`SIGN-OFF: PASS`** |

## Proof the tests catch bugs

Every deliberate break was planted in a throwaway scratch copy in `/tmp` (deleted immediately afterwards); the real tree was never modified.

| # | Deliberate break (in a scratch copy) | Test that failed |
|---|---|---|
| B1 | `src/import.c`: drop negative-fractional floor (`if (frac_nonzero) mag++;`) in `import_parse_timestamp()` | `tests/unit/test_import.c:389` (`timestamps_parse_iso8601_and_signed_unix_strictly`: `parse_ts_ok("-0.001", -1)`) |
| B2 | `src/wm.c`: change ceil to floor for lower bucket bound in `wm_make_filter()` | `tests/unit/test_wm.c:205` (`wm_params_and_filter_respect_quantized_interval_and_partition_additivity`: `[101, 109]` empty) |
| B3 | `src/wm.c`: disable exact `line.prefix1 != running` continuity check in `read_verified_lines()` | `tests/unit/test_wm.c:856` (`corrupt_wm_sections_and_bad_headers_are_rejected`: forged-CRC interior `prefix1 + 1`) |
| B4 | `src/wm.c`: disable open-time `max_bucket < domain_max` check in `wm_open()` | `tests/unit/test_wm.c:1029` (`hand_assembled_wm_binary_and_pts_framing_match_design_spec`: forged `max_bucket=2`) |
| B5 | `src/wm.c`: revert same-chunk coalescing in `level_rank1_sorted()` | `tests/unit/test_wm.c:482` (`wm_roundtrip_boundaries_and_random_queries_match_linear_scan`: `wm_cursor_io_reads == wm_bits`) |
| B6 | `src/wm.c`: off-by-one (`+ 1u`) in `wm_select()` `bit == 0` chunk binary search | `tests/unit/test_wm.c:352` (`wm_roundtrip_boundaries_and_random_queries_match_linear_scan`: `wm_select` `last_pos`) |
| B7 | `src/area.c`: remove `emit == NULL` delegation in `area_points_checked_time()` | `tests/unit/test_wm.c` (`timed_gpt2_end_to_end_area_render_and_1m_parallel`: `SIGSEGV`, exit `-11`) |
| B8 | `www/app.js`: remove `boxDirty` recount on unchanged slider return in `applyTimeFilter()` | `tests/e2e/test_time.py` (`test_chrome_time_slider_filters_tiles_counts_box_and_export`: box stuck at `…`, Export hidden) |

The code was restored exactly afterwards: yes (real tree was never modified during proofs).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `make check && make sanitize` | `ALL PASSED (build)` and `ALL PASSED (build/san)` | `unit 61 passed 0 failed`, `e2e 168 passed 0 failed` under both (plus `TEST_SEED=9`: `61 passed 0 failed`) |
| `make check-data` | All 9 real datasets pass with 0 skipped | All 9 datasets passed (T-Drive, GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC 668.5M = DuckDB) |
| `bash tests/validate/step-21.sh` | 5 `ok` lines on real 10M T-Drive + fresh `build/validate/step-21.png` | All 5 `ok` lines passed (`57.6 MB`, 1-run == `--mem 1M` `5 MiB`, raw-CSV oracle exact match, peak RSS `6.3 MiB`, `vmmap` `0` regions, Day 1 `bench` worst p99 `23.04 ms`, Chrome Time Slider `8,529,173 -> 2,672,219`, visually inspected screenshot) |
| `build/gpstiles info build/validate/tdrive-timed.gpt2` | `format=2`, `time_min=1201959045`, `time_max=1202492355`, `time_step=10`, `time_bits=16` | Matched exactly (`points=10064891`, `bytes=57598720`, `superblocks=2458`, `pyramid_tiles=71`) |
| `make deploy-test` | `DEPLOY-TEST PASSED` | `DEPLOY-TEST PASSED` |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | (pending developer approval) | |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (Orchestrator + Builder) | Coordinated 4-model council, implemented all Step 21 modules/UI/tests/validator/docs, resolved all Round 1 & Round 2 findings, profiled and delivered the 14× batched `0/1->4->7->8` tile refinement speedup, ran all verification suites, GCC/stack checks, and 8 deliberate breaks |
| Claude Opus 5.5 | Pre-build C11 binary spec (`GPSTPTT\0`, `GPSTWM1\0`, chunk CRCs, streaming WM builder, depth-step refinement); Skeptic Reviewer Rounds 1 (`APPROVE`) & 2 (zero C bugs found; caught `app.js` `boxDirty`, chunk/`super_prefix1` test boundaries, `README.md:194`, `tilefile.c:247`) |
| Claude Fable 5.2 | Round 1 Security, Framing & Spec Auditor (36-byte `GPSTPTT\0` mod-8 disjointness, `IMPORT_TIME_MIN..MAX` open bounds, HTTP 400 fuzz cases, `DESIGN.md`/`README.md` alignment) |
| Codex CLI | Pre-build regression/portability audit; official `tools/review.sh 21` Reviewer Rounds 1 & 2 (caught stale Export link, temp-file `strlen(NULL)` crash, `emit == NULL`, stale `chunk_ok`, interior `prefix1`, 64B alignment, `wm_select`, 40-byte legacy collision, same-chunk double read, forged `max_bucket`, `TEST_SEED=9`, `<= 700 px` Time Slider, raw-scan `max_pixel_z10` + 50 CSV rows) |
| Gemini 4 Neon High | Pre-build CLI/HTTP/UI/Oracle Architect; Round 1 Judge (20 Must-Fixes + 3 Design Decisions); Post-Round-2 Sign-Off Auditor (`SIGN-OFF: PASS`) |

## Decisions

1. **16-bit bucket quantization vs 32-bit exact raw seconds (Codex High-1 — approved 2026-12-16):**
   - **Chosen:** Quantize timestamps at build time into up to 16-bit buckets (`wm_bits <= 16`, `b = floor((t - time_min) / time_step)`, `q(b) = time_min + b * time_step`). A query `[t0, t1]` matches every point whose bucket start time `q(b)` lies in `[t0, t1]`.
   - **Why (rejected alternative):** Storing 32-bit raw seconds in the Wavelet Matrix doubles WM depth (`wm_bits = 32`), disk size, and `pread()` latency (~2× slower across all 25 zooms), while storing a parallel `4*N` residual array adds `+40 MB` on T-Drive / `+10.7 GB` on 2.68B OSM and breaks pure-WM filtered counts/tiles without scanning residual arrays. With 16-bit buckets, 10M T-Drive gets 10-second granularity at `54.9 MiB` (28.5% smaller than untimed v1 `.gpt`) and `23.04 ms` worst p99 across all 25 zooms; spans `<= 65,535 s` (`~18.2 h`) get exact 1-second resolution via `--time-step 1`; and closed-interval matching on `q(b)` guarantees exact partition additivity (`count([a,m]) + count([m+1,b]) == count([a,b])` for every integer cut `m`).
   - **`DESIGN.md` updated (approved):** Updated `docs/DESIGN.md` §12.8 to specify quantized bucket-start semantics matching §9.3 and `README.md`.
2. **`#file` header badge in `www/app.js` (Fable L9):** Kept `${dataset.id}.gpt` so pre-Step-21 `tests/e2e/test_page.py:143` (`text("file") == "first.gpt"`) remains untouched and `/api/datasets` JSON schema stays minimal.
3. **0-row timed `.pts` input (Opus LOW-3):** `gpstiles build` on a valid 36-byte `N = 0` timed `.pts` produces a valid empty untimed `.gpt2` (`flags = 0`, no `time_*` keys, `--t0/--t1` rejected with exit 2) rather than fabricating synthetic `t_min`/`t_max`.

## Not verified

- **Linux native GCC 12 link + runtime execution with `zlib1g-dev`:** Docker `rust:1-slim-bookworm` verified GCC 12.2.0 `-Werror -D_FILE_OFFSET_BITS=64 -pthread -fsyntax-only` on the 8 non-zlib modules (`geo.c`, `for64.c`, `radix.c`, `build.c`, `tilefile.c`, `area.c`, `server.c`, `main.c`), but lacked `/usr/include/zlib.h`, so `import.c`, `wm.c`, `gpt2.c`, and `render.c` were compiled & tested on macOS Clang + ASan/UBSan rather than linked/executed natively under Linux GCC 12.
- **Cold OS page-cache & 2 GiB / 4 GiB RAM-cap Docker benchmarks:** Planned for Step 23 (`bench/`).
- **`tests/validate/step-13.sh` Porto bench cold-cache artifact & `step-14.sh`–`step-18.sh` multi-hour full-dataset rebuild scripts:** In `make verify`, `step-13.sh` matched all 20 `.gpt` files (including 2.68B OSM and 287M GBIF) byte-for-byte against Step 12, then hit cold page-cache eviction on Porto (`128.16 ms` vs `50 ms`) right after its 44 GB sweep; standalone warm `build/gpstiles bench build/validate/porto.gpt` measured `0.94 ms` (z0–5) / `21.64 ms` (z0–13), matching Step 20 (`0.94 ms` / `21.89 ms`) with `src/render.c` untouched. `step-14.sh`–`step-18.sh` were not re-run in full because `make check-data` already verified all 9 real datasets (including 668.5M NYC Taxis = DuckDB).
- **Non-Chrome browsers:** Time Slider was verified automatically in headless Google Chrome (including `600x800` mobile viewport) and by inspecting `build/validate/step-21.png`; Safari and Firefox were not tested live.

## Next
- Start **Step 22** (`docs/DESIGN.md` §12.8): 8-bit indexed PNG (`PLTE`+`tRNS`+LUT with RGBA fallback > 255 colors), fixed worker thread pool, HTTP/1.1 keep-alive, `ETag`/`Cache-Control`, and export concurrency isolation.

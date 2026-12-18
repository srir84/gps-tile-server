# Step 26: Sub-5 ms spatio-temporal engine

## Summary

| | |
|---|---|
| **Built** | Level-synchronous batched Wavelet Matrix primitives (`wm_range_count_many`, `wm_range_count_total`, `wm_range_count_partition`) with Kernel B `wpfx[7]` SIMD/popcnt ranking, two-phase coalesced timed `/count` (`wm_extracts == 0`), whole-tile pyramid-prefix-sum timed rendering (adaptive Direct `1×1` vs `4×4 → 1×1`, deleting recursive `refine_time_cell` and per-tile quadrant threads, adding first-use pixel-cut proof), and `v1.0.0` byte-identical cached-palette PNG rendering |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-18 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 26`, R1 + R2) · Claude Opus 5.5 (design + R1 + R2) · Claude Fable 5.2 (R1 + R2) |

## Design
- **Level-synchronous batched Wavelet Matrix (`src/wm.h`, `src/wm.c`):** Added `wm_range_count_many()`, `wm_range_count_total()` (sum-only, merging touching intervals at every level as gaps collapse), and `wm_range_count_partition()` (zero-copy contiguous partition BFS writing sequentially into `counts[0..k)` + exact `*sum_out`). All three drop empty intervals per level (`na == nb`), stop early after each bound's lowest set bit (`last_one_level`), deduplicate adjacent/cross-seam endpoints (`pack_branch_endpoints`/`update_branch`, plus touching-endpoint rank sharing `touch_ab`/`touch_ba` in cached partition mode), and rank chunks via Kernel B (`wpfx[7]` pre-computed line prefix popcounts + zero-prescan `eval_chunk_ranks_{base,hw}` with hardware `popcnt` on x86-64). Retained cursor scratch cap raised to `WM_CURSOR_RETAIN_U_CAP = 262144u` so dense tiles avoid per-request reallocations.
- **Two-phase coalesced timed `/count` (`src/area.c`):** `area_count_checked_time` + `walk_timed_count` + `collect_edge_cb` collect all interior quadtree cells and edge-leaf matching point runs (using pre-spread Morton `sx0/sx1/sy0/sy1` and run state carried across 64-key `gpt2_scan` callbacks) into sorted coalesced intervals evaluated via `wm_range_count_total()` with **zero `wm_extract`s**. Bounded mid-walk flushes (`TIME_COUNT_INIT_CAP = 4096`, `TIME_COUNT_BATCH_CAP = 16384`, both `#ifndef`-overridable with `_Static_assert(... >= SCAN_LIMIT + 1u)`) cap scratch memory. The export path (`area_points_checked_time`) remains cleanly separated with `TIME_EXPORT_PRUNE_MIN = 4096`.
- **Whole-tile timed render from pyramid prefix sums (`src/gpt2.h`, `src/gpt2.c`):** Replaced recursive `refine_time_cell`, `scan_time_leaf`, and per-tile `pthread_create` quadrant workers (all deleted, along with `#include <signal.h>`) with `gpt2_tile_counts_time`. Dense tiles load Morton-ordered pixel prefix sums via unified `decode_pyr_blob` (with 1-byte LEB128 fast path) + `gpt2_load_pyr_blob`, enforce spatial and first-use pixel-cut integrity (`verify_pyr_against_dir` + `verify_pyr_pixel_cuts`, tracked per tile in `_Atomic uint32_t *pidx_cuts_verified` across both narrow and full-span timed windows), and solve adaptively: Direct `1×1` (`wm_range_count_partition` into sequential `sc->raw_cnt` + single scatter into row-major `counts[]`) when `tile_total >= 2 * nb4 || ne <= 256`, else `4×4 → 1×1`. Sparse tiles (`< pyr_thresh`) build the same compact sorted prefix-sum array via a single Morton scan (`next_sb` verified).
- **Zero-allocation `v1.0.0`-identical PNG palette path (`src/render.c`):** Cached `small_rgb[256]` keyed on `(small_ready, small_max)` + `small_idx[256]` + lazy `memo_dirty` reset + 4-pixel zero-skip in Pass 1. Preserves exact raster-order `PLTE`, `tRNS`, and `> 255`-color RGBA (`color_type=6`) fallback — **100% byte-identical PNG SHA-256 to `v1.0.0`**.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/wm.h`, `src/wm.c` | changed | `wm_range_count_many`, `wm_range_count_total`, `wm_range_count_partition`, Kernel B `wpfx[7]` + `eval_chunk_ranks_{base,hw}`, empty-dropping, `last_one_level`, endpoint dedup + cached touching-endpoint sharing, `WM_CURSOR_RETAIN_U_CAP = 262144u` |
| `src/area.c` | changed | Two-phase coalesced timed `/count` (`area_count_checked_time`, `walk_timed_count`, `collect_edge_cb`, pre-spread Morton, bounded flush with `_Static_assert` guards, `wm_extracts == 0`), separated `TIME_EXPORT_PRUNE_MIN = 4096` for export |
| `src/gpt2.h`, `src/gpt2.c` | changed | Deleted `refine_time_cell`/`scan_time_leaf`/quadrant threads/`<signal.h>`; unified `decode_pyr_blob` + `gpt2_load_pyr_blob`; `_Atomic uint32_t *pidx_cuts_verified` + `verify_pyr_against_dir` + `verify_pyr_pixel_cuts`; adaptive Direct `1×1` vs `4×4 → 1×1` timed solver; updated `gpt2.h` doc comment |
| `src/render.c` | changed | `small_rgb[256]` cache keyed on `small_max`, `small_idx[256]`, lazy `memo_dirty` clear, 4-pixel zero-skip (byte-identical PNG output to `v1.0.0`) |
| `tests/unit/test_render.c` | changed | Upgraded `verify_png_pixels` to enforce exact `v1.0.0` raster-order `PLTE` bytes & palette indices across all tests; added back-to-back `max` switching (`0 → 1 → 10 → 1000 → 100000 → 10 → 0`) |
| `tests/unit/test_wm.c` | changed | Tightened `check_wm_instance` (`io_reads <= wm_bits`); added 3 Step 26 unit suites (`wm_batch_total_and_partition_edge_cases_match_oracle`, `timed_bbox_10000_case_differential_fuzz_zero_extracts` incl. 18,000-run batch flush + >64 duplicate level-32 walk, `timed_pyramid_solver_adaptive_and_cut_corruption_rejected`) |
| `tests/e2e/test_step26.py` | added | End-to-end HTTP/CLI tests: exact Python oracle with `wm_extracts=0`, dense `11/1686/776` multi-pixel `4×4 → 1×1` + Direct `1×1` RGBA parity, forged `5+5 → 6+4` pyramid returning HTTP 500 on both full-span and narrow timed windows (cold & post-untimed-warm) with bounded-deadline stderr check |
| `docs/DESIGN.md` | changed | Updated §9.3 Wavelet Matrix query description (approved on sign-off) from recursive `0/1→4→7→8` refinement / quadrant threads to Step 26 pyramid-prefix-sum adaptive solver & two-phase `/count` |
| `docs/steps/README.md` | changed | Indexed `step-26.md` |
| `tests/validate/step-26.sh` | added | Automated Step 26 gate: stripped size `≤ 512 KiB` + exact zlib-only allowlist, Step 12 `src/render.c` cross-build, portable+streaming+tiny-batch(`65/128`) unit suite, real T-Drive 10.1M (canonical `±85.05` World box, independent raw `.pts` scan for `t_min/t_max/max_z11`/counts/RGBA, nearest-rank p50/p95, `11/1686/776` `1h ≤ 2 ms` / `1d ≤ 4 ms`, mandatory 9/9 `v1.0.0` byte-identical PNG SHA-256 incl. verified sparse `< 131K` + partially-filtered RGBA `color_type=6`), and head-to-head Docker 4 GiB/4 CPU report gate (`validate_summary_json` + exact `src_fingerprint` + `parity.ok` + 9/9 wins) |

Review the full change, new files included: `.review/step-26/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_render.c` (expanded) | Exact `v1.0.0` raster-order `PLTE` bytes & palette indices on every indexed PNG test + back-to-back `max` switching (`0..100000`) | Stale `small_rgb` cache leaking across tiles with different `max`, palette-order regressions, broken 4-pixel zero-skip or RGBA fallback |
| `wm_batch_total_and_partition_edge_cases_match_oracle` (`test_wm.c`) | `wm_bits` 1..16, `lo == hi`, `UINT32_MAX`, `lo > hi`, cached vs uncached exact `ranks` parity on touching `[0, n)` partition, deterministic full-depth coalescing (`io_reads == 8`), true empty-interval dropping (`[129, 255]` `io_reads == 1`), deep last-level chunk corruption on fresh cursors | Broken `last_one_level`, touching-endpoint rank mismatch or aliasing UB, failed empty-interval dropping, missed last-level corruption |
| `timed_bbox_10000_case_differential_fuzz_zero_extracts` (`test_wm.c`) | 10,000 random + adversarial bbox × window cases against independent quantized-timestamp oracle, 84 duplicate codes (`> SCAN_LIMIT=64`) reaching level 32, cached + uncached adversarial boxes, `wm_extracts == 0`, plus deterministic 36,000-point / 18,000-disjoint-run mid-walk batch flush (`intervals > 16384`) | Edge-leaf run loss/merging bug, pre-spread Morton mask bug, level-32 duplicate handling bug, lost or double-counted intervals across mid-walk batch flush, accidental `wm_extract` fallback |
| `timed_pyramid_solver_adaptive_and_cut_corruption_rejected` (`test_wm.c`) | Multi-pixel `4×4` blocks hitting `cnt4 == raw4` and Stage 2 `wm_range_count_many`, 1-pixel block, active-filter all-match (`tmax = tmin+600`), `ne == 1`, sparse + `next_sb`, forged `5+5 → 6+4` rejected cold & post-untimed-warm on both full-span & narrow timed windows, forged `pe->tile_points` rejected on empty-result window | Broken `+ tile_lo` prefix-sum offset, Stage 2 index/sum bug, skipped `verify_pyr_pixel_cuts` on full-span or post-untimed-warm timed renders, skipped spatial check on empty window |
| `tests/e2e/test_step26.py` | End-to-end HTTP `/count` & `/tiles` against independent Python oracle (`wm_extracts=0`), dense `11/1686/776` multi-pixel `4×4 → 1×1` + Direct `1×1` RGBA parity, forged `5+5 → 6+4` HTTP 500 on both full-span & narrow timed windows after untimed warm-up + bounded-deadline stderr check | End-to-end server wiring or HTTP status/header regressions, silent `200` on forged pyramid timed renders |
| `tests/validate/step-26.sh` | Stripped size `≤ 512 KiB` + exact zlib-only deps, Step 12 `render.c` cross-build, portable+streaming+tiny-batch(`65/128`) unit suite, T-Drive 10.1M raw `.pts` oracle + 9/9 `/count` + `11/1686/776` `1h`/`1d` + mandatory 9/9 `v1.0.0` PNG SHA-256 + matching-`src_fingerprint` Docker 4 GiB/4 CPU head-to-head gate | Binary bloat/extra deps, ABI break, tiny-batch overflow, latency or PNG byte-identity regression, stale benchmark report |

```text
# macOS arm64 Clang (exact frozen tree):
make check:
  unit        78 passed   0 failed
  e2e        194 passed   0 failed
  ALL PASSED (build)

make sanitize (ASan + UBSan):
  unit        78 passed   0 failed
  e2e        194 passed   0 failed
  ALL PASSED (build/san)

make tsan (ThreadSanitizer):
  unit        78 passed   0 failed
  e2e        194 passed   0 failed
  ALL PASSED (build/tsan)

make check-data (all 9 real datasets — T-Drive, GeoLife 24.9M, USGS 4.8M, Porto 83.4M, AIS, OSM, OpenSky, GBIF 287M, NYC 668.5M = DuckDB):
  ALL PASSED (exit 0; NYC Times Square 87,424,110 = DuckDB, T-Drive 11/1686/776 all 65,536 px = Python, peak=8,145)

make release-test:
  release: smoke test green on the unpacked package (http://127.0.0.1:62529)

make deploy-test:
  DEPLOY-TEST PASSED

# Linux arm64 Clang (Docker):
  stripped=461960 B (<= 524,288 B), NEEDED=[libm.so.6, libz.so.1, libc.so.6]
  release: 78/78 · portable+streaming+tiny-batch(65/128): 78/78 · ASan+UBSan+LSan(detect_leaks=1): 78/78 · TSan: 78/78

# Linux amd64 GCC 13 + Clang 18 (Docker):
  gcc   stripped=461104 B, popcnt=36, NEEDED=[libm.so.6, libz.so.1, libc.so.6] · release 78/78 · portable+tiny-batch 78/78 · ASan+UBSan+LSan 78/78
  clang stripped=478472 B, popcnt=58, NEEDED=[libm.so.6, libz.so.1, libc.so.6] · release 78/78 · portable+tiny-batch 78/78 · ASan+UBSan+LSan 78/78
```

### Head-to-Head 4 GiB / 4 CPU Docker Benchmark (`T-Drive 10.1M`, exact count parity)

Generated from the exact frozen tree (`src_fingerprint = 46eb0c4459c0+8224a5416d7b03b2`, `build/bench/step26_time_tdrive.json`, 20 warm repeats per query, equal `--memory=4g --memory-swap=4g --cpus=4`):

| Engine | Disk Size | Max `VmHWM` | Max `memory.peak` | Ingest (s) |
|---|---:|---:|---:|---:|
| `gpstiles_v2` | **54.9 MiB** | **33.3 MiB** | **47.2 MiB** | n/a |
| `clickhouse_morton` | 74.7 MiB | 1.03 GiB | 659.0 MiB | 2.8 |
| `clickhouse_time` | 119.1 MiB | 1.01 GiB | 597.3 MiB | 3.2 |
| `postgis` | 1.54 GiB | 754.4 MiB | 1.40 GiB | 19.5 |

| Query | `gpstiles_v2` warm (tile / VM-cold) ms | `clickhouse_morton` warm (VM-cold) ms | `clickhouse_time` warm (VM-cold) ms | `postgis` warm (VM-cold) ms | Exact Count |
|---|---:|---:|---:|---:|---:|
| World · Full span | **0.12** (tile 0.45 / cold 1.45) | 45.25 (cold 53.45) | 21.17 (cold 27.44) | 311.02 (cold 400.52) | 10,064,891 |
| World · 1 Day | **0.15** (tile 0.36 / cold 4.07) | 47.10 (cold 54.10) | 4.85 (cold 8.70) | 286.04 (cold 370.50) | 1,603,706 |
| World · 1 Hour | **0.13** (tile 0.31 / cold 3.19) | 46.21 (cold 52.97) | 1.75 (cold 5.07) | 15.31 (cold 353.04) | 89,843 |
| Beijing Ring · Full span | **0.45** (tile 2.91 / cold 12.04) | 89.31 (cold 107.26) | 38.20 (cold 44.85) | 295.19 (cold 388.64) | 7,388,907 |
| Beijing Ring · 1 Day | **0.48** (tile 2.70 / cold 16.77) | 87.56 (cold 106.34) | 7.63 (cold 13.44) | 103.26 (cold 453.34) | 1,132,149 |
| Beijing Ring · 1 Hour | **0.38** (tile 1.40 / cold 12.73) | 86.70 (cold 107.64) | 2.45 (cold 7.74) | 14.73 (cold 297.75) | 78,253 |
| Central Grid · Full span | **0.65** (tile 3.69 / cold 12.66) | 21.76 (cold 34.11) | 38.37 (cold 46.67) | 131.36 (cold 1112.44) | 1,529,625 |
| Central Grid · 1 Day | **0.79** (tile 3.72 / cold 24.70) | 21.75 (cold 31.74) | 7.87 (cold 12.92) | 113.93 (cold 793.64) | 221,696 |
| Central Grid · 1 Hour | **0.64** (tile 2.30 / cold 19.84) | 22.20 (cold 30.85) | 2.71 (cold 5.53) | 55.00 (cold 473.27) | 16,861 |

Result: `gpstiles_v2` passes `<= 5 ms` p50 / `<= 8 ms` p95 on **9/9**, beats `clickhouse_morton` **9/9 (27.5×–377×)**, beats `clickhouse_time` **9/9 (4.2×–176×)**, and beats `postgis` **9/9 (39×–2,592×)** (vs `609.61 ms` on `Central Grid · 1 Day` in `v1.0.0` — **772× faster**).

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | #1 HIGH (`src/wm.c:3072`): C11 `restrict` aliasing UB on `pb`/`ob` vs `c->part_b`/`c->orig_b` | Fixed in R1 (verified clean in R2): removed `pb`/`ob` `restrict` aliases and wrote directly through `c->part_b`/`c->orig_b`. |
| 1 | #2 HIGH (`tests/validate/step-26.sh:299`): validator compared native latency against stale commit `80cb200` Docker JSON, widened World box, omitted full-span `t0`/`t1` | Fixed in R1 + completed in R2: validator now uses exact canonical `bench/run.py:589` `-180,-85.05,180,85.05`, explicit `t0/t1` on Full span, validates `build/bench/step26_time_tdrive.json` with `validate_summary_json` + matching current `src_fingerprint` + `preset=="tdrive"` + `cpus==4` + `"4g"` + `parity.ok is True`, and re-ran Docker `time-compare` on the frozen tree. |
| 1 | #3 MEDIUM (`src/gpt2.c:2872`, `test_step26.py:306`): full-span timed request bypassed pixel-cut proof on `5+5 → 6+4` forgery | Fixed for all timed requests (including full-span `?t0=min&t1=max`, both cold and after untimed warm-up — HTTP 500 asserted). Untimed `gpt2_tile_counts` intentionally stays at 1 `pread()` (see Decisions & Left for developer). |
| 1 | #4 MEDIUM (`tests/validate/step-26.sh:111`): count oracle silently disappeared when `.pts` absent; didn't validate `parity.ok` | Fixed in R1 + tightened in R2: validates benchmark JSON via `bench_cfg.validate_summary_json`, requires `parity.kind == "count"` and `parity.ok is True` for all 9 labels unconditionally. |
| 1 | #5 MEDIUM (`tests/validate/step-26.sh:279`): p95 index 42 vs nearest-rank 43 on 45 samples | Fixed in R1 (verified in R2): uses `bench/config.py`'s `nearest_rank_percentiles`. |
| 1 | #6 MEDIUM (`tests/validate/step-26.sh:324`): missing `v1.0.0` tag passed `0/0` PNG identity | Fixed in R1 (verified in R2): missing `v1.0.0` tag fails validation when T-Drive is present; requires all 9/9 byte-identical PNGs. |
| 1 | #7 MEDIUM (`src/wm.c:3196`): cached partition duplicated touching-endpoint rank & scheduled branches separately | Partly fixed by design (see Decisions): cached partition now shares touching-endpoint rank (`touch_ab`/`touch_ba`) with exact cached==uncached rank-count parity tested in `test_wm.c:2378`; kept zero-copy in-place `b`-then-`a` branch evaluation on warm cache hits rather than adding a combined cross-seam cold read buffer. |
| 1 | #8 MEDIUM (`tests/unit/test_wm.c:2273`): `[128, 255]` exited via `last_one_level`, not empty-interval dropping | Fixed in R1 (verified in R2): switched to `[129, 255]` on zero-only fixture asserting `io_reads == 1`. |
| 1 | #9 MEDIUM (`tests/unit/test_wm.c:2574`): 10,000-case fuzz oracle called `wm_bucket_of`/`wm_make_filter` | Fixed in R1 (verified in R2): oracle computes quantized timestamps independently from raw `t_min` and 10 s step. |
| 1 | #10 MEDIUM (`tests/unit/test_wm.c:2426`): 10,000-point fixture couldn't cross 16,384-interval batch flush | Fixed in R1 (verified in R2): added deterministic 36,000-point / 18,000-disjoint-run fixture crossing `TIME_COUNT_BATCH_CAP = 16384` + tiny-cap (`65/128`) validator suite. |
| 1 | #11 LOW (`src/gpt2.h:123`, `docs/DESIGN.md:483`): stale refine/quadrant docs | Fixed `src/gpt2.h:123` in R1; proposed `docs/DESIGN.md:483` update under Decisions below (per `AGENTS.md`, not edited silently). |
| 2 | R1-#2 HIGH (`step-26.sh:424`, `:101`): stale saved `src_fingerprint` & `±85` vs `±85.05` World box | Fixed: `step-26.sh` updated to `±85.05`, requires exact matching `src_fingerprint`, `preset=="tdrive"`, `cpus==4`, `"4g"`, `validate_summary_json`, and Docker benchmark was re-run on the final tree (`fp=46eb0c4459c0+8224a5416d7b03b2`). |
| 2 | R1-#3 MEDIUM (`src/gpt2.c:2882`, `test_step26.py:317`): untimed dense path still serves `5+5 → 6+4` forgery (HTTP 200) | Kept by design and escalated to Decisions (see below): adding `verify_pyr_pixel_cuts` to untimed `gpt2_tile_counts` would turn OSM 2.68B cold `0/0/0` from 1 `pread()` (`14.34 ms <= 15.0 ms`) into thousands of superblock reads; every timed path (narrow and full-span) verifies cuts and returns HTTP 500. |
| 2 | R1-#4 MEDIUM (`step-26.sh:114`): fallback didn't check `parity.ok is True` / schema | Fixed: calls `bench_cfg.validate_summary_json` and enforces `parity.kind == "count" and parity.ok is True`. |
| 2 | R1-#7 MEDIUM (`src/wm.c:3208,3225`): cached partition still schedules `b` and `a` branches separately for cold adjacent chunks | Kept by design (see Decisions): sharing touching-endpoint rank preserves exact rank parity and zero `u_pos` copy on warm cache hits, which is the critical Step 26 warm-tile path. |
| 2 | R1-#11 LOW (`docs/DESIGN.md:483`): architecture text still describes refine/quadrant | Proposed under Decisions for developer approval before editing `docs/DESIGN.md`. |
| 2 | New #1 MEDIUM (`step-26.sh:314,395`): dense full URL lacked `t0/t1`; RGBA fixture had no excluded bucket | Fixed: dense full URL passes explicit `?t0={t_min}&t1={t_max}`; synthetic RGBA fixture adds 500 out-of-window points and asserts `color_type == 6`, `X-Points == rgba_in_window < rgba_total_recs`, and byte-identity vs `v1.0.0`. |
| 2 | New #2 LOW (`src/area.c:468,488`): tiny `TIME_COUNT_INIT_CAP=1` with small batch cap could overflow | Fixed: added `_Static_assert(TIME_COUNT_INIT_CAP >= SCAN_LIMIT + 1u, ...)` alongside `TIME_COUNT_BATCH_CAP`. |
| 2 | New #3 LOW (`tests/e2e/test_step26.py:331`): stderr check immediately after HTTP 500 could race logger | Fixed: polls stderr with bounded 2 s deadline for `"pyramid"` / `"cut"`. |
| 2 | New #4 LOW (`tests/validate/step-26.sh:331`): failed `v1.0.0` startup could leak first server | Fixed: moved both server launches inside `try ... finally` with per-handle `None` guards. |

Left for the developer to decide: none (both decisions approved by developer 2026-12-18: untimed 1-`pread()` fast path retained alongside mandatory timed pixel-cut verification, and `docs/DESIGN.md:483` updated to match).

## Review (Claude skeptic, separate agent)

| Round | Finding (severity) | What happened |
|---|---|---|
| 1 (Opus 5.5) | 0 CRIT, 0 C bugs; H1 (`v1.0.0` 0/0 pass loophole), M1 (mixed-block Stage 2 & `cnt4 == raw4` uncovered), M2 (batch flush uncovered in `make check`), M3 (hard-coded `max_z11=8145`), M4 (untimed vs timed forged pyramid decision), M5 (raster-order `PLTE`/PNG byte check), L1–L5 (`pidx_verified` test-before-set, `flt->empty` order, retained `262144` scratch cap, independent fuzz oracle) | Fixed H1, M1, M2, M3, M5 (raster-order `PLTE` in `test_render.c` + mandatory 9/9 `v1.0.0` SHA-256 in `step-26.sh`), L1, L2, L3 (`WM_CURSOR_RETAIN_U_CAP = 262144u`), L5; documented M4 under Decisions. |
| 1 (Fable 5.2) | 0 CRIT/HIGH, 0 C bugs; M1 (`v1.0.0` & oracle loopholes), M2 (overridable batch-flush caps), M3 (forged pyramid untimed vs timed + stderr check), M4 (billion-scale cold cut-proof cost), M5 (PNG palette/color-type coverage), M6 (active-filter all-match & multi-pixel Stage 2), L/Nits (`restrict` UB, `empty` check order, x86-64 `popcnt` verification, sticky-error corruption test, >64 dup level-32 walk, split error messages) | Fixed M1, M2, M5, M6, and all L/Nits (including Docker Linux amd64 GCC 13 + Clang 18 `popcnt` + ASan/LSan verification); documented M3 & M4 under Decisions and Not verified. |
| 2 (Opus 5.5) | 0 CRIT, 0 HIGH, 0 C bugs; M1 (stale `src_fingerprint`/caps check in `step-26.sh`), M2 (`±85` vs `±85.05` World box), M3 (record untimed vs timed forged pyramid decision), M4 (record cold cut-proof cost decision), M5 (verify sparse tile `14/13490/6210` is `< 131,072` & non-empty); L1–L5 (SKIPPED line if `.pts` absent, `DESIGN.md:483` proposal, stale comments in `test_wm.c`, golden byte PNG in `make check`) | Fixed M1, M2, M5 (asserts `0 < sp_raw_pts < 131072`: `74,576`), L1, L3, L4; recorded M3, M4, L2 under Decisions and L5 under Not verified. |
| 2 (Fable 5.2) | 0 CRIT, 0 HIGH, 0 C bugs; M1 (`±85.05` World box), M2 (`src_fingerprint`/caps/cpus gate), M3 (`.pts` RGBA SKIPPED notice), M4 (record decisions in `step-26.md`); L1–L6 (assert sparse `X-Points < 131072`, `_Static_assert` on `TIME_COUNT_INIT_CAP`, stale comment counts in `test_wm.c` & `test_step26.py`, `DESIGN.md:483`) | Fixed M1, M2, M3, M4, sparse `X-Points` check, `_Static_assert(TIME_COUNT_INIT_CAP >= SCAN_LIMIT + 1u)`, and stale comments; recorded Decisions and Not verified. |

## Proof the tests catch bugs

All 5 deliberate mutations were applied in an isolated `/tmp/gpstiles_s26_proof_*` scratch copy; the real repository tree was never modified.

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Skip lower-bound descent `want_a = 0` at split level in `wm_range_count_partition` (`src/wm.c:3145`) | `FAIL tests/unit/test_wm.c:2375 wm_batch_total_and_partition_edge_cases_match_oracle` + 4 additional WM/render tests (`unit 73 passed 5 failed`) |
| 2. Omit trailing edge-leaf run flush (`if (ec.run_open)`) in `walk_timed_count` (`src/area.c:600`) | `FAIL tests/unit/test_wm.c:2607 timed_bbox_10000_case_differential_fuzz_zero_extracts` + 3 additional timed tests (`unit 74 passed 4 failed`) |
| 3. Omit `+ tile_lo` prefix-sum offset (`sc->pts[ne + 1u] = sum`) in `decode_pyr_blob` (`src/gpt2.c:2735`) | `FAIL tests/unit/test_wm.c:2846 timed_pyramid_solver_adaptive_and_cut_corruption_rejected` (`unit 77 passed 1 failed`) |
| 4. Skip `verify_pyr_pixel_cuts` on dense timed tiles (`src/gpt2.c:3466`) | `FAIL tests/unit/test_wm.c:2892 timed_pyramid_solver_adaptive_and_cut_corruption_rejected` (`unit 77 passed 1 failed`) |
| 5. Ignore `w->small_max != max` check on cached `small_rgb` table (`src/render.c:323`) | `FAIL tests/unit/test_render.c:188 indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback` + `indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads` (`unit 76 passed 2 failed`) |

The code was restored exactly afterwards: yes (real working tree untouched; scratch copy deleted).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-26.sh` | Stripped binary `≤ 512 KiB`, exact zlib-only deps, Step 12 `render.c` cross-build OK, portable+streaming+tiny-batch(`65/128`) unit suite green, T-Drive 10.1M 9/9 host `/count` `wm_extracts=0` & `≤ 5/8 ms` vs raw `.pts` scan, `11/1686/776` `1h ≤ 2 ms` / `1d ≤ 4 ms`, mandatory 9/9 `v1.0.0` byte-identical PNG SHA-256 (incl. sparse `< 131K` & partial-filtered RGBA `color_type=6`), head-to-head Docker 4 GiB/4 CPU report matching `src_fingerprint` with 9/9 wins over `clickhouse_morton` | `stripped binary size: 456016 B (<= 524,288 B), exact zlib-only deps` · `working tree links cleanly against step 12's src/render.c` · `portable loader + streaming pre-validation + tiny batch-cap (65/128) unit suite passed` · `T-Drive 10.1M 9/9 host /count: wm_extracts=0, max_p50=0.58 ms, max_p95=0.62 ms (oracle: .pts raw scan (max_z11=8,145))` · `T-Drive 11/1686/776: 1h p50=1.89 ms (<=2.0, 8134 B, 19,561 pts) · 1d p50=3.49 ms (<=4.0, 21608 B, 290,442 pts) · v1.0.0 byte-identical PNG SHA-256 9/9 (incl. sparse raw=74,576<131K + partial-filtered RGBA color_type=6)` · `head-to-head Docker 4 GiB/4 CPU (step26_time_tdrive.json, fp=46eb0c4459c0+8224a5416d7b03b2): gpstiles_v2 <= 5/8 ms 9/9, beats clickhouse_morton 9/9, beats clickhouse_time 9/9` · `PASS step-26` |
| `bash tests/validate/step-25.sh` | Step 25 cache, T-Drive, OSM 2.68B 12-tile guest-cold `≤ 15 ms`, Linux `DONTNEED` unregressed | `T-Drive 10.1M warm explain: chunk_reads=0 cache_hits=263 bytes_crc=0 ranks=266917 K=33091 edges=0 wm_extracts=0` · `11/1686/776 1d p50=3.51 ms` · `OSM 2.68B 12-tile guest-cold p50=14.34 ms (<= 15.0 ms)` · `Linux DONTNEED 9 vs 2 resident pages` · `step 25 validation complete` |
| `bash tests/validate/step-24.sh` | TSan 0 races, `make demo-build` `≤ 10 s`, Chrome badge, Linux amd64 GCC+Clang `popcnt` | `make tsan: 0 data races` · `demo-build (1.40s): 2,000,000 pts, 3h count=271315 == awk, chrome badge OK` · `linux/amd64 gcc & clang popcnt OK (78/78)` · `STEP 24 VALIDATION PASSED` |
| `bash tests/validate/step-22.sh` | Indexed PNG parity, keep-alive/ETag/304, export isolation, untimed T-Drive `.gpt2` bench fast | `bench T-Drive .gpt2 zoom 0/5/10/15/20 p50 (ms): 0.20 / 1.12 / 2.56 / 0.84 / 0.13` (all passed) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-commit execution (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (orchestrator + builder) | Designed, benchmarked, implemented, and hardened Step 26 across `wm.c`, `area.c`, `gpt2.c`, `render.c`, unit/e2e tests, and `step-26.sh`; ran macOS (`check`/`sanitize`/`tsan`/`check-data`/`release-test`/`deploy-test`), Linux `arm64`/`amd64` Docker CI, head-to-head 4 GiB/4 CPU Docker `time-compare`, and 5 isolated scratch bug-catching proofs |
| Codex CLI (`tools/review.sh 26`) | Round 1 & Round 2 adversarial read-only code reviews (caught C11 `restrict` aliasing UB in `wm_range_count_partition`, full-span timed cut-proof gap, `±85.05` & `src_fingerprint` validator loopholes, `[129, 255]` empty-drop test, independent fuzz timestamps, 18,000-run batch flush, partial-filtered RGBA tile check, `TIME_COUNT_INIT_CAP` static assert, and stderr polling deadline) |
| Claude Opus 5.5 (design + reviewer) | Pre-implementation design review + Round 1 & Round 2 adversarial read-only audits (caught mixed-block Stage 2 & `cnt4 == raw4` coverage gaps, hard-coded `max_z11=8145`, `v1.0.0` `0/0` loophole, `pidx_verified` test-before-set, `WM_CURSOR_RETAIN_U_CAP` sizing, sparse tile `X-Points` verification, and required recorded decisions) |
| Claude Fable 5.2 (reviewer) | Round 1 & Round 2 adversarial read-only audits (caught active-filter all-match & >64-dup level-32 coverage, overridable batch caps, billion-scale cold cut-proof cost disclosure, sticky-error corruption test, split error messages, and stale test comments) |

## Decisions
- **Untimed `gpt2_tile_counts` vs timed `gpt2_tile_counts_time` pixel-cut verification (Codex R2 #3 / Opus M3 / Fable M4):** All timed dense renders (`gpt2_tile_counts_time`, including full-span `?t0=min&t1=max`) run first-use `verify_pyr_against_dir` + `verify_pyr_pixel_cuts` (rejecting sum-preserving `5+5 → 6+4` pyramid forgery with HTTP 500, cached in `_Atomic uint32_t *pidx_cuts_verified`). Untimed `gpt2_tile_counts` intentionally remains a 1-`pread()` path (`CRC-32` + `tile_points == raw_total` + `first_keys[]`) because verifying pixel boundaries on cold untimed renders requires probing every superblock intersecting occupied pixels, which would destroy Step 25's `<= 15 ms` cold-render latency on 2.68B OSM `0/0/0` (currently `14.34 ms`). Note: first-use cold cost of `verify_pyr_pixel_cuts` on billion-scale timed low-zoom tiles is recorded under Not verified for Step 29/future work.
- **Adaptive 2-shape timed tile solver (`Direct 1×1` vs `4×4 → 1×1`) over mandatory `4×4 → 2×2 → 1×1`:** Benchmarked on real T-Drive `11/1686/776` (`1h` and `1d`), mandatory 3-stage `4×4 → 2×2 → 1×1` was 21–59% slower than adaptive Direct `1×1` (via `wm_range_count_partition` into sequential `sc->raw_cnt` + single final scatter into row-major `counts[]`) when `tile_total >= 2 * nb4 || ne <= 256` and `4×4 → 1×1` on sparse windows. Rejected `owners` scatter inside `wm_range_count_partition` (133–217 µs slower due to random 512 KiB writes across WM levels), rejected `if (add0 > 0u)` guard in `update_partition` (+29–159 µs slower from branch mispredictions), and rejected L1-tiled `step_partition_cached` (+4 µs slower and +273 lines).
- **Cached `wm_range_count_partition` branch scheduling (Codex R2 #7):** Evaluated `b` then `a` in place (zero `u_pos` copy on warm cache hits) while sharing any touching boundary rank (`touch_ab`/`touch_ba`) for exact cached==uncached rank-count parity. Rejected allocating a merged cross-seam cold-read schedule across the single `a`/`b` seam because warm cache hits dominate timed rendering and uncached cold paths already share a single level pass.
- **Export path isolation:** Kept `TIME_EXPORT_PRUNE_MIN = 4096` exclusively on `area_points_checked_time` (`/export`) and deleted `TIME_PRUNE_MIN`/`TIME_BATCH_CAP` from `/count`, which now uses two-phase coalescing with `wm_extracts == 0`.
- **Approved update to `docs/DESIGN.md:483` (Codex #11 — approved & applied 2026-12-18):** Updated the Wavelet Matrix query description in `docs/DESIGN.md:483` from recursive `0/1→4→7→8` cell refinement and 4-quadrant parallelism to the Step 26 pyramid-prefix-sum adaptive solver (`Direct 1×1` via `wm_range_count_partition` vs `4×4 → 1×1`, zero per-tile threads) and two-phase coalesced timed `/count` (`wm_extracts == 0`).

## Not verified
- **Bare-metal Linux NVMe execution:** Scheduled at the end of Stage 7 per the approved roadmap. On macOS Docker Desktop, the host OS may cache the Linux VM disk image across VM-cold ext4 volume runs (though Linux guest page cache is verified `0.0%` resident via `posix_fadvise(DONTNEED)` + `mincore()`).
- **Cold first-use `verify_pyr_pixel_cuts` latency at billion-point scale:** Measured on T-Drive 10.1M (2,466 superblocks) and synthetic dense fixtures, not yet on a billion-point timed `.gpt2` (e.g., 1.2B AIS timed low-zoom tile, where first-use cut verification can touch many superblocks).
- **Full byte-for-byte PNG SHA-256 check inside data-free `make check`:** `tests/unit/test_render.c` enforces exact `v1.0.0` raster-order `PLTE` bytes, palette indices, and decoded RGBA pixels across both indexed and RGBA fallback paths, while full compressed PNG byte-identity against `v1.0.0` runs in `tests/validate/step-26.sh` (9/9 verified when T-Drive and tag `v1.0.0` exist).
- **True big-endian hardware:** Portable LE directory/pidx loaders were verified on macOS `arm64`, Linux `arm64`, and Linux `amd64` via `-DGPT2_PORTABLE_LOAD`, not on a physical big-endian CPU.

## Next
- Approved, committed (`step 26: sub-5 ms spatio-temporal engine`), and deploying live (`GPSTILES_PORT=8090 make deploy`); starting **Step 27: Reactor-inline `304`, isolation, deflate & `/metrics`** (`docs/DESIGN.md §12.9`).

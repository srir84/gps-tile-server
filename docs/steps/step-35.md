# Step 35: Zero-Code Monthly-NYC ABBA Proof (Step 38 Gate) & Sans-I/O `ReadBatch`

## Summary

| | |
|---|---|
| **Built** | Zero-code NYC Taxi 668M monthly-vs-monolith ABBA proof harness [`bench/nyc_monthly.py`](../../bench/nyc_monthly.py) + recorded results [`bench/results/step35/nyc_monthly_summary.json`](../../bench/results/step35/nyc_monthly_summary.json) & [`read_batch_abc_nyc.json`](../../bench/results/step35/read_batch_abc_nyc.json), header-only freestanding C11 Sans-I/O batch planner [`src/read_batch.h`](../../src/read_batch.h) (`RB_MAX = 8`, `136 B`), multi-span `ReadBatch` + epoch-tagged `lvl_pin` + pre-admission rotation/bypass guards + opt-in `-DGPSTILES_ENABLE_WILLNEED` in [`src/wm.c`](../../src/wm.c) and [`src/gpt2.c`](../../src/gpt2.c), `wasm32` `SIZE_MAX` buffer-offset guards, cursor error-reset fixes across public `wm_*` entry points, expanded unit & fault-injection suites, and [`tests/validate/step-35.sh`](../../tests/validate/step-35.sh) |
| **Status** | approved (user-approved Master Plan `v2.4.0` execution; **Step 38 default-layout gate recorded as NO-GO — see Decisions**) |
| **Blocked on** | nothing for `v2.4.0` (Step 36 WASM next); **Step 38 scope decision flagged below before v3.0 segments** |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high) & Gemini Helium XHigh read-only reviewers (2 rounds) |

## Design & Empirical Results

### 1. Zero-Code Monthly-NYC ABBA Proof (`bench/nyc_monthly.py`, 4 GiB `swap=0`, Stock `21a98f0`)
- Split `data/build/nyc-taxi-timed.pts` (`668,475,278` points, `2009-01-01..2011-05-09` UTC, `E = 1230768000`, `S = 1800`) into **28 nonempty UTC monthly shards** while pre-quantizing timestamps to `q = E + ((ts - E) // 1800) * 1800`, then built both monolith (`mono.gpt2`, `3.181 GB`, `wm_bits = 16`, `373,040` WM chunks) and all 28 shards (`3.048 GB` total, **`-4.2%` smaller**, `wm_bits = 11`, `~10–12K` chunks/month) with unmodified stock `gpstiles` inside a `4 GiB` `swap=0` Linux cgroup v2 container (`peak_bytes = 4,294,967,296`, `oom_kill = 0`).
- Ran ABBA order across **823 queries × 4 runs = `3,292` measured answers** (+ `20` warmups/run), verified **`0` mismatches** against the independent DuckDB raw-Parquet oracle (`oracle_sha256 = 062b410e...`), with 4 verified full-file `evict_check` page evictions (`1,520,598` pages, `resident_pages = 0`).

| Query Class | Monolith `p50 / p95` (ms) | Monthly (28 files) `p50 / p95` (ms) | Ratio (`monthly / mono`) | Reads `p50` (A → B) | Binding Gate |
|---|---:|---:|---:|---:|---|
| **`wide_1h`** | `6.33 / 20.03` | **`1.77 / 5.66`** | **`0.279× / 0.282×`** (`3.58×` faster) | `499 → 120` | **PASS** (≤ 0.50 / 0.75) |
| **`city_1h`** | `23.63 / 50.62` | **`6.92 / 13.72`** | **`0.293× / 0.271×`** (`3.41×` faster) | `1,693 → 381` | **PASS** (≤ 0.50 / 0.75) |
| **`local_1h`** | `11.79 / 33.16` | **`3.73 / 7.79`** | **`0.317× / 0.235×`** (`3.16×` faster) | `829 → 172` | **PASS** (≤ 0.50 / 0.75) |
| **`wide_1d`** | `6.60 / 22.96` | **`2.32 / 7.45`** | **`0.352× / 0.324×`** (`2.84×` faster) | `499 → 136` | **PASS** (≤ 1.10 / 1.15) |
| **`city_1d`** | `24.42 / 53.73` | **`7.18 / 14.21`** | **`0.294× / 0.264×`** (`3.40×` faster) | `1,777 → 463` | **PASS** (≤ 1.10 / 1.15) |
| **`local_1d`** | `12.06 / 32.02` | **`3.89 / 7.73`** | **`0.323× / 0.242×`** (`3.10×` faster) | `858 → 194` | **PASS** (≤ 1.10 / 1.15) |
| **`wide_30d`** | `7.46 / 23.20` | **`3.62 / 12.72`** | **`0.485× / 0.548×`** (`2.06×` faster) | `585 → 248` | **PASS** (≤ 1.10 / 1.15) |
| **`boundary_1h`** | `6.37 / 22.29` | **`3.30 / 10.53`** | **`0.517× / 0.472×`** (`1.93×` faster) | `470 → 215` | **PASS** (≤ 1.10 / 1.15) |
| **`wide_full`** | **`4.88 / 15.72`** | `27.34 / 112.31` | **`5.600× / 7.143×`** (`5.60×` slower) | `233 → 1,155` | **FAIL** (≤ 1.10 / 1.15) |

### 2. Sans-I/O `ReadBatch` (`src/read_batch.h`, `src/wm.c`, `src/gpt2.c`)
- **`src/read_batch.h` (136 B, freestanding C11, zero allocations/POSIX):** `ReadSpan` (16 B), `ReadBatch` (`RB_MAX = 8`, 136 B), `rb_push()` (strictly increasing `end`, non-overlapping `off`, `file_size`/`INT64_MAX`/byte-cap bounds, `b->n <= RB_MAX` guard), and `rb_copy_buf()` (`SIZE_MAX`-safe for `wasm32`).
- **`src/wm.c` (`level_rank1_sorted`, `wm_build_miss_run`):** Collects up to `RB_MAX = 8` independent noncontiguous miss runs within `WM_IO_MAX = 256 KiB` while stopping at the first `lvl_pin` or CLOCK hit fence, carrying byte-cap-overflowed spans cleanly across batches without double-probing, tagging `c->lvl_pin` with `(lvl_pin_cache, lvl_pin_ds_id)`, re-checking `wm_active_cache == cache && dataset_id == snap_ds_id` before every `blkcache_put` (both `level_rank1_sorted` and `wm_extract`), and resetting `c->err = WM_OK` at entry of all public `wm_*` functions.
- **`src/gpt2.c`:** Validates sparse superblock batches via `rb_push()`, snapshots `snap_ds_id` and re-checks active cache/epoch before `blkcache_put()`, and guards buffer offsets against `SIZE_MAX` on `wasm32`.
- **3-way A/B/C NYC 668M measurement (`bench/results/step35/read_batch_abc_nyc.json`, `0` mismatches):**
  - Default `ReadBatch` vs baseline `21a98f0`: post-eviction 120-query sequence `p50` **`20.19 → 19.07 ms` (`-5.6%`)**, warm 600-query `p50` **`9.30 → 9.36 ms` (`+0.6%` flat, faster on 5 of 6 classes)**.
  - Opt-in `POSIX_FADV_WILLNEED` vs baseline: improved post-eviction `p95` across all 6 classes (up to `-15.5%`), **but regressed warm OS-page-cache `p50` by `+11.5%` (`9.30 → 10.37 ms`)** due to extra `posix_fadvise` syscalls on resident OS pages in Docker Desktop. Therefore `wm_fadvise_willneed()` is **gated behind `-DGPSTILES_ENABLE_WILLNEED`** (OFF by default, compiled/checked on Linux in `step-35.sh`, deferred to Step 39 bare-metal NVMe / EBS gp3 validation).

## Decisions (Important — Step 38 Binding Gate)
- **Monthly-NYC binding gate result: `NO-GO` as a default layout.** Every timed query class (`1h`, `1d`, `30d`, `boundary_1h`) became **1.93×–3.58× faster** and disk size shrank `-4.2%`, **but untimed full-history `wide_full` regressed `5.60×` p50 / `7.14×` p95** (`233 → 1,155` reads, `work_p50 4.74 → 24.38 ms`) purely from 28-way spatial edge-leaf fan-out.
- **Consequence:** Single-file `.gpt2` monolith **remains the default layout**. When reaching Step 38 (after Steps 36 & 37), `.gpsm` epoch segments + `gpstiles merge --compact` should be positioned strictly as an **opt-in append/retention/rolling-window layout** (with compaction keeping `K` small when full-history queries matter), or scoped/deferred per developer approval.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/read_batch.h` | added | Freestanding C11 Sans-I/O `ReadBatch` (`RB_MAX=8`, `136 B`) + `wasm32`-safe `rb_copy_buf()` |
| `src/wm.h`, `src/wm.c` | changed | Multi-span `ReadBatch` in `level_rank1_sorted`, epoch-tagged `lvl_pin`, pre-admission rotation/bypass guards (`level_rank1_sorted` + `wm_extract`), opt-in `-DGPSTILES_ENABLE_WILLNEED`, `SIZE_MAX` buffer guard, `c->err` entry resets |
| `src/gpt2.c` | changed | Sparse superblock `rb_push()` validation, `snap_ds_id` + active-cache admission guard, `SIZE_MAX` buffer guard |
| `bench/nyc_monthly.py`, `bench/results/step35/{nyc_monthly_summary.json,read_batch_abc_nyc.json}` | added | Zero-code monthly-NYC 4 GiB ABBA proof harness + permanent auditable results JSONs |
| `tests/unit/test_wm.c`, `tests/fault/test_fault.c` | changed | `ReadBatch` unit tests (8-run + 9th-run carry, exact 2-read byte-cap carry + hit fence, same-cursor epoch rotation, bypass, mid-batch CRC/prefix1 halt) & 3-mode multi-span fault sweeps + deterministic concurrent bypass+purge hook |
| `tests/validate/step-35.sh`, `step-32.sh`, `step-33.sh`, `.github/workflows/linux.yml`, `README.md`, `docs/SIZE-LEDGER.md` | added/changed | Automated Step 35 validation, historical step ceiling alignment (`524288` in `step-32/33.sh`, `446032` in Step 35 & CI), updated `README.md` anchors (`gpt2.c#L3001`, `wm.c#L3109`), and Step 34–35 size ledger entries |

## Review (Codex `gpt-6.3-astra` & Gemini Helium XHigh, 2 Rounds)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Codex HIGH #1 + Helium MED #2 | `c->lvl_pin` untagged by `dataset_id`/`cache` on reused `wm_cursor_new` cursors | Added `lvl_pin_cache`/`lvl_pin_ds_id` invalidation at `restart_policy:` + uncached entry; added same-cursor pinned-chunk rotation test asserting `io_reads == 1u` |
| R1 Codex HIGH #2 + MED #1 | Concurrent epoch rotation / bypass during `pread` could still admit to `blkcache` in `level_rank1_sorted`, `wm_extract`, and `gpt2_tile_counts` | Snapshotted `snap_ds_id` before `pread` and re-checked active cache + `snap_ds_id` before every `blkcache_put` in all 3 loops; added deterministic `fi_set_pread_hook` concurrent bypass+purge test checking levels 0 & 1 |
| R1 Codex MED #2 + Helium MED #1 | Byte-cap `RB_FULL` carry test in `test_wm.c` had 63-line gaps (> `WM_GAP_LINES`), never coalescing or hitting `RB_FULL` | Stretched intervals across chunk bodies and asserted exact `wm_cursor_byte_cap_carries == 1u` and `wm_cursor_io_reads == 2u` on level 0 |
| R1 Codex MED #3–5 + LOW #1–2 + Helium LOW #3–8 | Fresh cursor per FI sweep + unpurged retry + pre-warmed hit-fence FI mode; relabeled post-eviction sequence in `read_batch_abc_nyc.json`; tightened cell-for-cell JSON validation in `step-35.sh`; `b->n > RB_MAX` guard; `SIZE_MAX > UINT32_MAX` guards; `c->err` reset before NULL checks in `wm_range_count`/`wm_histogram_many`; `wm_fadvise_willneed` `s = 1`; historical `step-32/33.sh` Docker caps aligned to `524288` | All fixed; Helium XHigh Round 2 verdict: **PASS (`0 HIGH`, `0 MEDIUM`)** |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Remove `wm->lpl` tail clamp inside `src/wm.c:wm_build_miss_run()` | `unit` (`103 passed 4 failed`: `wm_batch_total_and_partition_...`, `timed_bbox_10000_...`, `timed_pyramid_solver_...`, `area_histogram_...`) |
| Carry `chunk_prefix1` across noncontiguous `ReadBatch` spans in `src/wm.c:level_rank1_sorted()` | `unit` (`102 passed 5 failed`, incl. `wm_read_batch_spans_carry_hit_fence_generation_and_corrupt`) |
| Disable `lvl_pin` epoch/cache invalidation check at `restart_policy:` in `src/wm.c` | `unit` (`wm_read_batch_spans_carry_hit_fence_generation_and_corrupt`: `wm_cursor_io_reads(c) == 1u` failed) |

The code was restored exactly afterwards: yes (real working tree untouched).

## Verification Output
- `make check`: `unit 107 passed 0 failed` · `fuzz-replay 362 inputs across 6 targets passed` · `fault-inject 1778 sweeps (1915 faults injected) — 100% exact or clean error` · `e2e 224 passed 0 failed` · `ALL PASSED (build)`
- `make sanitize`: verified via `pre-commit` hook (`ALL PASSED (build/san)`)
- `make tsan`: `ALL PASSED (build/tsan)`
- `bash tests/validate/step-35.sh`: **`STEP 35 VALIDATION PASSED`** (0 skips: unit + fault_unit, freestanding `read_batch.h` C11 check, Step 19 standalone `area.o` link, `bench/nyc_monthly.py smoke`, cell-for-cell JSON proof verification, `step-30.sh` anchors, native + `manylinux_2_28` `arm64`/`x86_64` size gates + Linux `-DGPSTILES_ENABLE_WILLNEED` compile check)

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`445,008 B`** (`+4,096 B` vs Step 33/34, `<= +5,120 B` Step 35 cap `446,032 B`, `+79,280 B` headroom under `524,288 B`)
- `manylinux_2_28-aarch64`: **`461,392 B`** (`+0 B` delta, `next_64k_step_gap = 61,848 B`, `+62,896 B` headroom)
- `macos-arm64`: **`447,688 B`** (`+16 B` delta, `+76,600 B` headroom)

## Not verified
- Bare-metal Linux NVMe / cloud EBS gp3 physical-cold benchmarks (`POSIX_FADV_WILLNEED` remains opt-in `-DGPSTILES_ENABLE_WILLNEED` until Step 39 physical Linux verification).
- Live GitHub Actions CI run for Step 35 (runs automatically on push).

## Next
- Step 36: Browser-local WASM reader (`make wasm`, `0 B` net native growth) → complete `v2.4.0`.

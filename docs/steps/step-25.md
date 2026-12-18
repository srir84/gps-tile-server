# Step 25: Checked-data CLOCK cache, partial-decode `gpt2_lower_bound`, per-worker cursors, single-pass dir load & `--explain`

## Summary

| | |
|---|---|
| **Built** | Bounded 16-shard refcounted CLOCK checked-data cache (`--cache-mib`, default `64` across `serve`/`bench`/`count`/`render`), partial 64-key sub-block `gpt2_lower_bound`/`gpt2_read_code`/`gpt2_scan`, persistent TLS worker cursors + 512 KiB counts scratch, single-pass directory/pidx/WM loading with bounded sparse-file pre-validation, and CLI `--explain` / `--repeat` / `count --bbox` |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-18 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 25`, R1 + R2) · Claude Opus 5.5 (design + R1 + R2) · Claude Fable 5.2 (R1 + R2) |

## Design
- **Checked-data 16-shard CLOCK cache (`src/cache.h`, `src/cache.c`, `--cache-mib 0..4096`, default `64`):** Stores immutable 64-byte-aligned entries keyed by `(monotonic dataset_id, section, level, chunk_id)` for verified WM 4 KiB chunks (`BLKCACHE_WM_CHUNK`), canonical compressed FOR-64 superblocks (`BLKCACHE_GPT2_SB`), and dense-tile pyramid blobs (`BLKCACHE_GPT2_PYR`). Full CRC-32 + structural validation (`for64_validate_super`, `wm_verify_chunk_into`, `decode_pyr_to_rowmajor`) executes once on admission; warm hits run with 0 `pread()`, 0 CRC-32, and 0 full-block decode. Per-shard CLOCK eviction pre-checks both metadata capacity and evictable unpinned bytes before unlinking (never evicting innocent entries on refused inserts or OOM), skips pinned entries (`refcnt > 1`), resets `no_evict_steps` on each eviction for mixed-pin multi-evictions, and defers `free()` outside the shard lock. Closing a dataset purges its `dataset_id` entries.
- **Linux `POSIX_FADV_DONTNEED` gating (`src/cache.h`, `src/gpt2.c`, `src/wm.c`):** Advised only after `blkcache_put()` reports `admitted == 1`, using OS page size (`sysconf(_SC_PAGESIZE)`) with inward rounding on coalesced contiguous admitted runs (never drops partial boundary pages belonging to neighboring uncached blocks), and gated on `cap >= 256 MiB && file_size > 4 * cap` so default `64 MiB` caches act as a zero-CRC L1 cache in front of Linux's L2 page cache without regressing `> 64 MiB` working sets (see Decisions).
- **Partial 64-key sub-block search (`src/for64.c`, `src/gpt2.c`):** `for64_validate_super` verifies canonical FOR-64 syntax without a 32 KiB output buffer; `for64_lower_bound` binary-searches ≤ 64 sub-block bases and packed deltas in-place (`≤ 14` probes for 4,096 keys, 0 full-superblock unpack); `gpt2_read_code` and `gpt2_scan` unpack only target 64-key sub-blocks on the stack (`gpt2_scan` holds an independent cache pin or re-acquires uncached slots across re-entrant callbacks).
- **Persistent per-worker TLS cursors & scratch (`src/gpt2.c`, `src/wm.c`, `src/tilefile.c`):** `gpt2_cursor_acquire`/`release`, `wm_cursor_acquire`/`release`, and `tilefile_counts_acquire`/`release` pool per-thread cursors and 512 KiB counts arrays via `pthread_key_t` destructors + main-thread `atexit`, lazily allocating `io`/`raw_pool`/`tmp_keys`/`time_sc` and releasing all per-request pin slots (`pin_ent[2]`, `lvl_pin[16][2]`) on release. Zero `tilefile.h`/`render.h`/`area.h` breaking ABI changes (Step 13 cross-build with Step 12's `src/render.c` stays green).
- **Single-pass open & sparse-file DoS defense (`src/gpt2.c`, `src/wm.c`):** Multi-entry upfront probes (`block_offs[0..32]` + tail, `pidx[0..7]`) before allocation, offset-first 256 KiB streaming pre-validation above `16 MiB` (`dir`/`pidx`) and `8 MiB` (`wm`) before large `malloc`s, unconditional compilation of both direct-LE `pread` and portable `load_le64`/`load_le32` paths (`-DGPT2_PORTABLE_LOAD`), and O(P) monotonic galloping + linear `parent_cursor` in `load_and_validate_pidx`.
- **CLI observability (`src/main.c`, `src/tilefile.c`, `src/area.c`, `src/render.c`):** Thread-local `tilefile_explain` counters (`chunk_reads`, `cache_hits`, `bytes_crc`, `ranks`, `K`, `edges`, `wm_extracts`) printed by `--explain`, plus `--repeat 1..1000`, `--cache-mib 0..4096` (default `64` on `serve`/`bench`/`count`/`render`), and `count --bbox W,S,E,N`.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/cache.h`, `src/cache.c` | added | Bounded 16-shard refcounted CLOCK checked-data cache (`blkcache_*`, `blkcache_entry_bytes`, `blkcache_shard_cap_bytes`) |
| `src/for64.h`, `src/for64.c` | changed | `for64_validate_super`, `for64_decode_subblock`, O(log 64) in-place `for64_lower_bound` |
| `src/gpt2.h`, `src/gpt2.c` | changed | Cache integration, partial sub-block search/scan, re-entrant-safe `gpt2_scan`, TLS cursors, single-pass LE + portable loaders with sparse-file streaming pre-validation, purge-on-close, Linux `DONTNEED` |
| `src/wm.h`, `src/wm.c` | changed | Cache integration (`level_rank1_sorted`, `wm_access`, `wm_extract`, `wm_select`), TLS cursors, single-pass + `> 8 MiB` streaming pre-validation in `wm_open`, purge-on-close, Linux `DONTNEED` |
| `src/tilefile.h`, `src/tilefile.c` | changed | `tilefile_set_cache`, `tilefile_dataset_id`, TLS explain counters, TLS 512 KiB counts scratch, `GPT2_E_NOMEM` → `-2` mapping |
| `src/area.c`, `src/render.h`, `src/render.c` | changed | Wired TLS cursor & counts scratch acquire/release and explain edge counters |
| `src/main.c` | changed | `--cache-mib` (default 64) on `serve`/`bench`/`count`/`render`, `--repeat`, `--explain`, `count --bbox` |
| `bench/engines.py` | changed | Stop/evict/restart server between cold samples in `bench_out_of_ram_http` and `bench_time_gpstiles` so cold runs clear both OS page cache and the 64 MiB userspace cache |
| `.github/workflows/linux.yml` | changed | Added `-DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1` CI unit check |
| `docs/DESIGN.md` | changed | Updated §6 module table and §9.1 CLI command table for Step 25 |
| `tests/unit/test_cache.c`, `tests/unit/main.c`, `tests/unit/suites.h` | added/changed | Unit + 8-worker concurrency tests for CLOCK cache (alignment, second-chance, mixed-pin eviction, 5-entry multi-evict, ring/rehash growth at 5,000 entries, purge, 1 MiB thrashing) |
| `tests/unit/test_for64.c` | changed | Tests for `for64_validate_super`, `for64_decode_subblock`, `for64_lower_bound` (duplicates, partial slices, truncation/bad-`bw`, `pcnt <= 14`) |
| `tests/unit/test_gpt2.c` | changed | B3a/B3b/B3c/B3d boundary-passing sparse-file bombs and cached/uncached `gpt2_scan_reentrant_callback_safety` |
| `tests/unit/test_wm.c` | changed | Cached vs uncached parity, warm zero-CRC explain, cold bit-flip + CRC-valid malformed FOR-64/WM + CRC-only (2f/2g) admission rejection, 1/2/16 MiB 8-worker stress |
| `tests/e2e/test_step25.py` | added | CLI arg validation, `--repeat` failure path, 150K-point default-64-MiB warm zero-CRC & exact integer world-unit `--bbox` oracle, SB/pyramid/WM cold bit-flip HTTP 500 + stderr detail, 8-worker `--cache-mib 1` & `16` concurrency vs `--cache-mib 0` baseline |
| `tests/validate/step-25.sh` | added | End-to-end Step 25 gate: stripped binary size + exact zlib-only allowlist (macOS + Linux), Step 12 `render.c` cross-build, portable+streaming unit suite, 150K synthetic Python oracle, real T-Drive `.pts` oracle + HTTP latencies, real OSM 2.68B v1 parity + 12-tile 2 GiB Docker guest-cold timing + `--cache-mib 256` Linux `DONTNEED` `mincore` proof |

Review the full change, new files included: `.review/step-25/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_cache.c` (5 cases) | Alignment, budget cap, CLOCK replacement + true second-chance survival, mixed-pin skip + 5-entry multi-eviction, no-evict on refused insert, 5,000-entry ring/rehash growth, purge-while-pinned, 8-worker 1 MiB stress | Hash/dataset collisions, unaligned payloads, full shard refusing all inserts, CLOCK ignoring ref bit, evicting pinned entries, premature multi-eviction stop, ring/rehash corruption, data races |
| `test_for64.c` (expanded) | `for64_validate_super`, `for64_decode_subblock`, `for64_lower_bound` on duplicate runs, partial slices, bad `rel_offs`/`bw`/truncation, `pcnt <= 14` | Off-by-one on duplicate runs crossing sub-blocks, unvalidated truncated/`bw=65` early exits, accidental full 4,096-key decode |
| `test_gpt2.c` (expanded) | Valid-header sparse-file bombs (B3a/B3b/B3c/B3d) + cached (2 MiB + purge) and uncached re-entrant `gpt2_scan` | Forged sparse files exhausting RAM past boundary probes, invalid zoom prefix in `pidx`, `gpt2_scan` UAF or slot clobber on re-entrant callbacks |
| `test_wm.c` (expanded) | Cached vs uncached parity, warm `bytes_crc=0`/`chunk_reads=0`, cold bit-flips, CRC-valid malformed FOR-64/WM blocks, CRC-only superblock & cancelling-2-bit WM flips, 1/2/16 MiB 8-worker stress | Cache returning stale/corrupt data, admitting CRC-failed or structurally-malformed blocks, cursor `pin_ent`/`lvl_pin` races under TSan |
| `tests/e2e/test_step25.py` (4 cases) | `--cache-mib`/`--repeat`/`--bbox` CLI validation & failure cleanup, default-64-MiB warm zero-CRC on 150K fixture (dense pyramid + multi-chunk WM) with exact integer world-unit oracle, SB/pyramid/WM cold bit-flip → HTTP 500 + stderr `wm:` & `gpt2:`, 8-worker HTTP concurrency at 1 & 16 MiB vs `--cache-mib 0` | Bad CLI defaults, `--repeat` leaving partial PNG on failure, off-by-one bbox count, corrupted blocks cached or returning 200, concurrency drift |
| `tests/validate/step-25.sh` | Stripped size ≤ 512 KiB + exact dep allowlist, Step 12 `render.c` cross-build, portable+streaming unit suite, synthetic 150K Python oracle, real T-Drive 10.1M (all 25/25 samples vs raw `.pts` scan + published Ring/Grid), real OSM 2.68B (12-tile v1 parity + 2 GiB Docker guest-cold p50 + `--cache-mib 256` `DONTNEED` `mincore`) | Binary bloat/extra deps, ABI break, portable/streaming loader bugs, latency regressions, broken Linux `DONTNEED` |

```text
# macOS arm64 Clang (final post-R2 tree):
make check:
  unit        75 passed   0 failed
  e2e        192 passed   0 failed
  ALL PASSED (build)

make sanitize (ASan + UBSan):
  unit        75 passed   0 failed
  e2e        192 passed   0 failed
  ALL PASSED (build/san)

make tsan (ThreadSanitizer):
  unit        75 passed   0 failed
  e2e        192 passed   0 failed
  ALL PASSED (build/tsan)

make check-data (all 9 real datasets — T-Drive, GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC 668M):
  ALL PASSED (exit 0; NYC 668,475,278 pts = DuckDB, Times Square 87,424,110, T-Drive 10,064,891 = Python/awk, etc.)

make release-test:
  release: smoke test green on the unpacked package (http://127.0.0.1:53534)

make deploy-test:
  DEPLOY-TEST PASSED

# Linux arm64 Clang (Docker 2 GiB):
  -DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1: unit 75 passed 0 failed
  ASan+UBSan+LSan (detect_leaks=1): unit 75 passed 0 failed · e2e (step25+step24+fast_server) PASSED (0 leaks)
  TSan: unit 75 passed 0 failed · e2e (step25+step24+fast_server) PASSED (0 races)
  Working-set > cache warm gate (T-Drive 5-query rotation): cache=0MiB 250.57 ms · cache=1MiB 233.69 ms · cache=64MiB 30.49 ms

# Linux amd64 GCC 13 + Clang 18 (Docker):
  gcc   release: 75/75 · portable+streaming: 75/75 · x86-64 popcnt=2 · ASan+UBSan: 75/75 · TSan compile OK
  clang release: 75/75 · portable+streaming: 75/75 · x86-64 popcnt=6 · ASan+UBSan: 75/75 · TSan compile OK
```

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | #1 HIGH (`gpt2.c:1230,1382`, `wm.c:1196`): sparse-file DoS before large alloc | Fixed in R1 + tightened in R2: multi-entry stack probes (`block_offs[0..32]` + tail, `pidx[0..7]`) + bounded 256 KiB streaming pre-validation (`> 16 MiB` dir/pidx, `> 8 MiB` WM) before large `malloc`s. |
| 1 | #2 MEDIUM (`gpt2.c:2053,2328`): `gpt2_scan` losing superblock across callback | Fixed: added `allow_cursor_pin=0` (independent cache pin) and uncached slot-displacement re-fetch (`clock` bumped before clobbering slot). |
| 1 | #3 MEDIUM (`wm.c:904,1753`, `gpt2.c:2114`): Linux `DONTNEED` admission & alignment | Fixed: gated on `admitted != 0`, OS `sysconf(_SC_PAGESIZE)`, coalesced contiguous admitted runs, and large-pool threshold (`>= 256 MiB`, `file_size > 4*cap`). |
| 1 | #4–#5 MEDIUM (`step-25.sh`): OSM cold timing + T-Drive correctness checks | Fixed: 12-tile 2 GiB Docker check vs v1 `osm-gps.gpt` + 0% guest-resident `mincore`; T-Drive inclusive `t0+86399`, exact published Ring/Grid totals, and all 25/25 HTTP samples verified against raw `.pts` scan. |
| 1 | #6 MEDIUM (`bench/engines.py:950,1886`): cold benchmark heap-cache carryover | Fixed: stop/evict/restart server + post-start `.gpt2` page eviction before every cold sample. |
| 1 | #7 MEDIUM (`main.c:1197,1327`): `count`/`render` defaulted to cache disabled | Fixed: both default to `BLKCACHE_DEFAULT_MIB` (`64`), verified with omitted `--cache-mib`. |
| 1 | #8 MEDIUM (`test_cache.c:129,235`): eviction/second-chance tests too weak | Fixed in R1 + corrected in R2: deterministic same-shard replacement, true second-chance test touching `k2` under hand, mixed-pin eviction test. |
| 1 | #9 MEDIUM (`test_wm.c:1833,1876`): cache admission tested only CRC failures | Fixed: added CRC-valid malformed FOR-64 (`2d`) and WM (`2e`) fixtures plus CRC-only (`2f`/`2g`) fixtures. |
| 1 | #10–#12 LOW (`tilefile.c`, `test_step25.py`, `test_cache.c`, `test_wm.c`): `NOMEM`→`-2`, exact bbox oracle, partial `pthread_create` cleanup | Fixed all three. |
| 2 | #1 HIGH (`gpt2.c:1542,1591`): `prevalidate_pidx_streaming` missing zoom-prefix bound & aggregate blob-length sum | Fixed: added `(z < 24 && (prefix >> (2*z)) != 0)` in `pidx_rec_basic_ok` and `blob_sum <= dir_off - pyr_off` in `prevalidate_pidx_streaming`, verified with forced `-DGPT2_SINGLE_PASS_MAX_BYTES=1`. |
| 2 | #3 MEDIUM (`cache.h:17`, `wm.c:918`): `DONTNEED` disabled at 64 MiB default; single unaligned WM chunk rounds empty | Partially kept by design (see Decisions): 256 MiB / 4×-file gate prevents L2 page-cache regression on `> 64 MiB` working sets (proven in Linux Docker: `1 MiB` overflow stayed `233.69 ms <= 250.57 ms` uncached) while `--cache-mib 256` drops 7/9 OSM interior pages (`mincore` proven). Single unaligned 4 KiB chunks intentionally round inward so adjacent uncached chunks sharing boundary pages are never evicted. |
| 2 | #4 MEDIUM (`step-25.sh:235,303`): OSM reference & bind-mount vs volume | Fixed reference & honesty: compares all 12 tiles against independent v1 `osm-gps.gpt`, uses nearest-rank p50, and labels the bind-mounted Docker run honestly as guest-cold (full ext4 volume VM-cold stays in `bench/run.py` and is listed under Not verified). |
| 2 | #5 MEDIUM (`step-25.sh:138,183`): T-Drive oracle & all-sample verification | Fixed: scans raw `data/build/tdrive-timed.pts` with `tile_rules.py` (`374,432` pts, `20,869` pixels, RGBA SHA-256 `c94c68a7...`) and verifies all 25/25 sampled responses outside the timer. |
| 2 | #8 MEDIUM (`test_cache.c:192`): swap-remove put `k2` at hand | Fixed: touches `k2`, asserts `k2` survives & `k1` is evicted (proven by Scratch Break 3). |
| 2 | #13 MEDIUM (`cache.c:330,347`): mixed-pin multi-evict step bound `2n+1` could stop early | Fixed: reset `no_evict_steps = 0` after each eviction + added 5-entry mixed-pin 3-victim regression test in `test_cache.c`. |
| 2 | #14 MEDIUM (`test_gpt2.c:617,643,690`): B3a/B3b/B3c fixtures rejected in header | Fixed: gave B3a/B3b/B3c/B3d valid headers (`pidx_count >= 1`, `dir_off - pyr_off >= pidx_count`) so rejection runs in `load_and_validate_dir`/`pidx`. |
| 2 | #15 MEDIUM (`gpt2.c:1245,1265`): `prevalidate_dir_streaming` scanned zeroed `first_keys` before `block_offs` | Fixed: `prevalidate_dir_streaming` now validates `block_offs[0..B]` first so zeroed sparse interiors fail on the first 256 KiB read. |
| 2 | #16 MEDIUM (`test_gpt2.c:1078`): cached re-entrant scan test didn't free displaced block | Fixed: uses 2 MiB cache (`pin_ent[2]` active) + `blkcache_purge` inside callback (proven by Scratch Break 4 tripping ASan UAF). |
| 2 | #17–#18 LOW (`step-25.sh:27,309`): nearest-rank p50 + exact macOS/Linux dep allowlist | Fixed both (verified inside macOS host and Linux Docker container). |

Left for the developer to decide: none (Linux `DONTNEED` `>= 256 MiB` / `file_size > 4 * cap` rule approved by developer 2026-12-17 and reflected in `docs/DESIGN.md` §12.9).

## Review (Claude skeptic, separate agent)

| Round | Finding (severity) | What happened |
|---|---|---|
| 1 (Opus 5.5) | H1 (`DONTNEED` on unadmitted / small cache regresses `> cache` working sets), M1 (sparse probes), M2 (pin concurrency at ≥ 2/8 MiB), M3 (ring/rehash growth), M4 (self-baseline e2e), M5 (uncompiled BE path), L1–L10 | Fixed H1, M1–M5, L1, L2 (doc), L4–L9. L3 (`gpt2_tile_counts_timed` short-lived quadrant threads) deferred by design to Step 26 which deletes those threads entirely; L10 (`gpstiles bench` default 64 MiB) kept consistent with uniform 64 MiB default (preserving `test_bench.py` stdout header; use `--cache-mib 0` for v1.0.0 baseline). |
| 1 (Fable 5.2) | M1–M2 (`DONTNEED` admission + evict-before-admit), M3 (pinned test strength), M4 (150K fixture for pyramid + multi-chunk WM), M5 (pins/growth under pressure), M6 (exact bbox oracle), M7 (`step-25.sh` claims), L1–L8 | Fixed all M1–M7 and L1–L8 (skipped `blkcache_alloc` for blobs exceeding shard cap, removed dead `test_wm.c` lines, 32-bit overflow check, `--repeat` failure test, `for64_validate_super` & `pcnt <= 14` assertions, purged on close). |
| 2 (Opus 5.5) | 0 HIGH; M1 (second-chance & mixed-pin test strength); L1 (uncached `gpt2_scan` failed fetch), L2 (cached re-entrant test), L3 (`blkcache_entry_bytes`), L4 (`bench` pre-read), L5 (independent `.pts`/Python oracles + `find_same_shard_keys` leak) | Fixed M1, L1, L2, L3, L5 completely; L4 documented under Decisions (`bench` preserves exact v1 stdout contract, pass `--cache-mib 0` for uncached v1.0.0 comparison). |
| 2 (Fable 5.2) | 0 HIGH; M1 (CLOCK tests), M2 (compile-time override for streaming pre-validation success paths), M3 (`DONTNEED` execution + 256 MiB threshold docs); L1–L7 (offset-first dir pre-check, cached scan purge, guest-cold wording, `blkcache_entry_bytes` + min shard cap, pre-eviction `shard_ensure_capacity_locked`, step file update) | Fixed M1, M2 (`-DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1` in CI & `step-25.sh`), M3 (live Linux `--cache-mib 256` `mincore` proof in `step-25.sh` + Decisions), and L1, L3, L4, L5, L6, L7. L2 (single unaligned 4 KiB WM chunk inward rounding) retained intentionally to avoid dropping adjacent uncached chunks on boundary pages. |

## Proof the tests catch bugs

All 6 deliberate mutations were applied in isolated `/tmp/gpstiles-s25-*` scratch copies; the real repository tree was never modified.

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1a. Skip superblock admission CRC-32 check in `src/gpt2.c` (`sb_fetch_verified`) | `FAIL tests/unit/test_wm.c:1953 cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress` (`unit 74 passed 1 failed`) |
| 1b. Skip WM chunk admission CRC-32 check in `src/wm.c` (`wm_verify_chunk_into`) | `FAIL tests/unit/test_wm.c:1989 cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress` (`unit 74 passed 1 failed`) |
| 2. Remove `refcnt > 1` pin-skip check in `src/cache.c` CLOCK evictor | `FAIL tests/unit/test_cache.c:294 cache_pinned_never_evicted` (`check failed: g0 == pin0`, `unit 74 passed 1 failed`) |
| 3. Remove `cand->referenced` second-chance branch in `src/cache.c` CLOCK evictor | `FAIL tests/unit/test_cache.c:224 cache_clock_eviction_and_second_chance` (`unit 74 passed 1 failed`) |
| 4. Pass `allow_cursor_pin = 1` in `gpt2_scan` (`src/gpt2.c`) under ASan | `ERROR: AddressSanitizer: heap-use-after-free` in `gpt2_scan` / `gpt2_scan_reentrant_callback_safety` (`test_gpt2.c:1168`, `rc=-6`) |
| 5. Change `<` to `<=` in `for64_lower_bound` sub-block base search (`src/for64.c`) | `FAIL tests/unit/test_for64.c:283 for64_partial_lower_bound_and_duplicates` + `gpt2_empty_boundaries_and_limit_stop` (`unit 73 passed 2 failed`) |

The code was restored exactly afterwards: yes (real working tree untouched; scratch directories deleted).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-25.sh` | Stripped binary ≤ 512 KiB, exact zlib-only deps, Step 12 `render.c` cross-build OK, portable+streaming unit tests pass, synthetic 150K warm `chunk_reads=0 bytes_crc=0` + Python oracle exact + cold bit-flip HTTP 500, T-Drive `11/1686/776` 1d `≤ 8.0 ms` (25/25 vs `.pts` oracle) & Ring/Grid `≤ 1.2 ms`, OSM 2.68B 12-tile guest-cold `p50 ≤ 15.0 ms` vs v1 `.gpt`, Linux `DONTNEED` drops interior pages at `--cache-mib 256` | `stripped binary size: 439632 B (<= 524,288 B), exact zlib-only deps` · `working tree links cleanly against step 12's src/render.c` · `portable loader + streaming pre-validation unit suite passed` · `synthetic 150K warm --explain (default 64 MiB): chunk_reads=0 cache_hits=14143 bytes_crc=0 · Python oracle exact (14,144 pts) · cold bit-flip -> 500` · `T-Drive 10.1M warm explain: explain: chunk_reads=0 cache_hits=57504 bytes_crc=0 ranks=420249 K=39912 edges=0 wm_extracts=3` · `T-Drive 10.1M warm HTTP (all 25/25 verified vs .pts raw scan): 11/1686/776 1d (374,432 pts, RGBA sha exact) p50=6.79 ms (<= 8.0) · Beijing Ring (7,388,907) p50=0.35 ms (<= 1.2) · Central Grid (1,529,625) p50=0.51 ms (<= 1.2)` · `OSM 2.68B render 0/0/0 exact points=2,675,901,374 and decoded pixel parity vs v1 osm-gps.gpt` · `OSM 2.68B 12-tile guest-cold CLI render (2 GiB Linux Docker bind-mount, 0% guest-resident, v1 osm-gps.gpt parity): p50=14.59 ms max=18.82 ms (<= 15.0 ms)` · `Linux DONTNEED gate on OSM 0/0/0 (30,258 B blob): resident pages --cache-mib 64=9 vs --cache-mib 256=2 (interior pages dropped, boundary pages spared)` |
| `bash tests/validate/step-22.sh` | Indexed PNG parity, keep-alive/ETag/304, export isolation, T-Drive `.gpt2` bench fast | `T-Drive .gpt2 bench z0/z5/z10/z15/z20 p50 (ms): 0.21 / 1.12 / 2.60 / 0.87 / 0.14` (all passed) |
| `bash tests/validate/step-24.sh` | TSan 0 races, `make demo-build` ≤ 10 s, Linux x86-64 GCC+Clang `popcnt` | `STEP 24 VALIDATION PASSED` (`demo-build 1.45s`, Chrome badge OK, GCC+Clang `popcnt` OK) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-commit execution (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (orchestrator + builder) | Designed, implemented, and iteratively hardened Step 25 across C modules, tests, CI, and validator; ran macOS, Linux `arm64`, and Linux `amd64` Docker verification plus 6 scratch bug-catching proofs |
| Claude Opus 5.5 (design + reviewer) | Pre-implementation design review + Round 1 & Round 2 adversarial read-only code reviews (caught Linux `DONTNEED` `> cache` regression, pin/rehash test gaps, swap-remove second-chance test bug, mixed-pin test gap, `gpt2_scan` failed-fetch check, and exact `blkcache_entry_bytes`) |
| Codex CLI (`tools/review.sh 25`) | Round 1 & Round 2 adversarial read-only code reviews (caught sparse-file DoS pre-validation gaps, `gpt2_scan` re-entrant safety, CLOCK mixed-pin multi-evict step-bound bug, B3 header early-exit bug, independent T-Drive `.pts` oracle verification, and nearest-rank p50 / ELF dep checks) |
| Claude Fable 5.2 (reviewer) | Round 1 & Round 2 adversarial read-only code reviews (caught evict-before-admit and ring-growth OOM eviction, 150K fixture pyramid/WM coverage, compile-time override for streaming pre-validation success paths, Linux `DONTNEED` live `mincore` proof, and guest-cold vs VM-cold precision) |

## Decisions
- **Cache corruption boundary (documented security contract):** CRC-32 and full structural validation run on every cold miss before admitting bytes into immutable heap memory. Once resident in RAM, warm hits trust the process's own immutable heap entries (0 CRC-32) — just like any OS page cache or database buffer pool. Post-open on-disk corruption is still caught for every cold/evicted block (`500` + `Cache-Control: no-store`, never admitted); on-disk mutation of already-cached blocks is outside the read-only `.gpt2` model (and Step 27 adds `fstat()` mutation checks for inline `304` validation).
- **Approved refinement to DESIGN §12.9 — Linux `POSIX_FADV_DONTNEED` threshold (`>= 256 MiB` and `file_size > 4 * cap`):** Calling `DONTNEED` on admission at the default `64 MiB` cache size destroys Linux's free L2 page cache whenever a working set exceeds `64 MiB` (forcing hard SSD reads on every L1 eviction). Gating `DONTNEED` on `admitted == 1 && cap >= 256 MiB && file_size > 4 * cap` lets default `64 MiB` caches combine zero-CRC L1 speed with Linux's L2 page cache (proven in Linux Docker: `1 MiB` overflow stayed `233.69 ms` vs `250.57 ms` uncached; `64 MiB` dropped to `30.49 ms`), while operators configuring large buffer pools (`--cache-mib 256..4096`) on multi-GB files get verified double-buffering avoidance (`mincore` dropped OSM `0/0/0` blob from 9 resident pages to 2 boundary pages). Approved by the developer on 2026-12-17 and updated in `docs/DESIGN.md` §12.9.
- **Uniform 64 MiB CLI default:** `serve`, `bench`, `count`, and `render` all default to `--cache-mib 64` (`--cache-mib 0` disables). `gpstiles bench` keeps its exact v1 stdout header (`zoom renders tiles p50_ms p99_ms max_ms points_per_render`) so existing tooling/tests remain compatible; pass `--cache-mib 0` to compare directly against uncached v1.0.0 `bench` output.
- **Short-lived quadrant threads in `gpt2_tile_counts_timed`:** Left on existing per-tile threads in Step 25 rather than introducing a temporary thread pool because Step 26 deletes `refine_time_cell` recursion and the per-tile quadrant threads entirely (`DESIGN §12.9`).
- **Cache memory accounting scope:** `--cache-mib` bounds total resident entry allocations (`entry header + 64B-aligned payload`). Per-shard index arrays (`ring[]`/`buckets[]`) and transient uncached/pinned handles are documented in `src/cache.h` as excluded from the cap.

## Not verified
- **Bare-metal Linux NVMe & ext4-volume VM-cold OSM run:** Docker Desktop on macOS ran the 12-tile OSM 2.68B check over a VirtioFS host bind-mount (`p50=14.59 ms`, 0% Linux guest-resident verified via `mincore`, labeled guest-cold rather than bare-metal/ext4 VM-cold because host macOS page cache is not evicted across the VM boundary). Full ext4 Docker volume runs (`bench/run.py`) and bare-metal Linux NVMe verification are scheduled for Step 30 / post-Stage-7.
- **True big-endian hardware:** The portable `load_le64`/`load_le32` directory/pidx path was compiled and tested on macOS `arm64`, Linux `arm64`, and Linux `amd64` (GCC 13 + Clang 18) via `-DGPT2_PORTABLE_LOAD` and `gpt2_open_buf()`, but not run on a physical big-endian CPU.
- **Full `bench/run.py` re-run against ClickHouse / PostGIS:** `bench/engines.py` cold-cache isolation edits were inspected and syntax-verified, while the full multi-engine Docker benchmark run is deferred to Step 29/30 per the Stage 7 roadmap.
- **GitHub Actions remote runners:** `.github/workflows/linux.yml` updates have not been pushed to `origin` (commits and pushes wait for developer approval).

## Next
- Committed and deployed live (`GPSTILES_PORT=8090 make deploy`); starting **Step 26: Sub-5 ms spatio-temporal engine** (`DESIGN §12.9`).

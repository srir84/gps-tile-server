# Step 27: Reactor-inline `304`, isolation, deflate & `/metrics`

## Summary

| | |
|---|---|
| **Built** | Reactor-inline strong `ETag`/`304` on `.gpt2` tiles with per-request `fstat()` mutation/ctime guards and fail-closed `corrupt`/`mutated` latches, 4-of-8 `/count` worker cap (`server_api_queue`) + fractional-remainder `4096 B/s` slow-export byte-rate floor, dual-TLS `Z_RLE`/level-1 deflate tuning + `render_abi()` + golden-bytes determinism tests, reactor-inline Prometheus `/metrics` (`promtool check metrics` clean) + lock-free SPSC `--access-log`, and dead-section linker GC keeping stripped binaries `≤ 512 KiB` on macOS and Linux (`arm64` & `amd64`) |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-18 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 27`, R1 + R2) · Claude Opus 5.5 (design + R1 + R2) · Claude Fable 5.2 (design + R1 + R2) |

## Design
- **Reactor-inline strong `304` + fail-closed integrity (`src/server.c`, `src/tilefile.c`, `src/gpt2.c`, `src/wm.c`, `Makefile`):**
  - Pre-render strong `ETag` (`server_tile_etag()`) binds dataset ID, 128-bit on-demand content fingerprint (`gpt2_header_fingerprint()` over 512 B header + all superblock `(first_key, crc32, comp_len)` + all pyramid `(tile_key, crc32, comp_len)` + all WM `(chunk_crc, chunk_ones)`), startup `server_render_fingerprint()` (hashing `GPSTILES_VERSION`, `GPSTILES_RENDER_SRC_HASH` over `src/*.c src/*.h`, `render_abi()`, `zlibVersion()`, and live indexed/RGBA PNG probes), tile `(z,x,y)`, and `(has_time, t0, t1)`.
  - Reactor maintains a 2-way set-associative 16,384-slot verified-ETag table invalidated by `ds->gen` (anti-spoof: every tile must pass a real worker CRC check in the current generation before inline `304` activates; `If-None-Match: *` always takes the worker path; worker-side `.gpt2` conditional `304` verifies CRCs via `tilefile_tile_counts_v2()` with **0 PNG encodes**).
  - Per-request `fstat()` guard (`tilefile_check_stat_against()`): `MUTATED` (size/mtime/ino/dev) permanently latches `ds->mutated=1`, enables lock-free `bypass_cache=1` + `verified_disabled=1`, and fails closed (`500 + Cache-Control: no-store`) across `TILE`, `COUNT`, and `EXPORT` (preserving worker forensic `detail=`); `CTIME_ONLY` (`chmod`/xattr) re-baselines `last_stat`, bumps `ds->gen++`, rotates `dataset_id` cache epoch (keeping cache usable on healthy `chmod` while purging the prior epoch on worker), and requires worker `tilefile_verify_open_header()` (re-reading the 512 B header vs `open_hdr`) before re-admitting inline `304`. Any CRC/structural error latches `ds->corrupt=1` and fails closed across all routes.
- **Workload isolation (`src/server.h`, `src/server.c`):**
  - Pure `struct server_api_queue` (`server_apiq_push/pop/remove`) caps `/count` at `4` of `8` API workers (`SERVER_MAX_COUNTS = 4`, `SERVER_COUNT_WAIT_CAP = 16` -> `503`) while letting tiles skip past capped `/count` waiters with zero head-of-line blocking.
  - Exact fractional-remainder token bucket `server_export_rate_step(..., &rem_bms, ...)` enforces a `4096 B/s` (`SERVER_EXPORT_MIN_BPS`) floor with burst cap `clamp(3 × timeout × 1000, 3000, 30000)` ms, accounting every positive `write()` immediately and classifying `ready == 0` timeouts under rate enforcement as `slow_client`.
- **Deflate tuning & ABI stability (`src/render.h`, `src/render.c`):**
  - Header-only `RENDER_ABI_TAG` + `render_abi()` (preserving Step 12 `src/render.c` cross-build compatibility), dual lazily initialized TLS `z_stream`s (`level=1, Z_RLE` for indexed `color_type=3`; `level=1, Z_DEFAULT_STRATEGY` for RGBA `color_type=6`), exact `deflateBound()` sizing, and call-site `tilefile_inc_png_encodes(1u)` inside `png_encode()`.
- **Reactor-inline Prometheus `/metrics` & lock-free `--access-log` (`src/server.c`, `src/cache.c`, `src/main.c`):**
  - `GET`/`HEAD /metrics` (including `If-None-Match: *` -> `304 + no-store`) renders `text/plain; version=0.0.4; charset=utf-8` inline on the reactor with zero blocking mutexes, lock-free `blkcache_stats_snapshot()`, disjoint `workers_busy{pool="api|count|export"}`, call-site `chunk_reads_total` & `png_encodes_total`, `dataset_corrupt` & `dataset_mutated` gauges, and fair-yield cap (`8` inline responses/tick with `SHUT_WR` drain of complete buffered pipelined requests).
  - Boolean `serve --access-log` uses a lock-free 1,024-slot SPSC ring (`pthread_mutex_trylock` wakeup + 20 ms `timedwait` backstop), exact `GET`/`HEAD`/`OTHER` method enum, final wire-write completion recording, and separate lower-priority queue so stalled stderr drops access records (counted in `log_dropped_total{stream="access"}`) without ever dropping 5xx diagnostic logs.

## Files changed

| File | Change | Why |
|---|---|---|
| `Makefile` | changed | Compute `GPSTILES_RENDER_SRC_HASH` over `src/*.c src/*.h` into `build/gen/version.h` (GNU Make 3.81, skipped on `-n`); add `-ffunction-sections -fdata-sections` + platform linker GC (`-Wl,-dead_strip` / `-Wl,--gc-sections`) keeping stripped binary `≤ 512 KiB` on macOS & Linux (`arm64`/`amd64`) |
| `src/render.h`, `src/render.c` | changed | Header-only `RENDER_ABI_TAG`/`render_abi()`; dual TLS `z_stream` (`Z_RLE` level 1 indexed, `Z_DEFAULT_STRATEGY` level 1 RGBA) + `deflateBound()`; call-site `tilefile_inc_png_encodes(1u)` inside `png_encode()` |
| `src/cache.h`, `src/cache.c` | changed | Lock-free `blkcache_stats_snapshot()` over per-shard relaxed `_Atomic uint64_t` mirrors |
| `src/wm.h`, `src/wm.c` | changed | `_Atomic uint64_t dataset_id` + `wm_set_dataset_id()`, `_Atomic int bypass_cache`, local `cache` snapshot in cache loops, `wm_meta_fingerprint()`, call-site `tilefile_inc_chunk_reads()` |
| `src/gpt2.h`, `src/gpt2.c` | changed | On-demand 128-bit `gpt2_header_fingerprint()` (zero CLI open cost), `open_hdr[512]` + `gpt2_verify_open_header()`, `_Atomic dataset_id` + `gpt2_rotate_cache_epoch()` + `gpt2_purge_cache_id()`, `_Atomic bypass_cache` & `verified_disabled` checked in `gpt2_verified_test()`, local `cache` snapshot, call-site `tilefile_inc_chunk_reads()` |
| `src/tilefile.h`, `src/tilefile.c` | changed | `tilefile_stat_snap` / `tilefile_stat_compare()` / `tilefile_check_stat_against()`, `tilefile_tile_counts_v2()`, cache-epoch rotation/purge & open-header verification wrappers, process-wide call-site `tilefile_total_chunk_reads()` & `tilefile_total_png_encodes()` |
| `src/server.h`, `src/server.c`, `src/main.c` | changed | Pre-render strong `ETag` + reactor-inline `304` + `fstat()` mutation/ctime guard + fail-closed `corrupt`/`mutated` latch across tile/count/export; `server_api_queue` 4-of-8 `/count` cap; exact `server_export_rate_step()` 4096 B/s floor; reactor-inline `/metrics`; lock-free SPSC `--access-log`; `SHUT_WR` pipelined drain; `count <= SERVER_MAX_DATASETS` check |
| `tests/unit/test_render.c` | changed | Added `render_abi_and_deflate_golden_bytes_determinism` (independent fresh `deflateInit2` oracle on every zlib build + pinned full-PNG golden CRC-32/size for zlib `1.2.11`–`1.3.1` with explicit `NOTE` on unlisted builds) |
| `tests/unit/test_server.c` | changed | Added 4 unit suites: `prerender_tile_etag_and_render_fingerprint_are_deterministic`, `server_route_recognizes_metrics_endpoint`, `export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts` (incl. 128 B & 1 B writes at exact 4 KiB/s), `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| `tests/unit/test_tilefile.c` | changed | Added `stat_compare_detects_mutation_vs_ctime_only_and_v1_no_fd` |
| `tests/unit/test_cache.c` | changed | Added `cache_lockfree_stats_snapshot_tracks_hits_misses_and_usage` |
| `tests/unit/test_gpt2.c` | changed | Added 8-thread `gpt2_concurrent_bypass_cache_toggle_matches_oracle` (TSan stress) |
| `tests/e2e/test_step27.py` | added | 3 comprehensive E2E suites covering inline `304`, anti-spoof, 12-req `SHUT_WR` pipelining, healthy `chmod` cache/inline recovery, adversarial write+restored-mtime superblock & magic tampering, empty-tile `sb_verified[0]` bypass, 1-byte append fail-closed, cross-route corrupt `TILE`/`COUNT`/`HEAD`/`*`/`empty` export, 4-of-8 `/count` cap, `--timeout 2` 1024 B/s trickler abort before idle deadline, pinned `/metrics` + `If-None-Match: *`, and stalled-stderr >1,400 burst `--access-log` drop preserving 5xx |
| `tests/validate/step-27.sh` | added | Automated Step 27 gate: stripped binary `≤ 512 KiB` + exact zlib-only allowlist, Step 12 `render.c` cross-build, T-Drive `11/1686/776` `200 OK` `≤ 2.0 ms` + raw `.pts` RGBA oracle, 8-thr C `304` bench (`≥ 20K QPS`, `p50 ≤ 0.1`, `p99 ≤ 0.5`, 0 encodes, 0 reads), post-warm corruption -> `500 + no-store`, strict 0.0.4 linter + `promtool check metrics`, simultaneous 4+4 isolation + 8/8 pinned `/metrics ≤ 5 ms`, 512 B/s trickler abort, native Linux `strace` 0-`pread64` proof with positive controls, and fresh Docker `bench --mode http` JSON gate |
| `tests/validate/step-26.sh` | changed | Chunk-ordered canonical PNG comparison vs `v1.0.0` (`IHDR`+`PLTE`+`tRNS`+contiguous inflated `IDAT`+`IEND`) due to intentional Step 27 deflate tuning (proposed under Decisions) |
| `tests/validate/step-19.sh`, `tests/validate/step-24.sh`, `.github/workflows/linux.yml` | changed | Added Step 25's missing `src/cache.c` to `step-19.sh:216` link line; updated x86-64 `objdump` call-site check in `step-24.sh:156` and `.github/workflows/linux.yml:72` to accept `-ffunction-sections` `call/jmp` + `R_X86_64_(PC32|PLT32) .text.rank1_in_line_hw` relocations (proposed under Decisions) |

Review the full change, new files included: `.review/step-27/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `render_abi_and_deflate_golden_bytes_determinism` (`test_render.c`) | Interleaved indexed/RGBA/empty PNG determinism, fresh `deflateInit2` strategy/level oracle (`Z_RLE` vs `Z_DEFAULT_STRATEGY`), exact chunk order & pixels, pinned zlib `1.2.11`–`1.3.1` golden CRC-32/size | Wrong deflate strategy/level, stale TLS `z_stream` state leaking across indexed/RGBA tiles, `deflateBound` truncation, ABI/palette drift |
| `prerender_tile_etag_and_render_fingerprint_are_deterministic` (`test_server.c`) | Determinism, sensitivity to version/src-hash/dataset/z/x/y/t0/t1/fp1/fp2, strong-ETag quoting | Stale strong ETag surviving code/version/window/dataset changes |
| `server_route_recognizes_metrics_endpoint` (`test_server.c`) | Exact `/metrics` routing and query/path rejection | Broken `/metrics` dispatch or prefix-match leak |
| `export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts` (`test_server.c`) | Exact 4096 B/s sustained floor with 128 B & 1 B fragmented writes, sub-floor trickler abort, burst cap, overflow safety | Fractional-ms refill truncation disconnecting valid 4 KiB/s clients, unbounded burst credit, signed overflow |
| `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` (`test_server.c`) | FIFO preservation, tiles skipping capped `/count` waiters, `SERVER_COUNT_WAIT_CAP=16` enforcement, `waiting_counts` symmetry on mid-queue removal | Head-of-line blocking tiles behind `/count`, `waiting_counts` leak on disconnect/timeout, missing 503 cap |
| `stat_compare_detects_mutation_vs_ctime_only_and_v1_no_fd` (`test_tilefile.c`) | `UNCHANGED`, `CTIME_ONLY`, `MUTATED` (size/mtime/ino/dev), v1 `NO_FD` | Missed in-place mutation or false `MUTATED` on `chmod` |
| `cache_lockfree_stats_snapshot_tracks_hits_misses_and_usage` (`test_cache.c`) | Monotonic lock-free hit/miss/eviction/usage mirrors vs guarded cache activity | Torn/missed cache counters exported by `/metrics` |
| `gpt2_concurrent_bypass_cache_toggle_matches_oracle` (`test_gpt2.c`) | 8-thread concurrent reads/renders while toggling `bypass_cache` + purging under TSan | Data race on `bypass_cache`/`dataset_id` or wrong counts across cache bypass transitions |
| `test_step27.py` (3 E2E suites) | Inline `304`, anti-spoof, 12-req `SHUT_WR` pipeline, restart persistence (0 encodes), `chmod` recovery, write+restored-mtime superblock & magic corruption, empty-tile `sb_verified[0]` bypass, 1-byte append, cross-route corrupt `TILE`/`COUNT`/`EXPORT`, 4-of-8 `/count` cap, `--timeout 2` 1024 B/s trickler abort, pinned `/metrics` + `If-None-Match: *`, stalled-stderr >1,400 burst `--access-log` | Any end-to-end regression in inline `304` safety, fail-closed latches, isolation, rate floor, `/metrics`, or non-blocking `--access-log` |
| `tests/validate/step-27.sh` | Stripped binary `≤ 512 KiB`, exact zlib-only deps, Step 12 cross-build, T-Drive `11/1686/776` `200 OK ≤ 2 ms` + raw `.pts` RGBA oracle, `≥ 20K QPS` / `p50 ≤ 0.1` / `p99 ≤ 0.5` inline `304`, `promtool check metrics`, 4+4 isolation & 8/8 pinned `/metrics ≤ 5 ms`, trickler abort, Linux `strace` 0-`pread64` proof, fresh Docker `bench --mode http` gate | Binary bloat, extra deps, ABI/perf/isolation/metrics/syscall regression |

```text
# macOS arm64 Clang (exact frozen tree, src_fingerprint=eca4cb7f6a3c+e73cbedb4495af16):
make check:
  unit        86 passed   0 failed
  e2e        197 passed   0 failed
  ALL PASSED (build)

make sanitize (ASan + UBSan):
  unit        86 passed   0 failed
  e2e        197 passed   0 failed
  ALL PASSED (build/san)

make tsan (ThreadSanitizer, via step-24.sh):
  unit        86 passed   0 failed
  e2e        197 passed   0 failed
  ALL PASSED (build/tsan)
  ok  make tsan: 0 data races across unit + e2e suite (0 reports in build/tsan/logs)

make check-data (all 9 real datasets — T-Drive 10.1M, GeoLife 24.9M, USGS 4.8M, Porto 83.4M, AIS 1.2B, OSM 2.68B, OpenSky 56.9M, GBIF 287.5M, NYC 668.5M = DuckDB):
  ALL PASSED (exit 0; T-Drive 11/1686/776 32,411 B all 65,536 px = Python; NYC Times Square 87,424,110 = DuckDB)

make release-test:
  release: smoke test green on the unpacked package (http://127.0.0.1:55458)

make deploy-test:
  DEPLOY-TEST PASSED

tests/validate/step-0a.sh .. step-27.sh:
  step-0a..18: ALL PASSED (step-13 16/16 datasets pixel-for-pixel vs step 12)
  step-19.sh:  PASSED (OSM Berlin 3,629,351 probes=18593 vs 134087; fsync durability OK)
  step-20..23: ALL PASSED (step-23 Docker 5-engine 98-row smoke OK)
  step-24.sh:  STEP 24 VALIDATION PASSED (demo-build 1.45s; linux/amd64 gcc 2 popcnt calls=1 & clang 6 popcnt calls=6, 86/86 unit)
  step-25.sh:  step 25 validation complete (OSM 2.68B guest-cold p50=12.91 ms <= 15.0 ms; Linux DONTNEED 9->2 pages)
  step-26.sh:  PASS step-26 (T-Drive 9/9 /count <= 0.65 ms; 9/9 v1.0.0 canonical PNG; Docker 9/9 wins vs ClickHouse-Morton & ClickHouse-Time)
  step-27.sh:  step 27 validation passed (472,784 B; 200 OK 0.93/1.01/1.57 ms; 304 122,474 QPS p50=0.057 ms p99=0.159 ms 0 encodes 0 reads;
               promtool check metrics exit 0; 30/30 4+4 isolation tile p95 1.55->0.98 ms (0.63x); 60/60 pinned /metrics p99=0.55 ms;
               512 B/s trickler aborted 3.04 s; Docker bench --mode http 0.66 ms 200 / 0.067 ms 304 / 1.53x isolation)

# Linux arm64 Docker (GCC 13 + Clang 18, exact frozen tree):
  gcc   stripped=460864 B (<= 524,288 B), zlib-only ldd · make check: unit 86/86, e2e 182/182 (15 skipped: Chrome/macOS ACL/DuckDB)
  gcc   step-27.sh uncontested: 200 OK 0.80/0.91/1.41 ms · inline 304 159,400 QPS p50=0.0393 ms p99=0.0923 ms 0 encodes 0 reads
  gcc   native Linux strace: cold_pread64=43 (>=1) · 500 inline 304s: pread64/preadv=0, read=1010, fstat=500
  clang stripped=461976 B (<= 524,288 B), zlib-only ldd · release: unit 86/86 + test_step27 3/3
  clang ASan+UBSan+LSan (detect_leaks=1): unit 86/86 + test_step27 3/3 (0 leaks, 0 errors)
  clang TSan: unit 86/86 + test_step27 3/3 (0 data races)

# Linux amd64 Docker (GCC 13 + Clang 18, exact frozen tree):
  gcc   stripped=481576 B (<= 524,288 B), zlib-only ldd · release unit 86/86 · ASan+UBSan+LSan unit 86/86 · popcnt=2 (calls=1)
  clang stripped=494872 B (<= 524,288 B), zlib-only ldd · release unit 86/86 · ASan+UBSan+LSan unit 86/86 · popcnt=6 (calls=6)
```

### Docker 4 GiB / 4 CPU HTTP Benchmark (`bench/run.py --mode http`, T-Drive `11/1686/776`)

Generated from the exact frozen tree (`src_fingerprint=eca4cb7f6a3c+e73cbedb4495af16`, `build/bench/step27_http_tdrive.json`, `--caps 4g --cpus 4 --n-reqs 500`):

| Engine | Scenario | Cap | PNG Bytes | p50 / tail (ms) | QPS | Isolation Ratio |
|---|---|---:|---:|---:|---:|---:|
| `gpstiles_v2` (Step 27) | tile `11/1686/776` (keep-alive) | 4 GiB | **32,411 B** | **0.66 / 1.03** (p99, n=500) | **1,488** | n/a |
| `gpstiles_v2` (Step 27) | tile `11/1686/776` `If-None-Match` -> `304` | 4 GiB | **0 B** | **0.07 / 0.10** (p99, n=500) | **13,819** | n/a |
| `gpstiles_v2` (Step 27) | 64 tiles (8 in flight) idle (0 exports) | 4 GiB | 32,411 B | 1.53 / 2.56 (p95, n=64) | 3,895 | n/a |
| `gpstiles_v2` (Step 27) | 64 tiles (8 in flight) under 4 pinned exports | 4 GiB | 32,411 B | **2.52 / 3.92** (p95, n=64) | **2,564** | **1.53×** |
| `gpstiles_s21` | tile `11/1686/776` (close) | 4 GiB | 52,467 B | 6.83 / 8.62 (p99, n=500) | 143 | n/a |
| `gpstiles_s21` | 64 tiles (8 in flight) under 4 pinned exports | 4 GiB | 52,467 B | 8.30 / 34.79 (p95, n=64) | 617 | 2.61× |
| `gpstiles_v1` | tile `11/1686/776` (close) | 4 GiB | 52,467 B | 8.01 / 9.55 (p99, n=500) | 122 | n/a |
| `gpstiles_v1` | 64 tiles (8 in flight) under 4 pinned exports | 4 GiB | 52,467 B | 9.51 / 41.13 (p95, n=64) | 528 | 1.27× |

Refreshed Docker `time-compare` (`build/bench/step26_time_tdrive.json`, exact same frozen `src_fingerprint`): `gpstiles_v2` stays `0.21–1.45 ms` warm across all 9 T-Drive queries (`23.4 MiB` VmHWM, `39.6 MiB` `memory.peak`), beating `clickhouse_morton` 9/9, `clickhouse_time` 9/9, and `postgis` 9/9.

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | H1 (`src/server.c:2824`): corrupt latch only blocked inline hits, not other tiles/counts/exports | Fixed in R1 + completed in R2 (see R2 H1 below): latch enforced on `TILE`, `COUNT`, and `EXPORT` (incl. queued requests, `HEAD`, `If-None-Match: *`, and empty exports) returning `500 + Cache-Control: no-store`; regression tests added in `test_step27.py`. |
| 1 | H2 (`src/server.c:2286`): ctime-only change with restored mtime could validate against warm heap cache | Fixed in R1 + refined in R2 (see R2 New #3): ctime-only rotates `dataset_id` cache epoch, disables verification bits, purges old cache ID on worker, and revalidates open header from disk; regression test covers both healthy `chmod` and write+restored-mtime corruption. |
| 1 | H3 (`src/gpt2.c:2043,2969`): cache bypass kept `sb_verified`/`pidx_verified` bits (empty-tile bypass) | Fixed in R1 (verified in R2): added `_Atomic int verified_disabled` checked in `gpt2_verified_test()` across `sb_verified`, `pidx_verified`, and `pidx_cuts_verified`; regression test covers empty-tile `sb_verified[0]` bypass. |
| 1 | H4 (`src/server.c:2280`): detected mutations left open-time header/size trusted (1-byte append) | Fixed in R1 + completed in R2 (see R2 H4 below): `MUTATED` fails closed across all routes; `CTIME_ONLY` forces worker `tilefile_verify_open_header()` against `open_hdr[512]` before re-enabling inline `304`; regression tests cover 1-byte append and magic-byte tamper + restored mtime. |
| 1 | M1 (`src/gpt2.c:1899`, `src/server.c:2022`): ETag hashed only 512 B header across restarts | Upgraded in R1 to 128-bit hash of header + every superblock CRC/len/first_key + every pyramid CRC/key/len + every WM chunk CRC/popcount (computed on demand in `gpt2_header_fingerprint()`). Remaining theoretical CRC-32+popcount collision under locked v2.0 format is documented under Decisions. |
| 1 | M2 (`src/server.c:189`): fragmented writes truncated fractional refill credit | Fixed in R1 (verified in R2): `server_export_rate_step()` carries exact `rem_bms` modulo `min_bps`; unit tests cover 128 B and 1 B writes at exact 4096 B/s. |
| 1 | M3 (`src/server.c:1197`): `--access-log` took blocking mutex on reactor | Fixed in R1 (verified in R2): replaced with lock-free 1,024-slot SPSC ring + `trylock` wakeup + 20 ms `timedwait` backstop; E2E test bursts >1,400 requests with stalled stderr and verifies drop count while 5xx logs remain intact. |
| 1 | M4 (`src/server.c:3181`): access logs fired before `writev` & mixed byte units | Fixed in R1 + completed in R2 (see R2 Low 4): completion and duration record on final wire write/abort; exports account every positive `write()` immediately before checking rate credit. |
| 1 | M5 (`tests/validate/step-27.sh:600`): sibling `strace -p` could pass on empty trace | Fixed in R1 (verified in R2): starts `gpstiles` directly under `strace -f`, requires cold `pread64 >= 1`, measured window `pread64/preadv == 0`, `read >= 500`, and `fstat/newfstatat >= 500`. |
| 1 | M6 (`tests/validate/step-27.sh:515`): isolation test didn't require simultaneous 4+4 load or pinned 8/8 `/metrics` | Fixed in R1 + tightened in R2: requires simultaneous `cb == 4 && eb == 4` during loaded tile samples (`30/30` scrapes observed) and `>= 10` fully pinned `8/8` scrapes (`60/60` observed) for `/metrics p99 <= 5.0 ms`. |
| 1 | M7 (`test_step27.py:543`, `step-27.sh:492`): failed assertion inside load test could hang executor | Fixed in R1 (verified in R2): inner `try ... finally` signals flooders and closes sockets before executor exit, plus subprocess timeouts on native benchmarks. |
| 1 | L1–L5 (`step-27.sh`, `step-26.sh`, `test_render.c`, `server.c`): blank-PNG gate, IDAT ordering, zlib golden skip, idle timeout reuse, 33-dataset overrun | All fixed across R1–R2: exact raw `.pts` + fallback synthetic pixel check; contiguous ordered-IDAT canonical check in `step-26.sh`; zlib `1.2.11`–`1.3.1` golden + explicit `NOTE` on unlisted zlib; fresh connections per phase; `count <= SERVER_MAX_DATASETS` checked in `server_run_opts()`. |
| 2 | R1-H1 (`src/server.c:1378,1422`): corrupt `HEAD` / `If-None-Match: *` / empty export could return `200`/`304` before header check | Fixed: pre-header corrupt/mutated check returns `500 + Cache-Control: no-store` for `HEAD`, `If-None-Match: *`, and `total == 0` exports (while preserving mid-stream chunked abort for non-empty `GET` exports expected by `test_gpt2.py:470` and `test_step24.py:232`); both cases added to `test_step27.py`. |
| 2 | R1-H4 (`src/server.c:2460,2470`): magic tamper + restored mtime on `CTIME_ONLY` accepted old header | Fixed: `ds->verify_header_gen` triggers worker `tilefile_verify_open_header()` re-reading 512 B header vs `open_hdr`; magic tamper + restored mtime returns `500 + no-store` in `test_step27.py`. |
| 2 | R1-M1 (`src/wm.c:1616`, `src/server.c:2180`): theoretical CRC-32 + popcount collision in same-named `.gpt2` across restarts | Left for developer decision (see Decisions D3): v2.0 wire format is locked across Stage 7 (no SHA-256 on-disk field), and full multi-GB payload hashing at open would violate sub-15 ms startup; 128-bit metadata+CRC+popcount fingerprint covers every block/tile/chunk. |
| 2 | R1-M4 / M6 / L1 / L3 / L4 remaining polish | Fixed all 5: immediate `bytes_written` accounting on export `write()`; simultaneous `4+4` + `>= 10` `8/8` pinned `/metrics` assertions; synthetic non-blank pixel check when `.pts` absent; explicit `NOTE` on unlisted zlib; fresh `c_load` connection right before loaded tile sampling. |
| 2 | New #1 HIGH (`step-27.sh:96,200,322`): `bench_http.c` missing `<sys/time.h>` and used `usleep()` under POSIX.1-2008 on Linux glibc | Fixed and verified on Linux `arm64` GCC + Clang: added `#include <sys/time.h>` and switched to `nanosleep()`. |
| 2 | New #2 MEDIUM (`src/server.c:3102,3535`, `test_step27.py:348`): 9th pipelined request + `SHUT_WR` returned `400` | Fixed: `got == 0` checks `find_head_end_from()` and drains all complete buffered requests (`c->read_closed = 1`) before EOF; `test_step27.py` tests 12 pipelined `304`s + `SHUT_WR`. |
| 2 | New #3 MEDIUM (`src/server.c:2475`, `src/gpt2.c:1131`): healthy `chmod` permanently disabled block cache | Fixed: `CTIME_ONLY` calls `tilefile_rotate_cache_epoch()` (new `dataset_id` + worker `tilefile_purge_cache_id(old_id)`) instead of latching `bypass_cache=1`; `test_step27.py` asserts warm second `/count` after `chmod` performs `0` chunk reads. |
| 2 | New #4 MEDIUM (`Makefile:57`, `src/server.c:120`): `GPSTILES_RENDER_SRC_HASH` omitted `geo.c`/`for64.c` | Fixed: `Makefile` hashes `LC_ALL=C cat src/*.c src/*.h` so any source or header change rotates the build hash and strong ETag. |
| 2 | New #5 MEDIUM (`docs/DESIGN.md:792`, `step-27.sh:634`): prescribed `bench/run.py --mode http` missing from validation | Fixed: ran `bench/run.py --mode http --caps 4g --cpus 4 --n-reqs 500 --rebuild-v2` on T-Drive `11/1686/776` and added Section 6 fresh-`src_fingerprint` JSON validation (`SKIPPED` if absent) to `tests/validate/step-27.sh`. |
| 2 | New #6–#8 LOW (`server.c`, `test_step27.py`): `/metrics` `If-None-Match: *`, cold-read positive metric check, slow-export `--timeout 2` distinct from idle deadline | Fixed all 3: `/metrics` handles `If-None-Match: *` -> `304 + no-store` for `GET` & `HEAD`; `test_step27.py` checks series presence + positive cold-read delta before 0 warm delta; slow-export E2E uses `--timeout 2` (6 s idle, 3 s burst) with 1024 B/s trickler aborting before idle deadline. |

Left for the developer to decide: none (Step 27 and Decisions D1–D4 approved by developer 2026-12-18).

## Review (Claude skeptic, separate agent)

| Round | Finding (severity) | What happened |
|---|---|---|
| 1 (Opus 5.5) | 0 CRIT; H1 (ETag unbound to rasterization/build code); M1 (sticky ctime latch), M2 (worker-only `chunk_reads`/`png_encodes` couldn't catch reactor leaks), M3 (untested `/count` HoL skip & 16-waiter cap), M4 (`step-26.sh` decision unrecorded); L1–L11 (`ready==0` slow-abort, refill remainder, access-log reactor mutex, method enum, local `cache` snapshot, cross-build `render_abi`, unlisted zlib note, directory hash, cache purge on bypass, `DESIGN.md` docs, 120K/200K wording) | Fixed H1 (`GPSTILES_VERSION` + `GPSTILES_RENDER_SRC_HASH` over `src/*.c src/*.h`), M1 (`CTIME_ONLY` re-baselines + epoch rotation), M2 (call-site atomics in `gpt2.c`/`wm.c`/`render.c` + native Linux `strace`), M3 (extracted pure `server_api_queue` + unit tests), and L1–L9 + L11; recorded M4 and L10 under Decisions. |
| 1 (Fable 5.2) | 0 CRIT/HIGH; M1 (ETag unbound to code), M2 (sticky/silent mutation latches & weak ctime check), M3 (`/count` cap untested), M4 (vacuous `strace -p`), M5 (`step-26.sh` decision + `step-27.sh` RGBA/`promtool` overclaims); L1–L5 (`ready==0` slow-abort, reactor inline fair-yield cap + local-disk doc, disjoint `workers_busy` & method enum, stalled-stderr >1,024 access-log burst + lock-free ring, 8-thread TSan `bypass_cache` race test) | Fixed all M1–M4, L1–L5, `step-27.sh` raw `.pts` RGBA check & `promtool` `SKIPPED` wording; recorded M5 & local-disk note under Decisions. |
| 2 (Opus 5.5) | Caught `N-H1` via stop-gate: non-HTTP `log_http_event(..., 500, "dataset_mutated")` lines broke `tests/e2e/test_step24.py:282` (29 lines vs 24 expected) and inflated `status=500` counts | Fixed cleanly: removed fake non-HTTP `log_http_event` calls on stat transitions (dataset state is exposed via `gpstiles_dataset_mutated` / `gpstiles_dataset_corrupt` gauges and every rejected HTTP request logs its own real single `status=500` line); `test_step24.py` passes 5/5 unchanged. |
| 2 (Fable 5.2) | Confirmed same `test_step24.py:282` stop-gate failure (`29` vs `24` lines) | Resolved by the same fix above; `make check` returned `197 passed 0 failed`. |

## Proof the tests catch bugs

All 5 deliberate mutations were applied in isolated `/tmp/gpstiles_s27_proof_*` scratch copies of the exact final frozen tree; the real repository tree was never modified.

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Change indexed deflate strategy `Z_RLE` -> `Z_DEFAULT_STRATEGY` (`src/render.c:211`) | `FAIL tests/unit/test_render.c:599,671 render_abi_and_deflate_golden_bytes_determinism` (`unit 85 passed 1 failed`) |
| 2. Omit `mtime_sec`/`mtime_nsec` check in `tilefile_stat_compare` (`src/tilefile.c:501`) | `FAIL tests/unit/test_tilefile.c:317 stat_compare_detects_mutation_vs_ctime_only_and_v1_no_fd` (`unit 85 passed 1 failed`) |
| 3. Disable `!allow_count && is_cnt` skip-over in `server_apiq_pop` (`src/server.c:248`) | `FAIL tests/unit/test_server.c:221 api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` (`unit 85 passed 1 failed`) |
| 4. Drop fractional `rem_bms` carry (`rem = 0u`) in `server_export_rate_step` (`src/server.c:206`) | `FAIL tests/unit/test_server.c:182 export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts` (`unit 85 passed 1 failed`) |
| 5. Bypass `etag_cache_lookup` anti-spoof gate on reactor inline `304` (`src/server.c:3069`) | `FAIL test_step27.py:413 test_step27_inline_304_zero_encodes_anti_spoof_and_post_warm_corruption` |

The code was restored exactly afterwards: yes (real working tree untouched; scratch copy deleted).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-27.sh` | Stripped `≤ 512 KiB`, zlib-only, `200 OK ≤ 2 ms`, `304 ≥ 20K QPS` (`p50 ≤ 0.1`, `p99 ≤ 0.5`, 0 encodes/reads), `promtool` pass, 4+4 isolation `≤ 2×`, 8/8 pinned `/metrics ≤ 5 ms`, trickler abort, Docker `http` JSON pass | `472,784 B`; `200 OK 0.93/1.01/1.57 ms`; `304 122,474 QPS (p50=0.057, p99=0.159 ms, 0 enc, 0 rd)`; `promtool` exit 0; `30/30` 4+4 isolation `0.63×`; `60/60` pinned `/metrics p99=0.55 ms`; trickler aborted `3.04 s`; Docker `http` `0.66 ms` / `0.067 ms` / `1.53×` |
| `make check && make sanitize && make tsan` | All unit & E2E tests pass with 0 ASan/UBSan/TSan findings | `86/86` unit + `197/197` e2e PASS across default, ASan+UBSan, and TSan (0 races) |
| `python3 -I -B bench/run.py --mode http --caps 4g --cpus 4 --gpt1 data/build/tdrive.gpt --gpt2 data/build/tdrive-timed.gpt2 --dataset tdrive --tiles 11/1686/776 --n-reqs 500 --rebuild-v2 --out build/bench/step27_http_tdrive.json` | 4 GiB/4 CPU Docker `200 ≤ 2 ms`, `304 ≤ 0.1/0.5 ms`, 4-export isolation `≤ 2×` | `200 p50=0.66 ms`, `304 p50=0.07 ms / p99=0.10 ms`, 4-export isolation `1.53×` (`2,564 QPS` vs `v1` `528 QPS`) |
| Linux `arm64` Docker `strace -f -e trace=pread64,preadv,read,fstat,newfstatat` (via `step-27.sh` §5) | Cold `200` `pread64 ≥ 1`; 500 inline `304`s `pread64/preadv == 0`, `read ≥ 500`, `fstat ≥ 500` | `cold_pread64=43` · 500 inline `304`s: `pread64/preadv=0, read=1010, fstat=500` |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-commit execution (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (orchestrator + builder) | Designed & implemented Step 27 across C engine, Makefile, unit/E2E/validation suites; integrated all R1 & R2 council fixes; fixed 2.68B OSM open-time fingerprint regression (`20.73 -> 12.91 ms`), Linux `arm64` 64 KiB ELF alignment (`526 -> 460 KiB`), and `-ffunction-sections` x86-64 `popcnt` relocation check; executed full macOS + Linux (`arm64`/`amd64`) + Docker benchmarks + 5 scratch proofs |
| Codex CLI (`tools/review.sh 27`) | Design review + read-only R1 (4H/7M/5L) and R2 (3H/6M/7L) audits; caught corrupt cross-route exports, restored-mtime magic tampering, `sb_verified[0]` empty-tile bypass, `SHUT_WR` 9th-request pipeline cut-short, `chmod` cache disable, `geo.c`/`for64.c` hash omission, and Linux glibc `bench_http.c` portability |
| Claude Opus 5.5 | Design review + read-only R1 & R2 skeptic audits; caught build-hash ETag binding, call-site read/encode atomics, pure `server_api_queue` unit coverage, and `test_step24.py` duplicate `status=500` regression via stop-gate |
| Claude Fable 5.2 | Design review + read-only R1 & R2 security/protocol audits; caught `ready==0` slow-abort classification, fair-yield inline cap, disjoint `workers_busy` labels, stalled-stderr `--access-log` burst test, and confirmed `test_step24.py` regression |

## Decisions
- **D1 (`step-26.sh` & DESIGN/TESTING canonical PNG comparison):** Step 27 intentionally switches deflate to `Z_RLE` (indexed) / level-1 default (RGBA), changing compressed `IDAT` byte streams while keeping exact decoded RGBA pixels and chunk layout identical. Updated `tests/validate/step-26.sh:416` to compare chunk-ordered canonical PNGs (`IHDR` + `PLTE` + `tRNS` + contiguous inflated `IDAT` scanlines + `IEND`) against `v1.0.0`, and propose updating `docs/DESIGN.md:779,791` and `docs/TESTING.md:249` after approval. Rejected: keeping `Z_DEFAULT_COMPRESSION` (fails Step 27 `≤ 2.0 ms` `11/1686/776` 1d gate).
- **D2 (`docs/DESIGN.md` endpoint & CLI updates):** Propose adding `GET /metrics` and `serve --access-log` to `docs/DESIGN.md` after approval (not edited silently per `AGENTS.md`).
- **D3 (`fstat()` semantics, locked `v2.0` 128-bit fingerprint, and query-param ETag rule):**
  - `CTIME_ONLY` rotates the dataset cache epoch (`dataset_id`), purges the old epoch on worker, and re-verifies the 512 B header on disk so healthy `chmod`/xattr keeps caching and recovers inline `304` while magic/block tampering with restored mtime fails closed (`500 + no-store`). `MUTATED` and `CORRUPT` latch permanently and fail closed across all routes. Datasets must reside on local filesystems so `fstat()` does not block the reactor.
  - Under the locked `v2.0` wire format (no on-disk SHA-256 header field), `gpt2_header_fingerprint()` computes a 128-bit SplitMix64 digest over header + every superblock/pyramid/WM chunk CRC & popcount on demand at server startup (zero CLI open cost, keeping OSM 2.68B cold CLI at `12.91 ms <= 15 ms`). Rejected: breaking the `v2.0` wire format or hashing multi-GB payloads at open (addresses Codex R2 M1).
  - Rule for Step 28+: any future tile-affecting query parameter (e.g. `?max=N`) MUST be folded into `server_tile_etag()`.
- **D4 (`Makefile` dead-section GC & historical validator compatibility):** Added `-ffunction-sections -fdata-sections` + `-Wl,-dead_strip` (Darwin) / `-Wl,--gc-sections` (Linux) in `Makefile` to strip unit-test-only library code from `gpstiles` (saving ~11 KiB text and preventing a 64 KiB Linux AArch64 `PT_LOAD` page jump from `526 KiB` -> `460 KiB`). Updated `tests/validate/step-24.sh:156` and `.github/workflows/linux.yml:72` to recognize `-ffunction-sections` `call/jmp` + `R_X86_64_(PC32|PLT32) .text.rank1_in_line_hw` relocations, and added Step 25's missing `src/cache.c` to `tests/validate/step-19.sh:216` so `make verify` stays green end-to-end.

## Not verified
- Native Linux `strace` 0-`pread64` proof is `SKIPPED` on the macOS host (verified natively inside Linux `arm64` Docker: `cold_pread64=43`, 500 inline `304`s -> `0 pread64/preadv`, `1,010 read`, `500 fstat`).
- Inside the 8-vCPU Linux `arm64` Docker Desktop VM on macOS, uncontested inline `304` passed at `159,400 QPS` (`p50=0.0393 ms`, `p99=0.0923 ms`), whereas the extra loaded-`304` p99 check in `step-27.sh` §E grazed `0.61–0.62 ms` (vs `0.50 ms`) under 18 runnable threads oversubscribing 8 VM vCPUs + `in_conn >= 95` TCP reconnects (passes at `0.044–0.064 ms` on the 16-core macOS host; bare-metal Linux verification is deferred to Stage 7 end).
- External `promtool check metrics` (`prom/prometheus:v2.55.1`) passed on the macOS host; inside the isolated Linux `arm64` container without Docker-in-Docker, external `promtool` was `SKIPPED` (the built-in strict 0.0.4 linter ran and passed).
- Pinned full-PNG golden `(size, CRC-32)` in `tests/unit/test_render.c` covers vanilla zlib `1.2.11`–`1.3.1` (verified on macOS Apple zlib `1.2.12` and Ubuntu zlib `1.3`); unlisted vendor zlib / `zlib-ng-compat` builds are not tested here (they still run the fresh-deflate and exact-pixel oracles and log an explicit `NOTE`).
- Headless Chrome UI tests were `SKIPPED` inside Linux Docker (`no Google Chrome`); all Chrome UI tests ran and passed on the macOS host (`make check` and `step-4..24.sh`).
- Bare-metal Linux NVMe benchmarking is deferred until the end of Stage 7 per approved roadmap.

## Next
- Step 28: Interactive time analytics & 60 fps scrub UX (`/api/datasets/{id}/histogram`, opt-in `?max=N`, UI time-slider sparkline with brush + play/pause, window-width contrast, double-buffered zero-blank tile swaps, `AbortController`, URL hash state, `?v=<fp>` immutable tiles).

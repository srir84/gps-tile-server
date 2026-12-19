# Step 29: Adversarial verification (`verify`, fuzz, fault/crash)

## Summary

| | |
|---|---|
| **Built** | O(1)-RAM streaming `gpstiles verify FILE` (`src/verify.[ch]`, `1.88 MiB` RSS on Linux `arm64` / `3.17 MiB` on macOS `arm64` on 10.1M T-Drive, 100% single-bit-flip detection across every `.gpt2` section, CRC-repaired semantic forgery defense, `fp=<32hex>` dataset-swap fingerprint, `ctime`+header-reread+path-inode concurrent-mutation detection, v1 `.gpt` order/stats/Step-11 1% legacy check); 5 CRC-repairing libFuzzer targets + dual `gpt2_small` staging build (`26.871` real CPU-hours, `1,755,193,911` execs, `0` crashes/hangs/mismatches on frozen `evidence_sha256=4b12705922b1`) with 341-file (`1.19 MiB`) minimized replay corpus + anti-vacuity counters; zero-overhead `src/sys.h` fault seam (`1,368` SQLite-style Nth-fault sweeps / `1,527` injected faults); 1,000-run interrupted-build crash harness (120/120 Cartesian combos, 140K pyramid, `RLIMIT_FSIZE`, calibrated real `SIGKILL`/`SIGTERM`, macOS physical RAM-disk `ENOSPC`); profile-gated FOR-64/CRC benchmark (`1.52%`/`0.17%` macOS, `2.76%`/`1.34%` Linux -> `keep_clean_c11`); **4 real production bugs caught and fixed** |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-18 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 29`, R1 + R2) · Claude Opus 5.5 (design + R1 + R2) · Gemini Pro (read-only R1 + R2) · Gemini Helium XHigh (read-only R1 + R2) |

## Design
- **O(1)-RAM streaming `gpstiles verify FILE` (`src/verify.h`, `src/verify.c`, `src/main.c`):**
  - Verifies `.gpt2` (format 2) and `.gpt` (format 1) using `pread()` only (`0` `mmap`, fixed `~1.4 MiB` heap independent of file size, `O_NONBLOCK` open rejecting FIFOs/directories/special files immediately without blocking).
  - For `.gpt2`: verifies every byte via CRC-32 or exact structural check across header, directory, pyramid index, alignment padding, contiguous FOR-64 superblocks, lockstep 25-zoom pyramid blobs (recomputed pixel-by-pixel from decoded superblocks to defeat CRC-repaired `+1/-1` swaps), header bounds/view-box/`max_pixel_count`, and the complete Wavelet Matrix (header, level tables, chunk CRCs, chunk popcounts, unused tail bits, rank-walk extrema proving bucket `0` and `max_bucket` are non-empty and no bucket exceeds `max_bucket`). Emits streaming `fp=<32hex>` matching `gpt2_header_fingerprint()` for dataset-swap checks.
  - Detects concurrent in-place mutations via pre/post `fstat` (`dev`, `ino`, `size`, `mtime`, nanosecond `ctime`), header reread before final `fstat`, and pathname `stat(path)` rename-swap check; gives concurrent mutation precedence over secondary `VERIFY_CORRUPT` reads.
  - For v1 `.gpt`: verifies header, strictly non-decreasing Morton order, exact bounds/`max_pixel_count`, and 5% view-box (accepting and labeling Step 11's legacy 1% trim as `view=legacy-1pct`); honestly reports `checksums=none` (see Decisions D1).
- **5 CRC-repairing libFuzzer targets & replay corpus (`tests/fuzz/`, `tools/fuzz.sh`, `.gitattributes`):**
  - `fuzz_for64` (round-trip, canonical bit-width, `lower_bound` parity), `fuzz_gpt2` (structure-aware CRC-repairing mutator + differential oracle vs brute-force across `z=0..24` pixels, bin-by-bin histograms, partial `[t_lo, t_hi]` counts/tiles, and `verify`-vs-`open` consistency, plus `gpt2_small` build with `256 B` staging/single-pass caps), `fuzz_wm` (section + `ctrl[16..19]` CRC mutator + brute-force rank/select/range/histogram parity), `fuzz_http` (production `server_head_decide()` + `server_headers_match_etag()` + `server_etag_matches()` on exact-sized non-NUL heap buffers, pipelined suffix preservation + 2nd `server_head_decide()`, one-shot vs incremental split equivalence), and `fuzz_import` (CSV/TSV/GeoLife/GPX/Porto + timed-header CRC mutator + `fmemopen` exact byte-count conservation).
  - `tools/fuzz.sh` binds soak summaries (`build/fuzz/soak_logs/soak_summary.json`) to both `source_sha256` (`a5aa7935abd4...`) and `evidence_sha256` (`4b12705922b1...`, covering `src/*.[ch]`, `tests/fuzz/*.[ch]`, `tools/fuzz.sh`, `www/*`), drives workers to measured CPU-seconds (`>= 86,400`), preserves pinned `seed_*` regressions, and checks `gpt2` + `gpt2_small` coverage retention during merge. `fuzz_replay` replays all 341 committed inputs (`1.19 MiB`) in `make check`/`sanitize`/`tsan` with anti-vacuity counters (`gpt2_verified=14`, `wm_open=38`, `http_ok=18`).
- **Zero-overhead fault-injection seam & 1,000-run crash harness (`src/sys.h`, `tests/fault/`, `tests/e2e/test_step29.py`, `tests/validate/step-29.sh`):**
  - `src/sys.h` defines `static inline` zero-overhead libc pass-throughs in production (`objdump -dr build/obj/src/verify.o` verified direct `_pread`/`_malloc`/`_calloc`; `step-29.sh` enforces 0 `fi_*`/`LLVMFuzzer*` symbols with positive control on `gpstiles-fi`). Under `-DGPSTILES_FAULT_INJECT` (isolated to `build/*/tests/{fault_unit,gpstiles-fi}`), hooks `malloc`/`calloc`/`realloc`/`pread`/`fread`/`fwrite`/`fflush`/`ftruncate`/`fsync`/`rename`/`renameat`/`tmpfile`/`fdopen`/`pthread_create` + concurrent `verify` mutation hooks.
  - `fault_unit` runs `1,368` SQLite-style Nth-fault sweeps (`1,527` faults injected across build v1/v2/timed/pyramid, 1-record short write, 70K parallel radix `FI_THREAD`, fresh-thread render & timed-area TLS allocation, `verify` OOM/`EIO`/`EINTR`/EOF/concurrent-mutation, and sticky faults), requiring either exact byte/pixel/coordinate/histogram recovery or a clean error with zero leaks (verified under Linux `arm64`/`amd64` Clang LSan).
  - `step-29.sh` runs `1,000` genuinely interrupted/failed CLI builds (plus `10` `dir_einval` compatibility runs): 120/120 Cartesian `(5 modes incl. 140K pyramid) × (fresh|replace) × (12 fault classes)` with full aggregate `write=` range incl. final flush, `100` `RLIMIT_FSIZE` (`EFBIG`) builds, `530` `SIGKILL`/`SIGTERM` kills (200 deterministic pre-rename, 50 deterministic post-rename, 280 async `SIGKILL` + 20 async `SIGTERM` with `258` mid-build `.tmp-` sightings), and `4` macOS physical 512 KiB RAM-disk `ENOSPC` trials (2 default + 2 `--tmp` external scratch).
- **4 real production bugs caught and fixed during Step 29:**
  1. `src/gpt2.c:1890,1916` *(caught by `fault_unit`)*: `gpt2_open_common()` passed `eof_out = NULL` on header `pread_exact_fd()`, misclassifying premature EOF as `TILEFILE_OPEN_ERROR` (`EIO`) instead of `TILEFILE_CORRUPT`.
  2. `src/gpt2.c:787-793,907-912` *(caught by pyramid `fault_unit`)*: `build_add_child()` returned `-1` on `sys_realloc()` OOM, misreporting `BUILD_WRITE_ERROR` instead of `BUILD_NO_MEMORY`.
  3. `src/main.c:851-875,1057-1067` *(caught by Codex R2 & verified by `test_step29.py`)*: regular untimed `.pts` input hitting record-aligned premature EOF (`pread:2:eof`) or concurrent truncation returned `BUILD_OK` with 0/partial points and atomically overwrote an existing destination; fixed via `ftello(in) != ist.st_size || ist_after.st_size != ist.st_size -> BUILD_READ_ERROR`, plus preflight `sys_pread` `EINTR`/short-read loop reporting real `EIO`.
  4. `src/main.c:739-775` *(caught live by 1,000-run async `SIGTERM` crash harness)*: `open_run_file_mode()` did not block fatal signals across `create_unique_in`+`unlinkat` / `mkstemp`+`unlink`, leaking an orphaned `gpstiles-runs-XXXXXX` scratch file on mid-window `SIGTERM`; fixed with `block_fatal_signals()` / `restore_signals()`.
- **Profile-gated FOR-64 / CRC-32 micro-kernel decision (`tests/bench/bench_kernels.c`):**
  - Full-section profile on real 10.1M T-Drive `.gpt2` (`54.93 MiB` total CRC'd across header + superblocks + pyramid + directory + pidx×2 + WM): `for64_decode_super` = `1.52%` (`13.36 ms`, `2.45 GB/s`, `1.33 ns/key`), `zlib crc32 (all)` = `0.17%` (`1.52 ms`, `37.91 GB/s`) of `880.60 ms` `verify_buf` on macOS `arm64` (`2.76%` / `1.34%` on Linux `arm64`), well below the `10%` gate -> keep clean C11 (`keep_clean_c11`, see Decisions D3).

## Files changed

| File | Change | Why |
|---|---|---|
| `src/sys.h` | added | Zero-overhead `static inline` libc pass-through seam in production; redirects to `fi_*` only under `-DGPSTILES_FAULT_INJECT` |
| `src/verify.h`, `src/verify.c` | added | O(1)-RAM streaming `.gpt2`/`.gpt` verifier (`tilefile_verify_path`, `tilefile_verify_buf`), 100% `.gpt2` single-bit-flip + semantic forgery + concurrent-mutation detection |
| `src/main.c` | changed | Add `gpstiles verify FILE` CLI subcommand; wrap allocations/I/O/publish syscalls via `sys.h`; fix Real Bug #3 (untimed premature-EOF guard + preflight `pread` loop) & Real Bug #4 (`SIGTERM` scratch-file unlink signal window) |
| `src/gpt2.c` | changed | Wrap alloc/I/O via `sys.h`; fix Real Bug #1 (header `pread` EOF -> `TILEFILE_CORRUPT`) & Real Bug #2 (pyramid child `realloc` OOM -> `BUILD_NO_MEMORY`) |
| `src/server.h`, `src/server.c` | changed | Expose `enum server_http_method`, `struct server_head_state`, `struct server_head_decision`, `server_head_decide()`, and `server_headers_match_etag()` so `fuzz_http` exercises exact production reactor framing; capture `req_t0` before `server_head_decide()`; guard `NULL`/0 headers; route allocations through `sys.h` |
| `src/area.c`, `src/build.c`, `src/cache.c`, `src/import.c`, `src/radix.c`, `src/render.c`, `src/tilefile.c`, `src/wm.c` | changed | Route heap/I/O/thread/zlib-alloc calls through `src/sys.h` (preserving `src/render.c:26` `count_cell` line & Step 12 `render.c` ABI) |
| `Makefile`, `.gitattributes`, `.github/workflows/linux.yml` | changed | Add `fuzz_replay`, `fault_unit`, `gpstiles-fi` targets (GNU Make 3.81, proper `.d` deps under `obj/fi/`), wire replay + fault sweeps into `make check`/`sanitize`/`tsan`, mark `tests/fuzz/corpus/**` binary (`-text -diff`), add Linux Clang LSan (`--leak-canary` + `fault_unit` + `fuzz_replay`) & required 5s/target libFuzzer `detect_leaks=1` smoke in CI |
| `tests/unit/test_verify.c`, `tests/unit/main.c`, `tests/unit/suites.h` | added / changed | Add 4 `verify` unit suites (empty v1/v2 + `fp` parity, exhaustive every-bit-flip across all `.gpt2` sections, CRC-repaired semantic forgeries, v1 order/stats/legacy-1% + `[0,2,15]->[0,3,15]` boundary) |
| `tests/fuzz/{fuzz_targets.h,fuzz_for64.c,fuzz_gpt2.c,fuzz_wm.c,fuzz_http.c,fuzz_import.c,replay.c}`, `tests/fuzz/corpus/**`, `tools/fuzz.sh` | added | 5 CRC-repairing libFuzzer targets + `gpt2_small` staging build, standalone `fuzz_replay` runner with anti-vacuity checks, 341-file (`1.19 MiB`) minimized corpus, evidence-hashed CPU-time soak & coverage-checked corpus merge script |
| `tests/fault/{fault_inject.h,fault_inject.c,test_fault.c}` | added | SQLite-style Nth-fault injector (`GPSTILES_FAULT` strict fail-closed parser, `FI_MAX_POISON=256`, `nmemb==1` short writes, `--leak-canary`) & `1,368`-sweep fault test suite (incl. pyramid build, fresh-thread render/area TLS, concurrent `verify` mutations) |
| `tests/e2e/test_step29.py` | added | 3 E2E suites: `gpstiles verify` CLI (valid/corrupt/unfinished/non-regular/FIFO/concurrency), interrupted-build boundary/premature-EOF/`EFBIG`/calibrated `SIGKILL` atomic publish, and `src/sys.h` raw-libc lint |
| `tests/bench/bench_kernels.c` | added | Exact-width `bw=0..64` synthetic FOR-64 micro-kernel + real `.gpt2` full-section CRC/FOR-64 profile gate (`O_NONBLOCK` FIFO-safe) |
| `tests/validate/step-29.sh` | added | Automated Step 29 gate: stripped size `<= 512 KiB` + zlib-only + 0 leaked symbols (with positive control), Step 12 `render.c` cross-build, exhaustive bit-flips, T-Drive O(1)-RAM `verify` (`<= 8 MiB` via C `posix_spawn`+`wait4`), `fuzz_replay`, `fault_unit`, 1,000-run crash harness, kernel profile gate, and evidence-hashed `>= 24.0` CPU-hour soak check |

Review the full change, new files included: `.review/step-29/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `verify_empty_v1_v2_and_fingerprint_parity` (`test_verify.c`) | Empty v1/v2 verification, empty-file bit flips, exact parity with `gpt2_header_fingerprint()`, unfinished `version==0` classification | Rejecting valid empty files, fingerprint drift vs server `?v=`, or misclassifying unfinished placeholders |
| `verify_single_bit_flips_across_every_v2_section` (`test_verify.c`) | Single-bit flips across every `.gpt2` section (100% of every bit under `GPSTILES_VERIFY_EXHAUSTIVE=1`) + exact `section` attribution | Any unchecksummed/unchecked byte in header, dir, pidx, pad, superblock, pyramid blob, WM header/table/chunk, or sentinel line |
| `verify_catches_crc_repaired_semantic_forgeries` (`test_verify.c`) | CRC-repaired `+1/-1` root pyramid pixel swap, forged `max_bucket` with 0 points, bucket `> max_bucket`, forged `max_pixel_count` | Verifier trusting CRCs alone while accepting semantically inconsistent pyramid blobs, WM extrema, or header stats |
| `verify_v1_order_stats_and_legacy_1pct_view_box` (`test_verify.c`) | Unsorted v1 point swap, forged v1 stats, Step 11 legacy 1% view-box acceptance + `legacy_1pct=1`, explicit `[0,2,15]->[0,3,15]` v1 boundary | Missing unsorted v1 points, breaking Step 11 `.gpt` compatibility, or overstating v1 bit-flip coverage |
| `fuzz_for64`, `fuzz_gpt2` (+`gpt2_small`), `fuzz_wm`, `fuzz_http`, `fuzz_import` + `fuzz_replay` (`tests/fuzz/`) | 26.871 CPU-hr (`1.755B` execs) libFuzzer soak + 341-input corpus replay with anti-vacuity counters (`gpt2_verified=14`, `wm_open=38`, `http_ok=18`) | OOB/UB/crashes, non-canonical FOR-64, transposed tile pixels, shifted histogram bins, WM CRC/query drift, HTTP smuggling/pipelined-suffix corruption, import byte-count drift |
| `fault_unit` (`tests/fault/test_fault.c`, `1,368` sweeps / `1,527` faults) | Nth `malloc`/`pread`/`fread`/`write`/`ftruncate`/`fsync`/`rename`/`tmpfile`/`pthread_create` + sticky faults across build (incl. pyramid & 1-rec short write), fresh-thread render/area TLS, open/query, and `verify` (incl. `ctime`/rename/truncate concurrent mutation) | Memory leaks, null derefs, wrong error codes (Real Bugs #1 & #2), corrupted TLS/cache state, wrong exported `(x,y)`/histogram after retry, or missed concurrent mutation |
| `test_step29.py` (3 E2E suites) | `gpstiles verify` CLI (incl. FIFO non-block & concurrency), interrupted build boundaries (`write=` final flush, untimed premature EOF, `EFBIG`, calibrated `SIGKILL`/`SIGTERM`), `src/sys.h` raw-libc lint | CLI verify hangs/false passes, Real Bug #3 (premature EOF overwrite), Real Bug #4 (`SIGTERM` scratch leak), partial/corrupt publish, or unhooked libc calls |
| `tests/validate/step-29.sh` | Full acceptance gate: binary size/deps/0-leak symbols, Step 12 `render.c`, exhaustive bit-flips, T-Drive `verify` RSS (`<= 8 MiB`), `fuzz_replay`, `fault_unit`, 1,000-run crash harness + RAM-disk `ENOSPC`, kernel profile gate, frozen `>= 24` CPU-hr soak evidence | Binary bloat/symbol leaks, O(1)-RAM regression, crash-recovery failure, kernel hot-spot drift, or stale/unverified soak evidence |

```text
# macOS arm64 Clang (exact final frozen tree — source_sha256=a5aa7935abd4, evidence_sha256=4b12705922b1):
make check:
  unit        96 passed   0 failed
  fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
  fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
  e2e        205 passed   0 failed
  ALL PASSED (build)

make sanitize (ASan + UBSan):
  unit        96 passed   0 failed
  fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
  fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
  e2e        205 passed   0 failed
  ALL PASSED (build/san)

make tsan (ThreadSanitizer):
  unit        96 passed   0 failed
  fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
  fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
  e2e        205 passed   0 failed
  ALL PASSED (build/tsan)

make deploy-test:
  DEPLOY-TEST PASSED

make release-test:
  release: smoke test green on the unpacked package

make check-data (all 9 real datasets — exit 0):
  T-Drive 10.1M (+ timed /histogram 3 boxes x {64,128,256}), GeoLife 24.9M, USGS 4.77M,
  Porto 83.4M, AIS 25.4M, OSM GPX, OpenSky, GBIF 500K sample (+ 287M zip), NYC Taxi 668.5M vs DuckDB: ALL PASSED

Regression validators on exact final frozen tree:
  step-19.sh: PASSED
  step-23.sh: PASSED (incl. src/render.c#L26 link & 5-engine Docker smoke)
  step-25.sh: step 25 validation complete
  step-26.sh: PASS step-26
  step-27.sh: step 27 validation passed (145,851 QPS inline 304)
  step-28.sh: STEP 28 VALIDATION PASSED (ClickHouse 3-way parity + Chrome 60 fps ready p50=5.50ms p95=6.10ms)
  step-29.sh: STEP 29 VALIDATION PASSED (0 skips — full verbatim output below)

# Linux Docker CI matrix (exact final frozen tree):
  linux/arm64 (gpstiles-ci-arm64:latest):
    gcc   stripped=395,328 B (<= 524,288 B), zlib-only · unit 96/96 + fuzz-replay 341/341 + fault-inject 1368 sweeps + test_step29.py PASS
    gpstiles verify T-Drive 10.1M true RSS (posix_spawn+wait4): 1,970,176 B (1.88 MiB <= 8 MiB)
    kernel profile gate: for64=19.53ms (1.68 GB/s, 2.76%), crc32=9.50ms (6.07 GB/s, 1.34%), verify_buf=708.13ms -> keep_clean_c11
    clang stripped=396,448 B (<= 524,288 B), zlib-only
    clang ASan+UBSan+LSan (detect_leaks=1): --leak-canary caught ("detected memory leaks") · unit 96/96 + fuzz-replay 341/341 + fault-inject 1368 sweeps (0 leaks)
    clang TSan (setarch aarch64 -R): unit 96/96 + fuzz-replay 341/341 + fault-inject 1368 sweeps (0 races)
    clang libFuzzer smoke (detect_leaks=1, 5s/target): for64 88,934 · gpt2 11,292 · wm 90,069 · http 342,937 · import 38,277 (0 leaks/crashes)
  linux/amd64 (gpstiles-ci-amd64:latest):
    gcc   stripped=395,560 B (<= 524,288 B), zlib-only · unit 96/96 + fuzz-replay 341/341 + fault-inject 1368 sweeps PASS
    clang stripped=408,864 B (<= 524,288 B), zlib-only · LSan --leak-canary caught + fuzz-replay 341/341 + fault-inject 1368 sweeps (0 leaks)
```

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | #1 High (`tools/fuzz.sh:211`, `step-29.sh:378`): 24 CPU-hr gate unmet (19.465h) and passed when JSON missing | Fixed: soak runs to measured CPU-seconds (`>= 86,400`), binds `source_sha256`+`evidence_sha256`, `step-29.sh` fails on missing/stale/short JSON; final frozen soak recorded `26.871` CPU-hours (`1,755,193,911` execs, 0 failures). |
| 1 | #2 High (`step-29.sh:308,348`): crash harness counted non-interrupted async builds | Fixed: verifies exact signal exit code, checks early completions published the new file, and retries until interrupted quota is met (`280` `SIGKILL` + `20` `SIGTERM`, `258` mid-build `.tmp-` sightings). |
| 1 | #3 High (`src/verify.c:1761`): `verify` ignored `ctime` and path swap during scan | Fixed: rereads header before final `fstat`, compares nanosecond `ctime`+`mtime`, checks `stat(path)` `(dev, ino)`, and gives concurrent mutation precedence (tested in `fault_unit`). |
| 1 | #4 Medium (`src/verify.c:505`, `test_verify.c:236`): v1 `[0,2,15]->[0,3,15]` bit-flip boundary vs unqualified DESIGN wording | Fixed: pinned regression in `test_verify.c:578-589`, CLI prints `checksums=none`, and proposed explicit `.gpt2`-only scope under Decisions D1. |
| 1 | #5–#12 Medium (`fuzz_wm.c`, `bench_kernels.c`, `main.c`, `test_fault.c`, `fault_inject.c`, `fuzz_gpt2.c`, `linux.yml`): derived `lpl`; validate file before benchmark offsets; preflight `pread` loop; fresh-thread render TLS; non-vacuous `FI_TMPFILE` & 70K `FI_THREAD`; `nmemb==1` short write; pixel-by-pixel & bin-by-bin `fuzz_gpt2` oracles; required CI libFuzzer smoke | All 8 fixed and verified clean by Codex in R2. |
| 1 | #13 Medium (`tools/fuzz.sh:240`): corpus merge dropped pinned regressions / `gpt2_small` coverage | Fixed after R2: preserves pinned `seed_*`, raises cap to `64 KiB` / `64` `min_*`, merges `gpt2` + `gpt2_small`, and asserts retained `cov`/`ft` before replacing committed corpus. |
| 1 | #14–#17 Low (`bench_kernels.c`, `step-29.sh`, `server.h`, `server.c`): exact width-63/64 blocks; Mach-O `_` symbol check + positive control; `enum server_http_method`; `req_t0` before `server_head_decide()` | All 4 fixed and verified clean by Codex in R2. |
| 2 | #1 High (`src/main.c:1036`, `build.c:233,263`): premature untimed EOF could publish empty/partial file over destination (**Real Bug #3**) | Fixed: `src/main.c:1057-1067` verifies `ftello(in) == ist.st_size` and `ist_after.st_size == ist.st_size`, returning `BUILD_READ_ERROR`; swept across fresh & replace builds in `test_step29.py` & `fault_unit`. |
| 2 | #2 High (`tests/fuzz/replay.c:195`, `fuzz_wm.c:498`): standalone WM corpus had 0 valid opens (`ctrl[16..19]` zeroed) | Fixed: `replay.c` writes generated `wm_crc` into `ctrl[16..19]`, seeds regenerated, and `fuzz_replay` enforces anti-vacuity counters (`gpt2_verified=14 wm_open=38 http_ok=18`). |
| 2 | #3 High (`step-29.sh:235,248,277`): 50 `dir_einval` compat successes counted inside 1,000 interrupted builds | Fixed: separated `dir_einval` (`+10` compat runs) and replaced them with 50 real interrupted boundary runs (`1,000/1,000` genuinely interrupted/failed). |
| 2 | #4–#11 Medium (`tools/fuzz.sh`, `test_fault.c`, `step-29.sh`, `test_step29.py`, `bench_kernels.c`, `fuzz_gpt2.c`): `evidence_sha256` covering fuzzers/flags/`www`; deterministic 4-thread `FI_THREAD`; aggregate `write=` range incl. final flush; fresh-thread timed `area` TLS alloc sweep; exact `(x,y)` export hash & per-bin histogram recovery; OS `ENOSPC`/`EFBIG` stderr checks; full 54.93 MiB CRC numerator in `bench_kernels.c`; `le32(exact + 20)` flags offset in `fuzz_gpt2.c:519` | All 8 fixed on the exact final frozen tree prior to the final `26.871` CPU-hour soak and verification pass. |
| 2 | #12–#15 Low (`fuzz_import.c`, `verify.c:1809`, `Makefile:244`, `bench_kernels.c:158`): timed-header CRC mutator; reset `r->status = VERIFY_OK` before concurrent-mutation reclassification; `obj/fi/tests/fault/test_fault.d` dep path; `O_NONBLOCK` FIFO guard in `bench_kernels.c` | All 4 fixed on the exact final frozen tree. |

Left for the developer to decide: none (Step 29 and Decisions D1–D4 approved by developer 2026-12-19).

## Review (Claude Opus 5.5, Gemini Pro & Gemini Helium XHigh — separate read-only reviewers)

| Round / Model | Findings (severity) | What happened |
|---|---|---|
| R1 — Claude Opus 5.5 | 0 Critical, 3 High (H1 zero pyramid fault/crash coverage; H2 Phase A `i%4`/`i%2`/`i%12` modulo aliasing collapsing 600 runs into 12 combos; H3 soak evidence unhashed & wiped on re-run); 12 Medium; 11 Low | Fixed H1 (found & fixed **Real Bug #2** in `src/gpt2.c:787,907`, added 4,500-pt pyramid `fault_unit` + 140K pyramid crash mode asserting `pyramid_tiles > 0`), H2 (full 120/120 Cartesian product), H3 (source+evidence SHA-256 & preserved logs), plus M1–M12 and L1–L11 across R1–R2. |
| R2 — Claude Opus 5.5 | **0 High**, 4 Medium (N1 `fwrite=` vs `write=` skipping final flush; N2 `fuzz_gpt2.c:519` offset 16 vs 20; N3 `evidence_sha256` omitting `tests/fuzz`+`tools/fuzz.sh`+`www`; N4 `FI_THREAD` CPU-count dependency); 14 Low (N5 `dir_einval` counting, N6 RAM-disk `--tmp` split, N7 concurrent `verify` mutation tests, N8 `Makefile:244` `.d`, N9 `catches:` lines, N10 `-O0` `sys_*` `nm` pattern, L4 `eintr:sticky` reject, L11 unused `-U_FORTIFY_SOURCE`) | All 4 Mediums and all actionable Lows fixed on final frozen tree (including `--tmp` RAM-disk split, concurrent `verify` mutation tests in `fault_unit`, `catches:` on every test file, `eintr:sticky` rejection, `-U_FORTIFY_SOURCE` removal, `fi_*`/`LLVMFuzzer*`-only `nm` leak regex); macOS `detect_leaks=0` soak & v1 `.gpt` boundary documented under Not verified & Decisions D1. |
| R1 — Gemini Pro | 0 Critical, 3 High (`FI_TMPFILE` vacuity via raw `tmpfile()`; `FI_ACT_SHORT` on `nmemb==1`; Mach-O `_` prefix in `nm` leak regex); 7 Medium (`ctime` check, `fuzz_gpt2` partial-time/pixel oracle, etc.); 10 Low (`NULL` guard in `server_headers_match_etag`, deterministic seed, `FI_MAX_POISON=256`, `decisions_match` fields) | Fixed 19/20 in R1 (verified clean in R2; #20 intentionally keeps `verify.c` stricter `VERIFY_CORRUPT` on `< 512 B` truncated `GPSTILE2` headers). |
| R2 — Gemini Pro | **0 High**, 3 Medium (`fuzz_gpt2.c:519` offset 16 vs 20; `fwrite=` vs `write=` index range; `run_merge` 64 KiB cap & coverage retention); 9 Low (stale comment, `sys.h` lint expansion, etc.) | All 3 Mediums and hygiene Lows fixed on final frozen tree; valid-domain `wm_header` CRC fold into `wm_table` remains intentional per wire format (`wm_header` shares CRC with `wm_table`). |
| R1 — Gemini Helium (XHigh) | 0 Critical, 4 High (`FI_TMPFILE` vacuity; Mach-O `_` `nm` regex; `fuzz_wm` recomputing `wm_crc` inside harness instead of mutator; `FI_ACT_SHORT` `nmemb==1`/`count==1`); 6 Medium (`gpt2_small` merge, `open()` `EINTR` retry, strict `GPSTILES_FAULT` parser, `sys_fread`/`sys_ftruncate`, pixel/bin oracles, RAM-disk replace + soak hash); 3 Low (L11 retracted after confirming `main.c:1786` `finish_output()`, L12 `FI_MAX_POISON` + `sys_fdopen`, L13 `Makefile` clean & CI) | All 12 actionable R1 findings verified **FIXED** by Gemini Helium in R2. |
| R2 — Gemini Helium (XHigh) | **0 High**, 2 Medium (`R2-M1`: `fuzz_gpt2.c:519` offset 16 vs 20; `R2-M2`: `src/verify.c:1809` dead `vr_set_err` without resetting `r->status = VERIFY_OK`); 1 Low (`R2-L1` minor hygiene) | Both Mediums (`R2-M1`, `R2-M2`) fixed on final frozen tree prior to final soak. |

## Proof the tests catch bugs

All 5 deliberate breaks were applied in isolated `/tmp` scratch copies of the exact final frozen tree; the real working tree was never modified.

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Skip WM `max_bucket` non-empty rank-walk check (`if (bm <= am)` -> `if (0 && bm <= am)`) in `src/verify.c:1231` | `FAIL tests/unit/test_verify.c:462 verify_catches_crc_repaired_semantic_forgeries` (`check failed: tilefile_verify_buf(bad, size, &r) == VERIFY_CORRUPT`; `unit 95 passed 1 failed`, exit `1`) |
| 2. Revert Real Bug #2: return `BUILD_WRITE_ERROR` instead of `BUILD_NO_MEMORY` on pyramid child `realloc` OOM in `src/gpt2.c:910` | `FAIL test_fault [build_v2_timed_pyramid N=26 sticky=0]: alloc fault produced unexpected build_status` (`build/tests/fault_unit`, exit `1`) |
| 3. Revert Real Bug #1: ignore `eof` on header `pread_exact_fd()` in `src/gpt2.c:1917` (returns `TILEFILE_OPEN_ERROR` instead of `TILEFILE_CORRUPT`) | `FAIL test_fault [gpt2_open_fd_pread N=1 sticky=0]: pread EOF did not return TILEFILE_CORRUPT` (`build/tests/fault_unit`, exit `1`) |
| 4. Revert Real Bug #3: disable regular-file premature-EOF `consumed != ist.st_size` guard in `src/main.c:1057` | `FAIL tests/e2e/test_step29.py:309 test_interrupted_build_boundaries_and_sigkill_atomic_publish` (`AssertionError: (False, 0, '')` — build exited `0` on premature untimed EOF, exit `1`) |
| 5. Corrupt 1 byte past `hlen` (`if (st->used > hlen) buf[hlen] ^= 1;`) in `server_head_decide()` (`src/server.c:3246`) | `build/tests/fuzz_replay tests/fuzz/corpus` aborted in `fuzz_http_one` pipelined-suffix preservation check (`tests/fuzz/fuzz_http.c:186`, `SIGABRT`, exit `-6`) |

The code was restored exactly afterwards: yes (real working tree untouched; scratch copies deleted; `source_sha256=a5aa7935abd4...` and `evidence_sha256=4b12705922b1...` verified bit-identical afterwards).

## Validate it yourself

| Do this | Expected (`DESIGN §12.9`) | Actual (agent's run on exact final frozen tree) |
|---|---|---|
| `bash tests/validate/step-29.sh` | Stripped `<= 512 KiB`, zlib-only, 0 leaked fault/fuzz symbols · `verify` catches 100% of `.gpt2` single-bit flips & runs in O(1) RAM (`<= 8 MiB`) on T-Drive · 5-target fuzz corpus replay & Nth-fault sweep clean · `1,000/1,000` interrupted builds clean · kernel profile gate recorded · `>= 24` CPU-hr soak with 0 crashes/hangs/mismatches | `374,000 B` (zlib-only, 0 leaked symbols, positive control verified); Step 12 `render.c` (`49801b2`) OK; `unit 96/96` exhaustive bit-flips PASS; T-Drive `.gpt2` `max RSS=3,325,952 B` (`3.17 MiB <= 8 MiB`, `1.88 MiB` on Linux `arm64`); `fuzz-replay 341/341`; `fault-inject 1,368 sweeps (1,527 faults)`; `1,000/1,000` genuinely interrupted builds clean (+10 `dir_einval`, `pyramid_tiles=11`, `120/120` combos, `ramdisk_enospc=4`); `PROFILE_GATE: for64_pct=1.52 crc_pct=0.17 -> keep_clean_c11`; `26.871` CPU-hours (`1,755,193,911` execs, `6/6` groups, `0` failures) |
| `make check && make sanitize && make tsan` | All unit, fuzz-replay, fault-inject, and E2E suites pass with 0 ASan/UBSan/TSan reports | `unit 96/96`, `fuzz-replay 341/341`, `fault-inject 1,368 sweeps (1,527 faults)`, `e2e 205/205` PASS across default, ASan+UBSan, and TSan |
| `make check-data` | All 9 real datasets match independent oracles | Exit `0`: all 9 real datasets PASS |

Verbatim `bash tests/validate/step-29.sh` output on the exact final frozen tree (`evidence_sha256=4b12705922b1`, `source_sha256=a5aa7935abd4`):

```text
=== step-29: build, stripped size <= 512 KiB, zlib-only deps & zero fault/fuzz symbol leak ===
  ok  stripped binary size: 374000 B (<= 524,288 B), exact zlib-only deps, 0 fault/fuzz symbols (positive control verified)
=== step-29: Step 12 src/render.c cross-build compatibility ===
  ok  working tree links cleanly against Step 12's src/render.c (49801b2)
=== step-29: exhaustive 100% single-bit-flip verify + real T-Drive O(1)-RAM verify (<= 8 MiB) ===
unit        96 passed   0 failed
  ok  T-Drive 10.1M timed .gpt2: ok format=2 points=10064891 bytes=57598720 superblocks=2458 pyramid_tiles=71 time=yes wm_bits=16 wm_chunks=5632 fp=8f75bf109d75002c10d0c3bf63c36c07 checksums=verified (max RSS=3325952 B <= 8 MiB)
  ok  T-Drive 10.1M v1 .gpt: ok format=1 points=10064891 bytes=80519384 order=sorted stats=exact checksums=none
=== step-29: 5-target fuzz corpus replay + SQLite-style Nth-fault sweep ===
fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
=== step-29: 1,000-run interrupted-build crash harness ===
  ok  1,000/1,000 genuinely interrupted/failed builds clean (+10 dir_einval compat; pyramid_tiles=11, 120/120 Cartesian combos, clean_err=350, rlimit_efbig=100, sigkill=530 [det_pre=200, det_post=50, async_kill=280, async_term=20, mid_tmp_seen=258, early_ok=94, T_med=17.0ms], ramdisk_enospc=4)
=== step-29: profile-gated FOR-64 / CRC-32 micro-kernel check ===
=== Synthetic FOR-64 micro-kernel (exact-width subblocks verified) ===
bw    keys exact_b   bytes   dec_GB/s   dec_ns/k   val_ns/k    lb_ns/q   crc_GB/s
0     4096  64/64      704       1.32      0.130      0.031       10.4      20.67
1     4096  64/64     1216       0.16      1.861      1.786       48.1      25.05
7     4096  64/64     4288       0.77      1.354      1.356       43.0      33.80
8     4096  64/64     4736       0.87      1.332      1.327       41.6      34.87
12    4096  64/64     6784       1.28      1.299      1.322       49.2      17.57
16    4096  64/64     8768       1.64      1.303      1.255       40.8      37.59
20    4096  64/64    10816       2.07      1.275      1.265       41.0      37.94
24    4096  64/64    12800       2.46      1.270      1.284       41.0      38.19
32    4096  64/64    16832       3.31      1.241      1.235       40.1      38.76
40    4096  64/64    20864       4.04      1.260      1.288       44.0      36.22
56    4096  64/64    28928       5.52      1.280      1.303       40.5      40.89
57    4096  64/64    29440       5.48      1.311      1.314       39.5      41.48
63      64   1/1       508       4.84      1.641      1.726       26.4      18.71
64      64   1/1       515       6.49      1.241      1.238       22.8      18.73

=== Real dataset: data/build/tdrive-timed.gpt2 (10064891 pts, 2458 superblocks, 31.21 MiB SB, 54.93 MiB total CRC'd) ===
for64_decode_super: 13.36 ms (2.45 GB/s comp, 1.33 ns/key, 1.5% of verify)
zlib crc32 (all):   1.52 ms (37.91 GB/s, 0.2% of verify)
full verify_buf:    880.60 ms (includes 25-zoom stats + lockstep pyramid + WM)
PROFILE_GATE: for64_pct=1.52 crc_pct=0.17 threshold_pct=10.00 decision=keep_clean_c11
=== step-29: >= 24.0 real CPU-hour libFuzzer soak evidence (bound to current src+fuzz+www SHA-256) ===
  ok  libFuzzer soak verified on exact frozen evidence 4b12705922b1 (src a5aa7935abd4): 26.871 CPU-hours (96736.6 CPU-s >= 86,400), 1,755,193,911 execs, 6/6 target groups, 0 crashes/hangs/mismatches
STEP 29 VALIDATION PASSED
```

Final frozen libFuzzer soak breakdown (`build/fuzz/soak_logs/soak_summary.json`, `wall_sec=8141.4`, `total_cpu_sec=96,736.62` = `26.871` CPU-hours, `0` failures):

| Target group | Workers | Measured CPU-s | Executions | Max cov / ft | Merged corpus (`tests/fuzz/corpus/`) |
|---|---:|---:|---:|---:|---|
| `gpt2` | 3 | 24,186.3 | 33,670,227 | 2,037 / 6,826 | 68 files (`853.2 KiB`, retained `cov=1695 ft=4030`) |
| `gpt2_small` (`256 B` caps) | 2 | 16,124.7 | 22,804,721 | 2,038 / 6,849 | *(merged into `gpt2`; retained `cov=1693 ft=4028`)* |
| `wm` | 3 | 24,182.1 | 296,966,746 | 829 / 3,012 | 69 files (`41.1 KiB`, retained `cov=771 ft=1994`) |
| `for64` | 1 | 8,064.8 | 196,640,068 | 246 / 971 | 67 files (`60.7 KiB`, retained `cov=210 ft=740`) |
| `http` | 2 | 16,128.8 | 1,092,897,580 | 674 / 2,008 | 69 files (`49.0 KiB`, retained `cov=419 ft=939`) |
| `import` | 1 | 8,050.0 | 112,214,569 | 432 / 2,895 | 68 files (`190.7 KiB`, retained `cov=403 ft=1398`) |
| **Total** | **12** | **96,736.6** (`26.871 h`) | **1,755,193,911** | — | **341 files (`1,194.7 KiB`)** |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-approval commit (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (orchestrator + builder) | Designed & implemented `src/verify.[ch]`, `src/sys.h`, `gpstiles verify`, 5 CRC-repairing libFuzzer targets + `gpt2_small`, `tools/fuzz.sh`, SQLite-style fault injector & `1,368`-sweep suite, 1,000-run crash harness, `bench_kernels.c`, and `step-29.sh`; caught & fixed 4 real production bugs; resolved all R1 & R2 findings across all 4 review models; ran the frozen `26.871` CPU-hour soak, full macOS + Linux (`arm64`/`amd64`) + `make check-data` (9 datasets) + 5 isolated scratch proofs |
| Codex CLI (`tools/review.sh 29`) | Read-only R1 (`3H/10M/4L`) & R2 (`4H/10M/4L`) audits; caught **Real Bug #3** (untimed premature-EOF overwrite), zero-valid-WM replay corpus bug, `dir_einval` counting, `ctime`+rename-swap `verify` TOCTOU, v1 `[0,2,15]->[0,3,15]` scope honesty, fresh-thread render & timed-area TLS alloc sweeps, `fwrite=` vs `write=` final-flush gap, exact `(x,y)` export hash, full-section CRC denominator, `fuzz_gpt2.c:519` flags offset, and `bench_kernels` `O_NONBLOCK` |
| Claude Opus 5.5 | Design review + read-only R1 (`3H/12M/11L`) & R2 (`0H/4M/14L`) audits; caught missing pyramid fault/crash coverage (which uncovered **Real Bug #2**), Phase A modulo aliasing, `evidence_sha256` coverage of fuzzers/flags/`www`, `FI_THREAD` CPU-count dependency, RAM-disk `--tmp` split, concurrent `verify` mutation tests, `Makefile:244` `.d` path, `catches:` lines, `-O0` `nm` pattern, and `-U_FORTIFY_SOURCE` |
| Gemini Pro | Read-only R1 (`3H/7M/10L`) & R2 (`0H/3M/9L`) audits; caught `FI_TMPFILE` vacuity, `FI_ACT_SHORT` on `nmemb==1`, Mach-O `_` `nm` prefix, `ctime` TOCTOU, partial-time `fuzz_gpt2` oracle, `server_headers_match_etag(NULL, 0)`, `fuzz_gpt2.c:519` offset, `fwrite=` vs `write=`, and `run_merge` 64 KiB cap / coverage retention |
| Gemini Helium (XHigh) | Read-only R1 (`4H/6M/3L`) & R2 (`0H/2M/1L`) audits; caught `fuzz_wm` recomputing `wm_crc` inside harness instead of mutator, `gpt2_small` merge blind spot, `open()` `EINTR` retry, strict `GPSTILES_FAULT` fail-closed parsing, `fuzz_gpt2.c:519` offset (`R2-M1`), and `src/verify.c:1809` dead `vr_set_err` without resetting `r->status` (`R2-M2`) |

## Decisions
- **D1 (`gpstiles verify` CLI contract & v1 vs v2 bit-flip scope):** Propose adding `verify FILE.gpt|.gpt2` to `docs/DESIGN.md §9.1` and explicitly scoping the "100% single-bit-flip detection" guarantee in `docs/DESIGN.md §12.9` to v2 `.gpt2` (where every byte is CRC-32 covered or structurally constrained). Format-1 `.gpt` files have no checksums on disk, so `gpstiles verify` checks header, sorted order, exact stats, and Step 11 legacy-1% view-box (`view=legacy-1pct`) while honestly reporting `checksums=none` (unit-tested `[0,2,15]->[0,3,15]` boundary). Document `fp=<32hex>` dataset-swap fingerprint and note that swapping two equal-key `(x,y)` WM entries preserves all spatial+time queries identically and is unconstrained by the `.gpt2` wire format.
- **D2 (Explicit `src/sys.h` fault seam & production `server_head_decide()`):** Rejected `LD_PRELOAD`/macro interposition (fragile on macOS SIP/Mach-O and prone to silently missing static helpers) in favor of `src/sys.h` zero-overhead `static inline` pass-throughs (`objdump -dr` verified direct `_pread`/`_malloc`/`_calloc`; `-DGPSTILES_FAULT_INJECT` strictly confined to `build/*/tests/{fault_unit,gpstiles-fi}`). Exposed `enum server_http_method`, `server_head_decide()`, and `server_headers_match_etag()` in `src/server.h` so `fuzz_http` exercises the exact production reactor framing rather than a shadow parser.
- **D3 (Profile-gated FOR-64 / CRC-32 micro-kernel decision):** Measured full-section CPU share on 10.1M T-Drive `.gpt2` (`54.93 MiB` total CRC'd): `for64_decode_super` is `1.52%` (`13.36 ms`, `1.33 ns/key`) and `zlib crc32` is `0.17%` (`1.52 ms`, `37.91 GB/s`) of `880.60 ms` `verify_buf` on macOS `arm64` (`2.76%` / `1.34%` on Linux `arm64`), well below the `10%` threshold (and warm HTTP queries bypass both via cache). Decision: **keep clean C11** (`src/for64.c` & zlib `crc32` unchanged — no architecture-specific SIMD assembly).
- **D4 (Minimized fuzz corpus & CI integration):** Commit the 341-file (`1.19 MiB`) minimized corpus under `tests/fuzz/corpus/**` (marked binary `-text -diff` in `.gitattributes`), replayed with anti-vacuity checks in `make check`/`sanitize`/`tsan`. In `.github/workflows/linux.yml`, enforce Linux Clang ASan+UBSan+LSan (`--leak-canary` + `fault_unit` + `fuzz_replay`) and a required 5s/target libFuzzer smoke run with `detect_leaks=1` (failing closed if libFuzzer runtime is missing).

## Not verified
- **True power-loss / disk write-cache durability:** `gpstiles build` uses POSIX `fsync()` on temp file + parent directory (not macOS `F_FULLFSYNC` or a `dm-flakey`/QEMU power-cut test); crash recovery is verified against `SIGKILL`/`SIGTERM`, `ENOSPC` (physical macOS RAM disk), `RLIMIT_FSIZE`, and injected `fsync`/`write`/`rename` errors.
- **Sub-tick same-`ctime` in-place mutation during `verify`:** If an adversarial writer modifies an already-scanned byte and restores `mtime` within the same OS coarse `ctime` tick (`~4 ms` on Linux), `fstat` timestamps cannot distinguish the write (kernel granularity limit).
- **LeakSanitizer (`detect_leaks=1`) during the 26.871 CPU-hour macOS soak:** LSan is unsupported on Apple Silicon macOS, so the 26.871 CPU-hour macOS soak ran with `detect_leaks=0`. Leak-freedom on hostile inputs and every injected error path was verified on Linux `arm64` and `amd64` under Clang ASan+UBSan+LSan (`detect_leaks=1`, `--leak-canary` verified failing) across `unit 96/96`, `fault_unit` (`1,368` sweeps), `fuzz_replay` (`341` inputs), and 5s/target Linux libFuzzer smoke (`detect_leaks=1`, 0 leaks).
- **Equal-key Wavelet Matrix tie ordering:** Two points with identical `(x, y)` Morton codes have no canonical tie order in `.gpt2`; swapping their WM buckets changes no spatial or time query result and is intentionally accepted by `verify`.
- **CI scope & deferred environments:** GitHub Actions runs 5s/target libFuzzer smoke + `fuzz_replay` + `fault_unit` + `test_step29.py` rather than the 24+ CPU-hour soak or full 1,000-run crash harness. Optional Docker head-to-head benchmark JSONs in `step-26.sh`/`step-27.sh`, native Linux `strace` 0-pread proof (host=Darwin), and bare-metal Linux NVMe benchmarking are deferred to the final stage per approved roadmap.

## Next
- Developer reviews `docs/steps/step-29.md` and Decisions D1–D4.
- After approval: commit `step 29: adversarial verification (verify, fuzz, fault/crash)`, run `GPSTILES_PORT=8090 make deploy`, update `docs/DESIGN.md` & `docs/TESTING.md` per approved Decisions D1–D4, mark Step 29 `approved`, then begin **Step 30** (multi-dataset operations, reproducible public benchmark suite, and final release readiness).

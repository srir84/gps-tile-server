# Step 24: Reconcile history, cross-platform CI + TSan, x86 `popcnt` dispatch & timed `make demo`

## Summary

| | |
|---|---|
| **Built** | Reconciled `origin/main` assets (`.gitattributes`, README badges & code links), pure-C11 2M timed synthetic flights demo (`tools/demo_gen.c`, `make demo-build` / `make demo`), `make tsan` + concurrency stress tests + sanitizer `log_path` gate, x86-64 runtime `popcnt` dispatch in `src/wm.c`, `gpstiles --version`, non-blocking structured HTTP 5xx / mid-stream abort stderr logging with `gpt2`/`wm` detail, `/api/datasets` `"format"` field + UI `.gpt2` badge fix, README pyramid accuracy fix, and 4-job cross-platform GitHub Actions CI |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-17 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 24` Rounds 1 & 2) · Claude Opus 5.5 & Claude Fable 5.2 (Stage 7 council & adversarial review Rounds 1 & 2) · Gemini 4 Neon High (Stage 7 Chief Judge) |

## Design
- Recorded the approved Stage 7 roadmap (Steps 24–30, `v2.0` wire-format lock, zlib-only runtime dependency, `≤ 512 KiB` stripped binary) in `docs/DESIGN.md` (§9.1, §9.2, §12.9) and `docs/TESTING.md` (§9, §11).
- Reconciled `origin/main` (`1f11545`) additions locally (`.gitattributes` byte-identical, README badges & updated code anchors, superseding untimed Python `tools/demo_sample.py` with the 2M timed C generator `tools/demo_gen.c`). **Post-approval merge procedure:** after developer approval, commit as a true 2-parent merge preserving tag `v1.0.0` (`28b5fc0`) so pushing to `origin/main` fast-forwards cleanly without rewriting history:
  ```bash
  git merge -s ours --no-commit origin/main
  git add -A
  git commit -m "step 24: reconcile history, cross-platform CI + TSan, x86 popcnt & timed make demo"
  git rev-list --parents -n 1 HEAD   # verify two parents: 28b5fc0 and 1f11545
  ```
- Added pure-C11 `tools/demo_gen.c` (56 great-circle corridors, diurnal solar daylight wave, deterministic SplitMix64 PRNG, post-rounding `(0,0)` guard) piped through real `import --time-col` → timed `.gpt2` `build` → `serve` via `make demo-build` / `make demo` (`1.49 s` on M3 Max).
- Added `make tsan` (`-O2 -g -fsanitize=thread -fno-omit-frame-pointer`), sanitizer `log_path` failure gates on both `make sanitize` and `make tsan`, and shared-fd / pyramid-enabled / corrupt-dataset concurrency stress tests in `tests/unit/test_wm.c`.
- Added x86-64 runtime `popcnt` dispatch in `src/wm.c` using double-checked `pthread_once` + `_Atomic int` fast path and `__attribute__((target("popcnt")))` on `popcount64_hw`, `line_popcount7_hw`, and `rank1_in_line_hw` (zero `__popcountdi2` libgcc calls on x86-64 while keeping baseline x86-64 portability).
- Added `gpstiles --version` / `version` driven by a generated `$(B)/gen/version.h` validated in pure GNU Make 3.81 (`^[0-9A-Za-z._+-]{1,64}$`, dry-run safe, zero shell interpolation of untrusted metadata).
- Added bounded non-blocking structured stderr logging (`LOG_QUEUE_CAP=64`, `LOG_LINE_MAX=640`, dedicated `log_worker_main` thread with `EINTR`/`EAGAIN` `poll()` resume, UTC timestamps, pure printable-ASCII sanitization) surfacing thread-local `gpt2`/`wm` failure context (in `src/tilefile.c`, preserving Step 13 cross-build compatibility) on all HTTP 5xx responses and `status=200 reason="stream_aborted"` mid-stream CSV export aborts.
- Added `"format": 1|2` to `/api/datasets` and `/api/datasets/{id}`, fixed `www/app.js` to show `.gpt2` for v2 datasets, corrected `README.md` pyramid disclosure (`279.6 MiB` across zooms `0–24` for tiles at or above the pyramid threshold), and expanded `.github/workflows/linux.yml` to 4 cross-platform jobs (Linux x86-64 GCC & Clang with Chrome, Linux arm64 Clang, macOS arm64 Clang).

## Files changed

| File | Change | Why |
|---|---|---|
| `.gitattributes` | added | Reconciled verbatim from `origin/main` (`bc362ef`) for GitHub Linguist language stats |
| `.github/workflows/linux.yml` | changed | 4-job cross-platform CI (`check`, `sanitize`, `tsan` with `setarch -R` on Linux, x86-64 `popcnt` + `nm -u` check, timed 2M demo + `awk`/PNG oracle) |
| `AGENTS.md` | changed | Documented `make tsan`, `make demo-build`, and `make demo` in Commands table |
| `Makefile` | changed | Pure-Make `GPSTILES_VERSION` validation (`1.1.0-dev`), dry-run-safe `$(B)/gen/version.h`, `sanitize` & `tsan` `log_path` gates, `demo-gen`, `demo-build`, `demo` |
| `README.md` | changed | Reconciled badges/anchors, accurate dense-pyramid range (`279.6 MiB`, zooms `0–24`, at or above threshold), `make demo` quick start, `--version`, `"format"`, `make tsan` |
| `docs/DESIGN.md` | changed | Recorded Stage 7 roadmap (§12.9 Steps 24–30), `--version`, `"format"`, structured stderr log format (§9.2), and cross-platform CI notes |
| `docs/TESTING.md` | changed | Recorded Stage 7 test plan (§9 rows 24–30) and approved TSan/libFuzzer/CI decisions (§11) |
| `docs/steps/README.md` | changed | Indexed Stage 7 Step 24 report |
| `docs/steps/step-24.md` | added | Step 24 report |
| `src/area.c` | changed | Recorded thread-local `area` OOM errors for HTTP 500 diagnostics |
| `src/gpt2.c` | changed | Recorded `gpt2` read/EOF/corrupt/OOM/cursor errors via `tilefile_record_error`, including inline and worker `quad_job` error/detail propagation |
| `src/main.c` | changed | Added `--version` / `version` command using generated `version.h` |
| `src/server.c` | changed | Bounded 64-slot non-blocking stderr log queue + dedicated logger thread, UTC timestamps, pure-ASCII sanitization, `status=200 reason="stream_aborted"`, `"format"` in `/api/datasets` JSON |
| `src/tilefile.c` | changed | `_Thread_local` forensic error recorder/getter with pure-ASCII sanitization; GCC 13 `_FORTIFY_SOURCE=3` bounds-safe `pread` loops |
| `src/tilefile.h` | changed | Declared `tilefile_clear_error`, `tilefile_record_error`, `tilefile_last_error` |
| `src/wm.c` | changed | Double-checked `pthread_once` x86-64 `popcnt` dispatch (`rank1_in_line_hw`, `line_popcount7_hw`, `popcount64_hw`), `wm_set_sw_popcnt_for_test`, `wm_set_err_at` with exact level/offset detail, cursor OOM recording, GCC 13 `-Wsign-conversion` fixes |
| `src/wm.h` | changed | Declared `wm_popcount64_sw`, `wm_popcount64`, `wm_has_hw_popcnt`, `wm_set_sw_popcnt_for_test` |
| `tools/demo_gen.c` | added | Pure-C11 deterministic 2M timed synthetic global flights CSV generator (56 corridors, diurnal solar wave) |
| `tools/release.sh` | changed | Verified packaged `--version` output and checked binary for `__tsan` symbols alongside `__asan`/`__ubsan` |
| `www/app.js` | changed | Display `.gpt2` badge when `dataset.format === 2` (else `.gpt`) |
| `tests/unit/test_build.c` | changed | Hoisted `geo_tile_of` out of inner loop in `header_stats_match_slow_counts` (1,500× speedup under sanitizers) |
| `tests/unit/test_wm.c` | changed | Added first-use concurrent `wm_popcount_dispatch_matches_scalar_swar` (HW + SW fallback + `/proc/cpuinfo` + error sanitization), shared-fd pyramid-enabled + corrupt-WM `concurrent_shared_gpt2_and_wm_readers_are_race_free`, and `quad_job` concurrency + worker error propagation checks |
| `tests/e2e/test_build.py` | changed | Explicit `SKIPPED` for `RLIMIT_FSIZE < 512 KiB` only on Linux TSan (LLVM TSan v3 `/tmp/tsan.rodata` startup limitation) |
| `tests/e2e/test_fast_server.py` | changed | Detect `/tsan/` / `TSAN_OPTIONS` in `IS_SAN` with `SCALE = 5.0` under TSan |
| `tests/e2e/test_render.py` | changed | Split `RLIMIT_FSIZE` sub-test so non-rlimit checks still run on Linux TSan and `RLIMIT_FSIZE` explicitly skips only on Linux TSan |
| `tests/e2e/test_review_script.py` | changed | Updated step-row extraction assertions for Stage 7 steps `24..30` |
| `tests/e2e/test_server.py` | changed | Keep RSS growth check under ASan/UBSan, skip RSS growth only under TSan, skip macOS `/usr/bin/leaks` under ASan and TSan |
| `tests/e2e/test_step24.py` | added | End-to-end tests for `--version` + Makefile injection/dry-run safety, 5xx/truncation/mid-stream-abort/503/worker-reuse/stalled-blocking-stderr logging, `/api/datasets` `"format"`, Chrome `.gpt2` badge, and deterministic timed `demo-gen` pipeline |
| `tests/e2e/test_time.py` | changed | Raised `bench --t0 --t1` subprocess timeout to `240 s` for TSan runs |
| `tests/validate/step-22.sh` | changed | Updated stderr check from empty file to exact expected Step 24 structured 500 + 503 log lines |
| `tests/validate/step-24.sh` | added | Automated Step 24 validator (`--version`, README/DESIGN/TESTING checks, `make tsan`, 2M `make demo-build` + 2-window `awk`/PNG/Chrome oracle, Linux `amd64` Docker GCC/Clang `popcnt` disassembly + `nm -u` + unit tests) |

Review the full change, new files included: `.review/step-24/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `wm_popcount_dispatch_matches_scalar_swar` (`tests/unit/test_wm.c`) | 8 synchronized workers on first call, edge/bit patterns, `/proc/cpuinfo` `wm_has_hw_popcnt() == 1` on x86-64 Linux, SW fallback WM query via `wm_set_sw_popcnt_for_test(1)`, and `tilefile_record_error` ASCII sanitization | Broken x86-64 `popcnt` dispatch, wrong SWAR bitmask, untested software fallback, unsafe error sanitization, or first-use `pthread_once` data race |
| `concurrent_shared_gpt2_and_wm_readers_are_race_free` (`tests/unit/test_wm.c`) | 8 threads sharing real `tilefile_open()` fds on a `pyr_thresh=4096` timed `.gpt2` (`≥ 5` pyramid tiles, exact z0/z1/box counts) + post-open-corrupted `.gpt2` checking `_Thread_local` error isolation | Data races on `sb_verified`/`pidx_verified` atomic bitsets over shared `pread` fds, zoom-1 count mismatch, cursor aliasing, or thread-local error races under TSan |
| `timed_gpt2_render_area_and_export_match_brute_force_oracle` (`tests/unit/test_wm.c`) | Added 2 concurrent callers competing for `g_time_extra_threads` on `1M+` points + quadrant-2 chunk-20 corruption verifying worker error & `"wm:"` detail propagation | Concurrent quadrant thread-claim races or lost worker error detail |
| `test_cli_version_flag` (`tests/e2e/test_step24.py`) | `--version`, `version`, extra-arg exit 2, `help`, Makefile rejection of unsafe `GPSTILES_VERSION`, and `make -n` dry-run non-destruction | Missing `--version`, unsafe shell/Make interpolation of `GPSTILES_VERSION`, or dry run deleting the binary |
| `test_http_5xx_structured_stderr_logging` (`tests/e2e/test_step24.py`) | Corrupt-all-SB tile/export 500, corrupt WM count 500, post-open truncated SB & WM 500s, mid-stream CSV abort (`status=200 reason="stream_aborted"`), 2 consecutive 503s, 16 alternating worker-reuse 500s, exact line counts, and blocking full-stderr-pipe reactor non-blocking proof + post-drain delivery | Silent 5xx responses, lost `gpt2`/`wm` read/EOF detail, wrong status on mid-stream abort, stale thread-local error leak, duplicate lines, or reactor deadlock on stalled stderr |
| `test_dataset_format_json` & `test_ui_gpt2_badge_in_chrome` (`tests/e2e/test_step24.py`) | `/api/datasets` & `/api/datasets/{id}` `"format": 1\|2`; headless Chrome `.gpt2` vs `.gpt` badge on load & switch (explicitly `SKIPPED` when Chrome absent) | Missing `"format"` JSON field or UI mislabeling `.gpt2` as `.gpt` |
| `test_demo_gen_deterministic_and_timed_smoke` (`tests/e2e/test_step24.py`) | Repeat-run byte determinism, coordinate/time bounds, diurnal Asia > Americas wave at 06–09 UTC, zero skipped import rows, and exact timed count + `X-Points` + decoded PNG vs independent Python scan | Non-deterministic demo generator, dropped coordinates, broken diurnal wave, or unfiltered timed demo tile |

```text
# macOS arm64 (Apple clang) — final run after all Round 2 fixes:
# make check:
unit        67 passed   0 failed
e2e        188 passed   0 failed
ALL PASSED (build)

# make sanitize (ASan + UBSan + log_path gate, 0 reports in build/san/logs):
unit        67 passed   0 failed
e2e        188 passed   0 failed
ALL PASSED (build/san)

# make tsan (ThreadSanitizer + log_path gate, 0 reports in build/tsan/logs):
unit        67 passed   0 failed
e2e        188 passed   0 failed
ALL PASSED (build/tsan)

# make release-test + make deploy-test + stripped binary size:
release: smoke test green on the unpacked package (http://127.0.0.1:60039)
release: test package /Users/srirondla/c-projects/gps-tile-server/build/release-test/gpstiles-test-macos-arm64.tar.gz (no tag, nothing in dist/)
DEPLOY-TEST PASSED
stripped_bytes=405720

# Linux arm64 Clang 18 (non-root Docker simulating ubuntu-24.04-arm):
make CC=clang check    -> unit 67 passed 0 failed, e2e 172 passed 0 failed 15 skipped, ALL PASSED (build)
make CC=clang sanitize -> unit 67 passed 0 failed, e2e 172 passed 0 failed 15 skipped, ALL PASSED (build/san)
make CC=clang tsan     -> unit 67 passed 0 failed, e2e 171 passed 0 failed 17 skipped, ALL PASSED (build/tsan)

# Linux x86-64 GCC 13 & Clang 18 (Docker):
amd64 gcc:   rank1_in_line_hw=2 popcnt (calls=1), line_popcount7_hw=1 popcnt, 0 __popcountdi2, unit 67 passed 0 failed (+ ASan/UBSan 67 passed + TSan compile OK)
amd64 clang: rank1_in_line_hw=6 popcnt (calls=4), line_popcount7_hw=7 popcnt, 0 __popcountdi2, unit 67 passed 0 failed (+ ASan/UBSan 67 passed + TSan compile OK)

# make check-data (all 9 real datasets on macOS; run immediately prior to final logger/test polish):
check-data: T-Drive (10,064,891 pts), GeoLife (24,876,977 pts), USGS (4,770,607 pts), Porto (83,409,386 pts),
            AIS (25,428,880 3-day multi-run), OSM GPX samples, OpenSky (2,133,292 / 2,637,674),
            GBIF (287,451,215 metadata + 500k rows), NYC (668,475,278 pts = DuckDB) — ALL PASSED
```

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | #1 High (`src/server.c:784`) Synchronous stderr write on reactor can stall HTTP traffic | Fixed: moved stderr writes to bounded 64-slot non-blocking `log_queue` + dedicated `log_worker_main` thread with `EINTR`/`EAGAIN` retry; verified with blocking full-pipe test |
| 1 | #2 Medium (`src/gpt2.c:1137`, `src/wm.c:1436,1375`) File read/EOF failures bypassed detail recorder | Fixed: routed `gpt2_read_source`, `wm_read_src`, and `read_verified_lines` through `tilefile_record_error` / `wm_set_err_at` with distinct messages; added post-open truncation e2e tests |
| 1 | #3 Medium (`src/server.c:847`) Interrupted CSV export logged `status=500` after `200 OK` | Fixed: logs `status=200 reason="stream_aborted"` with underlying `gpt2`/`wm` detail; verified in `test_step24.py` |
| 1 | #4 Medium (`Makefile:16,37`) `GPSTILES_VERSION` interpolated as shell syntax | Fixed: pure GNU Make 3.81 allowlist validation on `$(value GPSTILES_VERSION)` before writing `$(B)/gen/version.h`; tested against shell/Make injection |
| 1 | #5 Medium (`tests/unit/test_wm.c:1417,1449`) TSan stress fixture skipped `pidx_verified` and shared fd | Fixed: `pyr_thresh=4096`, asserts `tilefile_pyramid_tiles(&tf) >= 5`, opens real files via `tilefile_open()` |
| 1 | #6 Medium (`tests/unit/test_wm.c:1363,1467`) Thread tests could outlive stack args on failed `CHECK` | Fixed: tracks `started`, releases `go`, joins all started threads before any `CHECK` |
| 1 | #7 Medium (`tests/validate/step-24.sh:109`, `.github/workflows/linux.yml:63`) Whole-object grep + `objdump -d` missed hot loop & unresolved `__popcountdi2` | Fixed (R1+R2): `objdump -dr` + `awk` checks `popcnt` inside `rank1_in_line_hw` and `line_popcount7_hw` (tolerant of `.isra` suffixes), checks `(call\|jmp)` to `rank1_in_line_hw`, checks `nm -u` for 0 `__popcountdi2`, and unit test verifies `wm_has_hw_popcnt()==1` vs `/proc/cpuinfo` + SW fallback |
| 1 | #8 Medium (`tests/validate/step-24.sh:72`, `.github/workflows/linux.yml:100`) Demo smoke accepted unfiltered tile | Fixed: shared 2-window `awk` oracle checks `/count`, tile `X-Points`, distinct PNGs across disjoint 3h windows, and decoded lit hub & empty ocean pixels |
| 1 | #9 Low (`tests/unit/test_wm.c:1350`) Popcount race test started after serial init | Fixed: placed first in `wm_cases[]` and starts 8 workers before any serial `wm_popcount64` call |
| 1 | #10 Low (`tests/e2e/test_step24.py:185`) Logging test didn't enforce 1 line/response or test control-char sanitization | Fixed: exact per-response counts + `tilefile_record_error` control-char/quote/non-ASCII unit test |
| 1 | #11 Low (`tests/e2e/test_step24.py:214`) Chrome badge check counted passed when Chrome missing | Fixed: split into `test_ui_gpt2_badge_in_chrome()` returning `"SKIPPED: Google Chrome not found"` |
| 1 | #12 Low (`README.md:74`) Wrong OSM pyramid zoom range | Fixed: updated to measured `279.6 MiB` across zooms `0–24` |
| 2 | #1 High (`tests/validate/step-22.sh:288`) Asserted empty stderr after deliberate 500 & 503 | Fixed: updated `step-22.sh` to assert the exact 2 expected Step 24 structured lines (500 + 503) and zero unexpected output; re-ran `step-22.sh` green |
| 2 | #2 Medium (`src/server.c:867`) Two 503s in same second logged only 1 line | Fixed: removed lossy pre-queue 503 drop; every 503 enqueues cleanly while queue has capacity; tested 2 consecutive 503s → 2 lines |
| 2 | #3 Medium (`src/server.c:811`) Non-blocking stderr `EAGAIN` abandoned accepted line | Fixed: `write_stderr_all` polls `POLLOUT` (checking `q->stop`) and resumes from saved offset |
| 2 | #4 Medium (`tests/e2e/test_step24.py:302,318`) Stalled-stderr test left pipe non-blocking & didn't trigger reactor 503 | Fixed: restores `os.set_blocking(w_fd, True)` after filling, triggers reactor 503 + worker 500s, verifies healthy requests succeed fast + post-drain delivery; verified by Break 5 |
| 2 | #5 Medium (`Makefile:51`) `make -n GPSTILES_VERSION=...` deleted `build/gpstiles` | Fixed: `_DRY_RUN` guard skips stamp writes/deletes on `-n` (including nested `MAKEFLAGS`); verified by regression test |
| 2 | #6 Medium (`tests/e2e/test_server.py:329`) Skipped RSS growth check under ASan/UBSan | Fixed: keeps 16 MB RSS growth check under normal and ASan/UBSan, skips RSS growth only under TSan, skips `/usr/bin/leaks` under ASan and TSan |
| 2 | #7 Medium (`tests/validate/step-24.sh:133`) Required local `gpstiles-ci-amd64` tag | Fixed: falls back to digest-pinned `ubuntu@sha256:2cdbdced2e493da98397988c0b9d4da21e8d4e4294a9bda51ee17d2df95e246a` (never retags local `ubuntu:24.04`) |
| 2 | #8 Medium (`.github/workflows/linux.yml:83,117`) Timer included `awk` oracle | Fixed: stops timer immediately after `make demo-build` with `<= 10 s` Mac / `<= 60 s` Linux budget |
| 2 | #9 Low (`src/gpt2.c:1713`, `src/render.c:63`) Unfiltered tile OOM in `gpt2_cursor_new` lacked detail | Fixed: recorded OOM in both `gpt2_cursor_new` and `wm_cursor_new` |
| 2 | #10 Low (`tests/e2e/test_step24.py:62`) Shared `seek(0)` on child stderr fd | Fixed: writes to named file and reads via separate fd |
| 2 | #11 Low (`README.md:53-54`) Stale `wm_range_count_many`/`server_run` line anchors | Fixed: updated to exact lines `src/wm.c#L1637` and `src/server.c#L1976` |
| 2 | #12 Low (`README.md:74`) Pyramid threshold boundary wording | Fixed: updated to "at or above the pyramid threshold" and "partial time-window tiles" |

Left for the developer to decide: none

## Review (Claude skeptic, separate agent — Opus 5.5 & Fable 5.2)

| Round | Finding (severity) | What happened |
|---|---|---|
| 1 (Opus) | M1–M3, L1–L10 (`wm_read_src` detail, server sanitizer `log_path` check, `leaks`/RSS under TSan, `wm_has_hw_popcnt`, `pthread_once`, `gpt2_fail_err`, 503 blocking, Step 13 cross-build, `SO_RCVBUF` before `connect`, corrupt all superblocks, `1.1.0-dev`, dynamic unit count, comment accuracy) | Fixed all 13 (Step 13 working-tree cross-build verified in `/tmp` scratch copy and noted under "Not verified") |
| 1 (Fable) | H1, M1–M7, L1–L18 (read/EOF detail, OOM sites, reactor log stall, `nm -u __popcountdi2`, first-use popcnt race, `quad_job` error propagation, shared-fd concurrency test, 2-parent merge procedure, `exitcode=66`, mid-stream abort status, stale error test, ASCII ≥0x80, UTC timestamp, `demo_gen` RNG order & `(0,0)` after rounding, `release.sh __tsan`, doc sync, SW fallback test hook) | Fixed H1, M1 (except remaining generic WM structural sites, see R2), M2 (queue + non-blocking; `deploy.sh` log rotation deferred), M3–M6, L1–L18; M7 documented as post-approval 2-parent merge |
| 2 (Opus) | M1 (stalled-stderr `os.set_blocking(w_fd, True)`), M2 (`test_fast_server.py` TSan `SCALE`), L1 (`awk` for `.isra` suffixes), L2 (suppressed-503 count), L3 (SIGTERM drain), L4 (16 alternating worker-reuse 500s), L5 (`deploy.sh` rotation), L6 (remaining WM structural `wm_set_err` locations), L7 (fill step-24.md) | Fixed M1, M2, L1, L2, L4, L7. Answered L3/L5/L6: SIGTERM graceful drain and `deploy.sh` log rotation deferred to avoid altering existing `serve` signal/deploy contracts in Step 24; remaining ~40 internal `wm_set_err` structural sites still log `wm: corrupt wavelet-matrix chunk` while `read_verified_lines` & `wm_read_src` report exact byte/chunk offsets |
| 2 (Fable) | M1 (step-24.md stub), M2 (`test_fast_server.py` TSan `SCALE`), M3 (reproducible x86 Docker image), L1–L14 (`log_path` quoting, CI demo timer, `DESIGN.md` log format docs, merge procedure, etc.) | Fixed M1, M2, M3, L1, L5, L6, L7, L10, L11, L12; answered L2/L3/L4/L8/L9/L13/L14 cleanly (L8: macOS demo-build runs in 1.49 s with 6.7× margin under 10 s; L13: Step 13 cross-build verified on working tree in scratch copy) |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Replaced atomic `bitset_set`/`bitset_test` in `src/gpt2.c` with plain non-atomic load/or | `build/tsan/tests/unit` failed (`rc = -6`, `WARNING: ThreadSanitizer: data race` on `bitset_set` via `quad_par_caller` in `test_wm.c`) |
| 2. Removed `tilefile_record_error(...)` in `src/gpt2.c` `gpt2_read_source` | `test_step24.py::test_http_5xx_structured_stderr_logging` failed (`AssertionError` on `trunc-sb`: logged without `detail="gpt2: truncated read"`) |
| 3. Hardcoded `.gpt` badge in `www/app.js` instead of `dataset.format === 2 ? "gpt2" : "gpt"` | `test_step24.py::test_ui_gpt2_badge_in_chrome` failed (`TimeoutError` waiting for `#file` === `"v2set.gpt2"`) |
| 4. Dropped `__attribute__((target("popcnt")))` from `rank1_in_line_hw` in `src/wm.c` (Linux `amd64` GCC Docker) | `step-24.sh` / CI x86-64 check caught BOTH: `popcnt_in_rank1=0` AND `undef_popcountdi2=1` in `nm -u build/obj/src/wm.o` |
| 5. Replaced async `log_queue` enqueue in `src/server.c` with synchronous `write_stderr_all` on caller thread | `test_step24.py::test_http_5xx_structured_stderr_logging` failed (`TimeoutError: timed out` on full blocking stderr pipe) |

The code was restored exactly afterwards: yes (every mutation ran in an isolated `/tmp/gpstiles-break-*` copy or ephemeral Docker `/tmp` container; real working tree never modified).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `build/gpstiles --version` | `gpstiles 1.1.0-dev` | `gpstiles 1.1.0-dev` |
| `bash tests/validate/step-24.sh` | `STEP 24 VALIDATION PASSED` (`make tsan` 0 races, 2M `demo-build` `≤ 10 s`, 3h count `== awk`, `X-Points` + decoded pixels + Chrome badge OK, Linux `amd64` GCC & Clang `popcnt` + `0 __popcountdi2` + 67/67 unit) | `make tsan` 67/67 unit + 188/188 e2e (0 reports), `demo-build (1.49s): 2,000,000 pts, 3h count=271315 (== awk, X-Points OK, alt3h=269506), pixels (167,109) lit / (0,245) empty, tile=4192 B, chrome badge synthetic-flights.gpt2 OK`, `amd64 gcc: rank1=2 (calls=1), line7=1, 0 __popcountdi2, 67/67`, `amd64 clang: rank1=6 (calls=4), line7=7, 0 __popcountdi2, 67/67`, `STEP 24 VALIDATION PASSED` |
| `bash tests/validate/step-22.sh` | Indexed PNG 34,118 B, 32 tiles under exports, 2 expected structured 500/503 log lines | Passed (`32 concurrent tiles served in 19.2 ms`, `worst p50/p99: 2.8/3.78 ms`) |
| `bash tests/validate/step-23.sh` | `release-test`, disposable `1.0.0`, README cell-for-cell parity, Docker 5-engine smoke | Passed (exact 98-row matrix, `resident_pages==0`, granule pruning, causal export proof, 4 negative regressions) |
| `bash tests/validate/step-13.sh` + working-tree scratch cross-build | Pixel-identical to Step 12 across all datasets + Porto worst p99 `< 50 ms` + Step 12 `render.c` builds on Step 24 tree | Passed (`16 .gpt` files pixel-identical, Porto worst p99 `18.97 ms`; scratch working-tree cross-build `STEP 13 WORKING-TREE CROSS-BUILD OK`) |
| `make demo` (interactive) | Opens `http://127.0.0.1:8080/` with `synthetic-flights.gpt2`, 2,000,000 pts, interactive Time Slider | Verified via `step-24.sh` headless Chrome (`synthetic-flights.gpt2`, `2,000,000`, 0 console/CSP problems) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-commit execution (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity | Orchestrated Stage 7 council, implemented Step 24 code/tests/CI/docs, ran all macOS/Docker verification & 5 scratch bug-catching proofs, resolved Round 1 & Round 2 findings |
| Codex CLI | Independent read-only Stage 7 audit + Step 24 Round 1 (`1H/7M/4L`) & Round 2 (`1H/8M/4L`) adversarial reviews via `tools/review.sh 24` |
| Claude Opus 5.5 | Independent read-only Stage 7 audit + Step 24 Round 1 (`0H/3M/10L`) & Round 2 (`0H/2M/7L`) adversarial reviews |
| Claude Fable 5.2 | Independent read-only Stage 7 audit + Step 24 Round 1 (`1H/7M/18L`) & Round 2 (`0H/3M/14L`) security/concurrency/CI reviews |
| Gemini 4 Neon High | Stage 7 Chief Judge synthesis uniting all 3 council audits into the approved Steps 24–30 plan |

## Decisions
- **User-approved Stage 7 decisions (2026-12-17):** (1) Lock `v2.0` wire format for all of Stage 7; (2) allow opt-in `?max=N` window-aware scaling in Step 28 while keeping default tiles byte-identical to `v1.0.0`; (3) adopt 5 Clang libFuzzer targets in Step 29 with minimized corpus replayed in `make check`; (4) relocate extended benchmark tables to `bench/README.md` in Step 30.
- **Bounded non-blocking logger (64 × 640 B = 40 KiB):** Chosen over synchronous `write(2)` so a stalled stderr pipe can never block the HTTP reactor or API workers; drops are tracked via `dropped=N` only when the queue fills (rejected lossy 1/s 503 pre-drop so two consecutive 503s under healthy stderr both emit diagnostics).
- **Linux arm64 CI compiler = Clang 18:** Ubuntu 24.04 GCC 13 `libasan` on ARM64 Linux 6.12 stalls under default `detect_stack_use_after_return=1`; Clang 18 ARM64 passes normal, default ASan/UBSan, and live Linux TSan cleanly. Linux x86-64 tests both GCC 13 and Clang 18.
- **Explicit Linux TSan skip on `RLIMIT_FSIZE < 512 KiB`:** LLVM TSan v3 on Linux creates `/tmp/tsan.rodata.<pid>` (512 KiB) before `main()`, hitting `SIGBUS` under tiny `RLIMIT_FSIZE`. Those 2 sub-tests report explicit `SKIPPED` only on Linux TSan and still run on macOS `check`/`sanitize`/`tsan` and Linux `check`/`sanitize`.
- **Two-parent merge deferred until approval:** Per `AGENTS.md`, no commit/merge is made before review; upon approval, a 2-parent merge (`git merge -s ours --no-commit origin/main`) reconciles `1f11545` while keeping tag `v1.0.0` (`28b5fc0`) intact.

## Not verified
- **Remote GitHub Actions execution:** `.github/workflows/linux.yml` has not run on GitHub's hosted `ubuntu-24.04`, `ubuntu-24.04-arm`, and `macos-15` runners yet (requires post-approval commit & push). Simulated locally via macOS arm64 + Docker `linux/amd64` (GCC 13 & Clang 18) + non-root Docker `linux/arm64` (Clang 18 `check`, `sanitize`, `tsan`).
- **Linux TSan `RLIMIT_FSIZE` sub-tests:** Explicitly `SKIPPED` on Linux TSan due to LLVM TSan v3's 512 KiB `/tmp/tsan.rodata` startup file (verified on Linux `check` + `sanitize` and macOS `check` + `sanitize` + `tsan`).
- **Chrome UI tests on headless arm64/macOS CI:** Explicitly `SKIPPED` when Chrome is absent (verified locally on macOS Chrome and enabled on Linux x86-64 CI).
- **Cross-libc byte identity of `demo-gen`:** Verified deterministic per platform; cross-compiler/cross-`libm` exact floating-point equality was not compared (each platform checks exact counts and pixels against its own independent `awk` oracle).
- **Post-polish `make check-data` rerun:** All 9 real datasets passed immediately prior to the final Round 2 logger/test/Makefile polish pass (zero changes to import, build, geo, for64, radix, or render math).
- **Post-approval actions:** 2-parent merge commit with `origin/main` (`1f11545`), `make deploy`, and `git push` are intentionally held pending developer approval.

## Next
- After developer approval: commit Step 24 as a 2-parent merge with `origin/main` (`1f11545`) preserving tag `v1.0.0` (`28b5fc0`), run `make deploy`, and proceed to **Step 25: Checked-data CLOCK cache (`--cache-mib`), partial-decode `gpt2_lower_bound`, per-worker cursors, single-pass CLI directory load, and `--explain` counters**.

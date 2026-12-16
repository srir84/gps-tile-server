# Step 20: `.gpt2` out-of-RAM compressed format

## Summary

| | |
|---|---|
| **Built** | Unified `.gpt2` out-of-RAM compressed tile format (`GPSTILE2`, 512-byte CRC-protected header, superblocked `FOR-64` with per-block CRC-32, bottom-up Morton-order sparse dense-tile pyramid, pure `pread()` reader with zero `mmap` and lock-free atomic verification bitsets, parallel in-place adaptive radix sort), keeping v1 `.gpt` 100% readable across CLI, HTTP, and macOS deploy/rollback |
| **Status** | approved (2026-12-16) |
| **Blocked on** | nothing |
| **Date** | 2026-12-16 |
| **Agent(s)** | Antigravity (Orchestrator + Builder) · Pre-build council: Claude Opus 5.5, Gemini 4 Neon High, Codex CLI · Reviewers: Codex CLI (`tools/review.sh 20`, rounds 1–2), Claude Opus 5.5 (skeptic, rounds 1–2), Claude Fable 5.2 (security/spec, round 1), Gemini 4 Neon (Round 1 Judge + Post-Round-2 Sign-Off: `PASS`) |

## In numbers (measured on this Mac: Apple M3 Max, 16 cores, 128 GB, warm cache, final binary)

| Dataset | Points | v1 `.gpt` | v2 `.gpt2` (ratio · B/pt) | Build time (peak RSS) | Pyramid tiles (size) | `bench` z0 / z10 p50·p99 · worst p99 (z0–24) |
|---|---:|---:|---:|---|---:|---|
| **T-Drive** (`step-20.sh`) | 10,064,891 | 76.8 MiB | **33.0 MiB** (`0.429×` · `3.43 B/pt`) | 1-run == 77-run (`--mem 1M` peak **4 MiB** < 17 MiB) | dense + sparse | `0.72/2.83` · `5.65/6.31` · **8.49 ms** (live RSS **4.8 MiB**) |
| **Porto** (1-run) | 83,409,386 | 636.4 MiB | **194.3 MiB** (`0.305×` · `2.44 B/pt`) | **`6.08 s`** (`639.9 MiB`; v1 `--mem 256M`: `5.38 s`, `259 MiB`) | 589 tiles | `0.57/0.63` · `4.41/4.65` · **8.63 ms** |
| **NYC 2009–2010** (`--mem 1G`) | 668,475,278 | 5,100.1 MiB | **1,574.0 MiB** (`0.309×` · `2.47 B/pt`) | **`46.65 s`** (`runs=5`, peak **`1,028.6 MiB`** = `--mem` + 4.6 MiB) | 4,376 tiles (`239.3 MiB`; SB `1,331.4 MiB`, dir `3.11 MiB`, pidx `0.13 MiB`) | `0.78/0.91` · `10.03/10.21` · **12.81 ms** |

## Design
- **Three acyclic modules (`src/for64.{h,c}`, `src/radix.{h,c}`, `src/gpt2.{h,c}`):**
  - `for64`: Canonical superblocked Frame-of-Reference codec (`FOR64_BLOCK=64`, `FOR64_SUPER=4096`, `FOR64_MAX_SUPER_BYTES=32960`). Exact-bounds `get_bits`/`put_bits` (zero guard bytes, zero UB at `bw=0,64`), strict canonical decoder rejecting non-minimal `bw`, non-zero trailing pad bits, out-of-range `rel_offs`, and non-monotonic keys.
  - `radix`: Parallel in-place adaptive American Flag Sort (`radix_sort_u64`, up to 8 POSIX threads, 0 bytes of `O(n)` temp buffer so `--mem` stays exact). Skips constant bytes, peels heavy buckets, keeps 48 KiB scratch on heap (stack frames `≤ 8 KiB` for macOS's 512 KiB pthread stack), masks signals around `pthread_create`, and falls back to `O(1)`-space heapsort on OOM.
  - `gpt2`: 512-byte header (`GPSTILE2`, `version=2`, `flags == 0`, `pyr_thresh ∈ [4096, 131072]`, default `131072`, header/directory/pidx CRC-32). Streaming out-of-core writer emits FOR-64 superblocks in Phase 1 while tracking dense tiles, builds the sparse pyramid bottom-up (`z = 24 → 0`) in Morton cell order (`parent_cell = (quad << 14) | (child_cell >> 2)`) via `pread()` without a 512 KiB builder grid in Phase 2, and writes explicit little-endian directory + `pidx` + header backpatch in Phase 3.
- **Zero-`mmap` pure `pread()` reader with bounded-RAM validation:**
  - `tilefile_open()` probes magic via `pread()` (never falls through to `mmap` on short read or `.gpt2`), dispatching v2 to `gpt2_open_fd()` (`vmmap` confirms 0 mapped regions for `.gpt2`, 1 for v1 `.gpt`).
  - Open pre-validates header bounds (`block_count`, FOR-64 min/max superblock span, `pidx_count ≤ 25 × floor(N / pyr_thresh)`), streams `block_offs[]` and `pidx[]` (root, ascending valid keys, extents, blob total, CRC-32) in 64 KiB chunks **before** large heap allocations, checks `first_keys[]` interval bounds and parent-child sums, and caches per-superblock (`sb_verified`) and per-dense-tile (`pidx_verified`) first-use verifications in lock-free C11 `_Atomic uint32_t` bitsets so steady-state dense renders stay 1 `pread()` while crafted CRC-valid directory/pyramid spoofs are caught on first use.
  - Per-query heap `gpt2_cursor` (4-slot 128 KiB LRU + `max(256 KiB, max_comp)` coalesced `pread()` I/O buffer) keeps `struct gpt2_file` safe for concurrent requests.
- **CLI, HTTP, and deploy compatibility:** `gpstiles build` auto-selects v2 for `.gpt2` (or explicit `--format v1|v2`); `info` keeps v1's exact 5 keys and appends `format=2`, `superblocks`, `pyramid_tiles` for v2; `serve` accepts `.gpt` and `.gpt2` side-by-side (refusing duplicate dataset IDs), distinguishes HTTP 500 `"out of memory"` / `"read error"` / `"corrupt dataset"` (`Cache-Control: no-store`), and aborts mid-stream chunked CSV without emitting `0\r\n\r\n`; `tools/deploy.sh` snapshots `datasets.conf` per release so automatic and manual rollbacks to v1-only releases restore a compatible dataset list.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/for64.h`, `src/for64.c` | added | Bounds-safe canonical superblocked FOR-64 codec |
| `src/radix.h`, `src/radix.c` | added | Parallel in-place adaptive radix sort (`radix_sort_u64`) |
| `src/gpt2.h`, `src/gpt2.c` | added | `.gpt2` streaming writer, zero-`mmap` `pread()` reader, atomic verification bitsets, per-query cursor |
| `src/build.h`, `src/build.c` | changed | `build_format` (`v1`/`v2`), `build_finish_format`, `radix_sort_u64`, `build_is_gpt` v1+v2 detection |
| `src/tilefile.h`, `src/tilefile.c` | changed | Unified v1 (`mmap`) / v2 (`pread`) reader, `uint64_t size`, short-probe EOF guard, checked lookup APIs |
| `src/render.h`, `src/render.c` | changed | `render_count_checked`, distinct `RENDER_NO_MEMORY` / `RENDER_DATA_ERROR` / `RENDER_IO_ERROR`, v2 dispatch |
| `src/area.h`, `src/area.c` | changed | Checked v2 cursor walk + `gpt2_scan`, immediate stop at `limit`, distinct OOM/IO/DATA statuses |
| `src/server.c` | changed | Distinct HTTP 500 diagnostics with `Cache-Control: no-store`, mid-stream chunked CSV abort without `0\r\n\r\n`, `req = {0}` init |
| `src/main.c` | changed | `build --format` & `.gpt2` suffix detection, `w+b` temp file, `info` v2 keys, `serve` `.gpt`/`.gpt2` + duplicate-id check, `pthread_sigmask` |
| `Makefile` | changed | Added `-D_FILE_OFFSET_BITS=64 -pthread` to `ALL_CFLAGS` (GNU Make 3.81 compatible) |
| `tools/deploy.sh`, `tools/deploy-test.sh` | changed | `.gpt2` dataset ID support, per-release `datasets.conf` snapshot & v1-only automatic/manual rollback recovery test |
| `tests/unit/test_for64.c`, `test_radix.c`, `test_gpt2.c`, `main.c`, `suites.h` | added / changed | 9 new unit test cases across FOR-64, parallel radix sort, `.gpt2` writer/reader/pyramid/corruption/DoS/spoofing |
| `tests/e2e/test_gpt2.py` | added | CLI + HTTP v2 parity, independent Python FOR-64 decoder (`== sorted(raw_codes)`), `tile_rules.py` & `box_rules.py` oracles, 48-req concurrent body+header parity, corrupt/truncated HTTP 500 + chunked CSV abort |
| `tests/validate/step-13.sh`, `step-19.sh`, `step-20.sh` | changed / added | `step-13.sh` magic filter for v1 oracle; `step-19.sh` link `gpt2.c for64.c -lz`; new `step-20.sh` end-to-end validator (T-Drive + 200k fallback) |
| `docs/DESIGN.md`, `docs/diagrams/DESIGN-d2-*.png`, `README.md`, `docs/steps/README.md`, `docs/steps/step-20.md` | changed / added | §9.3 `.gpt2` format & §6 module diagram re-baked (`DESIGN-d2-dd10eedf.png`), README `.gpt2` docs & `#L26` anchor, Step 20 report |

Review the full change, new files included: `.review/step-20/round-2.diff` plus post-round-2 fixes (`git diff HEAD` + untracked files listed above).

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `for64_roundtrip_edges` (`test_for64.c`) | All `bw=0..64`, `n=1..4096` boundaries, `UINT64_MAX` deltas, identical/stride/mixed superblocks | Bit-shift UB (`bw=0/64`), 9-byte `get_bits` boundary read, superblock split off-by-one |
| `for64_rejects_corrupt_and_noncanonical` (`test_for64.c`) | Non-minimal `bw`, non-zero trailing pad bits, out-of-range `rel_offs`, truncated input, non-monotonic decode | Corrupt FOR-64 acceptance or buffer over-read under ASan |
| `radix_matches_qsort_across_thread_counts` (`test_radix.c`) | 0..200k random, constant-prefix, all-equal, reverse, heavy-bucket inputs across 1/2/4/8 threads vs `qsort` | Mis-sorted MSB bucket, thread partition race, constant-byte skip bug |
| `radix_in_place_handles_adversarial_distributions` (`test_radix.c`) | 100k keys with 99% single heavy value + extreme 64-bit endpoints | Stack overflow or O(n^2) degeneration on heavy duplicates |
| `gpt2_empty_boundaries_and_limit_stop` (`test_gpt2.c`) | `n = 0, 1, 63, 64, 65, 4095, 4096, 4097, 8192` vs v1, duplicate run straddling 3 superblocks, `limit=4096` stops before corrupt SB 1 while `limit=4097` fails | Boundary off-by-one, duplicate-straddling `lower_bound`, extra superblock read at `limit=4096` |
| `gpt2_sparse_pyramid_matches_brute_force_and_v1` (`test_gpt2.c`) | `N = 4095/4096/4097` threshold boundary; 15k clustered points across zooms 0–24 vs independent brute-force pixel tally (`brute_tile_pixels`) & v1 PNGs; 1-run == 30-run byte-identical | Morton/row-major pixel mixup, bottom-up downsample drift, non-deterministic multi-run builds |
| `gpt2_rejects_corrupt_crc_and_crc_valid_structural_violations` (`test_gpt2.c`) | Header/dir/pidx/block/blob CRCs, flags != 0, `B1` exact-extent `max_pidx` guard (`wm_off=1`), `B2` sparse-hole `pidx` bomb via `ftruncate`, `C1`–`C14b` CRC-valid structural/parent-sum/silent-delta/sibling-spoof/forged-`first_keys[0,1]`/post-open truncation checks | CRC bypass, sparse-file OOM, parent-sum or empty-sibling spoofing, render/`count` disagreement, forged directory hiding tiles, SIGBUS/crash on truncation |
| `gpt2_build_is_gpt_recognizes_v2` (`test_gpt2.c`) | Finished (`v2`) & unfinished (`v0`) `GPSTILE2` headers vs wrong version/size | Feeding `.gpt2` back into `build` as `.pts` |
| `test_gpt2.py` (4 e2e tests) | `--format v1/v2` & suffix auto-detect, pure-Python FOR-64 decoder verifying `decoded == sorted(raw_codes)`, `tile_rules.py` & `box_rules.py` oracles on dense & multi-SB sparse tiles, 48 concurrent requests checked byte-for-byte + headers, duplicate dataset IDs, corrupt/truncated CLI exit 1 & HTTP 500 / chunked CSV abort | Wrong CLI format selection, sort/codec drift, HTTP concurrency corruption, silent corrupt HTTP 200 or terminated truncated CSV |
| `tests/validate/step-20.sh` | T-Drive (or 200k fallback) `.gpt2` `< 0.5×` v1, 1-run == `--mem 1M` (`< 17 MiB` peak), live `.gpt2` peak RSS `< 32 MiB` & warm first-request `< 50 ms`, 3 dense + 3 sparse populated tiles CLI+HTTP parity, `vmmap` 0 regions for v2, corrupt SB refusal, `bench` | Size regression, memory blowup, accidental `mmap`, sparse/dense parity drift |

```text
unit        52 passed   0 failed
e2e        164 passed   0 failed
ALL PASSED (build)                                    make check
unit        52 passed   0 failed
e2e        164 passed   0 failed
ALL PASSED (build/san)                                make sanitize
check-data: T-Drive (10.1M, 0.6s build), GeoLife (24.9M, 1.3s), USGS (4.8M, 0.2s),
            Porto (83.4M, 4.0s 1-run / 4.3s 256M), AIS (3 days + 4-run merge),
            OSM (3 GPX), OpenSky (2 hours), GBIF (500k + download.json),
            NYC (668.5M, 66s build = DuckDB): ALL PASSED (0 skipped)
Linux GCC 12 -Werror -D_FILE_OFFSET_BITS=64 -pthread (rust:1-slim-bookworm, read-only):
  gcc ok on geo.c, for64.c, radix.c, import.c, build.c, tilefile.c, area.c, server.c, main.c
macOS -Wframe-larger-than=8192: ok on for64.c, radix.c, gpt2.c, build.c, tilefile.c, render.c, area.c
--- tests/validate/step-0a.sh … step-12.sh, step-19.sh: ALL PASSED (final binary)
--- tests/validate/step-5b.sh (make deploy-test): DEPLOY-TEST PASSED (including v1-only .gpt2 rollback recovery)
--- tests/validate/step-20.sh (T-Drive):
  ok  T-Drive (10,064,891 pts) built to .gpt2: points=10064891 runs=1 (1-run == --mem 1M points=10064891 runs=77 · --mem 1M peak 4 MiB < 17 MiB) · 34558503 B vs 80519384 B (0.429x)
  ok  live .gpt2 serve warm first-request latency (z0:3.39ms z7:3.81ms z13:5.76ms z14:4.25ms z15:1.93ms z16:1.71ms, all < 50 ms) · peak RSS 4.8 MiB (< 32 MiB)
  ok  CLI + HTTP parity (3 dense + 3 sparse populated tiles, count, render, /count, /export.csv), corrupt block refused (count + render) · vmmap: v1 mapped (1 region), v2 mapped (0 regions)
  ok  bench .gpt2 (T-Drive (10,064,891 pts)): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:0.72/2.83 5:1.43/1.47 10:5.65/6.31 15:1.80/4.57 20:0.62/0.71 · worst p99: 8.49 ms
--- tests/validate/step-20.sh (synthetic fallback with empty data/raw/tdrive_txt/):
  ok  200k fixture built to .gpt2: points=200000 runs=1 (1-run == --mem 1M points=200000 runs=2 · --mem 1M peak 4 MiB < 17 MiB) · 744740 B vs 1600256 B (0.465x)
  ok  live .gpt2 serve warm first-request latency (z0:3.22ms z8:1.66ms z16:10.78ms z17:9.59ms z18:4.47ms z19:1.77ms, all < 50 ms) · peak RSS 4.1 MiB (< 32 MiB)
  ok  CLI + HTTP parity (3 dense + 3 sparse populated tiles, count, render, /count, /export.csv), corrupt block refused (count + render) · vmmap: v1 mapped (1 region), v2 mapped (0 regions)
  ok  bench .gpt2 (200k fixture): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:0.60/0.65 5:0.62/0.63 10:5.67/7.23 15:3.48/3.81 20:0.74/0.79 · worst p99: 10.46 ms
```

## Review (Codex)

Run with `tools/review.sh 20` (read-only, fresh context). Files in `.review/step-20/`.

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | High #1, `src/tilefile.c:127`: short magic read could fall through to `mmap` | Fixed: early EOF returns `TILEFILE_CORRUPT`; only exact 8-byte v1 magic reaches `mmap` |
| 1 | High #2, `src/gpt2.c:289`: impossible `pidx_count` / sparse file could exhaust RAM | Fixed (R1 + post-R2): header bounds `pidx_count ≤ 25·floor(N/T)` and FOR-64 span, plus streaming `block_offs` and `pidx` pre-validation before allocation |
| 1 | Medium #3, `src/area.c:111`: CSV `limit=4096` read one superblock too far | Fixed: stop immediately on `++w->found == w->limit`; unit test verifies 4,096 succeeds while 4,097 fails on corrupt SB 1 |
| 1 | Medium #4, `src/gpt2.c:1251,1769`: dense render could disagree with `count` on crafted file | Fixed (R1 + post-R2): `first_keys[]` interval check on open + exact count verified via `gpt2_lower_bound` on first tile use and cached in `_Atomic` `pidx_verified` (tested by C13) |
| 1 | Medium #5, `src/gpt2.c:223`: reader accepted unverified Step 21 WM flag bit 0 | Fixed: reject `flags != 0`, non-zero WM fields, and trailing bytes in Step 20 |
| 1 | Medium #6, `src/tilefile.c:118,169`: 4 GiB `.gpt2` rejected by `SIZE_MAX` on 32-bit | Fixed: `uint64_t size` through v2 dispatch; `SIZE_MAX` check only on v1 `mmap` |
| 1 | Medium #7, `tests/validate/step-20.sh`: cold/low-RAM latency unverified | Fixed (R1 + post-R2): solo `.gpt2` server captures peak RSS (`os.wait4` `ru_maxrss < 32 MiB`) and asserts warm first-request latency `< 50 ms`; true cold OS page-cache purge & 2 GiB Docker cap documented under `Not verified` (Step 23) |
| 1 | Medium #8, `test_gpt2.py`, `step-20.sh`: sparse parity exercised empty tiles | Fixed (R1 + post-R2): dynamically select and assert dense (`≥ 131,072`), multi-SB sparse (`4,096..131,071`), and small sparse (`1..4,096`) tiles in both `test_gpt2.py` and `step-20.sh` |
| 1 | Medium #9, `test_gpt2.py`, `test_gpt2.c`: independent sort & pyramid oracle checks | Fixed: independent pure-Python FOR-64 decoder checked against `sorted(raw_codes)` + independent C brute-force pixel tally across zooms 0–24 |
| 1 | Low #10–#11 (`area.c`/`server.c` OOM status; `README.md`/`DESIGN.md` docs) | Fixed: distinct HTTP 500 `"out of memory"`/`"read error"`/`"corrupt dataset"`; docs synced |
| 2 | High New #1, `src/gpt2.c:1150-1180`: sparse hole in `pidx` still allocated before CRC/root check | Fixed post-R2: streaming 64 KiB pre-validation pass over `pidx` checks root, strictly ascending keys, extents, blob total, and `pidx_crc32` before `malloc(g->pidx)` (tested by `B2` sparse-file bomb) |
| 2 | Medium New #2, `src/gpt2.c:1530,1615,1793`: forged `first_keys[]` could silently hide a populated tile | Fixed post-R2: verify boundary superblock (`s_lo`/`sl` in `gpt2_lower_bound`, `sb[0]` on `ul==0` and `sb[s_hi+1]` in `gpt2_tile_counts`) once and cache in `_Atomic` `sb_verified` (tested by C14a & C14b) |
| 2 | Medium New #3, `tools/deploy.sh:196,307`, `deploy-test.sh:119`: rollback to v1-only fails if `.gpt2` added to `datasets.conf` | Fixed post-R2: snapshot `datasets.conf` into each release dir, restore `$old_current/datasets.conf` in `undo()`, fall back to `$before/datasets.conf` in `rollback()`; tested with a real v1-only fixture refusing `.gpt2` |
| 2 | Medium New #4, `Makefile:14`: 32-bit glibc needs `_FILE_OFFSET_BITS=64` | Fixed post-R2: added `-D_FILE_OFFSET_BITS=64` to `ALL_CFLAGS` |
| 2 | Low New #5–#8 (`step-13.sh` magic check; `test_gpt2.c` `max_pidx` test; `test_gpt2.py` concurrent body/header check; `step-20.sh` empty `tdrive_txt`) | Fixed post-R2: `step-13.sh` checks `b"GPSTILE\0"`; `B1` sets `wm_off=1` isolating `max_pidx` (proven by B10); concurrent test checks body + headers; portable `has_tdrive_txt()` bash loop |

Left for the developer to decide: none.

## Review (Claude skeptic & Fable security auditor, separate agents)

| Round | Agent & Finding (severity) | What happened |
|---|---|---|
| 1 | Claude Opus 5.5 (`high=0 medium=4 low=11`): `pyr_thresh` upper cap (`131072`), `first_keys[]` interval check, CRC-valid structural tests (`C1`–`C11`), `step-20.sh` rebuild + independent oracle, distinct I/O vs OOM errors, `deploy-test.sh` `.gpt2` coverage | All fixed |
| 1 | Claude Fable 5.2 (`high=0 medium=2 low=8`): header `pidx_count` bound, chunked CSV abort without `0\r\n\r\n`, `flags != 0` rejection, `Cache-Control: no-store` on 500, `bench` overflow guard, `README.md`/`DESIGN.md` updates | All fixed |
| 2 | Claude Opus 5.5 (`high=0 medium=3 low=6`): M-A sparse `pidx` hole before `malloc`; M-B warm latency assertion & Step 23 note; M-C sparse tiles in `step-20.sh`; L-A qualify "mathematically impossible" wording; L-B genuine parent-sum test C5b; L-C non-vacuous C4; L-D `deploy.sh:3` comment; L-E `Not verified` branches; L-F defensive `GPT2_E_NOMEM` branches | M-A, M-B, M-C, L-A, L-B, L-C, L-D, L-E all fixed post-R2; L-F (`GPT2_E_NOMEM` in `area.c`/`render.c`) intentionally kept as harmless defensive enum handling for Step 21/22 |

## Review (Gemini 4 Neon Judge & Post-Round-2 Sign-Off)

| Round | Agent & Role | Outcome |
|---|---|---|
| Pre-build | Gemini 4 Neon High (Module/CLI/Test Architect) | Designed 3-module acyclic layout, `--format`/suffix UX, `deploy.sh` `.gpt2` fix, and zero-`mmap` verification |
| Post-R1 | Gemini 4 Neon Medium (Independent Judge) | Consolidated all 3 Round 1 reviews into Must-Fixes + Rulings A (`GPT2_MIN_PYR_THRESH=4096` + `first_keys[]` check), B (`flags != 0` rejected), and C (solo `.gpt2` live RSS + warm latency + Step 23 deferral note) |
| Post-R2 | Gemini 4 Neon Medium (Independent Sign-Off Auditor) | Caught GNU-only `find -readable` macOS BSD regression in `step-20.sh:16` and `B1` test masking before final sign-off; after both fixes + confirming `src/gpt2.c:1975-1979` & C14b, issued **`SIGN-OFF: PASS`** |

**After both second rounds** (Codex's 2-round cap, `TESTING.md §12.8`): every Codex Round 2 and Opus Round 2 finding was fixed, verified by Gemini 4 Neon (`SIGN-OFF: PASS`), compiled cleanly under Linux GCC 12 `-Werror -D_FILE_OFFSET_BITS=64` and macOS `-Wframe-larger-than=8192`, and re-tested on the final untouched code with `make check`, `make sanitize`, `make check-data`, `step-0a.sh`–`step-12.sh`, `step-19.sh`, `step-20.sh` (T-Drive + empty-`tdrive_txt` fallback), and all 10 scratch deliberate breaks.

## Proof the tests catch bugs

Every deliberate break was made in a throwaway scratch copy in `/tmp` (deleted immediately afterwards).

| # | Deliberate break (in a scratch copy) | Test that failed |
|---|---|---|
| B1 | `src/for64.c`: clear bit 0 in `get_bits()` bitmask (`(1<<bw)-2` instead of `-1`) | `tests/unit/test_for64.c:26` (`for64_roundtrip_edges`) |
| B2 | `src/radix.c`: skip LSB pass (`shift == 0`) in `afs_partition()` | `tests/unit/test_radix.c:31` (`radix_matches_qsort_across_thread_counts`) |
| B3 | `src/gpt2.c`: disable superblock CRC-32 check in `sb_decode_into_slot()` | `tests/unit/test_gpt2.c:728` (`C8` valid-FOR64 silent delta bit-flip) |
| B4 | `src/gpt2.c`: flip bit 0 of child quadrant in bottom-up Morton downsample | `tests/unit/test_gpt2.c:351` (`gpt2_sparse_pyramid_matches_brute_force_and_v1`) |
| B5 | `src/area.c`: drop immediate early-stop right after `w->found == w->limit` | `tests/unit/test_gpt2.c:293` (`gpt2_empty_boundaries_and_limit_stop` at `limit=4096`) |
| B6 | `src/gpt2.c`: disable `first_keys[]` interval bounds check in `load_and_validate_pidx()` | `tests/unit/test_gpt2.c:665` (`C5a` inflated `tile_points`) |
| B7 | `src/gpt2.c`: disable `child_sums` parent-child check in `load_and_validate_pidx()` | `tests/unit/test_gpt2.c:691` (`C5b` two children inflated within own slack) |
| B8 | `src/gpt2.c`: disable first-use `exact != pe->tile_points` check in `gpt2_tile_counts()` | `tests/unit/test_gpt2.c:881` (`C13` adjacent z=24 sibling spoof) |
| B9 | `src/gpt2.c`: disable boundary `sb_load(s_lo)` verification in `gpt2_lower_bound()` | `tests/unit/test_gpt2.c:902` (`C14a` forged `first_keys[0]` hiding populated tile) |
| B10 | `src/gpt2.c`: disable header `m->pidx_count > max_pidx` guard in `decode_gpt2_header()` | `tests/unit/test_gpt2.c:546` (`B1` exact-extent `pidx_count = max_pidx + 1` with `wm_off=1`) |

The code was restored exactly afterwards: yes (real tree was never modified during proofs).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `make check && make sanitize` | `ALL PASSED (build)` and `ALL PASSED (build/san)` | `unit 52 passed 0 failed`, `e2e 164 passed 0 failed` under both |
| `make check-data` | All 9 real datasets pass with 0 skipped | All 9 datasets passed (T-Drive, GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC 668.5M = DuckDB) |
| `bash tests/validate/step-20.sh` | 4 `ok` lines: `.gpt2 < 0.5×` v1 & 1-run == `--mem 1M`, warm first-request `< 50 ms` & peak RSS `< 32 MiB`, dense+sparse parity & `vmmap` 0 regions, `bench` summary | All 4 `ok` lines passed (`0.429×`, peak RSS `4.8 MiB`, `1.71–5.76 ms`, `vmmap` 0 regions, worst `bench` p99 `8.49 ms`) |
| `make deploy-test` | `DEPLOY-TEST PASSED` (including `.gpt` + `.gpt2` and v1-only rollback recovery) | `DEPLOY-TEST PASSED` (also verified via `tests/validate/step-5b.sh`) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | (pending developer approval) | |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (Orchestrator + Builder) | Coordinated multi-model design council, implemented all Step 20 modules/tests/docs/deploy updates, resolved Round 1 & Round 2 findings, ran all verification suites, Porto/NYC benchmarks, Linux GCC check, and all 10 deliberate breaks |
| Claude Opus 5.5 | Pre-build `.gpt2` binary spec, Morton-order streaming bottom-up pyramid & cursor design; adversarial Skeptic Reviewer (Rounds 1 & 2) |
| Claude Fable 5.2 | Round 1 Security, HTTP & Spec Auditor (chunked CSV abort, `pidx_count` bound, `flags != 0`, `no-store` 500s) |
| Codex CLI | Pre-build security/stack/portability audit; official `tools/review.sh 20` Reviewer (Rounds 1 & 2; caught short-probe `mmap`, sparse `pidx` hole, `limit=4096`, sibling `count`/`render` parity, forged `first_keys[]`, v1-only rollback recovery, `_FILE_OFFSET_BITS=64`) |
| Gemini 4 Neon | Pre-build module/CLI/deploy/validation architect; independent Round 1 Judge; independent Post-Round-2 Sign-Off Auditor (caught macOS BSD `find -readable` bug & `B1` test masking, then issued `SIGN-OFF: PASS`) |

## Decisions
- **Distinct `GPSTILE2` magic (not v1 `GPSTILE\0` + `version=2`):** Preserves existing v1 unit/e2e tests (`test_tilefile.c:263`, `test_info_count.py:123`) that assert `GPSTILE\0` with `version=2` returns `TILEFILE_BAD_VERSION`.
- **In-place parallel American Flag Sort (`radix_sort_u64`) instead of LSD out-of-place radix sort:** Keeps `O(n)` temporary memory at 0 bytes so `--mem 1M` on 256 MiB still hits `runs=256` with `4 MiB` peak RSS (`step-3a.sh`), while speeding up Porto 83.4M 1-run sort from ~14 s to `4.0 s` and NYC 668.5M `--mem 1G` build to `46.65 s` (`1,028.6 MiB` peak).
- **Streaming `pidx` pre-validation + `_Atomic` first-use verification bitsets:** Rejects sparse-hole bombs before allocating `g->pidx`, verifies exact dense counts and empty-boundary superblocks on first access (closing forged-directory / adjacent-sibling CRC-valid attacks), and caches verified bits in lock-free C11 `_Atomic uint32_t` bitsets (~21 KiB on NYC 668.5M) so steady-state dense renders remain 1 `pread()` and thread-safe for Step 22.
- **Per-release `datasets.conf` snapshot in `tools/deploy.sh`:** Guarantees automatic rollback (`undo`) and manual `rollback` to a v1-only release remain online even if an upgrade added a `.gpt2` entry to `datasets.conf`.
- **Strict `flags == 0` in Step 20:** Step 21 will enable bit 0 (`HAS_WM_TIME`) and validate the Wavelet Matrix section; rejecting bit 0 now prevents Step 20 binaries from silently ignoring unverified Step 21 payloads.

## Not verified
- **True cold OS page-cache purge & 2 GiB Docker RAM-cap benchmark:** Purging macOS/Linux kernel page caches requires root (`purge` / `drop_caches`). `step-20.sh` measures live server peak RSS (`4.8 MiB`) and warm-cache first-request latency (`1.71–5.76 ms < 50 ms`) with `vmmap` proving 0 mapped regions; the cold-cache 2 GiB / 4 GiB Docker cgroup benchmark (`nyc-taxi.gpt2` vs ClickHouse / PostGIS / v1) is scheduled for **Step 23**.
- **Full `tests/validate/step-13.sh` through `step-18.sh` regeneration (~75 min):** Not re-run from raw archives in Step 20 (`step-13.sh` cross-build against `step-12:src/render.c` was verified clean, and `make check-data` verified all 9 datasets including NYC 668.5M against DuckDB on the final binary).
- **32-bit runtime build & Linux zlib-linked runtime suite:** `-D_FILE_OFFSET_BITS=64` and `uint64_t size` (v1 `SIZE_MAX` check only) were compiled cleanly under 64-bit Linux GCC 12 `-Werror` (`rust:1-slim-bookworm`, all 9 non-zlib C files; `gpt2.c`/`render.c` need `zlib1g-dev` in CI), and the concurrent-shrink short-probe `TILEFILE_CORRUPT` branch (`tilefile.c:131-132`) and 32-bit `size > SIZE_MAX` branch (`tilefile.c:169`) were not executed at runtime on a 32-bit host.
- **HTTP/1.0 mid-stream CSV corruption signaling:** HTTP/1.1 chunked exports abort without sending `0\r\n\r\n` on mid-stream corruption (`server.c:465`), which clients detect as incomplete; HTTP/1.0 streams cannot signal mid-body truncation beyond closing the TCP connection.

## Next
- Step 20 approved and committed; deploy locally (`GPSTILES_PORT=8090 make deploy`), then begin **Step 21** (optional Wavelet-Matrix time index: `import --time-col`, `?t0=&t1=`, browser Time Slider).

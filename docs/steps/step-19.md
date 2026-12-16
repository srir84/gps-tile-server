# Step 19: v1 cleanup and v2 foundation

## Summary

| | |
|---|---|
| **Built** | Prior-art citations (`e-n-f/datamaps`, `ClickHouse/adsb.exposed`) and updated line/count stats in `README.md`; bounded binary search (`tilefile_lower_bound` / `tilefile_lower_bound_counted`) shared by `src/render.c` and parent-interval narrowing with `lo_k` reuse in `src/area.c`; directory-fd-pinned atomic writes (`openat`/`fstatat`/`renameat`/`unlinkat`) with POSIX `fsync(2)` on output files and parent directories in `src/main.c`; Stage 6 roadmap (Steps 19–23) in `docs/DESIGN.md` (with re-baked §7.2 & §12.3 diagrams) and `docs/TESTING.md`; independent `tests/data/osm_berlin.py` oracle and `tests/validate/step-19.sh` |
| **Status** | approved (2026-12-16) |
| **Blocked on** | nothing |
| **Date** | 2026-12-16 |
| **Agent(s)** | Antigravity Orchestrator · Claude Opus 5.5 (pre-build C architect + skeptic rounds 1–2) · Claude Fable 5.2 (security/shell/spec round 1) · Codex CLI (pre-build risk + official `tools/review.sh 19` rounds 1–2) · Gemini 4 Neon (spec architect + post-round-2 sign-off) · Gemini 4 Carbon (independent judge) |

## In numbers (measured on this Mac: Apple M3 Max, 16 cores, 128 GB, warm cache)

| Workload | Pre-step-19 (`2a15d22`) | Step 19 | Change |
|---|---:|---:|---|
| OSM Berlin `area_count` (`13.2,52.4,13.6,52.6`, 2.68B pts, `3,629,351` matches) | `134,087` probes · `357 µs` p50 / `458 µs` p99 | **`18,593` probes** · **`144 µs` p50** / `265 µs` p99 | **7.21× fewer probes · 2.48× faster p50** |
| T-Drive `area_count` (8 Beijing boxes × 200 reps, `5,235,905,682` sum) | `254 µs` p50 / `441 µs` p99 | **`162 µs` p50** / `364 µs` p99 | **1.57× faster p50** |
| Porto `gpstiles bench` (`render.c` sharing `tilefile_lower_bound`, warm, zooms 0–13) | `z5: 0.69/0.95` · `z10: 10.19/12.52` ms | `z5: 0.68/0.74` · `z10: 9.62/12.35` · `z13: 17.77/21.52` ms | parity / slightly faster |
| `make check` wall time (with 2× `fsync` per CLI write) | `1m47s` (156 e2e) | `2m02s` (160 e2e, +4 new tests) | minimal overhead |

## Design
- **Parent-interval narrowing (`src/tilefile.c`, `src/area.c`, `src/render.c`):** Exposed `tilefile_lower_bound(tf, lo, hi, value)` and `tilefile_lower_bound_counted(..., &comparisons)` (counting actual `tilefile_code()` probes with backstop bounds clamping). `src/render.c` drops its duplicate `first_at_least()` and calls `tilefile_lower_bound()` directly. `src/area.c` starts at `[0, count)` (zero root searches), skips non-overlapping quadrants before searching, narrows every child inside its parent's `[lo, end)`, and tracks `(lo, lo_k)` so adjacent overlapping children reuse their shared boundary without re-searching.
- **Directory-fd-pinned atomic writes with POSIX `fsync(2)` (`src/main.c`, DESIGN §9.1):** `open_temp_beside()` validates the output path upfront before input work (refusing folders, symlinks to folders, `.`, `..`, trailing `/`), opens the parent folder (`O_RDONLY | O_DIRECTORY | O_CLOEXEC`), reads existing target permissions through that pinned fd (`fstatat(..., 0)`, preserving `0600` even when replacing a symlink to a private file), and creates `OUT.tmp-XXXXXX` via `openat(O_CREAT | O_EXCL)`. `import`, `build`, and `render` all verify input/output aliases against that pinned fd (`same_file_at`) before reading inputs, and `build`'s default scratch run file is created and unlinked inside the same `dir_fd`. `close_temp()` runs `fflush` → `fsync(fileno(fp))` → `fclose` (retried only on `EINTR`). `finish_temp()` blocks fatal signals (saving and restoring the caller's signal mask via `SIG_SETMASK`) around `renameat`/`unlinkat` and clearing `temp_dir_fd`/`temp_name`, then calls `fsync(dir_fd)` — tolerating only `EINVAL`/`ENOTSUP`/`EOPNOTSUPP` and failing cleanly with exit 1 (`written, but directory sync failed (...)`) on `EIO`/`EROFS`/`EBADF`/other errors without printing a bogus `left behind`.
- **Prior art & Stage 6 roadmap (`README.md`, `docs/DESIGN.md`, `docs/TESTING.md`, `AGENTS.md`):** Added verified prior-art rows for `e-n-f/datamaps` and `ClickHouse/adsb.exposed` to `README.md`, updated the `count_cell()` link (`#L25`) and line count, added Stage 6 (Steps 19–23, including Step 22's automatic RGBA fallback above 255 distinct colors) to `DESIGN.md` §12.8 & `TESTING.md` §9, updated `DESIGN.md` §9.1, §13 (OSM Berlin), §14, and re-baked `DESIGN.md` diagrams §7.2 and §12.3 with `bake_mermaid.py`.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/tilefile.h`, `src/tilefile.c` | changed | `tilefile_lower_bound` and `tilefile_lower_bound_counted` (actual probe counter) + narrowed `tilefile_range` |
| `src/render.c` | changed | Share `tilefile_lower_bound` (delete duplicate `first_at_least`) |
| `src/area.h`, `src/area.c` | changed | Parent-interval narrowing with `lo_k` reuse + `area_count_stats` sharing one `search_bound` path |
| `src/main.c` | changed | Pinned `dir_fd` (`openat`/`fstatat`/`renameat`/`unlinkat`), upfront destination & alias validation, pinned default run file, `fflush` + POSIX `fsync(2)` on file and parent dir, signal mask save/restore |
| `tests/unit/test_tilefile.c`, `test_area.c`, `test_render.c` | changed | Exact-sized ASan buffers (`1,001` / `300` / `500` / `300,000` dense unsorted render), poisoned-outside sentinels, west-half skip, level-32 `UINT64_MAX`, `limit=0`, inner-quadrant actual probe-count drop |
| `tests/e2e/test_build.py`, `test_import.py`, `test_review_script.py` | changed | `0o300` parent-dir failure, relative `-o`, folder/symlink-to-folder & upfront ordering checks, symlink-to-`0600` permission preservation, parent-dir rotation test, all 5 Stage-6 steps in `review.sh` |
| `tests/data/osm_berlin.py` | added | Independent Python `box_rules.py` scan reproducing DESIGN §13's OSM Berlin count (`3,629,351`) |
| `tests/validate/step-19.sh` | added | Stage 6 parser check, README prior-art & dynamic `#L` check, `2a15d22` + Python oracle count/CSV/dense-PNG parity, measured OSM Berlin probe drop, macOS `__DATA,__interpose` `fsync`+`renameat` order & fault injection (`abs` + `rel`) |
| `tools/review.sh` | changed | Update step-section label from `DESIGN §12.2/§12.4` to `DESIGN §12` |
| `README.md`, `AGENTS.md`, `docs/DESIGN.md`, `docs/TESTING.md`, `docs/steps/README.md`, `docs/diagrams/*.png` | changed / replaced | Prior-art citations, `#L25` & C LOC updates, Stage 6 plan (Steps 19–23), §9.1 durability contract, §13 OSM Berlin fact, re-baked §7.2 & §12.3 Mermaid diagrams |

Review the full change, new files included: `.review/step-19/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) plus post-round-2 fixes (`git diff HEAD` + untracked `tests/data/osm_berlin.py`, `tests/validate/step-19.sh`, `docs/diagrams/DESIGN-d4-6bd07eab.png`, `docs/diagrams/DESIGN-d10-542d0833.png`).

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `lower_bound_searches_only_the_given_subrange` (`test_tilefile.c`) | Exact-sized `malloc` (`n=1001` & `n=300` poisoned-outside sentinels), empty/single/duplicate/clamped subranges, O(log n) probe count, 500 random subranges vs linear scan | Reading outside `[lo, hi)` or at `points[n]` (ASan), stopping inside equal codes, linear-scan regression, `UINT64_MAX` wrap |
| `parent_narrowing_edge_cases_and_unsorted_safety` (`test_area.c`) | West-half skip (65 dupes/quadrant = 130), `limit=0`, level-32 65× `UINT64_MAX` & `0`, exact-sized `500`-pt unsorted `.gpt` under ASan | Reusing child 0's end for child 2, level-32 shift/overflow, `limit=0` emitting, unsorted OOB read or `count > header.count` |
| `parent_narrowing_reduces_binary_search_comparisons` (`test_area.c`) | Inner-quadrant 256-pt cluster between 32,640 NW and 32,640 SE points; exact count (`128`), actual probes `< 300` and `< searches * 11`, empty quadrant `<= 2` searches | Searching `[0, count)` or failing to narrow either `lo` or `hi` |
| `unsorted_file_never_reads_past_its_end` (`test_render.c`) | Exact-sized `300,000`-pt unsorted `.gpt` (`> 262,144` split threshold) rendered at zoom 0, 4, 12, 24 under ASan | `render_count` / `tilefile_lower_bound` reading `points[n]` during dense subdivision |
| `test_parent_dir_sync_error_is_reported_cleanly`, `test_relative_output_paths_sync_current_directory`, `test_folder_output_paths_are_refused_upfront`, `test_parent_dir_rotation_publishes_to_pinned_dir`, `test_replacing_an_output_keeps_its_permissions` (`test_build.py`, `test_import.py`) | `0o300` dir failure before work, bare relative `-o`, folders/symlinks-to-folders & destination-before-input ordering, symlink-to-`0600` mode preservation, live directory rotation during import | Late dir open, pathname-based rename/unlink escaping rotated dir, exposing `0600` data via symlink, folder `-o` wasting input work |
| `test_the_real_docs_give_each_step_only_its_step_table_rows` (`test_review_script.py`) | Runs real `tools/review.sh` for all Stage-6 steps `19..23` (plus `8`, `10`) and negatives `24`, `40` | Missing/malformed Stage 6 table rows or §8/§9 table leak (`21 empty files`, `uint32`) |
| `tests/validate/step-19.sh` | `2a15d22` + Python oracle parity (30 boxes full CSV + 8 PNGs + 300k dense PNG decoded pixel-by-pixel + T-Drive), dynamic OSM Berlin probe comparison (`18,593` vs `134,087`), macOS `fsync`+`renameat` interpose order & `EIO`/`EROFS`/`EBADF`/`EINVAL` on both `abs` and `rel` paths | Count/export/PNG regression, probe regression, `fsync` after `renameat` or before `fflush`, pathname `rename` regression, `EROFS`/`EBADF` dir-sync suppression |

```text
unit        43 passed   0 failed
e2e        160 passed   0 failed
ALL PASSED (build)                                    make check (2m01.9s)
unit        43 passed   0 failed
e2e        160 passed   0 failed
ALL PASSED (build/san)                                make sanitize (1m57.8s)
check-data: T-Drive (10.1M), GeoLife (24.9M), USGS (4.8M), Porto (83.4M),
            AIS (3 days + 4-run merge), OSM (3 GPX), OpenSky (2 hours),
            GBIF (500k rows + download.json), NYC (668.5M = DuckDB): ALL PASSED (0 skipped)
Linux GCC 12 -Werror (rust:1-slim-bookworm, read-only): gcc ok on geo.c, import.c, build.c, tilefile.c, area.c, main.c
--- tests/validate/step-0a.sh … step-12.sh: ALL PASSED (final binary)
--- tests/validate/step-13.sh: all 20 .gpt files (5,595 tiles, zoom 0–24) = step 12 byte for byte;
    Porto bench immediately after 60+ GB tile scan hit cold page fault (129.56 ms p99);
    immediate warm rerun of `build/gpstiles bench build/validate/porto.gpt`: z10 9.62/12.35, z11 8.94/13.35, z12 12.68/18.02, z13 17.77/21.52 ms (< 50 ms)
--- tests/validate/step-19.sh
  ok  DESIGN §12.8 and TESTING §9 match tools/review.sh for steps 19–23 (2 DESIGN rows + 1 TESTING row each)
  ok  README cites prior art (e-n-f/datamaps and ClickHouse/adsb.exposed) and src/render.c#L25 declares count_cell()
  ok  parity: 30 cluster boxes (= 2a15d22 = Python slow count & full CSV), 8 PNGs + dense 300k tile (= 2a15d22 = Python pixels), and T-Drive (4 boxes + world PNG)
  ok  OSM Berlin (2.68B pts, DESIGN §13): count=3629351 searches=2084 probes=18593 vs 2a15d22 count=3629351 probes=134087
  ok  fsync durability (import, build, render; abs + rel paths): FSYNC(REG, full) -> RENAMEAT(pinned dir) -> FSYNC(DIR, target=1, tmp=0) · file EIO/EINVAL abort pre-rename · dir EIO/EROFS/EBADF fail cleanly · dir EINVAL tolerated
```

## Review (Codex)

Run with `tools/review.sh 19` (read-only, fresh context). Files in `.review/step-19/`.

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | High #1, `src/main.c:304`: `dir_sync_unsupported()` suppressed `EROFS` (ext4 journal abort) and `EBADF` | Fixed: allow only `EINVAL`/`ENOTSUP`/`EOPNOTSUPP`; added `EROFS`/`EBADF` → exit 1 shim tests |
| 1 | Medium #2, `src/main.c:354`: directory opened late by pathname (rotation/symlink TOCTOU) | Fixed: open `dir_fd` upfront in `open_temp_beside` and pin `openat`/`fstatat`/`renameat`/`unlinkat`/`fsync` |
| 1 | Medium #3, `src/area.c:78`: `comparisons` summed formula `bound_steps(hi - lo)` (19,487) instead of actual probes (18,593) | Fixed: added `tilefile_lower_bound_counted`, deleted `bound_steps`, verified exact 18,593 vs 134,087 |
| 1 | Medium #4, `tests/validate/step-19.sh:34`: parity built `c0a5a0b` instead of pre-step-19 `2a15d22` | Fixed: pinned to `2a15d22` |
| 1 | Medium #5, `test_area.c:234`, `test_tilefile.c:160`: oversized static arrays hid `points[n]` from ASan | Fixed: exact-sized `malloc(BUILD_HEADER_SIZE + 8 * n)` buffers (proven by B4) |
| 1 | Medium #6, `step-19.sh:220`, `test_build.py:391`: shim missed rename order and relative paths | Fixed (R1 + post-R2): interpose `renameat` with `F_GETPATH` on both dir fds + check `target=1, tmp=0` on `FSYNC DIR` + run all fault loops on both `abs_cmds` and `rel_cmds` |
| 1 | Medium #7, `docs/DESIGN.md:676`: over-claimed macOS power-loss durability for POSIX `fsync` | Fixed (R1 + post-R2): kept portable POSIX `fsync(2)`, documented exact macOS `man 2 fsync` OS-crash/power-loss caveat in DESIGN §9.1 and error message `"written, but directory sync failed"` |
| 1 | Low #8–#11 (`test_review_script.py`, `step-19.sh` proxy, `B=build`, server cleanup) | Fixed (R1 + post-R2): tested steps 19–23 with 2 DESIGN + 1 TESTING rows, `ProxyHandler({})`, `B=build`, `try/except` around `start_server` |
| 2 | High New #1, `src/main.c:322,330`: `AT_SYMLINK_NOFOLLOW` dropped `0600` permissions when replacing a symlink to a private file | Fixed post-R2: `fstatat(dir_fd, base, &old, 0)` (explicit non-`ENOENT` error handling); covered in `test_import.py` and `test_build.py` |
| 2 | Medium New #2, `src/main.c:741,949,965`: `render` and `build` validated output after input work; alias check not pinned to `dir_fd` | Fixed post-R2: pin/validate output and check `same_file_at` before input work; order tested in `test_build.py` |
| 2 | Medium New #3, `src/main.c:756,762`: default `build` sort scratch re-resolved pathname | Fixed post-R2: `open_run_file(tmp.dir_fd, default_tmp)` uses `openat` + `unlinkat` on pinned `dir_fd` |
| 2 | Medium New #4, `step-19.sh:278,379`: shim accepted plain `rename` and ignored `renameat` dir fds | Fixed post-R2: require `RENAMEAT` with both dir fds matching `expected_dir`; added live directory-rotation test in `test_build.py` |
| 2 | Medium New #5, `test_render.c:243`, `step-19.sh:150`: 500-pt / 10k-pt fixtures missed `count_cell`'s 262,144 split threshold | Fixed post-R2: 300,000-pt exact-sized unsorted ASan test (proven by B9) + 300,000-pt dense tile decoded pixel-for-pixel via `tile_rules.py` |
| 2 | Medium New #6, `docs/DESIGN.md:688`: Step 22 indexed PNG cannot hold > 256 colors (counts 1..1,000 give 288 opaque colors) | Fixed post-R2: specified automatic RGBA fallback above 255 distinct colors in DESIGN §12.8 & TESTING §9 |
| 2 | Low New #7–#9 (`area.c:63` unified `search_bound`, `main.c:387` `left_behind` on setup `unlinkat` failure, `step-19.sh:30` dynamic `count_cell` anchor) | Fixed post-R2 |

Left for the developer to decide: none.

## Review (Claude skeptic & Fable security auditor, separate agents)

| Round | Agent & Finding (severity) | What happened |
|---|---|---|
| 1 | Claude Opus 5.5 (M1–M4, L1–L8): late dir open, macOS `fsync` wording, oversized ASan arrays, independent Python oracle + PNG parity in `step-19.sh`, `README.md:16` `#L38` → `#L25`, `test_tilefile.c:185` double `check_rand()`, `test_area.c` SE cluster left `end == count`, `DESIGN.md` diagrams & `AGENTS.md` sync | All fixed (inner-quadrant cluster tests both `lo` and `hi` narrowing; `#L25` fixed; diagrams re-baked; `review.sh` & `AGENTS.md` updated) |
| 1 | Claude Fable 5.2 (M1–M5, L1–L9): `EROFS`/`EBADF`, macOS `fsync`, upfront dir open, prove DIR fsync after rename, false `datamaps` external-merge-sort/OSM claims in `README.md`, `SIG_SETMASK` signal-mask restoration, `limit=10000`, `ProxyHandler({})` | All fixed (Fable L2 global `SIG_IGN` on `SIGPIPE` rejected by Judge to preserve standard exit `141`) |
| 2 | Claude Opus 5.5 (N1 medium, N2–N4 low): `test_render.c` `n=500` missed dense split; macOS OS-crash wording; symlink-to-folder/`0600` consistency; reproducible OSM Berlin oracle script + minor nits | All fixed post-R2 (`n=300,000` dense ASan test, `fstatat(..., 0)`, committed `tests/data/osm_berlin.py`, wording/nits fixed) |

## Review (Gemini Carbon Judge & Gemini Neon Sign-Off)

| Round | Agent & Role | Outcome |
|---|---|---|
| Pre-build | Gemini 4 Neon High (Spec & Verification Architect) | Caught hidden `test_review_script.py:192` Step 21 failure before editing, designed `0o300` test & poisoned-outside sentinel test |
| Post-R1 | Gemini 4 Carbon (Independent Judge) | Deduplicated 37 Round 1 findings → 13 Must-Fixes, ruled on POSIX `fsync` vs `F_FULLFSYNC`, full `openat`/`renameat`/`unlinkat`, actual probe counting, Mermaid re-baking, and surfaced 3 blind spots (`-o dir/`/`./..`, `renameat` shim hook, `render_tile` ASan test) |
| Post-R2 | Gemini 4 Neon (Final Sign-Off Reviewer) | Independently verified all 14 post-Round-2 fixes against `git diff HEAD`, `step-19.sh`, and `osm_berlin.py` — **`SIGN-OFF: PASS`** (zero new bugs or regressions) |

**After both second rounds** (Codex's 2-round cap, `TESTING.md §12.8`): every Codex Round 2 and Opus Round 2 finding was fixed, verified by Gemini 4 Neon (`SIGN-OFF: PASS`), compiled cleanly under Linux GCC 12 `-Werror`, and re-tested with `make check`, `make sanitize`, `make check-data`, `step-0a.sh`–`step-13.sh`, `step-19.sh`, and scratch-copy deliberate break B9.

## Proof the tests catch bugs

Every deliberate break was made in a throwaway scratch copy in `/tmp` (deleted immediately afterwards).

| # | Deliberate break (in a scratch copy) | Test that failed |
|---|---|---|
| B1 | `src/area.c`: search `[0, count)` globally instead of narrowed parent slice | `parent_narrowing_reduces_binary_search_comparisons` (`st.comparisons < 300`; all pre-step-19 tests stayed green) |
| B2 | `src/area.c`: narrow `lo` only, pass `count` as `hi` | `parent_narrowing_reduces_binary_search_comparisons` (`st.comparisons < 300`, proving inner-quadrant cluster tests `hi` narrowing too) |
| B3 | `src/tilefile.c`: ignore caller's `lo` (`lo = 0`) in `tilefile_lower_bound_counted` | `lower_bound_searches_only_the_given_subrange` (`expected 500 got 50`) |
| B4 | `src/tilefile.c`: off-by-one read of `points[hi]` when `lo == hi == count` | `make sanitize` unit suite: `ERROR: AddressSanitizer: heap-buffer-overflow` (exit `-6`, proving exact-sized `malloc`) |
| B5 | `src/area.c`: drop `lo_k == k` check (blindly reuse `lo` across skipped child) | `parent_narrowing_edge_cases_and_unsorted_safety` (`area_count(&tf, &west): expected 130 got 195`) |
| B6 | `src/main.c`: move `sync_fd(tmp->dir_fd)` BEFORE `renameat()` | `step-19.sh` shim trace: `FSYNC DIR 0 1` appeared before `RENAMEAT` with `target_exists=0, tmp_left=1` |
| B7 | `src/main.c`: restore `EROFS` inside `dir_sync_unsupported()` | `step-19.sh` check 5c (`FSYNC_FAIL_DIR=EROFS` exited `0` instead of `1`) |
| B8 | `src/main.c`: call `sync_fd(fileno(tmp->fp))` BEFORE `fflush(tmp->fp)` | `step-19.sh` check 5a (`FSYNC REG 0` instead of `352` bytes) |
| B9 | `src/render.c`: pass `cut[k + 1] + (k == 3 ? 1u : 0u)` in `count_cell` dense split | `make sanitize` unit suite (`unsorted_file_never_reads_past_its_end`): `ERROR: AddressSanitizer: heap-buffer-overflow` (exit `-6`) |

The code was restored exactly afterwards: yes (real tree was never modified during proofs).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `make check && make sanitize` | `ALL PASSED (build)` and `ALL PASSED (build/san)` | `unit 43 passed 0 failed`, `e2e 160 passed 0 failed` under both |
| `bash tests/validate/step-19.sh` | 5 `ok` lines: Stage 6 rows, README prior art + `#L25`, parity vs `2a15d22` & Python, OSM Berlin `18,593` vs `134,087` probes, `fsync`+`renameat` order & fault injection | All 5 `ok` lines passed (exact output in Tests above) |
| `python3 -I -B tests/data/osm_berlin.py` | `count=3629351` (scans 167,652,619 pts in tile `5/17/10`) | `3,629,351` (plus fast smoke test on T-Drive `116.55,40.03,116.65,40.10` → `239,864`) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `make deploy` | (pending developer approval) | |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (Orchestrator + Builder) | Coordinated multi-model design council, implemented all Step 19 C/test/doc changes, ran all benchmarks, verification suites, Linux GCC check, and all 9 deliberate bug-catching proofs |
| Claude Opus 5.5 | Pre-build C11 durability/narrowing architect; adversarial Skeptic Reviewer (Rounds 1 & 2) |
| Claude Fable 5.2 | Round 1 Security, Shell & Spec Auditor (caught `EROFS`, `datamaps` merge-sort claim, `SIG_SETMASK`, DIR-after-rename gap) |
| Codex CLI | Pre-build edge-case reviewer; official `tools/review.sh 19` Reviewer (Rounds 1 & 2; caught `EROFS`, `dir_fd` TOCTOU, actual probe count, `2a15d22` baseline, symlink `0600`, Step 22 >256-color RGBA fallback) |
| Gemini 4 Neon | Pre-build Stage 6 Spec & Verification Architect; independent Post-Round-2 Sign-Off Auditor (`SIGN-OFF: PASS`) |
| Gemini 4 Carbon | Independent Round 1 Judge resolving architectural calls and finding 3 blind spots (`-o dir/`/`.`/`..`, `renameat` shim hook, `render_tile` ASan test) |

## Decisions
- **Portable POSIX `fsync(2)` over Darwin `F_FULLFSYNC`:** Kept `src/main.c` strictly under `_POSIX_C_SOURCE 200809L` (avoiding `_DARWIN_C_SOURCE` header divergence and ~1,000 NVMe flush stalls across `make check`/`make sanitize`) and documented macOS's `man 2 fsync` OS-crash/power-loss limitation plainly in `DESIGN.md` §9.1.
- **Upfront parent-dir open (`O_RDONLY | O_DIRECTORY`) & `dir_fd`-pinned operations:** Fails fast on unreadable (`0o300`) output folders before hours of sorting and eliminates directory-rotation/symlink TOCTOU between temp creation, default build run file, `renameat`, `unlinkat`, and `fsync`.
- **Stage 6 roadmap approved by developer (2026-12-16):** Supersedes Stage 4's v1-only "no time column" decision (§12.6) for v2 `.gpt2` (Steps 20–23), while keeping v1 `.gpt` backwards-compatible. Step 22 specifies automatic RGBA fallback above 255 distinct non-empty colors so pixel parity with v1 always holds.
- **1-line `AGENTS.md:35` sync:** Updated `§12.2–§12.7, stages 1–5` → `§12.2–§12.8, stages 1–6` so future builders follow Stage 6.

## Not verified
- **Full `tests/validate/step-14.sh` through `step-18.sh` regeneration (~75 min):** Because `build/gpstiles` was rebuilt, `lib.sh` would re-decompress and rebuild NYC (24 Parquet), AIS (151 zips), OSM (22 GB `tar.xz`), OpenSky (24 tars), and GBIF (161 GB zip) into `build/validate/`. All 5 datasets WERE verified end-to-end against DuckDB/`awk`/Python in `make check-data` on the final binary, and `step-13.sh` verified rendered PNG byte-parity across all 20 `.gpt` files in `build/validate/` and `data/build/`.
- **`step-13.sh` Porto `bench` inside the full loop:** Passed all 5,595 tiles across 20 `.gpt` files byte-for-byte, then hit cold page-cache eviction (`129.56 ms` p99 at z11) right after scanning ~60 GB of other datasets (unlike `step-15..18.sh`, `step-13.sh` does not run `cat "$PORTO_GPT" > /dev/null` before `bench`). Immediate warm rerun of `build/gpstiles bench build/validate/porto.gpt` measured `20.54 ms` / `21.52 ms` worst p99 at zooms 0–13 (< 50 ms).
- **Linux runtime durability interpose & full Linux e2e suite:** Verified Linux GCC 12 `-std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` compilation in `rust:1-slim-bookworm` (`geo.c`, `import.c`, `build.c`, `tilefile.c`, `area.c`, `main.c`), but the `step-19.sh` section 5 `__DATA,__interpose` shim is macOS-only and full Linux `make check`/`make sanitize` runs on GitHub Actions CI after push.
- **macOS power-loss durability (`F_FULLFSYNC`):** Not implemented by design (documented in `DESIGN.md` §9.1).

## Next
- Step 19 approved and committed; deploy locally (`GPSTILES_PORT=8090 make deploy`), then begin **Step 20** (`.gpt2` unified out-of-RAM compressed format: superblocked `FOR-64` + CRC32 + sparse dense-tile pyramid + pure `pread()` + parallel radix sort, v1 `.gpt` backwards-compatible).

# Step 38: Opt-In Disjoint Time-Epoch Segments, `.gpsm` Manifest, `dsview` Hot-Reload & `merge` (`v3.0.0`)

## Summary

| | |
|---|---|
| **Built** | Opt-in append / retention / rolling-window storage layout (keeping single-file `.gpt2` monolith as the default per Step 35's binding ABBA proof): `GPT2_FLAG_EPOCH_SLOT` (`1u << 1`) aligned epoch-slot `.gpt2` builder (`gpstiles build --grid ANCHOR:STEP [--slot K]`) with `min_bucket` open-time rank verification and equal-code bucket-order enforcement in [`src/gpt2.h`](../../src/gpt2.h), [`src/gpt2.c`](../../src/gpt2.c), [`src/build.h`](../../src/build.h), [`src/build.c`](../../src/build.c), [`src/wm.c`](../../src/wm.c), [`src/verify.c`](../../src/verify.c), and [`src/tilefile.{h,c}`](../../src/tilefile.h); 100% pure-C `.gpsm` manifest format (`GPSMAN1\0`, `K <= 64` strictly disjoint segments, `O_NOFOLLOW` `openat` security, POSIX `fcntl(F_SETLKW)` per-directory serialization, stage-then-verify atomic commits, cross-manifest `gc`, streaming zero-sort M-way `merge --compact` / `merge -o OUT.gpt2`, global-order exports, shared request-wide polygon budgets) in [`src/manifest.h`](../../src/manifest.h) and [`src/manifest.c`](../../src/manifest.c); live `dsview` atomic hot-reload (`CONN_RELOAD_WAIT` parking, off-reactor view teardown, `blkcache_clear` overflow purge, `RLIMIT_NOFILE` preflight & `reload_reserved_fds` accounting, per-segment stat/ctime verification) in [`src/server.h`](../../src/server.h), [`src/server.c`](../../src/server.c), [`src/cache.{h,c}`](../../src/cache.h), [`src/area.{h,c}`](../../src/area.h), and [`src/main.c`](../../src/main.c); WASM multi-file `.gpsm` drop & handle health probing in [`wasm/gpsw.c`](../../wasm/gpsw.c), [`wasm/exports.txt`](../../wasm/exports.txt), [`wasm/worker.js`](../../wasm/worker.js), and [`wasm/index.html`](../../wasm/index.html); updated spec, Python reference oracle (`86/86` golden vectors), 7th libFuzzer target (`fuzz_manifest`), fault-injection sweeps, unit/E2E/WASM/CI suites in [`docs/FORMAT.md`](../../docs/FORMAT.md), [`tools/format_ref.py`](../../tools/format_ref.py), [`tools/gen_golden_format.py`](../../tools/gen_golden_format.py), [`tests/fuzz/fuzz_manifest.c`](../../tests/fuzz/fuzz_manifest.c), [`tests/fault/test_fault.c`](../../tests/fault/test_fault.c), [`tests/unit/test_manifest.c`](../../tests/unit/test_manifest.c), [`tests/e2e/test_manifest.py`](../../tests/e2e/test_manifest.py), [`tests/wasm/conformance.mjs`](../../tests/wasm/conformance.mjs), [`tests/validate/step-38.sh`](../../tests/validate/step-38.sh), and [`.github/workflows/linux.yml`](../../.github/workflows/linux.yml) |
| **Status** | approved (user-approved **Option A**: opt-in disjoint epoch segments keeping single-file `.gpt2` monolith as default) |
| **Blocked on** | nothing (Step 39 bare-metal Linux NVMe + EBS gp3 benchmarks and `v3.0.0` release tagging/PyPI publish await physical Linux hardware / explicit user confirmation) |
| **Date** | 2026-12-22 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Multi-model read-only reviews across 3 model families: Round 1 (Gemini Helium XHigh, Codex CLI, Claude `fable-5.2` `xhigh`) + Round 2 (Gemini Helium XHigh, Claude `opus-5.5` `xhigh`, Codex CLI) |

## Design & Architecture

### 1. Opt-In Epoch-Slot `.gpt2` (`GPT2_FLAG_EPOCH_SLOT = 1u << 1`)
- Single-file `.gpt2` remains the default format (`flags & GPT2_FLAG_EPOCH_SLOT == 0`).
- Passing `gpstiles build --grid ANCHOR:STEP [--slot K]` pins all points to a single 65,536-bucket slot on grid `(ANCHOR, STEP)` (with exact negative floor division for pre-1970 slots), writes `(grid_anchor, slot_index, t_data_min)` into reserved header offsets `[380..404)`, and rejects empty or cross-slot inputs (`BUILD_BAD_GRID_SLOT`).
- `gpt2_open_fd()` verifies `min_bucket` extrema via 2 `O(log U)` WM rank queries (`below == 0 && at_min > 0`) at open time so forged `t_data_min` cannot silently prune real points; `wm_open()` verifies `at_max > 0 && above == 0` whenever `max_bucket < 2^wm_bits - 1` while preserving lazy full-domain verification; `gpt2_writer_push_timed()` and `src/verify.c` (`vr_verify_equal_code_buckets`) both enforce nondecreasing timestamp buckets across equal Morton code runs.

### 2. `.gpsm` Binary Manifest & Atomic Durability (`src/manifest.{h,c}`)
- **Wire format (`GPSMAN1\0`, `docs/FORMAT.md` §6):** 512-byte CRC-32-protected header + `K` (`1 <= K <= 64`) 128-byte entries sorted strictly ascending with pairwise disjoint quantized intervals (`entry[i].slot_index >= entry[i-1].slot_index && entry[i].t_data_min_q > entry[i-1].t_data_max_q`), global merged bounds/view/max_pixel stats, and strict basename grammar `[A-Za-z0-9._-]` ending in `.gpt2`.
- **Safe opening & durability:** All segments open strictly through pinned `dir_fd` via `openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)` + `S_ISREG` + exact size/fingerprint/grid/slot/time-span validation. All mutating commands (`manifest add`, `manifest drop`, `manifest gc`, `merge --compact`) serialize per directory with an exclusive POSIX `fcntl(F_SETLKW)` write lock on `.gpstiles-manifest.lock`, stage manifest-owned temps at mode `0600` (`<base>.mtmp-XXXXXX`), verify staged segments via full `tilefile_verify_fd()` before publication (replacing corrupt on-disk orphans rather than reusing unverified files), preserve private file permissions across compaction (`seg_mode &= st_mode & 0666`), and never unlink pre-existing or post-rename (`-2`) segments on rollback.
- **Cross-manifest `gc` & clobber refusal:** `manifest gc` scans every `*.gpsm` in `dir_fd` (including hidden manifests, failing closed on any `readdir`/parse error) and tracks both filenames and `(dev, ino)` (handling case-insensitive volumes) before unlinking unreferenced owned segments or stale `.mtmp-XXXXXX` files. `render -o` and `merge -o` check `manifest_dir_refuses_clobber()` under `manifest_dir_lock(out_dfd)` before atomic rename.
- **Zero-sort streaming M-way `merge`:** Streams up to 64 `.gpt2`/`.gpsm` inputs in global `(code, ts_sec)` order directly into `gpt2_writer`, respecting `--tmp DIR` (unlinked scratch inside `--tmp` or output dir), rejecting mismatched step/epoch phases without explicit `--grid A:S`, preserving raw `t_data_min`/`t_max` strictly on identical-grid same-slot compaction without quantized-stream underflow, and verifying openability before final rename.
- **Query parity & shared polygon budget:** Tile counts/PNG/diff/`.counts`, `/count`, power-of-two cross-slot `/histogram`, `/hotspots`, global-order `/export.csv`, and `?poly=` (sharing ONE request-wide `area_poly_limits` budget across all `K` segments with on-demand `sys_realloc` interval growth) produce bit-for-bit identical results to monolith `.gpt2`. Direct epoch-slot `.gpt2` and 1-entry `.gpsm` both report `t_data_min_q` as `time.min`.

### 3. Live `dsview` Hot-Reload & WASM Multi-File Drop (`src/server.c`, `wasm/`)
- Each served `.gpsm` holds a refcounted immutable `struct dsview` with pinned `dir_fd`, per-view stat baselines (`man_last_stat`, `seg_last_stats`), mutex-protected `purge_ring[256]` (falling back to `blkcache_clear()` on overflow and draining before close), and off-reactor teardown via `reload_worker_main`'s retire list.
- Inode replacement on `MANIFEST.gpsm` parks new requests in `CONN_RELOAD_WAIT` (preserving original deadlines and closing expired waiters on wakeup), atomically prepares replacement `/api/datasets` JSON+ETag before view swap, enforces `live_view_fds + reload_reserved_fds + 65 <= fd_manifest_budget`, latches only invalid manifest wire bytes while retrying transient I/O or partial/mismatched companions with 250 ms backoff, and preserves `K=64` reactor-inline `304` (`p50 = 0.0848 ms`, `0` chunk reads, `0` PNG encodes).
- `wasm/worker.js` and `wasm/index.html` support multi-file `.gpsm` + companion `.gpt2` drops, retain & probe both manifest and segment `File` handles across all routes (including `/api/datasets` and `/api/datasets/:id`), close replaced duplicate IDs cleanly, and exclude matched companion indices on both success and failure so failed manifest drops never pollute standalone datasets or OPFS.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/gpt2.{h,c}`, `src/build.{h,c}`, `src/tilefile.{h,c}`, `src/wm.c`, `src/verify.c` | changed | `GPT2_FLAG_EPOCH_SLOT` (`--grid`/`--slot`), `min_bucket`/`max_bucket` open rank guards, equal-code bucket-order enforcement in writer & verifier |
| `src/manifest.{h,c}` | added | `.gpsm` parser/encoder, `openat` `O_NOFOLLOW` open/stat/header verification, multi-segment query/polygon/export engine, locked atomic `add`/`drop`/`gc`/`merge --compact`/`merge -o`, clobber refusal |
| `src/area.{h,c}`, `src/cache.{h,c}` | changed | `area_poly_walk_budget` shared budget writeback + dynamic interval growth (`sys_realloc`), `blkcache_clear()` overflow fallback |
| `src/server.{h,c}`, `src/main.c` | changed | `dsview` refcounted hot-reload, off-reactor retire, `reload_reserved_fds`, per-segment stat/ctime checks, CLI `build --grid/--slot`, `manifest add/drop/gc`, `merge`, transparent `.gpsm` `info/verify/count/render/serve`, `RLIMIT_NOFILE` preflight |
| `wasm/gpsw.c`, `wasm/exports.txt`, `wasm/worker.js`, `wasm/index.html` | changed | WASM `_gpsw_manifest_filenames` / `_gpsw_open_manifest`, manifest handle retention/probing across all routes, index-exact companion exclusion |
| `docs/FORMAT.md`, `tools/format_ref.py`, `tools/gen_golden_format.py`, `tests/golden/format/*` | changed/added | `.gpsm` & `GPT2_FLAG_EPOCH_SLOT` frozen spec, Python oracle, 28 new golden vectors (`86/86` total) |
| `tests/fuzz/fuzz_manifest.c`, `tests/fuzz/{fuzz_targets.h,replay.c}`, `tests/fuzz/corpus/manifest/*`, `tools/fuzz.sh` | added/changed | 7th libFuzzer target (`manifest`) wired into replay & soak plan |
| `tests/unit/{test_manifest.c,test_format_golden.c,test_area.c,main.c,suites.h}`, `tests/fault/test_fault.c`, `tests/e2e/test_manifest.py`, `tests/wasm/conformance.mjs` | added/changed | Unit parity/edge/shared-budget tests, >=1,000-fault manifest atomic commit & fd-leak sweeps, 50-commit reload storm, 6-case per-segment mutation matrix, `K=64` latency, `RLIMIT_NOFILE`, WASM conformance |
| `Makefile`, `tests/validate/{step-37.sh,step-38.sh}`, `.github/workflows/linux.yml`, `README.md`, `docs/SIZE-LEDGER.md`, `docs/steps/{step-38.md,README.md}` | added/changed | Cold `-Os` config stamp & `area.o`/`countswire.o`/`import.o` cold rules, Step 38 validator + CI cap `481,872 B`, `README.md` anchors & docs |

## Review (3 Model Families, 2 Rounds Read-Only)

| Round / Reviewer | Findings | Resolution |
|---|---|---|
| R1 Gemini Helium XHigh (`2H / 8M / 7L`) | Missing `min_bucket` open rank verify; `manifest_verify_open_headers` skipped entries CRC; `area_poly_walk_budget` `max_wm_positions` writeback; `purge_ring` overwrite; `reload_worker` TOCTOU stat/backoff; `CONN_RELOAD_WAIT` deadline reset; `wasm` handle/leak gaps | All fixed in Round 1 Batches 1–5 |
| R1 Codex CLI (`7H / 19M / 18L`) | Dir lock missing across writers/GC; cross-manifest GC safety; compaction rollback unlinking existing dst; in-place dir alias; `render`/`merge` clobber; `0600` staging & perms; stage-then-verify `add`; `FI_ALLOC` fd leak; retained-view rechecks; atomic `/api/datasets` rebuild; off-reactor `dsview` teardown; `--tmp DIR`; dynamic poly interval growth; `bytes_out` `fstat`; `format_ref` bounds; `step-38.sh` parity & digest pin | All fixed in Round 1 Batches 1–5 (remaining partial items closed in Round 2 below) |
| R1 Claude `fable-5.2` `xhigh` (`0H / 4M / 16L`) | Compaction rollback; writer lock; transient reload latch; `fi_assert_no_tmp` checked `.tmp.` instead of `.tmp-` | All fixed (and proved non-vacuous in Deliberate Break #1) |
| R2 Gemini Helium XHigh (`1H / 5M / 7L`) + Claude `opus-5.5` `xhigh` (`1H / 6M / 6L`) + Codex CLI (`6H / 14M / 10L`) | **R2 Highs:** (1) `merge_gpt2_stream` raw `t_data_min` vs quantized stream underflow (`bucket 17476`) & single-bucket/`--grid 0:1` invalid header; (2) `gc` `.tmp-` prefix collision, hidden manifests, `readdir` error & case-insensitive `(dev,ino)` refs; (3) in-place compact double-open race; (4) `render`/`merge` concurrent publish clobber race; (5) `merge --compact` `0600 -> 0644` perm widening; (6) `man_check_existing_seg` & singleton copy full `tilefile_verify_fd` check. **R2 Mediums/Lows:** phase-mismatched default merge rejection; `verify.c` equal-code bucket order (`vr_verify_equal_code_buckets`); `wm_open` `max_bucket` occupancy check (`max_bucket < domain_max`); direct-vs-manifest `time.min` parity (`es.t_data_min_q`); transient retry on segment errors (`EAGAIN`) + immediate `reload_again`; off-reactor retained-view ctime rotation; `reload_reserved_fds`; expired `CONN_RELOAD_WAIT` closure; manifest bbox `export_recheck_file` fail-closed `500`; `dsview_destroy_now` purge drain + `blkcache_clear` overflow; read-only input compact & `gc --dry-run` lockless; FIFO `O_NONBLOCK` in `add`; `FORMAT.md` `fcntl(F_SETLKW)`; WASM `/api/datasets` & `/api/datasets/:id` handle probe + index-exact companion exclusion; `test_fault.c` full `0..255` fd scan & identical-dst Op 3 compaction; `step-38.sh` immutable image ID | Every High, Medium, and actionable Low fixed and re-verified across `make check`, `make sanitize`, `make tsan`, and `STEP38_REQUIRE_ALL=1 step-38.sh`. (Note: post-rename dir-sync `-2` continues to return CLI exit non-zero `-1` after preserving committed segments on disk with `"directory sync failed"` message so callers never treat an unsynced directory as silently durable.) |

## Proof the tests catch bugs

All 3 deliberate breaks were applied in an isolated `/tmp` scratch copy (real repo tree untouched):

| Deliberate break (in `/tmp` scratch copy) | Test that failed |
|---|---|
| 1. Remove `(void)unlinkat(dir_fd, tmp_name, 0)` on `sys_renameat` failure in `src/manifest.c:man_write_atomic_at` | `build/tests/fault_unit` (`exit=1`): `FAIL test_fault [man_add N=2 sticky=0]: leaked temp file in manifest directory after fault` |
| 2. Pass `raw_t_min_all` instead of `t_min_q_all` to `wm_choose_params()` in `src/manifest.c:merge_gpt2_stream` (re-introducing R2 High #1) | `build/tests/unit` (`exit=1`): `FAIL tests/unit/test_manifest.c:612 manifest_merge_edge_cases_and_verify` (`check failed: tmin == 120 && tmax == 120 + INT64_C(20000) * 60 && tstep == 60u`) |
| 3. Reset `rem` per segment (`struct area_poly_limits fresh = rem;`) in `src/manifest.c:manifest_poly_query_limits` | `build/tests/unit` (`exit=1`): `FAIL tests/unit/test_manifest.c:457 manifest_three_way_parity` (`check failed: lst == AREA_LIMIT`) |

The code was restored exactly afterwards: yes (isolated `/tmp` scratch copy deleted on exit; real working tree untouched).

## Verification Output
- `STEP38_REQUIRE_ALL=1 bash tests/validate/step-38.sh`: **`STEP 38 VALIDATION PASSED`** (0 skips):
  - Step 19 standalone `area.o` link & Step 30 `README.md` code anchors: **PASS**
  - Independent Python `format_ref.py`: **`86/86 golden vectors passed`** (both `python3` and `/usr/bin/python3`)
  - 3-way HTTP parity (monolith vs multi-seg `.gpsm` vs `merge --compact` + cross-slot Python oracle): **PASS**
  - `K=64` raw-socket keep-alive inline-304 latency: **`p50 = 0.0848 ms`, `p95 = 0.1086 ms`** (`550` inline 304s, `0` chunk reads, `0` PNG encodes, `<= 0.1 ms` target)
  - `make wasm` + Node conformance (`74` golden + `2,000` queries incl. `.gpsm`): **`249,826 B <= 409,600 B`** (`+159,774 B` headroom)
  - 3-platform stripped size gates (`GLIBC <= 2.28`):
    - `macos-arm64`: **`517,976 B / 524,288 B`** (`+6,312 B` headroom)
    - `manylinux_2_28-aarch64`: **`461,512 B / 524,288 B`** (`+62,776 B` headroom, `ceiling_gap = 14,888 B >= 8,192 B`, `loads = 2`)
    - `manylinux_2_28-x86_64`: **`477,888 B / 481,872 B`** (`+3,984 B` headroom; `+16,496 B` delta vs Step 37 `461,392 B`, `<= +20,480 B` cap)
- `make check`: `unit 116 passed 0 failed` · `fuzz-replay 372 inputs across 7 targets passed (gpt2_verified=14 wm_open=37 http_ok=23 counts_ok=6 manifest_ok=3)` · `fault-inject 4398 sweeps (4736 faults injected) — 100% exact or clean error` · `e2e 233 passed 0 failed` · **`ALL PASSED (build)`**
- `make sanitize` (ASan + UBSan): `unit 116 passed 0 failed` · `fuzz-replay 372 passed` · `fault-inject 4398 sweeps (4736 faults injected)` · `e2e 233 passed 0 failed` · **`ALL PASSED (build/san)`**
- `make tsan` (ThreadSanitizer): `unit 116 passed 0 failed` · `fuzz-replay 372 passed` · `fault-inject 4398 sweeps (4736 faults injected)` · `e2e 233 passed 0 failed` · **`ALL PASSED (build/tsan)`** (zero data races across 50-commit hot-reload storm)
- Regression validators:
  - `STEP30_SKIP_DOCKER=1 bash tests/validate/step-30.sh`: **`STEP 30 VALIDATION PASSED`** (native reproducible release + `.sha256` + README anchors green)
  - `bash tests/validate/step-35.sh`: **`STEP 35 VALIDATION PASSED`** (incl. Linux `-DGPSTILES_ENABLE_WILLNEED` on `arm64` & `x86_64`)
  - `STEP37_SKIP_DOCKER=1 STEP37_SKIP_POSTGIS=1 bash tests/validate/step-37.sh`: **`STEP 37 VALIDATION PASSED`**
  - `make deploy-test`: **`DEPLOY-TEST PASSED`** (21/21 launchd install/rollback/restart checks green)

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`477,888 B`** (`+16,496 B` vs Step 37 `461,392 B`, `+3,984 B` under Step 38 `481,872 B` cap, `+46,400 B` under `524,288 B` hard ceiling)
- `manylinux_2_28-aarch64`: **`461,512 B`** (`+120 B` vs Step 37 `461,392 B`, `ceiling_gap = 14,888 B >= 8,192 B`, `+62,776 B` under `524,288 B`)
- `macos-arm64`: **`517,976 B`** (`+53,568 B` vs Step 37 `464,408 B`, `+6,312 B` under `524,288 B`)
- `wasm/dist/gpstiles.wasm`: **`249,826 B`** (`244.0 KiB <= 400 KiB` cap)

## Not verified
- **Step 39 (bare-metal Linux NVMe + EBS gp3 benchmarks):** Deferred by developer preference to physical Linux hardware at the very end.
- **Multi-hour libFuzzer soak on the new `fuzz_manifest` target:** `fuzz_manifest` is compiled and replayed cleanly across its seed corpus in `make check`/`make sanitize`/`make tsan` and wired into `tools/fuzz.sh` soak workers, but a dedicated 24 CPU-hour soak run has not been executed yet.
- **Real-world multi-GB `.gpsm` soak on 668M NYC / 1.2B AIS datasets:** Multi-segment query parity, `K=64` inline 304 latency, 50-commit hot-reload storms, and 4,398 fault sweeps are verified on synthetic fixtures; billion-scale real-data `.gpsm` ingestion is deferred alongside Step 39 bare-metal benchmarks.
- **Live GitHub Actions CI run for Step 38:** Runs automatically upon push to `origin/main`.
- **Release tagging (`v3.0.0`) & PyPI / GitHub Releases publication:** Held pending explicit developer confirmation.

## Next
- Commit & push Step 38 (`step 38: opt-in disjoint epoch segments, .gpsm manifest, dsview hot-reload, and merge`) and deploy locally to `http://127.0.0.1:8090/`.
- When ready for the final milestone: run **Step 39** (bare-metal Linux NVMe + EBS gp3 benchmarks) and confirm before tagging/publishing `v3.0.0`.

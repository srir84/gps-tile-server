# Step 37: Exact Single-Polygon `GET ?poly=` Analytics (`v3.0.0`, `0 B` Format Change)

## Summary

| | |
|---|---|
| **Built** | Exact C11 integer single-polygon query engine (`GET ?poly=lon0,lat0,...` on `/count`, `/histogram`, `/export.csv` with `0 B` added to `.gpt`/`.gpt2` formats, `<= 64` vertices, `<= 3,199` decoded bytes, `ST_Covers` boundary-inclusive semantics, zero floats/int128 in predicates) in [`src/area.h`](../../src/area.h) and [`src/area.c`](../../src/area.c); 9 hard work budgets returning HTTP `422 Unprocessable Content` (`WM_E_LIMIT` / `GPT2_E_LIMIT` / `AREA_LIMIT`) in [`src/wm.h`](../../src/wm.h), [`src/wm.c`](../../src/wm.c), [`src/gpt2.h`](../../src/gpt2.h), [`src/gpt2.c`](../../src/gpt2.c); per-`conn` `poly_buf[3200]` side buffer, generation-stamped `hdr_need_gen`/`hdr_ok_gen` ctime re-verification, direct open-fd pre-header & post-flush mutation rechecks, `MCODE_422` metrics, and zero-geometry access/error logging in [`src/server.h`](../../src/server.h) and [`src/server.c`](../../src/server.c); independent Python big-int oracle [`tests/oracle/poly_rules.py`](../../tests/oracle/poly_rules.py); expanded unit, fuzz, fault-injection, E2E, and PostGIS SRID-0 validation suites in [`tests/unit/test_area.c`](../../tests/unit/test_area.c), [`tests/unit/test_server.c`](../../tests/unit/test_server.c), [`tests/fuzz/fuzz_http.c`](../../tests/fuzz/fuzz_http.c), [`tests/fault/test_fault.c`](../../tests/fault/test_fault.c), [`tests/e2e/test_poly.py`](../../tests/e2e/test_poly.py), [`tests/validate/step-37.sh`](../../tests/validate/step-37.sh), [`README.md`](../../README.md), and [`.github/workflows/linux.yml`](../../.github/workflows/linux.yml) |
| **Status** | approved (user-approved Master Plan `v3.0.0` Step 37; **STOP gate reached before Step 38** per Step 35 monthly-NYC ABBA proof) |
| **Blocked on** | nothing for Step 37; **developer decision required on Step 38 scope** (opt-in epoch segments vs skipping Step 38) |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high) & Gemini Helium XHigh read-only reviewers (2 rounds each) |

## Design & Architecture

### 1. Exact C11 Integer Polygon Kernel (`src/area.h`, `src/area.c`, `0 B` `.gpt2` Format Change)
- **Strict ASCII parser (`area_parse_poly_msg`):** Accepts flat comma-separated `lon0,lat0,...,lonN-1,latN-1` (`3 <= N <= 64` vertices, implicit closure, `<= 3,199` decoded ASCII bytes; rejects whitespace, NaN/Inf, scientific notation, odd coordinate count, out-of-range coordinates, duplicate/collinear projected vertices, and nonadjacent segment intersections). Continues scanning past vertex 64 so malformed trailing tokens return `400` (`AREA_BAD_POLY`) ahead of `422` (`AREA_LIMIT`). Matches `area_parse_bbox` edge snapping (`+180.0 -> UINT32_MAX`, `[-180, 180]` Web Mercator span `<= 2^31`).
- **Zero-float, zero-`__int128` predicates:** `poly_orient()` compares exact 64-bit unsigned magnitudes (`|dx|*|dy| <= (2^32 - 1)^2 < UINT64_MAX`) with explicit sign tracking; `poly_segs_intersect()` handles closed segment intersection; `poly_covers_budget()` implements boundary-inclusive `ST_Covers` semantics (closed edge check + half-open `+x` parity ray); `poly_classify_cell()` performs a sound 4-corner separating-axis test classifying quadtree cells as `OUTSIDE`, `INSIDE`, or `PARTIAL`.
- **Unified Morton quadtree traversal:** `INSIDE` cells emit full Morton rank intervals directly to the existing `wm_range_count_total` / `wm_histogram_many` / `wm_extract` / v1-v2 count/export engines; `PARTIAL` cells recurse or decode exact leaf points through `poly_covers_budget()`.

### 2. Nine Hard Work Budgets & HTTP `422` (`src/wm.{h,c}`, `src/gpt2.{h,c}`, `src/area.{h,c}`)
- All 9 bounded counters are enforced deterministically with zero bypasses (the values are in `area_poly_default_limits()`, `src/area.c`; this list was corrected in step 42) and never poison dataset health latches (`WM_E_LIMIT` / `GPT2_E_LIMIT` skip `tilefile_record_error()`):
  1. `max_cells` (`131,072` quadtree cells visited)
  2. `max_lower_bounds` (`131,072` rank lower-bound lookups)
  3. `max_geom_ops` (`8,388,608` exact integer orientation/crossing operations, including `n*(n-3)/2` validation pairs)
  4. `max_partial_pts` (`524,288` partial-leaf candidate points tested)
  5. `max_intervals` (`16,384` merged Morton rank intervals)
  6. `max_wm_positions` (`4,194,304` WM rank endpoints / extraction positions, charged before `restart_policy:` so warm cache hits are charged identically to cold misses)
  7. `max_payload_bytes` (`128 MiB` cold-miss `pread` demand bytes across `wm_fetch_chunk_cached`, `level_rank1_sorted` `ReadBatch`, `wm_extract`, and `gpt2` `sb_fetch_verified`)
  8. `max_export_considered` (`262,144` scanned/extracted timed/untimed export candidates, with `chunk` clamped to `considered_left`)
  9. `max_export_rows` (`65,536` pre-header staged CSV rows, ensuring HTTP `422` is never emitted after `200 OK` headers)
- `wm_cursor_set_budget()` / `gpt2_cursor_set_budget()` are strictly cleared to `NULL` on both cursor acquire and release, preventing dangling stack pointers across pooled TLS worker threads. `poly_alloc_array()` guards `n > SIZE_MAX / elem_size` for 32-bit portability.

### 3. HTTP Wire Contract, Mutation Precedence & Zero-Leakage (`src/server.{h,c}`)
- **Zero-overhead `struct route`:** `struct route` stores only `const char *poly_text;` pointing to per-`conn` `poly_buf[3200]` on live HTTP connections (or `_Thread_local tls_poly_buf` for standalone unit/fuzz calls), avoiding a `3.2 KiB` zero/copy on every `/tiles/`, `/metrics`, `/healthz`, and bbox request.
- **Strict HTTP precedence:** `query_value()` scans past `too_long` so oversized inputs with `%00`/`%ZZ` return `400` over `422`; `>= 8,192`-byte request heads keep `414`; missing shape preserves exact `"bbox=west,south,east,north is required"` compatibility; `/metrics` adds bounded `code="422"` with zero geometry labels; `--access-log` and error logs never record raw `?poly=` coordinates.
- **Mutation & `ctime`-tamper precedence (no `/healthz` required):**
  - Replaced boolean `need_hdr_check` with monotonic CAS generation counters (`hdr_need_gen`/`hdr_ok_gen`) so concurrent `ctime` events cannot be cleared by older verifications.
  - Added queue-promotion `reactor_check_dataset_stat()` in `reactor_promote_{api,export}_waiters`, early latch short-circuit scoped to `!is_v2 || r->has_poly || r->kind == ROUTE_UNPROCESSABLE` (preventing truncated v1 `mmap` `SIGBUS` while preserving `test_step24.py` per-request v2 forensic logs), completion-time `reactor_check_dataset_stat()` before committing polygon/`422` responses, and direct open-fd `export_recheck_file()` before committing `400`/`422`/`304`/`200` headers and immediately after final `flush_csv()` before sending `"0\r\n\r\n"`.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/wm.h`, `src/wm.c`, `src/gpt2.h`, `src/gpt2.c` | changed | `WM_E_LIMIT` / `GPT2_E_LIMIT`, `struct wm_work_budget`, cursor budget attach/clear, position & miss-only payload byte charging |
| `src/area.h`, `src/area.c` | changed | Exact C11 integer polygon parser, predicates, quadtree classifier/walker, 9 work budgets, pre-header staged CSV export, `poly_alloc_array` |
| `src/server.h`, `src/server.c` | changed | `GET ?poly=` routing via `conn::poly_buf`, `MCODE_422` / `ROUTE_UNPROCESSABLE`, consolidated `export_csv`/`run_poly_api`, generation-stamped `hdr_need_gen`/`hdr_ok_gen`, direct open-fd `export_recheck_file` |
| `tests/oracle/poly_rules.py` | added | Independent Python big-int winding & closed-edge `ST_Covers` oracle (`COORD_RE.fullmatch`) |
| `tests/unit/test_area.c`, `tests/unit/test_server.c` | changed | Grammar/boundary (`3,199`/`3,200`), 16-bit limb `oracle_orient`, Bezout `+-1`/`+-2` vectors, 10,000 decoupled differential cases (v1/v2, count/hist/export), hand-counted spatial & 100K 4-chunk multi-span payload budgets, HTTP routing/precedence |
| `tests/fuzz/fuzz_http.c`, `tests/fuzz/corpus/http/poly_*` | changed/added | Deep-copy `poly_text` comparisons, worker `area_parse_poly_msg()` fuzzing, 5 CRLF seeds |
| `tests/fault/test_fault.c` | changed | `sweep_poly_queries` (cache ON/OFF) with field-by-field row & full histogram metadata checks on faulted calls + retries |
| `tests/e2e/test_poly.py`, `tests/validate/step-37.sh`, `tests/validate/step-35.sh` | added/changed | Live server v1/v2/wire/mutation/no-`/healthz`/mid-flush/96-pipelined-client isolation E2E, PostGIS SRID-0 40/40 differential + WASM + 3-platform size gates, parameterized `STEP35_X86_CAP` (`524288` default) |
| `README.md`, `.github/workflows/linux.yml`, `docs/SIZE-LEDGER.md`, `docs/steps/step-37.md`, `docs/steps/README.md` | added/changed | Documented `|poly=...` endpoints & shifted code anchors, updated CI x86_64 cap (`461392`) + Step 37 check, recorded Step 37 sizes & report |

## Review (Codex `gpt-6.3-astra` & Gemini Helium XHigh, 2 Rounds Each)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Codex H1–H3 | Pre-traversal v1 `mmap` latch check; in-flight `422` after mutation; GCC 14 `-Werror=format-truncation` in `test_area.c` | Added queue-promotion & pre-traversal latch checks, centralized pre-header recheck across all export outcomes, and sized `ring65`/`ring64_tc` with checked `snprintf` |
| R1 Codex M1–M6 + L1–L5 | Bbox missing-shape compatibility (`test_area.py:127`); x86_64 size `465,488 > 461,392 B`; post-flush `"0\r\n\r\n"` check; 32-bit alloc multiplication overflow; implementation-derived budget tests & single-chunk payload test; coupled RNG modulo in 10K differential test + duplicate `oracle_orient`; struct-padding `memcmp`, Python trailing `\n`, fuzz parser call, saturation overlap, validator NYC/timestamps | Restored exact bbox error string; consolidated `export_csv`/`run_poly_api` + `conn::poly_buf` + `NOINLINE` + `.rodata` trim -> `461,392 B`; added post-flush latch check; added `poly_alloc_array`; added exact hand-counted & multi-chunk tests; decoupled 10K RNG + schoolbook-limb `oracle_orient` + Bezout golden vectors; fixed all L1–L5 |
| R1 Helium L1–L7 (`0H / 0M`) | Timed export `chunk` clamping to `considered_left`; oversized malformed `%00`/`%ZZ` & `>64` vertex `400 > 422`; `struct route` 3.2 KiB copy overhead; `3,199`-byte valid test, cold-cache payload, `414`, `POST 405`, `If-None-Match: *`, retry checks, export timestamps | All fixed (`0H / 0M` maintained) |
| R2 Codex H1–H3 | Early `corrupt_latch` return broke `test_step24.py` per-request v2 forensic logs; in-flight mutation without concurrent `/healthz` still returned `422`/zero-chunk; historical `step-35.sh` hardcoded `446,032 B` broke `make verify` | Scoped early latch short-circuit to `!is_v2 \|\| r->has_poly \|\| r->kind == ROUTE_UNPROCESSABLE`; added direct open-fd `export_recheck_file()` + completion-time `reactor_check_dataset_stat()` + no-`/healthz` E2E tests; parameterized `step-35.sh` (`${STEP35_X86_CAP:-524288}`) |
| R2 Codex M2–M3 + L1–L4 | Boolean `need_hdr_check` race on `ctime`-only tamper; remaining implementation-derived spatial/multi-span budget tests; per-bin random histogram check; 96-request alternating pipelined `conn::poly_buf` E2E test; strict `STEP37_REQUIRE_ALL=1` skip rejection; `README.md` endpoint docs & `server.h` comments | Replaced `need_hdr_check` with monotonic CAS `hdr_need_gen`/`hdr_ok_gen`; added exact hand-counted spatial fixture + 100K 4-chunk fd-backed multi-span `ReadBatch` (`m_msb >= 1`) payload test; added per-bin independent histogram verification, 96-request 8-client pipelined isolation test, strict `STEP37_REQUIRE_ALL=1`, and updated `README.md` + `server.h` |
| R2 Codex M1 | Inspection note: active v1 POSIX `mmap()` traversal still has an in-flight truncation window (`SIGBUS`) | Architectural property of POSIX `mmap()` on v1 `.gpt` files, already documented in `README.md:204` (`.gpt2` uses pure `pread()` with zero `mmap()`); recorded under `Not verified` |
| R2 Helium L1–L6 (`0H / 0M`) | Reset `c->v_match = 0` on deferred `ROUTE_UNPROCESSABLE`; `area_hist_prep` invalid `bins` -> `AREA_BAD_POLY`; `server.h` `422` comments; `test_area.c` minor nits; `step-37.sh` `use_img` tag alignment; full histogram metadata equality in `test_fault.c` | All fixed |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Drop closed-edge boundary inclusion inside `src/area.c:poly_covers_budget()` (`exclude_boundaries`) | `tests/unit/test_area.c:681` (`FAIL tests/unit/test_area.c:681: poly_covers_budget boundary inclusion`) |
| Skip checking segments wholly inside a cell inside `src/area.c:poly_classify_cell()` (`ignore_segment_wholly_in_cell`) | `tests/unit/test_area.c:836` (`FAIL tests/unit/test_area.c:836: poly_classify_cell PARTIAL`) |

The code was restored exactly afterwards: yes (isolated `/tmp` scratch copy; real working tree untouched).

## Verification Output
- `STEP37_REQUIRE_ALL=1 bash tests/validate/step-37.sh`: **`STEP 37 VALIDATION PASSED`** (0 skips):
  - Step 19 standalone `area.o` link & Step 30 `README.md` code anchors: **PASS**.
  - PostGIS SRID-0 `ST_Covers` + Python big-int + live `gpstiles serve`: **40/40 checks exact** (`0` mismatches across `['syn', 'tdsub', 'nycsub', 'aissub']`, including UTC timestamps).
  - `make wasm`: **PASS**.
  - Size gates:
    - `macos-arm64`: **`464,408 B / 524,288 B`** (`+59,880 B` headroom)
    - `manylinux_2_28-aarch64`: **`461,392 B / 524,288 B`** (`ceiling_gap = 46,984 B >= 8,192 B`, `loads = 2`)
    - `manylinux_2_28-x86_64`: **`461,392 B / 461,392 B`** (exact `+16,384 B` Step 37 ceiling, `+62,896 B` under `524,288 B`)
- `bash tests/validate/step-35.sh`: **`STEP 35 VALIDATION PASSED`** (native + `manylinux_2_28` `arm64`/`x86_64` + Linux `-DGPSTILES_ENABLE_WILLNEED`).
- Strict GCC 14.2.1 (`manylinux_2_28-aarch64`): `unit 111 passed 0 failed` · `fuzz-replay 367 inputs across 6 targets passed` · `fault-inject 2025 sweeps (2132 faults injected) — 100% exact or clean error`.
- `make check`: `unit 111 passed 0 failed` · `fuzz-replay 367 inputs across 6 targets passed (gpt2_verified=14 wm_open=38 http_ok=23 counts_ok=6)` · `fault-inject 2025 sweeps (2132 faults injected) — 100% exact or clean error` · `e2e 227 passed 0 failed` · `ALL PASSED (build)`
- `make sanitize`: `unit 111 passed 0 failed` · `fuzz-replay 367 inputs across 6 targets passed (gpt2_verified=14 wm_open=38 http_ok=23 counts_ok=6)` · `fault-inject 2025 sweeps (2132 faults injected) — 100% exact or clean error` · `e2e 227 passed 0 failed` · `ALL PASSED (build/san)`
- `make tsan`: `unit 111 passed 0 failed` · `fuzz-replay 367 inputs across 6 targets passed (gpt2_verified=14 wm_open=38 http_ok=23 counts_ok=6)` · `fault-inject 2025 sweeps (2132 faults injected) — 100% exact or clean error` · `e2e 227 passed 0 failed` · `ALL PASSED (build/tsan)`

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`461,392 B`** (`+16,384 B` vs Step 36 `445,008 B`, exact Step 37 ceiling, `+62,896 B` headroom under `524,288 B`)
- `manylinux_2_28-aarch64`: **`461,392 B`** (`+0 B` file delta vs Step 36, `ceiling_gap = 46,984 B >= 8,192 B`, `+62,896 B` headroom)
- `macos-arm64`: **`464,408 B`** (`+208 B` vs Step 36 `464,200 B`, `+59,880 B` headroom)

## Not verified
- Active-traversal v1 `.gpt` file truncation (POSIX `mmap()` can deliver `SIGBUS` if an already-mapped v1 file is truncated mid-traversal; documented in `README.md:204`, whereas `.gpt2` uses pure `pread()` with zero `mmap()`).
- Step 37 PostGIS SRID-0 differential inside GitHub Actions Linux CI (`.github/workflows/linux.yml` runs offline `step-37.sh` with `STEP37_SKIP_POSTGIS=1`; full 40/40 PostGIS SRID-0 differential is verified locally under `STEP37_REQUIRE_ALL=1`).
- Live GitHub Actions CI run for Step 37 (runs automatically on push).

## Next
- **CRITICAL GATE BEFORE STEP 38:** Step 35's binding monthly-NYC 668M ABBA proof returned `gate_passed = false` for making disjoint epoch segments the default layout (`1.93×–3.58×` faster across all 8 timed classes, `-4.2%` smaller on disk, but `5.60×` p50 / `7.14×` p95 regression on untimed full-history `wide_full`).
- Developer decision required before starting Step 38 (`<= +20,480 B` budget; current post-Step-37 headroom is `+62,896 B` x86_64, `46,984 B` ARM64 64 KiB `ceiling_gap`, `+59,880 B` macOS arm64):
  - **Option A (Recommended):** Build Step 38 strictly as an opt-in append/retention/rolling-window layout (`build --grid`, `.gpsm` manifest, `dsview` hot-reload, `merge --compact`), keeping single-file `.gpt2` monolith as the default.
  - **Option B:** Skip Step 38 for `v3.0.0` and proceed directly to `v3.0.0` release prep / Step 39 bare-metal Linux NVMe + EBS gp3 benchmarks.

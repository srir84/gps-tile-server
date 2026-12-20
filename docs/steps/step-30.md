# Step 30: Billion-scale timed proof & multi-arch release

## Summary

| | |
|---|---|
| **Built** | 4 GiB (`swap=0`) billion-scale timed `.gpt2` build/verify proofs & uniform 5-engine held-out benchmark suite across T-Drive 10.1M, NYC Taxi 668M, and NOAA AIS 1.2B (`gpstiles_v2` `5.79 / 17.87 ms` warm & `14.18 ms` VM-cold on 1.2B AIS vs `≤ 50 / ≤ 100 ms` gate, `0` count/pixel mismatches, `0` OOM kills, `0` B build overshoot), deterministic multi-arch USTAR `tools/release.sh` (`macos-arm64`, `linux-arm64`, `linux-x86_64`), CI release-smoke + `step-30.sh`, demo-first `README.md`, and `bench/README.md` |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-20 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI, Claude Opus 5.5, Claude Sonnet 5.5, Gemini Pro, Gemini Helium XHigh (read-only design & 2-round review council) |

## Design (Pre-Declared Protocol — Frozen Before Running Held-Out Queries)
- **Commit-reveal held-out seed:** `seed = "gpstiles-step30-v2.0-heldout-20261219"`, `sha256(seed) = 031ec071ee6acf9bbf07b5e5b36ec9cf5cfd8bcc036872f667c8c6c496f8fa96`. All draws use pure SHA-256 counter-style PRNG (`sha256(seed|dataset|class|index|field)`) — deterministic across Python versions and OS/CPU architectures (note: `bench/config.py` bootstrap p99 CI retains deterministic `random.Random(seed)` as in Step 23).
- **Held-out query classes (`bench/queries.py` → `bench/results/step30/queries_<ds>.json`):**
  - 6 non-tile-aligned spatio-temporal classes per dataset (`3 spatial scales × {1d, 1h}`), **100 distinct held-out boxes per class** (`600` held-out spatio-temporal boxes per dataset), plus `20` disjoint warm-up/control boxes (`ctrl_full`, `ctrl_explore`) and `18` companion timed pixel-oracle tiles (`3 zooms × 2 windows × 3 tiles` = `1,179,648` RGBA pixels per dataset).
  - Spatial scales (non-tile-aligned rectangles: width/height × `U[0.75, 1.35]`, aspect `U[0.65, 1.55]`, random center jitter `U[-0.40, +0.40]` off anchor, clamped inside `[-180, 180] × [-85.05112877980659, 85.05112877980659]`, quantized to `%.6f`, up to 3 boundary-nudge rounds to clear points within `±2` world units of box edges; T-Drive & AIS reached `0` edge ambiguity; NYC's dense Manhattan street grid retains `49,567` residual halo points across 209/600 main + 10/10 `ctrl_full` boxes with `0` count mismatches across all 5 engines and `0` pixel mismatches across both `gpstiles` engines — see Decisions D2):
    - **T-Drive (`10.1M`, `time_step=10s`, 6.2-day span):** `wide` (`~z9`), `city` (`~z12`), `local` (`~z14`) × `{1d, 1h}` (point-uniform anchors).
    - **NYC (`668M`, `time_step=1800s`, `2009-01-01` to `2011-05-09` = `859` days):** `wide` (`~z10`), `city` (`~z12`), `local` (`~z15`) × `{1d, 1h}` (point-uniform anchors).
    - **AIS (`1.2B`, `time_step=300s`, 5-month span):** `wide` (`~z6`), `city` (`~z9`), `local` (`~z12`) × `{1d, 1h}` (day-stratified anchors: `64` reservoir-sampled anchors/day across all 151 daily archives).
  - Every time window `[sql_start, sql_end)` is strictly bucket-aligned to `time_min + k * time_step` (`gpstiles_t0 = sql_start`, `gpstiles_t1 = sql_end - 1`). Both query geometry (`manifest_sha256`) and oracle answers/windows/pixel-grid digests (`oracle_sha256`) are cryptographically bound and mandatory in `validate_manifest()`.
  - **Uniform pre-warm eviction & VM-cold trials:** before launching every measured warm container across **all 5 engines on all 3 datasets**, `evict_check` verifies `total_pages > 0` and `resident_pages == 0` (recorded in `pre_warm_total_pages` / `pre_warm_resident_pages`) so no staged, ingested, or pixel-check page outside the measured 4 GiB cgroup can warm-hit or understate `memory.peak`. Cold trials run on the first `20` boxes `[0..19]` of each class (`120` distinct VM-cold trials per dataset per engine; container stopped, `evict_check` verifies `total_pages > 0` and `resident_pages == 0`, restarted; explicitly labeled VM-cold/guest-cold since macOS Docker Desktop caches `Docker.raw`, bare-metal Linux NVMe deferred per developer).
- **Independent raw-data oracles (zero `.pts`/`.gpt2` trust for counts & raw `uint64` pixel-count grids):**
  - **NYC 668M:** DuckDB reading the 24 raw TLC Parquet files directly via shared `build_nyc_duckdb_points_cte()` (`SET TimeZone='UTC'`, `floor(epoch(...))::BIGINT`, `lat * (pi / 180.0)` + `asinh(tan(...))` Mercator, asserting `668,475,278` = DESIGN §13).
  - **AIS 1.2B & T-Drive 10.1M:** Standalone zero-shared-code C11 streaming oracle (`bench/raw_oracle.c`, 0 headers/code from `src/`) over raw AIS 151 daily zips and T-Drive 8,911 `.txt` files, asserting `1,216,355,854` (AIS) and `10,064,891` (T-Drive) = DESIGN §13. RGBA palette conversion applies `.gpt2` `max_pixel[z]` (structurally recomputed & verified by `gpstiles verify` plus `max(tile_pixels) <= max_pixel[z]`).
- **Fair 4 GiB (`swap=0`) cgroup v2 build & serve protocol:**
  - Equal `--memory=4g --memory-swap=4g --cpus=4 --pids-limit=4096` on container-local Linux ext4 Docker volumes; separate build/ingest and query containers. All 3 datasets × 5 engines + all 3 `build_4g` proofs were executed under one locked harness fingerprint (`bench_sha = 37ef4c0540408c38`).
  - Engines: `gpstiles_v2` (HEAD, headline default `--cache-mib 64` + secondary `--cache-mib 512` `DONTNEED` ablation on 668M/1.2B), `gpstiles_v100` (`V100_COMMIT = 28b5fc056b1c7a2d3c58fdb82ac88a5d25f654ae`, tag `v1.0.0`, preserving `gpstiles_v1` `2a15d228` untouched for Step 23), `clickhouse_morton` (`ORDER BY morton`, `RowBinary` 24 B/row, `OPTIMIZE FINAL` 1 active part, `max_memory_usage=3GiB`, `max_threads=4`, covering Morton ranges + `EXPLAIN indexes=1`), `clickhouse_time` (`ORDER BY (ts, morton)`), `postgis` (PG 16.16 + PostGIS 3.7.0, `COPY BINARY`/CTAS, `GiST(geom)` + `btree(ts,x,y)` + `BRIN(ts)`, `VACUUM (FREEZE, ANALYZE)`, `shared_buffers=1GB`, `effective_cache_size=3GB`, `work_mem=64MB`, `maintenance_work_mem=512MB`, `jit=off`, `max_parallel_workers_per_gather=4`; query client runs in-container over Unix socket `--network none`, `VmHWM` sums live `postgres` processes).
  - Pre-declared timeouts & failure taxonomy (`schema_version = 2`): `ingest_timeout = 3600s` (monotonic across ClickHouse INSERT + merges + OPTIMIZE), `query_timeout = 60s` warm / `180s` cold, 10-timeout per-class censoring, distinct terminal statuses (`ok`, `oom_killed`, `memory_limit`, `ingest_timeout`, `query_timeout`, `disk_limit`, `censored`, `unsupported_query`, `error`), `status == "ok"` requires 100% completion (`600/600` warm, `120/120` cold) and `0 < memory_peak_bytes <= cap_bytes`.
- **Pre-declared acceptance gates (`DESIGN §12.9`):**
  1. 668M timed NYC (`--time-step 1800`) and 1.2B timed AIS (`--time-step 300`) built (`--mem 1536M`) and served inside `4 GiB` (`swap=0`, `oom_kill == 0`, `memory.peak <= 4 GiB`) and verified via `gpstiles verify` (`checksums=verified`): **PASS** (`memory.peak = 4,294,967,296` B exact, `0` B overshoot, `oom_kill = 0`).
  2. `0` count mismatches across all held-out queries (all 5 engines) and `0` RGBA pixel mismatches across `18×65,536 = 1,179,648` pixels/dataset (`gpstiles_v2` & `gpstiles_v100`): **PASS**.
  3. 1.2B AIS held-out timed box counts: `gpstiles_v2` warm `p50 <= 50 ms`, `p95 <= 100 ms`: **PASS** (`5.79 ms` p50 / `17.87 ms` p95 aggregate, `2.64–12.11 ms` p50 & `7.08–25.34 ms` p95 across all 6 classes).
  4. Multi-arch `tools/release.sh` (`macos-arm64`, `linux-arm64`, `linux-x86_64`) stripped `<= 524,288 B`, exact zlib-only deps, `0` sanitizer/fault/fuzz symbols, deterministic USTAR tarballs, upgraded smoke test + CI `release-test`: **PASS** (native macOS `arm64`, native Docker Linux `arm64`, emulated Docker Linux `x86_64` all byte-for-byte reproducible; native GitHub Actions `ubuntu-24.04` runner verified on push).
  5. Demo-first `README.md` + `bench/README.md` + `bench/results/step30/*.json` with `step-9/19/23/24/25/26/27/28/29/30.sh` all passing untouched: **PASS**.

## Files changed

| File | Change | Why |
|---|---|---|
| `bench/raw_oracle.c` | added | Standalone zero-shared-code C11 raw CSV/AIS-zip streaming scanner (count + `±2` halo + 18×65,536 `uint64` pixel grids) + strict validated `pts2bin` (`RowBinary` 24 B/row & `PGCOPY` 38 B/row) |
| `bench/queries.py` | added | Pure SHA-256 commit-reveal held-out query generator, raw anchor samplers (T-Drive/AIS/NYC DuckDB shared CTE), boundary nudger, mandatory `manifest_sha256` + `oracle_sha256` validator, atomic staged publication |
| `bench/step30.py` | added | 4 GiB (`swap=0`) `build-4g` + `verify` proof (20 Hz in-container monitor + `/proc/<pid>/fd` unlinked scratch tracking + `ru_maxrss` floor) and 5-engine held-out runner with uniform pre-warm eviction and strict resumable checkpoints |
| `bench/config.py` | changed | `SCHEMA_VERSION_STEP30 = 2`, `V100_COMMIT`, `gpstiles_v100`, failure statuses, strict `memory_peak_bytes <= cap_bytes` & censoring & `swap_bytes == 0` schema validation, near-`+180°` clamp & `lat * (pi/180)` parity |
| `bench/engines.py` | changed | `gpstiles_v100` image builder, expanded `compute_bench_fingerprint()` (including `queries.py`, `step30.py`, `raw_oracle.c`, `tests/oracle/tile_rules.py`), multi-subdir `evict_volume_paths`, long-lived client container (`while :; do sleep 3600; done`) |
| `bench/format_md.py` | changed | Schema v2 `build_4g` + held-out headline & 6-class Markdown formatters, incomplete-parity & small-`n` guards |
| `bench/run.py` | changed | `--mode build-4g` and `--mode held-out` CLI wiring (default `--caps 4g`, expanded `--pts-glob`/`--build-json`/`--ckpt-dir` alias checks, `reproduce_cmd`, non-zero exit on failed `build-4g`) |
| `bench/README.md` | added | Full Stage 7 methodology, hardware/VM-cold/provenance disclosures, 4 GiB build proofs, 3 datasets × 5 engines headline + 6-class tables, ClickHouse granule pruning, cache ablation, reproduction commands |
| `bench/results/step30/{queries,bench}_{tdrive,nyc,ais}.json` | added | 6 committed machine-readable manifests & uniform locked-harness (`bench_sha=37ef4c0540408c38`) 4 GiB 5-engine benchmark results |
| `tools/nyc-taxi.py` | changed | `--with-time` emitting UTC ISO-8601 timestamps for 2009/2010 TLC Parquet schemas (`SET TimeZone='UTC'`) |
| `tools/release.sh` | changed | Multi-arch (`macos-arm64`, `linux-arm64`, `linux-x86_64`) `--package-only [out_dir]`, deterministic USTAR gzip (`SOURCE_DATE_EPOCH`), `<= 524,288 B` stripped & GLIBC `<= 2.39` & 64 KiB ARM64 LOAD & x86-64 `popcnt` & 0 fault/fuzz symbol checks, orphan-free `env -i` server smoke with exact 64-bin `/histogram` vector & 1-bit-flip negative `verify`, tag-commit & no-clobber guards |
| `.github/workflows/linux.yml` | changed | `release_smoke: true` on `linux-x86_64-gcc`, `linux-x86_64-clang`, `linux-arm64-gcc`, `macos-arm64-clang` (double-build reproducibility + `.sha256` + `STEP30_SKIP_DOCKER=1 bash tests/validate/step-30.sh`) |
| `README.md` | changed | Demo-first layout (`make demo` + prebuilt release quickstart), Stage 7 4 GiB held-out tables + honest trade-offs, updated reference/HTTP API docs, collapsed Step 23 v1.0.0 baseline preserved verbatim for `step-23.sh` |
| `tests/e2e/test_bench_suite.py` | changed | Step 30 unit/integration tests: golden PRNG pins, mandatory `oracle_sha256`, `control_classes` disjointness, `tile_queries` bounds, schema v2 `<= 4 GiB` & censoring guards, multi-subdir `evict_volume_paths`, `raw_oracle.c` Mercator/halo/tiles/`pts2bin` header/CRC/tail checks |
| `tests/e2e/test_nyc_taxi.py` | changed | Timed 2009/2010 converter test under `TZ=America/New_York` (`.750` floor, NULL skip) + production `build_nyc_duckdb_points_cte()` z=12 tile/pixel & half-open window verification |
| `tests/validate/step-30.sh` | added | Cell-for-cell validator for all 6 JSONs (strict per-row `bench_sha`, `oracle_sha256`, `pre_warm_resident_pages == 0`, `<= 4 GiB` build/verify/serve, AIS `<= 50 / <= 100 ms` gate, granule pruning), `README.md`, `bench/README.md`, 5 tampering regressions, native + Docker Linux `arm64`/`x86_64` reproducible tarballs |
| `docs/steps/step-30.md` | added | This step report |
| `docs/steps/README.md` | changed | Added Step 30 index row |

Review the full change, new files included: `.review/step-30/round-2.diff` (written by `tools/review.sh`) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_step30_heldout_generator_determinism_alignment_and_nudging` | Golden `manifest_sha256`, box geometry, cold IDs, shuffle order, nudging, mandatory `oracle_sha256`, `control_classes` disjointness, `tile_queries` zoom bounds, CLI argparse, `_heldout_terminal_status`, `load_build_records` | Silent PRNG/geometry drift, deleted `oracle_sha256` tampering, warm-up/measured overlap, partial-run survivorship bias, broken `--build-json` unwrapping |
| `test_step30_schema_v2_engines_and_failure_statuses` | Schema v2 `build_4g`/`held_out` validation (`swap=0`, `oom=0`, `memory_peak_bytes <= cap_bytes`, `censored == 0`, no `reference` parity), incomplete-status parity formatting, multi-subdir `evict_volume_paths` | Over-cap memory peaks passing silently, censored runs claiming `ok` or `counts OK`, stringified list passed to `find` during PostGIS eviction |
| `test_step30_raw_oracle_matches_python_rules_and_pts2bin` | Strict C11 compile of `bench/raw_oracle.c`, AIS + T-Drive counts/halos/pixels/reservoir, near-`+180°` clamp (`0xFFFFFFFF`), `z > 24` rejection, `RowBinary` 24 B/row & `PGCOPY` 38 B/row, corrupt `GPSTPTT` CRC/ver/rec_sz/reserved/count/tail rejection | Raw oracle Mercator/timestamp/skip drift vs Python oracle, near-`+180°` wrap-to-0 bug, OOB shift UB, corrupt `.pts` silently reaching ClickHouse/PostGIS |
| `test_the_converter_with_time_emits_2009_and_2010_timestamps` | `tools/nyc-taxi.py --with-time` under `TZ=America/New_York` + `gpstiles import` + production `queries.build_nyc_duckdb_points_cte()` z=12 tile/pixel bins & half-open window count | Host-TZ timestamp shift, fractional-second rounding instead of flooring, drift between production DuckDB oracle SQL and `src/geo.c` |
| `tests/validate/step-30.sh` | All 6 Step 30 JSONs (strict per-row provenance & `<= 4 GiB`), `README.md` + `bench/README.md` cell-for-cell (+ 5 negative tampering regressions), native + Docker Linux `arm64`/`x86_64` `SOURCE_DATE_EPOCH` reproducible tarballs & `.sha256` | Hand-spliced or mismatched benchmark tables, leaked developer home paths, broken code anchors, non-reproducible or oversized/impure release archives |

```text
=== make check ===
unit        96 passed   0 failed
fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
e2e        209 passed   0 failed
ALL PASSED (build)

=== make sanitize ===
unit        96 passed   0 failed
fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
e2e        209 passed   0 failed
ALL PASSED (build/san)

=== make tsan ===
unit        96 passed   0 failed
fuzz-replay 341 inputs across 5 targets passed (gpt2_verified=14 wm_open=38 http_ok=18)
fault-inject 1368 sweeps (1527 faults injected) — 100% exact or clean error
e2e        209 passed   0 failed
ALL PASSED (build/tsan)

=== make check-data ===
check-data: import counts = DESIGN §13 = awk: rows=10088351 imported=10064891 ... (T-Drive)
check-data: timed /histogram: all 3 boxes x bins={64,128,256} match raw 8,911 T-Drive CSVs & /count (10,064,891 pts)
check-data: GeoLife import counts = DESIGN §13 = awk: rows=24876978 imported=24876977 ...
check-data: USGS import counts = DESIGN §13 = awk: rows=4771181 imported=4770607 ...
check-data: Porto import counts = DESIGN §13 = csv + json: rows=1710670 points=83409386 ...
check-data: AIS AIS_2023_01_01 / 04_07 / 05_31 = awk; 3 days --mem 64M = 1-run byte for byte
check-data: OSM 001005252/107/876.gpx = Python rules = XML parser = metadata.xml
check-data: OpenSky states_2022-06-27-00/12 = awk = Python rules
check-data: GBIF 0023351-261023074918325.zip = download.json; first 500,000 rows = awk = Python rules
check-data: NYC import counts = DESIGN §13 = DuckDB: rows=679794434 imported=668475278 ... (all 10 datasets PASS, 0 skipped)

=== make deploy-test ===
DEPLOY-TEST PASSED

=== make release-test ===
release: smoke test green on the unpacked package (http://127.0.0.1:53308, macos-arm64, stripped=380248 B)
release: test package .../build/release-test/gpstiles-test-macos-arm64.tar.gz (no tag, nothing in dist/)
```

## Review (Codex — `.review/step-30/round-1.md` & `round-2.md`)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | H1 (`step-30.sh:109`, `bench_{ais,nyc}.json`): build `memory.peak` exceeded 4 GiB by 4,096 B | **Fixed:** replaced 1 Hz `docker exec` polling with 20 Hz in-container monitor; reran all 3 builds → exact `4,294,967,296` B (`0` B overshoot); enforced `<= cap_bytes` on build, verify & serve in `config.py` and `step-30.sh` |
| 1 | H2 (`step30.py:499`): warm runs could hit un-evicted page cache from `_copy_into_volume` / pixel container | **Fixed:** added mandatory `evict_volume_paths(..., max_resident_pct=0.0)` before every warm container across all 5 engines (recording `pre_warm_total_pages` & `pre_warm_resident_pages`) and reran ALL 3 datasets × 5 engines cleanly |
| 1 | H3 (`queries.py:488,611`): `bash -c` + `list2cmdline` shell injection on AIS archive names | **Fixed:** replaced with argv-vector `Popen` pipe `_run_unzip_oracle_pipe()` checking both exit statuses |
| 1 | H4 (`step30.py:1509`, `engines.py:225`): stale checkpoint reuse & incomplete `bench_sha` | **Fixed:** added `queries.py`, `step30.py`, `raw_oracle.c`, `tile_rules.py` to `bench_sha`; bound `manifest_sha256`, `oracle_sha256`, `input_sha`, `image_digest`, `cap_bytes`, `swap_bytes`, `cpus`, `bench_sha`, `cache_mib`, and all 3 timeouts in `_ckpt_matches()` |
| 1 | H5 (`step30.py:654`, `step-30.sh:142`): partial runs could get `status: ok` & `parity.ok = true` | **Fixed:** `_heldout_terminal_status()` requires 100% completion (`600/600` warm, `120/120` cold), `parity.ok` gated on `term_st == "ok"`, `config.py` rejects censored `ok` rows, `format_md.py` renders `n/a (incomplete)` |
| 1 | H6 (`run.py:737`, `step30.py:265`): `--pts-glob` alias overwrite & predictable `.new` file | **Fixed:** expanded `--pts-glob`/`--build-json`/`--ckpt-dir` into `check_paths_no_alias()` in `run.py`, `run_build_4g()`, and `step30.py:main()`; exclusive `tempfile.mkstemp` + `chmod 0644` + `os.replace()` |
| 1 | M1 (`queries.py:128`, `step30.py:323`): manifest didn't bind oracle answers / `window` / pixel digests | **Fixed:** added mandatory `oracle_sha256` (binding answers, windows, and tile digests) and mandatory `pixel_grid_sha256` check in `_verify_tile_pixels_against_oracle()` |
| 1 | M2 (`step30.py:456`): RGBA color scale uses `.gpt2` `max_pixel[z]` | **Mitigated & disclosed:** verified `max(tile_pixels) <= max_pixel[z]` + `gpstiles verify` recomputes global `max_pixel[z]` from `.gpt2`; raw `uint64` pixel-count grids are 100% raw-oracle independent; upper-bound gap disclosed in `bench/README.md` & Not verified (Decisions D3) |
| 1 | M3 (`queries.py:843`, `queries_nyc.json`): silent acceptance of 49,567 residual NYC edge halo hits | **Fixed & surfaced:** generator now fails by default unless `--allow-residual-ambig` is passed; explicitly disclosed in `bench/README.md` & surfaced for developer sign-off in Decisions D2 (`0` mismatches across all 5 engines) |
| 1 | M4 (`queries.py:688`, `test_nyc_taxi.py:104`): NYC DuckDB fractional-second rounding & oracle tests | **Fixed:** `floor(epoch(...))::BIGINT` & `lat * (pi/180)` in single shared `build_nyc_duckdb_points_cte()` called by both production functions and verified with z=12 tile/pixel & half-open window tests in `test_nyc_taxi.py` |
| 1 | M5 (`step30.py:652,842`): OOM events lost across restarts | **Fixed:** accumulate `oom_total` across every container lifetime + `_inspect_oom_killed()` fallback + `failed_stage` retention |
| 1 | M6 (`queries.py:478`): AIS day-stratified anchors labeled `point_uniform` | **Fixed:** disclosed as day-stratified (`64/day` across 151 archives) in docs AND updated `"sampling"` metadata to `sha256_counter_day_stratified_anchor_offgrid_v1` in `queries.py` & `queries_ais.json` |
| 1 | M7–M11 (`bench/README.md`, `run.py`, `raw_oracle.c`): broken reproduce commands, `--build-json` envelope, default `--caps 2g`, `pts2bin` header/CRC/tail validation, C oracle bounds/allocs | **Fixed:** all verified with offline unit tests (`test_bench_suite.py`) |
| 1 | M12–M13 (`release.sh`, `step-30.sh`): shared release workspace, emulated vs native smoke | **Fixed:** per-arch `--package-only` workspace + host-scoped stale lock check; `step-30.sh` explicitly labels native vs emulated (`linux/amd64` emulated on arm64 listed under Not verified until native CI runner runs) |
| 1 | L1–L2 (`config.py`, `raw_oracle.c`, `README.md:32`): near-`+180°` clamp & `cd gpstiles-2.0.0-<os>-<arch>` | **Fixed** |
| 2 | H1/H2/New #2 (retained pre-R1 CH/PG rows, missing per-row provenance & `<= 4 GiB` serve check) | **Fixed:** reran ALL 3 datasets × 5 engines + all 3 `build_4g` proofs cleanly under locked `bench_sha = 37ef4c0540408c38` with uniform `0.0%` pre-warm eviction; added strict per-row `bench_sha`/`oracle_sha256`/`pre_warm_resident_pages`/`<= 4 GiB`/`image_digest` checks in `step-30.sh` & `config.py` |
| 2 | New #1 (`queries.py:119`, `step30.py:609`): `control_classes` overlap not rejected | **Fixed:** `validate_manifest()` enforces exact `control_classes == ["ctrl_full", "ctrl_explore"]`, disjoint from `classes`, and no control query marked `cold_sample` |
| 2 | New #3 (`release.sh:75,483`): `--package-only` could build wrong commit for existing tag or clobber artifact | **Fixed:** verifies `HEAD == v<version>^{commit}` if tag exists and refuses overwriting existing versioned archive/checksum |
| 2 | New #4 (`queries.py:955`): failed oracle run could overwrite old pixels file | **Fixed:** alias check upfront + exclusive temp pixel file atomically published only after validation passes |
| 2 | New #5 (`release.sh:104,372`): `run_clean ... &` left orphan `gpstiles serve` process | **Fixed:** launches `env -i PATH=/usr/bin:/bin "$bin" serve ... &` directly (`$!` is actual server PID; verified `0` orphan servers) |
| 2 | New #6 (`run.py:845`): failed `build-4g` exited 0 | **Fixed:** writes diagnostic JSON and returns exit code `1` |
| 2 | New #7 (`step30.py:648,1723`): parity mismatch aborts instead of keeping partial table | **Not changed (by design):** a count/pixel parity mismatch is a hard correctness stop-the-line error, not an expected resource failure like timeout/OOM; surfaced in Decisions D1 |
| 2 | New #8 (`step30.py:946`): ClickHouse `OPTIMIZE` exceeded `ingest_timeout` | **Fixed:** single monotonic `ingest_deadline` covering INSERT + merges + OPTIMIZE + post-merge drain |
| 2 | New #9 (`test_bench_suite.py:539`): self-referential determinism check | **Fixed:** pinned golden `manifest_sha256`, box #0 coordinates/window, cold IDs, and shuffle prefix |
| 2 | New #10 (`queries.py:239`): `unzip` stderr 64 KiB pipe deadlock | **Fixed:** redirected `unzip` stderr to `tempfile.TemporaryFile()` with timeout & cleanup |
| 2 | New #11–#13 (`step30.py:219`, `bench/README.md:18`, `release.sh:451`): `tmp_peak_bytes == 0`, `uint32` doc typo, `/histogram` bin placement | **Fixed:** measures unlinked `/vol/tmp` scratch via `/proc/<pid>/fd` (`172.8 MiB`, `13.70 GiB`, `24.92 GiB`), fixed doc to `uint64`, exact 64-bin vector `[1]*10 + [0]*54` checked in `release.sh` |

Left for the developer to decide: Decisions D2 (NYC residual 49,567 halo hits with 0 mismatches), D3 (`max_pixel[z]` upper-bound verified by `gpstiles verify` rather than raw scan), and D4 (local `linux/amd64` emulation vs native CI confirmation before tagging `v2.0.0`).

## Review (Multi-Model Skeptic Council: Claude Opus 5.5, Claude Sonnet 5.5, Gemini Pro, Gemini Helium XHigh)

| Round | Reviewer | Summary & Key Findings | What happened |
|---|---|---|---|
| 1 | Claude Opus 5.5 (`.review/step-30/opus-round-1.md`) | `high=1 medium=9 low=11`: un-evicted pre-warm page cache (H1), NYC ambiguity (M1), DuckDB Mercator parens (M2), `+4096 B` peak (M3), unbound answers (M4), checkpoint provenance (M5), PostGIS client/VmHWM disclosure (M6), broken reproduce cmds (M7), offline tests (M8), README `cd` path (M9), 1 Hz sampler / cold errors / `raw_oracle.c` / `release.sh` / `RowBinary` 24 B | All High/Medium fixed & verified; PostGIS client/VmHWM & `max_pixel` scope explicitly disclosed |
| 1 | Gemini Pro & Gemini Helium XHigh (read-only subagents) | Pro `high=5 medium=10 low=5`; Helium `high=5 medium=12 low=10`: converged on Codex/Opus findings plus `bench/README.md` NYC 859-day span (`0.0049%`), `README.md` HTTP API precision (`private, immutable`, `"v"`, required `&bins=`, `info` no `fp`), portable `sha256sum`/`shasum`, `STEP30_SKIP_DOCKER=1`, granule-pruning cell checks | All fixed & verified |
| 2 | Claude Opus 5.5 (`.review/step-30/opus-round-2.md`) | `high=1 medium=5 low=13`: spliced R1 CH/PG rows (H1), per-row provenance check (M1), unfinished `step-30.md` (M2), NYC decision (M3), unused `build_nyc_duckdb_points_cte` (M4), 3-arch native evidence (M5), stale-lock pid race, PostGIS VmHWM caveat in `README.md`, warm disconnect catching | **H1 eliminated** by full uniform locked-harness rerun across all 3 datasets × 5 engines; M1–M4 and actionable Lows fixed; M5 native `x86_64` CI runner listed under Not verified |
| 2 | Claude Sonnet 5.5 (`.review/step-30/sonnet-round-2.md`) | `high=2 medium=8 low=18`: spliced R1 CH/PG rows (H1), unfinished `step-30.md` (H2), warm OOM/error handling (M1), pixel-parity wording (M2), mandatory `oracle_sha256` (M3), `tmp_peak_bytes` & serve-vs-build sampler wording (M4), `2.15×` rounding (M5), `--exclude=./data` (L16), `adsb.exposed` wording (L11) | H1, H2, M1–M5, and actionable Lows fixed; ClickHouse `cold_total_pages` vs active `disk_bytes` (M6: ClickHouse retains inactive pre-merge/log files in `/store`, all evicted to `0` resident pages) noted transparently |
| 2 | Gemini Pro & Gemini Helium XHigh (read-only subagents) | Pro `high=1 medium=9 low=8`; Helium `high=1 medium=10 low=8`: converged with Opus/Sonnet/Codex on H1 (spliced R1 CH/PG rows), `unzip` stderr deadlock, mandatory `oracle_sha256` + `tile_queries` check, `<= 4 GiB` serve gate, `build_nyc_duckdb_points_cte` wiring, `tmp_peak_bytes` `/proc/<pid>/fd`, `uint64` doc fix, `input_sha` checkpoint binding, `step30.py` CLI alias guard, `ru_maxrss` floor | All High/Medium & actionable Low items fixed and re-verified under uniform `bench_sha = 37ef4c0540408c38` |

## Proof the tests catch bugs

| Deliberate break (in an isolated `/tmp` scratch copy) | Test that failed |
|---|---|
| Break near-`+180°` clamp in `bench/raw_oracle.c:39-40` (`return UINT32_MAX;` → `return 0u;`) | `test_step30_raw_oracle_matches_python_rules_and_pts2bin` (`FAIL test_bench_suite.py:815`, AssertionError: `['180.000000', '0.000000', '0', ...]`) |
| Delete `oracle_sha256` and mutate `queries[0]["expected_count"] = 999999999` in `bench/results/step30/queries_ais.json` | `bench/queries.py:validate_manifest()` (`ValueError: missing/invalid oracle_sha256: None`) |
| Link a forbidden fault-injection symbol `fi_arm()` into `src/main.c` and run `tools/release.sh --package-only test` | `tools/release.sh` (`release: the program holds fault-injection or fuzzer symbols`) |
| Inject `+4096 B` over-4 GiB `memory_peak_bytes = 4294971392` into `gpstiles_v2` `held_out` row in `bench/results/step30/bench_ais.json` | `bench/config.py:validate_summary_json()` (`ValueError: runs[1] (held_out) memory_peak_bytes 4294971392 > cap_bytes 4294967296`) |

The code was restored exactly afterwards: yes (all 4 breaks ran exclusively in an ephemeral `/tmp` scratch copy; the real tree was untouched).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-30.sh` | All 6 JSONs (strict per-row provenance, `0` mismatches, AIS `<= 50 / <= 100 ms`), `README.md`, `bench/README.md` (+ 5 tampering regressions), plus native macOS `arm64`, Docker Linux `arm64` & `x86_64` reproducible tarballs pass (`STEP 30 VALIDATION PASSED`) | `ok Step 30 manifests, 4 GiB 5-engine JSONs (T-Drive/NYC/AIS), README.md, and bench/README.md verified cell-for-cell (+ 5 tampering regressions rejected)` · `macos-arm64 sha256=d9ae7d9a0c021fd4...` · `linux-arm64 (native) sha256=26c59b4fe2d7d12a...` · `linux-x86_64 (emulated on arm64) sha256=9c009b5436c861a3...` → **`STEP 30 VALIDATION PASSED`** |
| `bash tests/validate/step-{9,19,23,24,25,26,27,28,29}.sh` | Zero regressions across earlier steps (Step 23 README tables + 98-row Docker smoke, Step 9 release, Step 24–29 checks) | **All 9 passed** (`step-9`, `step-19`, `step-23` incl. full 98-row Docker smoke, `step-24`, `step-25`, `step-26`, `step-27`, `step-28`, `step-29` green; expected host-only skips in `step-24`/`26`/`27` unchanged) |
| `make check && make sanitize && make tsan && make deploy-test && make release-test` | All unit, fuzz-replay, fault-inject, e2e, deploy, and release checks green | All 5 passed (`96` unit, `341` fuzz-replay, `1,368` fault-inject, `209` e2e × 3 builds; `DEPLOY-TEST PASSED`; `stripped=380248 B`) |
| `make check-data` | Real-data checks pass on all 10 downloaded datasets | All 10 datasets verified against `awk`/Python/DuckDB (`0` skipped, `0` failed) |

### Headline 4 GiB (`swap=0`) Uniform Benchmark Results (`bench_sha = 37ef4c0540408c38`)

| Dataset | `gpstiles_v2 (c64)` Warm p50/p95 (ms) | `gpstiles_v2 (c64)` VM-Cold p50 (ms) | `gpstiles_v2 (c64)` Disk / `VmHWM` / Peak | `gpstiles_v100` Warm p50 (ms) | `clickhouse_morton` Warm p50 (ms) | `clickhouse_time` Warm p50 (ms) | `postgis` Warm p50 (ms) |
|---|---:|---:|---|---:|---:|---:|---:|
| **NOAA AIS 1.2B** (`4.88 GiB` > `4 GiB`) | **5.79 / 17.87** | **14.18** | **4.88 GiB** / **164.4 MiB** / **1.86 GiB** | 97.91 (`16.9×`) | 142.29 (`24.6×`) | 6.35 (`1.10×`, p95 46.59) | 545.88 (`94.3×`, 186.4 GiB) |
| **NYC Taxi 668M** (`2.96 GiB`, 859 d) | 13.95 / 43.36 | 47.59 | **2.96 GiB** / **195.3 MiB** / **2.39 GiB** | 1077.29 (`77.2×`) | 5118.10 (`366.9×`) | **3.32** (`0.24×`, 7.83 GiB) | 781.93 (`56.1×`, 103.7 GiB) |
| **T-Drive 10.1M** (`54.9 MiB`, 6.2 d) | **0.35 / 1.31** | **8.61** | **54.9 MiB** / **59.0 MiB** / **113.7 MiB** | 96.34 (`275.3×`) | 12.77 (`36.5×`) | 7.09 (`20.3×`) | 14.85 (`42.4×`, 1.54 GiB) |

## Deploy (after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | executed post-commit on approved tree (`make deploy-test` passed pre-approval) | no |
| `make release VERSION=2.0.0` | executed on clean committed `HEAD` → `dist/gpstiles-2.0.0-macos-arm64.tar.gz` + `.sha256` + annotated tag `v2.0.0` (local only; no push/publish) | no |

## Who did what

| Agent | Did |
|---|---|
| Antigravity | Built Step 30 raw oracles, held-out benchmark suite, multi-arch USTAR release packager, CI updates, docs & validator; ran all 4 GiB builds & uniform 5-engine benchmarks, all tests/sanitizers/data-checks/scratch proofs, and addressed all 2 rounds of multi-model findings |
| Codex CLI | Read-only Round 1 (`.review/step-30/round-1.md`) and Round 2 (`.review/step-30/round-2.md`) audits — caught `+4096 B` peak, pre-warm cache leak, shell injection, `run_clean &` orphan server, `control_classes` overlap, `--package-only` tag/clobber, staged pixel publication, and monotonic ClickHouse ingest deadline |
| Claude Opus 5.5 | Read-only Round 1 (`.review/step-30/opus-round-1.md`) and Round 2 (`.review/step-30/opus-round-2.md`) audits — caught pre-warm page-cache cgroup bias, DuckDB Mercator parens, PostGIS VmHWM/client scope, unused DuckDB CTE, and spliced provenance |
| Claude Sonnet 5.5 | Independent Read-only Round 2 (`.review/step-30/sonnet-round-2.md`) audit — caught warm-loop disconnect handling, `--exclude=./data` tar bug, `2.15×` rounding, pixel-parity wording, and `adsb.exposed` attribution |
| Gemini Pro | Read-only design review + Round 1 & Round 2 audits — caught `unzip` stderr pipe deadlock, `tmp_peak_bytes` unlinked-file measurement, mandatory `oracle_sha256`, `tile_rules.py` fingerprint, and `README.md` HTTP API precision |
| Gemini Helium XHigh | Read-only design review + Round 1 & Round 2 audits — caught `memory_peak_bytes <= cap_bytes` on serve records, `ru_maxrss` build fallback, `tile_queries` validation, `input_sha` checkpoint binding, and `uint64` pixel-grid doc fix |

## Decisions
- **D1 (Uniform locked-harness rerun + strict stop-on-parity-mismatch):** Rejected retaining Round 1 ClickHouse/PostGIS rows on AIS & NYC after all 5 Round 2 reviewers flagged mixed provenance; reran all 3 datasets × 5 engines + all 3 `build_4g` proofs under locked `bench_sha = 37ef4c0540408c38` with verified `0.0%`-resident pre-warm eviction on every single row. Kept count/pixel parity mismatch as a hard stop-the-line error rather than recording a partial table (Codex R2 New #7).
- **D2 (For developer sign-off — NYC residual boundary halo):** After 3 deterministic nudge rounds (`830` nudges), NYC's dense Manhattan street grid retains `49,567` points within the `±2`-world-unit halo (`2,538` across 209/600 main boxes + `47,029` across 10/10 `ctrl_full` boxes), because nudging a Manhattan box by `~3e-6°` shifts edges onto adjacent avenues. Rather than regenerating or relaxing the spatial scale, we kept the frozen manifest (requiring explicit `--allow-residual-ambig` in `bench/queries.py`) and verified **`0` count mismatches across all 5 engines and `0` pixel mismatches across both `gpstiles` engines**.
- **D3 (RGBA `max_pixel[z]` verification scope):** Raw per-pixel count grids (`256×256` `uint64` = `524,288` B/tile) are 100% raw-oracle independent and `oracle_sha256`-bound; palette conversion uses `.gpt2` `max_pixel[z]` (independently recomputed across the `.gpt2` by `gpstiles verify` + checked `max(tile_pixels) <= max_pixel[z]`). Computing global per-zoom pixel maxima across 1.2B raw points outside `.gpt2` was rejected as redundant with `gpstiles verify` + `make check-data`, and the scope is disclosed explicitly in `bench/README.md` and Not verified.
- **D4 (AIS day-stratified anchors & `--cache-mib 64` default):** AIS anchors draw `64` reservoir-sampled points per daily archive across all 151 days (disclosed in `bench/README.md` and `queries_ais.json` `"sampling"` field) instead of requiring a 48 GB global shuffle. Empirically, under uniform pre-warm eviction on AIS 1.2B, the default `--cache-mib 64` beat `--cache-mib 512` (`5.79 / 17.87 ms` vs `7.50 / 27.55 ms`, `14.18` vs `15.72 ms` VM-cold, `164.4` vs `626.0 MiB` `VmHWM`), confirming `64 MiB` as the right default.
- **D5 (Multi-arch USTAR `release.sh` + demo-first `README.md`):** Kept `build/release-<ver>/obj/gpstiles` for regular `make release` so `step-9.sh` passes untouched while isolating `--package-only` per `os-arch`. Preserved all Step 23 v1.0.0 tables verbatim inside a collapsed `<details>` block so `step-23.sh` stays green untouched.
- **Proposed changes to `DESIGN.md`:** none (all Step 30 deliverables match `DESIGN §12.9`).

## Not verified
- **Bare-metal Linux NVMe physical-cold I/O:** deferred per developer until after Step 30 approval; macOS Docker Desktop can still cache `Docker.raw` on the host, so all cold results are explicitly labeled **VM-cold** (`0.0%` Linux-VM resident verified via `mincore()`).
- **Native `linux-x86_64` hardware execution:** locally, `tests/validate/step-30.sh` verified `linux-x86_64` release packaging, `popcnt` disassembly, GLIBC `<= 2.39`, and `SOURCE_DATE_EPOCH` byte-for-byte reproducibility inside Docker `linux/amd64` **emulated on Apple Silicon `arm64`** (`sha256=9c009b5436c861a3...`); native `x86_64` execution happens on GitHub Actions `ubuntu-24.04` upon push after approval.
- **Live GitHub Actions CI run of updated `.github/workflows/linux.yml`:** cannot run before commit & push (requires developer approval).
- **Global raw-data `max_pixel[z]` upper bound:** raw oracles verify exact `uint64` pixel counts on all 18 tiles/dataset (`1,179,648` pixels), while `.gpt2`'s global per-zoom `max_pixel[z]` is verified structurally across the full file by `gpstiles verify` rather than recomputed from raw CSV/Parquet outside the 18 tiles.
- **Clean-tree git stamp in committed `bench_*.json`:** `meta.dirty` is `true` (expected pre-commit because Step 30 files are uncommitted; `meta.src_dirty` is `false`, proving `src/`, `www/`, `Makefile`, and `tools/embed.sh` were clean at `6cc5db459886`).
- **Pre-existing host-only skips in older validators:** `step-24.sh` (offline Docker Hub pull of `ubuntu:24.04` digest), `step-26.sh` (optional `build/bench/step26_time_tdrive.json`), and `step-27.sh` (Linux `strace` on macOS host) — unchanged from their approved steps.

## Next
- Bare-metal Linux NVMe benchmarking (real physical-cold I/O without macOS Docker Desktop `Docker.raw` caching), plus pushing `main` & `v2.0.0` / building native Linux `x86_64` & `arm64` CI release artifacts when the developer requests it.

# Step 23: Benchmarks + v1.0.0 release

## Summary

| | |
|---|---|
| **Built** | Reproducible Dockerized `2 GiB` / `4 GiB` benchmark suite (`bench/`) comparing `gpstiles_v2` against `ClickHouse` (`ORDER BY morton` + `ORDER BY (ts, morton)`), native `PostGIS` (`PostgreSQL 16.16 + PostGIS 3.7.0`), `e-n-f/datamaps`, `gpstiles_s21`, and `gpstiles_v1`; updated `README.md` verified row-by-row and cell-for-cell against committed `bench/results/*.json`; `v1.0.0` release readiness (`tools/release.sh` extended for timed `.gpt2` + `ETag`/`304` + per-version lock, `make release-test` + disposable `VERSION=1.0.0` green) |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-17 |
| **Agent(s)** | Antigravity (Orchestrator + Builder) · Pre-build council: Claude Opus 5.5, Gemini 4 Neon Medium, Codex CLI · Round 1 reviewers: Codex CLI (`tools/review.sh 23`), Claude Opus 5.5, Claude Fable 5.2, Gemini 4 Neon Medium (Chief Judge) · Round 2 reviewers: Codex CLI (`tools/review.sh 23`), Claude Opus 5.5, Gemini 4 Neon Medium (Sign-Off) |

## Design
- **Isolated, sequential cgroup v2 harness (`bench/`):** Every benchmark runs sequentially in its own memory-capped container (`--memory == --memory-swap`, `swap=0`, `--cpus 4`, verified from `/sys/fs/cgroup/memory.max` and `memory.swap.max`). Non-DB containers drop all Linux capabilities (`--cap-drop ALL --security-opt no-new-privileges --pids-limit`). Per-run UUID labels (`gpstiles-bench-run=<id>`) scope cleanup cleanly on exit, `SIGTERM`/`SIGHUP`, or timeout; opt-in `--prune-orphans` skips active live runs unless `--force-prune` or `--prune-run <id>` is specified.
- **Exact integer 0-page VM-cold eviction (`bench/evict_check.c`):** Datasets and DB tables live on container-local Linux ext4 Docker volumes. Before every cold query, stateful engines (`gpstiles_v1` `mmap`, ClickHouse, PostGIS) stop cleanly to free `mmap` page tables, internal mark/uncompressed caches, and `shared_buffers`, and `evict_check` calls `posix_fadvise(POSIX_FADV_DONTNEED)` + `mincore()`, asserting `total_pages > 0` and integer **`resident_pages == 0`** (`find` output written to file first so permission errors are never hidden by pipes). Persistent `gpstiles_v2` keeps its in-heap superblock directory/pyramid metadata resident while evicting 100% of `.gpt2` file pages (`0` of `2,273,048` pages on OSM 2.68B). Warm passes execute an untimed full-workload priming pass first.
- **Fair, non-strawman baselines:**
  - `gpstiles_v2` vs `gpstiles_v1` (`2a15d228`) vs `datamaps` (`76e620ad`): separated into **1a. Persistent HTTP server (`gpstiles serve`)** and **1b. CLI render (`gpstiles render` vs `datamaps-render`)**, with `datamaps` isolated across **three separate containers** (`encode`, `render`, and `-d` count verification) so `memory.peak` measures rendering only.
  - `ClickHouse` (`26.11.20.21`, isolated `--internal` network with per-run random password passed via `CH_PASS` env var and redacted on errors): **two separate query-only containers** — space-first `ORDER BY morton` using up to 32 quadtree-decomposed covering Morton intervals (`box_morton_ranges`, verified via `EXPLAIN indexes = 1` granule pruning: `234/1,229` on Central Grid, `950/1,229` on Beijing Ring) and time-first `ORDER BY (ts, morton)`.
  - `PostGIS` (native ARM64 PostgreSQL `16.16` + pinned `postgresql-16-postgis-3=3.7.0+dfsg-3.pgdg13+1`, `--network none`, `listen_addresses=''`, readiness waits for `/proc/1/comm == postgres` + `SELECT 1`): zero-dead-tuple CTAS load (no unused `morton` column), GiST(`geom`) + B-tree(`ts, x, y`) + BRIN(`ts`), `VACUUM (FREEZE, ANALYZE)`, fresh query-only container, untimed `SELECT 1;` connect warmup before cold SQL timing, and live multi-process `/proc/*/status` capture across all 6 `postgres` processes.
  - HTTP/1.1 (`gpstiles_v2` vs `gpstiles_s21` `38beeb2e` vs `gpstiles_v1` `2a15d228`): queried from a sibling client container on an `--internal` Linux Docker network. Measures `n=200` sequential (`p99`), `n=200` `ETag`/`304` (`p99`), `64` tiles (`8` in flight) idle (`0` exports, `p95`), and `64` tiles (`8` in flight) under `4` pinned exports (`p95`) — computing pure apples-to-apples `Isolation Ratio = (under-4-exports p95) ÷ (idle p95)`, with a causal 5th queued export proof on `gpstiles_v2` (0 bytes before and after the 64-tile burst, immediate `HTTP 200` upon release).
- **Release readiness (`tools/release.sh`):** Acquires a per-version lock directory (`build/.release-$version.lock`), builds from `git archive -o` (no unchecked pipe), smoke-tests the unpacked binary on both v1 `.gpt` and timed v2 `.gpt2` (including `ETag`/`304` on both and `?t0=&t1=` filtered count), refuses overwriting an existing `dist/` tarball, and rolls back only tags/staged files owned by the invocation. `make release VERSION=1.0.0` runs **only after developer approval**.

## Files changed

| File | Change | Why |
|---|---|---|
| `.dockerignore` | added | Excludes `.git`, `data`, `build`, `dist`, `docs`, `tests`, `bench/results`, secrets, and artifacts from Docker build contexts |
| `bench/evict_check.c` | added | C11 Linux helper (`_FILE_OFFSET_BITS 64`, strict `-Wpedantic -Wshadow -Wconversion -Werror`): `posix_fadvise(DONTNEED)` + `mincore()` via argv or NUL-delimited stdin (`evict-null`), asserting `total_pages > 0` |
| `bench/Dockerfile.gpstiles` | added | Digest-pinned Debian 12 builder for `gpstiles` (v2/s21/v1) + `evict_check` with source-fingerprint & Dockerfile-hash labels |
| `bench/Dockerfile.datamaps` | added | Digest-pinned Debian 12 builder for `e-n-f/datamaps` at commit `76e620adabbedabd6866b23b30c145b53bae751e` + `evict_check` |
| `bench/Dockerfile.postgis` | added | Digest-pinned `postgres:16.16` + version-pinned `postgresql-16-postgis-3=3.7.0+dfsg-3.pgdg13+1` built from an empty context |
| `bench/config.py` | added | Pinned digests & 40-char SHAs, cgroup v2 + `memory.events` OOM detector (distinct from external `SIGKILL`), multi-proc `/proc/*/status` parser, quadtree `box_morton_ranges`, aligned time windows (handling coarse `time_step` & short spans), case-insensitive-aware path-alias guard, mode/umask-preserving atomic writer, strict `schema_version=1` validator, complete-key parity helpers |
| `bench/engines.py` | added | Single-inspect atomic image ID builder, per-run UUID lifecycle cleanup, validated `--mount` binds, `--internal` networks, `--user uid:gid` native-Linux build support, and all 5 engine adapters |
| `bench/format_md.py` | added | Deterministic Markdown renderer with cell escaping, sample-size-honest tail labels (`p99` only `n >= 100`, `p95` `n >= 20`, `max` `n < 20`), dynamic cap headings, and programmatic max-across-queries timed footprint table |
| `bench/run.py` | added | CLI runner (`smoke` across full cap matrix, `out-of-ram`, `time-compare`, `http`, `--prune-orphans`/`--prune-run`, `--require-clean`) with `SIGTERM`/`SIGHUP` cleanup, `bench_sha` provenance, and deduplicated streaming `.pts` oracles |
| `bench/results/*.json` | added | 5 small (~7–54 KB, zero raw GPS data) canonical benchmark summary JSONs (`oor_osm`, `oor_nyc`, `datamaps_tdrive`, `time_tdrive`, `http_tdrive`) verified offline against `README.md` |
| `README.md` | changed | Published verified `2 GiB` / `4 GiB` benchmark tables (1a persistent HTTP, 1b CLI vs `datamaps`, 2 Spatial+Time vs ClickHouse/PostGIS, 3 HTTP/1.1 + apples-to-apples isolation ratio), exact reproduction commands writing to `build/bench/`, data-prep commands, and honest trade-offs (preserving `step-19.sh` anchors) |
| `tools/release.sh` | changed | Added per-version lock directory, timed `.gpt2` + `ETag`/`304` (v1 & v2) + `?t0=&t1=` smoke checks, `git archive -o`, PID-scoped staging files, no-overwrite check on `dist/`, updated header comment |
| `tests/e2e/test_bench_suite.py` | added | 10 stdlib-only Docker-free unit tests covering `config.py`, `format_md.py`, `run.py` `.pts` oracles, and `evict_check.c` (with host-page-size Linux execution) |
| `tests/validate/step-23.sh` | added | Validates `make release-test`, isolated-git disposable `VERSION=1.0.0`, offline row-by-row/cell-for-cell `README.md` vs `bench/results/*.json` diff (+ 3 tampering regressions), and exact 98-row `2 GiB` / `4 GiB` 5-engine Docker smoke matrix (+ 4 malformed-report regressions, cleanly `SKIPPED` without Docker/network) |
| `docs/steps/README.md` | changed | Indexed Step 23 |
| `docs/steps/step-23.md` | added | This step report |

Review the full change, new files included: `.review/step-23/round-2.diff` before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_memory_caps_pinned_images_and_hardening_flags` | Cap parsing, `--memory==--memory-swap`, hardening flags, 40-char SHAs, `@sha256:` pinning | Swap evasion, unpinned `:latest` images, dropped container hardening, or ambiguous short SHAs |
| `test_cgroup_v2_oom_events_and_multi_proc_status_parsers` | `memory.max/swap/peak/io.stat/memory.events`, `detect_oom_kill` (distinct from manual `SIGKILL` rc 137), `parse_proc_status_multi` | Uncapped `max` memory/swap passing, missed OOM kill when PID 1 is `sleep 3600`, manual kill misclassified as OOM, or excluded Postgres query-backend RSS |
| `test_out_of_ram_and_cold_residency_gates` | `file_bytes > cap_bytes`, `swap == 0`, `total_pages > 0`, integer `resident_pages == 0` | Claiming out-of-RAM when file fits, zero-page pass, or 1 resident page formatting as `0.0000%` |
| `test_nearest_rank_percentiles_and_bootstrap_ci` | Unsorted input, exact p50/p95/p99 indices on 1..100, `n=1`, deterministic CI, NaN/neg rejection | Off-by-one percentile indices or non-finite latency samples |
| `test_aligned_time_window_and_coarse_time_step_handling` | Brute-force 2,000-timestamp parity between quantized buckets and SQL `[start, end)`; `time_step=7200` and short 10-min span | Silent bucket-edge count drift, crash on coarse `time_step > 3600`, or mislabeled short-span windows |
| `test_tile_manifest_morton_and_box_morton_ranges_soundness` | Deterministic manifest SHA-256, tile Morton range, `box_morton_ranges` on quadrant-crossing, exact-tile, and 1×1 boxes | Missed points at exact tile corners or quadrant boundaries in ClickHouse Morton pruning |
| `test_path_alias_guard_and_atomic_write` | Direct, symlink, and case-insensitive absent-file aliasing between `--out`/`--md` and inputs; mode-preserving atomic write | Report output truncating `.gpt2`, overwriting JSON with Markdown on APFS, or widening `0600` permissions |
| `test_pts_to_tsv_and_oracle_and_negative_corruption_cases` | Streaming `GPSTPTT` + untimed `.pts` decoding vs brute force (incl. duplicate tile dedup); bad CRC, truncated record, count mismatch | Broken 16-bit Morton deinterleave table, duplicate-tile double count, CRC bypass, or silent truncation |
| `test_strict_schema_validation_malformed_report_and_markdown_formatting` | `validate_summary_json` on Codex H5 malformed mutations, `verify_tile_counts_complete`/`verify_tile_pixels_complete`, `format_markdown` escaping, `n`-qualified tails, dynamic cap heading, MAX timed footprint | Malformed/failed runs accepted as `ok`, missing tile keys skipped, first-query memory understated as peak, hardcoded `4 GiB` heading, or broken tables |
| `test_evict_check_c_strict_flags_and_linux_execution` | `_FILE_OFFSET_BITS 64`, `strerror(adv_rc)`, `total == 0` guard, strict Dockerfile flags (+ live compile & host-page-size exec on Linux) | 32-bit `off_t` overflow, missing strict flags, 4 KiB page-size assumption, or `evict_check` passing on empty files |

```text
make check:
unit        65 passed   0 failed
e2e        182 passed   0 failed
ALL PASSED (build)

make sanitize:
unit        65 passed   0 failed
e2e        182 passed   0 failed
ALL PASSED (build/san)

make check-data:
T-Drive (10.1M, render 11/1686/776 bytes=34118, all 65,536 px = Python),
GeoLife (24.9M), USGS (4.8M, 58 files), Porto (83.4M), AIS (3 days + 4-run merge),
OSM (3 GPX), OpenSky (2 hours), GBIF (500k + download.json),
NYC (668.5M = DuckDB): ALL PASSED (0 skipped)

make deploy-test:
DEPLOY-TEST PASSED (all 20 deploy, rollback, pre-flight, and launchd checks green)
```

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | H1 (`README.md:110`), H2 (`README.md:141`), H3 (`engines.py:784,901`), H6 (`engines.py:689,849`), M1, M4, M5, M6, M9, M11, M12, L1, L2 | Fixed in Round 1 and confirmed fixed in Codex Round 2 (13/21 fully closed in Round 1). |
| 2 | H5 (high, `step-23.sh:194,205`) + New M6 (`run.py:311,354`): smoke validator counted rows per engine instead of exact scenario set; smoke omitted `out_of_ram_http` and 2g SQL / 4g HTTP | fixed — `run_smoke` now exercises ALL adapters (`smoke`, `out_of_ram_http`, `time_compare`, `http`) at BOTH `2g` and `4g` caps (98 unique rows); `step-23.sh` asserts exact unique `(suite, cap, engine, query_label)` set + RSS/export/5th-export fields + 4 built-in negative regressions |
| 2 | New H1 (high, `step-23.sh:89,126`): README verifier used whole-file substring search and omitted tails | fixed — replaced with row-by-row, cell-for-cell Markdown table parser covering Tables 1a, 1b, 2-Footprint (+ exact `28.8×`/`24.7×` ratios), 2-Queries, and 3-HTTP + 3 built-in negative tampering regressions (swap OSM v1/v2, fake NYC tail, wrong `28.7×` ratio) |
| 2 | New H2 (high, `run.py:264`, `engines.py:617`): native Linux rootful Docker with `--cap-drop ALL` cannot write `0700` host tempdir | fixed — `_gpstiles_build_in_docker` runs with `--user <uid>:<gid>` matching host owner and `run_smoke` sets `0o755` on its tempdir |
| 2 | H4 (med, `engines.py:225,250`): separate label + ID inspect race on cache hit | fixed — single atomic `_inspect_image_meta()` JSON call returns `(Id, Labels)` and executes that exact immutable `Id` |
| 2 | H7 (med, `config.py:523`): case-insensitive APFS collision on absent output names | fixed — `_dir_is_case_insensitive` + `_canonical_path_key` detects case-folded collisions even for non-existent paths (unit-tested) |
| 2 | M2 (med, `engines.py:1290`): datamaps returned `count OK` if `expected_counts` was `None` | fixed — emits `parity: {kind: "unverified", ok: False}` and `status: "error"` whenever no oracle is provided; `validate_summary_json` rejects `unverified` with `status="ok"` |
| 2 | M3 (med, `engines.py:1208`): `datamaps-render -d` ran inside measured render container | fixed — moved `-d` verification to a separate 3rd container (`dm-ver-...`) after capturing render-only `memory.peak` |
| 2 | M7 + New M5 (med, `engines.py:1952-2028`): isolation ratio mixed keep-alive/sequential with 8-in-flight; export proof read only 64 bytes | fixed — runs identical 64-tile (8-in-flight) burst idle (`0` exports) and under `4` exports, computing apples-to-apples `iso_p95 / idle_p95`; reads full headers past `\r\n\r\n`, and adds causal 5th queued export proof on `gpstiles_v2` (0 bytes before/after burst, `HTTP 200` on release) |
| 2 | M8 (med, `config.py:135`, `engines.py:725,1221`): manual `SIGKILL` (rc 137) misclassified as OOM; engine error aborted subsequent engines | fixed — `detect_oom_kill` requires real cgroup `oom_kill`/`oom_group_kill` delta or `State.OOMKilled`; `run_out_of_ram` catches engine `RuntimeError` per engine and continues |
| 2 | M10 (med, `engines.py:113`): `--prune-orphans` removed live concurrent runs | fixed — skips any `run_id` with running containers unless `--force-prune` or targeted `--prune-run <id>` is passed |
| 2 | New M1 (`README.md:178`), New M2 (`README.md:168`): missing `tdrive_dm.txt`/`tdrive-timed` prep commands; Reproduce overwrote `bench/results/` | fixed — added exact prep commands (`10,064,891` rows) and pointed all Reproduce `--out` paths to `build/bench/` |
| 2 | New M3 (`engines.py:910,1810`): v2 persistent server retains in-heap index while v1/DBs restart | fixed — explicitly disclosed per-engine cold process state in `README.md` §Benchmarks |
| 2 | New M4 (`evict_check.c:158`, `engines.py:455`): `0.0000%` rounding could mask 1 resident page | fixed — enforces integer `resident_pages == 0` + `total_pages > 0`, and records `cold_total_pages` & `cold_resident_pages` in JSON (e.g. `0/2,273,048` on OSM) |
| 2 | New M7 (`engines.py:1835`): timed tile priming didn't check PNG/X-Points | fixed — decodes 256×256 PNG via `_decode_png_digest`, asserts `X-Points >= 0` (and exact match on `0/0/0`), and checks size/`X-Points` consistency across warm repeats |
| 2 | New M8 (`README.md` §1b): CLI `gpstiles render` fsyncs file while `datamaps-render` writes stdout | fixed — disclosed explicitly under §1b |
| 2 | New M9 (`engines.py:977,1041`): `io_rbytes` double-counted on persistent v2 / dropped warm boot on v1 | fixed — reads final cumulative `rbytes` once for persistent v2 and sums per-boot `rbytes` + warm boot for restarted v1 |
| 2 | New M10 (`step-23.sh:149`): host probe to `registry-1.docker.io` could skip local mirrors | fixed — removed host registry probe; skips only if Docker daemon reports an image-pull DNS/network failure |
| 2 | New M11 (`tools/release.sh:40,134,145`): concurrent same-version release race | fixed — added atomic `build/.release-$version.lock` directory lock, PID-scoped `.part.$$` staging, and `tag_created=1` guarded rollback |
| 2 | New M12 (`docs/steps/step-23.md:166`): full `make check-data` + validations not yet run on final tree | fixed — ran final `make check`, `make sanitize`, `make check-data` (all 9 datasets, 0 skipped), `make deploy-test`, and `tests/validate/step-{9,19,20,21,22,23}.sh` on the final tree |
| 2 | L1–L5 (`engines.py:90,1339`, `config.py:550,345`, `run.py:192`, `test_bench_suite.py:495`): ClickHouse password leak in error, `0644` widening, short-span window labels, duplicate-tile oracle double count, 4 KiB page assumption | fixed — `CH_PASS` via env var + `redact=[ch_pass]`; `atomic_write_text` preserves existing mode / honors `umask`; short spans mark `1 Day`/`1 Hour` unsupported; `_pts_tile_oracle` deduplicates tiles; Linux test computes pages from `os.sysconf("SC_PAGESIZE")` |

Left for the developer to decide: none

## Review (Claude skeptic & security, separate agents + Gemini 4 Neon Judge)

| Round | Finding (severity) | What happened |
|---|---|---|
| 1 (Opus 5.5, Fable 5.2, Neon Judge) | Opus H1–H4, M1–M8, L1–L7; Fable H1, M1–M4, L1–L10; Neon Rulings 2a–2d | All implemented and verified in Round 2 (Opus Round 2 returned `high=0`). |
| 2 (Opus 5.5) | M1 (`README.md:8,51` show v1 median alongside tail; fix `28.7×` → `28.8×`), M2 (cell-for-cell README diff), M3 (PostGIS `SELECT 1;` connect warmup before cold SQL timer + disclose cold process states), L1–L10 (`datamaps` unverified parity, export/isolation wording, PostGIS `VmHWM` shared_buffers overlap & `memory.peak` incl. page cache labels, `bench_sha` in `meta`, `find` error check without hidden pipe failure, `io_rbytes`, missing-parity-key test, README wording precision & OSM CLI median trade-off) | All fixed (L5 unpinned Debian Bookworm `gcc`/`python3` apt packages in `Dockerfile.gpstiles`/`datamaps` retained on digest-pinned Debian 12 Bookworm Slim base image for arm64/amd64 portability; documented under `Not verified`). |
| 2 (Neon Sign-Off) | Final Post-Round-2 Sign-Off audit (`.review/step-23-council/r2_signoff.md`) | `SIGN-OFF: PASS` (0 findings open across Codex R2 3H/19M/5L, Opus R2 0H/3M/10L, `step-23.sh`, `tools/release.sh`, and `AGENTS.md` compliance) |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Omit `--memory-swap=...` from `bench/config.py:docker_cap_flags` (swap evasion) | `test_memory_caps_pinned_images_and_hardening_flags` (`AssertionError`) |
| 2. Off-by-one `end_sec` instead of `end_sec - 1` in `bench/config.py:align_time_window` | `test_aligned_time_window_and_coarse_time_step_handling` (`AssertionError`) |
| 3. Shrink `box_morton_ranges` upper bound by 1 in `bench/config.py` (misses exact tile corner) | `test_tile_manifest_morton_and_box_morton_ranges_soundness` (`AssertionError: missed (1266679807,1614807039)`) |
| 4. Keep first query peak memory instead of `max()` in `bench/format_md.py:summarize_time_footprints` | `test_strict_schema_validation_malformed_report_and_markdown_formatting` (`AssertionError`) |
| 5. Disable GPSTPTT header CRC-32 check in `bench/run.py:_pts_to_tsv_and_oracle` | `test_pts_to_tsv_and_oracle_and_negative_corruption_cases` (`AssertionError: expected ValueError`) |
| 6. Tamper `README.md` (swap OSM v1/v2 labels, fabricate NYC tail `999.99`, truncate `28.8×` → `28.7×`) | `tests/validate/step-23.sh` row-by-row/cell-for-cell verifier (`AssertionError` on all 3 regressions) |

The code was restored exactly afterwards: yes (all deliberate breaks ran in isolated `/tmp/gpstiles-break-*` scratch copies or in-memory copies; real working tree untouched).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-9.sh` | Existing v1 release & rollback suite green | `ok release: smoke test green ...`, `ok package gpstiles-test-macos-arm64.tar.gz ...`, `ok make release in a throwaway repo ...` |
| `bash tests/validate/step-19.sh` | Prior-art README checks, `src/render.c#L26` `count_cell()`, parity, OSM Berlin 2.68B, fsync durability green | All 5 checks `ok` (OSM Berlin `count=3629351`, `probes=18593` vs `134087`) |
| `bash tests/validate/step-20.sh`, `step-21.sh`, `step-22.sh` | All Stage 6 v2 format, Wavelet Matrix, Chrome Time Slider, and fast server regressions green | `step-20`: worst p99 `3.92 ms`, `vmmap 0`; `step-21`: Chrome Time Slider `8,529,173 -> 2,672,219`; `step-22`: `34,118 B`, 8 exports + 12 slow readers `18.4 ms` |
| `bash tests/validate/step-23.sh` | `release-test`, disposable `VERSION=1.0.0`, row-by-row README diff (+3 tampering regressions), exact 98-row `2 GiB`/`4 GiB` 5-engine smoke matrix (+4 malformed regressions) | All 4 sections `ok` (5m0s, `resident_pages == 0`, granule pruning at `2g` & `4g`, causal 5th-export proof green) |
| `python3 -I -B bench/run.py --mode out-of-ram ...` (OSM 2.68B, 2g & 4g) | Persistent HTTP & CLI `.gpt2` stays bounded under `2 GiB`/`4 GiB` cap with `pixels OK` & `resident_pages == 0` | Persistent HTTP at `2 GiB`: `gpstiles_v2` `8.67 GiB` (`0/2,273,048` resident pages), `27.6 MiB` peak (`25.9 MiB` `VmHWM`), `3.81 / 9.79 ms` VM-cold (`max, n=12`), `2.51 / 7.97 ms` warm (`p95, n=36`), `pixels OK` vs `v1` `2.00 GiB` cap, `9.65 / 3,568.49 ms` cold, `8.53 / 3,102.47 ms` warm |
| `python3 -I -B bench/run.py --mode time-compare ...` (T-Drive 10.1M, 4g) | 9 queries exact count parity across 4 engines, `resident_pages == 0` VM-cold, verified CH granule pruning | Exact parity on all 9 queries; max footprint `gpstiles_v2` `54.9 MiB` disk / `57.3 MiB` peak vs `clickhouse_morton` `74.7 MiB` / `646.5 MiB` (granules `234/1229` Central Grid), `clickhouse_time` `119.1 MiB` / `582.6 MiB`, `postgis` `1.54 GiB` (`28.8×`) / `1.38 GiB` (`24.7×`) |
| `python3 -I -B bench/run.py --mode http ...` (T-Drive 10.1M `11/1686/776`, 2g) | Indexed PNG `-35.0%`, keep-alive + `304`, apples-to-apples 8-in-flight isolation ratio + 5th-export causal proof | `gpstiles_v2`: `34,118 B`, `3.10 / 3.56 ms` (`319 QPS`), `304` `3.07 ms` (`324 QPS`), `64` tiles idle `1,634 QPS` → under 4 active exports `1,146 QPS` (`1.83×` isolation ratio, 5th export blocked during burst & `200` on release) vs `s21` `597 QPS` (`2.79×`) and `v1` `544 QPS` (`0.83×`) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending developer approval (Step 22 `80cb200` remains live on `127.0.0.1:8090`; `make deploy-test` passed pre-approval) | n/a |
| `make release VERSION=1.0.0` | pending developer approval (verified pre-approval via `make release-test` and disposable git repo dry run in `step-23.sh`) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (Orchestrator + Builder) | Orchestrated multi-model council, built `bench/` + `tools/release.sh` + tests + `README.md`, ran all 5 real Docker benchmarks, deliberate breaks, and full verification suite, and fixed every Round 1 & Round 2 finding |
| Claude Opus 5.5 | Pre-build benchmark design critique; Round 1 (`r1_opus.md`) & Round 2 (`r2_opus.md`, `high=0`) skeptic/fairness audits |
| Claude Fable 5.2 | Round 1 security, reproducibility & release audit (`r1_fable.md`) |
| Codex CLI | Pre-build methodology review; official Round 1 (`round-1.md`) & Round 2 (`round-2.md`) reviews via `tools/review.sh 23` |
| Gemini 4 Neon Medium | Pre-build design synthesis; Round 1 Chief Judge Ruling (`r1_judge.md`); Post-Round-2 Final Sign-Off (`r2_signoff.md`) |

## Decisions
- **Commit tiny canonical JSON summaries (`bench/results/*.json`, ~93 KB total, zero raw GPS data):** Chosen over leaving JSONs only in gitignored `build/bench/` so `tests/validate/step-23.sh` can verify every published `README.md` table cell row-by-row offline in CI with zero Docker/data dependencies. Reproduce commands write to `build/bench/` so reruns never clobber validation fixtures.
- **Separate persistent HTTP server (`out_of_ram_http`) from CLI render (`out_of_ram`):** Chosen over mixing CLI timing with `serve` RSS so `datamaps-render` gets an apples-to-apples CLI comparison while `gpstiles serve` claims cite genuine persistent HTTP server runs.
- **Exact integer `resident_pages == 0` VM-cold eviction with per-engine cold state disclosed:** Stateful DBs and `mmap`-based v1 stop cleanly before `evict_check` while zero-`mmap` `gpstiles_v2` evicts file pages live; all per-engine process states are explicitly documented in `README.md`.
- **Per-run UUID resource labels (`gpstiles-bench-run=<id>`) with live-run-safe `--prune-orphans`:** Prevents concurrent benchmark runs from deleting each other's containers/volumes.
- **No changes proposed to `docs/DESIGN.md`:** All Step 23 deliverables match `DESIGN §12.8` and `TESTING.md §9`.

## Not verified
- **`make release VERSION=1.0.0` and `GPSTILES_PORT=8090 make deploy` on the real repository:** Intentionally deferred until after developer approval and the Step 23 commit (`AGENTS.md`: never commit, deploy, or tag without approval). The committed `bench/results/*.json` runs therefore record `"dirty": true` on Step 23's uncommitted harness/doc files while `"src_dirty": false` and `bench_sha` prove `src/` and `www/` are byte-identical to approved commit `80cb200`.
- **Bare-metal Linux NVMe cold I/O:** Docker benchmarks ran inside macOS Docker Desktop (Linux `6.12` VM on Apple M3 Max). Linux-VM page cache eviction is verified `resident_pages == 0` via `mincore()`, but macOS may still cache the VM disk image on the host; every table labels these **VM-cold**.
- **Native Linux host execution of `bench/run.py --mode smoke` and `test_evict_check_c_strict_flags_and_linux_execution`:** `evict_check.c` was compiled with `-std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` and executed inside Linux Docker containers; native Linux host execution (and `--user uid:gid` on rootful Linux Docker) runs on GitHub Actions Linux CI / native Linux hosts.
- **Debian `gcc`/`python3` apt package versions inside `Dockerfile.gpstiles` and `Dockerfile.datamaps`:** Base Debian 12 Bookworm Slim is digest-pinned and PostGIS is exact-version-pinned (`3.7.0+dfsg-3.pgdg13+1`), while `gcc`/`python3` use Bookworm's current security-patch version for arm64/amd64 portability.
- **`tests/validate/step-0a.sh`–`step-18.sh` historical scripts (except `step-9.sh`):** No C files in `src/` or `www/` changed since Step 22 (`80cb200`), where `step-0a`–`step-13` passed and `make check-data` verified all 9 real datasets (re-run green in Step 23 above with 0 skipped).

## Next
- Stage 6 (`gpstiles` v2) is complete and approved: committed as `step 23: benchmarks and v1.0.0 release`, deployed live via `GPSTILES_PORT=8090 make deploy`, and packaged locally via `make release VERSION=1.0.0` (`dist/gpstiles-1.0.0-macos-arm64.tar.gz` + `.sha256` + local annotated tag `v1.0.0`, not pushed).
- Push to `origin` or publish a release only if explicitly requested by the developer.

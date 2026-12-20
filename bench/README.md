# Benchmarks (`bench/`)

Reproducible, containerized `4 GiB` and `2 GiB` (`swap=0`) head-to-head benchmarks for `gpstiles` against `gpstiles v1.0.0`, ClickHouse (`ORDER BY morton` and `ORDER BY (ts, morton)`), PostGIS, and `datamaps`.

All committed machine-readable results live in [`bench/results/step30/`](results/step30) (Stage 7 / v2.0 held-out 4 GiB suite) and [`bench/results/`](results) (Stage 6 / v1.0.0 baseline suite). Every table in this document and in [`README.md`](../README.md) is checked cell-for-cell against those JSON artifacts by [`tests/validate/step-30.sh`](../tests/validate/step-30.sh) and [`tests/validate/step-23.sh`](../tests/validate/step-23.sh).

## Methodology & Hardware Disclosure

- **Host:** Apple M3 Max MacBook (`Darwin 27.2.0`, `arm64`, 16 cores, 128 GB RAM) running Docker Desktop `29.2.1` (Linux `6.12` VM).
- **Strict cgroup v2 isolation:** every engine container runs sequentially with `--memory=4g --memory-swap=4g --cpus=4 --pids-limit=4096` (`swap=0`, verified via `/sys/fs/cgroup/memory.max == 4294967296` and `memory.swap.max == 0`). Build/ingest containers are stopped and removed before separate query-only containers are launched over a container-local Linux ext4 volume. HTTP/ClickHouse clients run inside a sibling container on an `--internal` Docker bridge (pure Linux loopback/bridge TCP, no macOS host proxy overhead); PostGIS runs its query client inside the PostGIS container over its local Unix socket (`--network none`), and PostGIS `VmHWM` sums live `postgres` processes (including `shared_buffers` overlap).
- **Uniform pre-warm eviction & provenance:** before launching each measured warm container across **all 5 engines on all 3 datasets**, [`bench/evict_check.c`](evict_check.c) evicts `100%` of staged/ingested/pixel-check file pages (`total_pages > 0`, `resident_pages == 0`, recorded in `pre_warm_total_pages` / `pre_warm_resident_pages`) so NO page cached by an earlier staging, ingest, or pixel-verification container can warm-hit or understate the query container's cgroup `memory.peak`. Every build and query row across all three JSONs was produced under one locked harness fingerprint (`bench_sha = 37ef4c0540408c38`), matching `oracle_sha256`, and recorded `image_digests` (`"dirty": true` in the JSONs reflects uncommitted Step 30 harness/doc files in the working tree when the benchmark ran).
- **VM-cold (guest-cold) caveat:** before every cold trial (`120` distinct trials per dataset per engine), the server container is stopped, `evict_check` invokes `posix_fadvise(POSIX_FADV_DONTNEED)` + `mincore()` and asserts `total_pages > 0` and **`resident_pages == 0`** (`0.0%` Linux-VM resident), and the container is restarted cleanly (`gpstiles` also evicts startup metadata pages before issuing the cold query). On macOS Docker Desktop, host macOS can still cache `Docker.raw`, so cold results are explicitly labeled **VM-cold** rather than bare-metal NVMe physical-cold I/O (bare-metal Linux NVMe benchmarking is scheduled as a separate post-v2.0 run).
- **Pre-declared frozen held-out protocol:** before running any held-out query, [`bench/queries.py`](queries.py) froze a commit-reveal seed (`seed = "gpstiles-step30-v2.0-heldout-20261219"`, `sha256 = 031ec071ee6acf9bbf07b5e5b36ec9cf5cfd8bcc036872f667c8c6c496f8fa96`) using a pure SHA-256 counter-PRNG (identical across Python versions and CPUs). Each dataset has **6 non-tile-aligned spatio-temporal classes** (`{wide, city, local} × {1d, 1h}`) × **100 distinct held-out boxes** (`n = 600` shuffled warm queries after a 20-box disjoint control warm-up; first `20` boxes per class = `n = 120` VM-cold trials) plus **18 companion timed pixel-oracle tiles** (`1,179,648` RGBA pixels per dataset). Every manifest binds both its query geometry (`manifest_sha256`) and every oracle answer, time window, and pixel-grid digest (`oracle_sha256`).
- **Independent raw-data oracles (zero `.pts`/`.gpt2` trust for counts & pixel-count grids):**
  - **T-Drive 10.1M** (`queries_tdrive.json`, sha256 `7c82f80e87bd24d4…`, `10,064,891` pts, `time_step=10s`, 79 boundary nudges → `0` edge ambiguity): standalone zero-shared-code C11 streaming scanner [`bench/raw_oracle.c`](raw_oracle.c) over the 8,911 raw `.txt` files.
  - **NYC Taxi 668M** (`queries_nyc.json`, sha256 `25faeb0196d05fe3…`, `668,475,278` pts, `time_step=1800s`, `2009-01-01` to `2011-05-09` = `859` days, 830 boundary nudges): DuckDB reading the 24 raw TLC Parquet files directly (`SET TimeZone='UTC'`, `asinh(tan(...))` Mercator). On Manhattan's dense coordinate grid, `49,567` points remain within the `±2`-world-unit halo across 209/600 main boxes and 10/10 `ctrl_full` boxes after 3 nudge rounds; all 5 engines still agreed with **`0` count mismatches** and both `gpstiles` engines had **`0` pixel mismatches** against the DuckDB raw oracle.
  - **NOAA AIS 1.2B** (`queries_ais.json`, sha256 `f1a8d21442e9058d…`, `1,216,355,854` pts, `time_step=300s`, 29 boundary nudges → `0` edge ambiguity): standalone [`bench/raw_oracle.c`](raw_oracle.c) streaming the 151 raw daily NOAA `.zip` archives. Anchors are **day-stratified** (`64` reservoir-sampled anchors per daily archive across all 151 days).
  - **RGBA pixel verification scope:** raw per-pixel count grids (`256×256` little-endian `uint64` arrays = `524,288` B/tile, `oracle_sha256`-bound) come strictly from the raw-data oracles and are verified on `gpstiles_v2` and `gpstiles_v100` (ClickHouse and PostGIS are count-only); RGB/alpha palette conversion applies `.gpt2`'s per-zoom `max_pixel[z]` (structurally checked by `gpstiles verify` plus `max(tile_pixels) <= max_pixel[z]`).
- **Pinned baselines & images:**
  - `gpstiles_v2`: Stage 7 `HEAD` (`src_fingerprint = 6cc5db459886+8e5e6d544563df33`; built all 3 datasets with `sha256:35d0329ff778…`, served T-Drive 10.1M with `sha256:35d0329ff778…` and AIS 1.2B & NYC 668M with rebuilt image `sha256:cadb33ba194a…` from the exact same `src_fingerprint`), default `--cache-mib 64` (plus secondary `--cache-mib 512` `DONTNEED` ablation on 668M/1.2B).
  - `gpstiles_v100`: tag `v1.0.0` (`28b5fc056b1c7a2d3c58fdb82ac88a5d25f654ae`, image `sha256:d5bc2823b93c…`) over the exact same `.gpt2` wire format.
  - `clickhouse_morton` & `clickhouse_time`: ClickHouse `26.11.20.21` (`@sha256:666c801aabe5…`), `RowBinary` (`24 B/row`) ingest, `OPTIMIZE TABLE ... FINAL` (`1` active part verified), `max_memory_usage=3GiB`, `max_bytes_before_external_sort/group_by=1.5GiB`, `max_threads=4`, `use_query_cache=0`; `clickhouse_morton` uses up to 32 quadtree covering Morton ranges with `EXPLAIN indexes = 1` pruning verified.
  - `postgis`: native ARM64 PostgreSQL `16.16` + PostGIS `3.7.0` (`sha256:91a77a232981…`), `COPY BINARY` → zero-dead-tuple CTAS, `GiST(geom)` + `btree(ts, x, y)` + `BRIN(ts)`, `VACUUM (FREEZE, ANALYZE)`, `shared_buffers=1GB`, `effective_cache_size=3GB`, `work_mem=64MB`, `maintenance_work_mem=512MB`, `jit=off`, `max_parallel_workers_per_gather=4`.
- **Pre-declared timeouts & failure taxonomy (`schema_version = 2`):** `3600s` ingest, `60s` warm, `180s` cold, 10-timeout per-class censoring (triggers after any 10 timeouts in a class), distinct statuses (`ok`, `oom_killed`, `memory_limit`, `ingest_timeout`, `query_timeout`, `disk_limit`, `censored`, `unsupported_query`, `error`). Every engine across all three datasets completed `600/600` warm and `120/120` cold queries with `0` timeouts, `0` OOM kills, and `0` count/pixel mismatches.

---

## 1. 4 GiB (`swap=0`) Build & `gpstiles verify` Proof

Building and streaming-verifying timed `.gpt2` datasets inside a hard `4 GiB` (`swap=0`, 4 CPU) Docker container with `--mem 1536M` and a `20 Hz` in-container sampler (measuring open unlinked external-sort scratch files via `/proc/<pid>/fd`: `172.8 MiB` on T-Drive, `13.70 GiB` on NYC, `24.92 GiB` on AIS). Cgroup `memory.peak` includes reclaimable Linux page cache written during external merge sort and stayed `<= 4,294,967,296` bytes (`4.00 GiB`) on all three builds; anonymous process memory (`anon` peak / `VmHWM`) stayed at `1.51 GiB / 1.50 GiB` on NYC & AIS (`160.0 MiB / 156.1 MiB` on T-Drive) with `oom_kill = 0` throughout.

| Dataset | `--mem` | `--time-step` | Output Size | Build | `anon` Peak / `VmHWM` | `memory.peak` | `oom_kill` | `verify` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **T-Drive 10.1M** | `1536M` | 10s | **54.9 MiB** | 2.05s | 160.0 MiB / 156.1 MiB | 486.8 MiB | 0 | 0.72s |
| **NYC Taxi 668M** | `1536M` | 1800s | **2.96 GiB** | 145.81s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 47.79s |
| **NOAA AIS 1.2B** | `1536M` | 300s | **4.88 GiB** | 226.35s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 79.80s |

All three outputs passed `gpstiles verify` with `checksums=verified` inside the same `4 GiB` (`swap=0`) cap (`verify` peak `6.5 MiB` on T-Drive, `1.63 GiB` on NYC, `4.00 GiB` on AIS):
- **T-Drive 10.1M:** `points=10064891 runs=1` · `superblocks=2458 pyramid_tiles=71 wm_bits=16 wm_chunks=5632` (`5.72 B/pt`)
- **NYC Taxi 668M:** `points=668475278 runs=7` · `superblocks=163202 pyramid_tiles=4376 wm_bits=16 wm_chunks=373040` (`4.76 B/pt` — 40% smaller than untimed v1 `.gpt`)
- **NOAA AIS 1.2B:** `points=1216355854 runs=13` · `superblocks=296962 pyramid_tiles=14163 wm_bits=16 wm_chunks=678784` (`4.30 B/pt` — 46% smaller than untimed v1 `.gpt`, strictly out-of-RAM at `4 GiB`)

---

## 2. NOAA AIS 1.2B (4.88 GiB — Strictly Out-of-RAM at 4 GiB)

Source artifact: [`bench/results/step30/bench_ais.json`](results/step30/bench_ais.json) · manifest [`queries_ais.json`](results/step30/queries_ais.json) (`f1a8d21442e9058d…`). Scales: `wide` (`~z6`), `city` (`~z9`), `local` (`~z12`) × `{1d, 1h}` across 5 months of global/US vessel positions (`1,216,355,854` points, day-stratified anchors).

### Headline (NOAA AIS 1.2B)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 4.88 GiB | n/a | 164.4 MiB | 1.86 GiB | 5.79 / 17.87 / 27.64 (n=600) | 14.18 / 58.00 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | 4.88 GiB | n/a | 626.0 MiB | 1.87 GiB | 7.50 / 27.55 / 41.40 (n=600) | 15.72 / 81.21 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 4.88 GiB | n/a | 17.8 MiB | 3.12 GiB | 97.91 / 519.53 / 749.06 (n=600) | 395.21 / 2011.72 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 6.10 GiB | 303.3 | 1.34 GiB | 4.00 GiB | 142.29 / 2274.40 / 3315.17 (n=600) | 148.30 / 2002.91 (n=120) | counts OK |
| `clickhouse_time` | ok | 17.47 GiB | 255.3 | 1.29 GiB | 4.00 GiB | 6.35 / 46.59 / 48.72 (n=600) | 37.17 / 57.10 (n=120) | counts OK |
| `postgis` | ok | 186.43 GiB | 3035.9 | 1.48 GiB | 4.00 GiB | 545.88 / 5731.02 / 9279.36 (n=600) | 529.45 / 6286.65 (n=120) | counts OK |

### Per-class breakdown (NOAA AIS 1.2B)

Warm `p50 / p95` ms (`n = 100`/class) with VM-cold `p50` ms (`n = 20`/class) in parentheses:

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v2 (cache 512 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 12.11 / 21.24 (cold 32.20) | 14.90 / 40.71 (cold 60.20) | 347.38 / 746.49 (cold 1136.39) | 958.03 / 2772.24 (cold 872.42) | 41.63 / 48.72 (cold 52.92) | 3413.85 / 5255.73 (cold 3118.89) |
| `wide_1h` | 10.16 / 25.34 (cold 19.28) | 12.47 / 34.43 (cold 35.66) | 121.31 / 303.49 (cold 347.49) | 848.16 / 2690.21 (cold 728.01) | 4.82 / 5.71 (cold 15.10) | 219.19 / 405.34 (cold 181.76) |
| `city_1d` | 6.25 / 16.35 (cold 12.89) | 8.13 / 22.97 (cold 14.26) | 170.99 / 523.28 (cold 597.15) | 143.61 / 452.01 (cold 123.60) | 41.56 / 47.58 (cold 50.92) | 3396.77 / 7957.91 (cold 3091.74) |
| `city_1h` | 5.20 / 11.86 (cold 12.29) | 6.96 / 17.08 (cold 13.51) | 67.07 / 244.12 (cold 353.93) | 148.64 / 557.57 (cold 148.30) | 4.75 / 5.62 (cold 15.16) | 141.06 / 360.13 (cold 145.50) |
| `local_1d` | 2.88 / 8.56 (cold 8.56) | 4.09 / 13.21 (cold 8.35) | 63.32 / 314.01 (cold 394.13) | 27.76 / 111.77 (cold 48.00) | 39.94 / 46.59 (cold 52.04) | 1508.01 / 8579.47 (cold 1882.68) |
| `local_1h` | 2.64 / 7.08 (cold 6.08) | 3.05 / 11.85 (cold 6.38) | 37.19 / 131.70 (cold 156.29) | 22.39 / 102.31 (cold 65.27) | 4.73 / 5.58 (cold 16.38) | 224.13 / 3166.24 (cold 154.33) |

---

## 3. NYC Taxi 668M (2.96 GiB, 4 GiB Cap)

Source artifact: [`bench/results/step30/bench_nyc.json`](results/step30/bench_nyc.json) · manifest [`queries_nyc.json`](results/step30/queries_nyc.json) (`25faeb0196d05fe3…`). Scales: `wide` (`~z10`), `city` (`~z12`), `local` (`~z15`) × `{1d, 1h}` across an **`859`-day span** (`2009-01-01` to `2011-05-09`) concentrated inside one metro area (`668,475,278` pickups and dropoffs).

### Headline (NYC Taxi 668M)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 2.96 GiB | n/a | 195.3 MiB | 2.39 GiB | 13.95 / 43.36 / 58.99 (n=600) | 47.59 / 96.83 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | 2.96 GiB | n/a | 735.0 MiB | 2.54 GiB | 13.14 / 42.08 / 62.57 (n=600) | 59.42 / 191.61 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 2.96 GiB | n/a | 12.8 MiB | 2.59 GiB | 1077.29 / 3701.17 / 4682.56 (n=600) | 2562.83 / 6822.91 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 4.50 GiB | 224.0 | 1.54 GiB | 4.00 GiB | 5118.10 / 10091.91 / 11531.88 (n=600) | 5435.32 / 9384.77 (n=120) | counts OK |
| `clickhouse_time` | ok | 7.83 GiB | 158.8 | 1.23 GiB | 4.00 GiB | 3.32 / 7.46 / 8.67 (n=600) | 11.26 / 16.28 (n=120) | counts OK |
| `postgis` | ok | 103.72 GiB | 1623.8 | 1.47 GiB | 4.00 GiB | 781.93 / 8797.95 / 18969.04 (n=600) | 944.49 / 9299.12 (n=120) | counts OK |

### Per-class breakdown (NYC Taxi 668M)

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v2 (cache 512 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 7.37 / 28.18 (cold 36.22) | 5.08 / 22.16 (cold 37.81) | 890.71 / 3046.69 (cold 2214.08) | 9061.30 / 10991.21 (cold 8568.08) | 6.30 / 7.74 (cold 14.71) | 4348.03 / 18969.04 (cold 5194.86) |
| `wide_1h` | 7.97 / 27.36 (cold 29.99) | 5.12 / 26.29 (cold 30.61) | 353.40 / 1162.54 (cold 1228.25) | 8967.58 / 11160.29 (cold 9019.21) | 2.27 / 2.75 (cold 9.82) | 827.62 / 1418.59 (cold 1022.52) |
| `city_1d` | 23.20 / 57.61 (cold 77.97) | 23.66 / 57.59 (cold 130.94) | 3148.34 / 4831.24 (cold 5271.07) | 5035.58 / 8826.27 (cold 5215.07) | 6.39 / 7.82 (cold 15.37) | 2835.68 / 11102.70 (cold 3511.54) |
| `city_1h` | 24.11 / 46.18 (cold 75.36) | 23.56 / 47.31 (cold 130.30) | 1298.94 / 2186.31 (cold 2976.97) | 5847.66 / 7931.25 (cold 5987.50) | 2.21 / 2.73 (cold 9.95) | 476.91 / 1090.66 (cold 516.61) |
| `local_1d` | 13.22 / 27.75 (cold 40.03) | 13.14 / 31.25 (cold 45.10) | 1477.23 / 2962.58 (cold 2937.37) | 250.20 / 637.64 (cold 632.91) | 6.59 / 8.27 (cold 15.25) | 601.51 / 1314.45 (cold 598.11) |
| `local_1h` | 12.01 / 33.94 (cold 47.59) | 12.26 / 33.27 (cold 47.66) | 672.25 / 1581.53 (cold 1889.37) | 244.41 / 735.54 (cold 621.04) | 2.18 / 2.76 (cold 9.84) | 35.18 / 107.34 (cold 87.65) |

---

## 4. T-Drive 10.1M (54.9 MiB, 4 GiB Cap)

Source artifact: [`bench/results/step30/bench_tdrive.json`](results/step30/bench_tdrive.json) · manifest [`queries_tdrive.json`](results/step30/queries_tdrive.json) (`7c82f80e87bd24d4…`). Scales: `wide` (`~z9`), `city` (`~z12`), `local` (`~z14`) × `{1d, 1h}` across 6.2 days of Beijing taxis (`10,064,891` points).

### Headline (T-Drive 10.1M)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 54.9 MiB | n/a | 59.0 MiB | 113.7 MiB | 0.35 / 1.31 / 3.32 (n=600) | 8.61 / 18.38 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 54.9 MiB | n/a | 7.3 MiB | 60.9 MiB | 96.34 / 282.65 / 356.27 (n=600) | 164.46 / 380.70 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 74.7 MiB | 3.8 | 1.21 GiB | 920.5 MiB | 12.77 / 127.36 / 140.88 (n=600) | 20.54 / 113.48 (n=120) | counts OK |
| `clickhouse_time` | ok | 119.1 MiB | 4.6 | 1.16 GiB | 801.8 MiB | 7.09 / 13.40 / 14.76 (n=600) | 8.74 / 15.36 (n=120) | counts OK |
| `postgis` | ok | 1.54 GiB | 19.3 | 1.16 GiB | 2.64 GiB | 14.85 / 267.52 / 282.66 (n=600) | 117.10 / 630.24 (n=120) | counts OK |

### Per-class breakdown (T-Drive 10.1M)

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 0.52 / 1.74 (cold 14.59) | 138.30 / 326.92 (cold 214.48) | 87.76 / 135.03 (cold 100.14) | 10.59 / 14.54 (cold 13.71) | 254.51 / 282.78 (cold 348.00) |
| `wide_1h` | 0.40 / 1.20 (cold 13.34) | 133.18 / 246.39 (cold 234.43) | 94.92 / 139.04 (cold 106.75) | 2.97 / 4.17 (cold 6.11) | 15.22 / 24.98 (cold 189.70) |
| `city_1d` | 0.38 / 1.35 (cold 11.18) | 120.02 / 322.05 (cold 242.72) | 12.79 / 34.39 (cold 24.78) | 10.63 / 13.97 (cold 13.88) | 77.95 / 232.74 (cold 321.91) |
| `city_1h` | 0.40 / 2.07 (cold 8.40) | 142.42 / 321.60 (cold 152.28) | 15.02 / 37.48 (cold 19.08) | 2.99 / 3.99 (cold 5.83) | 3.51 / 14.85 (cold 30.74) |
| `local_1d` | 0.20 / 0.82 (cold 4.68) | 38.44 / 99.23 (cold 96.50) | 6.77 / 9.80 (cold 9.28) | 9.94 / 13.47 (cold 13.07) | 33.84 / 62.33 (cold 116.10) |
| `local_1h` | 0.18 / 0.61 (cold 5.11) | 36.72 / 87.48 (cold 96.51) | 6.44 / 10.14 (cold 11.64) | 3.03 / 4.03 (cold 5.89) | 2.15 / 11.33 (cold 20.62) |

---

## 5. ClickHouse Morton Granule Pruning (`EXPLAIN indexes = 1`)

Verified directly from ClickHouse's query planner on the representative box of each class for `clickhouse_morton`:

| Dataset | Total Granules | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|
| **T-Drive 10.1M** | 1,229 | 1,086 | 1,084 | 304 | 108 | 25 | 26 |
| **NYC Taxi 668M** | 81,601 | 80,282 | 80,121 | 23,781 | 14,049 | 3,792 | 2,342 |
| **NOAA AIS 1.2B** | 148,481 | 2,697 | 4,826 | 663 | 1,468 | 115 | 150 |

---

## 6. Mechanistic Takeaways & Cache / VM-Cold Analysis

- **Time-first vs Space-first + Wavelet Matrix (`gpstiles_v2` vs `clickhouse_time`):**
  - On **T-Drive 10.1M** (6.2-day span), `gpstiles_v2` beats every engine on all 6 warm classes (`0.35 ms` vs `7.09 ms` `clickhouse_time`, `20.3×` faster; `275×` faster than `v1.0.0`) AND edges `clickhouse_time` on VM-cold median (`8.61` vs `8.74 ms`) at `7.1×–23.8×` lower cgroup peak RAM (`113.7 MiB` vs `801.8 MiB–2.64 GiB`).
  - On **NOAA AIS 1.2B** (5-month global out-of-RAM, `0.0%` Linux-VM resident before warm container start on every engine), `gpstiles_v2 (cache 64 MiB)` beats `clickhouse_time` across aggregate warm p50/p95 (`5.79 / 17.87 ms` vs `6.35 / 46.59 ms`), VM-cold (`14.18 ms` vs `37.17 ms`, `2.6×` faster), all three `1d` classes (`3.4×–13.9×` faster at 64 MiB; `2.8×–9.8×` faster at 512 MiB), and `local_1h`, while beating `v1.0.0` by `16.9×`, `clickhouse_morton` by `24.6×`, and `postgis` by `94.3×` — using **`3.6×` less disk** (`4.88` vs `17.47 GiB`), **`8.0×` less process `VmHWM`** (`164.4 MiB` vs `1.29 GiB`), and **`2.15×` less cgroup `memory.peak`** (`1.86` vs `4.00 GiB`). Only on AIS `wide_1h` (`4.82` vs `10.16 ms`) and `city_1h` (`4.75` vs `5.20 ms`) does `clickhouse_time` edge out `gpstiles_v2`.
  - On **NYC Taxi 668M** (`859`-day span concentrated inside one city), `gpstiles_v2` beats `v1.0.0` by **`77.2×`**, `clickhouse_morton` by **`366.9×`**, and `postgis` by **`56.1×`** (with `35.0×` less disk: `2.96` vs `103.72 GiB`, and `1.68×` lower cgroup `memory.peak`: `2.39` vs `4.00 GiB`). Against `clickhouse_time` (`3.32 / 7.46 ms` aggregate), `gpstiles_v2 (cache 512 MiB)` wins `wide_1d` (`5.08` vs `6.30 ms`), while `clickhouse_time` wins the other 5 classes (and all 6 against `c64`) because a 1-hour slice of an 859-day single-city table is only `0.0049%` of all rows (~32K contiguous rows in a time-sorted table), whereas dense Manhattan boxes decompose into more Morton boundary intervals. The cost of `ORDER BY (ts, morton)` is `2.6×` disk (`7.83 GiB`), `6.4×` process `VmHWM` (`1.23 GiB` vs `195.3 MiB`), `1.68×` cgroup `memory.peak` (`4.00 GiB`), and full-history map tiles scanning the entire table.
- **`--cache-mib 64` (default) vs `--cache-mib 512` (`DONTNEED` ablation) & VM-cold consistency:**
  - Under uniform pre-warm eviction on **AIS 1.2B** (`4.88 GiB` > `4 GiB`), the default `--cache-mib 64` (no `POSIX_FADV_DONTNEED`) outperformed `--cache-mib 512` on warm (`5.79 / 17.87` vs `7.50 / 27.55 ms`), VM-cold (`14.18 / 58.00` vs `15.72 / 81.21 ms`), and process `VmHWM` (`164.4` vs `626.0 MiB`, `3.8×` leaner) at virtually identical cgroup `memory.peak` (`1.86` vs `1.87 GiB`): keeping the checked-data cache small lets Linux's page cache hold ~1.7 GiB of compressed blocks inside the 4 GiB cgroup without `posix_fadvise()` eviction overhead.
  - On **NYC 668M** (`2.96 GiB` < `4 GiB`), `--cache-mib 512` trims warm p50 slightly (`13.14` vs `13.95 ms`, especially `wide_1d`: `5.08` vs `7.37 ms`) by keeping more decompressed WM chunks hot in RAM, while `--cache-mib 64` wins VM-cold (`47.59 / 96.83` vs `59.42 / 191.61 ms`), `VmHWM` (`195.3` vs `735.0 MiB`), and `memory.peak` (`2.39` vs `2.54 GiB`).
  - Bare-metal Linux NVMe testing is still required for physical-cold I/O comparisons free of macOS host `Docker.raw` caching.

---

## 7. Reproduce

```bash
# 1. Regenerate frozen held-out manifests & raw-data pixel/count oracles (requires raw files in data/raw/):
python3 -I -B bench/queries.py --dataset tdrive \
    --out build/step30/queries_tdrive.json --pixels-out build/step30/pixels_tdrive.bin
python3 -I -B bench/queries.py --dataset nyc --allow-residual-ambig \
    --out build/step30/queries_nyc.json --pixels-out build/step30/pixels_nyc.bin
python3 -I -B bench/queries.py --dataset ais \
    --out build/step30/queries_ais.json --pixels-out build/step30/pixels_ais.bin

# 2. 4 GiB (swap=0) build + gpstiles verify proofs:
python3 -I -B bench/run.py --mode build-4g --caps 4g --cpus 4 --mem 1536M --time-step 300 \
    --dataset "NOAA AIS 1.2B" --pts-glob 'data/build/ais-timed/AIS_2023_*.pts' \
    --out-gpt2 data/build/ais-2023-timed.gpt2 --out build/step30/build4g_ais_doc.json

# 3. 4 GiB (swap=0) 5-engine held-out head-to-head (use --cache-mibs 64 for tdrive; 64,512 for nyc/ais):
python3 -I -B bench/run.py --mode held-out --caps 4g --cpus 4 \
    --manifest build/step30/queries_ais.json --pixels build/step30/pixels_ais.bin \
    --gpt2 data/build/ais-2023-timed.gpt2 --pts-glob 'data/build/ais-timed/AIS_2023_*.pts' \
    --build-json build/step30/build4g_ais_doc.json \
    --engines gpstiles_v2,gpstiles_v100,clickhouse_morton,clickhouse_time,postgis \
    --cache-mibs 64,512 --ckpt-dir build/step30/ckpt/ais \
    --out build/step30/bench_ais.json --md build/step30/bench_ais.md

# 4. Format any committed summary JSON back into deterministic GitHub Markdown:
python3 -I -B bench/format_md.py bench/results/step30/bench_ais.json

# 5. Offline validator (verifies all JSONs, README.md, bench/README.md, charts, and multi-arch release reproducibility):
bash tests/validate/step-30.sh
```

---

## 8. Historical v1.0.0 Baseline Benchmarks (Step 23)

All tables below were generated from [`bench/results/`](results) at `v1.0.0` on the same Apple M3 Max MacBook (`arm64`, Docker Desktop `29.2.1`, Linux `6.12` VM, 4 CPUs per container, `swap=0`, verified `resident_pages == 0` VM-cold) and are verified cell-for-cell by [`tests/validate/step-23.sh`](../tests/validate/step-23.sh). Pinned baselines: `gpstiles_v1` (`2a15d228`, pre-v2), `gpstiles_s21` (`38beeb2e`, pre-Step-22), [`e-n-f/datamaps`](https://github.com/e-n-f/datamaps) (`76e620ad`), ClickHouse `26.11.20.21` (`@sha256:666c801a…`), and native ARM64 PostgreSQL `16.16` + PostGIS `3.7.0`.

### 1. Spatial tiles under `2 GiB` and `4 GiB` RAM caps (`swap=0`)

Multi-zoom tile suites (world to zoom 18 on **OSM 2.68B**, 12 tiles; world to zoom 16 on **NYC 668M** and **T-Drive 10.1M**, 8 tiles).

#### 1a. Persistent HTTP server (`gpstiles serve`, isolated Linux `--internal` network)

| Dataset | Cap | Engine | File Size | `RssAnon` / `VmHWM` | `memory.peak` | VM-Cold p50 / tail (ms) | Warm p50 / tail (ms) | Parity |
|---|---:|---|---:|---:|---:|---:|---:|---|
| **OSM 2.68B** | 2 GiB | `gpstiles_v2` | **8.67 GiB** | 23.9 MiB / **25.9 MiB** | **27.6 MiB** | **3.81 / 9.79** (max, n=12) | **2.51 / 7.97** (p95, n=36) | pixels OK |
| **OSM 2.68B** | 2 GiB | `gpstiles_v1` | 19.94 GiB | 268.0 KiB / 1.91 GiB | 2.00 GiB | 9.65 / 3568.49 (max, n=12) | 8.53 / 3102.47 (p95, n=36) | reference (v1) |
| **OSM 2.68B** | 4 GiB | `gpstiles_v2` | **8.67 GiB** | 23.9 MiB / **25.9 MiB** | **27.7 MiB** | **4.00 / 10.03** (max, n=12) | **2.73 / 8.98** (p95, n=36) | pixels OK |
| **OSM 2.68B** | 4 GiB | `gpstiles_v1` | 19.94 GiB | 268.0 KiB / 3.50 GiB | 4.00 GiB | 9.97 / 2605.72 (max, n=12) | 8.61 / 2640.75 (p95, n=36) | reference (v1) |
| **NYC 668M** | 2 GiB | `gpstiles_v2` | **1.54 GiB** | 13.4 MiB / **15.4 MiB** | **16.8 MiB** | **9.39 / 13.23** (max, n=8) | **8.40 / 10.87** (p95, n=40) | pixels OK |
| **NYC 668M** | 2 GiB | `gpstiles_v1` | 4.98 GiB | 264.0 KiB / 1.87 GiB | 2.00 GiB | 135.99 / 801.23 (max, n=8) | 11.19 / 31.57 (p95, n=40) | reference (v1) |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v2` | **33.0 MiB** | 9.2 MiB / **11.2 MiB** | **12.5 MiB** | **4.05 / 6.30** (max, n=8) | **3.02 / 4.33** (p95, n=40) | pixels OK |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v1` | 76.8 MiB | 268.0 KiB / 68.2 MiB | 75.1 MiB | 17.86 / 36.97 (max, n=8) | 3.80 / 8.85 (p95, n=40) | count OK |

#### 1b. CLI tile render (`gpstiles render` vs `datamaps-render`, per-invocation process startup)

| Dataset | Cap | Engine | File Size | CLI `VmHWM` (`ru_maxrss`) | `memory.peak` | VM-Cold p50 / tail (ms) | Warm p50 / tail (ms) | Parity |
|---|---:|---|---:|---:|---:|---:|---:|---|
| **OSM 2.68B** | 2 GiB | `gpstiles_v2` | **8.67 GiB** | **16.0 MiB** | **35.3 MiB** | 22.35 / **28.25** (max, n=12) | 16.40 / **21.18** (p95, n=24) | pixels OK |
| **OSM 2.68B** | 2 GiB | `gpstiles_v1` | 19.94 GiB | 1.90 GiB | 2.00 GiB | **9.49** / 6731.63 (max, n=12) | **8.91** / 2779.99 (p95, n=24) | reference (v1) |
| **OSM 2.68B** | 4 GiB | `gpstiles_v2` | **8.67 GiB** | **16.0 MiB** | **35.2 MiB** | 19.12 / **25.67** (max, n=12) | 16.43 / **21.66** (p95, n=24) | pixels OK |
| **OSM 2.68B** | 4 GiB | `gpstiles_v1` | 19.94 GiB | 3.26 GiB | 4.00 GiB | **9.64** / 2619.46 (max, n=12) | **8.30** / 2531.86 (p95, n=24) | reference (v1) |
| **NYC 668M** | 2 GiB | `gpstiles_v2` | **1.54 GiB** | **9.6 MiB** | **15.4 MiB** | **14.89 / 17.45** (max, n=8) | **12.22 / 14.87** (p95, n=24) | pixels OK |
| **NYC 668M** | 2 GiB | `gpstiles_v1` | 4.98 GiB | 1.09 GiB | 2.00 GiB | 175.20 / 2489.77 (max, n=8) | 20.82 / 271.20 (p95, n=24) | reference (v1) |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v2` | **33.0 MiB** | **9.6 MiB** | **8.8 MiB** | **5.02 / 8.43** (max, n=8) | **4.72 / 6.39** (p95, n=24) | pixels OK |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v1` | 76.8 MiB | 60.8 MiB | 80.7 MiB | 17.39 / 52.49 (max, n=8) | 5.61 / 10.39 (p95, n=24) | count OK |
| **T-Drive 10.1M** | 2 GiB | `datamaps` | 76.8 MiB | 78.7 MiB | 85.2 MiB | 37.72 / 132.55 (max, n=8) | 14.12 / 41.44 (p95, n=24) | count OK (pixel N/A) |

### 2. Spatial + Time filtering head-to-head at `v1.0.0` (`4 GiB` cap, `swap=0`, before Stage 7)

**Footprint (`10,064,891` timed points, `4 GiB` cap, max across all 9 queries):**

| Engine | Disk Size | Max `VmHWM` | Max `memory.peak` (incl. page cache) | Ingest (s) | RSS Scope |
|---|---:|---:|---:|---:|---|
| `gpstiles_v2` | **54.9 MiB** | **28.6 MiB** | **57.3 MiB** | n/a | `gpstiles serve` PID 1 `/proc/1/status` |
| `clickhouse_morton` | 74.7 MiB | 1.02 GiB | 646.5 MiB | 3.0 | all `clickhouse` processes (query-only container) |
| `clickhouse_time` | 119.1 MiB | 1003.1 MiB | 582.6 MiB | 3.1 | all `clickhouse` processes (query-only container) |
| `postgis` | 1.54 GiB (`28.8×`) | 755.2 MiB | 1.38 GiB (`24.7×`) | 20.9 | sum of 6 live `postgres` processes (postmaster + bg + backend; includes `shared_buffers` overlap) |

| Query (3 spatial scales × 3 time windows) | `gpstiles_v2` `/count` warm (tile / VM-cold) ms | `clickhouse_morton` warm (VM-cold) ms | `clickhouse_time` warm (VM-cold) ms | `postgis` warm (VM-cold) ms | Exact Count |
|---|---:|---:|---:|---:|---:|
| World · Full span | **0.14** (tile 0.38 / cold 1.38, n=20) | 45.23 (cold 52.77, n=20) | 21.60 (cold 27.05, n=20) | 320.17 (cold 414.86, n=20) | 10,064,891 |
| World · 1 Day | **2.12** (tile 5.82 / cold 23.00, n=20) | 46.38 (cold 57.28, n=20) | 5.14 (cold 9.37, n=20) | 293.99 (cold 397.34, n=20) | 1,603,706 |
| World · 1 Hour | 2.24 (tile **1.94** / cold 47.18, n=20) | 44.95 (cold 53.37, n=20) | **1.95** (cold 5.30, n=20) | 15.04 (cold 350.39, n=20) | 89,843 |
| Beijing Ring · Full span | **2.40** (tile 3.41 / cold 11.65, n=20) | 86.98 (cold 108.00, n=20) | 37.79 (cold 46.64, n=20) | 305.10 (cold 398.10, n=20) | 7,388,907 |
| Beijing Ring · 1 Day | 256.02 (tile 27.44 / cold 374.73, n=20) | 86.68 (cold 105.69, n=20) | **7.47** (cold 13.34, n=20) | 282.32 (cold 377.90, n=20) | 1,132,149 |
| Beijing Ring · 1 Hour | 217.06 (tile 20.19 / cold 301.89, n=20) | 86.84 (cold 108.00, n=20) | **2.33** (cold 5.66, n=20) | 14.52 (cold 263.26, n=20) | 78,253 |
| Central Grid · Full span | **2.66** (tile 3.76 / cold 11.46, n=20) | 22.18 (cold 31.49, n=20) | 38.18 (cold 51.49, n=20) | 147.72 (cold 1163.44, n=20) | 1,529,625 |
| Central Grid · 1 Day | 609.61 (tile 18.31 / cold 614.89, n=20) | 21.68 (cold 31.14, n=20) | **7.53** (cold 14.19, n=20) | 116.56 (cold 957.42, n=20) | 221,696 |
| Central Grid · 1 Hour | 492.15 (tile 12.26 / cold 674.60, n=20) | 21.22 (cold 31.97, n=20) | **2.39** (cold 6.18, n=20) | 5.46 (cold 513.72, n=20) | 16,861 |

### 3. HTTP/1.1 server, indexed PNG, `304`, and export concurrency (`2 GiB` cap)

Real **T-Drive 10.1M** central Beijing tile `11/1686/776` (`1,849,140` pts, `33,090` lit pixels from [Step 22](../docs/steps/step-22.md)), measured over a Linux `--internal` Docker network from a sibling client container (`n=200` sequential, `n=200` `304`, `64` tiles 8 in flight idle & under 4 pinned exports). Note: Step 27 subsequently moved strong `304` checks inline onto the reactor (`≤ 0.1 ms` p50, 0 `pread`s, `> 20K QPS`).

| Engine | PNG Bytes | Sequential p50 / p99 (ms, n=200) | Seq QPS | `If-None-Match` → `304` p50 / p99 (QPS, n=200) | 64 Tiles (8 in Flight) Idle p50 / p95 (QPS, n=64) | 64 Tiles (8 in Flight) Under 4 Exports p50 / p95 (QPS, n=64) | Isolation Ratio |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`gpstiles_v2` (keep-alive)** | **34,118 B** (`-35.0%`) | **3.10 / 3.56** | **319** | **3.07 / 3.36 ms (324 QPS)** (`0 B`) | **3.85 / 6.70 ms (1634 QPS)** | **5.64 / 12.26 ms (1146 QPS)** | **1.83×** |
| `gpstiles_s21` (`38beeb2e`, close) | 52,467 B | 6.84 / 7.58 | 145 | unsupported | 8.15 / 13.62 ms (841 QPS) | 7.87 / 38.03 ms (597 QPS) | 2.79× |
| `gpstiles_v1` (`2a15d228`, close) | 52,467 B | 8.17 / 9.27 | 122 | unsupported | 9.34 / 45.12 ms (508 QPS) | 9.40 / 37.34 ms (544 QPS) | 0.83× |

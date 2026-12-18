# gpstiles

[![CI](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml/badge.svg)](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml)
[![release](https://img.shields.io/github/v/release/srir84/gps-tile-server)](https://github.com/srir84/gps-tile-server/releases)
[![license: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Billions of GPS points → a zoomable heat map in your browser. One small C program, one file per dataset, on a laptop.**

![2.7 billion GPS points from OpenStreetMap's public traces, the whole world at zoom 2: Europe brightest, every continent's roads, flight paths across the oceans](docs/images/readme-world-gps.jpg)
<sub>OpenStreetMap's public GPS traces, 2013: **2,675,901,374 points** in one `8.67 GiB` `.gpt2` file (vs `19.94 GiB` v1 `.gpt`). Under a hard `2 GiB` Docker cgroup v2 cap (`swap=0`), persistent `gpstiles serve` (v2) serves VM-cold/warm tiles in `3.81 / 9.79 ms` (p50/max, `n=12`) and `2.51 / 7.97 ms` (p50/p95, `n=36`) using `27.6 MiB` peak cgroup memory (`25.9 MiB` `VmHWM`), vs `9.65 / 3,568.49 ms` VM-cold and `8.53 / 3,102.47 ms` warm while thrashing at the `2.00 GiB` cap for `mmap`-based v1.</sub>

## In 30 seconds

- **What:** give it places `(lon, lat)` — and optionally timestamps — and get an interactive heat map (with optional browser Time Slider), exact point counts for any box, and streamed CSV export.
- **What it's not:** a database, a GIS, or a cloud service. One ~300 KB C11 + zlib binary (`gpstiles`), one flat file per dataset.
- **Scale:** tested on 10 real datasets from 4.5 million to **2.7 billion** points. Out-of-RAM `.gpt2` files compress 2.3×–3.2× smaller than raw 64-bit codes (`8.67 GiB` for 2.7B OSM points; `1.54 GiB` for 668M NYC taxi points) and serve with zero `mmap` (`pread()` only) inside a 2 GiB RAM cap.
- **The trick:** each point becomes a 64-bit [Z-order (Morton) code](#the-key-idea-z-order), sorted once. Every map tile at every zoom is one contiguous slice found by two binary searches. `.gpt2` adds superblocked `FOR-64` delta compression with per-block CRC-32, a sparse dense-tile pyramid, an optional Wavelet-Matrix time index (`?t0=&t1=`), 8-bit indexed PNG tiles (`-35%` smaller), and an HTTP/1.1 keep-alive reactor with isolated CSV export workers.
- **Start reading the code at** [`count_cell()` in `src/render.c`](src/render.c#L26): about 30 lines that turned an 83-million-point world tile from 164 ms into 0.6 ms.
- **Data included?** No. You [download datasets](#datasets-none-included) yourself.

<table>
<tr>
<td width="50%"><img src="docs/images/readme-ships.jpg" alt="NOAA AIS ship positions in the Gulf of Mexico: shipping lanes and ports"><br><sub><b>Ships:</b> 1.2 billion AIS positions, Jan–May 2023 (NOAA)</sub></td>
<td width="50%"><img src="docs/images/readme-flights.jpg" alt="One day of aircraft positions from OpenSky: dense over the US and Europe"><br><sub><b>Flights:</b> 57 million aircraft positions in one day (OpenSky)</sub></td>
</tr>
<tr>
<td width="50%"><img src="docs/images/readme-earthquakes.jpg" alt="4.8 million earthquakes since 1900: the Pacific Ring of Fire"><br><sub><b>Earthquakes:</b> 4.8 million since 1900 (USGS)</sub></td>
<td width="50%"><img src="docs/images/readme-nyc.jpg" alt="New York taxi pickups and dropoffs at zoom 12: Manhattan's street grid, Central Park dark, LaGuardia and JFK lit up"><br><sub><b>Taxis:</b> 668 million NYC pickups and dropoffs, 2009–2010</sub></td>
</tr>
</table>

## How it works

![How gpstiles works: import turns each point into a code, build sorts the codes into one file, serve reads tiles from it](docs/images/how-it-works.svg)

1. **`import`** turns each row's longitude and latitude into a 64-bit Z-order code (and optional Unix / ISO-8601 UTC timestamp with `--time-col`). Bad rows are counted by reason and skipped, never guessed.
2. **`build`** sorts the points with a parallel in-place radix sort + external merge sort into either a v1 `.gpt` file (256-byte header + raw 64-bit codes) or a v2 `.gpt2` file (superblocked `FOR-64` compression with per-block CRC-32, a sparse dense-tile pyramid, and an optional Wavelet-Matrix time index).
3. **`serve`** opens v1 `.gpt` via `mmap` and v2 `.gpt2` via pure `pread()` (zero `mmap`), answers over a non-blocking HTTP/1.1 keep-alive `poll()` reactor with 8 tile/API workers and 4 isolated streaming CSV export workers, renders 8-bit indexed `PLTE`+`tRNS` PNGs (with automatic RGBA fallback above 255 distinct colors), and serves strong `ETag` / `304 Not Modified`.
4. **The browser** shows the tiles with Leaflet 1.9.4 (compiled into the binary) over an OpenStreetMap base map, with hover counts, box-draw CSV export, and a Time Slider on timed `.gpt2` datasets.

### The key idea: Z-order

Number the map's squares in a "Z" pattern. In binary, a square's number is its path: two bits per zoom level, each picking a quarter. So **every square inside a tile shares the tile's leading bits, and once sorted they sit side by side.**

![The Z-order trick: number squares in Z order; every tile's squares share their leading bits, so in the sorted file each tile is one contiguous slice at every zoom](docs/images/zorder-trick.png)

One sort serves every zoom: the world is the whole file, each zoom-1 quarter a slice, and so on down to street level.

**Start reading the C code at:**
- [`geo_code()` in `src/geo.c`](src/geo.c#L74) — 64-bit Morton Z-order bit-interleaving (`spread()`)
- [`count_cell()` in `src/render.c`](src/render.c#L26) — 30-line implicit quadtree subdivision (164 ms → 0.6 ms on Porto's world tile)
- [`for64_encode_super()` in `src/for64.c`](src/for64.c#L116) — superblocked Frame-of-Reference delta compression for out-of-RAM `.gpt2` files
- [`wm_range_count_many()` in `src/wm.c`](src/wm.c#L1637) — pure-`pread()` level-synchronous Wavelet-Matrix time filtering
- [`server_run()` in `src/server.c`](src/server.c#L1976) — non-blocking HTTP/1.1 keep-alive `poll()` reactor with isolated export workers

## Design choices, measured

| Idea | What it buys | Measured |
|---|---|---|
| Compressed `.gpt2` (`FOR-64` + CRC-32 + sparse pyramid) read with pure `pread()` | Files bigger than RAM stay fast without `mmap` page-reclamation thrashing | 2.68B OSM points: `8.67 GiB` (vs `19.94 GiB` v1); at `2 GiB` cap (`swap=0`), persistent `gpstiles serve` runs in `3.81 / 9.79 ms` VM-cold (p50/max, `n=12`) & `27.6 MiB` peak vs v1 `9.65 / 3,568.49 ms` & `2.00 GiB` |
| Optional Wavelet-Matrix time index (`GPSTWM1\0`) | Interactive time-range filtering (`?t0=&t1=`) inside the same `.gpt2` file | 10.1M timed T-Drive: `54.9 MiB` (`5.72 B/pt`, still 28.5% smaller than untimed v1), `1.9–5.8 ms` world / `12.3–27.4 ms` city warm filtered PNG tiles, `57.3 MiB` max peak cgroup memory (`28.6 MiB` max `VmHWM` across all 9 queries) |
| 8-bit indexed PNG (`PLTE`+`tRNS`+LUT, RGBA fallback > 255 colors) + TLS `z_stream` | Smaller tiles and faster deflate with zero heap scratch churn | T-Drive `11/1686/776`: `34,118 B` vs `52,467 B` (`-35.0%`), pixel-identical RGBA; Porto z0 p99 `0.94 ms → 0.17 ms` ([Step 22](docs/steps/step-22.md)) |
| Non-blocking HTTP/1.1 keep-alive reactor + isolated 4-worker export pool | Persistent sockets, `ETag`/`304`, and slow CSV exports cannot starve tiles | T-Drive `11/1686/776` (Linux Docker, `2 GiB` cap): `319 QPS` vs `122 QPS` (v1), `3.07 ms` `304`, `1,146 QPS` (`1.83×` isolation ratio vs `1,634 QPS` idle) on 64 tiles (8 in flight) under 4 verified-active exports |
| Z-order codes + counting dense squares by quarters | Any tile at any zoom = one slice, two binary searches; no pre-rendered tiles | Porto's world tile: 164 ms point by point → 0.6 ms (v1) → 0.17 ms (v2) |
| External merge sort + streaming import | Data far bigger than memory; archives read through pipes, never unpacked | 2.68B points (20 GB) sorted with 1 GiB: 20 runs, 4 min 43 s, peak 1.08 GB; `.gpt2` built in 2 min 50 s (`--mem 4G`, 5 runs) |
| Small and strict | C11, zlib only, `-Wall -Wextra -Wconversion -Werror`, ASan + UBSan | ~13,100 lines of C (v1 + v2 `.gpt2` + WM + server), single binary |

### Compared with tools you may know

| Tool | Approach | gpstiles differs by |
|---|---|---|
| [datamaps](https://github.com/e-n-f/datamaps) (Erica Fischer) | Prior-art C renderer: sorts points by Z-order (quadkey) into an `mmap`-ed file and renders dot-density PNG tiles on demand | Builds on the same sorted-Z-order idea; adds exact box and hover counts, streamed CSV export, GPX/polyline import, and a built-in Leaflet page in one binary |
| [adsb.exposed](https://github.com/ClickHouse/adsb.exposed) (ClickHouse) | Columnar database ordered by Web-Mercator Morton code, rendering map tiles over billions of aircraft positions with SQL/time filters and companion sample tables | No database server or query engine: one 300 KB C binary and one flat file per dataset, trading SQL and arbitrary attribute filters for zero setup and < 4 ms startup (`.gpt2` adds optional bucketed time filtering via a Wavelet Matrix) |
| tippecanoe | Pre-builds vector tiles for each zoom, usually dropping points at low zooms to fit tile size limits | v1 draws every tile on demand from sorted points; v2 (`.gpt2`) pre-computes sparse dense-tile pixel histograms (e.g. `279.6 MiB` across zooms `0–24` inside OSM's `8.67 GiB` file) for tiles at or above the pyramid threshold while sparse tiles and partial time-window tiles draw directly from sorted points on request |
| datashader | Rasterizes every point on request, in a Python (NumPy, Numba, Dask) stack | The same aggregate-every-point idea, as a 300 KB C server over a pre-sorted file |
| PostGIS | A spatial database: indexes, arbitrary queries | No database: one sort; answers only points-in-tile and points-in-box, fast |

### Speed and size on real data

Apple-silicon MacBook (16 cores, 128 GB), file in the disk cache. Worst p99: the slowest zoom's 99th-percentile time to draw a tile (`gpstiles bench`: 100 tiles a zoom, drawing only, no HTTP).

| Dataset | Points | `.gpt` file | Build: sorted runs, time (1 GiB buffer) | Worst p99, any zoom |
|---|---:|---:|---|---:|
| Porto taxis | 83 M | 0.7 GB | 1 run, 8 s | 19 ms |
| OpenSky, one day | 57 M | 0.5 GB | 1 run, 38 s with import | 15 ms |
| GBIF sightings, 2024 | 287 M | 2.3 GB | 3 runs, 866 s with import (161 GB `unzip`) | 22 ms |
| NYC taxis 2009–2010 | 668 M | 5.3 GB | 5 runs, 97 s | 50 ms |
| NOAA AIS ships | 1.2 B | 9.7 GB | 10 runs, 149 s | 20 ms |
| OpenStreetMap traces | 2.7 B | 21.4 GB | 20 runs, 283 s | 52 ms |

Cold (file not yet in the disk cache): up to about 0.5 s a tile until the parts in use are read. While other heavy jobs run on the same Mac, OSM's worst p99 has reached 108 ms.

## Benchmarks (Docker, 2 GiB and 4 GiB RAM caps)

All tables below were generated from [`bench/results/`](bench/results) on an Apple M3 Max MacBook (`arm64`, Docker Desktop `29.2.1`, Linux `6.12` VM, 4 CPUs per container) running strictly sequential, isolated containers with hard cgroup v2 caps (`--memory == --memory-swap`, `swap=0`, verified via `/sys/fs/cgroup/memory.max` and `memory.swap.max`). Every cold run stores its dataset/database on a container-local Linux ext4 volume, evicts file pages with `posix_fadvise(POSIX_FADV_DONTNEED)`, and asserts `total_pages > 0` and **`resident_pages == 0`** (`0.0%` Linux-VM resident) via `mincore()` (labeled **VM-cold**, because macOS Docker Desktop can still cache the VM disk image on the host). Per-engine cold process state: persistent `gpstiles_v2` keeps its in-heap superblock directory, pyramid metadata, and CRC-verified bitmap resident while evicting 100% of `.gpt2` file pages; `gpstiles_v1` (`mmap`), ClickHouse, and PostGIS stop cleanly before each cold query so `mmap` page tables, internal mark/uncompressed caches, and `shared_buffers` start empty in addition to 0-page OS eviction (PostGIS sends an untimed `SELECT 1;` after opening `psql` so process startup and authentication are excluded from the cold SQL timer). Every warm run executes an untimed full-workload priming pass first. Tail latencies state the exact sample count `n` (`p99` only when `n ≥ 100`, `p95` when `20 ≤ n < 100`, `max` when `n < 20`). Parity: T-Drive (spatial and timed) is checked against an independent `.pts` brute-force oracle across all tiles/queries; OSM and NYC verify world tile `0/0/0` against `DESIGN §13` independent totals (`2,675,901,374` and `668,475,278`) and check v2 against v1 for exact count and 65,536-pixel RGBA parity across **all** tiles.

Pinned baselines: `gpstiles_v1` (`2a15d228`, pre-v2), `gpstiles_s21` (`38beeb2e`, pre-Step-22), [`e-n-f/datamaps`](https://github.com/e-n-f/datamaps) (`76e620ad`), ClickHouse `26.11.20.21` (`@sha256:666c801a…`, isolated `--internal` network with per-run credentials), and native ARM64 PostgreSQL `16.16` + pinned PostGIS `3.7.0` (`3.7.0+dfsg-3.pgdg13+1` on `@sha256:ce811508…`, `--network none`, Unix socket only).

### 1. Spatial tiles under `2 GiB` and `4 GiB` RAM caps (`swap=0`)

Multi-zoom tile suites (world to zoom 18 on **OSM 2.68B**, 12 tiles; world to zoom 16 on **NYC 668M** and **T-Drive 10.1M**, 8 tiles). On **OSM 2.68B**, both `.gpt2` (`8.67 GiB`, `2,273,048` pages) and v1 `.gpt` (`19.94 GiB`, `5,226,370` pages) are strictly out-of-RAM at both caps (`2.30×` smaller). On **NYC 668M**, `.gpt2` compresses `3.24×` to `1.54 GiB` (fitting under `2 GiB`) while v1 `.gpt` (`4.98 GiB`) exceeds `2 GiB`. On **T-Drive 10.1M**, all three engines fit in RAM at `2 GiB`, and `datamaps` runs across three separate containers (`encode`, `render`, and `-d` count verification) so `memory.peak` measures rendering only.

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

<sub>Output note: `gpstiles render -o /tmp/t.png` writes, `fsync`s, and atomically renames a PNG file on disk per Step 19 durability, whereas `datamaps-render` writes its PNG to stdout. On single-shot OSM CLI renders, `gpstiles_v1`'s lazy `mmap` has a faster median (`9.49` vs `22.35 ms` cold) because v2 parses its superblock index on every CLI invocation, while v2 avoids v1's `2.6–6.7 s` out-of-RAM tail spikes.</sub>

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

### 2. Spatial + Time filtering head-to-head (`4 GiB` cap, `swap=0`)

Real **T-Drive** (`10,064,891` timed points, 6.2-day span, `--time-step 10`). Every time window is bucket-aligned (`t0 = time_min + k × 10`, SQL `ts >= t0 AND ts < end`) and verified for **exact count parity** across all four engines (`n=20` primed warm median; `n=1` verified `resident_pages == 0` VM-cold). ClickHouse runs in **two separate query-only containers** (one `ORDER BY morton` using up to 32 quadtree-decomposed covering Morton ranges with `EXPLAIN indexes = 1` granule pruning verified: `234/1,229` on Central Grid, `950/1,229` on Beijing Ring; one `ORDER BY (ts, morton)`), both over the same Linux `--internal` TCP network as `gpstiles_v2`. PostGIS uses zero-dead-tuple CTAS load (no unused `morton` column), GiST(`geom`), composite B-tree(`ts, x, y`), and BRIN(`ts`), `VACUUM (FREEZE, ANALYZE)`, `jit=off`, and `--network none` (Unix socket only).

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

Real **T-Drive 10.1M** central Beijing tile `11/1686/776` (`1,849,140` pts, `33,090` lit pixels from [Step 22](docs/steps/step-22.md)), measured over a Linux `--internal` Docker network from a sibling client container: `n=200` sequential requests (`p99`), `n=200` `If-None-Match` → `304` (`p99`), `64` tiles (`8` in flight, `p95`) with `0` exports (idle concurrent baseline), and `64` tiles (`8` in flight, `p95`) while `4` full-world CSV exports are pinned open (on `gpstiles_v2`, a 5th queued export was verified blocked with 0 bytes before and after the 64-tile burst and immediately admitted with `HTTP 200` upon release, proving all 4 export workers remained saturated throughout). `Isolation Ratio = (8-in-flight p95 under 4 exports) ÷ (8-in-flight p95 idle)`.

| Engine | PNG Bytes | Sequential p50 / p99 (ms, n=200) | Seq QPS | `If-None-Match` → `304` p50 / p99 (QPS, n=200) | 64 Tiles (8 in Flight) Idle p50 / p95 (QPS, n=64) | 64 Tiles (8 in Flight) Under 4 Exports p50 / p95 (QPS, n=64) | Isolation Ratio |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`gpstiles_v2` (keep-alive)** | **34,118 B** (`-35.0%`) | **3.10 / 3.56** | **319** | **3.07 / 3.36 ms (324 QPS)** (`0 B`) | **3.85 / 6.70 ms (1634 QPS)** | **5.64 / 12.26 ms (1146 QPS)** | **1.83×** |
| `gpstiles_s21` (`38beeb2e`, close) | 52,467 B | 6.84 / 7.58 | 145 | unsupported | 8.15 / 13.62 ms (841 QPS) | 7.87 / 38.03 ms (597 QPS) | 2.79× |
| `gpstiles_v1` (`2a15d228`, close) | 52,467 B | 8.17 / 9.27 | 122 | unsupported | 9.34 / 45.12 ms (508 QPS) | 9.40 / 37.34 ms (544 QPS) | 0.83× |

### Reproduce these benchmarks

Exact commands to reproduce [`bench/results/`](bench/results) (outputs go to `build/bench/` so reruns never overwrite the committed validation fixtures):

```bash
# Quick 5-engine smoke test (no external data needed; builds pinned images, runs at 2g & 4g caps):
python3 -I -B bench/run.py --mode smoke --caps 2g,4g --cpus 4 --out build/bench-smoke.json

# Prepare timed T-Drive .pts/.gpt2 and datamaps lat,lon input (10,064,891 accepted points; clamps lon=180 to 179.999999 for datamaps):
build/gpstiles import --time-col 2 --lon-col 3 --lat-col 4 -o data/build/tdrive-timed.pts data/raw/tdrive_txt/*.txt
build/gpstiles build --time-step 10 -o data/build/tdrive-timed.gpt2 data/build/tdrive-timed.pts
mkdir -p build/bench && awk -F, 'NF>=4 { lon=$3+0; lat=$4+0; if (!(lon==0&&lat==0) && lon>=-180 && lon<=180 && lat>=-85.05112878 && lat<=85.05112878) { if (lon>=180) lon=179.999999; printf "%.6f,%.6f\n", lat, lon } }' data/raw/tdrive_txt/*.txt > build/bench/tdrive_dm.txt

# §1 OSM 2.68B out-of-RAM (2 GiB & 4 GiB caps, CLI + persistent HTTP, 12 world-to-z18 tiles):
python3 -I -B bench/run.py --mode out-of-ram --gpt1 data/build/osm-gps.gpt --gpt2 data/build/osm-gps.gpt2 \
    --expected-world-count 2675901374 --dataset "OSM 2.68B" \
    --tiles 0/0/0,2/2/1,5/16/10,8/134/85,10/511/340,11/1059/679,12/2047/1362,14/8191/5448,16/32766/21794,18/131066/87179,10/301/384,12/3635/1612 \
    --caps 2g,4g --cpus 4 --warm-repeats 2 --http-warm-repeats 3 --out build/bench/oor_osm.json

# §1 NYC 668M (2 GiB cap; --allow-fits-ram required because .gpt2 compresses to 1.54 GiB < 2 GiB):
python3 -I -B bench/run.py --mode out-of-ram --gpt1 data/build/nyc-taxi.gpt --gpt2 data/build/nyc-taxi.gpt2 \
    --expected-world-count 668475278 --dataset "NYC 668M" \
    --tiles 0/0/0,5/9/12,8/75/96,10/301/384,11/602/769,12/1205/1539,14/4824/6157,16/19296/24628 \
    --caps 2g --cpus 4 --warm-repeats 3 --http-warm-repeats 5 --allow-fits-ram --out build/bench/oor_nyc.json

# §1 T-Drive 10.1M vs datamaps & v1 (2 GiB cap, independent .pts oracle):
python3 -I -B bench/run.py --mode out-of-ram --gpt1 data/build/tdrive.gpt --gpt2 data/build/tdrive.gpt2 \
    --oracle-pts data/build/tdrive-timed.pts --datamaps-txt build/bench/tdrive_dm.txt --dataset "T-Drive 10.1M" \
    --tiles 0/0/0,6/52/24,8/210/97,10/843/388,11/1686/776,12/3372/1552,14/13490/6210,16/53960/24840 \
    --caps 2g --cpus 4 --warm-repeats 3 --http-warm-repeats 5 --allow-fits-ram --out build/bench/datamaps_tdrive.json

# §2 Spatial + Time 9-query head-to-head vs ClickHouse (x2) & PostGIS (4 GiB cap, n=20 warm):
python3 -I -B bench/run.py --mode time-compare --timed-pts data/build/tdrive-timed.pts \
    --gpt2 data/build/tdrive-timed.gpt2 --dataset "T-Drive 10.1M" --preset tdrive \
    --caps 4g --cpus 4 --warm-repeats 20 --out build/bench/time_tdrive.json

# §3 HTTP/1.1 keep-alive, indexed PNG, 304, and 4-export concurrency isolation (2 GiB cap, n=200):
python3 -I -B bench/run.py --mode http --gpt1 data/build/tdrive.gpt --gpt2 data/build/tdrive.gpt2 \
    --dataset "T-Drive 10.1M" --tiles 11/1686/776 --caps 2g --cpus 4 --n-reqs 200 --out build/bench/http_tdrive.json
```

### Honest trade-offs: where other tools beat `gpstiles`

| Workload | Winner | Why (mechanistic trade-off) |
|---|---|---|
| **Arbitrary non-tile-aligned bbox + narrow time slice** (`/count?bbox=...&t0=&t1=`) | **ClickHouse (time-first)** (`2.0–7.5 ms` warm / `5.3–14.2 ms` cold) & **PostGIS** (`5.5–15.0 ms` warm on 1h) | A map tile is 1 contiguous Morton range (`1.9–5.8 ms` world, `12.3–27.4 ms` city filtered PNG in `gpstiles_v2`), whereas an arbitrary `bbox` decomposes along its 4 borders into hundreds of deep 1 cm Z-order edge fragments, multiplying 16-level Wavelet-Matrix `pread()` passes (`217–610 ms`). ClickHouse `ORDER BY (ts, morton)` scans one contiguous time slice in RAM and filters `x, y` in SIMD. |
| **Arbitrary SQL & multi-column filters** (`WHERE fare > 20 AND passenger_count = 3`, joins, streaming inserts) | **ClickHouse** | `gpstiles` stores only `(x, y)` (plus 1 optional bucketed time dimension in `.gpt2`) in an immutable file. |
| **Transactional CRUD, polygons/lines, spatial joins, CRS reprojection** | **PostGIS** | `gpstiles` is strictly read-only Web Mercator points; PostGIS trades `28.8×` larger disk (`1.54 GiB` vs `54.9 MiB` on T-Drive) and `24.7×` higher peak cgroup memory (incl. page cache, `1.38 GiB` vs `57.3 MiB`) for a full relational GIS engine. |
| **Exact sub-second timestamp filtering over multi-year spans** | **ClickHouse / PostGIS** | `.gpt2`'s Wavelet Matrix quantizes timestamps into ≤ 65,536 buckets (`--time-step`, e.g. 10 s for 6.2-day T-Drive; exact 1 s for spans ≤ 18.2 h). |
| **Single-shot CLI render median on multi-GB files** | **`gpstiles_v1` (`mmap`)** | On OSM 2.68B CLI invocations, v1's lazy `mmap` has a faster median (`9.49` vs `22.35 ms` cold) because v2 parses its superblock index on every process start — though v1 pays `2.6–6.7 s` tail spikes under a `2 GiB` cap and loses `2.5–3.5×` at median in persistent `serve` mode. |
| **Minimalist static dot-density map rendering** | **`datamaps`** | Fewer lines of C if you only want static CLI dot-density PNGs with no HTTP server, box counts, CSV export, compression, or time filtering. |

## Quick start

Needs macOS or Linux with `cc`, `make`, zlib and Python 3 (macOS: `xcode-select --install`; Debian/Ubuntu: `apt install build-essential zlib1g-dev`). Google Chrome, if installed, runs a few browser tests too (on Linux: `export GPSTILES_CHROME=/usr/bin/google-chrome`).

### 1. Build, test, and run a 5-second local demo (no data download)

```bash
git clone https://github.com/srir84/gps-tile-server.git
cd gps-tile-server
make
make check
make demo    # generates 2M synthetic timed global flights (.gpt2), serves http://127.0.0.1:8080
```

`make` builds `build/gpstiles`; `make check` ends with `ALL PASSED (build)`. `make demo` pipes 2,000,000 synthetic timed global great-circle flight points (with a westward diurnal daylight wave, labeled synthetic) through `import --time-col` and `build` into a `.gpt2` file and opens the interactive heat map + Time Slider with zero dataset downloads.

### 2. A real map (2 minutes)

4.5 million NYC Uber pickups: 210 MB of CSV from FiveThirtyEight on GitHub, no account.

```bash
mkdir -p data/raw/uber-nyc-2014 data/build
for m in apr may jun jul aug sep; do
  curl -fL -o "data/raw/uber-nyc-2014/uber-raw-data-${m}14.csv" \
    "https://raw.githubusercontent.com/fivethirtyeight/uber-tlc-foil-response/master/uber-trip-data/uber-raw-data-${m}14.csv"
done
build/gpstiles import --lat-col 2 --lon-col 3 --skip 1 -o data/build/uber.pts data/raw/uber-nyc-2014/*.csv
build/gpstiles build -o data/build/uber.gpt data/build/uber.pts
build/gpstiles serve data/build/uber.gpt
```

Expect `rows=4534327 imported=4534327 …` from `import` and `points=4534327 runs=1` from `build`. Then open http://127.0.0.1:8080, zoom into Manhattan, hover for counts, try **Draw a box**.

### 3. Your own data

Delimited text with numeric longitude and latitude columns (counted from 1; quoted fields aren't parsed), or GPX:

```bash
build/gpstiles import --lon-col 3 --lat-col 4 --skip 1 -o mine.pts my-points.csv
build/gpstiles import --gpx -o tracks.pts *.gpx
build/gpstiles build -o mine.gpt mine.pts tracks.pts
build/gpstiles serve mine.gpt
```

`--delim tab` reads TSV. `import` also reads a pipe, so archives need no unpacking: `unzip -p big.zip | build/gpstiles import … /dev/stdin`. It prints how many rows it skipped, by reason (at 0,0, off the map, not a number).

## Datasets: none included

- **The repo has no datasets**: code, tests and docs only (under 10 MB). The tests use tiny fixture files in [`tests/fixtures/`](tests/fixtures) and inputs they generate.
- **No dataset is ever downloaded automatically.** `make check` only talks to its own test server on 127.0.0.1. The map page loads OpenStreetMap's base map from the internet.
- **You fetch what you want** into `data/raw/` (ignored by git): with a script in [`tools/`](tools) that downloads and verifies it, or by hand from the publisher.

| Dataset | Points | You download | How | Account |
|---|---:|---:|---|---|
| [NYC Uber pickups](https://github.com/fivethirtyeight/uber-tlc-foil-response), Apr–Sep 2014 | 4.5 M | 210 MB | `curl` ([Quick start](#2-a-real-map-2-minutes)) | no |
| [T-Drive](https://www.microsoft.com/en-us/research/publication/t-drive-trajectory-data-sample/), Beijing taxis, one week | 10.1 M | 84 MB | manual: Microsoft Research | no |
| [GeoLife](https://www.microsoft.com/en-us/download/details.aspx?id=52367), 182 people's GPS traces | 24.9 M | 313 MB | manual: Microsoft download centre | no |
| [USGS earthquakes](https://earthquake.usgs.gov/fdsnws/event/1/), 1900–2026, worldwide | 4.8 M | 874 MB | script: `tools/fetch-usgs.py` (40 min; checked against USGS's counts) | no |
| [Porto taxis](https://archive.ics.uci.edu/dataset/339/taxi+service+trajectory+prediction+challenge+ecml+pkdd+2015), one year | 83 M | 534 MB | manual: UCI Machine Learning Repository | no |
| [OpenSky aircraft](https://opensky-network.org/data/scientific), one day (2022-06-27) | 57 M | 3.9 GB | script: `tools/fetch-opensky.py` (6 min; checksums verified) | no |
| [NYC yellow taxis](https://www.nyc.gov/site/tlc/about/tlc-trip-record-data.page), 2009–2010 | 668 M | 11 GB | manual: TLC Parquet, via `tools/nyc-taxi.py` (DuckDB) | no |
| [NOAA AIS ships](https://hub.marinecadastre.gov/pages/vesseltraffic), Jan–May 2023 | 1.2 B | 47.6 GB | script: `tools/fetch-ais.sh` (each day verified) | no |
| [OpenStreetMap GPS traces](https://planet.openstreetmap.org/gps/), 2013 | 2.7 B | 22 GB | manual: one `tar.xz` (check its `.md5`) | no |
| [GBIF](https://www.gbif.org/) species sightings, 2024 | 287 M | 35 GB | script: `tools/fetch-gbif.py` (GBIF prepares it: about 25 min) | yes, free |

Terms differ: OpenSky's samples are for non-profit research, education and testing; a GBIF download carries the most restrictive license of its records (2024's: CC BY-NC 4.0, non-commercial) and is cited by its DOI (the script prints it); OpenStreetMap data is © OpenStreetMap contributors.

<details>
<summary><b>The import command for each dataset</b></summary>

`gpstiles` below is `build/gpstiles`: use its full path if you `cd` elsewhere. Then `build` and `serve` as in the Quick start. Where a command writes `X.pts.new` and then `mv`s it, `set -o pipefail` (zsh: `setopt pipefail`) keeps a failed or cut-off source from leaving a short file.

| Dataset | Import |
|---|---|
| T-Drive | unzip into `data/raw/tdrive_txt/`, then `gpstiles import --lon-col 3 --lat-col 4 -o tdrive.pts data/raw/tdrive_txt/*.txt` |
| GeoLife | unzip into `data/raw/geolife/`; from inside `Geolife Trajectories 1.3/Data`: `gpstiles import --lat-col 1 --lon-col 2 --skip 6 -o geolife.pts */Trajectory/*.plt` |
| USGS | `tools/fetch-usgs.py data/raw/usgs`; from inside `data/raw/usgs`: `gpstiles import --lat-col 2 --lon-col 3 --skip 1 -o earthquakes.pts usgs-*.csv` |
| Porto | `train.csv` in `data/raw/porto/`: `gpstiles import --polyline 9 --skip 1 -o porto.pts data/raw/porto/train.csv` (column 9 holds each trip's `[[lon,lat],...]`) |
| OpenSky | `tools/fetch-opensky.py data/raw/opensky 2022-06-27`; for each hour HH: `set -o pipefail; tar -xOf data/raw/opensky/states_2022-06-27-HH.csv.tar '*.csv.gz' \| gunzip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1 -o HH.pts.new /dev/stdin && mv HH.pts.new HH.pts`; then `build` all 24 `.pts` |
| NYC taxis | Parquet files in `data/raw/nyc-taxi/`; `python3 -m venv data/tools/venv && data/tools/venv/bin/pip install duckdb==2.0.0`; then `set -o pipefail; data/tools/venv/bin/python tools/nyc-taxi.py data/raw/nyc-taxi/*.parquet \| gpstiles import --lon-col 1 --lat-col 2 --skip 1 -o nyc.pts.new /dev/stdin && mv nyc.pts.new nyc.pts` |
| NOAA AIS | `tools/fetch-ais.sh data/raw/ais 2023-01-01 2023-05-31`; per day: `set -o pipefail; unzip -p data/raw/ais/AIS_2023_01_01.zip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1 -o AIS_2023_01_01.pts.new /dev/stdin && mv AIS_2023_01_01.pts.new AIS_2023_01_01.pts`; then `gpstiles build -o ais-2023.gpt AIS_2023_*.pts` |
| OSM traces | `gpx-planet-2013-04-09.tar.xz` in `data/raw/osm-gps/`: `set -o pipefail; xz -dc data/raw/osm-gps/gpx-planet-2013-04-09.tar.xz \| tar -xOf - \| gpstiles import --gpx -o osm-gps.pts.new /dev/stdin && mv osm-gps.pts.new osm-gps.pts` (about 30 min) |
| GBIF | a free login at gbif.org, saved in `~/.config/gpstiles/gbif.netrc` as `machine api.gbif.org login USER password PASS` (`chmod 600`); `tools/fetch-gbif.py data/raw/gbif 2024`; then `set -o pipefail; unzip -p data/raw/gbif/KEY.zip \| gpstiles import --delim tab --lat-col LAT --lon-col LON --skip 1 -o gbif.pts.new /dev/stdin && mv gbif.pts.new gbif.pts` (LAT, LON: the columns `decimalLatitude`, `decimalLongitude`) |

Too many files for one command line: run from inside their folder, or import in batches and pass all the `.pts` to `build`.
</details>

## Reference

### Commands

| Command | Does |
|---|---|
| `gpstiles import (--lon-col C --lat-col C \| --polyline C) [--time-col C] [--delim D] [--skip N] -o OUT.pts FILE...` | Text rows → `.pts`; prints kept and skipped counts. `--polyline C`: list of `[lon,lat]` pairs; `--time-col C`: UTC ISO-8601 or signed Unix seconds → timed `.pts` |
| `gpstiles import --gpx -o OUT.pts FILE...` | GPX track points → `.pts` (no `--delim`, `--skip`, or `--time-col`) |
| `gpstiles build [--mem 1G] [--tmp DIR] [--format v1\|v2] [--time-step S] -o OUT.gpt\|OUT.gpt2 IN.pts...` | Sorts the points into one `.gpt` (v1) or compressed out-of-RAM `.gpt2` (v2) file (`--format` defaults to `v2` when `-o` ends with `.gpt2`, else `v1`; timed `.pts` build `.gpt2` with an embedded Wavelet-Matrix time index) |
| `gpstiles serve [--host 127.0.0.1] [--port 8080] [--timeout 10] FILE.gpt\|.gpt2...` | The map and the API for up to 32 datasets (v1 `.gpt` and v2 `.gpt2` side by side); `--port 0` picks a free port; `--timeout`: seconds a client has to send its request |
| `gpstiles info FILE.gpt\|.gpt2` | Point count, file size, bounds, start view, densest pixel per zoom (plus `format`, `superblocks`, `pyramid_tiles` for `.gpt2`, and `time_min`, `time_max`, `time_step`, `time_bits` when timed) |
| `gpstiles count FILE.gpt\|.gpt2 Z X Y [--t0 SEC --t1 SEC]` | Points in one map tile (optionally matching quantized bucket start times in `[t0, t1]`) |
| `gpstiles render FILE.gpt\|.gpt2 Z X Y [--t0 SEC --t1 SEC] -o tile.png` | Draws one tile to a PNG (optionally matching quantized bucket start times in `[t0, t1]`) |
| `gpstiles where LON LAT --zoom Z` | The tile `Z/X/Y` containing a place |
| `gpstiles bench FILE.gpt\|.gpt2 [--t0 SEC --t1 SEC]` | Tile drawing speed at each zoom (p50/p99 in ms), unfiltered or time-filtered |
| `gpstiles --version` (`version`) | Prints `gpstiles <version>` |

### HTTP API

Read-only over HTTP/1.1 with persistent keep-alive connections, fixed tile/API and isolated CSV export worker pools (`503` with `Retry-After: 1` if exports saturate), and strong `ETag` / `Cache-Control: private, no-cache` (`If-None-Match` → `304`). A dataset's id is its file name without `.gpt` or `.gpt2` (1 to 32 of `a-z 0-9 - _`). A box is `bbox=west,south,east,north` in degrees, edges included; it can't cross the 180° line (the map page splits such a box in two). For timed `.gpt2` datasets, timestamps are quantized down to `time_step`-second buckets from `time_min` (≤ 65,536 buckets; pass `--time-step 1` for exact seconds on spans up to 65,535 s), and `t0`/`t1` matches closed intervals over bucket start times `time_min + b × time_step ∈ [t0, t1]`.

| Request | Returns |
|---|---|
| `GET /api/datasets` | JSON: every dataset's id, points, bounds, start view, densest pixel per zoom, `"format"` (`1` or `2`), and optional `"time"` metadata |
| `GET /api/datasets/{id}` | JSON: one dataset |
| `GET /api/datasets/{id}/count?bbox=w,s,e,n[&t0=S&t1=S]` | JSON `{"id": ..., "count": N}`: points in the box (optionally whose bucket start time `time_min + b × time_step` is in `[t0, t1]`) |
| `GET /api/datasets/{id}/export.csv?bbox=w,s,e,n[&limit=N][&t0=S&t1=S]` | CSV `lon,lat` of the points in the box, at most `limit` rows (1 to 1,000,000, the default); headers `X-Total-Points`, `X-Rows` |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=S&t1=S]` | A 256 × 256 heat-map tile; header `X-Points` |

```bash
curl 'http://127.0.0.1:8080/api/datasets/uber/count?bbox=-73.83,40.62,-73.74,40.67'
```

<details>
<summary><b>Run it as a background service on your Mac</b></summary>

| Command | Does |
|---|---|
| `make deploy` | Build, test, install to `~/.local/gpstiles/`, start (and at login), smoke-test; roll back if that fails |
| `make status` | Is it running, which version, does it answer |
| `make rollback` | Back to the previous version |
| `make undeploy` | Stops the service (files stay in `~/.local/gpstiles/`) |

It serves the `.gpt` files listed in `~/.local/gpstiles/datasets.conf`, one absolute path per line. Create it first:

```bash
mkdir -p ~/.local/gpstiles && echo "$PWD/data/build/uber.gpt" > ~/.local/gpstiles/datasets.conf
```

It listens on 127.0.0.1:8080. Another port: `make undeploy`, then `GPSTILES_PORT=8090 make deploy` (and the same prefix on later `make` commands). Logs: `~/.local/gpstiles/logs/serve.log`.
</details>

<details>
<summary><b>Checks</b></summary>

| Command | Runs | Needs data |
|---|---|---|
| `make check` | Unit, random-input, bad-input and end-to-end tests (about 2 minutes) | no |
| `make sanitize` | The same under AddressSanitizer and UndefinedBehaviorSanitizer | no |
| `make tsan` | The same under ThreadSanitizer (concurrency & atomic race detection) | no |
| `make demo` | Generate 2,000,000 synthetic timed global flights into `.gpt2` and serve on `127.0.0.1:8080` | no |
| `make check-data` | Each downloaded dataset against `awk`, Python or DuckDB (minutes; a dataset you don't have is SKIPPED) | yes |
| `make verify` | All of the above plus every step's validation script, with screenshots in `build/validate/` (40–90 minutes with every dataset, depending on what is cached) | yes |
</details>

## How it was built

Written with AI coding agents in small, reviewed steps, from 10 million Beijing taxi points to 2.7 billion worldwide; the developer chose the datasets and the scope, and approved the design and every step. Every count is checked against a separate tool, never against gpstiles itself (`awk`, DuckDB, Python, or the publisher's own totals), and each step planted bugs on purpose to show its tests catch them.

Step reports, with real output, planted bugs and review findings: [`docs/steps/`](docs/steps/README.md). Design, with pictures: [`docs/DESIGN.md`](docs/DESIGN.md). Test strategy: [`docs/TESTING.md`](docs/TESTING.md).

```text
src/        the program: import, build (external sort + radix), for64, gpt2, wm (Wavelet Matrix), tilefile, render, area, server
www/        the map page (HTML, CSS, JS, Time Slider) and Leaflet 1.9.4, compiled into the program
bench/      reproducible Dockerized 2 GiB / 4 GiB benchmark suite vs ClickHouse, PostGIS, datamaps, and v1
tools/      download scripts (fetch-usgs.py, fetch-ais.sh, fetch-opensky.py, fetch-gbif.py), deploy, release, and review scripts
tests/      unit (C), end-to-end (Python), fixtures, data checks, per-step validation scripts
docs/       DESIGN.md, TESTING.md, steps/ (one report per step)
AGENTS.md   instructions for the coding agents (CLAUDE.md and .claude/ point Claude at it); not needed to use gpstiles
```

## Known limits

- **Scripts need macOS.** The program builds cleanly under Linux GCC and Clang (`make check`, `make sanitize`, `make tsan`, [CI](.github/workflows/linux.yml) on Linux x86-64/arm64 and macOS arm64, and `bench/Dockerfile.gpstiles`); the deploy, release, data, and validation scripts use macOS tools.
- **Cold benchmark caveat on macOS Docker Desktop.** The 2 GiB / 4 GiB out-of-RAM and spatial+time benchmarks evict Linux-VM page cache (`total_pages > 0`, `0.0%` resident via `mincore()`) on container-local ext4 volumes, but macOS can still cache the VM disk image on the host — hence VM-cold latency is labeled honestly rather than claimed as bare-metal NVMe cold I/O.
- **Arbitrary time-filtered bounding boxes are slower than tiles.** Filtered map tiles (`/tiles/...png?t0=&t1=`) are a single contiguous Morton range (`1.9–5.8 ms` world, `12.3–27.4 ms` city tiles), whereas non-tile-aligned `/count?bbox=...&t0=&t1=` decomposes into deep Z-order edge fragments (`217–610 ms` on 10M T-Drive; see [Honest trade-offs](#honest-trade-offs-where-other-tools-beat-gpstiles)).
- **Optional quantized time index in `.gpt2` only.** v1 `.gpt` files hold places only; timed `.gpt2` files embed a ≤ 16-bit Wavelet-Matrix time index (`--time-col`, `?t0=&t1=`, browser Time Slider) matching quantized bucket start times `time_min + b × time_step ∈ [t0, t1]` (exact to the second when `time_step = 1`, spans up to 65,535 s).
- **Only (0, 0) is skipped.** Points at exactly latitude 0 or longitude 0 are kept, so a source's junk zeros show as faint lines along the equator and the Greenwich meridian (visible in the world image).
- **Local by default.** It listens on 127.0.0.1, read-only, no logins: not built for the open internet.
- **IPv4 only.** Listens on one IPv4 address (no IPv6 bind or TLS).
- **The `.gpt` file is trusted.** Opening one checks its header, version, size and stats, not that the points are sorted: a foreign or hand-edited file can give wrong counts (never a read outside the file).
- **Don't overwrite a served `.gpt` in place.** The server memory-maps it, and a file shrunk under it can crash the server (SIGBUS on Linux; macOS kept serving in a test). Write the new file beside it, `mv` it over, restart.
- **GPX comments aren't skipped.** A `<trkpt>` inside an XML comment or CDATA counts as a point (GPS loggers and OpenStreetMap write neither).
- **Base map needs internet.** Offline, the heat map shows on a dark background.

## Licenses

- [Leaflet](https://leafletjs.com) 1.9.4: BSD 2-Clause (`www/leaflet/LICENSE`), compiled into the program.
- Base map tiles: © OpenStreetMap contributors.
- Datasets: their publishers' terms ([Datasets](#datasets-none-included)).
- gpstiles itself: [MIT](LICENSE).

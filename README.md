# gpstiles

[![CI](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml/badge.svg)](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml)
[![release](https://img.shields.io/github/v/release/srir84/gps-tile-server)](https://github.com/srir84/gps-tile-server/releases)
[![license: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Billions of timed GPS points → an interactive 60 fps heat map, exact box counts, time histograms, and streamed CSV export. One ~380 KB C11 + zlib binary, one flat file per dataset, on a laptop.**

![Interactive time scrubbing over 1.22 billion timed NOAA AIS ship positions in a single 4.88 GiB .gpt2 file: Lake Superior freezes shut in March during the Soo Locks winter closure and reopens alongside Upper Mississippi and New England spring shipping in April–May](docs/images/readme-ais-scrub.gif)
<sub><b>1.22 billion timed NOAA AIS ship positions</b> (Jan–May 2023) in one <code>4.88 GiB</code> <code>.gpt2</code> file (<code>4.30 B/pt</code>, built &amp; verified inside a hard <code>4 GiB</code> RAM cap, <code>swap=0</code>). Scrubbing a 14-day window across the embedded 16-level Wavelet Matrix watches Lake Superior freeze shut during the Soo Locks winter closure (Feb–Mar) and reopen alongside the Upper Mississippi and New England in spring — serving 600 held-out spatio-temporal box queries at <b><code>5.79 ms</code> p50 / <code>17.87 ms</code> p95</b> (<code>164 MiB</code> process <code>VmHWM</code>, <code>1.86 GiB</code> cgroup peak incl. OS page cache).</sub>

## Try it in 30 seconds

### Option A: Build from source + under-10-second local demo (no data download)

Needs macOS or Linux with `cc`, `make`, zlib, and Python 3 (macOS: `xcode-select --install`; Debian/Ubuntu: `apt install build-essential zlib1g-dev`).

```bash
git clone https://github.com/srir84/gps-tile-server.git
cd gps-tile-server
make && make check
make demo    # generates 2M synthetic timed global flights (.gpt2) → http://127.0.0.1:8080
```

`make demo` pipes 2,000,000 synthetic timed global great-circle flight points (with a westward diurnal daylight wave, labeled synthetic) through `import --time-col` and `build` into a `.gpt2` file and opens the interactive heat map with the Time Slider, sparkline histogram, brush/play-pause scrub, hover counts, and box-draw CSV export:

![make demo interactive time scrub over 2,000,000 synthetic timed global flights showing the westward daylight wave across 24 hours](docs/images/readme-demo-scrub.gif)
<sub><code>make demo</code> running locally: 2,000,000 synthetic timed global flights built in seconds with zero downloads, scrubbing a 3-hour window across 24 hours with <b>Scale to window</b> enabled.</sub>

### Option B: Prebuilt release binary (macOS `arm64`, Linux `x86_64` / `arm64`)

Single stripped C11 binary (`~380–396 KB`, zlib only, Leaflet 1.9.4 web UI compiled in, reproducible USTAR archive):

```bash
tar -xzf gpstiles-2.0.0-<os>-<arch>.tar.gz && cd gpstiles-2.0.0-<os>-<arch>
./gpstiles import --lon-col 3 --lat-col 4 --time-col 2 --skip 1 -o trips.pts trips.csv
./gpstiles build -o trips.gpt2 trips.pts
./gpstiles verify trips.gpt2
./gpstiles serve trips.gpt2    # → http://127.0.0.1:8080
```

## In 30 seconds

- **What:** give it places `(lon, lat)` — and optionally timestamps — and get an interactive heat map with a 60 fps Time Slider + sparkline histogram, exact point counts for any box, and streamed CSV export.
- **What it's not:** a database, a GIS, or a cloud service. One ~380 KB C11 + zlib binary (`gpstiles`), one immutable flat file per dataset.
- **Scale:** tested on 10 real datasets from 4.5 million to **2.7 billion** points. Out-of-RAM `.gpt2` files compress to `3.5–5.7 B/pt` (`8.67 GiB` for 2.68B untimed OSM points; `4.88 GiB` for **1.22B timed NOAA AIS** points; `2.96 GiB` for **668M timed NYC taxi** points) and serve with zero `mmap` (`pread()` + bounded checked-data CLOCK cache) inside a `2–4 GiB` RAM cap.
- **The trick:** each point becomes a 64-bit [Z-order (Morton) code](#the-key-idea-z-order), sorted once. Every map tile at every zoom is one contiguous slice found by two binary searches. `.gpt2` adds superblocked `FOR-64` delta compression with per-block CRC-32, a sparse dense-tile pyramid, a cache-line-aligned Wavelet-Matrix time index (`?t0=&t1=`, `/histogram`), reactor-inline strong `ETag`/`304`, `?v=` immutable tile caching, Prometheus `/metrics`, and `gpstiles verify`.
- **Start reading the code at** [`count_cell()` in `src/render.c`](src/render.c#L26): about 30 lines that turned an 83-million-point world tile from 164 ms into 0.6 ms.
- **Data included?** No. You [download datasets](#datasets-none-included) yourself.

![2.7 billion GPS points from OpenStreetMap's public traces, the whole world at zoom 2: Europe brightest, every continent's roads, flight paths across the oceans](docs/images/readme-world-gps.jpg)
<sub><b>World GPS traces:</b> OpenStreetMap's public traces, 2013 — <b>2,675,901,374 untimed points</b> in one <code>8.67 GiB</code> <code>.gpt2</code> file (vs <code>19.94 GiB</code> v1 <code>.gpt</code>).</sub>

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

## Benchmarks (Stage 7: 4 GiB RAM cap, frozen held-out queries)

Every Stage 7 number below comes from committed JSON artifacts in [`bench/results/step30/`](bench/results/step30) (verified cell-for-cell by [`tests/validate/step-30.sh`](tests/validate/step-30.sh)). See [`bench/README.md`](bench/README.md) for the full methodology, per-class 6× breakdowns (`wide/city/local × 1d/1h`), ClickHouse `EXPLAIN indexes = 1` granule pruning, pinned digests, and exact reproduction commands.

**Protocol summary:** Apple M3 Max (`arm64`), Docker Desktop `29.2.1` (Linux `6.12` VM), strictly sequential containers capped at `--memory=4g --memory-swap=4g --cpus=4` (`swap=0`), container-local ext4 volumes, separate build/ingest and query containers. Before running any query, [`bench/queries.py`](bench/queries.py) froze a commit-reveal SHA-256 seed generating **600 non-tile-aligned spatio-temporal boxes** (`6 classes × 100 boxes`, shuffled warm after explicit `0.0%`-resident pre-warm page-cache eviction and a disjoint 20-box warm-up; first `20`/class = `120` **VM-cold** trials after `posix_fadvise(DONTNEED)` + `mincore()` `0.0%` Linux-VM residency; macOS host `Docker.raw` caching caveat applies — bare-metal Linux NVMe benchmarking is scheduled separately). Every count is verified across all 5 engines and `18 × 65,536 = 1,179,648` tile pixels per dataset are verified on both `gpstiles` engines against independent **raw-data oracles** (DuckDB directly over raw NYC Parquet; standalone C11 [`bench/raw_oracle.c`](bench/raw_oracle.c) over raw AIS zips and T-Drive text files) with **`0` mismatches**.

### 4 GiB (`swap=0`) build & `gpstiles verify` proof

| Dataset | `--mem` | `--time-step` | Output Size | Build | `anon` Peak / `VmHWM` | `memory.peak` | `oom_kill` | `verify` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **T-Drive 10.1M** | `1536M` | 10s | **54.9 MiB** | 2.05s | 160.0 MiB / 156.1 MiB | 486.8 MiB | 0 | 0.72s |
| **NYC Taxi 668M** | `1536M` | 1800s | **2.96 GiB** | 145.81s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 47.79s |
| **NOAA AIS 1.2B** | `1536M` | 300s | **4.88 GiB** | 226.35s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 79.80s |

<sub>Cgroup `memory.peak` during external merge sort includes reclaimable Linux page cache and stayed `<= 4,294,967,296` bytes (`4.00 GiB`); process anonymous RAM (`anon` peak / `VmHWM`) stayed at `1.51 GiB / 1.50 GiB` on NYC & AIS (`160.0 MiB / 156.1 MiB` on T-Drive) with `oom_kill = 0`. Every output passed `gpstiles verify` (`checksums=verified`) inside the same `4 GiB` cap.</sub>

### 5-engine held-out spatio-temporal benchmark (`4 GiB` cap, `swap=0`)

#### NOAA AIS 1.2B (`4.88 GiB` — strictly out-of-RAM at `4 GiB`, 5-month global span)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| **`gpstiles_v2 (cache 64 MiB)`** | ok | **4.88 GiB** | n/a | **164.4 MiB** | **1.86 GiB** | **5.79 / 17.87 / 27.64 (n=600)** | **14.18 / 58.00 (n=120)** | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | **4.88 GiB** | n/a | 626.0 MiB | 1.87 GiB | 7.50 / 27.55 / 41.40 (n=600) | 15.72 / 81.21 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 4.88 GiB | n/a | 17.8 MiB | 3.12 GiB | 97.91 / 519.53 / 749.06 (n=600) | 395.21 / 2011.72 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 6.10 GiB | 303.3 | 1.34 GiB | 4.00 GiB | 142.29 / 2274.40 / 3315.17 (n=600) | 148.30 / 2002.91 (n=120) | counts OK |
| `clickhouse_time` | ok | 17.47 GiB | 255.3 | 1.29 GiB | 4.00 GiB | 6.35 / 46.59 / 48.72 (n=600) | 37.17 / 57.10 (n=120) | counts OK |
| `postgis` | ok | 186.43 GiB | 3035.9 | 1.48 GiB | 4.00 GiB | 545.88 / 5731.02 / 9279.36 (n=600) | 529.45 / 6286.65 (n=120) | counts OK |

#### NYC Taxi 668M (`2.96 GiB`, 859-day single-city span)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| **`gpstiles_v2 (cache 64 MiB)`** | ok | **2.96 GiB** | n/a | **195.3 MiB** | **2.39 GiB** | 13.95 / 43.36 / 58.99 (n=600) | 47.59 / 96.83 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | 2.96 GiB | n/a | 735.0 MiB | 2.54 GiB | 13.14 / 42.08 / 62.57 (n=600) | 59.42 / 191.61 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 2.96 GiB | n/a | 12.8 MiB | 2.59 GiB | 1077.29 / 3701.17 / 4682.56 (n=600) | 2562.83 / 6822.91 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 4.50 GiB | 224.0 | 1.54 GiB | 4.00 GiB | 5118.10 / 10091.91 / 11531.88 (n=600) | 5435.32 / 9384.77 (n=120) | counts OK |
| **`clickhouse_time`** | ok | 7.83 GiB | 158.8 | 1.23 GiB | 4.00 GiB | **3.32 / 7.46 / 8.67 (n=600)** | **11.26 / 16.28 (n=120)** | counts OK |
| `postgis` | ok | 103.72 GiB | 1623.8 | 1.47 GiB | 4.00 GiB | 781.93 / 8797.95 / 18969.04 (n=600) | 944.49 / 9299.12 (n=120) | counts OK |

#### T-Drive 10.1M (`54.9 MiB`, 6.2-day Beijing taxi span)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| **`gpstiles_v2 (cache 64 MiB)`** | ok | **54.9 MiB** | n/a | **59.0 MiB** | **113.7 MiB** | **0.35 / 1.31 / 3.32 (n=600)** | **8.61 / 18.38 (n=120)** | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 54.9 MiB | n/a | 7.3 MiB | 60.9 MiB | 96.34 / 282.65 / 356.27 (n=600) | 164.46 / 380.70 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 74.7 MiB | 3.8 | 1.21 GiB | 920.5 MiB | 12.77 / 127.36 / 140.88 (n=600) | 20.54 / 113.48 (n=120) | counts OK |
| `clickhouse_time` | ok | 119.1 MiB | 4.6 | 1.16 GiB | 801.8 MiB | 7.09 / 13.40 / 14.76 (n=600) | 8.74 / 15.36 (n=120) | counts OK |
| `postgis` | ok | 1.54 GiB | 19.3 | 1.16 GiB | 2.64 GiB | 14.85 / 267.52 / 282.66 (n=600) | 117.10 / 630.24 (n=120) | counts OK |

<sub>Full per-class tables (`wide_1d` .. `local_1h`), cache ablation mechanics, uniform pre-warm eviction provenance, and exact reproduction commands: [`bench/README.md`](bench/README.md).</sub>

### Honest trade-offs: where other tools beat `gpstiles`

| Workload | Winner | Why (mechanistic trade-off) |
|---|---|---|
| **Narrow time slices on long-span single-city data** (NYC 668M `1h`/`1d` over 859 days; AIS `wide_1h`/`city_1h`) | **ClickHouse (time-first)** (`3.32 ms` warm on NYC; `4.82 / 4.75 ms` vs `10.16 / 5.20 ms` on AIS `wide_1h`/`city_1h`) | On an 859-day single-city dataset (`2009-01-01` to `2011-05-09`), a 1-hour slice is only `0.0049%` (~32K rows) of a time-sorted table, so `ORDER BY (ts, morton)` scans one tiny contiguous time strip in SIMD — trading `2.6×–3.6×` larger disk (`7.83–17.47 GiB`), `6.4×–8.0×` higher process `VmHWM` (`1.23–1.29 GiB`), `4.00 GiB` cgroup peak RAM, and slow full-history map tiles. On global 5-month AIS 1.2B (`5.79` vs `6.35 ms` p50, `17.87` vs `46.59 ms` p95, `14.18` vs `37.17 ms` VM-cold) and 6-day T-Drive (`0.35` vs `7.09 ms`), `gpstiles_v2` wins overall while staying `2.1×–7.1×` leaner in cgroup peak RAM (`8×–20×` in process `VmHWM`). |
| **Arbitrary SQL & multi-column filters** (`WHERE fare > 20 AND passenger_count = 3`, joins, streaming inserts) | **ClickHouse** | `gpstiles` stores only `(x, y)` (plus 1 optional bucketed time dimension in `.gpt2`) in an immutable file. |
| **Transactional CRUD, polygons/lines, spatial joins, CRS reprojection** | **PostGIS** | `gpstiles` is strictly read-only Web Mercator points; PostGIS trades `35×–38×` larger disk (`103.7 GiB` on NYC, `186.4 GiB` on AIS) and `1.7×–2.1×` higher cgroup peak RAM (`4.00 GiB`; `VmHWM` sums live `postgres` processes incl. `shared_buffers` overlap) for a full relational GIS engine. |
| **Exact sub-second timestamp filtering over multi-year spans** | **ClickHouse / PostGIS** | `.gpt2`'s Wavelet Matrix quantizes timestamps into ≤ 65,536 buckets (`--time-step`, e.g. 10 s for 6.2-day T-Drive, 300 s for 5-month AIS, 1,800 s for 2-year NYC; exact 1 s for spans ≤ 18.2 h). |
| **Single-shot CLI render median on multi-GB files** | **`gpstiles_v1` (`mmap`)** | On OSM 2.68B CLI invocations, v1's lazy `mmap` has a faster median (`9.49` vs `22.35 ms` cold) because v2 parses its superblock index on every process start — though v1 pays `2.6–6.7 s` tail spikes under a `2 GiB` cap and loses `2.5–3.5×` at median in persistent `serve` mode. |
| **Minimalist static dot-density map rendering** | **`datamaps`** | Fewer lines of C if you only want static CLI dot-density PNGs with no HTTP server, box counts, CSV export, compression, or time filtering. |

<details>
<summary><b>Historical v1.0.0 baseline benchmarks (Step 23 — untimed OSM 2.68B out-of-RAM, 9-query T-Drive, HTTP/1.1 keep-alive)</b></summary>

All tables below were generated from [`bench/results/`](bench/results) at `v1.0.0` on the same Apple M3 Max MacBook (`arm64`, Docker Desktop `29.2.1`, Linux `6.12` VM, 4 CPUs per container, `swap=0`, verified `resident_pages == 0` VM-cold). Pinned baselines: `gpstiles_v1` (`2a15d228`, pre-v2), `gpstiles_s21` (`38beeb2e`, pre-Step-22), [`e-n-f/datamaps`](https://github.com/e-n-f/datamaps) (`76e620ad`), ClickHouse `26.11.20.21` (`@sha256:666c801a…`), and native ARM64 PostgreSQL `16.16` + PostGIS `3.7.0`.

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

Real **T-Drive 10.1M** central Beijing tile `11/1686/776` (`1,849,140` pts, `33,090` lit pixels from [Step 22](docs/steps/step-22.md)), measured over a Linux `--internal` Docker network from a sibling client container (`n=200` sequential, `n=200` `304`, `64` tiles 8 in flight idle & under 4 pinned exports). Note: Step 27 subsequently moved strong `304` checks inline onto the reactor (`≤ 0.1 ms` p50, 0 `pread`s, `> 20K QPS`).

| Engine | PNG Bytes | Sequential p50 / p99 (ms, n=200) | Seq QPS | `If-None-Match` → `304` p50 / p99 (QPS, n=200) | 64 Tiles (8 in Flight) Idle p50 / p95 (QPS, n=64) | 64 Tiles (8 in Flight) Under 4 Exports p50 / p95 (QPS, n=64) | Isolation Ratio |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`gpstiles_v2` (keep-alive)** | **34,118 B** (`-35.0%`) | **3.10 / 3.56** | **319** | **3.07 / 3.36 ms (324 QPS)** (`0 B`) | **3.85 / 6.70 ms (1634 QPS)** | **5.64 / 12.26 ms (1146 QPS)** | **1.83×** |
| `gpstiles_s21` (`38beeb2e`, close) | 52,467 B | 6.84 / 7.58 | 145 | unsupported | 8.15 / 13.62 ms (841 QPS) | 7.87 / 38.03 ms (597 QPS) | 2.79× |
| `gpstiles_v1` (`2a15d228`, close) | 52,467 B | 8.17 / 9.27 | 122 | unsupported | 9.34 / 45.12 ms (508 QPS) | 9.40 / 37.34 ms (544 QPS) | 0.83× |

</details>

## How it works

![How gpstiles works: import turns each point into a code, build sorts the codes into one file, serve reads tiles from it](docs/images/how-it-works.svg)

1. **`import`** turns each row's longitude and latitude into a 64-bit Z-order code (and optional Unix / ISO-8601 UTC timestamp with `--time-col`). Bad rows are counted by reason and skipped, never guessed.
2. **`build`** sorts the points with a parallel in-place radix sort + external merge sort into either a v1 `.gpt` file (256-byte header + raw 64-bit codes) or a v2 `.gpt2` file (superblocked `FOR-64` compression with per-block CRC-32, a sparse dense-tile pyramid, and an optional Wavelet-Matrix time index).
3. **`verify`** streams every superblock, pyramid tile, and Wavelet-Matrix chunk to verify every CRC-32 checksum and structural invariant before publishing or serving.
4. **`serve`** opens v1 `.gpt` via `mmap` and v2 `.gpt2` via pure `pread()` + a bounded sharded CLOCK checked-data cache (`--cache-mib`, default `64`), answers over a non-blocking HTTP/1.1 keep-alive `poll()` reactor with inline `ETag`/`304` and `/metrics`, 8 tile/API workers (`/count` capped to 4 slots), and 4 isolated streaming CSV export workers with a slow-client rate floor.
5. **The browser** shows the tiles with Leaflet 1.9.4 (compiled into the binary) over an OpenStreetMap base map, with hover counts, box-draw CSV export, and an interactive Time Slider + sparkline histogram (`?v=` immutable tile URLs, double-buffered zero-blank swaps, URL-hash state sharing).

### The key idea: Z-order

Number the map's squares in a "Z" pattern. In binary, a square's number is its path: two bits per zoom level, each picking a quarter. So **every square inside a tile shares the tile's leading bits, and once sorted they sit side by side.**

![The Z-order trick: number squares in Z order; every tile's squares share their leading bits, so in the sorted file each tile is one contiguous slice at every zoom](docs/images/zorder-trick.png)

One sort serves every zoom: the world is the whole file, each zoom-1 quarter a slice, and so on down to street level.

**Start reading the C code at:**
- [`geo_code()` in `src/geo.c`](src/geo.c#L74) — 64-bit Morton Z-order bit-interleaving (`spread()`)
- [`count_cell()` in `src/render.c`](src/render.c#L26) — 30-line implicit quadtree subdivision (164 ms → 0.6 ms on Porto's world tile)
- [`for64_encode_super()` in `src/for64.c`](src/for64.c#L116) — superblocked Frame-of-Reference delta compression for out-of-RAM `.gpt2` files
- [`wm_range_count_many()` in `src/wm.c`](src/wm.c#L2895) — pure-`pread()` level-synchronous empty-dropping Wavelet-Matrix time engine
- [`server_run()` in `src/server.c`](src/server.c#L3587) — non-blocking HTTP/1.1 keep-alive `poll()` reactor with inline `304`, `/metrics`, and isolated export workers

## Design choices, measured

| Idea | What it buys | Measured |
|---|---|---|
| Compressed `.gpt2` (`FOR-64` + CRC-32 + sparse pyramid) + sharded CLOCK cache | Out-of-RAM files stay fast with zero `mmap` thrashing and zero warm CRC re-checks | 1.22B timed AIS (`4.88 GiB`) at `4 GiB` cap: `5.79 / 17.87 ms` warm (`14.18 ms` VM-cold), `164 MiB` `VmHWM` / `1.86 GiB` cgroup peak (`17×` faster than `v1.0.0`, `38×` smaller than PostGIS); 2.68B untimed OSM (`8.67 GiB`) at `2 GiB` cap: `2.51 / 7.97 ms` warm, `27.6 MiB` peak |
| Level-synchronous Wavelet-Matrix time index (`GPSTWM1\0`) + two-phase coalesced `/count` | Interactive time-range filtering (`?t0=&t1=`) and `/histogram` inside the same `.gpt2` file | 10.1M T-Drive held-out: `0.35 / 1.31 ms` (`275×` faster than `v1.0.0`, `20×` faster than `clickhouse_time`); 668M NYC held-out: `13.95 / 43.36 ms` (`77×` faster than `v1.0.0`, `367×` faster than `clickhouse_morton`) |
| Reactor-inline strong `ETag`/`304`, `/count` 4-worker cap, deflate tuning & `/metrics` | Zero-`pread` conditional hits, tile isolation under slow exports/heavy counts, live Prometheus telemetry | `304` `≤ 0.1 ms` p50, 0 `pread`s, `> 20K QPS`; 8-bit indexed PNG `-35%` bytes (`11/1686/776`: `34,118 B` vs `52,467 B`) ([Steps 22 & 27](docs/steps/step-27.md)) |
| External merge sort + streaming import + `gpstiles verify` | Data far bigger than memory; archives read through pipes; full CRC-32 + structural verification | 1.22B timed AIS built inside `4 GiB` (`--mem 1536M`, 13 runs, `226 s`, `oom_kill = 0`, `memory.peak = 4.00 GiB`) and verified in `80 s`; 2.68B OSM built in `170 s` (`--mem 4G`, 5 runs) |
| Adversarial verification (libFuzzer + Nth-fault + crash harness) | Untrusted/corrupt files fail closed cleanly without crashes or leaks | `26.87` CPU-hours CRC-repairing libFuzzer (`1.755B` execs, 0 crashes), 341-file corpus replayed in `make check`, 1,368-sweep Nth-fault injection, 1,000/1,000 interrupted-build crash runs ([Step 29](docs/steps/step-29.md)) |
| Small and strict | C11, zlib only, `-Wall -Wextra -Wconversion -Werror`, ASan + UBSan + TSan | ~22,700 lines of C across `src/`, stripped binary `380–396 KB` (`≤ 512 KiB`) across macOS `arm64` and Linux `arm64`/`x86_64` |

### Compared with tools you may know

| Tool | Approach | gpstiles differs by |
|---|---|---|
| [datamaps](https://github.com/e-n-f/datamaps) (Erica Fischer) | Prior-art C renderer: sorts points by Z-order (quadkey) into an `mmap`-ed file and renders dot-density PNG tiles on demand | Builds on the same sorted-Z-order idea; adds compressed out-of-RAM `.gpt2` with CRC-32, exact box and hover counts, Wavelet-Matrix time filtering & histograms, streamed CSV export, GPX/polyline import, and a built-in Leaflet page in one binary |
| [adsb.exposed](https://github.com/ClickHouse/adsb.exposed) (ClickHouse) | Columnar database ordered by Web-Mercator Morton code, rendering map tiles over billions of aircraft positions with SQL/time filters and companion sample tables | No database server or query engine: one ~380 KB C binary and one flat file per dataset, trading SQL and arbitrary multi-column filters for zero setup, `164 MiB` process `VmHWM` (`8×` leaner than our ClickHouse benchmark), and `5.79 ms` median timed queries on 1.2B AIS |
| tippecanoe | Pre-builds vector tiles for each zoom, usually dropping points at low zooms to fit tile size limits | v1 draws every tile on demand from sorted points; v2 (`.gpt2`) pre-computes sparse dense-tile pixel histograms (e.g. `279.6 MiB` across zooms `0–24` inside OSM's `8.67 GiB` file) for tiles at or above the pyramid threshold while sparse tiles and partial time-window tiles draw directly from sorted points on request |
| datashader | Rasterizes every point on request, in a Python (NumPy, Numba, Dask) stack | The same aggregate-every-point idea, as a ~380 KB C server over a pre-sorted file |
| PostGIS | A spatial database: indexes, arbitrary queries | No database: one sort; answers only points-in-tile, points-in-box, and time histograms, at 35×–38× smaller disk and 42×–94× lower warm latency |

### Speed and size on real data (untimed v1 `.gpt`, disk-cached)

Apple-silicon MacBook (16 cores, 128 GB), file in the disk cache. Worst p99: the slowest zoom's 99th-percentile time to draw a tile (`gpstiles bench`: 100 tiles a zoom, drawing only, no HTTP).

| Dataset | Points | `.gpt` file | Build: sorted runs, time (1 GiB buffer) | Worst p99, any zoom |
|---|---:|---:|---|---:|
| Porto taxis | 83 M | 0.7 GB | 1 run, 8 s | 19 ms |
| OpenSky, one day | 57 M | 0.5 GB | 1 run, 38 s with import | 15 ms |
| GBIF sightings, 2024 | 287 M | 2.3 GB | 3 runs, 866 s with import (161 GB `unzip`) | 22 ms |
| NYC taxis 2009–2010 | 668 M | 5.3 GB | 5 runs, 97 s | 50 ms |
| NOAA AIS ships | 1.2 B | 9.7 GB | 10 runs, 149 s | 20 ms |
| OpenStreetMap traces | 2.7 B | 21.4 GB | 20 runs, 283 s | 52 ms |

## Quick start (real data & your own files)

### 1. A real map (2 minutes)

4.5 million NYC Uber pickups: 210 MB of CSV from FiveThirtyEight on GitHub, no account.

```bash
mkdir -p data/raw/uber-nyc-2014 data/build
for m in apr may jun jul aug sep; do
  curl -fL -o "data/raw/uber-nyc-2014/uber-raw-data-${m}14.csv" \
    "https://raw.githubusercontent.com/fivethirtyeight/uber-tlc-foil-response/master/uber-trip-data/uber-raw-data-${m}14.csv"
done
build/gpstiles import --lat-col 2 --lon-col 3 --skip 1 -o data/build/uber.pts data/raw/uber-nyc-2014/*.csv
build/gpstiles build -o data/build/uber.gpt2 data/build/uber.pts
build/gpstiles serve data/build/uber.gpt2
```

Expect `rows=4534327 imported=4534327 …` from `import` and `points=4534327 runs=1` from `build`. Then open http://127.0.0.1:8080, zoom into Manhattan, hover for counts, try **Draw a box**.

### 2. Your own data

Delimited text with numeric longitude and latitude columns (counted from 1; quoted fields aren't parsed), optional `--time-col` (Unix seconds or UTC ISO-8601), or GPX:

```bash
build/gpstiles import --lon-col 3 --lat-col 4 --time-col 2 --skip 1 -o mine.pts my-points.csv
build/gpstiles import --gpx -o tracks.pts *.gpx
build/gpstiles build -o mine.gpt2 mine.pts
build/gpstiles verify mine.gpt2
build/gpstiles serve mine.gpt2
```

`--delim tab` reads TSV. `import` also reads a pipe, so archives need no unpacking: `unzip -p big.zip | build/gpstiles import … /dev/stdin`. It prints how many rows it skipped, by reason (at 0,0, off the map, not a number).

## Datasets: none included

- **The repo has no datasets**: code, tests and docs only. The tests use tiny fixture files in [`tests/fixtures/`](tests/fixtures) and inputs they generate.
- **No dataset is ever downloaded automatically.** `make check` only talks to its own test server on 127.0.0.1. The map page loads OpenStreetMap's base map from the internet.
- **You fetch what you want** into `data/raw/` (ignored by git): with a script in [`tools/`](tools) that downloads and verifies it, or by hand from the publisher.

| Dataset | Points | You download | How | Account |
|---|---:|---:|---|---|
| [NYC Uber pickups](https://github.com/fivethirtyeight/uber-tlc-foil-response), Apr–Sep 2014 | 4.5 M | 210 MB | `curl` ([Quick start](#1-a-real-map-2-minutes)) | no |
| [T-Drive](https://www.microsoft.com/en-us/research/publication/t-drive-trajectory-data-sample/), Beijing taxis, one week | 10.1 M | 84 MB | manual: Microsoft Research | no |
| [GeoLife](https://www.microsoft.com/en-us/download/details.aspx?id=52367), 182 people's GPS traces | 24.9 M | 313 MB | manual: Microsoft download centre | no |
| [USGS earthquakes](https://earthquake.usgs.gov/fdsnws/event/1/), 1900–2026, worldwide | 4.8 M | 874 MB | script: `tools/fetch-usgs.py` (40 min; checked against USGS's counts) | no |
| [Porto taxis](https://archive.ics.uci.edu/dataset/339/taxi+service+trajectory+prediction+challenge+ecml+pkdd+2015), one year | 83 M | 534 MB | manual: UCI Machine Learning Repository | no |
| [OpenSky aircraft](https://opensky-network.org/data/scientific), one day (2022-06-27) | 57 M | 3.9 GB | script: `tools/fetch-opensky.py` (6 min; checksums verified) | no |
| [NYC yellow taxis](https://www.nyc.gov/site/tlc/about/tlc-trip-record-data.page), 2009–2010 | 668 M | 11 GB | manual: TLC Parquet, via `tools/nyc-taxi.py` (`--with-time` for timed `.gpt2`, DuckDB) | no |
| [NOAA AIS ships](https://hub.marinecadastre.gov/pages/vesseltraffic), Jan–May 2023 | 1.2 B | 47.6 GB | script: `tools/fetch-ais.sh` (each day verified) | no |
| [OpenStreetMap GPS traces](https://planet.openstreetmap.org/gps/), 2013 | 2.7 B | 22 GB | manual: one `tar.xz` (check its `.md5`) | no |
| [GBIF](https://www.gbif.org/) species sightings, 2024 | 287 M | 35 GB | script: `tools/fetch-gbif.py` (GBIF prepares it: about 25 min) | yes, free |

Terms differ: OpenSky's samples are for non-profit research, education and testing; a GBIF download carries the most restrictive license of its records (2024's: CC BY-NC 4.0, non-commercial) and is cited by its DOI (the script prints it); OpenStreetMap data is © OpenStreetMap contributors.

<details>
<summary><b>The import command for each dataset</b></summary>

`gpstiles` below is `build/gpstiles`: use its full path if you `cd` elsewhere. Then `build` and `serve` as in the Quick start. Where a command writes `X.pts.new` and then `mv`s it, `set -o pipefail` (zsh: `setopt pipefail`) keeps a failed or cut-off source from leaving a short file.

| Dataset | Import |
|---|---|
| T-Drive | unzip into `data/raw/tdrive_txt/`, then `gpstiles import --time-col 2 --lon-col 3 --lat-col 4 -o tdrive-timed.pts data/raw/tdrive_txt/*.txt` |
| GeoLife | unzip into `data/raw/geolife/`; from inside `Geolife Trajectories 1.3/Data`: `gpstiles import --lat-col 1 --lon-col 2 --skip 6 -o geolife.pts */Trajectory/*.plt` |
| USGS | `tools/fetch-usgs.py data/raw/usgs`; from inside `data/raw/usgs`: `gpstiles import --lat-col 2 --lon-col 3 --skip 1 -o earthquakes.pts usgs-*.csv` |
| Porto | `train.csv` in `data/raw/porto/`: `gpstiles import --polyline 9 --skip 1 -o porto.pts data/raw/porto/train.csv` (column 9 holds each trip's `[[lon,lat],...]`) |
| OpenSky | `tools/fetch-opensky.py data/raw/opensky 2022-06-27`; for each hour HH: `set -o pipefail; tar -xOf data/raw/opensky/states_2022-06-27-HH.csv.tar '*.csv.gz' \| gunzip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1 -o HH.pts.new /dev/stdin && mv HH.pts.new HH.pts`; then `build` all 24 `.pts` |
| NYC taxis | Parquet files in `data/raw/nyc-taxi/`; `python3 -m venv data/tools/venv && data/tools/venv/bin/pip install duckdb==2.0.0`; then `set -o pipefail; data/tools/venv/bin/python tools/nyc-taxi.py --with-time data/raw/nyc-taxi/*.parquet \| gpstiles import --lon-col 1 --lat-col 2 --time-col 3 --skip 1 -o nyc-timed.pts.new /dev/stdin && mv nyc-timed.pts.new nyc-timed.pts` (omit `--with-time` / `--time-col 3` for untimed) |
| NOAA AIS | `tools/fetch-ais.sh data/raw/ais 2023-01-01 2023-05-31`; per day: `set -o pipefail; unzip -p data/raw/ais/AIS_2023_01_01.zip \| gpstiles import --time-col 2 --lat-col 3 --lon-col 4 --skip 1 -o AIS_2023_01_01.pts.new /dev/stdin && mv AIS_2023_01_01.pts.new AIS_2023_01_01.pts`; then `gpstiles build --time-step 300 -o ais-2023-timed.gpt2 AIS_2023_*.pts` |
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
| `gpstiles verify FILE.gpt\|.gpt2` | Full streaming integrity check of every header, CRC-32 block, pyramid tile, and Wavelet-Matrix chunk (`checksums=verified` on `.gpt2`, `checksums=none` on v1 `.gpt`) |
| `gpstiles serve [--host 127.0.0.1] [--port 8080] [--timeout 10] [--cache-mib 64] [--access-log] FILE.gpt\|.gpt2...` | The map and API for up to 32 datasets (v1 `.gpt` and v2 `.gpt2` side by side); `--port 0` picks a free port; `--cache-mib`: checked-data CLOCK cache size (`0`–`4096`); `--access-log`: async stderr request log |
| `gpstiles info FILE.gpt\|.gpt2` | Point count, file size, bounds, start view, densest pixel per zoom (plus `format`, `superblocks`, `pyramid_tiles`, and `time_min`, `time_max`, `time_step`, `time_bits` when timed) |
| `gpstiles count FILE.gpt\|.gpt2 (Z X Y \| --bbox W,S,E,N) [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain]` | Points in one map tile or bounding box (optional quantized time filter and `--explain` cache/I/O counters) |
| `gpstiles render FILE.gpt\|.gpt2 Z X Y [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain] -o tile.png` | Draws one tile to a PNG (optional time filter and `--explain` counters) |
| `gpstiles where LON LAT --zoom Z` | The tile `Z/X/Y` containing a place |
| `gpstiles bench FILE.gpt\|.gpt2 [--t0 SEC --t1 SEC] [--cache-mib 64]` | Tile drawing speed at each zoom (p50/p99 in ms), unfiltered or time-filtered |
| `gpstiles --version` (`version`) | Prints `gpstiles <version>` |

### HTTP API

Read-only over HTTP/1.1 with persistent keep-alive connections, fixed 8-worker tile/API pool (`/count` capped to 4 slots so heavy counts never starve tiles), isolated 4-worker CSV export pool with a slow-client byte-rate floor (`503` with `Retry-After: 1` when saturated), and reactor-inline strong `ETag` (`If-None-Match` → `304`, with `fstat()` mutation bypass and fail-closed `corrupt` latch). Passing `?v=<fp>` matching the dataset's fingerprint enables `Cache-Control: private, max-age=31536000, immutable` (mismatched `?v=` cleanly downgrades to `private, no-cache`). A dataset's id is its file name without `.gpt` or `.gpt2` (1 to 32 of `a-z 0-9 - _`). A box is `bbox=west,south,east,north` in degrees, edges included; it can't cross the 180° line (the map page splits such a box in two). For timed `.gpt2` datasets, timestamps are quantized down to `time_step`-second buckets from `time_min` (≤ 65,536 buckets), and `t0`/`t1` matches closed intervals over bucket start times `time_min + b × time_step ∈ [t0, t1]`.

| Request | Returns |
|---|---|
| `GET /api/datasets` | JSON: every dataset's id, points, bounds, start view, densest pixel per zoom, `"format"` (`1` or `2`), `"v"` (dataset fingerprint), and optional `"time"` metadata |
| `GET /api/datasets/{id}` | JSON: one dataset |
| `GET /api/datasets/{id}/count?bbox=w,s,e,n[&t0=S&t1=S]` | JSON `{"id": ..., "count": N}`: points in the box (optionally filtered to bucket start times in `[t0, t1]`) |
| `GET /api/datasets/{id}/histogram?bbox=w,s,e,n&bins=64\|128\|256` | JSON time-bucket histogram computed directly from top Wavelet-Matrix levels (`Σ bins == /count`) |
| `GET /api/datasets/{id}/export.csv?bbox=w,s,e,n[&limit=N][&t0=S&t1=S]` | CSV `lon,lat` of the points in the box, at most `limit` rows (1 to 1,000,000, the default); headers `X-Total-Points`, `X-Rows` |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=S&t1=S][&max=N][&v=FP]` | A 256 × 256 heat-map tile; header `X-Points` (`max`: optional positive color-scale denominator for time-window contrast; `v`: immutable cache-busting fingerprint) |
| `GET /metrics` | Prometheus text exposition metrics served directly from the reactor (latency histograms, cache hits/misses, worker occupancy, 5xx/corrupt counters) |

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

It serves the `.gpt`/`.gpt2` files listed in `~/.local/gpstiles/datasets.conf`, one absolute path per line. Create it first:

```bash
mkdir -p ~/.local/gpstiles && echo "$PWD/data/build/uber.gpt2" > ~/.local/gpstiles/datasets.conf
```

It listens on 127.0.0.1:8080. Another port: `make undeploy`, then `GPSTILES_PORT=8090 make deploy` (and the same prefix on later `make` commands). Logs: `~/.local/gpstiles/logs/serve.log`.
</details>

<details>
<summary><b>Checks</b></summary>

| Command | Runs | Needs data |
|---|---|---|
| `make check` | Unit, random-input, bad-input, 341-file fuzz-corpus replay, fault-injection, and end-to-end tests (about 2 minutes) | no |
| `make sanitize` | The same under AddressSanitizer and UndefinedBehaviorSanitizer | no |
| `make tsan` | The same under ThreadSanitizer (concurrency & atomic race detection) | no |
| `make demo` | Generate 2,000,000 synthetic timed global flights into `.gpt2` and serve on `127.0.0.1:8080` | no |
| `make release-test` | Reproducible package build + unpacked smoke test (`<= 512 KiB` stripped, zlib-only, no tags) | no |
| `make check-data` | Each downloaded dataset against `awk`, Python or DuckDB (minutes; a dataset you don't have is SKIPPED) | yes |
| `make verify` | All of the above plus every step's validation script, with screenshots in `build/validate/` | yes |
</details>

## How it was built

Written with AI coding agents in small, reviewed steps, from 10 million Beijing taxi points to 2.7 billion worldwide; the developer chose the datasets and the scope, and approved the design and every step. Every count is checked against a separate tool, never against gpstiles itself (`awk`, DuckDB, Python, standalone C11 raw oracle, or the publisher's own totals), and each step planted bugs on purpose to show its tests catch them.

Step reports, with real output, planted bugs and review findings: [`docs/steps/`](docs/steps/README.md). Design, with pictures: [`docs/DESIGN.md`](docs/DESIGN.md). Test strategy: [`docs/TESTING.md`](docs/TESTING.md). Benchmark methodology & per-class results: [`bench/README.md`](bench/README.md).

```text
src/        the program: import, build (external sort + radix), for64, gpt2, wm (Wavelet Matrix), cache, verify, tilefile, render, area, server
www/        the map page (HTML, CSS, JS, Time Slider + sparkline histogram) and Leaflet 1.9.4, compiled into the program
bench/      reproducible Dockerized 2 GiB / 4 GiB benchmark suite vs ClickHouse, PostGIS, datamaps, v1.0.0, and v1
tools/      download scripts, demo generator, multi-arch release packager, deploy, and review scripts
tests/      unit (C), fuzz targets + 341-file corpus, Nth-fault & crash harnesses, end-to-end (Python), fixtures, data checks, per-step validation scripts
docs/       DESIGN.md, TESTING.md, steps/ (one report per step)
AGENTS.md   instructions for the coding agents (CLAUDE.md and .claude/ point Claude at it); not needed to use gpstiles
```

## Known limits

- **Deploy & some data scripts need macOS.** The program, `make check`, `make sanitize`, `make tsan`, `tools/release.sh` (reproducible macOS `arm64`, Linux `arm64`, and Linux `x86_64` archives), [CI](.github/workflows/linux.yml), and `bench/` run on both Linux and macOS; `tools/deploy.sh` (launchd) and some legacy data/validation helpers use macOS tools.
- **Cold benchmark caveat on macOS Docker Desktop.** The 2 GiB / 4 GiB out-of-RAM and held-out spatio-temporal benchmarks evict Linux-VM page cache (`total_pages > 0`, `0.0%` resident via `mincore()`) on container-local ext4 volumes, but macOS can still cache `Docker.raw` on the host — hence VM-cold latency is labeled honestly rather than claimed as bare-metal NVMe cold I/O.
- **Optional quantized time index in `.gpt2` only.** v1 `.gpt` files hold places only; timed `.gpt2` files embed a ≤ 16-bit Wavelet-Matrix time index (`--time-col`, `?t0=&t1=`, `/histogram`, browser Time Slider) matching quantized bucket start times `time_min + b × time_step ∈ [t0, t1]` (exact to the second when `time_step = 1`, spans up to 65,535 s).
- **Only (0, 0) is skipped.** Points at exactly latitude 0 or longitude 0 are kept, so a source's junk zeros show as faint lines along the equator and the Greenwich meridian (visible in the world image).
- **Local by default.** It listens on 127.0.0.1, read-only, no logins: not built for the open internet.
- **IPv4 only.** Listens on one IPv4 address (no IPv6 bind or TLS).
- **v1 `.gpt` has no block checksums.** `.gpt2` protects every superblock, pyramid tile, and Wavelet-Matrix chunk with CRC-32 (`gpstiles verify` checks 100% of them); v1 `.gpt` checks header/size/stats only (`checksums=none`).
- **Don't overwrite a served `.gpt` in place.** v1 `.gpt` is memory-mapped and shrinking it under a live server can crash the server (SIGBUS on Linux). Write the new file beside it, `mv` it over, restart.
- **GPX comments aren't skipped.** A `<trkpt>` inside an XML comment or CDATA counts as a point (GPS loggers and OpenStreetMap write neither).
- **Base map needs internet.** Offline, the heat map shows on a dark background.

## Licenses

- [Leaflet](https://leafletjs.com) 1.9.4: BSD 2-Clause (`www/leaflet/LICENSE`), compiled into the program.
- Base map tiles: © OpenStreetMap contributors.
- Datasets: their publishers' terms ([Datasets](#datasets-none-included)).
- gpstiles itself: [MIT](LICENSE).

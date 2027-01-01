# gpstiles

[![CI](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml/badge.svg)](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml)
[![release](https://img.shields.io/github/v/release/srir84/gps-tile-server)](https://github.com/srir84/gps-tile-server/releases)
[![license: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

Turn billions of GPS points into an interactive heat map with time scrubbing, exact box counts, time histograms, and streamed CSV export — without running a database. One `≤ 512 KiB` C11 binary (`zlib` only) and one immutable compressed `.gpt2` file per dataset, serving 1.22 billion timed points out-of-RAM inside a 4 GiB cap. Or no server at all: the same file can [lie on any web host](#put-the-map-on-any-web-server), and the browser reads the parts that it needs.

![Interactive time scrubbing over 1.22 billion timed NOAA AIS ship positions in one 4.88 GiB .gpt2 file: Lake Superior shipping stops in mid-January and resumes in late March](docs/images/readme-ais-scrub.gif)
<sub><b>1.22 billion timed NOAA AIS ship positions</b> (US waters, Jan–May 2023) in one <code>4.88 GiB</code> <code>.gpt2</code> file (<code>4.30 B/pt</code>). Above: scrubbing a 14-day window across the embedded Wavelet Matrix. In the 4 GiB held-out benchmark below (600 non-tile-aligned 1h/1d boxes), the same file answers at <b><code>5.79 ms</code> p50 / <code>17.87 ms</code> p95</b> (<code>164.4 MiB</code> peak process RSS / <code>VmHWM</code>).</sub>

## Try it in 10 seconds

**Prebuilt binary** (`macos-arm64`, `linux-x86_64`, `linux-arm64` — single stripped binary from [GitHub Releases](https://github.com/srir84/gps-tile-server/releases/latest)):

```bash
tar -xzf gpstiles-2.3.1-<os>-<arch>.tar.gz
./gpstiles-2.3.1-<os>-<arch>/gpstiles demo   # generates 2M synthetic timed flights → http://127.0.0.1:8080
```
<sub>macOS browser download? Strip Gatekeeper quarantine first: <code>xattr -d com.apple.quarantine ./gpstiles-2.3.1-macos-arm64/gpstiles</code>.</sub>

The release 2.3.1 is older than much of this page. Exact seconds, areas of your own, values, SQL and Python, and maps without a server need the program built from source.

**From source** (macOS or Linux with `cc`, `make`, and `zlib`):

```bash
git clone https://github.com/srir84/gps-tile-server.git && cd gps-tile-server
make && ./build/gpstiles demo    # or: make demo · sudo make install
```

**Docker:**

```bash
docker build -t gpstiles . && docker run --rm -p 8080:8080 gpstiles
```

### Load your own CSV, TSV, or GPX

Select columns by header name (or 1-based index). RFC-4180 single-line CSV quotes and ISO-8601 UTC / timezone offsets (`+02:00`, `-05:00`, `Z`, Unix seconds) work out of the box:

```bash
gpstiles import --lon-col longitude --lat-col latitude --time-col timestamp --strict -o trips.pts trips.csv
gpstiles build --mem 1G -o trips.gpt2 trips.pts
gpstiles verify trips.gpt2
gpstiles serve trips.gpt2    # → http://127.0.0.1:8080  (add --cors, --allow-host, --public-cache for proxies/CDNs)
```

Windows of time go by the file's time steps, of which it has up to 65,536 (`gpstiles info` shows how long one is). With `build --seconds` each point keeps its exact second, and a window from 12:10:17 to 13:44:03 is exactly that. A point's second takes as many bits as a time step needs: 11 for half an hour, 16 at most.

Use `--delim tab` for TSV, `--gpx` for GPX tracks, or pipe straight from archives (`unzip -p big.zip | gpstiles import … /dev/stdin`). Run `gpstiles <command> --help` for full options.

### Count the points in your own areas

Districts, sales regions, delivery zones: give their borders as GeoJSON, and the map, the command line and HTTP know the exact number of points in each of them, for all time or any window of whole time steps.

![668 million taxi pickups and dropoffs in New York's official taxi zones: each zone has the color of its number, a list names the busiest, and the chosen zone, Times Square, shows its 24,279,212 over time](docs/images/readme-zones.jpg)

```bash
curl -fL -o zones.geojson "https://data.cityofnewyork.us/api/geospatial/8meu-9t5y?method=export&format=GeoJSON"
python3 python/src/gpstiles/zones.py zones.geojson taxi.gpzone --id locationid --name zone    # with the Python package: python -m gpstiles.zones
gpstiles zones nyc.gpt2 taxi.gpzone                      # counts once, into nyc.gpt2.taxi.gpzt
gpstiles zones nyc.gpt2 taxi --every 86400 --csv         # each zone, day by day
gpstiles serve nyc.gpt2                                  # the map has a list "Zones" now
```

That count takes 7 seconds for 668 million points and 260 zones, and the table 11 MB. (DuckDB's spatial join gives the same numbers in 5 minutes.) From then on no question reads a point: 64 bins of time for all zones take 4.3 ms. Zones can have holes and islands, lie on top of each other and cross the 180th meridian; a point on a border belongs to the zones on both sides, as for PostGIS' `ST_Covers`. On the same corners, PostGIS and DuckDB count the same ([how it was checked](docs/steps/step-48.md)).

### Speeds, prices, types: what the points say

A point can bring more than its place and time: up to 8 columns of numbers, like a speed or a fare, or of names, like a type of ship. Then the map shows an average or a sum instead of how many points there are, or only the tankers, for all time or any window.

![Average speed of the ships off New York, from 57,497,280 of 1.2 billion positions: ferries and shipping lanes shine, anchorages are dark. The panel offers speed, length, type and status, and a white line shows the average over five months](docs/images/readme-values.jpg)

```bash
gpstiles import --lon-col lon --lat-col lat --time-col time \
    --value speed=sog:1:0..102.2 --category type=vessel -o ships.pts ships.csv     # from the columns "sog" (one decimal, 0 to 102.2) and "vessel"
gpstiles build -o ships.gpt2 ships.pts
gpstiles count ships.gpt2 --of speed --by type                                     # how fast each type of ship was
gpstiles count ships.gpt2 --of speed --where 'type:Tanker;speed:0.5..' --every 86400 --bbox -95.2,28.9,-94.5,29.8     # and tankers under way near Houston, day by day
gpstiles serve ships.gpt2                                                          # the map has a part "Values" now
```

On 1.2 billion ship positions, the average speed in a region over five months takes 2.3 ms (p50; p95 6.5 ms), and only of tankers under way 14.6 ms (p95 32.7 ms). Sums are exact, because the file keeps whole numbers of the last decimal, and an average is one exact sum divided once. What is missing, unreadable or outside of the range you gave counts as "no value": the point stays, and `import` says how many there were. Files without values are, byte for byte, what they were.

### Ask in SQL or Python

DuckDB reads the file where it is, and joins it with everything else you have:

```sql
-- duckdb -unsigned   (or allow_unsigned_extensions, because DuckDB hasn't signed it)
LOAD '/full/path/to/gpstiles.duckdb_extension';

SELECT date_trunc('hour', time) AS hour, count(*)                     -- every point in a box, by the hour
FROM gpstiles_scan('ships.gpt2', bbox := [-74.3, 40.4, -73.7, 40.9]) GROUP BY hour ORDER BY hour;

SELECT name, gpstiles_count('ships.gpt2', bbox) AS positions,         -- one exact number for each of your places
       gpstiles_quantile('ships.gpt2', bbox, 0.5) AS half_until
FROM 'harbors.parquet' ORDER BY positions DESC;

SELECT start, points, avg                                             -- how fast the tankers were, hour by hour
FROM gpstiles_measure('ships.gpt2', of := 'speed', every := INTERVAL 1 HOUR, filter := 'type:Tanker', bbox := [-74.3, 40.4, -73.7, 40.9]);
```

In Python, `gt.open("ships.gpt2").count(box)` answers in your own process, and `rows(box)` is an Arrow stream for Polars, pandas, DuckDB or GeoPandas: see [python/README.md](python/README.md).

<details><summary>All SQL functions</summary>

| Function | Gives |
|---|---|
| `gpstiles_scan(path, bbox :=, poly :=, wkb :=, t0 :=, t1 :=, filter :=, effort :=)` | the points: `row, lon, lat, time, x, y`, and their values under the names that these have in the file; no `time` if there is none. `FROM 'ships.gpt2'` is the whole file |
| `gpstiles_measure(path, of :=, by :=, every :=, …)`, and all that a scan takes | how many: `points`. With `of`, a column of numbers, also `with_value, sum, avg, least, most`; the last four are `NULL` where no point has a value, as `sum()` is in SQL. One row, or one for each `name` in the column `by`, or for each span of time `every`, from its `start` on |
| `gpstiles_count(path[, place][, t0, t1])` | how many |
| `gpstiles_quantile(path[, place], q[, t0, t1])` | when a share `q` of them had come, like `quantile_disc`. For a list of shares, a list |
| `gpstiles_histogram(path[, place], edges)` | how many between each two of your moments: from the first one on, before the second |
| `gpstiles_tile(path, z, x, y, t0 :=, t1 :=, filter :=, of :=, effort :=)` | the cells of a map tile that have points: `col, row, n`. With `of`, the points that have a number there, and its `sum` and `avg` |
| `gpstiles_info(path)` | points, bytes, area, first and last time, time step, segments, and a `fingerprint` that changes with the data |

A place is a box `[west, south, east, north]`, a polygon `[[lon, lat], …]` of 3 to 64 corners, or its WKB (`ST_AsWKB(geom)`: one ring, without holes). Leave it out for everywhere. What is too much work is refused, never counted in part: a table function then takes `effort := 2`, or up to 1000, for so many times more. (One limit of `gpstiles_scan` stays: an area whose edges cut the points into more than 4,194,304 runs has to be asked for in parts.) `t0` and `t1` are timestamps with or without a time zone, or dates, both included; without a zone they are UTC, and a date is its first second. The file's times are rounded down to its time step. A place, a time, a `filter` or a share that is `NULL` gives `NULL`, or no rows; a table function's path, `of`, `by`, `every`, `effort` and tile numbers can't be `NULL`. Each call answers from one version of the file, but if the file is replaced while a statement runs, two calls in it can see two versions. Give place and time as parameters: a `WHERE` on `lon` or `time` works too, but reads every point first, and for a point exactly on the edge of a box it sees a position that is rounded to a centimeter. Numbers are `DECIMAL`, or `BIGINT` without decimals, and names are an `ENUM`, so a sum is exact, and `avg` is the `DOUBLE` nearest to the exact average. `filter` says what the values must be: `'type:Tanker,Cargo;speed:0.5..12'` ([how it is written](include/gpstiles.h)). SQL's own `WHERE type = 'Tanker'` gives the same points, but reads all of the place first. DuckDB's own rules for files (`enable_external_access`, `allowed_directories`, `file_search_path`) don't reach into an extension: these functions read every `.gpt2` and `.gpsm` that the process can.

</details>

### Ask from your own program

`make lib` builds the same reader as a C library, without a server in between: 22 functions, and [one header](include/gpstiles.h) that is also the manual.

```c
gpstiles_dataset *ships;
gpstiles_error err;
if (gpstiles_open("ships.gpsm", NULL, &ships, &err) != GPSTILES_OK)
    return fprintf(stderr, "%s\n", err.message), 1;
gpstiles_where harbor = {.struct_size = sizeof harbor, .use = GPSTILES_WHERE_BBOX, .west = -74.1, .south = 40.6, .east = -73.9, .north = 40.8};
const double share[] = {0.5, 0.95};
int64_t when[2];
uint64_t n;
gpstiles_time_quantiles(ships, &harbor, share, 2, when, &n, &err);   // exact, like SQL's percentile_disc
```

It counts, adds up values (the average speed of each type of ship), makes histograms between any times you choose (days, months, shifts), finds exact quantiles of time, and hands out rows to as many threads as you like, each row once. It starts no threads, installs no handlers and leaves nothing behind when it is unloaded, so it can live inside a database or an interpreter.

```bash
make lib && sudo make install-lib     # into /usr/local; anywhere else: make install-lib PREFIX=$HOME/.local
cc -o count examples/library/count.c $(pkg-config --cflags --libs gpstiles)
```

If `pkg-config` doesn't find it (on Fedora, or with another `PREFIX`), say where it is: `export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig`. [`examples/library/count.c`](examples/library/count.c) is a complete program.

### Put the map on any web server

No program of ours has to run there. The folder below can lie on a static web host or in object storage: the reader runs in the visitor's browser, fetches only the parts of the file that an answer needs, checks each of them, and computes the same exact answers as `gpstiles serve`.

```bash
make && make wasm                                # once; `make wasm` needs Emscripten or Docker
python3 tools/site.py site/ ships.gpt2           # the page, your data, and a small index beside it
python3 tools/site.py site/ --serve 8000         # look at it on this computer. Then upload the folder
```

The page shows tiles of any time window, exact counts in boxes and polygons, histograms, hotspots and CSV exports. Three things differ from `gpstiles serve`:

- The timeline shows all points, not those in view, until you draw a box.
- A question that needs more than 64 MB of the file is refused, never answered in part. Ask about a smaller place or a shorter time.
- There is no "Copy API": nobody else could use the address.

| The host needs | Because |
|---|---|
| HTTPS | Browsers allow service workers only there, and on `localhost` |
| HTTP `Range` requests | The reader asks for parts of files. Nearly all hosts send them. Tried: nginx, Caddy, and object storage with S3's interface (SeaweedFS). From others, such as `python3 -m http.server`, it fetches a dataset of up to 64 MB whole |
| Room for large files | GitHub Pages, for example, takes files of up to 100 MB |
| CORS, if the data lie on another host than the page | `python3 tools/site.py --index-only ships.gpt2` writes the small index beside them, and `?url=https://…/ships.gpt2` opens them in any such page, if their host allows it |

<details><summary>On Amazon S3, and when you replace data</summary>

- Use the bucket's normal address, `https://BUCKET.s3.REGION.amazonaws.com/index.html`. Its *website* address has no HTTPS.
- Everybody has to be allowed to read the files. A new bucket doesn't allow that.
- For data on another host than the page, this is the bucket's CORS setting:
  ```json
  [{"AllowedOrigins": ["https://maps.example.org"], "AllowedMethods": ["GET"], "AllowedHeaders": ["Range"]}]
  ```
- New data for the same address, on any host: upload the `.gpt2` files first, then the `.gpsm`, and the `.gpri` last. Pages that are open notice it and go on with the new data.

</details>

Cut long data into pieces of time, and add one file for all time. Then a question about one day leaves the rest alone:

```bash
gpstiles build --grid 0:300 -o week-01.gpt2 day-01.pts day-02.pts …    # one for each week; --grid says START:STEP, the same for all
gpstiles manifest add ships.gpsm week-*.gpt2
gpstiles merge --rollup ships.gpsm
python3 tools/site.py site/ ships.gpsm
```

(The grid has a border every 65,536 steps, here every 227 days. `build` refuses a file that crosses one: end it there, and begin another.)

<details><summary>What visitors wait for</summary>

The 1.2 billion ship positions take 7.8 GB: 22 weekly files, and one for all times. This is what a visitor waits for over a line of 40 ms per round trip and 50 Mbit/s (simulated on one Mac):

| | Wait | Fetched |
|---|---:|---:|
| First visit in Chrome, until the map is drawn | 1.0 s | 2.9 MB |
| Second visit | 0.2 s | 0.2 MB |
| An exact count of a place in a window of time | half within 0.25 s, 95 % within 0.8 s | 0.8 MB (median) |
| New York in one week: 35 tiles, count, hotspots, histogram | 1.3 to 2.1 s | 6 to 11 MB |
| The whole US in one week | 7.5 s | 44 MB |

How it works, and what happens when a server fails or the data are replaced: [`docs/DESIGN.md`](docs/DESIGN.md) section 9.7.

</details>

## Benchmarks

### Boxes in a window of time, against the best ClickHouse table we could find

*How many points are in this box, in this hour or on this day?* 600 questions a dataset that neither side was tuned with, through HTTP, each server in Docker with 4 GiB of memory and 4 processors. We looked for ClickHouse's best table first, among 44. The picture shows the best of them for each kind of question, and of gpstiles the slower of two runs.

![Dots and lines on a logarithmic scale of milliseconds, for six kinds of question and two datasets: ClickHouse's best table, gpstiles, and gpstiles with the points in the order of time as well](docs/images/race.svg)

| | New York's taxis: on disk | a city, one hour | Ships: on disk | a city, one hour |
|---|---:|---:|---:|---:|
| ClickHouse, the fastest table for this | 3.0 GB | 2.35 / 2.89 ms | 5.6 GB | 3.47 / 4.52 ms |
| ClickHouse, sorted by time and by place | 5.5 GB | 2.37 / 4.42 ms | 8.5 GB | 4.14 / 7.90 ms |
| `gpstiles` | 3.2 GB | 20.05 / 33.30 ms | 5.2 GB | 3.97 / 6.59 ms |
| `gpstiles --by-time` | 5.9 GB | 0.49 / 0.69 ms | 12.1 GB | 0.75 / 1.51 ms |

*Half of the answers / 95 of 100 took less than this.*

- **With `--by-time`** gpstiles is faster than each of these tables at every kind of question. Half of its answers come 1.2 to 6.0 times as fast as ClickHouse's on New York's taxis and 1.2 to 4.6 times on the ships; at the 95th percentile it is 1.2 to 5.0 and 1.1 to 4.4 times.
- **It costs disk.** The file has every point twice, by place and by time: in New York 5.94 GB, where ClickHouse's tables have 3.00 to 4.19 with one order and 5.53 with both; on the ships 12.11 GB, against 4.61 to 9.40 with one order and 8.47 to 10.76 with both. We had set out to need no more than ClickHouse, and missed that, so it is an option of `build`.
- **Without it** gpstiles is slower than ClickHouse on New York's taxis (half of the answers take 1.4 to 8.5 times as long). On the ships it is faster for four of the six kinds of question at the median and for three at the 95th percentile. It needs 3.18 and 5.24 GB; ClickHouse's smallest table that raced has 3.00 and 4.61.
- **Memory:** 132 to 179 MiB for gpstiles' server, 804 to 940 for ClickHouse's.

Every table we tried, how both sides were run, and what else ran on the machine: [`bench/README.md`](bench/README.md#a-fair-race-against-clickhouse-step-47).

### Against PostGIS, and ClickHouse as step 30 had it

These are older. ClickHouse's tables had no codecs and stored a number that no question needs, so for ClickHouse look at the race above.

Every number below is measured inside strictly sequential Docker containers capped at **`4 GiB` RAM (`swap=0`, 4 CPUs)** over **600 frozen, non-tile-aligned held-out spatio-temporal boxes** (`6 classes × 100 boxes`) per dataset, verified with **`0` OOM kills** and **`0` count/pixel mismatches** against independent raw-data oracles (DuckDB over raw Parquet; standalone C11 scanner over raw zips/CSVs).

![4 GiB RAM cap held-out spatio-temporal benchmark overview comparing gpstiles v2, ClickHouse, and PostGIS](docs/images/bench-overview.svg)

| Dataset | Engine | Disk | `VmHWM` | `memory.peak` | Warm p50 / p95 (ms) | VM-Cold p50 (ms) |
|---|---|---:|---:|---:|---:|---:|
| **NOAA AIS 1.2B** *(4.88 GiB, out-of-RAM, 5 mo US waters)* | **`gpstiles_v2 (cache 64 MiB)`** | **4.88 GiB** | **164.4 MiB** | **1.86 GiB** | **5.79 / 17.87** | **14.18** |
| | `clickhouse_time` | 17.47 GiB | 1.29 GiB | 4.00 GiB | 6.35 / 46.59 | 37.17 |
| | `clickhouse_morton` | 6.10 GiB | 1.34 GiB | 4.00 GiB | 142.29 / 2274.40 | 148.30 |
| | `postgis` | 186.43 GiB | 1.48 GiB | 4.00 GiB | 545.88 / 5731.02 | 529.45 |
| **NYC Taxi 668M** *(2.96 GiB, 859d single city)* | `gpstiles_v2 (cache 64 MiB)` | **2.96 GiB** | **195.3 MiB** | **2.39 GiB** | 13.95 / 43.36 | 47.59 |
| | **`clickhouse_time`** | 7.83 GiB | 1.23 GiB | 4.00 GiB | **3.32 / 7.46** | **11.26** |
| | `clickhouse_morton` | 4.50 GiB | 1.54 GiB | 4.00 GiB | 5118.10 / 10091.91 | 5435.32 |
| | `postgis` | 103.72 GiB | 1.47 GiB | 4.00 GiB | 781.93 / 8797.95 | 944.49 |
| **T-Drive 10.1M** *(54.9 MiB, 6.2d Beijing)* | **`gpstiles_v2 (cache 64 MiB)`** | **54.9 MiB** | **59.0 MiB** | **113.7 MiB** | **0.35 / 1.31** | 8.61 |
| | `clickhouse_time` | 119.1 MiB | 1.16 GiB | 801.8 MiB | 7.09 / 13.40 | 8.74 |
| | `clickhouse_morton` | 74.7 MiB | 1.21 GiB | 920.5 MiB | 12.77 / 127.36 | 20.54 |
| | `postgis` | 1.54 GiB | 1.16 GiB | 2.64 GiB | 14.85 / 267.52 | 117.10 |

All three datasets also built and passed `gpstiles verify` inside the same `4 GiB` (`swap=0`) cap (`--mem 1536M`, `oom_kill = 0`: AIS `226.35s` build / `79.80s` verify, NYC `145.81s` / `47.79s`, T-Drive `2.05s` / `0.72s`). Full 6-class breakdowns (`wide/city/local × 1d/1h`), `v1.0.0` & untimed 2.68B OSM out-of-RAM tables, VM-cold methodology (Linux-VM `0.0%` resident via `mincore()` on macOS Docker Desktop; bare-metal NVMe cold I/O pending), and reproduction commands: **[`bench/README.md`](bench/README.md)**.

### Compared with tools you may know

| Tool | Best when you need | How `gpstiles` differs |
|---|---|---|
| [ClickHouse / adsb.exposed](https://github.com/ClickHouse/adsb.exposed) | Arbitrary SQL over any number of columns, joins, streaming inserts | No database: one program of `≤ 512 KiB`, one file per dataset, about a fifth of the memory. Boxes in a window of time are faster if the file has its points by time, too, which takes more disk ([the race](#benchmarks)). Map tiles of all time come from a pyramid, without a scan |
| PostGIS | Transactional CRUD, polygons/lines, spatial joins, CRS reprojection | The one join that it does, points in your zones, is counted once and then answered in milliseconds. Strictly read-only Web Mercator points + optional time and up to 8 values; without values `29×–38×` smaller disk (`4.88` vs `186.43 GiB` on AIS) and `42×–94×` lower warm median latency |
| [datamaps](https://github.com/e-n-f/datamaps) (Erica Fischer) | Minimalist CLI dot-density PNGs over an `mmap`-ed Z-order file | Builds on the same sorted Z-order idea; adds compressed `pread()` `.gpt2` with per-block CRC-32, exact box/hover counts, Wavelet-Matrix time filtering & histograms, streamed CSV export, GPX/quoted-CSV import, and an embedded Leaflet UI |
| tippecanoe | Pre-built vector tiles with per-feature attributes (often dropping points at low zooms) | Draws every point on demand from sorted Z-order slices + sparse dense-tile pyramids with no point dropping |
| [PMTiles](https://github.com/protomaps/PMTiles) | Ready-made tiles of any kind, straight from object storage | The [same way of hosting](#put-the-map-on-any-web-server), but the file holds the points, not pictures or shapes made of them: every time window, count, histogram and export is computed from them in the browser, exactly |
| datashader | Arbitrary Python/Dask/Numba rasterization pipelines | Same aggregate-every-point heat map as a `≤ 512 KiB` standalone C server |

## How it works

![How gpstiles works: quoted CSV/GPX import, radix + external merge build, verify, and pread + CLOCK cache HTTP/1.1 serve](docs/images/how-it-works.svg)

1. **`import`** converts `(lon, lat[, time[, values]])` into 64-bit Web-Mercator Morton (Z-order) codes plus optional UTC timestamps and up to 8 values; bad rows are counted by reason and skipped (or rejected atomically with `--strict`).
2. **`build`** runs a parallel radix + external merge sort within `--mem`, writing a single CRC-32-protected `.gpt2` file: `FOR-64` delta-compressed superblocks, a sparse dense-tile pyramid, and, if the points have them, a ≤ 16-bit Wavelet-Matrix time index and their values with prepared sums.
3. **`serve`** reads `.gpt2` strictly via `pread()` + a sharded CLOCK checked-data cache (zero `mmap` thrashing), answering over a non-blocking HTTP/1.1 keep-alive `poll()` reactor with inline `ETag`/`304`, `/healthz`, Prometheus `/metrics`, 8 tile/API workers (`/count` capped to 4), and 4 isolated streaming CSV export workers.

### Inside `.gpt2`: Morton Z-order + Wavelet Matrix

Number map squares in a "Z" pattern: two bits per zoom pick a quarter, so **every point inside any tile at any zoom sits in one contiguous slice of the sorted file**. On top of that single spatial order, an embedded cache-line-aligned Wavelet Matrix answers `[t0, t1]` time counts and `/histogram` in `O(log B)` hardware `popcnt` ranks without scanning non-matching points.

![The Z-order trick: every tile's squares share leading bits so each tile is one contiguous slice](docs/images/zorder-trick.png)

![Inside a .gpt2 file: the points by place in FOR-64 superblocks, a sparse pyramid, the directory, an optional copy of the points by time, and a Wavelet Matrix with the times; below, how a question with a time window is answered](docs/images/gpt2-architecture.svg)

**Start reading the C code at:**
- [`geo_code()` in `src/geo.c`](src/geo.c#L74) — 64-bit Morton Z-order bit interleaving
- [`gpt2_tile_counts()` in `src/gpt2.c`](src/gpt2.c#L3946) — `.gpt2` sparse-pyramid + superblock tile renderer
- [`count_cell()` in `src/render.c`](src/render.c#L26) — 30-line implicit quadtree subdivision (v1 `.gpt` engine)
- [`for64_encode_super()` in `src/for64.c`](src/for64.c#L116) — superblocked Frame-of-Reference delta compression
- [`wm_range_count_many()` in `src/wm.c`](src/wm.c#L2784) — level-synchronous empty-dropping Wavelet-Matrix time engine
- [`server_run()` in `src/server.c`](src/server.c#L2445) — non-blocking HTTP/1.1 keep-alive `poll()` reactor + isolated worker pools

## Real-world gallery

![2.68 billion GPS points from OpenStreetMap's public traces in osm-gps.gpt2 at zoom 2](docs/images/readme-world-gps.jpg)
<sub><b>OpenStreetMap public GPS traces (2013):</b> <code>2,675,901,374</code> points in one <code>8.67 GiB</code> <code>.gpt2</code> file (<code>3.5 B/pt</code>, serving out-of-RAM in a 2 GiB cap at <code>2.51 ms</code> warm p50).</sub>

<table>
<tr>
<td width="50%"><img src="docs/images/readme-ships.jpg" alt="NOAA AIS ship positions in the Gulf of Mexico"><br><sub><b>Ships:</b> 1.22B NOAA AIS positions, Jan–May 2023</sub></td>
<td width="50%"><img src="docs/images/readme-flights.jpg" alt="OpenSky aircraft positions over US and Europe"><br><sub><b>Flights:</b> 57M OpenSky aircraft positions (1 day)</sub></td>
</tr>
<tr>
<td width="50%"><img src="docs/images/readme-earthquakes.jpg" alt="4.8 million USGS earthquakes since 1900"><br><sub><b>Earthquakes:</b> 4.8M USGS events since 1900</sub></td>
<td width="50%"><img src="docs/images/readme-nyc.jpg" alt="668 million NYC taxi pickups and dropoffs at zoom 12"><br><sub><b>Taxis:</b> 668M NYC pickups &amp; dropoffs, 2009–2010</sub></td>
</tr>
</table>

---

## Reference & Operations

<details>
<summary><b>CLI commands &amp; HTTP API</b></summary>

### Commands (`gpstiles <cmd> --help` for full details)

| Command | Does |
|---|---|
| `gpstiles demo [--count N] [--port 8080] [-o OUT.gpt2] [--no-serve]` | Generate 2M synthetic timed global flights (`.gpt2`) and serve locally (auto-picks a free port if 8080 is busy) |
| `gpstiles import (--lon-col C --lat-col C \| --polyline C \| --gpx \| --raw SIZE) [--time-col C] [--value NAME=C[:DECIMALS[:LOW..HIGH]]]... [--category NAME=C[:MOST]]... [--names FILE] [--delim D] [--skip N] [--strict] -o OUT.pts FILE...` | CSV/TSV (column index or header name, quoted fields, ISO-8601 UTC/offsets), polylines, GPX, or binary records → `.pts`. `--value` and `--category` keep a number or a name of each point, beside its time ([above](#speeds-prices-types-what-the-points-say)) |
| `gpstiles build [--mem 1G] [--tmp DIR] [--format v1\|v2] [--time-step S \| --grid A:S [--slot K]] [--by-time] [--seconds] -o OUT.gpt2 IN.pts...` | External merge sort + `FOR-64` + dense pyramid + optional Wavelet-Matrix time index (or epoch-slot segment with `--grid`). `--by-time` stores the points in the order of time, too: counts in boxes and tiles within a few hours get 3 to 40 times as fast, the file about twice as large. `--seconds` keeps each point's exact second |
| `gpstiles manifest (add\|drop\|gc) MANIFEST.gpsm ...` | A dataset in up to 64 segments, one per piece of time: add new data and drop old data without building again. Each change is atomic and mostly reads only the files that come or go; a single `.gpt2` remains the default |
| `gpstiles merge [--mem 1G] [--compact \| --rollup] [--grid A:S] [--by-time] [-o OUT.gpt2\|.gpsm] INPUT...` | Streaming merge of `.gpt2`/`.gpsm` inputs into one `.gpt2`; `--compact` joins a manifest's segments that share a slot; `--rollup` adds one file without times that makes maps and counts of all time as fast as with a single file; `--by-time` as for `build`; the points' seconds stay if all inputs have them, and a mixture is refused |
| `gpstiles zones FILE.gpt2\|.gpsm ZONES.gpzone [--mem 1G]` | Counts the points in each of your zones at each time step, once, into a table beside the data ([above](#count-the-points-in-your-own-areas)), with at most `--mem` of memory. `manifest add` keeps the tables of a `.gpsm` complete |
| `gpstiles zones FILE.gpt2\|.gpsm ZONES [--t0 S --t1 S] [--every S] [--zone ID] [--csv]` | Answers from these tables, as JSON or CSV |
| `gpstiles verify FILE.gpt\|.gpt2\|.gpsm` | Streaming check of sort order, header stats, every CRC-32 block, pyramid tile, WM chunk, and manifest segments |
| `gpstiles serve [--host 127.0.0.1] [--port 8080] [--cache-mib 64] [--access-log] [--cors ORIGIN] [--allow-host HOST] [--allow-frame-origin ORIGIN] [--public-cache] [--basemap URL\|none] [--basemap-credit TEXT] FILE...` | Serve up to 32 `.gpt`/`.gpt2`/`.gpsm` datasets over HTTP/1.1 with atomic `.gpsm` hot-reload (`--port 0` picks a free port). `--basemap` takes the map's background from your own tile server, or none: then the page asks no other host for anything |
| `gpstiles count FILE (Z X Y \| --bbox W,S,E,N \| --poly LON,LAT,...) [--t0 S --t1 S] [--where TEXT] [--of COLUMN] [--by CATEGORY \| --every S] [--csv]` | How many points there are, and with `--of` the sum, average, least and most of a column: one answer, one for each name, or one for each span of time. With any option from `--where` on, the place can be left out: then it is about all points |
| `gpstiles info / render / bench / where / --version` | Inspect metadata, render PNGs, benchmark pure rendering, map `(lon, lat)` → `Z/X/Y` |

### HTTP endpoints

| Request | Returns |
|---|---|
| `GET /` | Embedded map-first Leaflet 1.9.4 analytics UI, painted in the browser from exact numbers (points under the mouse, points in view and other colors need no request): auto-discovered hotspot rings, wide bottom timeline dock with Peak Finder, Blue/Red Time Diff compare mode, boxes and polygons drawn on the map (exact count, density, histogram, export and a link that brings them back), Area A vs B comparison, opacity & cursor tooltip, CSV export, and toggleable Engine Inspector |
| `GET /healthz` | `200 {"status":"ok","datasets":N}`, or `503` immediately if any dataset is corrupt or mutated on disk |
| `GET /metrics` | Prometheus text exposition (request counts, latency histograms, inline 304s, cache & queue gauges, process RSS, build info) |
| `GET /api/datasets` &amp; `/api/datasets/{id}` | Dataset metadata: bounds, start view, `max_pixel`, `format`, its version `v`, `.gpt2` `storage` stats, optional `time` span, and the `columns` of values if the points have any |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=&t1=[&t0b=&t1b=]&where=&max=&v=]` | 256×256 heat-map PNG (`X-Points`, reactor-inline `304`, `?v=` immutable), or exact diverging Blue/Red `B − A` diff PNG with `&t0b=&t1b=` (`t0/t1` = A, `t0b/t1b` = B; `X-Points`, `X-Points-A/B`, worker-side `304`, `?v=` immutable) |
| `GET /tiles/{id}/{z}/{x}/{y}.counts[?t0=&t1=&where=&of=&v=]` | The same tile as 65,536 exact numbers, about as many bytes as the PNG ([format](docs/FORMAT.md)): what the page paints from. `examples/gpstiles-counts.js` reads it for MapLibre and deck.gl. With `of=speed` it has each pixel's sum, too; the example doesn't read these |
| `GET /api/datasets/{id}/count?(bbox=w,s,e,n\|poly=lon0,lat0,...)[&t0=&t1=][&where=TEXT][&snapshot=V]` | Exact JSON point count inside `bbox` or a simple non-self-intersecting polygon (`3..64` vertices, implicit closure, `ST_Covers` boundary inclusion, `<= 3,199` decoded bytes, HTTP `422` work budgets) and optional closed time interval (`Server-Timing`) |
| `GET /api/datasets/{id}/histogram?(bbox=w,s,e,n\|poly=lon0,lat0,...)&bins=64\|128\|256[&snapshot=V]` | Wavelet-Matrix time distribution (`Σ counts == /count`, `Server-Timing`) |
| `GET /api/datasets/{id}/values?[of=COLUMN][&by=CATEGORY\|&every=SECONDS][&where=TEXT][&bbox=w,s,e,n\|&poly=lon0,lat0,...][&t0=&t1=][&format=json\|csv][&snapshot=V]` | What the points' values add up to: `points, with_value, sum, avg, least, most`, once, for each name or for each span of time |
| `GET /api/datasets/{id}/hotspots[?bbox=w,s,e,n][&t0=&t1=][&t0b=&t1b=][&k=1..8][&v=]` | Spatially separated top-K clusters (or surges & drops in diff mode) with exact boundary clipping inside `bbox` (`Server-Timing`, `ETag`, `?v=` immutable) |
| `GET /api/datasets/{id}/zonal?zones=SET[&t0=&t1=][&every=SECONDS][&zone=ID][&format=json\|csv\|gpzone][&snapshot=V][&zv=ZV]` | Points in each zone of a set, for one window or for each `every` seconds of it, with the points in any zone and in several. `format=gpzone` gives the shapes. Without `zones=`: the sets there are |
| `GET /api/datasets/{id}/export.csv?(bbox=w,s,e,n\|poly=lon0,lat0,...)[&limit=N][&t0=&t1=][&where=TEXT][&include_time=1][&include_values=1][&snapshot=V]` | Streamed CSV (`lon,lat`, with `&include_time=1` also `time_utc`, and with `&include_values=1` the points' values; headers `X-Total-Points`, `X-Rows`; a polygon can have up to `65,536` rows, and one that is too much is refused before the first of them) |

**Only some of the points:** `where=type:Tanker,Cargo;speed:0.5..12` is allowed wherever points are counted, drawn or listed (not for histograms, hotspots and zones). For each column a name, a number, a range with one end or both, `any` for any value, or several of these with commas; an empty place in the list means "no value". Columns are parted by `;`, and all have to be met. In a name, `%2C`, `%3B` and `%25` stand for `,`, `;` and `%`; in an address they are escaped once more (`%252C`, `%253B`, `%2525`).

**Several questions about the same data:** a `.gpsm` can get new data between two requests. Pass the version you saw (`v` in `/api/datasets`) as `&snapshot=V`: every answer is then about exactly that version, or `409` with the new one. Tiles, counts, values, histograms, hotspots and zones also say theirs in the header `X-Snapshot`.

</details>

<details>
<summary><b>Public datasets (none included) &amp; import recipes</b></summary>

No dataset is bundled or downloaded automatically. Here is a 2-minute real-data example (4.5M NYC Uber pickups, 210 MB, no account):

```bash
mkdir -p data/raw/uber-nyc-2014 data/build
for m in apr may jun jul aug sep; do
  curl -fL -o "data/raw/uber-nyc-2014/uber-raw-data-${m}14.csv" \
    "https://raw.githubusercontent.com/fivethirtyeight/uber-tlc-foil-response/master/uber-trip-data/uber-raw-data-${m}14.csv"
done
gpstiles import --lon-col Lon --lat-col Lat -o data/build/uber.pts data/raw/uber-nyc-2014/*.csv
gpstiles build -o data/build/uber.gpt2 data/build/uber.pts
gpstiles serve data/build/uber.gpt2
```

| Dataset | Points | Download | Import recipe |
|---|---:|---:|---|
| [NYC Uber pickups](https://github.com/fivethirtyeight/uber-tlc-foil-response) (2014) | 4.5 M | 210 MB | `gpstiles import --lon-col Lon --lat-col Lat -o uber.pts uber-raw-data-*.csv` |
| [T-Drive](https://www.microsoft.com/en-us/research/publication/t-drive-trajectory-data-sample/) Beijing taxis | 10.1 M | 84 MB | `gpstiles import --time-col 2 --lon-col 3 --lat-col 4 -o tdrive.pts *.txt` |
| [GeoLife](https://www.microsoft.com/en-us/download/details.aspx?id=52367) GPS traces | 24.9 M | 313 MB | `gpstiles import --lat-col 1 --lon-col 2 --skip 6 -o geolife.pts */Trajectory/*.plt` |
| [USGS earthquakes](https://earthquake.usgs.gov/fdsnws/event/1/) (1900–2026) | 4.8 M | 874 MB | `tools/fetch-usgs.py` → `gpstiles import --lon-col longitude --lat-col latitude --time-col time -o usgs.pts usgs-*.csv` |
| [Porto taxis](https://archive.ics.uci.edu/dataset/339/taxi+service+trajectory+prediction+challenge+ecml+pkdd+2015) | 83 M | 534 MB | `gpstiles import --polyline 9 --skip 1 -o porto.pts train.csv` |
| [OpenSky aircraft](https://opensky-network.org/data/scientific) (1 day) | 57 M | 3.9 GB | `tools/fetch-opensky.py` → `tar -xOf ... \| gunzip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1 -o HH.pts /dev/stdin` |
| [NYC yellow taxis](https://www.nyc.gov/site/tlc/about/tlc-trip-record-data.page) (2009–2010) | 668 M | 11 GB | `tools/nyc-taxi.py --with-time *.parquet \| gpstiles import --lon-col 1 --lat-col 2 --time-col 3 --skip 1 -o nyc.pts /dev/stdin`, then `gpstiles build --time-step 1800 -o nyc.gpt2 nyc.pts` |
| [NOAA AIS ships](https://hub.marinecadastre.gov/pages/vesseltraffic) (Jan–May 2023) | 1.22 B | 47.6 GB | `tools/fetch-ais.sh` → `unzip -p AIS_*.zip \| gpstiles import --time-col 2 --lat-col 3 --lon-col 4 --skip 1 -o day.pts /dev/stdin` |
| [OpenStreetMap GPS traces](https://planet.openstreetmap.org/gps/) (2013) | 2.68 B | 22 GB | `xz -dc gpx-planet-2013-04-09.tar.xz \| tar -xOf - \| gpstiles import --gpx -o osm.pts /dev/stdin` |
| [GBIF](https://www.gbif.org/) species sightings (2024, free account) | 287 M | 35 GB | `tools/fetch-gbif.py` → `unzip -p KEY.zip \| gpstiles import --delim tab --lon-col decimalLongitude --lat-col decimalLatitude -o gbif.pts /dev/stdin` |

</details>

<details>
<summary><b>Deploying (Docker, systemd, macOS launchd), testing &amp; verification</b></summary>

- **Docker:** [`Dockerfile`](Dockerfile) builds a multi-stage minimal image (`debian:bookworm-slim` + `tini` + `zlib1g`, non-root user, `/healthz` ready).
- **Linux systemd:** hardened unit in [`packaging/gpstiles.service`](packaging/gpstiles.service).
- **macOS launchd:** `make deploy` / `make status` / `make rollback` / `make undeploy` (reads `.gpt`/`.gpt2` paths from `~/.local/gpstiles/datasets.conf`).
- **Verification suite:** `make check` (unit tests, the fuzz corpus of 9 targets, every read, write and allocation failing in turn, end-to-end tests, headless Chrome), `make sanitize` (ASan + UBSan), `make tsan` (ThreadSanitizer), `make release-test` (reproducible archive `<= 512 KiB` stripped), `make check-data` (real datasets vs `awk`/Python/DuckDB).
- **Docs & history:** architecture in [`docs/DESIGN.md`](docs/DESIGN.md), test strategy in [`docs/TESTING.md`](docs/TESTING.md), benchmarks in [`bench/README.md`](bench/README.md), build log in [`docs/steps/`](docs/steps/README.md).

</details>

<details>
<summary><b>Known limits</b></summary>

- **Time steps (`.gpt2`):** the time index has ≤ 65,536 steps (`--time-step`, e.g. 1 s for spans ≤ 18.2 h, 300 s for 5-month AIS, 1,800 s for 2-year NYC). Unless the file was built with `--seconds`, a point counts as if it were at the beginning of its step. The bins of the page's histogram, points in zones and the handles of the page's time line always go by steps.
- **Single-line CSV only:** embedded commas and escaped `""` inside quoted fields are parsed, and text after a quoted word belongs to the field (`"LANDON" LOBSTAH`; with `--polyline` such a row is malformed); multiline fields spanning a raw `\n` inside quotes, and rows where it isn't clear which comma ends a field, are counted as malformed.
- **Read-only, IPv4, no TLS:** listens on `127.0.0.1` by default; terminate TLS at a reverse proxy (`--allow-host`, `--cors`, `--public-cache`).
- **VM-cold caveat:** Docker benchmarks on macOS evict Linux-VM page cache (`0.0%` resident via `mincore()`), but macOS may still cache `Docker.raw` on the host; bare-metal Linux NVMe cold benchmarks are separate.
- **Maps on a web host:** a question that needs more than 64 MB of the data is refused (`422`): cut long data into weeks or months.
- **v1 `.gpt` legacy format:** memory-mapped with no block checksums (don't overwrite in place while serving). Use `.gpt2` for all new datasets.
- **Only `(0, 0)` is skipped:** exact 0° latitude or 0° longitude points are kept; without internet, or with `serve --basemap none`, the map has a dark background.

</details>

## Licenses

[gpstiles](LICENSE) (MIT) · Embedded [Leaflet 1.9.4](www/leaflet/LICENSE) (BSD 2-Clause) · Base map tiles © OpenStreetMap contributors.

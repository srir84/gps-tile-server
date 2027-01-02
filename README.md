# gpstiles

[![CI](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml/badge.svg)](https://github.com/srir84/gps-tile-server/actions/workflows/linux.yml)
[![release](https://img.shields.io/github/v/release/srir84/gps-tile-server)](https://github.com/srir84/gps-tile-server/releases)
[![license: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

Turn billions of GPS points into an interactive map that gives exact answers: how many points, [at what average speed](#speeds-prices-types-what-the-points-say), [how many different ships, and where each of them went](#whose-points-who-was-here-and-where-did-they-go), in any box or polygon and for any window of time.

There is no database to run: one C program of `≤ 512 KiB` that needs only `zlib`, and one compressed file per dataset. Ask on the map, over HTTP, [in SQL or Python](#ask-in-sql-or-python), or [from C](#ask-from-your-own-program). Or run no server at all: the same files can [lie on a static web host or in object storage](#put-the-map-on-any-web-server), and the browser computes the same exact answers from the parts that it needs. With 1.2 billion ship positions there, half of the counts came within 0.25 s (simulated line: 40 ms, 50 Mbit/s).

![The map page with 1.2 billion ship positions of five months: the tracks of three cargo ships in three colors along the American east coast and through the Gulf of Mexico, dashed where a ship was silent for more than an hour. On the right the ships in view, 46,998 different ones; beside the mouse one ship's number, the time, its speed, length, type and status](docs/images/readme-tracks.jpg)
<sub><b>1.2 billion ship positions</b> (NOAA AIS, US waters, January to May 2023). 46,998 different ships are in view, counted and not estimated. Three are chosen: the page shows where each of them went, dashed where it was silent for more than an hour. The file for this has 16.56 GB, with each ship's number, speed, length, type, status and track. Places and times alone are 5.24 GB: there a count in a box within an hour or a day takes <code>5.79 ms</code> p50 / <code>17.87 ms</code> p95, and the server <code>164.4 MiB</code> of its own memory (4 GiB and 4 processors of an Apple M3 Max, in Docker: <a href="#benchmarks">benchmarks</a>).</sub>

**Exact** means that every point is counted: nothing is sampled or estimated, and a question that is too much work for the server (mostly: more than about four seconds of one processor) is refused, never answered in part. Places are kept to about 1 cm, and times to the file's time step (5 minutes for five months of ships) or, if you want, to the second. DuckDB, reading the raw files, gave the same answers to 13,600 random questions about earthquakes and ships ([how](docs/steps/step-50.md#checked-against-duckdb)).

**Beside your database, not in its place:** gpstiles only reads, and [new data come as further files](#new-data-every-day). Against the best ClickHouse tables that we could find, on one Mac, half of the counts in a box within an hour or a day came 1.2 to 6.0 times as fast from a file that also has its points by time, which takes about twice the disk. Without that, gpstiles was slower on one of the two datasets ([the race](#benchmarks)). For streaming inserts, changes to single rows, or lines and polygons, keep ClickHouse or PostGIS ([compared](#compared-with-tools-you-may-know)).

## Try it

**From source**, with everything on this page (macOS or Linux with `cc`, `make` and `zlib`; on Debian and Ubuntu that is `zlib1g-dev`). The demo has 2 million made-up positions of airplanes:

```bash
git clone https://github.com/srir84/gps-tile-server.git && cd gps-tile-server
make && ./build/gpstiles demo    # → http://127.0.0.1:8080, until you press Ctrl-C (or: make demo)
sudo make install                # the commands below call it `gpstiles`
```

**Docker**, in the same folder:

```bash
docker build -t gpstiles .
docker run --rm -p 127.0.0.1:8080:8080 gpstiles         # the same demo

# your own files in this folder: import, build, count and export
docker run --rm -u "$(id -u)" -v "$PWD:/data" -w /data gpstiles import …

# and the map
docker run --rm -p 127.0.0.1:8080:8080 -v "$PWD:/data:ro" gpstiles \
    serve --host 0.0.0.0 /data/trips.gpt2
```

With `-p 8080:8080` instead, everybody in your networks reaches the map, without a login.

**Without a compiler:** the [release 2.3.1](https://github.com/srir84/gps-tile-server/releases/latest) (`macos-arm64`, `linux-x86_64`, `linux-arm64`) has the map, counts in boxes, windows of time, and CSV export over HTTP and on the page. It is older than much of this page: it lacks the command `export`, polygons, exact seconds, points by time (`--by-time`), datasets in several files, areas of your own, values, tracks, SQL, Python and C, and maps without a server.

```bash
tar -xzf gpstiles-2.3.1-<os>-<arch>.tar.gz
./gpstiles-2.3.1-<os>-<arch>/gpstiles demo
```
<sub>macOS browser download? Strip Gatekeeper quarantine first: <code>xattr -d com.apple.quarantine ./gpstiles-2.3.1-macos-arm64/gpstiles</code>.</sub>

### A first map: the earthquakes of the last 30 days

The US Geological Survey has them as a CSV file: 2 MB, and nobody needs an account.

```bash
curl -fLO https://earthquake.usgs.gov/earthquakes/feed/v1.0/summary/all_month.csv
gpstiles import --lon-col longitude --lat-col latitude --time-col time \
    --value magnitude=mag:2:-5..10 --category kind=type -o quakes.pts all_month.csv
gpstiles build --seconds -o quakes.gpt2 quakes.pts
gpstiles count quakes.gpt2 --of magnitude --by kind --csv
gpstiles serve quakes.gpt2        # → http://127.0.0.1:8080/#quakes/2/30/-120?of=magnitude
```

`count` says, on 2 January 2027:

```
name,points,with_value,sum,avg,least,most
"earthquake",9590,9589,17402.10,1.81479821,-1.24,7.10
"explosion",41,41,70.37,1.71634146,0.93,2.80
"ice quake",20,20,30.60,1.53000000,1.00,2.40
…
```

### Load your own CSV, TSV, or GPX

Columns go by their names in the header, or by number. Times are like `2023-01-31 12:10:17` or `2023-01-31T12:10:17Z`, in UTC unless `+02:00` or the like stands behind them, or Unix seconds (not milliseconds). Other forms, like `1/31/2023 12:10`, a time without seconds or a date alone, can't be read: convert them first. Points without times work, too: leave `--time-col` out.

```bash
gpstiles import --lon-col longitude --lat-col latitude --time-col timestamp \
    -o trips.pts trips.csv
gpstiles build -o trips.gpt2 trips.pts
gpstiles serve trips.gpt2         # → http://127.0.0.1:8080 (--port 0: any free port)

# west,south,east,north, and 2023-01-01 12:00:00 to 12:59:59 UTC as Unix seconds
gpstiles count trips.gpt2 --bbox -74.02,40.70,-73.93,40.80 --t0 1672574400 --t1 1672577999

# every point comes out again
gpstiles export trips.gpt2 > all.csv
```

- **The file's name** is part of the map's address: 1 to 32 small letters, digits, `-` and `_`. `serve` refuses others, like `Trips.gpt2`.
- **What can't be used is skipped,** and `import` says how many: rows that it can't read, also those without a time, points at exactly (0, 0), which mostly mean "no fix", and points nearer to a pole than 85.0511°, where the map ends. With `--strict` it fails if there is a row that it can't read, and writes no file.
- **Windows of time** go by the file's time steps, of which it has up to 65,536 (`gpstiles info` shows how long one is), and `export` gives the beginning of each point's step. With `build --seconds` each point keeps its exact second, and a window from 12:10:17 to 13:44:03 is exactly that.
- **With `build --by-time`** the file has all points once more, in the order of time. Counts within a few hours get much faster, and the file about twice as large.
- **Disk and memory:** `trips.pts` (16 bytes a point, 24 with values) is only needed for `build`, which takes about twice as much disk again while it works. Within 4 GiB of memory, `build` took under 4 minutes for 1.2 billion points with their times.

Straight from a database, or from an archive, without a file in between:

```bash
psql mydb -c "COPY (SELECT ST_X(ST_Transform(geom, 4326)) AS lon,
                           ST_Y(ST_Transform(geom, 4326)) AS lat, ts
                    FROM positions) TO STDOUT WITH (FORMAT csv, HEADER)" |
    gpstiles import --lon-col lon --lat-col lat --time-col ts -o fleet.pts /dev/stdin

clickhouse-client -q "SELECT lon, lat, toUnixTimestamp(ts) AS ts
                      FROM positions FORMAT CSVWithNames" | gpstiles import … /dev/stdin

# --delim tab: TSV. --gpx: the track points of GPX files, their places without times
unzip -p big.zip | gpstiles import … /dev/stdin
```

`gpstiles <command> --help` has all options. [Every byte of the format is described](docs/FORMAT.md), and [a second reader](tools/format_ref.py) in plain Python checks files without our program. What is described stays: a change that would break it gets a new version number, and a program refuses a file that it doesn't know instead of answering wrongly ([the rules](docs/FORMAT.md#0-freeze--compatibility-policy)).

### New data every day

Files don't change. A new day is a new file, and a `.gpsm` is the list of files that are asked together, as one dataset:

```bash
# each day. --grid START:STEP is the same for all files of a dataset
gpstiles import --lon-col lon --lat-col lat --time-col time -o 2023-06-12.pts day.csv
gpstiles build --grid 0:675 --seconds -o 2023-06-12.gpt2 2023-06-12.pts
gpstiles manifest add fleet.gpsm 2023-06-12.gpt2    # copies the file; a new list is made

# once: it goes on with new data by itself
gpstiles serve fleet.gpsm

# now and then: join the days, because a list has at most 64 files
gpstiles merge --compact fleet.gpsm

# old files leave the list, and then the disk
gpstiles manifest drop fleet.gpsm --before 1672531200
gpstiles manifest gc fleet.gpsm
```

A day of ships, 8 million positions with speeds and tracks, took 7 s from its zipped CSV file to `.pts` and 1.3 s more to `.gpt2`; adding a day to 22 weeks takes 0.8 s. No file may cross a border of the grid, of which there is one every 65,536 steps: with steps of 675 seconds all of them lie at midnight, UTC, 512 days apart.

**Rows that come late:** no two files of a list may have points in the same time step. So join the late rows with the file of their day, and put the new file in its place (between the last two commands that day is missing):

```bash
gpstiles info fleet.s38.….gpt2        # the files beside the list: which times does this one have?
gpstiles merge --grid 0:675 -o again.gpt2 fleet.s38.….gpt2 late.gpt2
gpstiles manifest drop fleet.gpsm --file fleet.s38.….gpt2
gpstiles manifest add fleet.gpsm again.gpt2
```

**If old data must leave after a while,** don't join the days: a joined file, here of up to 512 days, leaves the list only as a whole. Without joining there is room for 64 days, or for 64 weeks with a file for each week.

### Count the points in your own areas

Districts, sales regions, delivery zones: give their borders as GeoJSON, and the map, the command line and HTTP know the exact number of points in each of them, for all time or any window of whole time steps.

![668 million taxi pickups and dropoffs in New York's official taxi zones: each zone has the color of its number, a list names the busiest, and the chosen zone, Times Square, shows its 24,279,212 over time](docs/images/readme-zones.jpg)

```bash
curl -fL -o zones.geojson \
    "https://data.cityofnewyork.us/api/geospatial/8meu-9t5y?method=export&format=GeoJSON"
python3 python/src/gpstiles/zones.py zones.geojson taxi.gpzone --id locationid --name zone

gpstiles zones trips.gpt2 taxi.gpzone               # counts once, into trips.gpt2.taxi.gpzt
gpstiles zones trips.gpt2 taxi --every 86400 --csv  # by 24 hours, from the first point on
gpstiles serve trips.gpt2                           # the map has a list "Zones" now
```

For New York's 668 million pickups and dropoffs and 260 zones that count takes 7 seconds, and the table 11 MB. The file is sorted by place already, so all points of a square inside a zone are counted at once. (DuckDB's spatial join looks at every point, and gives the same numbers in 5 minutes.) From then on no question reads a point: 64 bins of time for all zones take 4.3 ms. Zones can have holes and islands, lie on top of each other and cross the 180th meridian; a point on a border belongs to the zones on both sides, as for PostGIS' `ST_Covers`. PostGIS counts the same for Beijing's 10 million taxi points in 200 made-up districts with holes, islands and common borders ([how it was checked](docs/steps/step-48.md)). It got the corners as we keep them, on a grid of 1 cm; against your own shapes, a point less than about 3 cm from a border can come out on the other side.

A set has up to 4,096 zones, and zones times time steps can be 134 million: about 3,000 zones for five months in steps of five minutes, and more with a longer `--time-step`.

### Speeds, prices, types: what the points say

A point can bring more than its place and time: up to 8 columns of numbers, like a speed or a fare, or of names, like a type of ship. Then the map shows an average or a sum instead of how many points there are, or only the tankers, for all time or any window.

![Average speed of the ships off New York, from 57,497,280 of 1.2 billion positions: ferries and shipping lanes shine, anchorages are dark. The panel offers speed, length, type and status, and a white line shows the average over five months](docs/images/readme-values.jpg)

`ships.csv` stands for a file of yours with the columns `time,lon,lat,mmsi,sog,vessel`:

```bash
# the speed has one decimal and goes from 0 to 102.2; anything else counts as "no value"
gpstiles import --lon-col lon --lat-col lat --time-col time \
    --value speed=sog:1:0..102.2 --category type=vessel -o ships.pts ships.csv
gpstiles build -o ships.gpt2 ships.pts

# how fast was each type of ship? And tankers under way near Houston, day by day?
gpstiles count ships.gpt2 --of speed --by type
gpstiles count ships.gpt2 --of speed --where 'type:Tanker;speed:0.5..' \
    --every 86400 --bbox -95.2,28.9,-94.5,29.8

gpstiles serve ships.gpt2         # the map has a part "Values" now
```

On 1.2 billion ship positions (a file of 6.83 GB, all of it in memory; one question at a time), the average speed in a region over five months takes 2.3 ms (p50; p95 6.5 ms), because sums are prepared, and only of tankers under way 14.6 ms (p95 32.7 ms). A single day is harder: 107 ms (p95 411 ms), or with `--by-time`, in 17.11 GB, 5.3 ms (p95 14.9 ms). An average for each day of the five months was too much work for the server in 14 of 100 regions, and in none with `--by-time` ([all numbers](docs/steps/step-50.md#how-fast-and-how-large)). Sums are exact, because the file keeps whole numbers of the last decimal, and an average is one exact sum divided once. What is missing, unreadable or outside of the range you gave counts as "no value": the point stays, and `import` says how many there were. A name that no point has, like a misspelled `Tanker`, is an error, not an empty answer. Files without values are, byte for byte, what they were.

### Whose points: who was here, and where did they go?

A column can also say whose point it is: a ship's number, a taxi's, an animal's. Then the file knows how many *different* ships were in a harbor this week, and which ones. With `--tracks ship` it also knows where each of them went, and says much faster what a few of them did, or how many different ones there were in a large area.

```bash
# room for up to a million different ships
gpstiles import --lon-col lon --lat-col lat --time-col time --value speed=sog:1:0..102.2 \
    --category type=vessel --category ship=mmsi:1000000 -o ships.pts ships.csv
gpstiles build --tracks ship -o ships.gpt2 ships.pts

# how many different tankers were near Houston, and which ten ships have the most points there?
gpstiles count ships.gpt2 --of ship --where type:Tanker --bbox -95.2,28.9,-94.5,29.8
gpstiles count ships.gpt2 --by ship --limit 10 --bbox -95.2,28.9,-94.5,29.8

# where did one of them go? Its first point in each ten minutes
gpstiles export ships.gpt2 --by-track --where ship:367488370 --every 600 > track.csv

# click a place to see who was there, and the track
gpstiles serve ships.gpt2
```

The picture at the top shows it. On 1.2 billion positions of 69,045 ships (16.56 GB with values and tracks, all of it in memory; one question at a time), the number of different tankers in a region over five months takes 9.7 ms (p50; p95 31.0 ms), that of all ships there 38.8 ms (p95 69.4 ms), and a ship's track of five months, one point in ten minutes, 1.4 ms (p95 16.9 ms) ([all numbers](docs/steps/step-51.md#how-fast-and-how-large)). Different ships are counted, never estimated, in every file with such a column. For their tracks, and for faster answers, the file has the points once more, ship by ship and each one's in the order of time; without `--tracks` it is, byte for byte, what it was.

### Ask in SQL or Python

DuckDB reads the file where it is, and joins it with everything else you have. In this folder:

```bash
make duckdb                                       # the extension, for DuckDB 1.2 to 2.x

python3 -m venv .venv && . .venv/bin/activate     # Python 3.10 and later
make all lib && pip install -e python             # the Python package
```

```sql
-- duckdb -unsigned   (or allow_unsigned_extensions, because DuckDB hasn't signed it)
LOAD '/full/path/to/build/duckdb/gpstiles.duckdb_extension';

-- every point in a box, by the hour
SELECT date_trunc('hour', time) AS hour, count(*)
FROM gpstiles_scan('ships.gpt2', bbox := [-74.3, 40.4, -73.7, 40.9])
GROUP BY hour ORDER BY hour;

-- one exact number for each of your places (bbox is [west, south, east, north])
SELECT name, gpstiles_count('ships.gpt2', bbox) AS positions,
       gpstiles_quantile('ships.gpt2', bbox, 0.5) AS half_until
FROM 'harbors.parquet' ORDER BY positions DESC;

-- how fast the tankers were, hour by hour
SELECT start, points, avg
FROM gpstiles_measure('ships.gpt2', of := 'speed', every := INTERVAL 1 HOUR,
                      filter := 'type:Tanker', bbox := [-74.3, 40.4, -73.7, 40.9]);

-- and the way of each tanker, ship by ship
SELECT ship, time, lon, lat, speed
FROM gpstiles_scan('ships.gpt2', by_track := true, every := INTERVAL 10 MINUTE,
                   filter := 'type:Tanker');
```

In Python, after `import gpstiles as gt` and `box = (-74.3, 40.4, -73.7, 40.9)`, `gt.open("ships.gpt2").count(box)` answers in your own process, and `.rows(box)` is an Arrow stream for Polars, pandas, DuckDB or GeoPandas: see [python/README.md](python/README.md).

<details><summary>All SQL functions</summary>

| Function | Gives |
|---|---|
| `gpstiles_scan(path, bbox :=, poly :=, wkb :=, t0 :=, t1 :=, filter :=, effort :=)` | the points: `row, lon, lat, time, x, y`, and their values under the names that these have in the file; no `time` if there is none. `FROM 'ships.gpt2'` is the whole file. With `by_track := true` they come ship by ship, each one's in the order of time, if the file was built with `--tracks`; and with `every := INTERVAL 10 MINUTE` only the first one of each ship in so long a time |
| `gpstiles_measure(path, of :=, by :=, every :=, …)`, with a place, `t0`, `t1`, `filter` and `effort` as for a scan | how many: `points`. With `of`, a column of numbers, also `with_value, sum, avg, least, most`; the last four are `NULL` where no point has a value, as `sum()` is in SQL. With `of`, a column of names, `with_value` and `different`: exactly how many different names, like `count(DISTINCT ship)`. One row, or one for each `name` in the column `by`, or for each span of time `every`, from its `start` on |
| `gpstiles_count(path[, place][, t0, t1])` | how many |
| `gpstiles_quantile(path[, place], q[, t0, t1])` | when a share `q` of them had come, like `quantile_disc`. For a list of shares, a list |
| `gpstiles_histogram(path[, place], edges)` | how many between each two of your moments: from the first one on, before the second |
| `gpstiles_tile(path, z, x, y, t0 :=, t1 :=, filter :=, of :=, effort :=)` | the cells of a map tile that have points: `col, row, n`. With `of`, the points that have a value there, and its `sum` and `avg`, or how many `different` names they have |
| `gpstiles_info(path)` | points, bytes, area, first and last time, time step, segments, a `fingerprint` that changes with the data, and `tracks`: the column by whose names there are any |

A place is a box `[west, south, east, north]`, a polygon `[[lon, lat], …]` of 3 to 64 corners, or its WKB (`ST_AsWKB(geom)`: one ring, without holes). Its sides must not cross or touch, and no three corners in a row may lie on one line. They are straight on the map (Web Mercator), not in degrees as those of PostGIS' `geometry`: a slanting side of 75 km near New York lies up to 35 m beside PostGIS' one. (Your own zones have sides that are straight in degrees.) Leave the place out for everywhere. What is too much work is refused, never counted in part: a table function then takes `effort := 2`, or up to 1000, for so many times more. (One limit of `gpstiles_scan` stays: an area whose edges cut the points into more than 4,194,304 runs has to be asked for in parts.) `t0` and `t1` are timestamps with or without a time zone, or dates, both included; without a zone they are UTC, and a date is its first second. The file's times are rounded down to its time step. A place, a time, a `filter` or a share that is `NULL` gives `NULL`, or no rows; a table function's path, `of`, `by`, `every`, `effort` and tile numbers can't be `NULL`. Each call answers from one version of the file, but if the file is replaced while a statement runs, two calls in it can see two versions. Give place and time as parameters: a `WHERE` on `lon` or `time` works too, but reads every point first, and for a point exactly on the edge of a box it sees a position that is rounded to a centimeter. Numbers are `DECIMAL`, or `BIGINT` without decimals, and names are an `ENUM`, so a sum is exact, and `avg` is the `DOUBLE` nearest to the exact average. `filter` says what the values must be: `'type:Tanker,Cargo;speed:0.5..12'` ([how it is written](include/gpstiles.h)). SQL's own `WHERE type = 'Tanker'` gives the same points, but reads all of the place first. DuckDB's own rules for files (`enable_external_access`, `allowed_directories`, `file_search_path`) don't reach into an extension: these functions read every `.gpt2` and `.gpsm` that the process can.

</details>

### Ask from your own program

`make lib` builds the same reader as a C library, without a server in between: 23 functions, and [one header](include/gpstiles.h) that is also the manual.

```c
gpstiles_dataset *ships;
gpstiles_error err;
if (gpstiles_open("ships.gpsm", NULL, &ships, &err) != GPSTILES_OK)
    return fprintf(stderr, "%s\n", err.message), 1;
gpstiles_where harbor = {.struct_size = sizeof harbor, .use = GPSTILES_WHERE_BBOX,
                         .west = -74.1, .south = 40.6, .east = -73.9, .north = 40.8};
const double share[] = {0.5, 0.95};
int64_t when[2];
uint64_t n;
// exact, like SQL's percentile_disc
gpstiles_time_quantiles(ships, &harbor, share, 2, when, &n, &err);
```

It counts, adds up values (the average speed of each type of ship), tells how many different ships there were, makes histograms between any times you choose (days, months, shifts), finds exact quantiles of time, and hands out rows to as many threads as you like, each row once, or ship by ship in the order of time. It starts no threads, installs no handlers and leaves nothing behind when it is unloaded, so it can live inside a database or an interpreter.

```bash
make lib && sudo make install-lib          # into /usr/local, or with PREFIX=$HOME/.local
cc -o count examples/library/count.c $(pkg-config --cflags --libs gpstiles)
```

If `pkg-config` doesn't find it (on Fedora, or with another `PREFIX`), say where it is: `export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig`. [`examples/library/count.c`](examples/library/count.c) is a complete program.

### Put the map on any web server

No program of ours has to run there. The folder below can lie on a static web host or in object storage: the reader runs in the visitor's browser, fetches only the parts of the file that an answer needs, checks each of them, and computes the same exact answers as `gpstiles serve`.

The 1.2 billion ship positions take 7.8 GB: 22 weekly files, and one for all times. This is what a visitor waits for over a line of 40 ms per round trip and 50 Mbit/s (simulated on one Mac):

| | Wait | Fetched |
|---|---:|---:|
| First visit in Chrome, until the map is drawn | 1.0 s | 2.9 MB |
| Second visit | 0.2 s | 0.2 MB |
| An exact count of a place in a window of time | half within 0.25 s, 95 % within 0.8 s | 0.8 MB (median) |
| A city in a window of time: 24 to 35 tiles, count, hotspots, histogram | 0.9 to 2.7 s | 3 to 14 MB |
| The whole US in one week | 7.5 s | 44 MB |

```bash
make && make wasm                        # once; `make wasm` needs Emscripten or Docker
python3 tools/site.py site/ ships.gpt2   # the page, your data, and a small index beside it
python3 tools/site.py site/ --serve 8000 # look at it on this computer. Then upload the folder
```

The page shows tiles of any time window, exact counts in boxes and polygons, histograms, hotspots and CSV exports. Four things differ from `gpstiles serve`:

- The timeline shows all points, not those in view, until you draw a box.
- A question that needs more than 64 MB of the file is refused, never answered in part. Ask about a smaller place or a shorter time.
- There is no "Copy API": nobody else could use the address.
- The page has no list "Who was here", and no tracks. How many different ships there were, the reader can still tell.

<details><summary>The host needs HTTPS, <code>Range</code> requests and room for large files: details, Amazon S3, and replacing data</summary>

| The host needs | Because |
|---|---|
| HTTPS | Browsers allow service workers only there, and on `localhost` |
| HTTP `Range` requests | The reader asks for parts of files. Nearly all hosts send them. Tried: nginx, Caddy, and object storage with S3's interface (SeaweedFS). From others, such as `python3 -m http.server`, it fetches a dataset of up to 64 MB whole |
| Room for large files | GitHub Pages, for example, takes files of up to 100 MB |
| CORS, if the data lie on another host than the page | `python3 tools/site.py --index-only ships.gpt2` writes the small index beside them, and `?url=https://…/ships.gpt2` opens them in any such page, if their host allows it |

On Amazon S3 (from its documentation: we tried nginx, Caddy and an S3 store on our own computer, but not Amazon's), and when you replace data:

- Use the bucket's normal address, `https://BUCKET.s3.REGION.amazonaws.com/index.html`. Its *website* address has no HTTPS.
- Everybody has to be allowed to read the files. A new bucket doesn't allow that.
- For data on another host than the page, this is the bucket's CORS setting:
  ```json
  [{"AllowedOrigins": ["https://maps.example.org"], "AllowedMethods": ["GET"], "AllowedHeaders": ["Range"]}]
  ```
- New data for the same address, on any host: upload the `.gpt2` files first, then the `.gpsm`, and the `.gpri` last. Pages that are open notice it and go on with the new data.

Long data should lie there [in several files](#new-data-every-day), one for a week or a month: then a question about one day leaves the rest alone. And one file for all times together makes wide views fast:

```bash
# all points once more, without their times: about half as much disk again
gpstiles merge --rollup fleet.gpsm
python3 tools/site.py site/ fleet.gpsm
```

</details>

How it works, and what happens when a server fails or the data are replaced: [`docs/DESIGN.md`](docs/DESIGN.md) section 9.7.

## Benchmarks

### Boxes in a window of time, against the best ClickHouse table we could find

*How many points are in this box, in this hour or on this day?* Boxes of three sizes, each within an hour and within a day: 600 questions a dataset that neither side was tuned with, through HTTP, each server in Docker with 4 GiB of memory and 4 processors. To find ClickHouse's best table we tried 38 tables and settings with New York's taxis and 14 with the ships. The picture shows the best of them for each kind of question, and of gpstiles the slower of two runs.

All windows begin and end on a time step: half an hour in New York, 5 minutes for the ships. gpstiles' files and the ClickHouse tables below keep only the step of each point. ClickHouse's best tables with the exact second have 4.08 and 9.15 GB.

![Dots and lines on a logarithmic scale of milliseconds, for six kinds of question and two datasets: ClickHouse's best table, gpstiles, and gpstiles with the points in the order of time as well](docs/images/race.svg)

| | New York's taxis: on disk | a city, one hour | Ships: on disk | a city, one hour |
|---|---:|---:|---:|---:|
| ClickHouse, the fastest table for this | 3.0 GB | 2.35 / 2.89 ms | 5.6 GB | 3.47 / 4.52 ms |
| ClickHouse, sorted by time and by place | 5.5 GB | 2.37 / 4.42 ms | 8.5 GB | 4.14 / 7.90 ms |
| `gpstiles` | 3.2 GB | 20.05 / 33.30 ms | 5.2 GB | 3.97 / 6.59 ms |
| `gpstiles --by-time` | 5.9 GB | 0.49 / 0.69 ms | 12.1 GB | 0.75 / 1.51 ms |

*Half of the answers / 95 of 100 took less than this.*

- **With `--by-time`** gpstiles is faster than each of these tables at every kind of question. Each was asked once, after 20 others, on a server that had just started with nothing of the data in memory. Half of its answers come 1.2 to 6.0 times as fast as ClickHouse's on New York's taxis and 1.2 to 4.6 times on the ships; at the 95th percentile it is 1.2 to 5.0 and 1.1 to 4.4 times. (The smallest of these leads, 5 %, is less than the difference between our own two runs: count it as a draw.)
- **With an empty page cache** before each question (20 of each kind) it is faster, too, but for one: of the counts in a part of New York within an hour, 19 of 20 took ClickHouse's best table at most 8.93 ms, and gpstiles 18.58 and 9.38 ms in its two runs.
- **It costs disk.** The file has every point twice, by place and by time: in New York 5.94 GB, where ClickHouse's tables have 3.00 to 4.19 with one order and 5.53 with both; on the ships 12.11 GB, against 4.61 to 9.40 with one order and 8.47 to 10.76 with both. We had set out to need no more than ClickHouse, and missed that, so it is an option of `build`.
- **Without it** gpstiles is slower than ClickHouse on New York's taxis: half of the answers take 1.4 to 8.5 times as long, and at the 95th percentile it is 2.5 to 11.5 times. On the ships it is faster for four of the six kinds of question at the median and for three at the 95th percentile. It needs 3.18 and 5.24 GB; ClickHouse's smallest table that raced has 3.00 and 4.61.
- **Memory** of their own, without the files' pages that Linux keeps: 132 to 179 MiB for gpstiles' server, 804 to 940 for ClickHouse's.
- **The machine,** an Apple M3 Max with Docker Desktop, wasn't quiet: other programs used half of its processors and more, for both sides. ClickHouse uses up to four for one question and gpstiles one, so it may have lost more by that: on another day an older, larger table of ClickHouse's counted a city within an hour in 2.21 / 2.73 ms, where the best one here took 2.35 / 2.89 ms.

Every table we tried, and how both sides were run: [`bench/README.md`](bench/README.md#a-fair-race-against-clickhouse-step-47).

### Many clients at the same time

Questions like these from 8, 64 and 200 clients at once. Each has a connection of its own and asks again as soon as it has its answer. Each server has 4 processors and 4 GiB, and ClickHouse ran with its best table and three settings: here is the best of them for each number of clients. *Right answers a second · the time that half / 95 of 100 of them took at most:*

| | 8 clients | 64 clients | 200 clients |
|---|---:|---:|---:|
| New York's taxis: ClickHouse | 691 · 9.03 / 34.1 ms | 767 · 83.7 / 191 ms | 738 · 242 / 596 ms |
| New York's taxis: `gpstiles` | 182 · 43.9 / 67.5 ms | 171 · 388 / 428 ms | 170 · 1,226 / 1,294 ms |
| New York's taxis: `gpstiles --by-time` | 2,253 · 3.25 / 7.12 ms | 2,159 · 28.8 / 36.2 ms | 2,137 · 90.9 / 101 ms |
| Ships: ClickHouse | 552 · 11.3 / 34.6 ms | 510 · 97.4 / 324 ms | 506 · 317 / 968 ms |
| Ships: `gpstiles` | 992 · 6.91 / 16 ms | 844 · 61 / 128 ms | 858 · 190 / 386 ms |

Nobody is turned away: up to 768 questions that count points wait for their turn, and one that takes longer than 2 ms leaves a thread to the quick ones. How it was measured, and what the server still does badly: [step 52](docs/steps/step-52.md#against-clickhouse).

### Against PostGIS

The same kinds of question, with the points by place only. On the 1.2 billion ship positions half of 600 answers took `gpstiles` less than 5.79 ms and PostGIS 546 ms; 95 of 100 took less than 17.87 ms and 5.7 s. The file has 5.24 GB. PostGIS' table has 200 GB with its three indexes: GiST on the place, a B-tree on time and place, BRIN on the time. PostGIS came closest at a part of the city within an hour in New York: 35 against 12 ms (half of the answers).

That table has one row for each point, and PostgreSQL can do better. On T-Drive's 10 million points, the smallest of the three datasets, a table that holds up to 241 neighbors within six hours in each row, as arrays, has since answered 5 to 25 times as fast as this one (half of the answers), with one processor instead of four and in an eighteenth of the space. It hasn't been tried on the two large ones yet.

<details><summary>All numbers of this older benchmark. Its ClickHouse tables had no codecs and stored a number that no question needs: for ClickHouse, look at the race above</summary>

600 boxes a dataset, frozen beforehand, each server in Docker with 4 GiB of memory, no swap and 4 processors. Every count was checked against the raw data.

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

Builds within 4 GiB, each kind of question, answers with an empty cache and how to repeat it: [`bench/README.md`](bench/README.md).

</details>

### Compared with tools you may know

| Tool | Best when you need | How `gpstiles` differs |
|---|---|---|
| DuckDB on your own files | Any SQL over all columns, with nothing to build first | You build a file once (about 2.5 minutes for New York's 668 million points), and then a count reads only what it needs. All points in New York's 260 zones take 7 s from that file, in DuckDB 5 minutes from the points in memory; single boxes we haven't raced. [DuckDB reads the file, too](#ask-in-sql-or-python) |
| [ClickHouse / adsb.exposed](https://github.com/ClickHouse/adsb.exposed) | Arbitrary SQL over any number of columns, joins, streaming inserts | No database: one program of `≤ 512 KiB`, one file per dataset, about a fifth of the memory. Boxes in a window of time are faster if the file has its points by time, too, which takes more disk ([the race](#benchmarks)). Map tiles of all time come from a pyramid, without a scan |
| PostGIS | Transactional CRUD, polygons/lines, spatial joins, CRS reprojection | The one join that it does, points in your zones, is counted once and then answered in milliseconds. Strictly read-only Web Mercator points + optional time and up to 8 values; without values `29×–38×` less disk than PostGIS with a row for each point and three indexes, and faster at each of six kinds of question on three datasets ([numbers](#against-postgis)) |

<details><summary>Compared with tools that only make maps: datamaps, tippecanoe, PMTiles, datashader</summary>

| Tool | Best when you need | How `gpstiles` differs |
|---|---|---|
| [datamaps](https://github.com/e-n-f/datamaps) (Erica Fischer) | Minimalist CLI dot-density PNGs over an `mmap`-ed Z-order file | Builds on the same sorted Z-order idea; adds compressed `pread()` `.gpt2` with per-block CRC-32, exact box/hover counts, Wavelet-Matrix time filtering & histograms, streamed CSV export, GPX/quoted-CSV import, and an embedded Leaflet UI |
| tippecanoe | Pre-built vector tiles with per-feature attributes (often dropping points at low zooms) | Draws every point on demand from sorted Z-order slices + sparse dense-tile pyramids with no point dropping |
| [PMTiles](https://github.com/protomaps/PMTiles) | Ready-made tiles of any kind, straight from object storage | The [same way of hosting](#put-the-map-on-any-web-server), but the file holds the points, not pictures or shapes made of them: every time window, count, histogram and export is computed from them in the browser, exactly |
| datashader | Arbitrary Python/Dask/Numba rasterization pipelines | Same aggregate-every-point heat map as a `≤ 512 KiB` standalone C server |

</details>

## Running it for others

- **No login and no HTTPS:** the server only reads, and listens on `127.0.0.1` unless you say otherwise. Whoever reaches its port can read every point, every name and every track. For others, put a proxy in front that has both, and tell `serve` its name with `--allow-host maps.example.org`: other names get a 403. `--cors` lets pages of other hosts read the answers, and `--public-cache` lets caches keep them, so use these two only if you need them ([SECURITY.md](SECURITY.md)).
- **One other host:** the map's background comes from OpenStreetMap's tile server. Each visitor's browser asks it, so it sees which area is looked at, and [its rules](https://operations.osmfoundation.org/policies/tiles/) hold. `serve --basemap https://HOST/{z}/{x}/{y}.png` takes your own tiles. With `--basemap none`, or without internet, the map has a dark background, and with `none` the page asks no other host for anything.
- **One server** has up to 32 datasets, 1,024 connections at the same time, and 1,000,000 rows in one export over HTTP (65,536 in a polygon). `gpstiles export` has no such limit.
- **Memory:** who sets a limit leaves room for `--cache-mib` (64), for up to 512 MiB of answers that clients haven't read yet, and for what the questions need that are answered at the same time (mostly less than 50 MB each, but up to about 150 for one that counts different names in a file without tracks). Fewer `--workers` need less. Without `--workers` their number follows a container's `cpu.max`, but no other limit of processors.
- **Docker:** [`Dockerfile`](Dockerfile) makes a small image (`debian:bookworm-slim`, `tini`, `zlib1g`) in which the program isn't root. **Linux with systemd:** a unit with few rights is in [`packaging/gpstiles.service`](packaging/gpstiles.service). **macOS with launchd:** `make deploy`, `make status`, `make rollback`, `make undeploy` (the files' paths are in `~/.local/gpstiles/datasets.conf`). `/healthz` and `/metrics` tell how it is.

<details><summary>Known limits</summary>

- **Time steps (`.gpt2`):** the time index has ≤ 65,536 steps (`--time-step`, e.g. 1 s for spans ≤ 18.2 h, 300 s for 5-month AIS, 1,800 s for 2-year NYC). Unless the file was built with `--seconds` or `--tracks`, a point counts as if it were at the beginning of its step. The bins of the page's histogram, points in zones and the handles of the page's time line always go by steps.
- **Near the poles and at (0, 0):** the map ends at 85.0511° north and south, and `import` skips points beyond it as out of range (565 of the USGS's 4.8 million earthquakes). Exactly `(0, 0)` is skipped, because it mostly means "no fix". A point with only 0° latitude or only 0° longitude is kept.
- **The 180th meridian:** a box has west ≤ east, and a polygon is at most 180° wide. Across the meridian, ask for both sides. The page does that by itself, and zones can cross it.
- **Single-line CSV only:** embedded commas and escaped `""` inside quoted fields are parsed, and text after a quoted word belongs to the field (`"LANDON" LOBSTAH`; with `--polyline` such a row is malformed); multiline fields spanning a raw `\n` inside quotes, and rows where it isn't clear which comma ends a field, are counted as malformed.
- **Tracks:** a file has them for one category, with up to 1,048,575 names. All names of a file together can take 16 MiB, so a million of them just under 15 bytes each. The tracks take about as much room again as the points with all their values.
- **IPv4 only:** `serve` doesn't listen on IPv6 addresses.
- **Cold benchmarks:** those in Docker on macOS empty the page cache of Linux (`0.0%` resident via `mincore()`), but macOS can still have `Docker.raw` in its own. They haven't been run on a Linux machine with a disk of its own yet.
- **The first format, `.gpt`** (no times, no values), is still served. It is memory-mapped and has no checksums: don't overwrite a file that is being served. Use `.gpt2` for all new data.

</details>

## How it works

![How gpstiles works: quoted CSV/GPX import, radix + external merge build, verify, and pread + CLOCK cache HTTP/1.1 serve](docs/images/how-it-works.svg)

1. **`import`** converts `(lon, lat[, time[, values]])` into 64-bit Web-Mercator Morton (Z-order) codes plus optional UTC timestamps and up to 8 values; bad rows are counted by reason and skipped (or rejected atomically with `--strict`).
2. **`build`** runs a parallel radix + external merge sort within `--mem`, writing a single CRC-32-protected `.gpt2` file: `FOR-64` delta-compressed superblocks, a sparse dense-tile pyramid, and, if the points have them, a ≤ 16-bit Wavelet-Matrix time index and their values with prepared sums. If you want, also their exact seconds (`--seconds`), and the points once more in the order of time (`--by-time`) or ship by ship (`--tracks`).
3. **`serve`** reads `.gpt2` strictly via `pread()` + a sharded CLOCK checked-data cache (zero `mmap` thrashing), answering over a non-blocking HTTP/1.1 keep-alive `poll()` reactor with inline `ETag`/`304`, `/healthz`, Prometheus `/metrics`, a worker for each processor and a few more (in a container as many as suit its `cpu.max`), of which [long answers leave some to the others](docs/DESIGN.md#74-many-questions-at-once-step-52), and 4 isolated streaming CSV export workers.

### Inside `.gpt2`: Morton Z-order + Wavelet Matrix

Number map squares in a "Z" pattern: two bits per zoom pick a quarter, so **every point inside any tile at any zoom sits in one contiguous slice of the sorted file**. On top of that single spatial order, an embedded cache-line-aligned Wavelet Matrix answers `[t0, t1]` time counts and `/histogram` in `O(log B)` hardware `popcnt` ranks without scanning non-matching points.

![The Z-order trick: every tile's squares share leading bits so each tile is one contiguous slice](docs/images/zorder-trick.png)

![Inside a .gpt2 file: the points by place in FOR-64 superblocks, a sparse pyramid, the directory, an optional copy of the points by time, and a Wavelet Matrix with the times; below, how a question with a time window is answered](docs/images/gpt2-architecture.svg)

**Start reading the C code at:**
- [`geo_code()` in `src/geo.c`](src/geo.c#L74) — 64-bit Morton Z-order bit interleaving
- [`gpt2_tile_counts()` in `src/gpt2.c`](src/gpt2.c#L4027) — `.gpt2` sparse-pyramid + superblock tile renderer
- [`count_cell()` in `src/render.c`](src/render.c#L26) — 30-line implicit quadtree subdivision (v1 `.gpt` engine)
- [`for64_encode_super()` in `src/for64.c`](src/for64.c#L116) — superblocked Frame-of-Reference delta compression
- [`wm_range_count_many()` in `src/wm.c`](src/wm.c#L2786) — level-synchronous empty-dropping Wavelet-Matrix time engine
- [`server_run()` in `src/server.c`](src/server.c#L2633) — non-blocking HTTP/1.1 keep-alive `poll()` reactor + isolated worker pools

### How it is checked

[Each step's report](docs/steps/README.md) has the real output, what reviewers found, and what isn't verified.

- **Right answers** are those of PostGIS, DuckDB, NumPy or `awk` on the raw data, never the program's own. In each step bugs are planted on purpose, and a test has to find them ([how](docs/TESTING.md)).
- **Damaged files and hostile requests:** every push is tested under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer, with reads, writes and allocations failing one at a time, and 9 fuzz targets run. [SECURITY.md](SECURITY.md) says what is defended, and how to report a hole.
- **To run it yourself:** `make check`, `make sanitize` (ASan + UBSan), `make tsan` (ThreadSanitizer), `make release-test` (the archive for download, with a program of at most 512 KiB), `make check-data` (real datasets against `awk`, Python and DuckDB).

More to read: how it is built and why in [`docs/DESIGN.md`](docs/DESIGN.md), how it is tested in [`docs/TESTING.md`](docs/TESTING.md), all measurements in [`bench/README.md`](bench/README.md).

## Real-world gallery

![Interactive time scrubbing over 1.2 billion timed NOAA AIS ship positions in one .gpt2 file of 5.24 GB: Lake Superior shipping stops in mid-January and resumes in late March](docs/images/readme-ais-scrub.gif)
<sub><b>Above: scrubbing a 14-day window</b> over the five months of ship positions.</sub>

![2.68 billion GPS points from OpenStreetMap's public traces in osm-gps.gpt2 at zoom 2](docs/images/readme-world-gps.jpg)
<sub><b>OpenStreetMap public GPS traces (2013):</b> <code>2,675,901,374</code> points in one <code>8.67 GiB</code> <code>.gpt2</code> file (<code>3.5 B/pt</code>, serving out-of-RAM in a 2 GiB cap at <code>2.51 ms</code> warm p50).</sub>

<table>
<tr>
<td width="50%"><img src="docs/images/readme-ships.jpg" alt="NOAA AIS ship positions in the Gulf of Mexico"><br><sub><b>Ships:</b> 1.2 billion NOAA AIS positions, Jan–May 2023</sub></td>
<td width="50%"><img src="docs/images/readme-flights.jpg" alt="OpenSky aircraft positions over US and Europe"><br><sub><b>Flights:</b> 57 million OpenSky aircraft positions (1 day)</sub></td>
</tr>
<tr>
<td width="50%"><img src="docs/images/readme-earthquakes.jpg" alt="4.8 million USGS earthquakes since 1900"><br><sub><b>Earthquakes:</b> 4.8 million USGS events since 1900</sub></td>
<td width="50%"><img src="docs/images/readme-nyc.jpg" alt="668 million NYC taxi pickups and dropoffs at zoom 12"><br><sub><b>Taxis:</b> 668 million NYC pickups &amp; dropoffs, 2009–2010</sub></td>
</tr>
</table>

---

## Reference

<details>
<summary><b>CLI commands &amp; HTTP API</b></summary>

**Commands:** `gpstiles <command> --help` lists the options of each, and [DESIGN.md](docs/DESIGN.md#91-commands) says more about them: `demo`, `import`, `build`, `manifest`, `merge`, `zones`, `verify`, `serve`, `count`, `export`, `info`, `render`, `bench`, `where`.

### HTTP endpoints

| Request | Returns |
|---|---|
| `GET /` | Embedded map-first Leaflet 1.9.4 analytics UI, painted in the browser from exact numbers (points under the mouse, points in view and other colors need no request): who was here and the tracks of up to four of them, auto-discovered hotspot rings, wide bottom timeline dock with Peak Finder, Blue/Red Time Diff compare mode, boxes and polygons drawn on the map (exact count, density, histogram, export and a link that brings them back), Area A vs B comparison, opacity & cursor tooltip, CSV export, and toggleable Engine Inspector |
| `GET /healthz` | `200 {"status":"ok","datasets":N}`, or `503` immediately if any dataset is corrupt or mutated on disk |
| `GET /metrics` | Prometheus text exposition (request counts, latency histograms, inline 304s, cache & queue gauges, process RSS, build info); `gpstiles help metrics` lists them |
| `GET /api/datasets` &amp; `/api/datasets/{id}` | Dataset metadata: bounds, start view, `max_pixel`, `format`, its version `v`, `.gpt2` `storage` stats, optional `time` span, and the `columns` of values if the points have any |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=&t1=[&t0b=&t1b=]&where=&max=&v=]` | 256×256 heat-map PNG (`X-Points`, reactor-inline `304`, `?v=` immutable), or exact diverging Blue/Red `B − A` diff PNG with `&t0b=&t1b=` (`t0/t1` = A, `t0b/t1b` = B; `X-Points`, `X-Points-A/B`, worker-side `304`, `?v=` immutable) |
| `GET /tiles/{id}/{z}/{x}/{y}.counts[?t0=&t1=&where=&of=&v=]` | The same tile as 65,536 exact numbers, about as many bytes as the PNG ([format](docs/FORMAT.md)): what the page paints from. `examples/gpstiles-counts.js` reads it for MapLibre and deck.gl. With `of=speed` it has each pixel's sum, too, with `of=ship` its number of different ships; the example doesn't read these |
| `GET /api/datasets/{id}/count?(bbox=w,s,e,n\|poly=lon0,lat0,...)[&t0=&t1=][&where=TEXT][&snapshot=V]` | Exact JSON point count inside `bbox` or a simple non-self-intersecting polygon (`3..64` vertices, implicit closure, sides straight on the Web Mercator map, points on a side or corner included, `<= 3,199` decoded bytes, HTTP `422` work budgets) and optional closed time interval (`Server-Timing`) |
| `GET /api/datasets/{id}/histogram?(bbox=w,s,e,n\|poly=lon0,lat0,...)&bins=64\|128\|256[&snapshot=V]` | Wavelet-Matrix time distribution (`Σ counts == /count`, `Server-Timing`) |
| `GET /api/datasets/{id}/values?[of=COLUMN][&by=CATEGORY[&limit=N]\|&every=SECONDS][&where=TEXT][&bbox=w,s,e,n\|&poly=lon0,lat0,...][&t0=&t1=][&format=json\|csv][&snapshot=V]` | What the points' values add up to: `points, with_value, sum, avg, least, most`, once, for each name (with `limit=10` for the ten names with the most points, or with `of=` the most that have a value there, and besides them for the points without a name) or for each span of time. With `of=ship`, a column of names: `different`, how many different ones |
| `GET /api/datasets/{id}/hotspots[?bbox=w,s,e,n][&t0=&t1=][&t0b=&t1b=][&k=1..8][&v=]` | Spatially separated top-K clusters (or surges & drops in diff mode) with exact boundary clipping inside `bbox` (`Server-Timing`, `ETag`, `?v=` immutable) |
| `GET /api/datasets/{id}/zonal?zones=SET[&t0=&t1=][&every=SECONDS][&zone=ID][&format=json\|csv\|gpzone][&snapshot=V][&zv=ZV]` | Points in each zone of a set, for one window or for each `every` seconds of it, with the points in any zone and in several. `format=gpzone` gives the shapes. Without `zones=`: the sets there are |
| `GET /api/datasets/{id}/export.csv?(bbox=w,s,e,n\|poly=lon0,lat0,...)[&limit=N][&t0=&t1=][&where=TEXT][&include_time=1][&include_values=1][&order=track[&every=SECONDS]][&snapshot=V]` | Streamed CSV (`lon,lat`, with `&include_time=1` also `time_utc`, and with `&include_values=1` the points' values; headers `X-Total-Points`: how many points there are, `X-Rows`; at most `1,000,000` rows, also with `order=track`; a polygon can have up to `65,536` rows, without `order=track`, and one that is too much is refused before the first of them). `order=track`: name by name, each one's in the order of time, everywhere if no place is given |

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
| [T-Drive](https://www.microsoft.com/en-us/research/publication/t-drive-trajectory-data-sample/) Beijing taxis | 10.1 M | 84 MB | `gpstiles import --time-col 2 --lon-col 3 --lat-col 4 -o tdrive.pts *.txt` |
| [GeoLife](https://www.microsoft.com/en-us/download/details.aspx?id=52367) GPS traces | 24.9 M | 313 MB | `gpstiles import --lat-col 1 --lon-col 2 --skip 6 -o geolife.pts */Trajectory/*.plt` |
| [USGS earthquakes](https://earthquake.usgs.gov/fdsnws/event/1/) (1900–2026) | 4.8 M | 874 MB | `tools/fetch-usgs.py` → `gpstiles import --lon-col longitude --lat-col latitude --time-col time -o usgs.pts usgs-*.csv` |
| [Porto taxis](https://archive.ics.uci.edu/dataset/339/taxi+service+trajectory+prediction+challenge+ecml+pkdd+2015) | 83 M | 534 MB | `gpstiles import --polyline 9 --skip 1 -o porto.pts train.csv` |
| [OpenSky aircraft](https://opensky-network.org/data/scientific) (1 day) | 57 M | 3.9 GB | `tools/fetch-opensky.py` → `tar -xOf ... \| gunzip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1 -o HH.pts /dev/stdin` |
| [NYC yellow taxis](https://www.nyc.gov/site/tlc/about/tlc-trip-record-data.page) (2009–2010) | 668 M | 11 GB | `python3 tools/nyc-taxi.py --with-time *.parquet \| gpstiles import --lon-col 1 --lat-col 2 --time-col 3 --skip 1 -o nyc.pts /dev/stdin` (needs `pip install duckdb`), then `gpstiles build --time-step 1800 -o nyc.gpt2 nyc.pts` |
| [NOAA AIS ships](https://hub.marinecadastre.gov/pages/vesseltraffic) (Jan–May 2023) | 1.2 B | 47.6 GB | `tools/fetch-ais.sh ais 2023-01-01 2023-05-31`, then `for z in ais/*.zip; do unzip -p "$z" \| gpstiles import --time-col 2 --lat-col 3 --lon-col 4 --skip 1 -o "${z%.zip}.pts" /dev/stdin; done` and `gpstiles build -o ais.gpt2 ais/*.pts` |
| [OpenStreetMap GPS traces](https://planet.openstreetmap.org/gps/) (2013) | 2.68 B | 22 GB | `xz -dc gpx-planet-2013-04-09.tar.xz \| tar -xOf - \| gpstiles import --gpx -o osm.pts /dev/stdin` |
| [GBIF](https://www.gbif.org/) species sightings (2024, free account) | 287 M | 35 GB | `tools/fetch-gbif.py` → `unzip -p KEY.zip \| gpstiles import --delim tab --lon-col decimalLongitude --lat-col decimalLatitude -o gbif.pts /dev/stdin` |

</details>

## Licenses

[gpstiles](LICENSE) (MIT) · Embedded [Leaflet 1.9.4](www/leaflet/LICENSE) (BSD 2-Clause) · Base map tiles © OpenStreetMap contributors.

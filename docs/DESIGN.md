# gps-tile-server: Design

> **Reading guide.** How it works: §3 (system), §5 (key ideas in pictures), §7 (request flows), §9 (commands, API, file format). The project's record: §12 (the build plan, step by step) and §13 (measured facts). Each step's report: [steps/](steps/README.md).

## What we are building

- **In:** a large set of GPS points (longitude, latitude), from millions to billions of them
- **Out:** a web map that zooms from the whole world down to street level. A heat map shows where the points are dense or sparse
- **You can also:** draw a box to get the exact count inside it, export those points as CSV, or get the same data from an API
- **How:** one preparation step turns the dataset into one sorted file. One small C program then draws map tiles from that file when they are asked for. There is no database and nothing is drawn ahead of time
- **For:** analysts, planners and researchers who have big location datasets
- **First test:** 10 million Beijing taxi GPS points (T-Drive). Roads and hotspots appear, and you can count the points around a place such as the airport

| | |
|---|---|
| **What** | Turns millions to billions of GPS points into an interactive web map, served from **one file per dataset + one small C program**. One server can serve several datasets |
| **Program** | `gpstiles` (commands: `import`, `build`, `serve`) |
| **Language** | C11 + zlib. Map page: HTML/JS + Leaflet 1.9.4, compiled into the program |
| **Runs on** | macOS · Linux for the program and `make check` / `make sanitize` / `make tsan` (Linux x86-64 gcc/clang, Linux arm64 clang, macOS arm64 clang on every push: `.github/workflows/linux.yml`); the deploy, data and validation scripts use macOS tools |
| **Datasets tested** | 10, from 4.5 million to 2.7 billion points (README) |
| **Status** | Steps 0a–38 and 40–51 are built. Each step's report: `docs/steps/` |

---

## 1. The end product

![The map page: T-Drive's 10,064,891 points in Beijing at zoom 11, a box drawn at the airport with its exact count and CSV export](images/stage-1-page.jpg)

*The real page: T-Drive at zoom 11, a box at Capital Airport.*

| Part of the page | What it shows |
|---|---|
| Map (center) | Base map + heat-map tiles. Bright = many GPS points |
| Top left | Dataset name, point count, and a dataset switch listing every `.gpt` the server was started with |
| Right: Layers | Heat tiles · base map · tile borders on/off |
| Right: Points per pixel | Color legend (log scale) |
| Right: In view | Zoom, ground size of one pixel, points and tiles on screen |
| Right: Tile requests | Tiles the browser asked the server for |
| Hover | Points in the pixel under the cursor. The page has that number already: it paints the tiles from numbers (§9.8) |
| Right: Colors | Four color scales, and two sliders: how many points it takes to be shown, and how many for the brightest color |
| Right: Box | Draw a box → exact count → export CSV |

---

## 2. Who uses it and what they do

| User | Does | Gets |
|---|---|---|
| Analyst / planner | Opens the map, pans, zooms | Where points are dense or missing |
| Analyst | Draws a box | Exact count in that area; compare areas |
| Analyst | Clicks "Export CSV" | `lon,lat` rows for Excel / Python / GIS |
| Script / program | Calls the API | Same counts and exports as JSON / CSV |
| Developer | Runs `import` + `build` once per dataset | One `.gpt` file ready to serve |

---

## 3. System at a glance

![How gpstiles works: import turns each point into a code, build sorts the codes into one .gpt file, serve reads tiles from it for the browser and scripts](images/how-it-works.svg)

| From | To | What moves | When |
|---|---|---|---|
| Dataset files | `gpstiles import` | Text rows (lon, lat) | Once per dataset |
| `gpstiles import` | `.pts` file | Each point's code (8 bytes), with its time and its values if it has any, unsorted, with bad rows dropped | Once per dataset |
| `.pts` file | `gpstiles build` | The same | Once per dataset |
| `gpstiles build` | `.gpt` file | Header + codes sorted in Z order (external merge sort, §5.3) | Once per dataset |
| `.gpt` files (one per dataset) | `gpstiles serve` | Each one memory-mapped, read-only. The server never writes them | Mapped at startup · the parts a request touches are read then |
| `www/` (page, Leaflet 1.9.4) | `gpstiles serve` | Compiled into the program (`tools/embed.sh`); served at `/`, `/app.js`, `/unpack.js`, `/app.css`, `/leaflet/…` | Built in |
| Browser → server | | Asks for the page, tiles, a count or an export | Per user action |
| Server → browser | | HTML, tiles as numbers (the page) or as PNG (other programs), JSON counts, CSV | Per request |
| Scripts ↔ server | | Same API without the map: JSON and CSV | Per call |
| OpenStreetMap tile servers | Browser | Road and label images under our heat tiles | Per pan/zoom |

---

## 4. Data flow (T-Drive numbers)

![Flowchart](diagrams/DESIGN-d1-75eec008.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  A["8,911 text files<br/>447 MB<br/>10,088,351 rows"] -->|"import:<br/>skip 23,357 at 0,0<br/>skip 103 out of range"| B["tdrive.pts<br/>10,064,891 points<br/>~80 MB, unsorted"]
  B -->|"build:<br/>external merge sort<br/>in Z order"| C["tdrive.gpt<br/>256-byte header<br/>+ ~80 MB sorted points"]
  C -->|"serve:<br/>per request"| D["a tile: 256×256 numbers,<br/>or its picture (PNG)<br/>or a count<br/>or CSV rows"]
```

</details>

| Stage of data | Format | Size rule |
|---|---|---|
| Raw dataset | Text (CSV/TSV/GPX) | Varies |
| `.pts` | Unsorted points: Z-order codes, and with them the times and the values, if there are any (§9.3) | 8, 16 or 24 bytes × points |
| `.gpt` | 256-byte header + sorted 8-byte codes | 8 bytes × points + 256 |
| Tile | 256 × 256 numbers of points, compressed (`.counts`, [FORMAT.md](FORMAT.md) section 5) · or PNG, 256 × 256 indexed (`PLTE`+`tRNS`, RGBA fallback > 255 colors) | Small (mostly empty pixels compress well), about the same for both |

---

## 5. Key ideas in pictures

### 5.1 Tiles: how the map is cut up

![Tile pyramid: zoom 0 has 1 tile, zoom 1 has 4, zoom 2 has 16](images/tile-pyramid.png)

- Address of a tile: `zoom/x/y`
- Tiles at zoom z: `4^z`
- Zoom range: 0 (whole world) to 24 (a few cm per pixel)
- Same numbering as OpenStreetMap, so our tiles line up with any standard base map

### 5.2 The trick: Z order makes every tile one slice

![Z-order: squares numbered in Z order; the sorted file cut into 1, 4 and 16 slices at zoom 0, 1 and 2](images/zorder-trick.png)

- Each point → one 64-bit **Z-order code** (x bits and y bits interleaved)
- The code in binary is the path: 2 bits per zoom level, each pair picks a quarter
- Sort all codes once → every tile at every zoom is one continuous slice (slices inside slices)

![Binary search: two searches find where tile B starts (25) and ends (42) in the sorted file](images/binary-search.png)

- Find a tile = 2 binary searches: first code ≥ tile start, first code ≥ next tile's start
- Each look halves the range: 10 million points ≈ 24 looks, 1 billion ≈ 30

### 5.3 Sorting: external merge sort

![External merge sort: read RAM-sized chunks, sort each in memory, write sorted runs, merge the runs into the .gpt](images/external-sort.png)

| Rule | Value |
|---|---|
| Why | One code path for any size: T-Drive's 80 MB in 1 run, OpenStreetMap's 21 GB in 20 runs, with the default 1 GiB |
| Memory | `--mem` (default 1 GiB, minimum 1 MiB) sizes the sort buffer: `--mem / 8` points per chunk, with times `/ 16`, with values `/ 24`. On top of it, small extras: 2 histograms (1 MiB), and for `.gpt2` the compact superblock directory (~20 B per 4,096 points) and streaming pyramid buffers (~0.75 MiB). The merge reads each run through 4 to 64 KiB, and the sort buffer is given back before it. Never the whole file |
| Sort inside a chunk | Parallel in-place adaptive radix sort (`src/radix.c`, American Flag Sort with constant-byte skip and heavy-bucket peeling; 0 bytes of O(n) temp array, up to 8 threads, deterministic across thread counts) |
| Run files | Temp files in `--tmp` (default: next to the output). Deleted at the end, even on error |
| Merge | One pass, with a min-heap over the run fronts. More than 256 runs → stop with a clear message (raise `--mem`) |
| Disk needed | About 2 × the `.pts` size while building (runs + output) |
| Header stats | Counted while merging: densest pixel per zoom from runs of equal pixel prefixes. View box from a 65,536-bucket histogram of x and of y (~600 m precision, which is enough for the opening view) |
| Test trick | A tiny `--mem` forces many runs on small data. The output must equal a plain in-memory sort |

### 5.4 The tile file

![Tile file layout: 256-byte header followed by sorted 8-byte points](images/tile-file-layout.png)

### 5.5 Drawing a tile

![Count points per pixel, then color each pixel on a log scale](images/pixel-to-color.png)

- Color scale fixed per zoom level (stored in the header) → same density = same color on every tile
- Counting: a pixel is itself a slice of the sorted file, and so is every square of pixels. A dense square is cut into its 4 quarters by binary search, down to single pixels, whose count is their slice's length; a sparse one (at most 4 points a pixel) is walked point by point. So a tile's time grows with the pixels its points fill, not with the points: Porto's zoom-0 tile (83 million points in a few pixels) takes 0.6 ms, not 164 ms; a tile with every one of its 65,536 pixels dense, the worst case, about 20 ms (22 ms measured for 40 million evenly spread points, against 81 ms point by point). The pictures are the same as point by point
- Empty pixel = transparent
- The map page gets the numbers and does the coloring itself, by the same rule (§9.8). The server colors only the PNG tiles
- A color exactly between two shades goes up, on every processor (`RENDER_HALF_UP`, step 46). Before, a few went down because of the last bit of a logarithm, and not the same ones on every processor. What remains: about one pair of numbers in 10¹² lies so close to the border of this rule that two processors can still differ by one shade (found with 390,074,949,612,031 points in a pixel, of at most 2⁵⁰). The numbers themselves are the same everywhere
- PNG encoding (step 22): 8-bit indexed palette (`PLTE` + 1-byte `tRNS=[0]` for transparent index 0, raster-order palette, per-thread 1,024-entry 64-bit count memo directly caching `render_color` plus reusable zlib `deflateReset` stream) when a tile has ≤ 255 distinct non-empty colors; automatic 32-bit RGBA (`color_type=6`) fallback above 255 distinct non-empty colors. Decoded RGBA pixels are bit-identical to `render_color()` on both paths

### 5.6 Counting an area

![Area count: squares fully inside the box are counted by slice length; an edge square with over 64 points is cut into quarters, a smaller one checked point by point](images/area-count.png)

- Squares fully inside the box add their slice length. An edge square with more than 64 points is cut into its 4 quarters and tried again; a smaller one is checked point by point
- Same sorted file, same binary search as tiles
- Export = same box logic, streaming the points out as CSV

### 5.7 The same points once more, in the order of time (step 47)

`gpstiles build --by-time` keeps every point twice: sorted by place, as always, and sorted by time step, within a step by place. The file gets about twice as large, so it is an option.

![Two rows of blocks with the same 256 points. Sorted by place, a box with one hour needs 22 blocks. Sorted by hour, it needs 4](images/two-orders.svg)

| Question | Sorted by place | Sorted by time |
|---|---|---|
| A city box, one hour | The box's edge cuts hundreds of blocks. Each has to be unpacked and asked for the times of its points, and hardly one of them is from this hour | The hour is one piece of the file, and within each step the box's points lie together |
| A city box, half a year | Most blocks lie in the box as a whole: the time index counts them without looking at a point | Half of all points would have to be looked at |

So the program compares both for every count and takes the one that it expects to be faster. The tables that it keeps in memory tell enough, nothing is read for this (for a question about values it estimates in another way, and may look at some blocks first: §5.11):

| | What it expects |
|---|---|
| By time | 60 ns for each time step, 3 ns for each block that lies between the first and the last key of the box or tile, 700 ns for each one that has to be read (for a box only those that its edge cuts), 110 ns for each 64 points of a full block, or of the step's points if they don't fill one. It looks at up to 16 steps. Half of them are those of 8 blocks, at places among the window's blocks that no day or week repeats: so thousands of empty steps, which one wrong date can make, don't hide the full ones. The other half are chosen by the clock: so a few large steps don't hide many small ones. Each counts by how likely it was to be chosen |
| By place, a box | 8 µs for each block that its edge cuts |
| By place, a tile | in the pyramid 100 µs, 15 ns for each byte of its pixels, 300 ns for each piece of the time index that they need; otherwise 50 µs, and 10 ns for each point |

These numbers come from 1,800 boxes and 1,200 tiles of three datasets, timed both ways; `tests/validate/step-47.sh` times them again ([step 47](steps/step-47.md)). It guesses wrong most for New York's map tiles of a week, which take a fifth longer in sum than with the faster way for each tile. A wrong guess costs time and not a point, because both orders hold the same points: `gpstiles verify` compares them, by a 64-bit number for each time step that is made of all its points. The tests and the fuzzing ask each question both ways.

It serves counts in boxes and tiles within a window of time, also in the segments of a `.gpsm`, in the C library, Python and DuckDB, and questions about values (§5.11), also in polygons. Counts in polygons without conditions, histograms, exported rows (but for their number), and files on a web server (§9.7) use the points by place.

To write them, `build` and `merge` go through the points by place once for each part of the time that fits into `--mem`, and at most about 512 times, for values as often once more. So they take at least 32 KiB for each million points, whatever `--mem` says.

### 5.8 Reading ahead (step 47)

A question about an area reads up to some thousand small pieces of the file, and it knows most of them before it reads the first. If they aren't in memory, one after the other takes as many times the disk's delay. So the program tells the system what it is going to read, and the disk fetches it side by side.

![1,851 reads as bars over time. One after the other they fill the row and go on far beyond it. Said at once they take 18 waits](images/reading-ahead.svg)

| | |
|---|---|
| **When** | A read took longer than it can from memory: 40 µs, and half a nanosecond for each byte. If all is in memory, nothing is said, and a question pays for two looks at the clock with each read. What is in the program's own cache isn't read at all |
| **How** | `posix_fadvise(POSIX_FADV_WILLNEED)` on Linux, `fcntl(F_RDADVISE)` on macOS. Pieces with less than 16 KiB between them go together. The reads themselves are the same `pread()` calls as before |
| **What** | The blocks that a box's edge cuts · the time index's pieces, a level at a time · the blocks of the hours that are read by time · a tile's blocks, and those with which a tile that has pixels in the pyramid is compared when it is first asked with a time |
| **What not** | A polygon's blocks (its times are said), exported rows, and the points' values (§5.11), of which up to 128 KiB are read at once. A tile without times is read in a few large pieces anyway |
| **Limits** | At most 1,024 pieces of a level at once. About one byte in twelve is said and then not needed. An answer never depends on any of this |

Reads and waits, if all that is said at once comes at once: medians of 100 boxes and 6 tiles each, and in brackets the most waits.

| | New York, by place | New York, by time | Ships, by place | Ships, by time |
|---|---|---|---|---|
| Wide box, a day | 704 → 18 (18) | 119 → 2 (2) | 481 → 18 (18) | 570 → 2 (2) |
| Wide box, an hour | 709 → 18 (32) | 6 → 2 (2) | 556 → 18 (18) | 25 → 2 (2) |
| City, a day | 2,046 → 18 (34) | 194 → 2 (2) | 263 → 18 (18) | 334 → 2 (2) |
| City, an hour | 1,863 → 18 (31) | 9 → 2 (2) | 238 → 17 (18) | 12 → 2 (2) |
| Neighborhood, a day | 894 → 18 (18) | 81 → 2 (2) | 116 → 17 (18) | 289 → 2 (2) |
| Neighborhood, an hour | 960 → 17 (18) | 4 → 2 (2) | 109 → 18 (18) | 12 → 2 (2) |
| Tile, far out | 13,270 → 48 (51) | 162 → 20 (20) | 1,729 → 32 (37) | 216 → 20 (20) |
| Tile, middle | 31,889 → 66 (70) | 139 → 20 (20) | 426 → 28 (29) | 192 → 19 (20) |
| Tile, close up | 547 → 28 (31) | 62 → 20 (20) | 108 → 25 (28) | 183 → 19 (20) |

What remains are the time index's 16 levels, each of which depends on the one before, and for a tile the search for each of its parts.

The first question to a server that has just started, with nothing of New York's file in memory, in Docker on this project's Mac (4 processors, 4 GB): median and 95th percentile of 12 boxes or 6 tiles, in milliseconds.

| | One order: before | One order: reading ahead | Both orders: before | Both orders: reading ahead |
|---|---|---|---|---|
| Wide box, a day | 30.3 / 56.5 | 11.8 / 19.2 | 4.37 / 5.30 | 2.27 / 3.94 |
| Wide box, an hour | 30.2 / 107 | 11.8 / 35.2 | 0.57 / 0.77 | 0.43 / 0.70 |
| City, a day | 88.5 / 142 | 28.7 / 53.1 | 4.92 / 6.25 | 4.18 / 5.99 |
| City, an hour | 82.7 / 106 | 27.2 / 39.8 | 0.58 / 0.66 | 0.50 / 0.63 |
| Neighborhood, a day | 29.8 / 51.6 | 11.8 / 18.4 | 4.05 / 5.61 | 1.82 / 3.23 |
| Neighborhood, an hour | 50.3 / 67.1 | 18.8 / 25.6 | 0.42 / 0.56 | 0.37 / 0.52 |
| Tile, far out | 464 / 502 | 198 / 223 | 6.36 / 44.1 | 6.07 / 11.3 |
| Tile, middle | 982 / 1055 | 526 / 586 | 5.64 / 12.9 | 5.45 / 10.2 |
| Tile, close up | 80.9 / 113 | 69.8 / 116 | 2.92 / 5.21 | 2.69 / 4.60 |

This disk answers in well under 0.1 ms, which is the case where waiting side by side gains least. Cloud disks take about ten times as long; what it is worth there isn't measured yet (step 39). With the file in memory the same questions took 0.91 to 1.04 times as long as before.

### 5.9 Points in zones (step 48)

How many taxi rides began or ended in each of the city's 260 taxi zones, in any window of time? `gpstiles zones` counts that once, for every zone at every time step, and writes the numbers into a table beside the data. A question then reads a few rows of the table, and no point.

![Left: points in three zones. Squares that no border cuts are counted at once. Middle: a table with the points of each zone at each step, and the totals before every fourth step. Right: a window's points are one total less another](images/zones.svg)

| | How |
|---|---|
| **Which zones hold a point** | From the whole world down, each square is cut into four, as long as a border goes through it. Without one, all its points are in the same zones, and they lie next to each other in the file (§5.2). Each square knows only the borders that touch it. When 64 points or fewer are left in it, they are looked at one by one |
| **Exact** | Corners and points are whole numbers below 2³², and which side of a border a point lies on is worked out in whole numbers, too. A point on a border is in the zones on both sides, as for PostGIS' `ST_Covers`. Holes, islands and zones on top of each other all work: the table also says how many points are in any zone, and in several |
| **When** | The time index gives the times of all these pieces, for up to 4 million points at once in each thread. However few points such a batch has, it reads most of the index's last levels. So with little memory (`--mem`) fewer threads count, and not smaller batches |
| **The table** | `DATA.gpt2.SET.gpzt` ([FORMAT.md](FORMAT.md) section 9). Blocks of 64 time steps with the numbers of all zones, packed like the numbers of a tile, and a row of totals for each block |
| **A question** | Each edge of a bin needs one row, and one block if it doesn't fall between two. So 64 bins of all zones are 65 rows and as many blocks, however many points the data have |
| **Never stale** | The table names the data and the zones that it was made from, by their fingerprints, and so does the checksum of each row. If the data are built anew, the table is refused until `gpstiles zones` makes it again. In a `.gpsm` each segment has a table of its own, and `manifest add` and `merge --compact` make those of new segments. Tables are replaced all together: if anything fails, the older ones are back. (Manifests that share a segment share its tables, too) |

New York's 260 official taxi zones (97,811 corners) and 668 million places where a ride began or ended, at 41,232 half hours: `gpstiles zones` takes 7 seconds, and the table 11 MB, a 290th of the data.

### 5.10 Exact to the second (step 49)

The time index has at most 65,536 time steps. For two years of taxi rides a step is half an hour, so a window from 12:10:17 to 13:44:03 was answered as if it went from 12:30 to 13:59. `gpstiles build --seconds` also keeps how many seconds after the beginning of its step each point is. Then a window means exactly what it says.

![A window from 12:10:17 to 13:44:03 over four half hours. The two in the middle count as a whole. In the first and the last one each point's second decides](images/seconds.svg)

| | How |
|---|---|
| **Where the seconds are** | The walk down the time index ends with all points sorted by step, and within a step by place. The seconds are a list in this order, each with as many bits as a step needs: 11 for half an hour. So nothing has to say whose second it is |
| **What a question reads** | All steps but the first and the last one are in the window as a whole. The index counts them as before. In the first and the last one the points of the box lie next to each other, in as many pieces as in the file itself; their seconds are read and compared, and no others |
| **A window of whole steps** | reads no second. It takes as long as in a file without them |
| **With the points in the order of time (§5.7)** | the same list serves, because a step's points are in the same order there |
| **Which data** | An option of `build`, for steps of up to 65,536 seconds. `merge` keeps the seconds if all of its inputs have them, and refuses a mixture. A `.gpsm` answers to the second if all of its segments can, and otherwise by steps, as before |
| **What goes on by steps** | The bins of the server's histograms (the library, Python and DuckDB take any edges, to the second), the handles of the page's time line, and the points in zones (§5.9): a window that cuts a step is refused there, not rounded |
| **On the page** | A window in a link counts to the second, and is shown so, until a handle or a button changes it. If the link shows zones, too, the window is widened to whole steps |
| **Damage** | Each 4 KiB have a checksum that also says which piece of whose list they are |

| | Step | A point's second | The file without | With the seconds | One hour in a box as large as a city, from any second to any second (from step to step) | The same with the points by time |
|---|---|---|---|---|---|---|
| New York's taxis, 668 million points | 30 min | 11 bits | 3.18 GB | 4.10 GB | 12.8 ms (11.4) | 0.20 ms (0.08) |
| Ships, 1.2 billion points | 5 min | 9 bits | 5.24 GB | 6.61 GB | 1.2 ms (1.2) | 0.13 ms (0.11) |
| T-Drive, 10 million points | 10 s | 4 bits | 57.6 MB | 62.6 MB | 0.4 ms (0.4) | 0.4 ms (0.4) |

Medians of 100 boxes each, in one thread, with the files in memory.

### 5.11 What the points say: values (step 50)

How fast are tankers near Houston, hour by hour? A point can bring more than its place and time: up to 8 columns of numbers, like a speed, or of names, like a type of ship. `gpstiles import --value speed=SOG:1:0..102.2 --category type=VesselType` keeps them. Then maps, counts and exports can be about some of the points, and sums and averages about a column.

![Left: eight ships' types and speeds, and the speeds bit by bit. The tankers are a word of ones and zeros, too, so their sum is counted bits. Right: of the blocks that a box holds as a whole, the sums are already known](images/values.svg)

| | How |
|---|---|
| **Numbers, not text** | A value is a whole number of its last decimal, counted from the lowest one of a range that `import` is told: from 0 on and with one decimal, 0.0 is number 1 and 12.5 number 126. A name is its place in a sorted list. 0 stands for none. So a sum is exact, and an average is one exact sum divided once |
| **Bit by bit** | One word holds the first bit of 64 points' numbers, the next word their second bit, and so on. "Is it a tanker?" and "faster than 5?" are a few logic operations for 64 points at once, and a sum is counted bits. Nothing is unpacked |
| **Blocks** | The numbers lie in the order of the points, and a block has 4,096 of one column, like the blocks of their places. For each block a page tells in 24 bytes how many of its points have a value, their sum, the least and the largest one, or which names there can be. A block isn't read if the question holds all of it, or if its conditions let nothing through |
| **Which points** | They are found by place, as for a count (§5.6), or for a short window in the order of their times (§5.7), where the numbers lie once more. Before that the program estimates how long each way takes. How many points the conditions leave over nobody knows beforehand, so if there is more than one way it looks at some blocks first: at every fourth one of the place, but at no more than 64, and for no longer than a tenth of what the answer takes at most. If points are added up or counted by name, or different names are counted, it also looks how many different names (in a map tile: pairs of a pixel and a name) there are among 64 neighbors, up to 8 times by place and 8 times by time: 3 to 9 names in a day of ships, about 33 among taxis. And if a place has more than 65,536 points, it counts in up to 16 pieces of it how many of them are in the window. (To look for the places isn't always worth it; then these blocks are spread over the whole file) |
| **Groups** | One answer for each name of a category, or for each span of time. For spans, a point's time is read only as far down the time index as it takes to know its span |
| **Long questions** | An average for each day over months needs the time of every point in the place. If that takes long, the points are cut into many small shares: by place at the borders of blocks, by time at those of steps. Up to 8 threads take one after the other. So they always work side by side, and need the same pieces of the time index. How a question is cut and what it may cost depends on the question, the file and the size of the cache (`--cache-mib`), not on the machine or on what else it is doing: with the same cache every machine gives the same answer, or the same refusal. Such a question gets more threads only while all of them together have fewer than half of the processors: map tiles don't have to wait for them |
| **Conditions** | `type:Tanker,Cargo;speed:5..`: names, numbers and ranges, and every column that is named has to fit. For counts, tiles, exports, sums, and scans of the library, Python and DuckDB. `/histogram`, "Where to look" and zones (§5.9) are about all points: zones were counted before, and the other two only count points, by place and with the time index, and never look at values. (The page's chart over time asks for spans of time instead) |
| **On the map** | A tile's `.counts` can have a sum beside each pixel's number of points ([FORMAT.md](FORMAT.md) section 5.3). The page divides one by the other (§9.8) |
| **Several files** | The segments of a `.gpsm` need the same columns; the names in a category may differ and are joined by their text. `merge` keeps the values. A rollup has none, so it isn't asked |
| **Limits** | 8 columns, and 64 bits a point for all of them together. 255 names in a category, or up to 1,048,575 if `import` is told so, and 16 MiB for all names of a file. If the sum of a column's numbers might not fit in 64 bits, `build` refuses the file. A question that would keep a processor busy for more than about four seconds is refused by the server and the library (422), not cut short; so is one about a box whose border cuts the points into more than 1,048,576 pieces of the file, unless they can be found by their time (§5.7) or ship by ship (§5.12). `effort` (library, Python, DuckDB) allows so many times more of both, and the command has neither limit. For a polygon whose points are found by place, all of them have those of §9.2. In the order of time it has none of its own: each look at one of its sides is part of the question's work |
| **Files without values** | are, byte for byte, what they were |

| | Points | Columns | Bits a point | The file without | With values |
|---|---|---|---|---|---|
| Ships off the United States, January to May 2023 | 1.2 billion | speed, length, type, status | 10.5 | 5.24 GB | 6.83 GB |
| Earthquakes since 1900 | 4.8 million | magnitude, depth, network, scale | 22.5 | 44.4 MB | 57.8 MB |

**How long it takes** (1.2 billion ship positions in memory, over HTTP, half of the answers and 95 in 100): the average speed in a region of 6° × 5° over five months 2.3 ms (p95 6.5), of tankers under way 14.6 ms (p95 32.7), for one day 5.3 ms (p95 14.9) if the points are there by time, too, and 107 ms (p95 411) if they aren't. All numbers: [step-50.md](steps/step-50.md).

### 5.12 Whose points: tracks (step 51)

How many different ships were in the harbor today, which ones, and where did this one go? A category can say whose point it is: a ship's number, a taxi's, an animal's. `gpstiles build --tracks ship` writes the points once more, ship by ship, and each one's in the order of time.

![Left: the ways of three ships on a map, and a box. Right: by place, the five points of ship 2 lie in two places of the file; ship by ship they are one piece. Below: how the different ships in a box are counted](images/tracks.svg)

| | How |
|---|---|
| **The order** | By the number of the name, then by time, then by place. Points without a name come first. So all that a ship did is one piece of the file, and a list of 8 bytes a name says where it begins |
| **What lies there** | The points themselves, not references to them: second, x, y and all other columns, in the same blocks as values (§5.11), bit by bit, 4,096 points each. So "was it in this box, at this time, faster than 5 knots?" is a condition on columns, 64 points at once, and a block whose least and largest numbers rule it out isn't read |
| **How they are sorted** | `build` sorts twice: by place, as always, and ship by ship. Each sort writes its points to a temporary file, in sorted pieces as large as its part of `--mem`, and then merges them; for the tracks that takes 24 bytes a point. The times are to the second: `--tracks` includes `--seconds` |
| **Which way a question takes** | For every count, sum or number of different names there are three now if it is about values, names, spans of time (`every`) or chosen points (`where`): by place, by time, ship by ship. The program estimates how long each takes and takes the fastest. For the tracks it looks into some of their blocks first, too, by the same rule but at up to 256, unless they are 32 times slower anyway. Ship by ship every point in a polygon's bounds is compared with its sides, so a narrow strip across a large region is usually asked by place. (A plain count in a box and a plain map tile have the first two. A plain count in a polygon and a histogram go by place, and so do exported rows that aren't asked for ship by ship.) Questions about a few ships are answered at once, wherever and whenever they were |
| **How many different ones** (`of=ship`) | Exactly, never estimated, in one of two ways. By place (or by time, in a file with `--by-time`): a list with one entry a name remembers for which group a name was last seen, so each point costs one look. What gets past that list is a pair of a group and a name; the pairs of all threads and files are put in order, and doubles are left out. Ship by ship: each one's points are looked through before the next one's, so nothing has to be remembered of the others. For all points, for each name of another category, for each span of time, and for each pixel of a tile |
| **Who was here** (`by=ship&limit=100`) | The names with the most points, the largest first. The points without a name come last, and take no name's place |
| **Lists** (`order=track`) | An export ship by ship. With `every=600` it has only the first point of each ship in each ten minutes. The walk leaves out blocks in which no point can meet the conditions, and ends with the last row that is asked for. (Over HTTP the program also counts all points that the question is about, for `X-Total-Points`.) |
| **Several files** | Each segment of a `.gpsm` has its own tracks. A list goes from name to name, and for each through the segments, which lie one after the other in time. `merge --tracks` writes them anew. If only some segments have tracks, or not all by the same category, there are no lists ship by ship; for all other questions each segment goes the best way it knows |
| **`gpstiles verify`** | adds up a 64-bit number of each point in both orders. If one is missing in the tracks, or is somebody else's, the sums differ |
| **Limits** | One category a file, up to 1,048,575 names, 136 years. Over HTTP an answer for more than 65,536 names needs a `limit`. A question that has to remember more than 8,388,608 pairs of a group and a name is refused (422), unless `effort` (library, Python, DuckDB) allows more. The command has neither limit |
| **Data on a web server** (§9.7) | The browser reader counts different ones by place. It uses neither the points in the order of time (§5.7) nor the tracks, so the page shows no tracks there |
| **Files without tracks** | are, byte for byte, what they were |

**How long it takes** (1.2 billion positions of 69,045 ships in memory, over HTTP, half of the answers and 95 in 100): different ships in a region of 6° × 5° over five months 38.8 ms (p95 69.4), different tankers there 9.7 ms (p95 31.0). Different ships there on one day 7.5 ms (p95 13.3) if the points are there by time, too, and 30.4 ms (p95 47.1) if they aren't. A ship's track of five months 4.5 ms (p95 97.1), with one point in ten minutes 1.4 ms (p95 16.9). All numbers: [step-51.md](steps/step-51.md#how-fast-and-how-large).

---

## 6. Components (source modules)

![Flowchart](diagrams/DESIGN-d2-426e5a41.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart TB
  MAIN["main.c, cli.c<br/>commands and their options"] --> IMP["import.c<br/>CSV/TSV/GPX reader, junk counting"]
  MAIN --> BLD["build.c<br/>points become a file: header stats, write .gpt/.gpt2"]
  MAIN --> SRV["server.c<br/>HTTP: connections and threads"]
  MAIN --> TOOLS["inspect commands<br/>where · info · count · export · render · bench"]
  SRV --> ROUTE["route.c<br/>which question is it? validation"]
  SRV --> ANS["answer.c<br/>the answers: JSON, CSV, tiles"]
  IMP --> GEO["geo.c<br/>lon/lat ↔ x/y, Z-order codes"]
  BLD --> GEO
  BLD --> SORT["sorter.c<br/>external merge sort"]
  SORT --> RADIX["radix.c<br/>parallel in-place radix sort"]
  BLD --> GPT2["gpt2.c<br/>.gpt2 writer + pread() reader + pyramid"]
  TF["tilefile.c<br/>open .gpt (mmap) / .gpt2 (pread), slices"] --> GPT2
  GPT2 --> FOR64["for64.c<br/>superblocked FOR-64 codec"]
  GPT2 --> WM["wm.c<br/>Wavelet-Matrix time index"]
  GPT2 --> GEO
  GPT2 --> ZLIB[("zlib")]
  WM --> ZLIB
  ANS --> TF
  ANS --> REN["render.c<br/>counts → PNG"]
  ANS --> MEA["measure.c, listing.c<br/>counts, sums, rows"]
  MEA --> AREA["area.c<br/>which points a place holds"]
  MEA --> VAL["values.c<br/>the points' values"]
  SRV --> WWW["www/index.html<br/>map page, compiled in"]
  TOOLS --> TF
  TOOLS --> MEA
  TOOLS --> REN
  AREA --> TF
  AREA --> WM
  TF --> WM
  TF --> GEO
  REN --> ZLIB
```

</details>

| Module | Job | Input → Output | Built in step |
|---|---|---|---|
| `geo` | Map math | lon/lat ↔ world x/y ↔ Z-order code | 1 |
| `import` | Read datasets | text rows → `.pts` + skip counts | 2 |
| `build` | Points become a file, in the order that `sorter` brings them into | `.pts` → `.gpt` or `.gpt2` | 3a, 20 |
| `tilefile` | Read `.gpt` (mmap) or `.gpt2` (pread), find slices | z/x/y or box → index range / counts | 3b, 20 |
| `render` | Draw tile | pixel counts → PNG bytes | 4 |
| `server` | HTTP: connections, their limits, the threads that answer, and who waits for whom (§7.4) | bytes from a socket → `route` → `answer` → bytes | 5a, 22, 50, 52 |
| `www/index.html` | Map page | browser UI | 6 |
| `area` | Which points a box or a polygon holds, and what is counted from that | a place → runs of points, their number, histogram, densest places | 7–8, 28, 37, 50 |
| `for64` | Superblocked FOR-64 bitpack codec | 4,096 sorted codes ↔ compressed superblock (plus partial 64-key lower_bound) | 20, 25 |
| `radix` | Parallel in-place adaptive radix sort; and how many processors the process may use | unsorted codes, `(code, ts)` or `(code, ts, values)` records → sorted chunk | 20, 21, 50, 52 |
| `gpt2` | `.gpt2` out-of-RAM format & sparse pyramid | sorted stream → `.gpt2`; `pread()` + CRC32 queries | 20, 21, 25 |
| `wm` | Optional Wavelet-Matrix time index | quantized timestamps → `GPSTWM1\0` section; `pread()` BFS range counts & extracts. One loop counts for intervals, tiles and totals (49) | 21, 24, 25, 49 |
| `bits.h` | Counting the bits of a word | the loops over the index's bits are written once and compiled with and without the processor's instruction for it | 47, 49 |
| `cache` | Bounded 16-shard refcounted CLOCK checked-data cache | verified WM chunks, FOR-64 superblocks, pyramid blobs, and values with their lists → 0-pread/0-CRC warm hits | 25, 50 |
| `ahead` | Reading ahead (§5.8) | what a question is going to read, once a read had to wait for the disk → the system fetches it side by side | 47 |
| `zones` | Counting points in zones (§5.9), and the files of a set of zones | `.gpzone` + `.gpt2` → a table for each zone and time step; a set's name → its open tables | 48 |
| `ztable` | Reading `.gpzone` and `.gpzt`, and the answers as JSON and CSV | a table and a question → the points of each zone. The browser reader runs the same code | 48 |
| `seconds` | Writing the points' seconds (§5.10) | each point's bucket and second, by place → the packed list in the order of the time index's last level | 49 |
| `unpack` | The page, Leaflet and the help lie packed in the program | packed bytes → text, once, when it is asked for: the page alone at first, then all | 48 |
| `columns` | What a column of values is, its list in a file, and conditions on columns (§5.11) | `--value speed=SOG:1:0..102.2` → which number stands for which value; `where=` → which numbers a condition lets through | 50 |
| `names` | The names of a category, while rows are read | texts → 1, 2, 3, … in the order in which they come | 50 |
| `pts` | `.pts` files with values | the columns' list and records of 24 bytes ↔ a file | 50 |
| `lanes` | Writing the points' values | each point's numbers → blocks, bit by bit, and a page for every 170 of them | 50 |
| `sorter` | The external merge sort of `build`, for records of 1 to 3 numbers | records in any order → runs in one temporary file → all in order | 3a, 51 |
| `tracks` | Writing the points name by name (§5.12) | each point's place, second and values → the same blocks in another order, and where each name begins | 51 |
| `values` | Reading them | rows of points and conditions → how many fit, and their sum, least and largest number | 50 |
| `measure` | Every question that counts points, or how many different names they have, or adds up their values; and the walk from name to name | place, window, conditions → one answer, or one for each pixel, name or span of time; or rows | 50, 51 |
| `listing` | Points one after the other | place, window, conditions → the rows of an export, from several files in one order | 50 |
| `csv` | The lines of an export | rows → text | 50 |
| `route` | What a request asks for, and whether it may | method and address → a question, or the reason why not | 50 |
| `answer` | What the program says to it. The browser reader runs the same code (§9.7) | a question → JSON, CSV or a tile, and its `ETag` | 50 |
| `countswire` | The `.counts` format ([FORMAT.md](FORMAT.md) section 5) | the numbers of a tile, or its sums, too → bytes | 33, 46, 50 |
| `cli` | The one list of all commands' options, and their messages | arguments → checked options | 50 |
| `threadctx` | One context per thread for everything that used to be static thread state; and whether its answer may take longer (§7.4) | thread → query counters, last error, reusable buffers; freed when the thread ends | 40, 52 |
| `manifest` | A dataset of up to 64 segments, one per piece of time, read as if it were one file; adding, dropping, joining and rolling up segments | `.gpsm` + `.gpt2` segments → the answers of one file; old manifest → new manifest, or the old one untouched | 38, 41 |
| `mapstats` | What the map needs to know about several files together: bounds, start view, the most points in one pixel per zoom | files, and notes about those that were there before → exact numbers and new notes, from the files that change alone, or by reading all | 41 |
| `parallel` | Independent jobs on several threads, and the shares of a long question | a number of jobs → all done, in any order | 41, 50 |
| `tempfile` | Temporary files that don't outlive the program | name → open file, removed if a signal ends the program | 41 |
| `rows` | The rows of a dataset that answer a question of the library | place and time window → counts between any times, quantiles, the pieces of a scan | 43 |
| `lib` | The functions of `include/gpstiles.h` (§9.5); not in the program | a C program's call → checked arguments → the modules above | 43 |
| `arrow` | A scan as an Arrow stream; not in the program | the wanted columns → batches that belong to the reader | 44 |
| `wasm/` | The browser reader (`make wasm`): the modules above as WebAssembly, a worker that gives them files from this computer or a web server (§9.7), and a service worker that answers the page's requests | the page's requests → the server's answers | 36, 45 |

---

## 7. Request flows

`route.c` works out what a request asks for, or why it can't be answered, and reads no data for it. `answer.c` answers. The browser reader (§9.7) runs both, too, so it takes the same requests and gives the same answers, word for word. Two things can differ. One is what is too much work: the browser reader works in one thread, and from a web server it fetches at most 64 MB for one question. The other is the tracks (§5.12), which it doesn't read from a web server: there a dataset has no `"tracks"`, and `order=track` is refused (400).

### 7.1 Map tile

![Sequence diagram](diagrams/DESIGN-d3-fc6bf462.png)

<details><summary>Diagram source (mermaid — sequence diagram)</summary>

```mermaid
sequenceDiagram
  participant B as Browser
  participant S as Server
  participant F as tdrive.gpt (mapped)
  participant R as Renderer
  B->>S: GET /tiles/tdrive/11/1686/775.counts
  S->>S: validate dataset id, z, x, y
  S->>F: binary search first and last point of tile
  F-->>S: slice of points a..b
  S->>R: count points per pixel (256 x 256)
  R-->>S: the numbers, compressed
  S-->>B: 200, about as many bytes as a PNG
  B->>B: check, unpack, paint (§9.8)
```

</details>

### 7.2 Area count

![Sequence diagram](diagrams/DESIGN-d4-6bd07eab.png)

<details><summary>Diagram source (mermaid — sequence diagram)</summary>

```mermaid
sequenceDiagram
  participant B as Browser or script
  participant S as Server
  participant F as Tile file
  B->>S: GET /api/datasets/tdrive/count?bbox=west,south,east,north
  S->>S: validate dataset id and bbox (numbers, ranges, west <= east, south <= north)
  S->>S: start with whole-file slice [0, count) at world root
  loop each overlapping square
    alt square fully inside box
      S->>S: add slice length
    else edge square, more than 64 points
      S->>F: split into quarters that overlap the box (0-3 bounded searches)
    else edge square, 64 points or fewer
      S->>F: check each point in the slice
    end
  end
  S-->>B: 200 JSON with count
```

</details>

### 7.3 Export

![Sequence diagram](diagrams/DESIGN-d5-445cd123.png)

<details><summary>Diagram source (mermaid — sequence diagram)</summary>

```mermaid
sequenceDiagram
  participant B as Browser or script
  participant S as Server
  participant F as Tile file
  B->>S: GET /api/datasets/tdrive/export.csv?bbox=...&limit=N
  S->>S: validate dataset id, bbox and limit
  S-->>B: 200 text/csv header row lon,lat
  loop slices of the box, until limit
    S->>F: read points in slice
    S-->>B: stream rows in chunks
  end
```

</details>

### 7.4 Many questions at once (step 52)

Most questions take less than a millisecond, some a tenth of a second, and nobody knows before which one it will be. Whoever asks for little must not wait for those who ask for much:

![Flowchart](diagrams/DESIGN-d6-de106412.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  Q["A question"] --> B["begins when<br/>a thread is free"]
  B --> E{"Done within<br/>2 ms?"}
  E -->|yes| A["The answer"]
  E -->|no| P{"A place for long<br/>answers free?"}
  P -->|yes| G["takes the place<br/>and goes on"] --> A
  P -->|no| S["stops: its thread<br/>is for others"]
  S --> W["waits for a place, and<br/>begins again with it"] --> A
```

</details>

| | |
|---|---|
| **Threads** | One for each processor and a quarter more, as some wait for the disk: 8 at least, 64 at most. In a container that may only use some of the processors (`cpu.max` of Linux's cgroup v2) there is one more than those. Linux gives it its share for each tenth of a second: more threads use it up early, and then all of them stand still for the rest of it. `serve --workers N` sets another number |
| **Places for long answers** | A place is the right to work on one answer for more than 2 ms. There are four fifths as many as threads (of fewer than ten threads: one less). So a thread for who asks for little is free within 2 ms. Of two threads both may take long, one of them only for a tile: else a count of several seconds would hold up the map |
| **Who counts points** | Counts, histograms, busy places, values, zones, and tiles with `where` or `of`: at most three quarters of all threads, and half of all threads for long. The others are for a map's tiles |
| **How an answer stops** | At each read of a file, and at every 16th look into the cache, the thread sees whether its 2 ms are over and then asks once whether it may go on. If not, this look and all that follow fail, as if the disk were broken. So it ends in ways that each answer has anyway, and which the tests with a failing disk go through. What comes out is thrown away |
| **What it costs** | Up to 2 ms of work, once at most for a question, and only if no place is free for it |
| **How long a question waits** | For 6 times `--timeout`, a minute by default, counted from when it was asked. Then it gets a `503` with `Retry-After: 1` |
| **Connections** | 1,024 at a time, or as many as the process may have files open, but at least 128; `gpstiles_connections_limit` in `/metrics` tells how many. (It asks the system for up to 10,240 files itself, and sets aside what its datasets need: of a manifest two versions, as one that was replaced stays in use for a while, and the tables of zones of all who count, for as many parts as a manifest can have. If there aren't files for all of that, there are 128 connections in any case, and a question about zones may find none. With manifests the server doesn't start if there are too few for 128 connections and the manifests, and says how many it needs.) Who finds all of them taken waits, and from then on every eighth answer is the last one on its connection, so that one is soon free. If the system has no file for one more, the server behaves for two seconds as if it were full with those that are open, and the metric tells that number. Three quarters of them can be questions that count; one more gets a `503` with `Retry-After: 1` |
| **Answers that nobody reads** | Each client has 6 times `--timeout` for its answer, and all answers that wait for their clients may take 512 MiB together. If one more doesn't fit, clients who are behind lose theirs: those who have got clearly less of the answer than has passed of the time, and first the one who would have to read fastest from now on, until the new one fits. If giving up all of them isn't enough, or if the new answer's client had to read about as fast, the new one is refused with a `503` and `Retry-After: 1`. So who reads steadily keeps the answer, and who asks for little doesn't lose it to those who ask for much. [Step 52](steps/step-52.md#answers-that-nobody-reads) has what simpler rules do |
| **What it can't do** | A file of the old format (`.gpt`) lies in memory as a whole: nobody looks at the clock there. The helper threads of a large question aren't asked, only its own. And of a container's limits it sees only its own `cpu.max`: for cpusets, cgroup v1, a limit that is set above the container (as Amazon ECS does for a task), `docker run --cgroupns=host`, or systemd's `CPUQuota=` say `--workers` |

---

## 8. Importer: what happens to each row

![Flowchart](diagrams/DESIGN-d6-25f1b6a5.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart TD
  R["read one row"] --> BL{"blank line?"}
  BL -->|yes| IGN["ignore"]
  BL -->|no| P{"lon and lat columns<br/>parse as numbers?"}
  P -->|no| M["skipped_malformed + 1"]
  P -->|yes| Z{"exactly 0,0 ?"}
  Z -->|yes| ZZ["skipped_zero + 1"]
  Z -->|no| O{"lon within ±180 and<br/>lat within ±85.05112877980659 ?"}
  O -->|no| OO["skipped_out_of_range + 1"]
  O -->|yes| K["project to world x,y<br/>→ Z-order code"]
  K --> W["append 8, 16 or 24 bytes to .pts<br/>imported + 1"]
```

</details>

| Input quirk (real T-Drive data) | Handling |
|---|---|
| Windows line endings (`\r\n`) on every line | Trimmed |
| 23,357 rows at exactly (0,0) | Counted, skipped |
| 103 rows with impossible coordinates (e.g. lon 193, lat 95) | Counted, skipped |
| 21 empty files | Read, nothing imported |

| Rule | Value |
|---|---|
| Columns | Counted from 1 (`--lon-col 3` is the third column) |
| Blank line | Empty, or only `\r`. Not a row, not counted |
| Long line | More than 65,536 bytes before the `\n` (a trailing `\r` counts) → malformed |
| Numbers | Plain decimals only: no spaces, `nan`, `inf` or hex. `1e999` is a number, but out of range |
| Quotes (since v2.1.0; not with `--delim tab`; `--polyline` has its own rule below) | A field, a number too, may be quoted (`"…"`, with `""` for a quote inside), so a delimiter in it doesn't split it. Text after the closing quote belongs to the field (`"LANDON" LOBSTAH`; never a number), if every field of the row has its quotes in pairs: then all CSV readers split it alike. A quote not closed, or one without a partner in such a row → malformed |
| `--skip N` | Skips the first N lines of each file |
| `--delim` | One character that can't be part of a number, or `tab` (with `--polyline`, not `"`, `[` or `]` either) |

**Values** (`--value`, `--category`, step 50; up to 8, not for polylines and GPX). Whatever a field says, the point itself stays. Malformed is only a row that ends before the field, as one without its time is, or one with a broken quote (see above). `import` prints a line for each column: `column=speed none=0 unreadable=0 outside=20115 rounded=0`.

| The field | What is kept | Counted as |
|---|---|---|
| Empty | none | `none` |
| No number, or no name: more than 200 bytes, not UTF-8, or with control characters | none | `unreadable`. With `--strict` the import fails |
| A number outside of `LOW..HIGH`, once it is rounded (with one decimal and `..102.2`, 102.24 is inside) | none: many sources write "not available" as such a number, like 102.3 knots | `outside` |
| A number with more decimals than the column has | the nearest one that the column has, halves away from zero | `rounded` |
| A name that is new | it, unless the category is full: then the import fails, and says how to allow more | `names` |

A category takes names as they are: `Md` and `md` are two. Without `LOW..HIGH` a number may lie between −2,147,483,647 and 2,147,483,647 of its last decimal, which takes 32 of a point's 64 bits. So give a range where you know one.

**Polyline rows** (`--polyline C`, step 12): a row is one trip, its places in one column as a list of `[lon,lat]` pairs.

| Rule | Value |
|---|---|
| The column | CSV: a field may be quoted (`"..."`, with `""` for a quote inside), so the list's own commas don't split it. Unquoted works too when the list has no delimiter in it |
| The list | Exactly `[[lon,lat],[lon,lat],...]` or `[]`; spaces and tabs allowed between its parts; numbers as for plain rows, at most 63 characters |
| A row that isn't one | Too few columns, a quote not closed or text after a closing quote (in any field of the row), a list not closed or with a missing number, a trailing comma, 3 numbers in a pair: one malformed row, and none of its pairs is kept |
| Each pair | A point, with the plain rows' rules: (0,0) skipped, off the map skipped, else kept |
| Counts | `rows=` trips, `points=` the pairs of the well-formed rows, then `imported`, `skipped_zero`, `skipped_out_of_range` (pairs) and `skipped_malformed` (rows) |
| Long rows | Up to 1,000,000 bytes (a plain row: 65,536; a trailing `\r` counts in both); longer is one malformed row |

**GPX** (`--gpx`, step 16): the input is XML read in chunks, not lines; every `<trkpt` start tag is a row.

| Rule | Value |
|---|---|
| A track point | `<trkpt` followed by a space, tab, CR, LF, `/` or `>`, up to its first `>` outside a quoted value (`<trkptx`, `<wpt>`, `<rtept>` and everything else are skipped) |
| Its place | The `lat` and `lon` attributes, in any order, `name="…"` or `name='…'`, spaces and newlines around `=` allowed; numbers as for plain rows, at most 63 characters |
| Malformed | No closing `>` within 4,096 bytes of `<trkpt` (or before the end), a `<` or a NUL byte before it (even quoted: XML never allows either, so a stray quote or an unclosed tag spoils only itself), attributes that aren't `name="…"` pairs, `lat` or `lon` missing, twice, or not a number |
| Then | (0,0) and off-the-map places are skipped as for plain rows |
| Not read | Comments, CDATA and entities (`&#46;`): a `<trkpt` inside a comment counts. A `>` inside a quoted value doesn't end the tag (as in XML). Spaces are space, tab, CR and LF (a NUL byte is not one). GPX files from GPS loggers and OpenStreetMap have none of these in track points |

---

## 9. Interfaces

### 9.1 Commands

| Command | Does | Step |
|---|---|---|
| `gpstiles demo [--count N] [--port 8080] [-o OUT.gpt2] [--no-serve]` | Generate 2M made-up positions of airplanes with their times (`.gpt2`) and serve locally (auto-picks a free port if 8080 is busy) | 24 as `make demo`; the command came later, before 2.3.1 |
| `gpstiles import (--lon-col C --lat-col C \| --polyline C \| --gpx \| --raw SIZE) [--time-col C] [--value NAME=C[:DECIMALS[:LOW..HIGH]]]... [--category NAME=C[:MOST]]... [--names FILE] [--delim D] [--skip N] [--strict] -o out.pts FILE...` | Text → `.pts`, prints counts. `--time-col C` parses UTC ISO-8601 or signed Unix seconds into a timed `.pts` (incompatible with `--gpx`). `--value` and `--category` keep numbers and names of each point (§5.11, §8); they need `--time-col`. `--raw SIZE` reads records of 8-byte numbers instead of text ([FORMAT.md](FORMAT.md) section 2.4), with the names of their categories in `--names FILE`. `--strict` fails if a row or a value can't be read: it reads everything first, says how many there were, and leaves `-o` as it was | 2, 12, 16, 21, 32, 50 |
| `gpstiles build [--mem 1G] [--tmp DIR] [--format v1\|v2] [--time-step S \| --grid A:S [--slot K]] [--by-time] [--seconds] [--tracks CATEGORY] -o out.gpt\|out.gpt2 in.pts...` | External merge sort → `.gpt` (v1) or `.gpt2` (v2). Timed `.pts` require `.gpt2` (`--format v2`) and append an optional Wavelet-Matrix time index (`--time-step` defaults to the smallest clean step keeping `≤ 65,536` buckets). `--by-time` writes the points in the order of time, too (§5.7), `--seconds` each point's second within its time step (§5.10), `--tracks` the points name by name (§5.12) | 3a, 20, 21, 47, 49, 51 |
| `gpstiles serve [--host 127.0.0.1] [--port 8080] [--timeout 10] [--workers N] [--cache-mib 64] [--access-log] [--cors ORIGIN] [--allow-host HOST] [--allow-frame-origin ORIGIN] [--public-cache] [--basemap URL\|none] [--basemap-credit TEXT] FILE.gpt\|.gpt2\|.gpsm...` | Web server for up to 32 datasets (v1 `.gpt` and v2 `.gpt2` side by side); `--port 0` picks a free port; `--timeout`: seconds a client has to send its request; `--workers`: threads that answer, 2 to 64 (§7.4); `--cache-mib 0..4096` sets the shared checked-data CLOCK cache budget (`0` disables); `--access-log` emits non-blocking HTTP access lines on a lower-priority SPSC ring (never drops 5xx logs); `--basemap`: where the map's background comes from (§9.2) | 5a, 20, 21, 25, 27, 42, 52 |
| `gpstiles where LON LAT --zoom Z` | Print the tile for a location | 1 |
| `gpstiles info file.gpt\|.gpt2\|.gpsm` | Print header: count, bounds, size (plus `format`, `superblocks`, `pyramid_tiles` for `.gpt2`, and `time_min`, `time_max`, `time_step`, `time_bits` when timed; in a file with its points' seconds, the first and the last time are exact, and `seconds_bytes` says what they take; with values, `values_bytes` and a line for each column; with tracks, `tracks_by` and `tracks_bytes`) | 3b, 20, 21, 49, 50, 51 |
| `gpstiles count file.gpt\|.gpt2\|.gpsm (Z X Y \| --bbox W,S,E,N \| --poly LON,LAT,...) [--t0 SEC --t1 SEC] [--where TEXT] [--of COLUMN] [--by CATEGORY [--limit N] \| --every SEC] [--csv] [--cache-mib 64] [--repeat 1] [--explain]` | Points in one tile, bounding box or polygon (optionally within inclusive `[t0, t1]`, with checked-data cache defaulting to 64 MiB, repeat loop, and `--explain` counters). A polygon that isn't valid exits 2, one that needs more work than the limits allow exits 1. With `--where` only the points that fit are counted. With `--of`, `--by`, `--every` or `--csv` the answer is that of `/values` (§9.2). With any of these, no place means all points, and the server's limit on work doesn't hold | 3b, 20, 21, 25, 42, 50, 51 |
| `gpstiles export file.gpt\|.gpt2\|.gpsm [--bbox W,S,E,N \| --poly LON,LAT,...] [--t0 SEC --t1 SEC] [--where TEXT] [--by-track [--every SEC]] [--limit N] [--cache-mib 64]` | The points as CSV on stdout, with their times and values: the rows of `/export.csv` (§9.2), but as many as there are. `--by-track`: name by name, each one's in the order of time; `--every SEC` then gives only the first one of each name in so many seconds | 51 |
| `gpstiles render file.gpt\|.gpt2\|.gpsm Z X Y [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain] -o tile.png` | Draw one tile to a file (optionally within `[t0, t1]`, colored on the unfiltered zoom scale, with checked-data cache defaulting to 64 MiB, repeat loop, and `--explain`) | 4, 20, 21, 25 |
| `gpstiles bench file.gpt\|.gpt2 [--t0 SEC --t1 SEC] [--cache-mib 64]` | Tile speed per zoom (p50/p99), unfiltered or time-filtered | 9, 20, 21, 25 |
| `gpstiles manifest add\|drop\|gc M.gpsm ...` | A dataset in segments: `add` copies segments built with `build --grid A:S` in, `drop --before SEC \| --slot K \| --file NAME` takes some out, `gc [--dry-run]` deletes files no manifest names | 38, 41 |
| `gpstiles merge [--compact \| --rollup] [--grid A:S] [--by-time] [--tracks CATEGORY] [--mem 1G] [--tmp DIR] [-o OUT] INPUT...` | Several datasets → one `.gpt2`. It has the points in the order of time (§5.7), too, if all inputs have them or `--by-time` says so, their seconds (§5.10) if all inputs have those, and their values (§5.11), for which all inputs need the same columns (with values but without seconds, `--grid` can't make the time step longer); the tracks (§5.12) of one category, if all inputs have them or `--tracks` says so (then all inputs need their points' seconds); `--compact` joins the segments that share a slot; `--rollup` adds one file with all points of a `.gpsm` without their times, which maps and counts of all time then ask instead of every segment | 38, 41, 47, 49, 50, 51 |
| `gpstiles zones file.gpt2\|.gpsm ZONES.gpzone [--mem 1G]` | Counts the points in each zone at each time step, into a table beside each file with points (§5.9). It never takes more memory than `--mem`; if that is too little, it says how much it needs | 48 |
| `gpstiles zones file.gpt2\|.gpsm ZONES [--t0 SEC --t1 SEC] [--every SEC] [--zone ID] [--csv]` | Answers from these tables: the points in each zone, as `/zonal` does (§9.2) | 48 |
| `gpstiles verify file.gpt2.ZONES.gpzt` | Counts the points in the zones again and compares each number | 48 |
| `gpstiles verify file.gpt\|.gpt2\|.gpsm` | Streaming O(1)-RAM (`pread()` only, `O_NONBLOCK`) integrity verifier: 100% single-bit-flip + CRC-repaired semantic forgery + concurrent-mutation detection and `fp=<32hex>` dataset-swap fingerprint on `.gpt2` (`checksums=verified`); sorted order, exact stats, and Step 11 legacy-1% view-box (`view=legacy-1pct`) on v1 `.gpt` (`checksums=none`) | 29 |
| `gpstiles version` / `gpstiles --version` | Print `gpstiles <version>` on stdout and exit 0 | 24 |

**Output file writes** (`import`, `build`, `render`, updated step 19)

| Rule | Value |
|---|---|
| Temp file & parent folder | Open the output's parent folder upfront before input work (`O_RDONLY \| O_DIRECTORY`, refusing folders, symlinks to folders, `.`, `..`, and trailing `/`), create `OUT.tmp-XXXXXX` inside that folder fd (`openat` + `O_EXCL`), check input/output aliases against that fd, and keep it through `renameat` / `unlinkat`, default build run files, and directory `fsync`. Existing target permissions are read through the pinned folder (`fstatat(..., 0)`), so replacing a symlink to a `0600` file preserves `0600` |
| Sync order | `fflush` → POSIX `fsync(2)` on the temp file → `fclose` → `renameat` (a fatal signal before it removes the temp file) → POSIX `fsync(2)` on the parent folder fd |
| Error policy | Any file `fsync` error aborts before `renameat`, removes the temp file, and leaves any existing output untouched. On the parent folder fd, `EINVAL` / `ENOTSUP` / `EOPNOTSUPP` (filesystems without directory `fsync`) are tolerated; `EIO` / `EROFS` / `EBADF` / other errors exit 1 (`written, but directory sync failed`) after `renameat` |
| macOS scope | Uses portable POSIX `fsync(2)` rather than Darwin-only `F_FULLFSYNC`: survives process kills, and on Linux flushes drive caches where the filesystem does; on macOS, an OS crash or sudden power loss can still lose or reorder writes handed to the drive |

### 9.2 HTTP endpoints

| Endpoint | Returns | Step |
|---|---|---|
| `GET /` | Map page (address and areas: below) | 6, 28, 42 |
| `GET /api/datasets` | JSON: every served dataset with id, `"format":1\|2`, count, bounds, start view, optional `"v"` (32-char lowercase hex dataset+render fingerprint, `.gpt2` only), and optional `"time":{"min","max","step","bits"}` (omitted when untimed; in data that know their points' seconds, `min` and `max` are exact, and `"grid"` says where the first time step begins). Points with values have `"columns":[{"name":"speed","decimals":1,"from":0.0,"to":102.2},{"name":"type","names":8}]`, and `"tracks":"ship"` if there are any by the names of that column. `"basemap"` only with `serve --basemap` (below) | 5a, 21, 24, 28, 42, 49, 50, 51 |
| `GET /api/datasets/{id}` | JSON: one dataset, the same as its entry in the list: `"format":1\|2`, count, bounds, start view, max zoom, optional `"v"` (`.gpt2` only), `"time"`, `"columns"` and `"tracks"` | 5a, 21, 24, 28, 49, 50, 51 |
| `GET /metrics` | Prometheus text exposition (`text/plain; version=0.0.4; charset=utf-8`, `Cache-Control: no-store`, `If-None-Match: *` → `304 + no-store`), rendered inline on the reactor without waiting on worker pools or blocking mutexes. `gpstiles help metrics` lists what there is | 27, 52 |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=S&t1=S][&where=TEXT][&max=N][&v=FP]` | 256×256 heat-map tile of dataset `{id}`; strict query allowlist (`t0`, `t1`, `t0b`, `t1b`, `where`, `max` in `1..UINT64_MAX`, `v` 1–32 token; unknown keys and empty `&` segments → `400`); headers `X-Points`, `X-Snapshot`, `ETag` (`.gpt2` strong `ETag` folds `max` via `server_tile_etag_fmt()` and evaluates inline on the reactor once CRC-verified in the current `fstat()` generation, with `If-None-Match: *` staying on the worker path), `Cache-Control: private, max-age=31536000, immutable` on matching healthy `.gpt2` `?v=<fp>` (`200`, `HEAD`, `304`, reactor-inline `304`), `private, no-cache` on mismatch/absent/v1/mid-render `ctime` downgrade, `500 + no-store` on corrupt/mutated files | 5a, 21, 22, 27, 28, 50 |
| `GET /tiles/{id}/{z}/{x}/{y}.counts[?t0=S&t1=S][&where=TEXT][&of=COLUMN][&v=FP]` | The same tile as 65,536 exact numbers ([FORMAT.md](FORMAT.md) section 5), with the same headers; what the map page asks for since step 46. With `of` only the points that have a value there, and beside each pixel's number of them their sum (section 5.3), or how many different names they have if the column is one of names | 33, 46, 50, 51 |
| `GET /api/datasets/{id}/count?(bbox=w,s,e,n\|poly=lon,lat,...)[&t0=S&t1=S][&where=TEXT][&snapshot=V]` | JSON: exact count in a box or polygon (optionally in a window of time, and only of points that fit `where`, see below); `ETag`, `Cache-Control: private, no-cache`; at most three quarters of the threads count, a tile with `where` or `of` among them, so heavy counts never starve a map's tiles (§7.4) | 7, 21, 22, 27, 37, 42, 50, 52 |
| `GET /api/datasets/{id}/values?[of=COLUMN][&by=CATEGORY[&limit=N]\|&every=SECONDS][&where=TEXT][&bbox=w,s,e,n\|&poly=lon,lat,...][&t0=S&t1=S][&format=json\|csv][&snapshot=V]` | JSON or CSV: how many points there are and what a column's numbers add up to, or how many different names they have, once, or for each name of a category, or for each span of time (rules: below). Shares the workers of `/count` | 50, 51 |
| `GET /api/datasets/{id}/histogram?(bbox=w,s,e,n\|poly=lon,lat,...)&bins=64\|128\|256[&snapshot=V]` | JSON: time-binned counts in a box or polygon from top Wavelet Matrix levels (`bins`, `active_bins`, `t_epoch`, `t_step`, `t_max`, `max_bucket`, `bin_buckets`, `bin_seconds`, `total`, zero-padded power-of-two `counts` with `Σ counts == total == /count`); bins begin at multiples of their length on the file's time grid, so `t_epoch`, where the first one begins, can be before the first point, and `max_bucket` counts from there; rejects untimed datasets, missing/unsupported `bins`, and `t0`/`t1`/unknown keys (`400`); shares the workers of `/count` (`pool="count"`, `route="histogram"`) | 28, 37, 42 |
| `GET /api/datasets/{id}/export.csv?(bbox=w,s,e,n\|poly=lon,lat,...)[&limit=N][&t0=S&t1=S][&where=TEXT][&include_time=1][&include_values=1][&order=track[&every=SECONDS]][&snapshot=V]` | CSV `lon,lat` rows (and `time_utc`, and the points' values) in the box or polygon, or with `order=track` name by name, for which no place has to be named (rules: below), at most `limit` (1 to 1,000,000, default 1,000,000; a polygon that has more than 65,536 rows then is refused, 422, but not with `order=track`: these rows are never in memory together); headers `X-Total-Points`, `X-Rows`, `Cache-Control: no-store`; runs on an isolated 4-worker export pool (+ 4 queued slots; excess returns `503 Service Unavailable` with `Retry-After: 1`; `4096 B/s` byte-rate floor aborts tricklers so exports never pin workers) | 8, 21, 22, 27, 37, 42, 50, 51 |
| `GET /api/datasets/{id}/zonal` | JSON: the sets of zones that have tables beside the data: `{"id","zones":[{"name","zv","count","bytes"},…]}` | 48 |
| `GET /api/datasets/{id}/zonal?zones=SET[&t0=S&t1=S][&every=SECONDS][&zone=ID][&format=json\|csv\|gpzone][&snapshot=V][&zv=ZV]` | How many points are in each zone (rules: below). `format=gpzone`: the zones' shapes. Shares the workers of `/count` | 48 |
| Unknown `{id}` | 404 with a short message | 5a |
| Anything else | 404 / 405 / 400 / 503 with a short message (`Cache-Control: no-store`) | 5a, 22 |

**Structured stderr diagnostics (step 24):** every HTTP `500`/`503` response but that of `/healthz`, every CSV export that breaks off or is too slow, every answer that is given up because its client is behind (step 52), and every new `.gpsm` that is refused (step 38) enqueues one sanitized printable-ASCII line onto a bounded 64-slot non-blocking logger queue drained by a dedicated thread: `gpstiles serve: ts=YYYY-MM-DDTHH:MM:SSZ status=500|503|200 route=tile|count|export|... dataset=<id> [z=Z x=X y=Y] reason="<msg>" [detail="<gpt2/wm detail>"] [dropped=N]` (`status=200`, as the headers were sent before: `reason="stream_aborted"` or `"slow_client"` for an export, `"answer_given_up"` for another answer; `dropped=N` appears only if the queue overflowed while stderr was stalled).

**HTTP/1.1 connections & caching** (step 22): a single `poll()` reactor manages up to 1,024 concurrent sockets (§7.4), reading headers incrementally, writing non-export responses non-blockingly via `writev()` + `TCP_NODELAY`, and dispatching parsed requests to a pool of threads (§7.4) for everything but exports, and to an isolated 4-thread export pool (4 reactor-polled waiting slots with hang-up/timeout detection). Persistent HTTP/1.1 keep-alive connections handle up to 100 requests per socket (except `/export.csv`, which always closes with `Connection: close` and does not pipeline) with a `min(timeout, 2)` s idle close, one optional leading CRLF (RFC 9112 §2.2), pipelined-byte preservation, and strict request-smuggling rejection (`Transfer-Encoding` or duplicate/non-zero `Content-Length` on `GET`/`HEAD` → `400` + close; well-formed unsupported methods like `POST` with body → `405` + `Allow: GET, HEAD` + close). All responses carry `Date`. Cacheable routes (`/`, `www/*`, `/api/datasets*`, `/tiles/*`, `/count`) emit strong 128-bit content-hash `ETag`s and `Cache-Control: private, no-cache`, honoring strict RFC 9110 weak `If-None-Match` (`"*" / #entity-tag`) → `304 Not Modified` only after verifying data integrity (corrupt `.gpt2` / WM reads still return `500` with `Cache-Control: no-store`); `/export.csv` also honors standalone `If-None-Match: *` → `304` (`Cache-Control: no-store`) after box validation.

**Box rule** (count, export, hover and the Python checks all use it)

| Rule | Value |
|---|---|
| Bounds | `bbox=w,s,e,n` turned into world units with the point encoding (§9.4): `x0 = x(w)`, `x1 = x(e)`, `y0 = y(n)`, `y1 = y(s)`, except that an edge at longitude 180 is the world's east edge, x = 2³² − 1 (a point at 180 is stored as x = 0, §9.4) |
| Inside | A stored point (x, y) is inside if `x0 ≤ x ≤ x1` and `y0 ≤ y ≤ y1`. Edges included |
| Shared edges | A point exactly on the edge two boxes share counts in both |
| Rejected (400) | `w > e` (no boxes across the ±180 line), `s > n`, values outside the valid input range, NaN |

**Polygon rule** (`poly=`, step 37; the same code answers `count --poly`, HTTP and the browser reader)

| Rule | Value |
|---|---|
| Corners | `poly=lon,lat,lon,lat,...`: 3 to 64, joined by straight lines on the map, the last with the first. Each is turned into world units like a box edge |
| Inside | Exactly as PostGIS's `ST_Covers` decides on those whole numbers: inside, or on a side or corner |
| Rejected (400) | Sides that cross or touch, fewer than 3 corners, two corners in the same world unit, three neighbouring corners on one line, wider than 180°, values outside the valid input range |
| Too much work (422) | More than 64 corners or 3,199 bytes of text, or more work than the limits of step 37 allow. Never a part of the answer. The limit on bytes read counts only what isn't in the cache; with an empty cache it was never the one that decided in 300 polygons of all sizes on 1.2 billion ship positions and 668 million taxi pickups and dropoffs |
| Python | also takes a closed ring, whose last corner repeats the first, as in GeoJSON. Everywhere else that is two corners in one world unit (400) |

**Snapshot rule** (`snapshot=V`, step 42)

| Rule | Value |
|---|---|
| V | The dataset's `v` in `/api/datasets` of the same server or browser reader: 32 lowercase hex digits, others for other data and for a program that draws other pictures. A `.gpt` has none (400). Up to 32 letters, digits, `-` and `_` are taken for a version, though perhaps an old one (409); any other text is refused (400) |
| Meaning | The answer comes from exactly that version, or it is `409` with `the dataset's version is now V2` and `Cache-Control: no-store`. A request is answered from the version that was current when it came, even if data is added while it waits for its turn or while an export is sent |
| Order of checks | The other parameters and a box, then the form of `snapshot` (400), a damaged file (500), the version (409), and a polygon's shape at last (400 or 422) |
| Each answer says its version | Tiles, counts, values, histograms, hotspots and zones have the header `X-Snapshot: V`, also a `304` and an answer to `HEAD` (step 46). A `.gpt` has none. Pages of other servers may read it, if they may read the answer (`Access-Control-Expose-Headers`) |
| The page | asks for all its counts and histograms with the version it shows, and looks at the version of each tile. After a `409` or an answer of another version it reads `/api/datasets` again, until it gets an answer, and gets everything anew: tiles, areas, view, histogram and the pixel under the pointer. So numbers side by side are always from the same data. Its export link has no version, and the server's limit instead of the count: it gives the rows there are when it is clicked |

**Zone rule** (`/zonal`, step 48; `gpstiles zones` and the browser reader answer with the same code)

| Rule | Value |
|---|---|
| Inside | As for a polygon, exactly as `ST_Covers` decides on the corners' whole numbers. A polygon's holes are outside, a hole's border inside. A zone can have any number of polygons |
| Bins | One for the whole window; with `every=SECONDS`, which must be a multiple of the data's time step, as many as there are: the first one begins at the first time step that isn't before `t0`, the last one ends with the last step that isn't after `t1`. (With hours in the data and `t0` at 10:20 it is 11:00, which is also what `start` says. But if the data know their points' seconds, a window means exactly what it says, and the table can't count part of a step. So a window that cuts one between the first and the last point's time is refused, 422, and with `every` also any other `t0` that isn't the first second of a step. Before the first point nothing is cut off: there `t0` may lie in the middle of that point's step, and `start` is the first second of this step, earlier than `t0`.) Without `t0` and `t1` they begin at the first point's time step. The window follows the time rule below |
| One zone | `zone=ID`, escaped like any text in an address. A `+` is a space there, because `URLSearchParams` and Python's `urllib` write one so; a plus is `%2B` |
| Answer | `points`, `in_any_zone` and `in_several_zones` for each bin, and for each zone its id, its name and `points` for each bin. As CSV: `zone,name,start,points` |
| Versions | `zv` is the version of the zones, as `v` is that of the data. Each is a demand, and a `409` names the current one. An answer to a question with both, `snapshot=` and `zv=`, may be kept for ever |
| Limits | 4,096 zones, 16 MiB for a `.gpzone`, 262,144 numbers in one answer (422), and 134 million numbers in a table: `gpstiles zones` says so before it begins |
| No table (404) | The message says which file is missing and that `gpstiles zones` makes it. The same if it was made from other data or other zones |

**Value rule** (`where=`, `of=`, `/values`, step 50; the same code answers `count --where`, HTTP, the library and the browser reader)

| Rule | Value |
|---|---|
| Conditions | `where=COLUMN:VALUE,VALUE,…;COLUMN:…`, up to 1,000 bytes. A point fits if each column that is named has one of its values. A value is a name, a number, a range `5..12` with both ends in it, `5..` or `..12` with one, `any` for any value, or nothing (`type:` or `type:,Tanker`) for "none" |
| Names | as they are in the data. In a name `%2C`, `%3B` and `%25` stand for `,`, `;` and `%`, and `%61ny` for a name "any". In an address all of this is escaped once more, like any text there: a `+` is a space in it, and a plus is `%2B` |
| Refused (400) | A column that the points don't have, a column twice, a name that no point has, a range from above to below. A number that no point has, or one outside of the column's range, is no mistake: nothing fits |
| Numbers | `points`; and with `of=`, a column of numbers: `with_value`, `sum`, `avg`, `least`, `most` of the points that have one. All of them are exact. Only the average is rounded, to six digits more than the column has, halves away from zero. Without any value the sum is 0 and the others are `null` |
| `of=` a category | (step 51) `with_value`: the points that have a name, and `different`: how many different ones. Exact, too. Those of two groups can't be added up, because a ship can be in both |
| `by=` | One group for each name that points have, in the order of the names' bytes, and at the end one with the name `null` for the points without |
| `limit=` | (step 51) Only with `by=`, 1 to 65,536: so many names, those with the most points first, or with `of=` those with the most points that have a value; among those with as many the names' order. If there are points without a name, their group comes last, in addition. As JSON the answer also says how many groups there are, `groups_in_all`, and how many names, `different`. Without `limit`, more than 65,536 groups are refused (422) |
| `every=` | One group for each span of so many seconds, also for those without points. The first one begins at `t0`, or without a window at a multiple of `every` since 1970: days begin at midnight (UTC). At most 65,536 of them, of 2³⁶ seconds at most (400). As everywhere, a point's time is the one that the file knows (time rule, below) |
| Place | All points, if neither `bbox` nor `poly` is there |
| Too much work (422) | More than about four seconds of a processor. The estimate comes first where the program can make one, so such an answer is quick. A `--by-time` file (§5.7) needs far less work for a short window |
| Order of checks | As for a snapshot, and at last the columns and names (400) |
| Kept by a browser | An answer to a question with `snapshot=V`: for ever |

**Track rule** (`order=track` of `/export.csv`, step 51; `gpstiles export --by-track`, the library, Python and DuckDB list the same rows)

| Rule | Value |
|---|---|
| Rows | Name by name, in the order of the names' bytes, first the points without a name; each one's by time, then by place. The place, the window and `where` say which points count, as everywhere. `where=ship:367488370` is one ship, and costs no more than its points |
| `every=` | Of each name only the first point in each span of so many seconds. The spans begin at `t0`, or without a window at a multiple of `every` since 1970. `X-Total-Points` still says how many points there are |
| No place | is needed: without `bbox` and `poly` it is the whole world |
| Refused (400) | if the file has no tracks, or not all segments of a `.gpsm` have them for the same category; `every` without `order=track` |
| Too much work (422) | Where more has to be looked at than names (a place, a time, values, `every`), the points that have to be read for it are work. They are counted once before the first row, and if that takes more than about four seconds the question is refused |

**Base map** (`serve --basemap`, step 42)

| Option | The page | `/api/datasets` |
|---|---|---|
| none given | OpenStreetMap | no `"basemap"` |
| `URL` | tiles of `http(s)://HOST[:PORT]/PATH` with `{z}`, `{x}` and `{y}` once each and no `#`. The page's Content-Security-Policy allows this host only. The credit on the map is `--basemap-credit` (plain text, up to 200 bytes) or the host | `"basemap":{"url":…,"credit":…}` |
| `none` | a plain dark background, no switches for it, and no request to any other host | `"basemap":null` |

**The page's address and areas** (steps 28 and 42): `#id/z/lat/lon[?t0=S&t1=S[&t0b=S&t1b=S]][&contrast=1][&box=w,s,e,n | &poly=lon,lat,...][&palette=NAME][&top=PERCENT][&least=POINTS][&where=TEXT][&of=COLUMN[&sum=1]][&track=NAME,NAME,...][&zones=SET[&heat=1][&km2=1][&zone=ID]]` brings back what was on screen; with `box=` in it, `poly=` is ignored. `palette`, `top` and `least` are the colors (step 46); one that makes no sense is as if it weren't there. `zones` is the set of zones that is shown, over the heat map with `heat=1`, by points per square kilometer with `km2=1`, and `zone` the chosen one (step 48). `where` and `of` choose the points and the column that the map is about, and `sum=1` its sums instead of its averages (step 50, §9.8). `track` names up to four whose tracks are drawn, written as in `where` (step 51). A shape is drawn in the copy of the world whose middle is nearest to that of the map. A polygon drawn by hand gets six decimals, its corners moved into −180..180 all together and its latitudes kept within ±85.0511. The page doesn't send one that crosses the 180° line: it asks for one on each side. It exports at most 65,536 rows of a polygon and 1,000,000 of a box, as the server allows. Its area is the one on the sphere inside straight map lines, R² ∮ sin(lat) dlon.

**Time rule** (step 21: CLI `--t0`/`--t1`, HTTP `?t0=&t1=`, and browser Time Slider)

| Rule | Value |
|---|---|
| A point's time | In data built with `--seconds` (step 49, §5.10) or `--tracks` (step 51) its timestamp. In all others the beginning of its time step, `q(b)` below. It is also the time that exports, the library, Python and DuckDB give for it |
| What counts | Every point with `t0 ≤ time ≤ t1`. The page therefore asks up to the last second of the last step that it shows, which gives the same answer for both kinds of data |
| Quantization | Each imported timestamp `ts` (signed UTC Unix seconds in `[-62135596800, 253402300799]`) is bucketed at build time to `b = floor((ts - t_epoch) / t_step)` (`t_epoch = min(ts)`, `b ∈ [0, 65535]`, `wm_bits ∈ [1, 16]`), representing quantized instant `q(b) = t_epoch + b × t_step` |
| Match predicate, without the seconds | A query `[t0, t1]` (`t0 ≤ t1`) is an **inclusive closed interval over quantized instants `q(b)`**: `lo = (t0 ≤ t_epoch) ? 0 : ceil((t0 - t_epoch) / t_step)`, `hi = min(floor((t1 - t_epoch) / t_step), max_bucket)`. Guarantees exact partition additivity `count([a, m]) + count([m+1, b]) = count([a, b])` for every integer cut `m`, exact-to-the-second matching when `t_step = 1`, and unfiltered fast-path bypass when `lo = 0` and `hi = max_bucket` |
| Tile color scale | By default (no `max` query param), time-filtered tiles color against the dataset's unfiltered `max_pixel_count[zoom]` so brightness stays comparable across windows; step 28 adds an opt-in validated `?max=N` parameter (folded into `ETag`) for seam-free window-width contrast normalization (approved 2026-12-17) |
| Rejected (400 / CLI exit 2) | Only one of `t0`/`t1` supplied, `t0 > t1`, non-integer / out-of-`int64` values, bare keys, duplicate keys, or any `t0`/`t1` on a dataset without a time index |

**Dataset ids**

| Rule | Value |
|---|---|
| Id | The file name without `.gpt` or `.gpt2`: `data/build/tdrive.gpt` or `data/build/tdrive.gpt2` → `tdrive` |
| Allowed characters | `a–z 0–9 - _`, 1 to 32 long. Anything else → `serve` refuses to start and says which file |
| Duplicates | Two files with the same id (including `foo.gpt` and `foo.gpt2`) → `serve` refuses to start |
| How many | Up to 32 files. v1 `.gpt` files are memory-mapped; v2 `.gpt2` files pin only their compact directory and read blocks on demand via `pread()` (never `mmap`) |
| Default on the page | The first file on the command line |

### 9.3 File formats

The frozen, authoritative byte-level specification for `.pts` (untimed & timed `GPSTPTT\0`, plus `import --raw`), `.gpt` (v1), and `.gpt2` (v2, `FOR-64`, sparse Morton pyramid, and `GPSTWM1\0` Wavelet Matrix) — along with strict rejection rules, golden vectors (`tests/golden/format/`), and the independent stdlib Python reference decoder (`tools/format_ref.py`) — lives in **[`docs/FORMAT.md`](FORMAT.md)**.

Summary of formats:
- **`.pts`** (output of `import`): untimed raw little-endian `uint64` Morton codes (`8 × N`), or timed 36-byte `"GPSTPTT\0"` header + `16 × N` `(uint64 code, int64 ts)` records (`36 + 16 × N ≡ 4 mod 8`). With values (step 50): a 60-byte header, `24 × N` records with one more number, and the list of columns.
- **`.gpt`** (v1 legacy flat format, step 3a): 256-byte `"GPSTILE\0"` header + `N` sorted `uint64` Morton codes (memory-mapped, no block checksums).
- **`.gpt2`** (v2 out-of-RAM compressed format, steps 20–21): 512-byte CRC-checked `"GPSTILE2"` header → `FOR-64` superblocks (per-block CRC-32) → sparse dense-tile pyramid (Morton LEB128) → directory → pyramid index → up to four optional sections, named in the header (the points in the order of time, §5.7, their seconds, §5.10, their values, §5.11, and the points name by name, §5.12) → optional 64-byte-aligned `"GPSTWM1\0"` Wavelet Matrix (per-4 KiB chunk CRC-32 + `prefix1` continuity). Strictly read via `pread()` (zero `mmap`); any CRC mismatch, unknown flag/version, non-zero reserved byte, or non-canonical encoding fails closed.
- **`.gpzone`** (step 48): zones as `python -m gpstiles.zones` writes them: ids, names, and corners on the map's grid.
- **`.gpzt`** (step 48): the points of each zone at each time step, for one `.gpt2` and one set of zones (§5.9).

### 9.4 Point encoding

| Value | Encoding |
|---|---|
| Valid input | `-180 ≤ lon ≤ 180` and `-85.05112877980659 ≤ lat ≤ 85.05112877980659` (both ends included). Anything else is out of range |
| World x | `floor((lon + 180) / 360 × 2^32)`. lon 180 → x = 0, the same line as −180 (T-Drive has one such row). Any lon below 180 stays at most 2^32 − 1 (lon + 180 can round up to 360) |
| World y | Web Mercator, `0` = north edge. Clamped to `2^32 − 1` so the south edge (lat −85.05112877980659) still fits in 32 bits |
| Z-order code | x in even bits, y in odd bits → 64 bits |
| Precision | ~1 cm (finer than GPS) |
| Tile of a point at zoom z | top `2z` bits of its code |

### 9.5 The C library (step 43)

`make lib` compiles the same sources into `build/lib/libgpstiles.a` and a shared library. Its interface is one header of 23 functions (one of them from step 44, four from step 50, one from step 51), [`include/gpstiles.h`](../include/gpstiles.h), which is also its manual: open, count, histogram, quantiles, tile counts, sums and averages of the points' values, how many different names, and scans that several threads read together, by place or name by name.

| Promise | How it is kept |
|---|---|
| **A guest** in somebody else's program: no threads of its own, no signal or exit handlers, no output | `GPSTILES_LIB` makes `parallel_run()` and `parallel_answer()` work on the calling thread. A test reads which system functions the library imports |
| **Leaves nothing behind**, so `dlclose()` is safe | A call borrows its context (`threadctx`) from the dataset and gives it back; a scan handle has its own. The one pthread key goes with the last dataset. Batches and schemas of an Arrow stream are released by the library's code, so they come first |
| **The same answers** as the server | It calls the same functions with the same limits. `effort` multiplies those for a polygon, for a question about values and for a scan as tracks (§5.12). Two of the server's limits are none here: the most rows that an export may have, for a scan, and the 65,536 names that one answer may have (§5.12) |
| **Any edges, any quantiles, exactly** | `wm_order_many()` goes down the time index once for many questions: how many rows are earlier than bucket b (a histogram), or which bucket has the r-th earliest row (a quantile). If the points' seconds are known (§5.10), an edge within a step is one more question of the same walk: at its end the seconds of that step's rows are read once, for all edges in it. It keeps at most 65,536 runs of rows in memory. A histogram of a place with more takes them a part at a time and adds up. Quantiles can't be added up, so then it asks a few of them at a time, or, if the runs are short, looks at the time of every row, which is faster |
| **Rows for many threads**, each exactly once, with the point's number in the dataset | A plan lists chunks of up to 4,096 rows of one superblock, already without those that have no row in the time window. Handles take pieces from one counter: neighboring chunks of one file, up to 4,096 of them, for which at most 262,144 rows are read. The times of a piece are read together, level by level down the index: chunk by chunk takes about ten times as long. A scan as tracks (§5.12) has no such plan: its handles take turns, so several threads aren't faster than one, and a row's number is its place in this scan |
| **Damage is never answered from** | An error in one handle ends the scan for all of them with the same message |
| **New data are easy to notice** | `gpstiles_open()` with `known`, a dataset that is open: if the path still leads to its file, it gives that one back in microseconds and reads nothing. Otherwise it opens the new file. A dataset itself never changes |
| **A file that changes while it is checked** isn't called sound | Sizes and dates are compared before and after. Linux dates changes by a clock that ticks every 1 to 10 ms, so `gpstiles_verify()` and `gpstiles verify` wait for the next tick before they read (`tilefile_stat_settle()`) |
| **Memory has a limit** | A polygon and a question about values have the server's limits, times `effort`. For histograms, quantiles and scans the edges of a box can cut the points into at most 4,194,304 runs. Two things grow with the answer. A scan's plan: 16 bytes for each chunk of up to 4,096 rows, so 4 MB for a billion. And the different names of several groups: 8 bytes or more for each pair of a group and a name, of which there may be 8,388,608 times `effort` |

Symbols other than `gpstiles_*` are hidden, in the static library too: it holds one object that has been linked already.

### 9.6 Arrow, Python and DuckDB (step 44)

Three ways into the library for people who don't write C. None of them starts a server, and none has its own idea of what a place or a time means: they hand the question to the library.

| Way in | How | What to know |
|---|---|---|
| **Arrow stream** (`src/arrow.c`) | `gpstiles_scan_to_arrow()` turns a scan into an `ArrowArrayStream`, the C interface that Polars, PyArrow, DuckDB and many others read. Columns: `lon`, `lat`, `time`, `x`, `y`, `row`, `geometry` (GeoArrow points), and the points' values: numbers as `int64`, or with decimals as the nearest `float64`, names as a dictionary | The file is compressed, so rows are decoded into new arrays, which then belong to the reader: no copy after that. They stay valid when the scan, the dataset and the file are gone, as long as the library stays loaded. `time` carries the file's time step as metadata, because times are rounded down to it |
| **Python** (`python/src/gpstiles/_lib.py`) | `ctypes`, so one wheel serves every Python version. `gt.open(path)` answers `count`, `measure` (sums and averages of values), `histogram`, `quantiles`, `tile`, `rows` and `tracks` in this process; `rows` is an Arrow stream, or arrays filled by several threads | The program is in the wheel too: `serve()` and `show()` still start it. After `fork()` a child opens the file anew |
| **DuckDB** (`duckdb/gpstiles_extension.c`) | DuckDB's stable C interface: one file for DuckDB 1.2 to 2.x. `gpstiles_scan`, `gpstiles_measure`, `gpstiles_count`, `gpstiles_quantile`, `gpstiles_histogram`, `gpstiles_tile`, `gpstiles_info`, and `FROM 'ships.gpt2'` | Place, time and conditions on values are parameters (`bbox :=`, `t0 :=`, `filter :=`), and so is the order name by name (`by_track := true`), because the interface gives an extension no `WHERE` conditions. A question about the same file finds it open again: up to 32 idle files stay open (a `.gpsm` counts with its segments), with one cache of 256 MiB. Each call looks whether the path still leads to that file (`known`), and answers from one version of it, also in a statement that was prepared long ago. If a new version of the file has other columns or names, a statement prepared for the old one is refused by DuckDB 1 and bound anew by DuckDB 2. Values are `DECIMAL`, `BIGINT` and `ENUM`, so no sum is rounded. Not signed by DuckDB, so it needs `-unsigned` |

A scan by place decodes only what is asked for: without `lon`, `lat`, `x`, `y` and `geometry` it reads no positions, and without `time` it reads times only to find the points of a time window. So `count(*)` over a whole file reads neither. A scan as tracks (§5.12) always reads each point's time, place and values, whatever is asked for.

### 9.7 Data on a web server (step 45)

`python3 tools/site.py site/ ais.gpsm taxis.gpt2` makes a folder for any web server or object storage: the page with the browser reader (`make wasm`), the data, and beside each dataset its sidecar. No program of ours runs there. The browser fetches parts of the files (HTTP `Range`) and computes every answer itself.

![Sequence diagram](diagrams/DESIGN-d7-85e05d10.png)

<details><summary>Diagram source (mermaid — sequence diagram)</summary>

```mermaid
sequenceDiagram
  participant P as Map page
  participant R as Browser reader
  participant S as Any web server
  P->>R: how many ships here, that week?
  R->>R: run 1 notes 6 pieces that aren't here
  R->>S: asks for all 6 at once
  S-->>R: 6 pieces, each checked by its CRC-32
  R->>R: run 2 notes 9 more
  R->>S: asks for all 9 at once
  S-->>R: 9 pieces
  R->>R: run 3 has everything
  R-->>P: the exact number
```

</details>

| Part | Job |
|---|---|
| The sidecar, `ais.gpsm.gpri` ([FORMAT.md](FORMAT.md) section 7) | The indexes of all files of a dataset, cut into pages with a CRC-32 each: of about 4 KiB, larger ones for large data. Its first 128 KiB open the dataset; if the points have values, the list of their columns is read from the data, too |
| `src/remote.h`, `wasm/remote.c` | What the C code does where a piece isn't here |
| `wasm/worker.js` | Asks the C code again until an answer is whole |
| `wasm/remote.js` | Fetches: asks for all pieces at once, up to 100 at the same time. Joins neighbors, and more distant ones if there would be over 48 requests. Tries again, and keeps pieces in the browser |
| `wasm/sw.js` | Hands the map's questions to the worker. A click on an export leads to `gpstiles-answer?tab=…` in the page's own folder, so it is clear which tab's data are meant |
| `wasm/pixels.c` | Counts a view from the pixels of its tiles |
| `wasm/page.py` | Writes the two pages: they work in any folder, and say themselves which scripts may run (Content-Security-Policy), because a web host doesn't |

**How a run gets on without the data.** The C code never waits. Where a piece is missing, it notes that and goes on with content that could stand there. So one run finds most of what a question needs, not just the first piece: in the time index it follows both ends of an interval down all levels. Within a run a file looks like one consistent file, whose pieces are real or made up, but always the same. If anything was missing, the run's result is thrown away. The answer comes from a run that had only real pieces, and each of them has passed its CRC-32. Nothing waits in a thread or shares memory, so the web server needs no special headers.

**Only what the answer needs.** An export looks up a row's time only as far as it takes to see whether the window has it, and all of it only with `include_time=1`. It starts with as many points as rows are wanted, but at most 256, and then takes twice as many each time. A window up to the end of the data, "the last seven days", needs only its start looked for. The server does the same, but not ship by ship (`order=track`): there it reads each row's second. Pieces of the data that were checked stay unpacked in a cache of 64 MiB, never made-up ones.

| If | Then |
|---|---|
| A piece has the wrong CRC-32 | The reader names that piece, and it is fetched again, up to 3 times. Then the dataset is opened again, because the file may have been replaced. If that doesn't help, the question fails (500) |
| The data are replaced while a page is open | A question that needs nothing new is still answered from the old data. Any other one finds that the old index doesn't fit the new data, and the dataset is opened again. No answer mixes the two, and no frame of the time slider. Only after the map was moved a new tile can be newer than its neighbors, until the page has read the new version. ETags aren't compared: servers and caches change or drop them, and every byte has a CRC-32 anyway |
| The server is busy (429, 5xx), or can't be reached | 5 tries with longer and longer pauses, then 503 |
| It says nothing | A request without an answer, or with less than 1 KB in 20 seconds, is given up: 3 times, then 504. Requests that wait for their turn behind others to the same server aren't taken for silent |
| It breaks off in the middle | What came is kept, and the rest asked for. If it goes silent there 3 times, 502 |
| It can't send parts of files | A dataset with up to 64 MB in all its files is fetched whole, each file once for all questions, and a larger one refused |
| One of several datasets is slow | After 3 seconds the page shows those that are open, and the others when they come |
| There is no sidecar, it doesn't fit the data, or a part of it stays wrong | The files are opened from their own indexes: first all headers, then all indexes, with the lists of columns if there are values, then a look into each time index. That takes 0.3 seconds for T-Drive's 10 million points, 5 seconds for 1.2 billion ships |
| So the names of the zones are missing, which only the sidecar has | They stand at its start. If that is right, they stay. Otherwise each question about zones looks for the sidecar again, at most once a second |
| One question needs more than 64 MB | 422: ask about a smaller place or a shorter time |
| Many questions at once need more than 256 MB of memory | The oldest goes on, the others wait until it is done |
| The page has moved on | Requests that nobody waits for any more are stopped, but a file that comes as a whole is finished: the next question needs it, too |

| What the page shows | Where it comes from |
|---|---|
| Count and hotspots of a view | The pixels of the tiles that it shows anyway: a view is made of whole pixels. A box or polygon that somebody draws is counted exactly at its edges, as everywhere |
| Timeline | Of all points, which lies ready in the sidecar. Of a box, if one is drawn |
| Zones | Tables that lie beside the data go along, and the sidecar names their sets: `tools/site.py` counts them again first. The reader needs two rows and two blocks of a table for a window |
| All time | For a `.gpsm` its rollup (`gpstiles merge --rollup`), otherwise each segment |
| A week | Only the segments that it touches. So long data should be cut into weeks or months (`build --grid`) |
| A second visit | The browser's own store (Cache Storage): up to 256 MB of pieces, of which the oldest go first |

Data on another origin than the page need that server's permission (CORS): `Access-Control-Allow-Origin`, and `Range` among the headers it allows. The page opens them with `?url=https://…/ships.gpt2` and names their host. Its own host gets the visitor's cookies, so a map can lie behind a login; other hosts get none.

### 9.8 The map page paints its tiles itself (step 46)

Until step 45 the server sent pictures. Every other question about the same pixels (how many points here? in other colors? against last week?) was a new request. Now the page gets the numbers of a tile, `.counts`, and makes the picture. They take about the same bytes and the same time to make.

![Flowchart](diagrams/DESIGN-d8-855a9f9b.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  S["gpstiles serve,<br/>or the browser reader"] -->|"a tile's 65,536 numbers"| U["2 workers:<br/>check and unpack"]
  U --> K["the last 32 MiB<br/>of numbers"]
  K --> P["painter:<br/>graphics card, or a loop"]
  C["time, comparison,<br/>colors, sliders"] --> P
  P --> M["map"]
  K --> N["points in view<br/>and under the mouse"]
```

</details>

| Part | Job |
|---|---|
| `www/unpack.js`, two workers | Checks a file by all rules of [FORMAT.md](FORMAT.md) section 5 (both CRC-32s, every number, their sum and maximum), and that it is the tile and the time that were asked for. Then it puts the numbers in rows |
| `numbersOf()` in `www/app.js` | Fetches a tile, once even if two ask for it, and keeps the last 32 MiB of them: a time that was on the screen a moment ago comes back without a request. Only answers that name the version which the page shows are kept |
| `draw()`, `paintTile()`, `paintValues()` | Give each pixel its color: on the graphics card (WebGL2), or in a loop where there is none. Averages and sums always in a loop |
| `runScrubFrame()` | The timeline: gets all tiles of the next time, then paints them at once |

| What needs no request any more | How |
|---|---|
| Points under the mouse, also before → after in a comparison | one number of the tile, or two |
| Points in view | the sum of the pixels on the screen, equal to `/count` for that box |
| Other colors, hiding thin traffic, lifting faint streets | painted again from the same numbers |
| The half of a comparison that didn't move | it is still here: only the window that moved is fetched |

**The map shows one time of one version, never a mixture.** If it isn't the one that is set, everybody can see that.

| When | The map |
|---|---|
| The time changes | keeps its picture until all tiles on the screen are here for the new time. Then they change in the same frame; while it plays, the time written under the map changes with them |
| That takes more than a second, or one of the tiles can't be had | turns pale, and a sentence on the card says why. The server answers for the points in view and under the mouse |
| The same while it plays | keeps its colors, because the time written under it is still its own; the card says "Loading…" |
| It is moved meanwhile | gets new tiles for the time of its picture, so two times never lie side by side |
| Data are added on the server | gets answers with another `X-Snapshot` (§9.2) and shows none of them. The page reads `/api/datasets` again and gets everything anew |
| An answer doesn't say its version, because a proxy drops the header | takes it only if it may be kept for ever (`immutable`): the server says that only of the version in the address |
| Two servers behind one address disagree | tries it six times, then says so and stops asking |

**The colors are the server's.** The loop computes the same formula as `src/render.c`, so its pictures equal the PNG tiles bit for bit. The graphics card looks the color up in a table: exact up to 4,095 points in a pixel and for every comparison; above that, one of red, green and blue may differ by 1 of 255.

| If | Then |
|---|---|
| There is no graphics card, or one that only the processor imitates | The loop paints |
| The card is lost (the computer slept, its driver was restarted) | A new one is asked for, and all tiles are painted again |
| A tile can't be had: damaged, another one than asked for, an error, no answer within a minute | Its place is striped, with a message. It never looks like an empty place, and the server counts the view. Any move of the map asks for it again |
| A worker ends, or takes a file and doesn't answer within that minute | Its tiles are marked as missing, and the next tile starts a new worker |
| A pixel has 2³² − 1 points or more | The loop paints its tile |
| The map shows an average or a sum | The loop paints it. The server has no pictures of these |

**Zones** (step 48). If there are tables of zones beside the data, the card has a list of their sets. For the timeline a set is one more tile, with a number for each zone instead of each pixel: it changes in the same frame as the others and follows the same rules about time and version.

| Zones | On the page |
|---|---|
| Colors | On the palette's log scale. The brightest is the most points that a zone has over all times. The darkest is what a tenth of the zones stay below, but never more than a tenth of the brightest, nor less than a 10,000th. So a color means the same while it plays, as on the heat map |
| Several at one place | The smaller ones lie on top, and the smallest answers to the mouse |
| With the heat map | Only the borders are drawn |
| The list | The 20 zones with the most points take the place of "Where to look", in a comparison those that changed most. As CSV: all of them, in a comparison for window B |
| A zone that is clicked | is an area like a drawn box: its count, and its place in the address. The table answers, so its shape is never sent |

**Values** (step 50). If the points have values, the card begins with a part "Values": what a pixel says (how many points, or a column's average, or its sum if the column's range doesn't begin below 0, as it does when `import` is told no range), and which points count.

| Values | On the page |
|---|---|
| Numbers | A tile brings each pixel's points and their sum, and the page divides whole numbers, halves away from zero like the server. So every digit under the mouse and in view is right. (Where more than 2⁵¹ units are added up one may be lost, and a "≈" is in front.) Under an average or a sum only the points that have this number count, and the labels say so |
| Colors | They go by the tiles on the screen, and the legend says from which value to which. Averages: from the one that a 20th of the pixels are below to the one that a 20th are above, in even steps. Sums: on a log scale from the one that a 10th are below to the largest one, over four powers of ten at most. Numbers of points: on a log scale from 1 to the largest one |
| When the map moves | With a condition, an average or a sum the scale is measured again once the map stands still, not while it moves or plays. So one color means one value on the whole screen, but not in two different views |
| Names | A category's names are there to be ticked, with their numbers of points in view: the 100 most frequent ones, and those that are ticked already |
| Timeline | The points that fit, as bars. With an average, a line for it lies over them; with a sum, the bars are the sums. If that is too much work for the server, there is no chart of the view or of the selected area, and it says why. Data on a web server (§9.7) keep the timeline of all points |
| Areas, comparison, export, link | are about the same choice. An export has the values in columns of their own, if you want |
| Zones, "Where to look" | know only all points. So as long as zones are shown no values can be chosen, and the other way round, and "Where to look" says why it is empty |

**Tracks** (step 51). If the file has tracks, the card has a part "Who was here".

| Tracks | On the page |
|---|---|
| The list | How many different ones have points in view, in the time and under the conditions that are set, and the 100 with the most. Those that are followed have their color, and come first when the list is made anew. "Only these" doesn't shorten it: there would be nobody left to add |
| Following | A tick in the list, or a click on the map: that takes the one with the most points within 4 pixels, of the points that the map shows. Shift adds the next one there who isn't followed yet, a second click lets go. While zones are shown a click chooses a zone. Up to four at a time, in colors that color-blind eyes tell apart, and that aren't among the heat map's usual colors |
| The line | goes from point to point, in the time that the map shows, and is dashed where there was none for more than an hour (or three times the distance of the points that the page got, if that is longer). A dot with the name is at its end. While the timeline plays, the dots move, and the lines are always of the picture's own time |
| Many points | For each name the page gets at most one in a 50,000th of the time, and says how many it left out. A question that was too much work is not asked again for the same view. If the time that is shown is shorter, it gets that part again with more |
| Under the mouse | Within 8 pixels of a point of a track: who, when to the second, and the values there |
| Buttons | "Zoom to them", "Only these" (then the map, its numbers and the timeline are about them; "Where to look" still knows all points), "CSV" (their points in this time, at most 1,000,000), "Clear" |
| Link | `track=` in the page's address |

Leaflet stays: each tile is a small canvas of its own, so moving, zooming and fading work as before. The numbers of a tile take 64 to 512 KiB in memory, because they are stored in the smallest type that fits: 64 up to 255 points in a pixel, 128 up to 65,535, 256 up to 2³² − 1, 512 above. Where the map shows an average or a sum, the sums take another 256 KiB, or 512 if one of them doesn't fit into 32 bits. The page needs Chrome 103, Firefox 113, Safari 16.4, or newer; an older browser is told so.

---

## 10. Folder layout

```text
gps-tile-server/
├── AGENTS.md                rules for agents: workflow, commands, done
├── CLAUDE.md                one line: @AGENTS.md
├── Makefile                 build, check, sanitize, verify, deploy (step 0a+)
├── README.md                what it is, quick start, datasets, reference
├── docs/
│   ├── DESIGN.md            this file
│   ├── TESTING.md           test levels, answer sources, tests per step
│   ├── images/              figures
│   ├── diagrams/            rendered diagrams
│   └── steps/               TEMPLATE.md + step-N.md review package per step
├── .claude/settings.json    Stop hook for Claude agents          (step 0b)
├── .github/workflows/       CI: Linux and macOS, plain and with the sanitizers; Python packages
├── tools/                   stop-gate.sh, review.sh, pre-commit, deploy scripts, site.py (a map as a folder, step 45)
├── include/                 gpstiles.h: the C library's only header, and its manual (step 43)
├── python/, duckdb/         the Python package, and the DuckDB extension (steps 34 and 44)
├── examples/, packaging/    maps with MapLibre and deck.gl; a systemd unit for Linux
├── bench/                   scripts and results of the races and timings
├── src/                     C source (modules in section 6) and help.txt, what `gpstiles help` prints
├── www/                     map page (index.html, app.css, app.js, unpack.js) + leaflet/, compiled into the program
├── wasm/                    the browser reader (steps 36 and 45); dist/ is made by `make wasm`, NOT in git
├── tests/                   layout in TESTING.md section 5
│   ├── check.h, check.c     tiny C test runner
│   ├── unit/                C unit + random + bad-input tests
│   ├── selftest/            a suite that fails on purpose (proves the runner)
│   ├── e2e/                 Python: command line, runner self-test, real HTTP
│   ├── data/                Python + awk: the real-data checks (9 datasets)
│   ├── oracle/              Python: independent answers
│   ├── validate/            step-N.sh: each step's validation, re-run forever
│   ├── golden/              files that are right or wrong by FORMAT.md alone, and their list
│   ├── fuzz/, fault/        random bytes for every reader; memory, reads and writes that fail
│   ├── lib/, duckdb/, wasm/ the C library's contract, the DuckDB extension, the browser reader
│   └── fixtures/            small sample files with known answers
├── build/                   compiled program, test output     NOT in git
├── dist/                    release packages                  NOT in git
├── .review/                 Codex review rounds (step 0b)     NOT in git
└── data/                    NOT in git: raw/ (your downloads), build/ (.pts and .gpt outputs)
```

---

## 11. Rules and testing

### 11.1 Rules every step follows

| Area | Rule |
|---|---|
| Build | `cc -std=c11` with strict warnings treated as errors |
| Memory safety | All tests also run under AddressSanitizer + UndefinedBehaviorSanitizer |
| Dependencies | C: zlib only. Page: Leaflet 1.9.4, pinned with an integrity hash |
| Server safety | Listens on 127.0.0.1 by default · read-only · every input validated, dataset id included · size limits on requests, connections, exports and number of files |
| Bad data | Counted and skipped, never a crash |
| Tests | Each test names the bug it catches · code broken on purpose to prove tests fail |
| Answers checked against | Independent sources: OpenStreetMap tile formula, `awk` counts, brute-force counts |
| Commits | One git commit per step, after approval |
| Network | Heat tiles and data stay local. Only the base map loads from the internet |

### 11.2 Testing and the closed loop

![Flowchart](diagrams/DESIGN-d7-161a2655.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  B["Build"] --> V["make verify<br/>tests + validate"] --> R["Codex review"] --> H{"Developer<br/>approves"} -->|yes| C["Commit"] --> D["make deploy<br/>+ smoke test"]
  V -->|red| F["Fix<br/>max 3 tries"]
  R -->|findings| F
  H -->|changes| F
  D -->|smoke fails: rollback| F
  F --> B
```

</details>

| Command | Runs | Data needed |
|---|---|---|
| `make check` | Unit, random-input, bad-input and end-to-end tests | Small files in `tests/fixtures/` |
| `make sanitize` | The same tests, with memory-mistake checks on | Same |
| `make check-data` | The §12.2 checks on full T-Drive against `awk` and Python | `data/` |
| `make verify` | All of the above + every step's validation script | `data/` if present |
| Stop hook (Claude Code) | Blocks an agent from ending its turn while `make check` is red | Small files |
| `tools/review.sh N` | Codex reviews the step, read-only, fresh context | none |
| Pre-commit hook | `make check` + `make sanitize` | Same as above |
| `make deploy` | Installs as a local service on this Mac, smoke test, automatic rollback | `.gpt` files |
| `make release VERSION=x.y.z` | Package others can install + smoke test + local git tag | Small files |

Details (closed loop, test levels, answer sources, fixtures, tests per step, deploy, release): **[TESTING.md](TESTING.md)**

---

## 12. Build plan

### 12.1 Review loop (every step)

![Flowchart](diagrams/DESIGN-d8-0f884a13.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  A["Agent builds<br/>one small step"] --> P["Review package<br/>docs/steps/step-N.md"]
  P --> U{"You review code, tests, design<br/>and validate the output"}
  U -->|approve| C["Commit"] --> N["Next step"]
  U -->|changes| A
```

</details>

| Review package contains | |
|---|---|
| Design note | What + why, with a diagram |
| Code | Files changed (`git show`) |
| Tests | What each catches + proof they fail when code is broken |
| Who did what | Main agent, helper agents (e.g. independent reviewer), decisions |
| Validate yourself | Command or page + expected result |
| Not verified | Gaps, stated plainly |

### 12.2 Stage 1 steps (T-Drive)

![Flowchart](diagrams/DESIGN-d9-4b74963f.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  S0A["0a<br/>Setup: build + tests"] --> S0B["0b<br/>Loop tools: verify, hooks, review"] --> S1["1<br/>Map math"] --> S2["2<br/>Importer"] --> S3A["3a<br/>Build: sort + write .gpt"] --> S3B["3b<br/>Read .gpt: info + count"] --> S4["4<br/>Tile drawing"]
  S4 --> S5A["5a<br/>Server"] --> S5B["5b<br/>Local deploy"] --> S6["6<br/>Map page"] --> S7["7<br/>Area count + API"] --> S8["8<br/>Export"] --> S9["9<br/>Stage 1 report"]
```

</details>

**In plain English**

| Step | What we build | How we check it |
|---|---|---|
| 0a Set up | Empty project folders. One command builds the program, one runs the tests. A safety mode catches memory mistakes | The empty project builds and a do-nothing test passes · a test that fails on purpose makes the test command fail |
| 0b Loop tools | The automatic loop: a "check everything" command, the Codex review script, and guards that stop agents from finishing a turn or committing while tests fail | A test that fails on purpose is caught by every guard · Codex returns a review |
| 1 Map math | Turns a place (longitude, latitude) into "which map square is it in", plus one number used later for sorting | Central Beijing gives a square number. That same square on OpenStreetMap shows central Beijing |
| 2 Read the raw data | Reads the 8,911 taxi text files. Keeps good rows, skips bad ones (at 0,0 or impossible places) | Counts match a separate tool: 10,088,351 read · 23,357 at 0,0 · 103 impossible · 10,064,891 kept |
| 3a Sort and save | Sorts all points so points close on the map sit close in the file, and saves one file. Works even when the data is too big for memory | Built with lots of memory and with very little, both files are exactly the same · a separate Python sort matches · no leftover temp files |
| 3b Read the saved file | Opens the saved file and quickly finds the points inside any map square. Two small commands: "describe this file" and "count this square" | File says 10,064,891 points · a square's count equals its 4 smaller squares added up · Python counting the slow way gets the same number |
| 4 Draw a map square | Turns one square's points into a picture. Busier spots are brighter | Our picture next to the same OpenStreetMap square: the bright lines sit on the real roads |
| 5a Web server | A small program on your computer that answers the browser: "this square's picture", "which datasets do you have?". Serves several datasets at once | A square's address shows its picture · all of T-Drive and a small sample both show up with their own counts · broken addresses and unknown names give an error, and the server keeps running |
| 5b Local deploy | Installs the server as a background service on this Mac that starts at login. One command updates it, checks it works, and goes back to the old version if not | Before approval: a test install in a temporary folder on a free port answers, a deliberately broken version is rolled back, it survives a restart · after approval: `make deploy` → the map answers on 127.0.0.1:8080 |
| 6 Map page | The page you use: real map underneath, our heat pictures on top, a color key, a dataset switch | Looks like the mockup · ring roads and airport show up · zooming in shows single points on streets · the switch changes the map |
| 7 Count an area | Draw a box to get the exact number of points inside it. Hovering shows the count under your mouse (the same count, for a pixel-sized box). Other programs can get the same answer from a web address | A slow count that looks at every point gives the same number, for a drawn box and for a hovered pixel |
| 8 Download an area | An "Export CSV" button for the box: a spreadsheet of the points inside. Other programs can get it too | Opens in Excel or Numbers · number of rows = box count · every point is inside the box |
| 9 Report + release | Speed measurements, a "how to run it" guide, and a package others can install | A table of build time and how fast squares load · the package unpacks and runs on its own (tested before approval without a tag, made for real after approval) · every check from steps 0–8 ticked |

After every step: stop, show what was built and checked and how you can check it yourself. Nothing moves on until you approve.

**Exact checks (commands and expected output)**

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 0a | Layout, git (`data/`, `build/`, `dist/` ignored), Makefile (`all`, `check`, `sanitize`, `clean`), test runner (`tests/check.h`), sanitizers | `make check` · `make sanitize` · add a deliberately failing test | Builds, empty test passes under both · the failing test makes `make check` exit non-zero and prints its `catches:` line |
| 0b | `make verify`, `make hooks` + `tools/pre-commit`, Stop hook (`.claude/settings.json` + `tools/stop-gate.sh`), `tools/review.sh` | Add a deliberately failing test, then try to end the turn and to commit · run `tools/review.sh 0b` | The Stop hook blocks, the commit is refused, `make verify` is red · after removing it all green · Codex returns a review in `.review/step-0b/round-1.md` |
| 1 | `geo`: lon/lat → tile, Z-order code | `gpstiles where 116.391 39.907 --zoom 10`, then open that tile on openstreetmap.org | Prints `10/843/388` · tile shows central Beijing |
| 2 | `import` | Run import on T-Drive | `rows=10088351 imported=10064891 skipped_zero=23357 skipped_out_of_range=103` |
| 3a | `build`: external merge sort, header stats, write `.gpt` | Build T-Drive twice: default `--mem` and `--mem 1M` (~77 runs) · `cmp` the two · a Python script reads the header and compares the points with its own sort of the `.pts` · `/usr/bin/time -l` for peak memory | Both builds identical · header count 10,064,891 · points match Python · peak memory below `--mem` + 16 MiB · no temp files left |
| 3b | `tilefile` (open `.gpt`, find a tile's slice), `info`, `count` | `gpstiles info tdrive.gpt` · `gpstiles count` on a tile and its 4 children · the same tile counted by a Python brute-force scan of the `.pts` | Count, bounds and view box printed · children sum to parent · count equals Python |
| 4 | `render` | Open rendered PNGs beside the same OpenStreetMap tiles | Heat traces line up with roads |
| 5a | `server` (several `.gpt` files), `--port 0` for tests | Build a second, small dataset from the first 500 T-Drive files (`tdrive-sample`) · serve both · open `/api/datasets` and a tile URL for each · try bad URLs and an unknown id | Both listed with their own counts · each tile shows its own data · bad URLs → error, server stays up |
| 5b | `make deploy`, `rollback`, `undeploy`, `status` · launchd agent `local.gpstiles.serve` · smoke test | Before approval: `make deploy-test` (temporary folder in `build/`, test label `local.gpstiles.test`, free port; removed afterwards) incl. a build whose smoke test fails on purpose and a `launchctl kickstart -k` · after approval: `make deploy` · `make status` | Test install: smoke test green, broken build rolled back, back up after restart, nothing left behind · real install: service on 127.0.0.1:8080, smoke test green |
| 6 | Map page + dataset switch | Open `http://127.0.0.1:8080` · switch between `tdrive` and `tdrive-sample` | Looks like the mockup · ring roads, airport, street-level points · the switch changes the tiles and the count |
| 7 | Area count + `/api/datasets/{id}/count` + hover count on the page | Draw a box · hover a pixel · run the brute-force count command for both | Same numbers |
| 8 | Export + `/api/datasets/{id}/export.csv` | Download CSV, open in Numbers/Excel | Row count = box count · all points inside the box |
| 9 | Benchmarks, README, `make release` | Read the report · before approval: `make release-test` (package in `build/`, no tag) · after approval: `make release VERSION=0.1.0` | Build time, tile p50/p99, all stage-1 checks ticked · unpacked test package passes the smoke test · after approval: package + `.sha256` in `dist/`, tag `v0.1.0` |

### 12.3 Stages after stage 1

![Flowchart](diagrams/DESIGN-d10-542d0833.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart LR
  T1["Stage 1<br/>T-Drive<br/>~10M points"] --> T2["Stage 2<br/>GeoLife + USGS<br/>new formats, worldwide"]
  T2 --> T3["Stage 3<br/>Porto Taxi<br/>~80M, polylines"]
  T3 --> DEC{"v1: places only<br/>(§12.6, 2026-11-02)"}
  DEC --> T4["Stage 4<br/>fast tiles, NYC 2009-2010<br/>+ NOAA AIS: over 1B"]
  T4 --> T5["Stage 5<br/>GPX (OSM traces),<br/>OpenSky, GBIF"]
  T5 --> T6["Stage 6 (v2, §12.8)<br/>out-of-RAM .gpt2 + optional<br/>Wavelet Matrix time index"]
```

</details>

### 12.4 Stage 2 steps (GeoLife + USGS)

The goal (the project's original plan): a second file layout and points spread over the whole world work with **no code changes beyond import options**. Each stage also repeats the same checks: points land in the right place, the file's count equals the points imported, tile counts add up from one zoom to the next, build time and tile speed are recorded, and area count, export and API stay right.

**In plain English**

| Step | What we build | How we check it |
|---|---|---|
| 10 GeoLife | Reads Microsoft's GeoLife traces: 182 people, mostly in Beijing, walking, driving and biking. A second file layout (`.plt`: 6 header lines, latitude first), read with import options only. Real-data checks for it in `make check-data`. The review script takes two-digit steps | Counts match a separate tool (`awk`) and the dataset's own user guide · every point the Python rules read lands on the same spot · a tile = its 4 smaller tiles added up = a slow count · known places hold the points Python finds there · the map shows the traces on Beijing's streets |
| 11 Worldwide + report | USGS earthquakes since 1900, from USGS's website through a download tool that pages through its 20,000-row limit and checks each period against USGS's own count. Points over the whole globe: both hemispheres, the 180° line, near the poles. Then the stage 2 report: numbers for every dataset | Every period's rows = USGS's count · import counts = `awk` · quakes past 85.05° are counted and skipped · a box across the 180° line counts the same as Python · the world map shows the Pacific Ring of Fire · build time and tile speed for every dataset |

**Exact checks (commands and expected output)**

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 10 | `tests/data/row_counts.awk` (DESIGN §8's rules, any columns; not for data with NUL bytes), `tests/data/check_geolife.py` in `make check-data`, fixture `geolife_small.plt`, `tools/review.sh` takes steps 10–99 | In `data/raw/geolife/Geolife Trajectories 1.3/Data`: `gpstiles import --lat-col 1 --lon-col 2 --skip 6 -o "$TMPDIR/geolife.pts" */Trajectory/*.plt` · the same `awk` count · `build`, `info`, `count` Beijing's zoom-6 tile and its 4 children · the page at Beijing, zoom 11 and 16 | `rows=24876978 imported=24876977 skipped_zero=0 skipped_out_of_range=1 skipped_malformed=0` = awk (§13) · `points=24876977` · tile = sum of its children = slow count · traces on the streets, as in the user guide's Figure 1 |
| 11 | `tools/fetch-usgs.py`, `tests/data/check_usgs.py` in `make check-data`, the stage 2 report | `tools/fetch-usgs.py data/raw/usgs` · `gpstiles import --lat-col 2 --lon-col 3 --skip 1` · build · serve · the count API for a box across the 180° line (Fiji–Tonga) and one around Japan · a box drawn across the 180° line on the page · the world map | Every period = USGS's count (`MANIFEST.txt`) · counts = awk · box counts = Python's slow count · the drawn box = its two halves added up · the Ring of Fire · bench for every dataset |

### 12.5 Stage 3 steps (Porto taxis)

The goal (the project's original plan): "Polyline reader works; ~80M points still build and serve quickly". Porto's 1.7 million taxi trips are one CSV row each, their GPS points in one quoted `POLYLINE` column as a JSON list of `[lon,lat]` pairs. The same every-stage checks as §12.4.

| Step | What we build | How we check it |
|---|---|---|
| 12 Porto taxis | `import --polyline C`: column C (a CSV field, quoted or not) holds a list of `[lon,lat]` pairs, each pair a point. Rows up to 1,000,000 bytes. Then the stage 3 report: 83 million points, sorted with a small `--mem` (many runs), and their speed | Counts match Python's own `csv` and `json` reading of the file · every point of a sample = the Python rules · tiles add up · places in Porto hold the points Python finds there · the map shows Porto's streets |

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 12 | `import --polyline C` (DESIGN §8), `tests/data/check_porto.py` in `make check-data`, fixture `porto_small.csv`, the stage 3 report | `gpstiles import --polyline 9 --skip 1 -o porto.pts train.csv` · Python's count · `build --mem 256M` · `info`, `count` · the page at Porto, zoom 13 | `rows=1710670 points=83409386 imported=83409386 skipped_zero=0 skipped_out_of_range=0 skipped_malformed=0` = Python (§13) · several runs, the same file as one run · traces on Porto's streets |

### 12.6 Stage 4 steps (over a billion points)

The goal (the project's original plan): "Over 1 billion points; build must work out-of-core (data larger than RAM); tile latency stays in milliseconds". Two facts change the plan's dataset: TLC's files now hold places only for 2009 and 2010 (later years hold zone numbers), about 680 million pickup and dropoff points, short of a billion; and a zoomed-out tile is drawn point by point (164 ms at Porto's 83 million). So: fast tiles first, then NYC's 2009–2010 taxis, then a billion points from NOAA's ship positions (AIS, plain CSV, no account; planned for stage 5, moved here).

**Time per point (§14's decision before stage 4):** not stored, for now. The plan asked for this decision before stage 4 because NYC is where time matters most (its "Time filter (\"only 8–9 am\")") and rebuilding billions of points later is costly. Here that cost looks small: the raw files stay in `data/raw/`, and NYC's 680 million points should import in about 4 minutes and build in about 1 (estimated from one month: 28 million rows in 9 s; step 14 measures it). A time filter needs more than a column: a second sort key or a file per period, and a format change (DESIGN §9.3). Decided by the builder on 2026-11-01 to keep going under the developer's "proceed with all stages"; **confirmed by the developer on 2026-11-02**.

| Step | What we build | How we check it |
|---|---|---|
| 13 Fast tiles | A tile's pixel counts without visiting every point: a dense part of the tile is cut into its 4 quarters (each one slice of the sorted file, found by binary search), down to single pixels, whose count is their slice's length. The pictures don't change | Every tile = the old way's tile, byte for byte, on every dataset · the Python pixel checks · zoomed-out tiles in milliseconds |
| 14 NYC taxis | The 2009–2010 yellow taxi trips, pickups and dropoffs, converted from Parquet by DuckDB (in `data/tools/`, not part of the program) and imported as `lon,lat` rows | Counts = DuckDB's own count · places in Manhattan and at the airports = DuckDB's counts there · the map |
| 15 A billion points | NOAA's AIS ship positions until past a billion points, a sort with a small `--mem` (many runs), the stage 4 report | Counts = `awk` · the build in many runs = one run · tiles in milliseconds at a billion points |

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 13 | `render_count` by splitting dense cells; `tests/validate/step-13.sh` | `gpstiles bench` on Porto; at every zoom, the tiles under 16 points of each dataset in `build/validate/` and `data/build/` against the program before this step | zoomed-out tiles of Porto under 5 ms (were 164 ms) · the same PNG bytes |
| 14 | `tools/nyc-taxi.py` (Parquet → `lon,lat` rows), `tests/data/check_nyc.py` | import, `build`, the API in Manhattan | counts = DuckDB (§13) |
| 15 | `tools/fetch-ais.sh`, `tests/data/check_ais.py`, the stage 4 report | import day by day, `build` (the default 1 GiB buffer: several runs), `bench` with the file in the disk cache | counts = `awk` · a billion points in milliseconds |

### 12.7 Stage 5 steps (GPX, world datasets)

The goal (the project's original plan): "GPX reader; multi-billion-point worldwide datasets" (DS-6 OpenStreetMap's GPS traces, DS-7 AIS, DS-8 GBIF, DS-9 OpenSky). DS-7 was done in stage 4 (step 15). DS-8 and DS-9 need accounts, which the builder never makes (`AGENTS.md`): they wait for the developer to register; their import needs no new code (CSV/TSV with named latitude and longitude columns: import options, or Parquet through a converter as in step 14). The developer registered both on 2026-11-02. OpenSky's full history (its Trino database) is only for research institutions, aviation authorities and governments, so DS-9 uses OpenSky's pre-curated public samples for individuals (one Monday a week, 2020–2022; no account needed); DS-8 is one GBIF download, made with the developer's login (kept in a private file outside the repo).

| Step | What we build | How we check it |
|---|---|---|
| 16 GPX | `import --gpx`: every `<trkpt ...>` start tag of an XML stream is a row, its `lat` and `lon` attributes the place (in any order, either quote; tags may span lines). OpenStreetMap's public GPS traces of 2013 (22 GB of `tar.xz`), streamed through `xz -dc \| tar -xOf -` into import, built and served. Then the stage 5 report | Counts = Python's own XML parser on sample files · the dump's track points = Python's count file by file (planned: `metadata.xml`'s sum, which is short by 99 files: §13, step 16's Decisions) · tiles add up · the world map of GPS traces · bench |
| 17 OpenSky | `tools/fetch-opensky.py`: one day of OpenSky's public aircraft positions (Monday 2022-06-27: 24 hourly tars, each kept only when its size and S3 ETag match the bucket's listing); each hour streamed through `tar -xOf \| gunzip` into import, built and served | Counts = `awk` · 2 airports' tiles = Python · tiles add up · the world's flights · bench |
| 18 GBIF | `tools/fetch-gbif.py`: one GBIF occurrence download (every 2024 occurrence with coordinates, tab-separated), requested once with the developer's login and waited for; streamed through `unzip -p` into `import --delim tab` | rows = GBIF's own `totalRecords` · counts = `awk` · tiles add up · bench |

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 16 | `import --gpx` (DESIGN §8), `tests/data/check_osm.py`, the stage 5 report | `xz -dc gpx-planet-2013-04-09.tar.xz \| tar -xOf - \| gpstiles import --gpx -o osm.pts /dev/stdin` · `build` · `bench` · the page | rows = `tests/data/osm_count.py` (= `metadata.xml`'s sum + 99 files it undercounts, §13) · samples = Python's XML parser · tiles in milliseconds |
| 17 | `tools/fetch-opensky.py`, `tests/data/check_opensky.py` | per hour `tar -xOf … \| gunzip \| gpstiles import --lat-col 3 --lon-col 4 --skip 1` · `build` · `bench` · the page | counts = `awk` over the whole day · airports' tiles = Python |
| 18 | `tools/fetch-gbif.py`, `tests/data/check_gbif.py`, the stage 5 report | `unzip -p … \| gpstiles import --delim tab` (columns from the header) · `build` · `bench` · the page | rows = GBIF's `totalRecords` · counts = `awk` |

### 12.8 Stage 6 steps (gpstiles v2: out-of-RAM + time filtering)

The goal (approved by the developer 2026-12-16): serve multi-billion-point datasets smoothly when the file is bigger than RAM, add optional time-range filtering (`?t0=&t1=`), speed up tile encoding and HTTP serving, and benchmark v2 head-to-head against ClickHouse, PostGIS, `datamaps` and v1 under tight memory caps. Every v1 `.gpt` file stays readable.

**In plain English**

| Step | What we build | How we check it |
|---|---|---|
| 19 v1 cleanup + v2 foundation | Prior-art rows (`datamaps`, `adsb.exposed`) in `README.md`; bounded binary search (`tilefile_lower_bound` / `_counted`) + parent-interval narrowing in `src/area.c` (and shared by `src/render.c`); directory-fd atomic writes (`openat`/`renameat`/`unlinkat`) with POSIX `fsync(2)` of temp output files and parent directories in `src/main.c` (§9.1); Stage 6 plan in `DESIGN.md` and `TESTING.md` | Box counts and exports match slow counts and pre-step-19 (`2a15d22`) with far fewer actual binary-search probes · `fsync` flushes temp file before `renameat` and syncs the pinned parent folder fd afterwards, handling `EIO`/`EROFS`/`EBADF`/`EINVAL` cleanly · `tools/review.sh` parses steps 19–23 |
| 20 `.gpt2` out-of-RAM format | Unified `.gpt2` file: superblocked `FOR-64` compression with per-block CRC32, sparse dense-tile pyramid, pure `pread()` reads (no `mmap`), and parallel radix sort; v1 `.gpt` stays readable | `.gpt2` counts, tiles and exports match v1 count for count / pixel for pixel · corrupted blocks caught by CRC32 · build matches Python sort · cold / low-RAM tile reads stay fast |
| 21 Time index (Wavelet Matrix) | Optional `import --time-col` + cache-line-aligned inline-rank Wavelet Matrix in `.gpt2`, level-synchronous shared-prefix BFS, 4-quadrant parallelism, early pruning, `?t0=&t1=` API and browser Time Slider | Filtered tile pixels, box counts and CSV exports match a brute-force Python filter on quantized `(x, y, bucket(t))` (`q(b) = time_min + b × time_step ∈ [t0, t1]`, exact 1s resolution via `--time-step 1` for spans ≤ 65,535 s) · unfiltered queries match non-time `.gpt2` · slider updates map and counts in Chrome |
| 22 Fast server + indexed PNG | 8-bit indexed palette PNG (`PLTE` + `tRNS` + LUT) when a tile has ≤ 255 distinct non-empty colors, with automatic RGBA fallback above 255 colors; fixed worker thread pool, HTTP/1.1 keep-alive, `ETag` / `Cache-Control`, and export concurrency isolation | Decoded PNG pixels match v1 RGBA colors (including > 255-color fallback tiles) · keep-alive reuses sockets and handles `If-None-Match` → 304 · slow CSV exports do not stall tile requests |
| 23 Benchmarks + v1.0.0 release | Reproducible Dockerized 2 GiB / 4 GiB benchmark suite (`bench/`) vs ClickHouse, PostGIS, `datamaps` and v1; updated `README.md` with honest trade-off tables; `v1.0.0` release | Docker harness reproduces cold/warm latency and RSS numbers · `make release-test` passes · after approval: `make release VERSION=1.0.0` |

**Exact checks (commands and expected output)**

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 19 | `tilefile_lower_bound` / `_counted`, narrowed `area.c` (+ `render.c` sharing it), `dir_fd` + POSIX `fsync(2)` in `main.c`, `README.md` prior art, Stage 6 plan in `DESIGN.md`/`TESTING.md`, `tests/validate/step-19.sh` | `tests/validate/step-19.sh` · `make check` · `make sanitize` | Area counts/exports and rendered PNGs match `2a15d22` and Python oracle with measured probe reduction · temp `fsync` → `renameat` → parent-dir `fsync` order and `EIO`/`EROFS`/`EBADF`/`EINVAL` verified for absolute and relative paths · `tools/review.sh` accepts steps 19–23 |
| 20 | `.gpt2` encoder/decoder (`FOR-64`, CRC32, sparse pyramid, `pread()`), parallel radix sort, v1 compatibility, `tests/validate/step-20.sh` | Build `.gpt2` and v1 `.gpt` from the same `.pts` · compare `info`, `count`, `render`, `/count`, `/export.csv` · flip one byte of a block · `bench` | Counts and PNGs match v1 · corrupted block returns an error, never garbage · `.gpt2` is smaller than v1 and runs without `mmap` |
| 21 | `import --time-col`, Wavelet Matrix build + query (`?t0=&t1=`), browser Time Slider, `tests/validate/step-21.sh` | Import timestamped data · query tiles, box counts and CSV exports with `?t0=&t1=` vs Python brute-force on quantized bucket starts · move the Time Slider in headless Chrome | Every filtered count, pixel and CSV row equals Python · Chrome screenshot shows filtered map with no console errors |
| 22 | Indexed PNG (`PLTE`+`tRNS`, RGBA fallback > 255 colors), worker thread pool, HTTP/1.1 keep-alive, `ETag`/`Cache-Control`, export isolation, `tests/validate/step-22.sh` | Decode PNGs vs oracle (incl. > 255 distinct colors) · send keep-alive and `If-None-Match` requests · run slow exports alongside tile requests | Every pixel matches `tile_rules.py` · 304 on matching `ETag` · tiles stay fast while exports saturate export slots |
| 23 | `bench/` Dockerized 2 GiB / 4 GiB suite, updated `README.md`, `v1.0.0` release, `tests/validate/step-23.sh` | Run `bench/` smoke/comparison · `make release-test` · after approval: `make release VERSION=1.0.0` | Reproducible benchmark table in `README.md` · unpacked `v1.0.0` passes smoke test · `dist/` tarball + `.sha256` + tag `v1.0.0` |

### 12.9 Stage 7 steps (world-class systems push, v2.0 wire-format lock)

The goal (approved by the developer 2026-12-17): eliminate every performance, verification, operability, and proof ceiling left in v1.0.0 **on the existing `v2.0` wire format** (no format churn, zlib-only, stripped binary `≤ 512 KiB` with web UI included), culminating in a frozen 1.2B timed AIS + 668M timed NYC 4 GiB head-to-head benchmark against ClickHouse and PostGIS before final bare-metal Linux NVMe verification.

**In plain English**

| Step | What we build | How we check it |
|---|---|---|
| 24 Reconcile, CI + TSan, `popcnt` & timed `make demo` | Reconcile `origin/main` assets (`.gitattributes`, badges, README code links) while preserving `v1.0.0`; fast C synthetic timed global-flights demo (`tools/demo_gen.c`, `make demo` / `make demo-build`); `make tsan` + multi-threaded concurrency test; x86-64 runtime `popcnt` dispatch in `wm.c`; `--version`; structured stderr logging for all HTTP 5xx responses (surfacing `gpt2`/`wm` details); `/api/datasets` `"format"` field + UI `.gpt2` badge fix; accurate `README.md` dense-pyramid description; cross-platform GitHub Actions workflow | `make check`, `make sanitize`, `make tsan` (0 races; non-atomic `bitset_set` break trips TSan) · `make demo-build` builds 2M timed synthetic flights in `≤ 10 s` (Mac) and passes independent count + PNG smoke test · Linux x86-64 Docker GCC/Clang `objdump` confirms `popcnt` in hot rank loop · 5xx logs carry `gpt2`/`wm` error detail |
| 25 Checked-data cache, partial decode & `--explain` | Bounded, sharded, refcounted CLOCK cache (`--cache-mib`, default 64) for WM 4 KiB chunks, FOR-64 superblocks & dense pyramid blobs (CRC-32 + full structural decode once on admission into immutable heap memory + Linux `DONTNEED` on large pools `≥ 256 MiB` where `file_size > 4× cache`, approved 2026-12-17); partial 64-key sub-block `gpt2_lower_bound`; persistent per-worker cursors; single-pass CLI directory load with sparse-file streaming pre-validation; `--explain` query counters | Warm repeat: `bytes_crc == 0`, `chunk_reads == 0` · tile `11/1686/776` 1d `≤ 8 ms`, untimed city `/count` `≤ 1.2 ms`, OSM CLI cold `≤ 15 ms` · cold-cache bit-flip returns `500` · 8-worker 1 MiB cache TSan/ASan clean |
| 26 Sub-5 ms spatio-temporal engine | Shared level-synchronous batched dual-path WM interval-count primitive with per-level empty-interval dropping (`a == b`); two-phase coalesced `/count` (deleting `TIME_PRUNE_MIN`, `TIME_BATCH_CAP`, edge `wm_extract`); whole-tile timed render from pyramid prefix sums (deleting `refine_time_cell` recursion & quadrant `pthread_create`s) | `wm_extracts == 0` on `/count` · all 9 T-Drive queries warm p50 `≤ 5 ms` / p95 `≤ 8 ms`, beat `clickhouse_morton` 9/9 · timed `11/1686/776` `≤ 2 ms` (1h) / `≤ 4 ms` (1d), canonical chunk-ordered PNG (`IHDR`+`PLTE`+`tRNS`+inflated `IDAT`+`IEND`) identical to `v1.0.0` (step 27 deflate tuning) · 10,000-case random differential fuzz |
| 27 Reactor-inline `304`, isolation, deflate & `/metrics` | Pre-render strong `ETag` evaluated inline on reactor with `fstat()` mutation bypass + fail-closed `dataset->corrupt` latch (`If-None-Match: *` stays on worker path); cap `/count` to 4 of 8 workers; slow-export byte-rate floor; deflate level/strategy tuning (`render_abi` + golden-bytes determinism test); reactor-inline Prometheus `/metrics` + `--access-log` | `304` p50 `≤ 0.1 ms` / p99 `≤ 0.5 ms`, 0 `pread`s (`strace`), 0 PNG encodes, `≥ 20K QPS` · `200` `11/1686/776` `≤ 2 ms` · tile p95 `≤ 2×` idle under 8 counts + 4 slow exports · `/metrics` `≤ 5 ms` when workers pinned + `promtool check metrics` · corruption still `500` + `no-store` |
| 28 Interactive time analytics & 60 fps scrub UX | `GET /api/datasets/{id}/histogram?bbox=...&bins=64\|128\|256` from top WM levels; opt-in validated `?max=N` on tiles; UI time-slider sparkline with brush + play/pause, window-width contrast, zero-blank double-buffered tile swaps, `AbortController` on stale counts, time in URL hash, `?v=<fp>` `immutable` URLs | `Σ bins == /count` vs raw-CSV oracle & ClickHouse `GROUP BY` · viewport `/histogram ≤ 1 ms`, city `≤ 5 ms` · 12 z12 tiles × 60 frames p95 `≤ 16.7 ms` with 0 blank frames in Chrome · shared URL restores exact view |
| 29 Adversarial verification (`verify`, fuzz, fault/crash) | `gpstiles verify FILE`; 5 libFuzzer targets with CRC-repairing custom mutator + 341-file corpus replayed in `make check`; zero-overhead `src/sys.h` SQLite-style Nth `malloc`/`pread`/`fread`/`write`/`fsync`/`rename`/`tmpfile`/`pthread` fault injection; 1,000-run interrupted-build crash harness; profile-gated FOR-64/CRC micro-kernel check (`keep_clean_c11`) | `verify` catches 100% of `.gpt2` single-bit flips (v1 `.gpt` honestly reports `checksums=none`) & CRC-repaired semantic forgeries · `≥ 24` CPU-hours fuzzing (`26.871` CPU-h) with 0 crashes/hangs/mismatches · 100% Nth-fault runs exact or clean error · 1,000/1,000 interrupted builds clean |
| 30 Billion-scale timed proof & multi-arch release | Frozen seeded held-out queries (`≥ 100` boxes/class, `≥ 20` cold trials/class) + DuckDB/streaming oracle across T-Drive (10.1M), NYC (668M), and **AIS (1.2B)** under `4 GiB` (`swap=0`) vs `v1.0.0`, ClickHouse, and PostGIS; multi-arch release tarballs (Linux x86-64/arm64, macOS arm64, `≤ 512 KiB` stripped); demo-first `README.md` + `bench/README.md` | Build & serve 1.2B timed AIS + 668M timed NYC strictly within `4 GiB` `memory.peak`, 0 count/pixel mismatches · held-out 1.2B AIS timed box counts `≤ 50 ms` warm p50 / `≤ 100 ms` p95 · all 3 release archives pass native smoke tests |

**Exact checks (commands and expected output)**

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 24 | `.gitattributes`, `tools/demo_gen.c`, `Makefile` (`tsan`, `demo-build`, `demo`), x86 `popcnt` dispatch (`wm.c`), `--version` (`main.c`), 5xx structured stderr logging (`server.c`/`tilefile.c`/`gpt2.c`/`wm.c`), `"format"` JSON + `.gpt2` badge (`server.c`/`www/app.js`), `.github/workflows/linux.yml`, `README.md` fixes, `tests/validate/step-24.sh` | `make check` · `make sanitize` · `make tsan` · `tests/validate/step-24.sh` | 0 TSan races · `make demo-build` builds 2M timed flights in `≤ 10 s` and serves verified filtered `/count` & PNG · Linux x86-64 GCC/Clang `objdump` shows `popcnt` · 5xx logs report failing `gpt2`/`wm` details · badge shows `.gpt2` |
| 25 | Checked-data CLOCK cache (`--cache-mib`), partial 64-key sub-block `gpt2_lower_bound`, per-worker cursors, single-pass CLI dir load, `--explain` counters, `tests/validate/step-25.sh` | `tests/validate/step-25.sh` · `make tsan` · T-Drive oracle + bit-flip test | Warm repeats `bytes_crc == 0` · tile 1d `≤ 8 ms`, untimed city `/count ≤ 1.2 ms`, OSM CLI cold `≤ 15 ms` · bit-flip → `500` · 8-worker 1 MiB cache TSan clean |
| 26 | Level-synchronous empty-dropping WM engine, two-phase `/count` (`area.c`), pyramid-prefix-sum timed render (`gpt2.c`), `tests/validate/step-26.sh` | `tests/validate/step-26.sh` · `bench/run.py --mode time-compare` · 10,000-case random fuzz | `wm_extracts == 0` on `/count` · all 9 T-Drive queries warm p50 `≤ 5 ms` / p95 `≤ 8 ms`, beat `clickhouse_morton` 9/9 · canonical chunk-ordered PNG identical to `v1.0.0` (step 27 deflate tuning) |
| 27 | Reactor-inline strong `304` + `fstat()` bypass + corrupt latch, 4-worker `/count` cap, slow-export rate floor, deflate tuning + golden test, `/metrics` + `--access-log`, `tests/validate/step-27.sh` | `tests/validate/step-27.sh` · `bench --mode http` · `strace` · `promtool` | `304` p50 `≤ 0.1 ms`, 0 `pread`s, 0 PNG encodes, `≥ 20K QPS` · tile p95 `≤ 2×` idle under 8 counts + 4 slow exports · `/metrics ≤ 5 ms` · corruption → `500` + `no-store` |
| 28 | `/histogram` endpoint, opt-in `?max=N`, UI sparkline + play/pause + double-buffered swap + `AbortController` + URL hash + `?v=` immutable tiles, `tests/validate/step-28.sh` | `tests/validate/step-28.sh` · raw-CSV & ClickHouse `GROUP BY` parity · headless Chrome scrub | `Σ bins == /count` · viewport `/histogram ≤ 1 ms` · 12-tile × 60-frame p95 `≤ 16.7 ms` with 0 blank frames · shared URL restores exact view |
| 29 | `gpstiles verify`, `src/sys.h` seam, 5 CRC-repairing libFuzzer targets + `gpt2_small` + 341-file replay corpus, SQLite Nth-fault injection (`1,368` sweeps), 1,000-run interrupted-build crash harness, profile-gated kernel check (`keep_clean_c11`), `tests/validate/step-29.sh` | `tests/validate/step-29.sh` · libFuzzer soak · fault & crash harnesses | `verify` catches 100% `.gpt2` single-bit flips (v1 `checksums=none`) · `≥ 24` CPU-h 0 crashes · 100% Nth-fault exact/clean · 1,000/1,000 interrupted builds safe |
| 30 | Frozen 1.2B timed AIS + 668M timed NYC 4 GiB 5-engine benchmark + DuckDB oracle, multi-arch `release.sh` + CI, demo-first `README.md` + `bench/README.md`, `tests/validate/step-30.sh` | `tests/validate/step-30.sh` · `bench/run.py` · multi-arch package smoke tests | 1.2B AIS + 668M NYC built & served inside `4 GiB` `memory.peak`, 0 count/pixel mismatches · AIS timed box p50 `≤ 50 ms` / p95 `≤ 100 ms` · stripped binary `≤ 512 KiB` |

### 12.10 Stage 10 steps (room to grow, repairs, embedding, analytics)

Steps 31–38 (stages 8 and 9) are described in their [step reports](steps/README.md). Stage 10 is the roadmap the developer asked for on 2026-12-22, in three waves. Every step keeps the rules of this project: C11 and zlib only, one stripped binary `≤ 512 KiB`, immutable files, exact answers or an honest `422`, never an estimate.

| Step | What we build | How we check it |
|---|---|---|
| **Wave 1 · foundation** | | |
| 40 Room to grow | Per-thread state in one place (`threadctx`), shrunk page files, hidden symbols, cold code built for size, an arm64 Linux layout without 64 KiB steps; `tools/size-gate.sh` understands Mach-O pages | Same answers and speed as step 38 on the real datasets · page compared by acorn and Chrome · room for `≥ 40 KiB` more on every platform, proven by growing real programs · CI green |
| 41 `.gpsm` repair | A local time base per segment (`GPT2_FLAG_LOCAL_WM_BASE`), global statistics without rereading history, optional untimed rollup | Same answers as one file · monthly NYC no larger than the single file · appending a day to 1.2 billion points reads `< 1 %` of it · full merge kept as the independent check |
| 42 Same features everywhere | `poly` in WASM, Python, the `count` command and the page; `?snapshot=`; `--basemap`; corrected docs; 24 CPU-hours of fuzzing | One set of questions asked through every surface gives one set of answers |
| **Wave 2 · embedding** | | |
| 43 `libgpstiles` | The reader as a C library with explicit contexts; exact time quantiles | Loaded and unloaded 1,000 times without a leak · quantiles = sorted times |
| 44 Arrow, Python and DuckDB | Arrow C stream, in-process Python, a DuckDB extension | Same rows as `export.csv` · joins checked against DuckDB on the raw data |
| 45 Files on object storage | A paged metadata sidecar and a resumable reader, so a browser can query a remote file by range requests | Same answers as the local reader · changed file refused |
| 46 The page paints from numbers | The page draws `.counts` tiles on the graphics card | The same colors as the PNG tiles · moving the mouse and changing colors ask the server nothing |
| **Wave 3 · analytics** | | |
| 47 Fair race on NYC | A ClickHouse schema its authors would sign; optional copy of the points in the order of time (§5.7) if it wins; reading ahead (§5.8) | Same answers from every engine · published losses included |
| 48 Zones | Compiled multipolygons with holes, tables of their points at every time step (§5.9), a cacheable `/zonal`, zones on the map | PostGIS and DuckDB agree on every number |
| 49 Seconds | The remainder below the time step (§5.10), so a window can begin and end at any second | Same as filtering the raw rows |
| 50 Columns | Row-aligned categories and measures (sum, average, min, max), and conditions on them (§5.11) | DuckDB agrees on the raw files |
| 51 Entities and tracks | Exact distinct counts and per-vehicle tracks | DuckDB agrees |
| 52 Many clients at once | Room for 1,024 connections, as many threads as suit the processors, and places of their own for answers that take long (§7.4). It wasn't in the plan: a load test found that counts were refused from the 21st client on | 200 clients at once: no question refused, every answer right · short questions stay short beside long ones |
| **Last** | | |
| 39 Bare metal | One run on NVMe and EBS, once all of the above is done | Raw results committed |

Each step adds its row here when it is built:

| Step | Builds | You validate by | Expected result |
|---|---|---|---|
| 40 | `src/threadctx.{h,c}`, `tools/minify.py`, a `tools/size-gate.sh` that reports the room left wherever bytes go, a packed arm64 layout in `tools/release.sh`, `-Oz` / `-Os` for rarely used files, `tests/validate/step-40.sh` | `tests/validate/step-40.sh` · `make check`, `sanitize`, `tsan` · both pinned manylinux images | No static thread state in `src/` · the page's script, styles and markup parse to the same trees · room `≥ 40 KiB` (`≥ 64 KiB` on Linux arm64) · 12 queries on AIS, NYC and T-Drive: same answers as step 38, no slower |
| 41 | `GPT2_FLAG_LOCAL_WM_BASE` (a segment's time index counts from inside its slot, in as few bits as its data needs), `src/mapstats.{h,c}` and notes in the manifest (exact statistics from the files that change), `gpstiles merge --rollup`, a faster `verify`, `tests/validate/step-41.sh` | `tests/validate/step-41.sh`, with `STEP41_LARGE=1` for NYC and AIS · `make check`, `sanitize`, `tsan` · `make wasm` and its test | One file, segments, and segments with a rollup answer hundreds of random questions alike on T-Drive and NYC · NYC in months takes no more disk than one file · a map of all time with a rollup is as fast as one file · adding a day to five months of AIS reads `< 1 %` of them · 129 golden files read alike by C and Python |
| 42 | `count --poly`, `poly=` and `snapshot=` in Python and in the browser reader, a polygon tool on the page, `?snapshot=` and `409` in the server, `serve --basemap`, a byte limit for `examples/gpstiles-counts.js`, `tests/validate/step-42.sh` | `tests/validate/step-42.sh` · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | The same random polygons give the same counts from the command, HTTP, Python, the browser reader and a count of the points in Python · a stale snapshot is `409` everywhere, also while a manifest changes · with `--basemap none` Chrome asks no other host · 24 CPU-hours of fuzzing without a finding |
| 43 | `include/gpstiles.h`, `src/lib.c`, `src/rows.{h,c}`, `wm_order_many()`, contexts that a call borrows, `make lib`, `examples/library/`, `tests/lib/`, `tests/validate/step-43.sh` | `tests/validate/step-43.sh` · `make check`, `sanitize`, `tsan` | The library answers random questions like HTTP and like DuckDB on the raw points, quantiles included · 1,000 times loaded, used and unloaded without a leak · every row exactly once with 1 to 16 threads · it imports no function that starts threads, installs handlers, prints or exits |
| 44 | `gpstiles_scan_to_arrow()` (`src/arrow.c`), `python/src/gpstiles/_lib.py`, `duckdb/`, a release package with the library and the extension (`tools/release-lib.sh`), `tests/duckdb/`, `tests/validate/step-44.sh` | `tests/validate/step-44.sh` · `make check`, `sanitize`, `tsan` · the wheels workflow | The same 2,000 questions give the same answers from HTTP, the browser reader, Python and DuckDB · DuckDB's joins with our file = DuckDB alone on the raw points · rows in Python `≥ 20` times faster than as CSV from the server · one extension file works in DuckDB 1.2 to 2.0 |
| 45 | `tools/site.py`, the `.gpri` sidecar ([FORMAT.md](FORMAT.md) section 7), `src/remote.h`, `wasm/{remote,pixels}.c`, `wasm/remote.js`, a page that lies in any folder and opens `site.json` or `?url=`, `tests/e2e/test_remote.py`, `tests/fuzz/fuzz_sidecar.c`, `tests/validate/step-45.sh` | `tests/validate/step-45.sh` · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | 2,000 random questions get the answers of gpstiles' own server, while every tenth answer of the web server is a wrong one · replaced or damaged data: an error, never another answer · over a line of 40 ms and 50 Mbit/s a view of the whole world takes `≤ 1 MiB`, and 95 of 100 counts of a place in a window of time come within 1 s · the program grows by less than 1 KiB |
| 46 | `www/unpack.js`, a page that keeps and paints numbers (§9.8), `.counts` compressed like the pictures (`src/countswire.c`), `tests/e2e/test_paint.py`, `tests/validate/step-46.sh` | `tests/validate/step-46.sh` · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | Each pixel on the map has the server's color, with the loop and with WebGL, on four real datasets · points in view and under the mouse = `/count` · 200 moves of the mouse and 60 changes of color: no request · the timeline at 60 frames a second with 12 tiles on the screen, 10 of 10 times · at most 32 MiB of numbers kept |
| 47 | `build --by-time` and `merge --by-time` (§5.7), named sections in a `.gpt2` ([FORMAT.md](FORMAT.md) section 4.8), `bench/step47.py`, `tests/bench/two_orders.c`, reading ahead (`src/ahead.c`, §5.8), `tests/unit/test_{timeorder,ahead}.c`, `tests/e2e/test_by_time.py`, `tests/validate/step-47.sh` | `tests/validate/step-47.sh`, with `STEP47_LARGE=1` for NYC and AIS · `make check`, `sanitize`, `tsan` · `bash tools/fuzz.sh soak 24.0` · the race, by the commands in [bench/README.md](../bench/README.md) | Both orders give the answers counted from the raw points · the program's choice between them loses at most a few hundredths of a millisecond a question against the faster one · a box waits for the disk at most 40 times · a file without the second order is byte for byte what it was · results of the race for every table that came into its last round, lost or won |
| 48 | `python -m gpstiles.zones`, `gpstiles zones` and `verify X.gpzt` (`src/{zones,ztable}.c`), [FORMAT.md](FORMAT.md) sections 8 and 9, `/zonal`, zones on the page and in the browser reader, `tools/pack.c` and `src/unpack.c`, `tests/unit/test_zones.c`, `tests/fuzz/fuzz_zones.c`, `tests/e2e/test_zones.py`, `tests/e2e/test_zones_page.py`, `bench/step48.py`, `tests/validate/step-48.sh` | `tests/validate/step-48.sh` · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | PostGIS finds the same number of T-Drive's points in each of 200 districts at each time step, borders and holes included · DuckDB the same for New York's 260 taxi zones and all 668 million points · 64 bins of all these zones within 15 ms · the browser reader gives the server's answers from a web server that errs, or a clear error · each zone on the page has the color of its points |
| 49 | `build --seconds` (§5.10): `src/seconds.{h,c}`, the section `SECS` ([FORMAT.md](FORMAT.md) section 4.9), windows to the second in counts, tiles, exports, the library, Python, DuckDB, manifests and the browser reader, `tests/unit/test_seconds.c`, `tests/e2e/test_seconds.py`, `tests/validate/step-49.sh` | `tests/validate/step-49.sh`, with `STEP49_LARGE=1` for NYC and AIS · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | A window from any second to any second gives the points that are in it by the raw data, in the command, HTTP, the library, Python, DuckDB and the browser reader · DuckDB, on New York's raw points, finds the same numbers · a window of whole steps is as fast as without the seconds · a file without them is byte for byte what it was |
| 50 | `import --value` and `--category`, `count --where --of --by --every`, `/values`, `where=` and `of=` (§5.11, §9.2): `src/{columns,names,pts,lanes,values,measure,listing,csv}.c`, the section `VALS` ([FORMAT.md](FORMAT.md) section 4.10) and sums in `.counts` (5.3), values in the library, Python, DuckDB, manifests, merges, the browser reader and on the page, `src/{route,answer,cli}.c` taken out of the server and the commands, `tests/unit/test_values.c`, `tests/e2e/test_values.py`, `tests/e2e/test_values_page.py`, `tests/validate/{step-50.sh,values_duckdb.py}` | `tests/validate/step-50.sh`, with `STEP50_LARGE=1` for all ships · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | DuckDB reads the raw files itself and gives the same sums, averages, numbers for each name and span of time, tiles and lists of points, for thousands of random questions about earthquakes and ships · half of the averages in a view take less than 20 ms (for one day out of five months only with `--by-time`) · each pixel on the page has the color of its value · the browser reader gives the server's answers · a file without values is byte for byte what it was |
| 51 | `build --tracks` and `merge --tracks` (§5.12): `src/{tracks,sorter}.c`, the section `TRAK` ([FORMAT.md](FORMAT.md) section 4.11), `of=` a category (how many different names) and `by=…&limit=`, `/export.csv?order=track`, `gpstiles export`, `gpstiles_scan_tracks()`, tracks in Python, DuckDB and on the page, a page that is packed tighter (`src/unpack.{c,h}`), release programs that are compiled as a whole, `tests/e2e/test_tracks.py`, `tests/e2e/test_tracks_page.py`, `tests/validate/step-51.sh` | `tests/validate/step-51.sh`, with `STEP51_LARGE=1` for all ships · `make check`, `sanitize`, `tsan` · `make wasm` and its test · `bash tools/fuzz.sh soak 24.0` | DuckDB reads the raw files itself and finds the same number of different ships, in thousands of random places and times, and the same track for every ship of a day · a ship's track of five months, and the different tankers in a harbor, within 20 ms · on the page the lines go through the points of the raw data · a file without tracks is byte for byte what it was |
| 52 | Up to 1,024 connections, `serve --workers`, places for long answers (§7.4): `src/{server,threadctx,ahead,ztable,radix}.c`, `gpstiles help metrics`, `bench/clients.c` (clients that compare every answer), `bench/step52.py`, `bench/unread.py`, `tests/e2e/test_clients.py`, `tests/validate/step-52.sh` | `tests/validate/step-52.sh` · `make check`, `sanitize`, `tsan` · `make wasm` and its test | 1 to 700 clients ask about taxis at the same time, and 1,100 want tiles: no question is refused, and every count is that of the raw points · beside 16 clients whose questions about all ships take long, 95 of 100 short ones are answered within 4 ms · in a container that may use two processors there are three threads |

---

## 13. Validation facts (known answers)

| Fact | Value | Source |
|---|---|---|
| T-Drive files | 8,911 (21 empty) | Counted after download, 2026-10-28 |
| T-Drive rows | 10,088,351 | `awk` |
| Rows at (0,0) | 23,357 | `awk` |
| Rows out of range | 103 | `awk` |
| Malformed rows | 0 | `awk` |
| Valid points | 10,064,891 | rows − zero − out of range |
| Beijing (116.391, 39.907) at zoom 10 | tile `10/843/388` | OpenStreetMap formula |
| New York (−74.006, 40.7128) at zoom 12 | tile `12/1205/1540` | OpenStreetMap formula |
| GeoLife archive | `Geolife Trajectories 1.3.zip`: 313,164,406 bytes, SHA-256 `1107c5ac064d0a23c8d021a8736a77e53abc75b227062e6260342c6a8d86bdb6` | download.microsoft.com, 2026-11-01 |
| GeoLife files | 18,670 `.plt` in 182 user folders | Counted after unzip · the user guide's Figure 7 |
| GeoLife rows | 24,876,978 | `awk` · the user guide's Figure 7 ("Number of points") |
| GeoLife rows out of range | 1: `020/Trajectory/20110911000506.plt` line 6782, latitude 400.166666666667 | `awk` |
| GeoLife rows at (0,0), malformed | 0, 0 | `awk` |
| GeoLife valid points | 24,876,977 | rows − out of range |
| USGS earthquakes, 1900-01-01 to 2026-10-01 (`eventtype=earthquake`) | 58 files (1900–1969, then a year each), 4,771,181 rows, each file = USGS's count of its period | `tools/fetch-usgs.py`, 2026-11-01 (`MANIFEST.txt`) |
| USGS rows at (0,0), out of range, malformed | 9, 565 (all nearer the North Pole than 85.05112877980659°, none south), 0 | `awk` |
| USGS valid points | 4,770,607 | rows − zero − out of range |
| USGS earthquakes' values (step 50) | magnitude (2 decimals, −2 to 10): 164,478 points without, 858 outside, 15,518 rounded · depth (1 decimal, −10 to 800 km): 1,265 without, 2,695,571 rounded · 32 networks · scale of the magnitude: 175,545 without, 38 names, of which some differ in case only | DuckDB on the 58 CSV files (`tests/validate/values_duckdb.py`), 2026-12-25 |
| Porto archive | `taxi+service+trajectory+prediction+challenge+ecml+pkdd+2015.zip` (UCI): 534,065,916 bytes, SHA-256 `a33e2a5e145607ae2bad0db5d21b7548c88b7e0f9db1ce15839f24c4c61f8c76`; inside, `train.csv.zip` → `train.csv`, 1,942,848,724 bytes | archive.ics.uci.edu, 2026-11-01 |
| NOAA AIS January–May 2023 | 151 zips (`AIS_2023_01_01.zip` … `AIS_2023_05_31.zip`, 47.6 GB) from MarineCadastre, 2026-11-01 · `rows=1216355904 imported=1216355854 skipped_zero=0 skipped_out_of_range=39 skipped_malformed=11` | each day's `gpstiles import` added up = `awk` over every day (`row_counts.awk`, LON=4 LAT=3 SKIP=1) |
| The ships of 2023-01-01, with values (step 50) | 8,156,509 points · speed (`SOG`, 0 to 102.2 knots): 20,115 outside, that is 102.3, "not available" · length (1 to 500 m): 466,779 without, 242,731 outside, all of them 0 · `VesselType`: 1,053 without, 65 numbers · `Status`: 2,045,432 without, 15 numbers | DuckDB on the day's CSV file (`tests/validate/values_duckdb.py`), 2026-12-25 |
| OpenStreetMap GPS traces 2013 | `gpx-planet-2013-04-09.tar.xz` from planet.openstreetmap.org/gps/: 22,261,751,900 bytes, MD5 `ef0ac17afbaccd3a8f0bce6776a6e675` (= its `.md5`); 848,059 `.gpx` files and `metadata.xml` | Downloaded 2026-11-01, `md5` |
| OSM track points | 2,676,451,044 in the dump · `metadata.xml` lists 2,674,972,244: its count matches the file for 847,960 files; 99 early uploads (ids 105,565–123,773) hold 1,478,800 more, their points repeated (Python's XML parser on the 15 biggest: the same count as the file, only 25–50% of (lat, lon, time) distinct) | `tests/data/osm_count.py` (Python's `tarfile` and a regular expression, file by file) · `xml.etree` |
| OSM import | `rows=2676451044 imported=2675901374 skipped_zero=546151 skipped_out_of_range=3519 skipped_malformed=0` | rows = `osm_count.py`; the other numbers from gpstiles only (checked on sample files) |
| OSM Berlin box (`13.2,52.4,13.6,52.6`) | `3,629,351` points | `tests/data/osm_berlin.py` (`box_rules.py` linear scan of all 167,652,619 points in enclosing tile `5/17/10` of `data/build/osm-gps.gpt`; independent of `area.c`, reads the `.gpt` built by `gpstiles`) and independent Codex replay, 2026-12-16 |
| OpenSky aircraft positions, Monday 2022-06-27 | 24 hourly `states_2022-06-27-HH.csv.tar` from s3.opensky-network.org/data-samples (OpenSky's public samples, no account), 3,860,377,600 bytes; each = the bucket's listing in size and ETag (MD5, or for hours 14–17 the multipart ETag of 42 parts of 5 MiB) | `tools/fetch-opensky.py`, 2026-11-02 |
| OpenSky rows and points | `rows=61296085 imported=56869562 skipped_zero=0 skipped_out_of_range=0 skipped_malformed=4426523`: the malformed rows are exactly the 4,426,523 with no position (empty `lat` and `lon`) | `awk` over every hour (`row_counts.awk`, LON=4 LAT=3 SKIP=1; `data/raw/opensky/awk-hours.txt`) · `awk -F,` count of empty positions |
| GBIF occurrences of 2024 with coordinates | Download `0023351-261023074918325` (DOI 10.15468/dl.rb4bz5, 4,617 datasets), made 2026-11-02 with the developer's login: a 34,921,376,760-byte zip (= GBIF's size, every CRC checked) holding one 161,182,389,797-byte tab-separated CSV; latitude column 22, longitude 23 | `tools/fetch-gbif.py` · GBIF's `download.json` |
| GBIF rows and points | `rows=287451215 imported=287450825 skipped_zero=381 skipped_out_of_range=4 skipped_malformed=5`: rows = GBIF's own `totalRecords` (287,451,215) | `awk` over the whole file (`row_counts.awk`, LON=23 LAT=22 SKIP=1 DELIM=tab; `data/raw/gbif/awk-counts.txt`) |
| NYC taxis 2009–2010 (TLC) | 24 Parquet files, 11 GB · 339,897,217 trips → 679,794,434 pickup and dropoff points: 668,475,278 on the map, 11,315,804 at (0,0), 3,242 off the map, 110 without a place | DuckDB, 2026-11-01 |
| New York's taxi zones (step 48) | `taxi_zones.geojson` from the city's open data (`data.cityofnewyork.us`, dataset `8meu-9t5y`): 3,885,973 bytes, SHA-256 `09a79ae21f0069c6b3023cdd82c189ef3c31ff63850a1d583818dbb088fcafef` · 263 features with 260 `locationid`s (56 is there twice, 103 three times), 354 polygons without holes, 97,838 corners, of which 97,811 differ on the map's grid | Downloaded 2026-12-23, counted with shapely |
| NYC points in these zones | 663,751,912 of 668,475,278, 137 of them in several zones; 10,815,360 numbers of zone and time step (zones, all points and the points in any zone) | DuckDB's `spatial` on the raw points (`bench/step48.py duckdb`) |
| T-Drive in 200 made-up districts (`tests/validate/districts.py`) | 7,688,123 of 10,064,891 points in a zone, counted 12,597,633 times because zones overlap; 309 lie exactly on a corner and 3,319 on a straight border; 10,835,328 numbers of zone and time step | PostGIS 3.7.0 (`bench/step48.py postgis`) |
| Porto trips (rows) and points | 1,710,670 trips (5,901 with no point), 83,409,386 points, all on the map, none at (0,0), no malformed row; longest line 84,640 bytes | Python's `csv` and `json` |

---

## 14. Limits and non-goals

| Feature | When |
|---|---|
| Time filter / time animation | Optional in `.gpt2` via Wavelet-Matrix time index (step 21: `--time-col`, `--time-step`, `--t0`/`--t1`, `?t0=&t1=`, browser Time Slider); not in v1 `.gpt` |
| Compare two datasets | Not built |
| Filter by other columns (fare, type of ship) | Since step 50 (§5.11): up to 8 columns, chosen when the data are imported |
| One vehicle's track, how many different vehicles | Since step 51 (§5.12): `build --tracks`, for one category a file |
| Linux-only speedups (io_uring, O_DIRECT) | Not built (see Linux) |
| Linux | The program, `make check`, `make sanitize`, and `make tsan` pass in GitHub Actions across Linux x86-64 (gcc and clang), Linux arm64 (clang), and macOS arm64 (clang) on every push (`.github/workflows/linux.yml`; it found two macOS-only habits, now fixed: a `--mem` larger than the machine's memory, and `fetch-ais.sh`'s `date -j` and `stat -f`). `make deploy` (launchd) and the data checks (bsdtar's `tar -xOf F '*.csv.gz'`, `ls -lnT`) are still macOS only. Release packages exist for Linux, too, with a systemd unit in `packaging/` |
| Public hosting | As a folder on any web server (§9.7, step 45). The program itself stays a local tool |
| Logins, HTTPS | Not planned: a proxy or the web server has them |

---

## 15. Glossary

| Term | Meaning |
|---|---|
| Tile | One 256×256 map image at address `z/x/y` |
| Zoom (z) | Detail level; each +1 doubles detail, 4× the tiles |
| Web Mercator | The standard square world map projection used by web maps |
| World x/y | A point's position on that square map as two 32-bit numbers |
| Z-order code | x and y bits interleaved into one 64-bit number; sorting by it keeps nearby points together |
| Slice | Consecutive run of points in the sorted file (one tile, or one square of a box) |
| `.pts` | Unsorted points written by `import` |
| `.gpt` | Sorted tile file written by `build`, read by `serve` |
| bbox | Box as `west,south,east,north` in degrees |
| Value | What a point says beside its place and time: a number, or a name out of a category |
| Column | One kind of value that all points of a dataset can have, like `speed` |
| Category | A column of names, like `type` |
| Track | The points of one name, such as a ship's number, in the order of time |
| p50 / p99 | Typical / worst-1% response time |
| Sanitizers | Compiler checks that catch memory bugs and undefined behavior while tests run |

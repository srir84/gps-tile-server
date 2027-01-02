# Step 51: Who was here, and where did they go?

## Summary

| | |
|---|---|
| **Built** | A category can say whose point it is: a ship's number, a taxi's, an animal's. `gpstiles build --tracks ship` writes the points once more, ship by ship and each one's in the order of time. Then the program tells exactly how many different ships there were, in any box, polygon or map tile, for any time, for each type or each hour; which ones, those with the most points first; and lists the track of each. The same on the command line (`gpstiles export` is new), over HTTP, in the C library, Python and DuckDB. On the page, a click finds who was at a place, and draws the track. Among 1.2 billion positions of 69,045 ships, half of the answers take at most 9.7 ms for the number of different tankers in a region over five months, 0.27 ms for the positions between 12:03:17 and 12:04:43 near a city, and 1.4 ms for a ship's track of five months, one point in each ten minutes. Files without tracks are, byte for byte, what they were |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2027-01-01 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: Claude Opus 5.6 and 5.5, Claude Fable 5.2, GPT-6.3 Astra (Codex), Gemini 4 Neon and Carbon, Gemini Helium |

## Design

DESIGN [§5.12](../DESIGN.md) shows how it works, [FORMAT.md](../FORMAT.md) section 4.11 where the bytes are.

![Left: the ways of three ships on a map, and a box. Right: by place, the five points of ship 2 lie in two places of the file; ship by ship they are one piece](../images/tracks.svg)

| Problem | Answer |
|---|---|
| A ship's points of five months lie in thousands of places of a file that is sorted by place | They lie once more in the file, sorted by ship and time. A list says where each ship begins: 8 bytes a name |
| How many different ones? Databases often estimate that, because an exact answer needs to remember all names | It is exact here, in whichever of two ways is less work. By place: a list says for each name in which group it was seen last, so a point costs one look. Ship by ship: all points of one, then the next one's, so nothing has to be remembered of the others |
| A second kind of file, with its own reader, checks and price? | For the reader the tracks are only another order of the same columns: second, x and y are three more of them. So counting, adding up, conditions and shares are the code of step 50, and a place is a condition like any other |
| "Different ships for each hour" can't be added up from two halves | Threads and segments hand on pairs of an hour and a ship, not numbers. They are put in order, and doubles are left out, before anything is counted |
| Millions of points of nobody | They come first in the order, under the number 0. No count of different ships has them, and in a list they are the last line, in addition to the names |
| A track of five months has up to 200,000 points, and a screen 1,400 pixels | `every=` lists only the first point of each ship in so many seconds. The page asks for at most 50,000 a track, and for one in each second where the time that it shows is short |
| Three ways to the same answer, and the wrong one can take fifty times as long | The program estimates all three, from prices that were measured with 7,800 random questions. If conditions or names make that uncertain, it looks at a few blocks first (see "The choice between three ways") |
| 512 KiB were nearly full | What runs once for a file or a question is compiled for size, the page lies packed 7 % tighter in the program, and what nobody reads in it is left out (see "How fast, and how large") |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/tracks.{c,h}` | added | writes the points in the order of their names and seconds |
| `src/sorter.{c,h}`, `src/build.{c,h}` | added, changed | the merge sort of `build` is a module of its own, because it is needed twice |
| `src/measure.{c,h}` | changed | a third way to the points; how many different names; the names with the most points; the walk from name to name |
| `src/{values,lanes,columns}.{c,h}` | changed | blocks with more columns; names that are counted once; up to 1,048,575 of them |
| `src/gpt2.{c,h}`, `src/verify.{c,h}`, `src/manifest.{c,h}`, `src/tilefile.{c,h}` | changed | the section `TRAK`: written, opened, checked, merged |
| `src/{main,route,answer,server}.c`, `src/{cli,route,answer}.h`, `src/help.txt` | changed | `build --tracks`, `merge --tracks`, `gpstiles export`, `count --limit`; `of=` a category, `by=…&limit=`, `order=track`, `every=` |
| `include/gpstiles.h`, `src/{lib,rows,radix}.c` | changed | `gpstiles_scan_tracks()`, how many different names; the library sorts without threads of its own |
| `python/src/gpstiles/`, `duckdb/gpstiles_extension.c` | changed | `Dataset.tracks()`, `different`; `by_track :=`, `every :=` |
| `www/{app.js,index.html,app.css}` | changed | "Who was here", and the tracks on the map |
| `src/area.{c,h}` | changed | whether a polygon holds a point; what runs once is compiled for size |
| `src/unpack.{c,h}` | changed | a better model for the packed page (`tools/pack.c` packs with the same code) |
| `src/tempfile.c` | changed | the list of temporary files is made with the first one: every other command needs 1.1 MB less memory |
| `Makefile`, `tools/release.sh`, `src/{sys.h,cache.c,listing.c,ztable.c,www.h}` | changed | smaller release programs: which functions are compiled for size, which tables are left out, texts in place of lists of pointers |
| `src/wm.{c,h}` | changed | how long the time index takes for narrow spans, and how large a part of the points a window has |
| `Dockerfile`, `tests/validate/step-30.sh` | changed | an image that is built from these sources says 2.3.1-dev, no longer 2.3.1 |
| `wasm/{gpsw.c,worker.js}` | changed | an export that is too large for a browser is a 422, no longer a 500 |
| `tools/fuzz.sh`, `tests/e2e/test_fuzz_soak.py` | changed | a long fuzzing run can leave processors for other work (`soak 24.0 5`: five at a time) |
| `docs/{FORMAT,DESIGN,TESTING}.md`, `README.md`, `SECURITY.md`, `python/README.md`, `docs/{images,diagrams}/` | changed | what it is, how it works, how to use it |
| `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | the independent reader; 42 more files, and 12 for the fuzzers (`tests/fuzz/corpus/gpt2/`) |
| `tests/e2e/test_release_script.py` | changed | the signature of the macOS program |
| `tests/e2e/{test_tracks,test_tracks_page}.py`, `tests/validate/step-51.sh`, `bench/step51.py` | added | tests below, and measurements |
| `tests/unit/{test_values,test_timeorder,test_wm,test_format_golden}.c`, `tests/fault/{fault_values,test_fault}.c`, `tests/fuzz/{ask_values.h,fuzz_gpt2.c}`, `tests/lib/contract.c`, `python/tests/test_values.py`, `tests/duckdb/test_duckdb.py`, `tests/e2e/test_values.py`, `tests/wasm/conformance.mjs` | changed | the same for tracks and different names |
| `tests/unit/{test_build,test_import_values,test_server}.c`, `tests/fuzz/{fuzz_import.c,fuzz_targets.h,replay.c}`, `tests/lib/make_data.py`, `tests/wasm/{remote_host.h,remote_test.c}`, `tests/e2e/{test_values_page,test_remote,test_cli,test_by_time,test_library,test_review_script,test_snapshot_basemap}.py` | changed | what the reviews found; new options, messages and files in older tests; the browser reader's random questions are the same with every compiler |
| `tests/validate/{lib.sh,online.py,values_duckdb.py,step-28.sh,step-46.sh,step-50.sh,area-sources.txt}`, `bench/step50.py` | changed | the comparison with DuckDB asks about tracks, too; both steps make the file of all ships in the same way; the older steps' own test programs need more of the sources. Step 46's check knows both ways in which the page can say that a point of the screen lies above or below the map, and step 28's gives its empty file a name as short as those of the page's files |
| `tools/macho_sign.py` | added | the macOS program's signature for pages of 16 KiB (see "Found after the push") |
| `.github/workflows/linux.yml` | changed | packages and validators run beside the tests (the same) |
| `tools/size-gate.sh`, `tests/validate/step-40.sh`, `docs/SIZE-LEDGER.md`, `docs/steps/README.md` | changed | no later step needs room any more; a false alarm of the size gate; this step's rows |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_values.c` | random points of random names: how many different ones, in all, for each other name, each hour and each pixel, against a set for each; by place, by time, by track and as the program chooses, in shares, in segments; with just enough work allowed, and one unit less | a ship that is counted twice because two threads saw it |
| the same file | rows in the order of tracks, with places, windows, conditions and `every`, against a sorted list | the first point of an hour that is the second one |
| `test_format_golden.c`, golden files, `verify` | tracks with a point missing, one too many, one of another ship, two in the wrong order, each under right checksums | a file that `verify` accepts and that lists a wrong track |
| golden files | 41 files with tracks, 35 of them wrong in one way with every other checksum right | a reader that takes what the format forbids |
| `fault_values.c` | of the reads, the writes and the allocations the first 50, the last 50 and some 50 between them fail, one at a time, while tracks are written, merged, opened, asked, listed and verified | a file that looks finished; a track with a hole that nobody mentions; memory never given back |
| `fuzz_gpt2.c` | damaged tracks with right checksums get questions, and right ones are compared with a plain loop | a crash, an endless walk |
| `contract.c` | what the library's header promises about tracks, written from the header alone; two handles that take turns, four threads of which two leave early | a row that no thread got |
| `python/tests/test_values.py`, `tests/duckdb/test_duckdb.py` | the same in Python and SQL, against NumPy's and DuckDB's own answers | a batch that begins with the wrong ship |
| `test_tracks.py`, `test_values.py` | commands and HTTP against plain Python; every refusal; segments that know other names | names that change places when files are joined |
| `test_tracks_page.py` | the page in Chrome: the list, the lines point by point, their dashes, dots and colors on the screen, a click, the text next to a track, the export, the address; while it plays, over the 180° line, over years; wrong names, late and broken answers | the track of another ship, or of the time before |
| `step-51.sh` | DuckDB on the raw file of one day | a rule that isn't the one of the raw data |
| `test_release_script.py` (on a Mac) | the signature is for the whole program, macOS takes it, and no byte of it is empty | 18,000 empty bytes in the program |

```text
make check     unit 279 passed · fault-inject 56,341 sweeps (58,276 faults) exact or a clean error · fuzz-replay 446 inputs, 472 golden files, 43 sidecars · e2e 392 passed 0 failed 0 skipped in 56 files
make sanitize  unit 279 passed · 56,103 sweeps (57,361 faults) · e2e 388 passed 0 failed 4 skipped · no report
make tsan      unit 279 passed · 56,267 sweeps (57,828 faults) · e2e 389 passed 0 failed 3 skipped · no report
contract.c     720,939 checks passed, 0 failed (macOS)
fuzzing        27.1 processor hours with exactly these sources: 1,160,624,714 inputs, no crash, no other finding
Linux arm64    GCC and Clang, each plain and under both sanitizers: unit 279 passed · 56,098 to 56,232 sweeps (57,109 to 57,608 faults) · fuzz-replay 446 inputs, 43 sidecars · contract.c 718,843 to 721,407 checks · the browser reader's own test 5 passed · no report
Python         39 passed (3.12), 37 passed 2 skipped (3.13, without polars) · DuckDB 1.2.2, 1.4.4 and 2.0.1: 32 passed each
FORMAT.md      617 of 617 golden files judged rightly by the independent Python reader; the browser reader's own test passes
```

These are the numbers of the final code, in one run of all three builds with five programs at a time. An earlier one, while about eight times as many programs wanted to run as this Mac has processors, had 27 failures more under ThreadSanitizer: Chrome didn't answer within 30 seconds, or the server's answers came late. And in every build the test of the help texts failed, rightly: `gpstiles build` had its usage in two lines, so its error message left out `-o OUT`. Now it is one line. The skipped tests can't run in a build with a sanitizer.

## Checked against DuckDB

DuckDB read NOAA's raw files: the zipped CSV of one day, and then all 151 of five months. It decides by its own rules what a valid position is, and who was where. Then both programs got the same random questions: a box or a polygon, a window of time and conditions on any of the columns, one or several ships among them. They wanted numbers and averages, how many *different* ships, types or states there are (in all, for each hour or for each name of another column), lists of points, and tracks.

| Data | gpstiles' file | Questions about values, and how many of them about different names | Tiles with sums | Lists of points | Tracks | Different |
|---|---|---:|---:|---:|---:|---:|
| Ships of one day, 8,156,509 positions | with tracks | 1,000 (630) | 100 | 48 with 240,968 points | 194 with 165,672 rows for 437,609 points | none |
| | with tracks and by time | 1,000 (622) | 100 | 45 with 291,447 points | 188 with 370,755 rows for 551,893 points | none |
| | four files of six hours each in a manifest, with tracks: each has numbers of its own for its ships | 1,000 (634) | 100 | 49 with 230,190 points | 189 with 217,302 rows for 468,893 points | none |
| All ships of five months, 1,216,355,854 positions | with tracks | 300 (182) | 30 | 14 with 181,230 points | 56 with 184,847 rows for 381,173 points | none |
| | 22 weeks in a manifest, with tracks | 300 (174) | 30 | 14 with 130,010 points | 53 with 274,430 rows for 541,538 points | none |

Each question went to `gpstiles serve`, to Python and to DuckDB with our extension. And of each of the day's three files all 15,932 ships' tracks were read, one after the other: the same 8,156,509 points in the same order.

The server refused three of the questions about all ships as too much work. That is its limit, not a wrong answer. Python and the extension refused the same three at first, and gave the right answer with a higher `effort`.

Two more checks: in Chrome the map page listed the ships in its view 18 times as DuckDB counts them (48,108,647 positions), and drew the tracks that DuckDB lists (18,914 points). And the browser reader, which needs no server, gave the server's answer to 1,200 questions about every tenth position, 432 of them about different names, while the web server spoiled 411 of its answers on purpose.

## How fast, and how large

1,216,355,854 positions of 69,045 ships on this Mac, asked through HTTP by `bench/step51.py`, one question after the other, 100 places for each number, with the files in memory. Each question was asked three times in a row, and the middle one of the three times counts. A region is about 6° × 5°, a city 0.8° × 0.6°, a quarter 0.1° × 0.07°: the places and days are those of step 50. Other programs kept about six of the 16 processors busy.

Both files have the tracks (16,559,168,832 B). The second one also has all points in the order of time (29,316,904,192 B).

| Milliseconds, p50 / p95 | Points | Region | City | Quarter |
|---|---|---:|---:|---:|
| positions from 12:03:17 to 12:04:43 | by place | 0.66 / 1.7 | 0.27 / 0.57 | 0.20 / 0.42 |
| positions from 12:03:17 to 12:04:43 | by place and by time | 0.11 / 0.17 | 0.11 / 0.14 | 0.11 / 0.14 |
| different ships, one day | by place | 30.4 / 47.1 | 8.6 / 33.1 | 4.3 / 8.6 |
| different ships, one day | by place and by time | 7.5 / 13.3 | 2.0 / 5.5 | 0.80 / 1.9 |
| different tankers, one day | by place | 7.4 / 13.3 | 3.1 / 8.7 | 0.54 / 3.8 |
| different tankers, one day | by place and by time | 3.4 / 14.1 | 1.5 / 4.0 | 0.52 / 1.7 |
| … for each type of ship, one day | by place | 32.8 / 47.5 | 8.5 / 34.5 | 4.3 / 8.8 |
| … for each type of ship, one day | by place and by time | 7.1 / 12.0 | 2.1 / 5.8 | 0.87 / 2.0 |
| … for each hour, one day | by place | 32.0 / 49.0 | 9.1 / 33.7 | 4.5 / 8.8 |
| … for each hour, one day | by place and by time | 6.7 / 10.5 | 2.3 / 5.8 | 0.82 / 2.1 |
| the 10 ships with the most points, one day | by place | 31.1 / 45.9 | 9.1 / 33.3 | 4.3 / 9.3 |
| the 10 ships with the most points, one day | by place and by time | 7.2 / 12.8 | 2.0 / 5.1 | 0.86 / 1.9 |
| different ships, five months | by place | 38.8 / 69.4 | 14.2 / 37.5 | 2.3 / 13.8 |
| different ships, five months | by place and by time | 39.8 / 68.8 | 13.1 / 38.4 | 2.3 / 13.8 |
| different tankers, five months | by place | 9.7 / 31.0 | 1.7 / 10.1 | 0.45 / 2.6 |
| different tankers, five months | by place and by time | 9.7 / 30.9 | 1.7 / 10.0 | 0.43 / 2.6 |
| … for each type of ship, five months | by place | 41.2 / 74.6 | 11.2 / 36.2 | 2.6 / 9.8 |
| … for each type of ship, five months | by place and by time | 41.6 / 75.1 | 11.1 / 35.2 | 2.6 / 9.9 |
| … for each day, five months | by place | 131 / 302 | 54.8 / 111 | 13.0 / 73.6 |
| … for each day, five months | by place and by time | 149 / 317 | 55.4 / 110 | 13.0 / 72.5 |
| the 10 ships with the most points, five months | by place | 33.9 / 68.8 | 13.3 / 31.6 | 2.2 / 12.4 |
| the 10 ships with the most points, five months | by place and by time | 35.6 / 67.7 | 13.2 / 32.2 | 2.3 / 12.4 |

| Different ships in each pixel of a map tile | Points | Zoom 6 | Zoom 9 | Zoom 12 |
|---|---|---:|---:|---:|
| one day | by place | 32.4 / 51.6 | 6.4 / 35.4 | 0.55 / 7.0 |
| one day | by place and by time | 7.1 / 14.3 | 2.4 / 11.9 | 0.54 / 2.2 |
| five months | by place | 41.4 / 151 | 13.1 / 46.8 | 0.64 / 7.9 |
| five months | by place and by time | 40.8 / 150 | 13.3 / 46.6 | 0.63 / 7.8 |

| One ship, drawn by lot, five months | p50 / p95 |
|---|---:|
| average speed | 0.12 / 0.16 |
| points on each day | 0.23 / 0.88 |
| its track, the first point in each ten minutes | 1.4 / 16.9 |
| its track, every point | 4.5 / 97.1 |

The goal was less than 20 ms for four questions. Half of the answers take far less, and so do 95 in 100, except for the tankers of a whole region:

| | p50 / p95 |
|---|---:|
| How many different tankers, five months | 9.7 / 31.0 ms in a region, 1.7 / 10.1 near a city |
| The average speed of a ship, five months | 0.12 / 0.16 ms |
| The positions from 12:03:17 to 12:04:43 near a city, though the file's step is 300 s | 0.27 / 0.57 ms |
| A ship's track of five months, one point in each ten minutes | 1.4 / 16.9 ms |

Three things take longer. For a single day in a large region, a file that is only sorted by place has to look through five months of it: 30.4 ms, or 7.5 ms with `--by-time`. To count different ships for each day, a region's ships have to be told apart 151 times. And the longest track has 200,851 points: to write and send so many lines, with times and values, takes about 130 ms.

**The program itself:**

| Package | Size | After step 50 | Below 524,288 B |
|---|---:|---:|---:|
| `macos-arm64` | 500,272 B | 488,376 B | 24,016 B |
| `linux-x86_64` | 507,104 B | 488,032 B | 17,184 B |
| `linux-arm64` | 492,992 B | 476,304 B | 31,296 B |

This step's budget was 3,072 B, and it took 12 to 19 KB. It would have been more without what was saved elsewhere:

| What | Saves |
|---|---|
| A release's program is compiled as a whole, so what is the same in two files is there once | 6 KB (x86-64), 13 KB (arm64), 16 KB (macOS) |
| On macOS the linker is told what the compiler is told: not to copy functions into others, and not to unroll loops. With GitHub's older compiler the program is also 4 to 6 % faster than after step 50 | 6 to 7 KB of these |
| The page, the command line's help and Leaflet lie packed tighter | 5 KB |
| On Linux, lists of texts are one text each. A list of pointers needs 32 B for each of them, 24 of these only to be put right when the program starts | 3 KB |
| On macOS, no list of where functions begin, which only debuggers read, and a signature for pages of 16 KiB | 5 KB |

A file on macOS grows by 16 KiB at a time. What counts is how much code can still be added, wherever it goes, before it is too large: 16,006 B on macOS, 16,804 B on Linux x86-64 and 31,012 B on arm64. With the compiler of GitHub's machines (Apple clang 17, this Mac has 21) the macOS program has 500,208 B, after 504,840 B, and there is room for 9,258 B. After that something has to go before something new can come.

**What could be asked before** takes about as long as it did, but for two kinds of work: sums for each hour in a large region, and `import` in a program that was built with this Mac's compiler. The release programs of step 50 and of this one got the same work, in turns; what counts are the processor's cycles:

| | GitHub's compiler, as in our packages | This Mac's |
|---|---:|---:|
| Tiles, counts, histograms, exports: 12 kinds | 4.1 % fewer | 0.3 % more |
| Questions about values: 9 kinds | 2.1 % more | 3.2 % more |
| … of these, the average speed for each hour in the whole Gulf | 11.6 % more | 11.6 % more |
| `build`, `merge`, `verify` | not measured | 1 to 4 % more |
| `import` of 2 million rows with place and time | 3 % fewer | **31 % more** |

On Linux (arm64, 2 processors, our package) five kinds of counts take 0.5 % longer.

`import` itself wasn't changed. For each character of a number it looks into a list of 15 whether it can be in one, and on macOS that takes up to four times as long if this list happens to cross a multiple of 16 bytes in the program. With this Mac's compiler it now does. That was found by the last measurement, after 27 processor hours of fuzzing exactly these sources, so they stay as they are. Step 52 compares instead of looking it up: 12 to 13 % fewer cycles than after step 50, with both compilers.

## The choice between three ways

A question about a place can be answered by place, step by step in the order of time, or ship by ship. All three give the same answer. But the wrong way can take a hundred times as long, and which one is right depends on the question: how large the box is, how long the window, which conditions, how many different ones are counted. So the program estimates what each way takes, and takes the least.

Those estimates had never been measured. That was done late in this step: random questions (tiles, boxes, polygons with 4 to 64 sides, windows from a second to all times, conditions, every kind of answer) were asked in all three ways, 6,000 of them to one day of ships (8,092,890 points) and 1,800 to four weeks (220,583,744). The prices were fitted to those times.

What was wrong:

| Found | Corrected |
|---|---|
| To learn how many points a condition lets through, the program looked at the first blocks of the place. In a file that is sorted by place those are all in one corner | it looks at every fourth block, 64 at most, spread over the whole place, and for no more than a tenth of the time that the answer takes at most |
| Ship by ship it knew only how many points lie in the box, not how many pages and blocks have to be looked at to find them | both are estimated, from a few hundred blocks of the tracks if it is close |
| The price of a pair of a ship and an hour (or a pixel) was the same for a handful and for millions, and each point in a map tile was taken for a new pair. Really a ship stays in a pixel for many points | counted by what is likely, and many pairs cost more than few |
| A polygon's search for its places wasn't charged if the answer then went another way | it is |
| The prices were fitted to ships with some 500 points each. Trips with two points, 100 fleets or a single ship were asked as if they were such ships (see below) | each name costs something ship by ship. By place and by time the different names among 64 neighbors are counted (below) |
| `where=ship:any`, every ship but nobody's points, was priced like a single ship, because it is one range of names | the names in each range are counted |
| The time index alone was priced up to 15 times too low for spans shorter than the file's step (`every=7`), also in what counts against the server's limit | the borders that it goes through and the comparisons within a step are counted, and if the index has really read more than was expected, that counts against the limit |
| 64 neighbors were taken to be points of few ships. But among taxis they have about 33 different names, and for each one a sum has to be found | up to 8 times 64 neighbors are looked at, by place and by time: how many different names they have. In a place with fewer than 16,384 points that would take longer than it can save. There about a third of the 64 is assumed, and more if the names have few points each |
| A ship stays in its pixel for a while, and the same was taken for everything else that has a name. But a state, or a type, isn't one ship's: in a map tile 64 neighbors can have 64 pairs of a pixel and a state | the same look counts these pairs; about every second one is new, whatever has the name |
| One wrong date is enough to stretch a file's time to decades. Then a month with nearly all points was taken for one that is nearly empty, and the answer was looked for in the slowest way, or a server was busy with it for longer than it may be | in a file with the order of time it is looked up how many of its points a window has, and in every file they are counted in the place if that has more than 65,536 points (next row); the 16 steps that stand for all are chosen half by what is in them and half by the clock; and the time index is told how many seconds it may read |
| A window was taken to have the same share of a place's points as of all. But in a fleet that grows, the last 90 days have half of all points, and only a twentieth of those in the city where it began. To read their times was priced nine times too high: such a question could be refused for nothing | they are counted in up to 16 pieces of the place, also if there is only one way to the answer: then it's only about what the question may cost |
| By time a place's edge was taken to cut as many groups of 64 points in each hour as in the whole file. So some days of a month in one city, with many taxis, were asked by place, and took two to four times as long | an hour has fewer points, and they are farther apart: the same points spread over four times as many hours are cut into twice as many groups, and not into four times as many. And where several pieces of a place lie in one group of 64, that is counted once |
| In the order of time everything was priced as if nobody had asked before | half, if the cache has room for all of it |

Then new questions were asked, which the prices were not fitted to: 3,000 to the day of ships and 450 to the four weeks. How much longer the answers took than with the best way for each question:

| The way is chosen | One day: all answers | one answer, on average | over 3 times and 0.3 ms longer | Four weeks: all answers | one answer, on average | over 3 times and 0.3 ms longer |
|---|---:|---:|---:|---:|---:|---:|
| as before this was measured | +31.2 % | +6.7 % | 50 | +24.6 % | +12.9 % | 11 |
| **as now** | **+6.9 %** | **+1.5 %** | **6** | **+4.4 %** | **+4.0 %** | **3** |
| always by place | +109.0 % | +44.2 % | 333 | +191.6 % | +631 % | 113 |
| by time wherever that is possible | +68.6 % | +41.0 % | 339 | +124.4 % | +1,334 % | 112 |
| always ship by ship | +351.9 % | +287.2 % | 1,737 | +271.5 % | +1,637 % | 261 |

239 of these questions aren't in the table: the time index alone answers them in less than half the time of each of the three ways.

To choose takes time as well, because the program looks into the file before it decides: 8 % of the answers' time for the day and 1.6 % for the four weeks, where it was 1 % and 0.3 %. Half of the questions take less than 0.012 ms longer for it, and about the four weeks less than 0.14 ms. With that included, all answers about the day together take 17 % less time than before, and those about the four weeks 21 % less.

The same questions were put to files of other shapes: to that day of ships as a million trips of two points, a million of eight, 100 fleets, and a single ship; to a week of Beijing's taxis, as they are, with a type that changes along the way, and with one point that is dated 1980; and to four that were made up: a fleet that grows, buses that stand in ten depots at night, 9,000 taxis in one city, and points of which most have a date but no time of day.

| Points | Questions | Before: all answers | one answer, on average | over 3 times and 0.3 ms longer | Now: all answers | one answer, on average | over 3 times and 0.3 ms longer |
|---|---:|---:|---:|---:|---:|---:|---:|
| the day of ships as 100 fleets | 525 | +184.9 % | +61.6 % | 33 | +6.8 % | +1.8 % | 0 |
| … as a single ship | 519 | +155.1 % | +55.6 % | 41 | +20.9 % | +3.2 % | 5 |
| … as trips of two points | 736 | +21.4 % | +3.6 % | 9 | +11.5 % | +1.4 % | 2 |
| … as trips of eight points | 743 | +17.3 % | +4.9 % | 8 | +8.7 % | +2.0 % | 1 |
| Beijing's taxis, one week | 567 | +17.2 % | +24.9 % | 25 | +4.9 % | +2.7 % | 2 |
| … with a type that changes along the way | 548 | +20.1 % | +21.6 % | 14 | +4.8 % | +2.7 % | 1 |
| … with one point of 1980 | 594 | +23.1 % | +19.3 % | 48 | +8.3 % | +6.3 % | 32 |
| a fleet that grows | 290 | +16.1 % | +17.4 % | 25 | +3.2 % | +7.4 % | 12 |
| buses in ten depots at night | 274 | +33.2 % | +25.0 % | 13 | +5.4 % | +4.9 % | 3 |
| 9,000 taxis in one city | 145 | +25.0 % | +50.0 % | 5 | +21.6 % | +6.7 % | 1 |
| most points without a time of day | 378 | +4.0 % | +7.4 % | 6 | +2.8 % | +4.0 % | 5 |

Where more than 10 % are left, one or two kinds of questions make half of it or more, and all but one went the same way before. A single ship: a map tile of the whole world with the different types of all its points (78 ms, by place 38), and spans of 7 seconds (below). Trips of two points: how many different ones there are in a large box (69 ms, trip by trip 22). One city: how many different taxis on each day inside of a star with 24 corners (2.6 s, taxi by taxi 1.3 s). The one that got worse: the different types of each taxi in another star (1.3 s, before 0.8 s, by the best way 0.6 s).

What is left, and known: A question that names one or a few ships is sometimes answered by place where their tracks would be quicker. Among 413 such questions about the day of ships, 8 took 0.1 to 0.5 ms instead of about 0.01 ms, and among 154 about the made-up files 13 did, one of them 5.6 ms instead of 0.1 ms. Before the prices were fitted that was so for none and for 5. A short window in a tiny place, when the cache is empty, can take 0.3 to 1.1 ms instead of 0.02 ms, because each look into the file counts more than the numbers in it. Whether the cache really holds what it has room for, the estimate can't know: on a server with many files it may be wrong. In a place with at most 65,536 points the window is taken to have the share that it has of all points, or, in a file without the order of time, of the time: counting them could take longer than the answer. And spans that are shorter than the file's step (`every=7`, where a step has 300 seconds) can take up to twice as long as they have to, as before: the time index alone answers them, where it would be quicker to go by place.

Reviewers and readers suggested three other repairs. Two of them were right in part, and that part was taken over: how far the times of a place reach, and how the steps of a window differ. The third one, a higher price for each name among 64 neighbors, made it worse for ships, which have few, and was right for taxis, which have many. So now the program looks. The unit tests now hold the program's own choice against all three ways, by the work that each one does, for random questions and for most of the cases above. For the others they check the price itself. The program that took the times isn't part of the repository: it needs the large files.

## Review

Two rounds, by models that could change nothing. Round 1: Claude Opus 5.6 the counting, Claude Opus 5.5 the page, Claude Fable 5.2 the library, Python, DuckDB and the browser reader, Gemini 4 Neon the format, its writer and `verify`, Gemini 4 Carbon the server and the commands, Gemini Helium the tests. Round 2: GPT-6.3 Astra (Codex) what a damaged file or a large question can do, Claude Fable 5.2, Gemini 4 Neon and Gemini 4 Carbon the repairs and everything around them. In what the server, the commands and the library say about right files, nobody found a wrong count of ships or a wrong track. What they did find:

| Found in round 1 | Corrected |
|---|---|
| While `build` puts its sorted pieces together, the new `src/sorter.c` could read behind the end of a buffer if writing failed at that moment | it stops at once |
| Damaged files with right checksums: `verify` could read up to 8 MB behind a section that is too short; bytes that must be 0 weren't looked at; a point of a track could have no second | all refused, and a damaged file for each |
| By place and ship by ship could disagree in a damaged file, and an export then ended as if all were well | the server counts the rows against each other. An export by place that doesn't fit breaks off, one ship by ship is refused before its first row, and the log says why. (`gpstiles export` and the library don't compare. `gpstiles verify` finds such a file) |
| The limit on pairs of a group and a name counted a pair again for each thread and each segment, so cheap questions were refused; and one question could take 1 GiB before it was refused | one list for all, in which each pair is once. Refused after 7.5 MB in the test that took 13 MB before |
| If a box has too many pieces by place, the question was refused although it is cheap ship by ship | it goes that way |
| `limit=10` gave nine names if the points without a name had a place among them | they come last, in addition |
| On the page: "no ship" could be ticked; under an average the list left out names; a late answer to a click undid a tick; Shift and a click let go of a ship | corrected |
| `--mem`: `build --tracks` recommended the very number that it had just refused | corrected |
| Several tests that a wrong program would have passed | sharper, or new |

| Found in round 2 | Corrected |
|---|---|
| Damaged files again: a frame that hides a missing second, two pages of names that contradict each other at their border, and a number that doesn't fit into 32 bits and was taken for a small one | refused. For the last one, the fault is step 50's: until this step only `verify` finds such a file |
| An export ship by ship paid one unit of work for a condition of hundreds of ranges | it pays for each |
| On the page: a link with `track=any` drew all ships as one; a click under an average could follow a ship that isn't on the map; "Only these" worked while zones were on their way, which ended in an error; two ships beside the 180° line were shown with the whole world; a track around half the world could be drawn beside the screen; a ship's silence wasn't dashed if the file covers years | corrected, and a test for all of them |
| Asked for each name with room for too few, the library worked out the whole answer before it said so | it says so first. For spans of time (`every`) it still says so at the end |

Not changed:

- **Other wrong contents of a damaged file.** A file whose checksums are right, but whose tracks were made from other points, gives other answers. A reader can't know that without reading everything. `verify` does.
- **Counting a single ship among a million** (`by=ship` or `of=ship` together with `where=ship:…`, as the page does for a followed ship that isn't among the first 100 names) goes through a list of all names: about 1 ms and 16 MB. Its track doesn't.
- **DuckDB opens a scan of tracks twice:** first to learn whether the question is allowed and how many rows there are at most, then to read them.
- **A tick while the timeline plays** also asks for the track of the moment in which it was made. The answer is right, and is not used for long.
- **Bringing the threads' lists of pairs together** happens one thread at a time. One reviewer expected that to be slow. It wasn't measured by itself. If a single file is asked ship by ship, there are no such lists. By place there can be, and for several segments (`.gpsm`) also ship by ship, because a ship can be in more than one of them.

Two rounds are the limit. The repairs of round 2 were read once more before publishing, together with these documents: that is the first row of the next table but one.

## Found by the tests on the way

| Found by | What it was |
|---|---|
| The end-to-end test, against plain Python | `/export.csv?order=track&every=N` said in `X-Total-Points` how many points the first span of each ship had, not how many there are |
| A golden file made for it | `verify` didn't see that the last name's points ended too late, if the page behind them was the last one. It compares the last name's end with the number of points now |
| The page's tests | a fifth ship that is followed got no color; a double click, which zooms, lost those that were followed before; the reason why a track is missing vanished with the next list; a name that nobody has stayed in the address |
| The planted bugs | the contract test accepted any number of rows as "at most so many": for a polygon it is exact, and is checked now. Six changed pages passed at first, and the tests have cases for them now: more than 100 names on both sides of the 180° line, a list that asks for an unknown name, two ships far apart, a slow double click |
| 660 random questions to all five months and to one day of ships, each asked in every way there is | "Ship by ship" was priced as if all points of a ship had to be read, and not only those in the box and the window. So a question like "different ships for each day" went by place although that takes many times longer, and 9 of 12 for a region and all five months were refused as too much work. All questions together took 1.8 to 2.1 times what the best way takes. Since then none is refused. The choice was measured and repaired once more later: see "The choice between three ways" |
| The library's own test | the list of pairs was put in order by several threads. The library must not start any, because it lives in other people's programs |
| Looking at the page with all ships | a ship that is followed but isn't among the first 100 names of the list stood there with "0 points" |
| An end-to-end test that failed in all three builds: 65,537 ships with two points each, second by second | It wanted to see the limit on pairs of a second and a ship, but its question went ship by ship, where there is no such limit. Why that way, if it took longer? Because the program unpacked the same 64 numbers again for each of these ships. It keeps them now: different ships every 10 minutes took 14.3 ms and take 3.8 ms; by place it is 6.0 ms. Ships with many points gain up to 6 % |
| The same file as a map tile | By time the program believed that 16 points in a row belong to the same ship, which two points can't |
| The end-to-end test in which each read of a command fails once | It wanted an error each time. But `count` now reads some pieces only to learn what each way would cost: 7 of the 67 reads of one command. If one of these fails, the answer comes all the same. The test now holds it against the answer without a fault, and still wants an error for the other 60 |

## Found after the reviews

Every sentence of these documents and the repairs of round 2 were read against the code before publishing, by Claude Opus 5.6 in nine parts, and each finding was tried to be refuted by another one. 71 were left. What was repaired then was read again, six times in all, which gave 86 more. Most of them are about texts and tests, and some about the choice between the three ways (above). Eight are other faults of the program:

| What it was | Corrected |
|---|---|
| **A scan of tracks could stop in the middle.** The library, Python and DuckDB say before the first row whether a question is too much work. For tracks that estimate was too low, so with many ranges of a column whose neighbors differ widely the rows ended halfway with an error, and it spoke of a polygon that nobody had asked for | The estimate is an upper limit now. If it is too high, the library goes through all of it once without giving rows, and only what really has to be read counts. So a scan that has begun gives every row, and questions that read little of a large file aren't refused any more |
| **"How many points in each hour?"** was always counted by the time index if that is quicker than reading all times, also where the tracks need a fraction of the work. For a region with tens of thousands of pieces of the file the answer was slow, or refused | The tracks are compared as well |
| **A narrow polygon across a large region,** a shipping lane for example. In a file with tracks its points were often counted ship by ship, because the program reckoned with those in the polygon alone. Ship by ship it has to look at all points in the polygon's bounds. Such a question could take many times as long as without tracks, or was refused | It reckons with the points in the bounds. On narrow strips the unit test now finds no more work than without tracks, except for the few blocks that it looks at before it chooses |
| **In DuckDB:** a place, a time or a filter that is NULL means "no rows". But the extension put the question without it first, and only then left out the rows. If that was too much work, or had too many spans of time, the statement failed. It was so with older questions already; with the tracks of all ships it became likely | It asks for a time in which no point can be |
| **On the page:** names can have spaces. After following MARY and ANN, a click on MARY ANN drew no line, because the page took the question for the one before | It tells them apart |
| **On the page:** if more than 100 names were ticked that aren't among the 100 with the most points in view, some of them stood there with "0 points" | It asks for as many as are missing |
| **A polygon with very many pieces, in a file with tracks.** If nothing but the tracks is left to answer such a question, one of the repairs of the choice let the program look into them without having opened them: it would have crashed. No published version had this fault | They are opened, and a test asks such a question |
| **In the browser reader:** the repair of the choice called a function that the WebAssembly build doesn't have. So that build would have failed, and only GitHub would have told | It is left out there: the browser reader always asks by place |

The others: the check with all ships stopped after an hour at its own last part, because two parts of the script used the same variable (its answers until then were right). A dozen tests could have failed on a slow machine or with an older Python although nothing is wrong. Two more failed with other random numbers than the usual ones (`TEST_SEED`), one of them, from step 49, with every fourth seed: they wanted points where only chance puts some. An alarm of a fuzzer on Linux that would have been false. And about 60 sentences that were out of date, counted wrong or promised too much.

## Found after the push

Two of GitHub's jobs failed. No answer was wrong. Both causes are repaired, each in a commit of its own.

| What failed there | Why | What was done |
|---|---|---|
| The macOS package leaves too little room: 4,694 B, and 8,192 B are asked for. It had 518,368 B, and the same sources had given 500,320 B here, with the same version of the compiler | Apple's `codesign`, with which this step signed the program anew for pages of 16 KiB. That of macOS 15 leaves 18,000 B empty for a certificate's signature, also in a program without one, and that of this Mac (macOS 27) doesn't. So the package depended on the system on which it is built | A script of 64 lines, `tools/macho_sign.py`, writes the signature from nothing but the program. `codesign --verify --strict` checks it, and a test wants it to be without a gap. The program has lost another 112 B |
| The job for GCC on x86-64 was stopped after 90 minutes, with two of its checks not yet over. For step 50 it had needed 62 | The machine was slower that day: the tests before the packages took 61 minutes instead of 41, half as long again. `make tsan` on the Mac came to 80 minutes | The packages and the validators have jobs of their own beside the tests, so the longest way is shorter by a third. The limits are 120 minutes for the tests and 150 for `make tsan` |

## Proof the tests catch bugs

296 mistakes were put into a copy of the program, one at a time, and the tests ran on each. All 296 are caught by the tests as they are now. 63 of them slipped through at least once before, because a test was missing or not sharp enough, or because they were planted where they change nothing.

Seven more were never caught, and were taken out. In five of them a later look finds the same: a temporary file that couldn't be written is too short when it is read back, for example. The sixth, that rows along a track are read further than the conditions need, costs only time, and no test measures that. The seventh changes one of the numbers from which the program estimates what a small polygon takes by place. None of 72 questions about strips was answered in another way then.

<details><summary>The 296 bugs, and what caught each</summary>

<details><summary>Tracks in a file and the questions along them: 27 bugs</summary>

| Planted bug | Caught by |
|---|---|
| The first name's first span is taken for the last one's | `test_values.c`: `measured_in_a_file` |
| A name's first span goes on from the name before | `test_values.c`: `measured_in_a_file` |
| Spans begin at 1970 although a window begins elsewhere | `test_values.c`: `measured_in_a_file` |
| A segment's own numbers for the names | `test_values.c`: `measured_in_segments` |
| Values with a segment's own numbers | `test_values.c`: `measured_in_segments` |
| Each second one too late | `test_values.c`: `measured_in_a_file` |
| Points that a condition lets through only by their neighbors | `test_values.c`: `measured_in_a_file` |
| A point outside of the polygon | `test_values.c`: `measured_in_a_file` |
| The window of time isn't asked | `test_values.c`: `measured_in_a_file` |
| The names asked for aren't asked | `test_values.c`: `measured_in_a_file` |
| Points behind a stretch are left out | `test_values.c`: `measured_in_a_file` |
| The name is missing in the values | `test_values.c`: `measured_in_a_file` |
| One row too many | `test_values.c`: `measured_in_a_file` |
| The receiver's word doesn't end it | `test_values.c`: `measured_in_a_file` |
| The names of the first segment only | `test_values.c`: `measured_in_segments` |
| Each second name is left out | `test_values.c`: `measured_in_a_file` |
| Points without a name aren't asked for | `test_values.c`: `measured_in_a_file` |
| No limit for the work | `test_values.c`: `rows_of_tracks_have_their_price` |
| Conditions cost nothing | `test_values.c`: `rows_of_tracks_have_their_price` |
| A file without tracks is asked for them | `test_values.c`: its program crashes |
| Rows by place although tracks were asked for | `test_values.c`: its program crashes |
| A span before the first one | `test_values.c`: `first_points_of_spans` |
| Every=1 gives all points of the same second | `test_values.c`: `measured_in_a_file` |
| A name's later segment comes before its earlier one | `test_values.c`: `measured_in_segments` |
| A name's next segment begins a span of its own | `test_values.c`: `measured_in_segments` |
| The row at which a receiver has stopped comes again | `contract.c` |
| A receiver that has stopped once stays stopped | it never comes to an end, and the test's time runs out |

</details>

<details><summary>The commands, the library, Python and DuckDB: 32 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Each batch's rows are numbered from 0 | `contract.c` |
| A batch's first row is only that of the batch before | `contract.c` |
| Each column of a track has the values of the one before it | `contract.c` |
| A scan of tracks forgets every | `contract.c` |
| The handles of a scan of tracks don't take turns | `contract.c` |
| A cancelled scan of tracks goes on | `contract.c` |
| A scan of tracks counts a polygon's rows as those of its box | `contract.c` |
| A file without tracks says that the question is wrong, not that it has none | `contract.c` |
| A scan of tracks asks for the points of all times | `contract.c` |
| Tracks come by place in Python | `test_tracks` (Python's package) |
| Python forgets every | `test_tracks` (Python's package) |
| Len() of tracks tells the points, not the rows | `test_tracks` (Python's package) |
| The number of different names is told as a sum | `test_how_many_different_names` (Python's package) |
| A tile of names has averages | `test_how_many_different_names` (Python's package) |
| Info() says that the tracks go by the first column | `test_tracks` (Python's package) |
| A server client's limit is dropped | `test_a_server_says_the_same` (Python's package) |
| A server client's export comes by place | `test_how_many_different_names` (Python's package) |
| A server client's export forgets every | `test_how_many_different_names` (Python's package) |
| The build of a file forgets the tracks | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| Build() forgets the tracks | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| A wrong column for the tracks is only found after the import | `test_refusals_say_what_to_do` (Python's package) |
| The rows of tracks are read by several threads in DuckDB | `test_tracks` |
| DuckDB's scan forgets every when it runs | `test_tracks` |
| Count(*) of tracks isn't read | `test_tracks` |
| Different names are told as points in DuckDB | `test_different_names` |
| A cell's different names are its points in DuckDB | `test_different_names` |
| DuckDB has room for 65,536 groups of names only | `test_different_names` |
| DuckDB ignores every without by_track | `test_tracks` |
| By_track := false asks for tracks | `test_tracks` |
| Gpstiles_info() tells an empty name where there are no tracks | `test_info` |
| Gpstiles_info() names the first column | `test_tracks` |
| A file that has lost its tracks is read by place | `test_prepared_statements` |

</details>

<details><summary>What a question costs: 5 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Every point of the names is counted, also those outside of the place | `test_values.c`: `many_points_are_asked_by_track` |
| The window's share isn't taken into account | `test_values.c`: `ships_that_stay_in_their_pixels_are_asked_by_time` |
| A look at each block costs nothing | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| Tracks are never taken for a place | `test_values.c`: `many_names_have_their_price` |
| Tracks are always taken | `test_values.c`: `many_names_have_their_price` |

</details>

<details><summary>Memory or a file that fails: 14 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Without memory for the tracks their temporary file stays open | `fault_values.c`: values_build_tracks |
| The temporary file of the tracks is never closed | `fault_values.c`: values_build_tracks |
| Names whose page can't be read have no points | `fault_values.c`: values_measure_tracks |
| Points that don't fit into memory any more are lost | the fault tests' program crashes |
| A section of tracks that couldn't be written is there all the same | `fault_values.c`: values_build_tracks |
| A build goes on without its tracks | `fault_values.c`: values_build_tracks |
| A merge goes on without its tracks | `fault_values.c`: values_merge_tracks |
| Verify calls a file damaged when memory runs out | `fault_values.c`: values_verify_tracks |
| A page of names that can't be read has the names of the page before | it never comes to an end, and the test's time runs out |
| Rows end where a block can't be read, as if there were no more | `fault_values.c`: values_measure_tracks |
| A cursor for tracks isn't given back | `fault_values.c`: values_measure_tracks |
| The pairs of names and groups stay after a mistake | `fault_values.c`: values_measure |
| No memory for more pairs, so some names don't count | `fault_values.c`: values_measure |
| Seconds and places of tracks that can't be read are those of the points before | `fault_values.c`: values_measure_tracks |

</details>

<details><summary>The server and the browser reader: 27 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Any other order is taken for none | `test_tracks_are_in_order` |
| Every without order=track is overlooked | `test_tracks_are_in_order` |
| Tracks without a place have no box | `test_tracks_are_in_order` |
| The version isn't asked if there is no place | `test_tracks_are_in_order` |
| Damage that is known doesn't matter to tracks | `test_tracks_are_in_order` |
| The head tells of all rows, not of those that come | `test_tracks_are_in_order` |
| The total is that of the first span | `test_tracks_are_in_order` |
| The rows come without their spans | `test_tracks_are_in_order` |
| The rows come by place | `test_tracks_are_in_order` |
| The command loses a row whenever its buffer is full | `test_tracks_are_in_order` |
| The command keeps the last rows for itself | `test_tracks_are_in_order` |
| The command's rows have no limit | `test_tracks_are_in_order` |
| --every without --by-track is overlooked | `test_tracks_are_in_order` |
| A dataset has tracks if its last segment has | `test_tracks_are_in_order` |
| A segment's other category will do | `test_tracks_are_in_order` |
| Tracks_bytes of the last segment only | `test_tracks_are_in_order` |
| A limit without names is overlooked | `test_answers_about_values` |
| Limit=0 is taken for no limit | `test_answers_about_values` |
| Any limit will do | `test_answers_about_values` |
| --limit without --by is overlooked | `test_answers_about_values` |
| The smallest groups come first | `test_answers_about_values` |
| The points without a name are left out of the largest | `test_answers_about_values` |
| Groups_in_all is the number of those that are shown | `test_answers_about_values` |
| The limit cuts the names off before they are put in order | `test_answers_about_values` |
| The HTTP side forgets the limit | `test_answers_about_values` |
| The HTTP side forgets the spans | `test_answers_about_values` |
| Different names are written with a sum's words | `test_answers_about_values` |

</details>

<details><summary>The map page: 54 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Five can be followed | `test_the_list_and_the_lines` |
| Two get the same color | `test_the_list_and_the_lines` |
| The line of one that was let go stays | `test_the_list_and_the_lines` |
| The dot of one that was let go stays | `test_the_list_and_the_lines` |
| A line around the world at the 180° line | `test_long_tracks_the_date_line_and_the_player` |
| The tracks lie on another copy of the world | `test_long_tracks_the_date_line_and_the_player` |
| Silence isn't shown | `test_the_list_and_the_lines` |
| An hour exactly is a silence | `test_the_list_and_the_lines` |
| A track of years is dashed all over | `test_long_tracks_the_date_line_and_the_player` |
| A short time shows the track of all times | `test_the_list_and_the_lines` |
| The point at the end of the time is missing | `test_the_list_and_the_lines` |
| The point at the beginning of the time is missing | `test_the_list_and_the_lines` |
| The dot is where the track begins | `test_the_list_and_the_lines` |
| A click looks at one pixel only | `test_a_click_on_the_map_finds_who_was_there` |
| A click means nobody if most of the points are nobody's | `test_a_click_on_the_map_finds_who_was_there` |
| A click asks for one name only | `test_a_click_on_the_map_finds_who_was_there` |
| A click means all times | `test_a_click_on_the_map_finds_who_was_there` |
| A click means all points | `test_a_click_on_the_map_finds_who_was_there` |
| A click takes the one with the fewest points | `test_a_click_on_the_map_finds_who_was_there` |
| Shift makes no difference | `test_a_click_on_the_map_finds_who_was_there` |
| A second click doesn't let go | `test_a_click_on_the_map_finds_who_was_there` |
| A double click follows, too | `test_a_click_on_the_map_finds_who_was_there` |
| A double click loses those that were followed | `test_a_click_on_the_map_finds_who_was_there` |
| The address doesn't say who is followed | `test_the_list_and_the_lines` |
| A name in the address isn't written for a link | `test_the_list_and_the_lines` |
| Another data set shows the track of the one before | `test_tracks_that_cannot_be_had` |
| Half an answer is drawn | `test_tracks_that_cannot_be_had` |
| A wrong name takes the others with it | `test_tracks_that_cannot_be_had` |
| Nobody hears of a wrong name | `test_tracks_that_cannot_be_had` |
| The reason stays when the track is there | `test_tracks_that_cannot_be_had` |
| A track that failed is never asked for again | `test_tracks_that_cannot_be_had` |
| Nobody is a name of its own | `test_the_list_and_the_lines` |
| Nobody is a name of its own on both sides of the 180° line | `test_long_tracks_the_date_line_and_the_player` |
| Only the first 100 names of both sides are added up | `test_long_tracks_the_date_line_and_the_player` |
| 'Only these' takes the others off the list | `test_the_list_and_the_lines` |
| Those that are followed aren't first | `test_the_list_and_the_lines` |
| The names of both sides aren't put in order | `test_long_tracks_the_date_line_and_the_player` |
| The text next to the mouse is that of the last point near it | `test_a_click_on_the_map_finds_who_was_there` |
| A text with quotes keeps the CSV's | `test_a_click_on_the_map_finds_who_was_there` |
| 'Zoom to them' shows the first one | `test_the_list_and_the_lines` |
| 'Only these' means the first one | `test_the_list_and_the_lines` |
| The CSV has all times | `test_the_list_and_the_lines` |
| A thinned-out track stays so in a short time | `test_long_tracks_the_date_line_and_the_player` |
| A picture has the tracks of the one before | `test_long_tracks_the_date_line_and_the_player` |
| A click on a zone follows a ship, too | `test_tracks_that_cannot_be_had` |
| Points of nobody have the list, too | `test_tracks_that_cannot_be_had` |
| A name is taken for HTML | `test_the_list_and_the_lines` |
| The note doesn't say that points are left out | `test_the_list_and_the_lines` |
| The list asks for a name that isn't there | `test_tracks_that_cannot_be_had` |
| A rare one that is followed isn't in the list | `test_tracks_that_cannot_be_had` |
| An answer to a click that comes late still counts | `test_a_click_on_the_map_finds_who_was_there` |
| The list hides why it is empty | `test_tracks_that_cannot_be_had` |
| One whose track comes while another one is asked for has no points | `test_tracks_that_cannot_be_had` |
| The number of further names forgets those that aren't in view | `test_long_tracks_the_date_line_and_the_player` |

</details>

<details><summary>The map page's list of names: 13 bugs</summary>

| Planted bug | Caught by |
|---|---|
| The points without a name stand among the names | `test_the_list_and_the_lines` |
| The points without a name are missing in a long list | `test_long_tracks_the_date_line_and_the_player` |
| Nobody can be ticked | `test_the_list_and_the_lines` |
| A list that is too much work is asked for again and again | `test_tracks_that_cannot_be_had` |
| A track that is too much work is asked for again and again | `test_tracks_that_cannot_be_had` |
| A click forgets the conditions | `test_a_click_on_the_map_finds_who_was_there` |
| A double click long after a click undoes it | `test_a_click_on_the_map_finds_who_was_there` |
| A tick is undone by the click before it | `test_a_click_on_the_map_finds_who_was_there` |
| A click at the 180° line knows one side only | `test_a_click_on_the_map_finds_who_was_there` |
| Of both sides of the 180° line the names aren't added up | `test_a_click_on_the_map_finds_who_was_there` |
| Shift lets the first one go | `test_a_click_on_the_map_finds_who_was_there` |
| While zones are shown the page asks for a click on the map | `test_the_list_and_the_lines` |
| A shape that is drawn doesn't hear of zones and tracks | `test_a_click_on_the_map_finds_who_was_there` |

</details>

<details><summary>The map page after the reviews: 12 bugs</summary>

| Planted bug | Caught by |
|---|---|
| An address with "any" follows everybody as one | `test_other_addresses_and_the_other_side_of_the_world` |
| A name that is there twice takes another one's place | `test_other_addresses_and_the_other_side_of_the_world` |
| Under an average a click finds who has the most points of all | `test_other_addresses_and_the_other_side_of_the_world` |
| Under an average a click finds somebody without that number | `test_other_addresses_and_the_other_side_of_the_world` |
| The silence of a short track depends on the time of the whole file | `test_other_addresses_and_the_other_side_of_the_world` |
| The note counts points of another time | `test_other_addresses_and_the_other_side_of_the_world` |
| "Only these" while the zones are on their way | `test_other_addresses_and_the_other_side_of_the_world` |
| A click means a ship while the zones are on their way | `test_other_addresses_and_the_other_side_of_the_world` |
| An answer to a click comes after another address | `test_other_addresses_and_the_other_side_of_the_world` |
| Why a click found nobody is said of another view, too | `test_tracks_that_cannot_be_had` |
| "Zoom to them" shows the whole world for two ships at the 180° line | `test_other_addresses_and_the_other_side_of_the_world` |
| A long track lies on another copy of the world | `test_other_addresses_and_the_other_side_of_the_world` |

</details>

<details><summary>What the reviewers found: 24 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A merge goes on in a run whose record nobody took | `test_build.c`: `a_merge_ends_where_something_fails` |
| A temporary file may name more names than there are | `test_build.c`: `tracks_of_a_name_that_there_is_not` |
| A track's block may say that points have no second | `test_format_golden.c`: `golden_tracks_match_format_spec` |
| The reserved bytes of a page of names aren't looked at | `test_format_golden.c`: `golden_tracks_match_format_spec` |
| A name may begin before the one before it | `test_format_golden.c`: `golden_tracks_match_format_spec` |
| A name may begin behind the last point | `test_format_golden.c`: `golden_tracks_match_format_spec` |
| The last name may end anywhere | `test_format_golden.c`: `golden_tracks_match_format_spec` |
| So many pairs as one likes | `fault_values.c`: values_too_many_pairs |
| The pairs left at the end don't count toward the limit | `fault_values.c`: values_too_many_pairs |
| Whoever allows more work gets no more pairs | `fault_values.c`: values_too_many_pairs |
| One pair too few is allowed | `fault_values.c`: values_too_many_pairs |
| A command has the limit of pairs of a server | `fault_values.c`: values_too_many_pairs |
| A name of two segments counts twice | `test_values.c`: `measured_in_a_file` |
| Rows of tracks that have other points than counted are a right answer | `test_damaged_tracks` |
| A dataset doesn't say whose tracks it has | `test_tracks_are_in_order` |
| The points without a name take the place of one | `test_answers_about_values` |
| Names are ranked by all points, also with of= | `test_answers_about_values` |
| The browser's reader takes the tracks of a file on a server | `test_a_server_gives_the_same_answers_as_the_disk` |
| Tiles of names say decimals | `test_conditions_choose_points` |
| A frame may have points without a value although its page says there are none | `test_format_golden.c`: `golden_values_match_format_spec` |
| A page of names may begin elsewhere than the one before it ends | `test_damaged_tracks` |
| Conditions along tracks have no limit | `test_limits_of_names_and_rows` |
| A number beyond 32 bits is taken for a small one in the rows | `test_format_golden.c`: `golden_values_match_format_spec` |
| A number beyond 32 bits is taken for a small one in small groups | `test_format_golden.c`: `golden_values_match_format_spec` |

</details>

<details><summary>What was found after the reviews: 19 bugs</summary>

| Planted bug | Caught by |
|---|---|
| What conditions may take is estimated too low: 1 number for each point (library) | `fault_values.c`: values_rows_to_the_last_one |
| What conditions may take is estimated too low: 1 number for each point (engine) | `test_values.c`: `rows_of_tracks_have_their_price` |
| The blocks that a name shares with others aren't in the estimate | `test_values.c`: `rows_of_tracks_have_their_price` |
| The estimate has one comparison for each range | `test_values.c`: `rows_of_tracks_have_their_price` |
| The estimate has one load for each block | `test_values.c`: `rows_of_tracks_have_their_price` |
| The library believes the estimate and refuses | `fault_values.c`: values_rows_to_the_last_one |
| The library's second walk asks for the estimate again | `fault_values.c`: values_rows_to_the_last_one |
| The library tells how many rows there may be, although it knows how many there are | `fault_values.c`: values_rows_to_the_last_one |
| A question of the library that has no polygon gets the words of one | `fault_values.c`: values_too_much_work |
| The server's second walk asks for the estimate | `test_limits_of_names_and_rows` |
| All points of the names are paid for, whether they are read or not | `test_values.c`: `rows_of_tracks_have_their_price` |
| Points that are read cost nothing | `test_values.c`: `rows_of_tracks_have_their_price` |
| Spans of time are counted by the time index alone, without a look at the tracks' price | `test_values.c`: `spans_of_many_pieces_are_asked_by_track` |
| Two names with a space between them are the third one's | `test_a_click_on_the_map_finds_who_was_there` |
| Only a hundred of the ticked names are asked for | `test_a_long_list_of_names` |
| What is known of the tracks beforehand doesn't count, only the few blocks that are looked at | `test_values.c`: `strips_are_asked_by_place` |
| A narrow strip is asked by track, as if only its own points were looked at | `test_values.c`: `strips_are_asked_by_place` |
| How many points the bounds have at most is asked only for spans of whole steps | `test_values.c`: `strips_are_asked_by_place` |
| A NULL in SQL puts the question without it first | `test_questions_about_values_that_are_wrong` |

</details>

<details><summary>The choice between three ways: 64 bugs</summary>

| Planted bug | Caught by |
|---|---|
| How many points a name has is asked by dividing by the number of names, also if there is none | UndefinedBehaviorSanitizer, in `test_values.c` |
| A block that is loaded for a sample is paid by one of the pieces in it | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| Nobody looks for the places of a few points if reading all by time is no more work than usual | `test_values.c`: `many_names_among_neighbors` |
| Tracks are looked into only if they seem faster anyway | `test_values.c`: `many_names_among_neighbors` |
| By place the times cost nothing | `test_values.c`: `narrow_spans_have_their_price` |
| By time each step's blocks are free | `test_values.c`: `a_cache_favors_the_order_of_time` |
| A pair of a span of time and a name is free | `test_values.c`: `short_trips_in_pixels_are_asked_by_place` |
| Tracks are never taken before the places are known, even if that alone takes longer | `test_values.c`: `spans_of_many_pieces_are_asked_by_track` |
| A small block in the order of time costs as much as a full one | `fault_values.c`: values_too_much_work |
| The search for a polygon's places is free if its points are then found by time | `test_values.c`: `few_points_are_asked_by_place` |
| Conditions let all points through, as far as the choice knows | `test_values.c`: `few_points_are_asked_by_place` |
| Tracks are taken without a look at the place whenever there are some | `test_values.c`: `many_names_have_their_price` |
| A large place has every eighth one of its blocks looked at first | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| Every other block of a place is looked at first | `test_values.c`: `few_points_are_asked_by_place` |
| Looking at some blocks first takes longer than the answer | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| A condition with many ranges costs no more than one with a single range, as far as the first look knows | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| Some blocks are looked at first, though there is nothing to choose | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| A few blocks without a point of the place tell that there is none | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| Names that end before they begin have points up to 2^64 | `test_values.c`: `names_that_end_before_they_begin` |
| A temporary file is made without memory for the list of them | the fault tests' program crashes |
| Each point of a tile makes another pair of a pixel and a name, as far as the choice by time knows | `test_values.c`: `ships_that_stay_in_their_pixels_are_asked_by_time` |
| 16 points of a name follow each other in a pixel, even if it has only two | `test_values.c`: `short_trips_in_pixels_are_asked_by_place` |
| The file's first 64 numbers of a column are believed to be there before anybody has read them | `test_values.c`: `questions_by_place` |
| 64 numbers that were read in another block are taken for this block's | `test_values.c`: `questions_by_place` |
| 64 numbers of which one is too large are kept, and the next to ask gets them | `test_values.c`: `damaged_values_are_refused` |
| To begin with the next name takes nothing, as far as the choice knows | `test_values.c`: `many_names_have_their_price` |
| If nothing but the tracks is left, they are looked into without a file to read from | `test_values.c`: its program crashes |
| How many different names are among 64 points is judged by the few groups that are asked for | `test_values.c`: `short_trips_in_pixels_are_asked_by_place` |
| The order of time costs the same, whether the cache keeps it or not | `test_values.c`: `a_cache_favors_the_order_of_time` |
| A file without the points in the order of time is asked by time, if its question is too much by place | `test_too_much_work_is_refused` |
| Names that are gone through one by one are no work | `test_values.c`: `many_names_have_their_price` |
| Borders of spans are free for the time index alone | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| The time index alone compares a point within its step once, however many spans there are | `test_values.c`: `narrow_spans_have_their_price` |
| Any name counts as one name | `test_values.c`: `many_names_have_their_price` |
| Nobody looks how many different names 64 neighbors have | `test_values.c`: `states_in_pixels_are_asked_by_place` |
| In a tile the look at neighbors counts their names, whatever pixel they are in | `test_values.c`: `states_in_pixels_are_asked_by_place` |
| A pair of a pixel and a name takes nothing, as far as the choice by time knows | `test_values.c`: `short_trips_in_pixels_are_asked_by_place` |
| The looks at neighbors by place all go to the same ones | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| The looks at neighbors by time all go to a step's first points | `test_timeorder.c`: `a_window_costs_what_its_steps_cost` |
| The points' places for a look by time are those by place | `test_timeorder.c`: `a_window_costs_what_its_steps_cost` |
| The steps that stand for all are chosen by the clock | `test_timeorder.c`: `a_window_costs_what_its_steps_cost` |
| The steps that stand for all are chosen by their points, and weighed by their blocks | `test_timeorder.c`: `a_window_costs_what_its_steps_cost` |
| A window has the same share of the points as of the time | `test_values.c`: `one_wrong_date` |
| The time index alone may read as many seconds as it likes | `test_values.c`: `measured_in_a_file` |
| What the time index alone has read beyond what was expected isn't charged | `test_values.c`: `measured_in_a_file` |
| A question by time, once it has been decided on, looks for the places of its points first | `test_values.c`: `measured_in_a_file` |
| 64 numbers of which one is too large count as read before they are checked | `test_values.c`: `values_that_contradict_themselves` |
| The last one of an address's parameters is unknown to the server | `test_server.c`: `server_route_tile_parser_validates_max_v_and_rejects_unknown_params` |
| A parameter is known if it begins like one | `test_server.c`: `server_route_reads_questions_about_values` |
| A damaged table of zones is the asker's fault | `test_the_zonal_route` |
| The points' places for a look by place are those by time | `test_timeorder.c`: `a_window_costs_what_its_steps_cost` |
| A name with six points is as likely to have neighbors of the same name as one with thousands, if nobody has looked | `test_values.c`: `many_names_among_neighbors` |
| The steps that stand for all are chosen by their blocks alone | `test_values.c`: `few_points_have_their_price_beside_many` |
| By time a place's edge cuts as many groups of 64 points in each step as in the whole file | `test_values.c`: `a_step_has_fewer_pieces_than_the_file` |
| The window has the same share of each place's points | `test_values.c`: `a_place_has_its_own_share_of_a_window` |
| All points of a tile seem to be in one pixel if it isn't the one with the whole world | `test_values.c`: `states_in_pixels_are_asked_by_place` |
| The window's points are counted in some pieces for nothing | `test_values.c`: `a_condition_costs_the_times_that_are_read` |
| A look into the time index that failed is told as the reason of another failure | `fault_values.c`: values_measure |
| The window's points are counted again and again in the place's first piece | `test_values.c`: `a_condition_costs_the_times_that_are_read` |
| What reading the times costs is guessed from the window's length, if there are conditions and only one way | `test_values.c`: `a_condition_costs_the_times_that_are_read` |
| By time a place's edge cuts as many groups of 64 points as if each step had its share of them in every one | `test_values.c`: `a_step_has_fewer_pieces_than_the_file` |
| Each piece of a place lies in a group of its own | `test_values.c`: `a_step_has_fewer_pieces_than_the_file` |
| The window's share of all points is taken for its share of the place's, after all | `test_values.c`: `only_a_few_blocks_are_looked_at_first` |
| The pieces in which the window's points are counted are chosen by their number, and not by their points | `test_values.c`: `a_place_has_its_own_share_of_a_window` |

</details>

<details><summary>The macOS program's signature: 5 bugs</summary>

| Planted bug | Caught by |
|---|---|
| 18,000 bytes are left empty, as GitHub's `codesign` does | `test_release_script.py`: `test_the_macos_program_is_signed_for_pages_of_16_kib` |
| The checksums are of the program as the linker left it | the same: macOS refuses it |
| The last, half page isn't vouched for | the same |
| The signature says that its pages have 4 KiB | the same: macOS refuses it |
| A program that was cut off gets a signature | the same |

</details>

</details>

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-51.sh` | `step-51.sh: PASSED` | `step-51.sh: PASSED` in 145 s, all of its limits of time checked |
| `STEP51_LARGE=1 bash tests/validate/step-51.sh` (all ships) | the same | `step-51.sh: PASSED` in 61 minutes, none skipped |
| The end-to-end tests, with the program from the macOS package in place of the usual one | all pass but one, which needs the library of the same build beside it | 391 of 392 pass, and the other is that one |
| The macOS package, made twice | the same bytes | the same bytes |
| The map page of a day of ships in three browsers, from `gpstiles serve` and from a folder on a web server: 2 places, 3 windows of time, nobody, one or four ships followed, all points or only tankers and cargo ships under way | the same list of ships with the same numbers, and the same tracks point by point | Chromium 158, WebKit 27.2 (Safari's engine) and Firefox 162: the same in all 72 views, for example 1,143 different ships off Houston between 12 and 1 p.m. From a folder the page has no tracks yet, in all three |

**The checks of the older steps** (`tests/validate/step-0a.sh` to `step-50.sh`, 53 of them) ran on this program, with their Docker parts, and step 29's with the long fuzz run on these sources. All of them pass, and 51 did at the first try. Two failed each time until they were repaired, and in both the check was wrong, not the program:

| Check | Why it failed |
|---|---|
| Step 28's: the page is compiled into the program without Python, too | It gave an empty file to the page, under its whole path. Since this step such a name has room for 23 characters in the program; the longest that the page needs has 20 (`/leaflet/leaflet.css`) |
| Step 46's: the numbers that the page shows under the mouse are the server's | Above and below the map there is none. The page now says so with another value (`undefined` instead of `null`), and the check took that for a difference |

Left out, as in step 50: New York and the ships in step 41's, and in step 26's and 27's three parts that need Linux itself or the result file of a race in Docker. Step 50's own check ran without its long part (`STEP50_LARGE=1`); this step's long part asks for values of all ships, too.

## Decisions

- **DESIGN changed with this step:** §5.12 is new. §5.7 and §5.11 say how the program judges now what each way would take, which was decided here ("The choice between three ways").
- **The points themselves, not references to them.** A list of row numbers for each ship would take 31 bits a point instead of 46 (all ships of five months). But then a track of 10,000 points would need as many reads at 10,000 places. The roadmap's first idea, a list of the ships in each block of 4,096 points, answers "who was here", but not "where did it go".
- **Exact or refused.** The number of different ones is never an estimate. If remembering the names takes too much, the answer is 422.
- **A section of the file, not a file beside it.** The roadmap named it `.gptk`. A second file could belong to another version of the data.
- **One category a file.** A second one would need the points once more. Two files can lie next to each other.
- **`--tracks` includes `--seconds`.** A track whose points all stand at the beginning of a time step would be useless.
- **Up to 1,048,575 names,** if `import` is told so (`--category ship=MMSI:1000000`). In step 50 the end was 65,535. The default is still 255, because a column of comments taken for a category would fill the memory.
- **An export ship by ship is an option of the export,** not a new address: the same rows, in another order.
- **No limit on the program's size was loosened.** 524,288 B is the end, as before, and every build that CI makes still has to leave 8,192 B below it. At first this step asked for less with Ubuntu's own compilers. Then the program was made smaller instead.
- **With clang on Linux,** whose program nobody downloads, a release is built with `-Oz` in all its parts. Our packages for Linux are GCC's.
- **Not built yet, of what the roadmap names:** a search for ships that go silent (the page shows a silence as a dashed line), and a merge that leaves out what belongs to some names, for good (`merge --exclude-entities`). Both come with step 55.

## Not verified

- **Times are from one Mac**, with the files in memory and with other programs running. Cold disks and a machine of its own come with the bare-metal step.
- **The large files are checked here, not by CI:** it has neither the raw data nor the room.
- **WebKit and Firefox** were tried by hand (see "Validate it yourself"). The page's tests run in Chrome.
- **How fast clang's release program is on Linux** wasn't measured. It is made as small as clang can, because it would be too large otherwise. Nobody downloads it.
- **The independent reader** (`tools/format_ref.py`) got 20 single conditions for this step. Three of them can be taken out without a golden file noticing: a file of 2^63 bytes or more, which can't exist; a section for tracks that is too short for its own head; and a column that is neither numbers nor names. It doesn't check what the segments of a manifest have to agree on when their points have values (FORMAT §6.2), and no golden file holds a tile's numbers of different names. For these there are only tests that use our own program.
- **Two files that `verify` alone tells apart:** a crafted file whose tracks were made from other points has right checksums, and is answered as it says.
- **Linux on x86-64:** this Mac only imitates such a processor. There the packages were built, started and asked, and the checks of steps 31 and 40 ran. The whole test suite runs there in CI.

## Next

Step 52: many clients at once. Today the server sends the 21st count that arrives at the same time away ("come again in a second"), and a quick question waits behind slow ones. After it: the rivals for the last race at their best (53), opening a file's blocks in half the time (54), who went silent and who has to be forgotten (55), and step 39, the last one: everything once on a machine of its own, and what the developer decides about publishing.

# Step 48: How many points are in each of my zones?

## Summary

| | |
|---|---|
| **Built** | Zones: any set of areas from GeoJSON, with holes and islands. `gpstiles zones` counts once which points lie in which zone at which time step. After that the map, the command line, HTTP and the browser reader know the exact number for every zone and any window of time without reading a point: 4.3 ms for New York's 260 taxi zones × 64 bins over 668 million pickups and dropoffs |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-25 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT-6.3 Astra, GPT-6.2 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

DESIGN [§5.9](../DESIGN.md) shows how the points are counted, [FORMAT.md](../FORMAT.md) sections 8 and 9 how the two files look. In short:

| Problem | Answer |
|---|---|
| A question about 260 zones asked one by one is 260 polygons, each with a search along its border, and `/count` takes 64 corners at most. New York's zones have 97,811 | Count once for all zones, all time steps and all windows to come. The table for New York is 11 MB, a 290th of the data |
| Neighbors share a border. Rounded in the wrong place, a point falls between two zones or into both | The tool puts corners on the map's own grid of whole numbers, and gives long edges more corners in the same places for both neighbors. From there on nothing is rounded |
| A table can outlive its data | It carries the fingerprint of the data and of the zones, and each of its rows a checksum that starts from both. A table of other data is refused by name, and so is a single row of one |
| Data that grow (`.gpsm`) | Each segment has its own table. `manifest add` and `merge --compact` make those of new segments before the manifest names them, so a set of zones is complete or isn't there |
| The server should not read shapes that somebody sends | It never does. Zones are compiled before, by a tool outside the server, and a request only names them |
| The program must stay below 512 KiB | The page, Leaflet and the help were compressed with zlib. They are packed tighter now, into 74,377 B instead of 96,761 B, by a small model of our own. The code that unpacks them takes 1.9 KB. That pays for the zones. Unpacking all of it takes 0.12 s, once, when the first visitor's browser asks for the scripts. The page itself lies in front of them and is there after 12 ms, also for a health check that asks for `/` |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/{zones,ztable}.{c,h}` | added | counting; the two files; answers as JSON and CSV |
| `src/{main,server,manifest}.{c,h}`, `src/help.txt` | changed | `gpstiles zones`, `verify` for a table, `/zonal`, tables of a manifest's segments |
| `src/{area,gpt2,countswire}.{c,h}` | changed | three functions that were private are shared now: on which side of an edge a point is, the fingerprint, reading a number |
| `src/wm.c` | changed | reading the times of many points at once takes a third less memory, in the same time |
| `src/unpack.{c,h}`, `tools/pack.c`, `tools/{embed.sh,minify.py}`, `src/www.h` | added, changed | the page and the help are packed when the program is built, and unpacked once when they are asked for |
| `tools/{deploy,deploy-test}.sh` | changed | the local service gets processor time like an app |
| `Dockerfile`, `bench/Dockerfile.gpstiles`, `bench/{engines,run,step30}.py`, `.github/workflows/wheels.yml` | changed | building the program needs `tools/pack.c` now |
| `Makefile`, `tools/{release.sh,size-gate.sh}`, `tests/validate/step-40.sh` | changed | room for the zones in 512 KiB, see "Room in the program" |
| `python/src/gpstiles/zones.py` | added | GeoJSON → `.gpzone`; needs nothing but Python |
| `www/{app.js,app.css,index.html}` | changed | zones on the map |
| `wasm/{gpsw.c,remote.c,remote_set.h,worker.js,remote.js,index.html,exports.txt}`, `src/remote.h`, `tools/site.py` | changed | the same answers in the browser reader, from files on the disk and from a web server; its list of datasets says now what the points by time take (`by_time_bytes`), which step 47 had left open |
| `docs/FORMAT.md`, `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | sections 7.5, 8 and 9, the independent reader, 178 files |
| `bench/results/step48/` | added | what PostGIS, DuckDB and the clock said |
| `tests/unit/test_zones.c`, `tests/zone_bytes.h`, `tests/fuzz/fuzz_zones.c`, `tests/e2e/test_zones.py`, `tests/e2e/test_zones_page.py`, `tests/validate/{step-48.sh,districts.py,zones_shapely.py}`, `bench/step48.py` | added | tests below |
| `tests/fault/{test_fault,fault_inject}.c`, `tests/fuzz/{fuzz_sidecar.c,replay.c}`, `tests/unit/{test_format_golden,test_server}.c`, `tests/e2e/{test_remote,test_minify,test_cli,test_bench_suite,browser}.py`, `tests/validate/{online.py,step-0b.sh,step-4.sh,step-27.sh,step-28.sh,step-29.sh,step-31.sh}`, `tests/wasm/`, `tools/fuzz.sh` | changed | the same for files with zones, and for the packed page |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_zones.c` | points in random zones against a look at every edge of every zone, in whole numbers of any size: holes, islands, zones on top of each other, common borders, points on corners and borders, the world's corner; files so large that they are counted in parts | a point that is missing, doubled, or in its neighbor; a sum that depends on how the work was divided |
| the same, damage | wrong bits in each part of a table; a table of other data or other zones; a row of another table with right checksums | a number from the wrong table |
| `test_zones.py` | the tool, the command, HTTP and `verify` against Python's own rules; zones across the 180th meridian and at the map's edge; neighbors without a gap; what is refused, and with which words; a `.gpsm` that grows; commands stopped by a signal; how much memory a command really takes | a zone that is shifted; half a table; a set of zones that is incomplete after `manifest add`; a `--mem` that only a part of the command keeps |
| `test_zones_page.py` | each zone's color, number and place in the list against Python: in a window of time, while it plays, in a comparison, per square kilometer, all around the world; a zone that is clicked; sets that can't be had; the area of zones that cross or cover themselves | a color of another time; a zone that is drawn but not counted |
| golden files | 157 zones files and tables, 147 of them wrong in one way with every other checksum right; 21 more of what stands around them | a reader that takes what the format forbids |
| `test_fault.c` | each read, write, allocation and rename fails in turn while tables are made, for a file and for a manifest | a table that looks finished; a manifest whose new segment has none |
| the same, memory | what counting holds at most, for many polygons, long borders, many numbers and many points at once | a `--mem` that isn't kept; a size it asks for that isn't enough |
| `fuzz_zones.c` | checksums repaired; what is accepted is counted again point by point | a crash, an endless loop, a wrong number |
| browser reader: `conformance.mjs`, `remote_test.c`, `test_remote.py` | the answers of the native program, byte for byte, also refusals; 1,800 questions to a web server on which every tenth answer is wrong, or whose first answers all are; an index file that is missing, damaged, or comes later | an answer that differs on a web host; an answer from a wrong piece; zones that are gone until the page is loaded anew |
| `step-48.sh` | PostGIS on T-Drive with 200 districts; DuckDB's numbers for New York; shapely on random shapes; how fast; a web folder; Chrome | a rule for borders that isn't PostGIS' |
| `the_page_and_the_help_come_out_of_the_program` | what is packed comes out again byte for byte | a broken page in the program |
| `test_a_look_at_the_page_costs_little` | `/` needs less than a third of the processor time that the scripts need | a health check that has to wait until everything is unpacked |
| `test_an_image_gets_every_file_that_the_program_is_built_from` | both Dockerfiles copy all that the build needs; without Docker, in 3 seconds | a `docker build` that is broken until somebody tries it |

```text
make check     unit 179 passed 0 failed · fuzz-replay 407 inputs across 8 targets and 309 golden files passed · 33 sidecars passed
               fault-inject 25788 sweeps (28469 faults injected) — 100% exact or clean error · e2e 337 passed 0 failed 0 skipped
make sanitize  the same: unit 179, fuzz-replay 407 and 309, 33 sidecars, fault-inject 25802 sweeps, e2e 333 passed 0 failed 4 skipped, no report
make tsan      the same: unit 179, fuzz-replay 407 and 309, 33 sidecars, fault-inject 25803 sweeps, e2e 334 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     172,678 checks passed, 0 failed (macOS)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report
FORMAT.md      440 of 440 golden files judged rightly by the independent Python reader; the browser reader's own test passes
fuzzing        10 minutes with nine workers on zones, sidecars, the time index and .gpt2: 13.2 million inputs, no finding
```

## Checked against other programs

| Who counted | Data | Result |
|---|---|---|
| PostGIS 3.7.0, `ST_Covers` | all 10,064,891 points of T-Drive in 200 made-up districts with holes, islands and common borders; 309 points lie exactly on a corner, 3,319 on a straight border | 10,835,328 numbers (each zone, all points, and the points in any and in several zones, for each 10 seconds) are the same, none differs |
| DuckDB's `spatial` | all 668,475,278 points of New York's taxis in the city's 260 official taxi zones | 10,815,360 numbers (each zone, all points, and the points in any zone, for each half hour) are the same, none differs. 137 points are in more than one zone |
| shapely 2.2.0 (`tests/validate/zones_shapely.py`, seven runs) | 7,542,749 random points, 1,535,341 of them within a meter of a border, in zones that the tool made from random GeoJSON: small and large ones, long borders, across the 180° line, over the map's ends, the whole world, and a quarter of New York's | none on the wrong side |

## How fast

New York's 668,475,278 points in the city's 260 taxi zones, on the same Mac:

| | gpstiles | DuckDB 2.0.1 with `spatial` |
|---|---|---|
| Count all points in all zones, once | 7 s (6.9 to 7.5 in six runs) | 301 s, after 13 s for loading the points into 6.4 GB of memory |
| What is left of that | a table of 11 MB beside the data | 10,815,360 rows |
| A window of time in 64 bins, all zones: p50 · p95 | 3.1 · 5.0 ms, as JSON over HTTP | 10.2 · 22.2 ms, from those rows, inside the program that asks |
| All of the time in 64 bins, all zones | 4.3 · 4.8 ms | not measured |
| One number for each zone, in a window of time | 0.25 · 0.43 ms | not measured |

100 questions of each kind, one after the other ([raw numbers](../../bench/results/step48/)). Another program used about half of the Mac's processors. DuckDB joins every point with the shapes, on all processors. gpstiles' points are sorted by place, so all points of a square that lies inside a zone are counted at once.

From a folder of files on a web server, over 40 ms and 50 Mbit/s, the browser reader has the list of zones after 0.15 s. All 260 zones in 64 bins take it about 0.3 s and 1.1 MB of the data's 3.2 GB, and 100 windows of random length 105 ms (p50) and 169 ms (p95).

While New York's zones play on the map, a picture takes 17 ms in Chrome (p95 33), 17 ms in Safari's engine (p95 33) and 57 ms in Firefox (p95 113).

**What was there before is as fast as before.** Step 47's and this step's program were asked the same questions in turns, 200 times each, on T-Drive (p50): a map tile 1.02 and 1.03 ms, within an hour 1.14 and 1.14, within a day 1.71 and 1.72, the counts in two city boxes 0.64 and 0.64, 0.89 and 0.89.

DuckDB can store such a table, too: it is one query, and asking the result is fast there as well. What differs is the time to make it, that nobody has to keep it up to date by hand, and that the map and the browser reader answer from it.

## Room in the program

The program grew by 12 KB on x86-64 and 17 KB on arm64, although the page and the help are packed tighter. Of the seven builds that are checked, only three passed at first: two had too little room, and two didn't compile, because GCC 14 refuses a line that GCC 13 takes. What made room:

- **Linux programs carry no padding any more, on x86-64 either.** The linker starts each part of a program on a new page and fills the file up to it. The release now does that in memory only, as step 40 did for arm64: 4.6 KB less for the x86-64 package. Code, constants and data stay as protected as before.
- **That layout had a hidden fault on arm64, since step 40.** With some sizes of code and data, the linker quietly left out the protection of the data that is read-only after start. No package was ever made that way, because `release.sh` refuses such a program. Now 120 sizes are tried on both kinds of processor, each program has to run and be protected, and the size gate refuses an unprotected one on x86-64, too.
- **Clang builds the kernels with `-Os`**, except the decoder of point blocks and, on Linux, the time index. With `-O2` it copies loops and functions so often that the program for macOS was 33 KB larger, but not faster: 18 kinds of query take the same processor time (0.6% less on average than step 47's program), `verify` 3% more, drawing from an older `.gpt` file 1 to 3% more. With GCC the same change would cost 13%, so there it stays as it was.
- One loop that checked for unused bits in lines that have none is gone.

| Build | Size | Room | Needed |
|---|---:|---:|---:|
| macOS package | 471,736 B | 32,976 B | 12,288 B |
| Linux x86-64 package | 493,656 B | 30,252 B | 12,288 B |
| Linux arm64 package | 478,096 B | 45,908 B | 12,288 B |
| Ubuntu x86-64, Clang · GCC | 507,288 · 507,832 B | 16,698 · 16,083 B | 8,192 B |
| Ubuntu arm64, Clang · GCC | 468,288 · 508,464 B | 55,680 · 15,504 B | 8,192 B |

## Review

Four models read the change, each a part of it, and could change nothing: GPT-6.3 Astra the format and its independent reader, GPT-6.2 Astra the counting, the commands and the server, Claude Fable 5.2 the tool, the page and the texts, Claude Opus 5.5 the browser reader. Round 1 gave 38 findings, 36 different ones. The ones that mattered most:

| Found in round 1 | Corrected |
|---|---|
| A table with right checksums but another time grid than its data was believed, and gave 0 for a time with points. Such a table can only come from a faulty writer | a reader compares number of points, size, epoch, step, first and last step with the data (FORMAT.md §9.4) |
| In such a table a sum could fall from one step to the next. The answer was 18,446,744,073,709,551,615 points | numbers that no points can have are refused |
| If making a manifest's tables again failed in the middle, old and new ones stood side by side, and the set of zones was gone | all tables are made first. Then they get their names, together with the manifest or not at all |
| If reading failed at the moment when a list was full, the program wrote behind its end | the list is emptied also after a failure. The fault tests have so small lists that this happens |
| Taking back a failed `manifest add` removed tables of the same segment that were there before | only files that this command has made are removed or replaced |
| `--mem` left out the lists of zones that overlap: hundreds of MB more than allowed | everything that counting holds is in the estimate, and a test measures it. With little memory fewer threads count |
| With `--dateline`, a hole beyond the 180th meridian became an island | all rings of a polygon are moved to the same turn around the world. shapely found no other case |
| The page took a polygon's first ring for its outline. After a cut at the 180th meridian that can be the hole: 2.5 million km² instead of 46 million | a ring counts as a hole if it lies in an odd number of others |
| A window that begins billions of years before the data lost bins | such times are computed without rounding or overflow |
| Two questions at the same moment to the browser reader: one could get the other's error | each gets its own |
| The shapely check was in the report but not in the repository | `tests/validate/zones_shapely.py`, part of the validator |

The others were smaller: messages, error codes for files that can't be read, a missing lock while `manifest gc` runs, broken GeoJSON that ended in a Python traceback, numbers that differed between documents, checks that a test didn't make. All are corrected but one:

- **The browser reader sends no `ETag` with counts and zones.** Status, body and what may be kept for ever are the same as the server's, and tests compare them. A tag would save nothing: the answer is computed in the same browser that asks.

Round 2 looked at the repaired change, with other parts for each: GPT-6.2 Astra the formats, the counting and the commands, Claude Fable 5.2 the browser reader, Claude Opus 5.5 the tool, the page and the texts. (A session of GPT-6.3 Astra was stopped by its provider's filter.) It gave 24 findings, 23 different ones, and all are corrected. The ones that mattered most:

| Found in round 2 | Corrected |
|---|---|
| A table with right checksums whose last row has fewer points than the data was believed, and so were sums that run past 2⁶⁴ and start again at 0 | the last row must have all points, and each step of a sum is checked |
| Some numbers that can't stand together were given out, such as 2 points in 2 zones each, but only 1 point in several zones | one rule for all numbers of a step, as strict as it can be without the points (FORMAT.md §9.4) |
| When a manifest's tables were made again and the second one couldn't get its name, the complete set from before was gone | the older tables keep a second name until all new ones are in place |
| `manifest add` could publish a set of zones that was incomplete, if a table of other shapes lay beside the new segment | that table is replaced |
| `merge --compact --mem 32M` took 512 MB for the zones, and `gpstiles zones --mem 20M` 36 MB | the limit holds for the whole command, and a test measures that from outside |
| `manifest gc` could remove a table that is needed, if the manifest writes its segment's name with other capitals than the folder | the files are compared, not their names |
| The list of 64 sets read up to 3 GB of zones' names | it reads none |
| With `--dateline`, a border that steps from 180° to −180° in the middle of the map turned its zone inside out | only at the map's upper and lower ends such a step goes around the world |
| Points per km² were wrong for zones that cross themselves, or whose parts lie on top of each other | the page adds up what is covered, row by row |
| Data on a web host that were opened without their sidecar never looked for it again: no zones until the page was loaded anew | each question about zones looks for it. If only a part of it is damaged, the zones stay |
| One failed question on a web host also decided for others that had failed for another reason | each kind of fault is looked into by itself |

Nobody noticed that a zone named "Upper East" could not be asked for with `URLSearchParams` or Python's `urllib`, which write the space as `+`: the server looked for a plus. It came up when the same question arose for step 50. Now a `+` is a space in `zone=`, for the server and for the browser reader.

## What our own checks missed

Each of these was found late, by an older step's validator or by building on another system:

| What was wrong | Why nobody saw it | Now |
|---|---|---|
| `step-48.sh` said "ok" for PostGIS without having compared anything | bash changed the command that compares, and a command that fails inside a message goes unnoticed. The numbers were right: they had been compared by hand before | the comparison runs by itself, and the script stops if it fails |
| The change compiled only on the Mac | GCC refused some lines that Clang takes, and Ubuntu's sanitizer reported `NULL + 0` | GCC, Clang and all sanitizers ran on Linux before this step was called finished |
| `docker build .` was broken | the build needs `tools/pack.c` now, and neither Dockerfile copied it. Step 23's validator noticed | a test without Docker compares what is copied with what is needed |
| The validators of steps 4 and 45 failed on an overloaded Mac, although every answer was right | macOS gives a tab behind another one so little processor time that small jobs took 30 s in it. And Chrome sometimes wrote the right picture and hung while it closed | the tests' browser keeps such tabs at full speed. The picture is judged, not how Chrome ends |
| `make deploy` gave up on an overloaded Mac | the first answer, even `/`, waited for 0.12 s of a processor until everything was unpacked. A background service didn't get that within the smoke test's 10 seconds. The validators of steps 5b and 31 noticed | `/` needs a tenth of that, and a test compares the two. The service is an interactive one for macOS now, like an app: on a Mac with all processors busy the scripts come after 0.14 s, not 7 to 8.5 s |
| The validators of steps 27 and 28 missed their time limits, again and again | right before the timing they ended a container of their own. That takes Docker 3 to 5 processors for about a second, and here only half of them were free. It looked as if this step had made the program slower | the timing comes first, and the containers after it. The limits are the same |
| The pre-commit hook would have refused this step | its sanitizer half runs `make … B=build/san`, and `make` gives that on to all it starts, also to the new test that builds the page as in a Dockerfile. In our own sanitizer runs the tests don't start from `make`. Step 0b's validator noticed | the test keeps these variables out, and the validator names the test that failed |

## Proof the tests catch bugs

354 bugs, one at a time, in copies of the tree: each one is caught, by the test named here. Two more on the list can't do anything, because opening a data file already proves what they would break. For another two the check itself turned out to be useless, so it is gone.

About 40 of them slipped through at first, and each of those got a case of its own. Nearly always a test looked at the right part, but not at the case where it matters. 600,000 points divide evenly among the threads, so a wrong end of the last thread's part changed nothing. No window ended exactly with a file's first step. The test of a login page said that it uses the browser's store, but had never switched it on; now it checks at the end that the store was used.

**One of the new cases found a real fault in the zones tool.** A hole that touches its zone's outline, written with decimals, lies up to 1e-14 degrees beside it. The tool took that for a crossing and refused about 1 of 15 such shapes. Now it allows for exactly what a decimal number loses in a double. A corner a tenth of a millimeter beyond the edge is still refused.

97 of the bugs take out one check each, in the program's reader, in the browser reader and in the independent reader:

| Caught by | Checks taken out |
|---|---:|
| `format_ref.py test` | 45 |
| `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` | 34 |
| `test_golden_sidecars` | 12 |
| `test_zones.c`: `broken_zones_are_refused` | 3 |
| `test_zones.c`: `the_largest_file_of_zones` | 1 |
| `test_fault.c`: `zones_block` | 1 |
| the test program crashed | 1 |

<details><summary>The other 254, and the test that caught each</summary>

| Planted bug | Caught by |
|---|---|
| A C1 control character is taken for text | `test_zones.c`: `only_plain_text_is_text` |
| Half of a surrogate pair is taken for text | `test_zones.c`: `only_plain_text_is_text` |
| A character in too many bytes is taken for text | `test_zones.c`: `only_plain_text_is_text` |
| A character beyond U+10FFFF is taken for text | `test_zones.c`: `only_plain_text_is_text` |
| DEL is taken for text | `test_zones.c`: `broken_zones_are_refused` |
| A text that ends within a character is read on | `test_zones.c`: `only_plain_text_is_text` |
| Any text begins a second one | `test_zones.c`: `only_plain_text_is_text` |
| A row of a table is of any table | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| The end of one zone's id decides for the other | `test_zones.c`: `questions_that_cannot_be_answered` |
| The last step's points are before it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A window begins a step too early | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A window that ends before the data has their first step | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Times far away overflow | the test program crashed |
| A window's last step is left out | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Without a window only the first file's times are asked for | `test_zones_of_a_manifest` |
| A file that begins with a window's last step is left out | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A file that ends with a window's first step is left out | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| An every that isn't a multiple of the step is taken | `test_zones.c`: `questions_that_cannot_be_answered` |
| A very long every is taken | `test_zones.c`: `windows_of_any_distance` |
| Any number of numbers is given | `test_zones.c`: `questions_that_cannot_be_answered` |
| A limit for all zones holds for one, too | `test_zones.c`: `questions_that_cannot_be_answered` |
| A question for one zone gets the first one's points | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Quotes in a CSV are written like in JSON | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A backslash in a name breaks the JSON | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Each row of a CSV has the first bin's time | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| The one bin of a window is a step too short | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A window without a step counts the time before it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Times before 1970 are a day late | `test_zones.c`: `windows_of_any_distance` |
| A ring's last edge is missing | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| The edge through a place is east of it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| An edge that ends in a row isn't crossed | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| An edge through the end of a way isn't crossed | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| An edge through a place is never south of it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| An edge through the lower end of a way isn't crossed | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Points on a border don't count | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A border along a square's eastern side isn't in it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A border along a square's southern side isn't in it | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Two polygons of a zone that hold a square are two zones | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A square in one polygon of a zone still looks at its other ones | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A point in two polygons of a zone is in two zones | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A piece of the file joins one that is in more zones | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A piece of the file joins one with points between them | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| When there are too many pieces they are forgotten | `test_zones.c`: `large_files_are_counted_in_parts` |
| The last pieces of a job aren't counted | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| The last job goes on after the file's end | `test_zones.c`: `large_files_are_counted_in_parts` |
| All steps are counted from the file's epoch, not from its slot's | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A table for too many zones and times is begun | `test_zones.c`: `points_in_very_many_zones` |
| More memory is taken than was given | `test_fault.c`: `zones_memory` |
| A world's corner is in no zone | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Verify compares only the first 4 KB of each part | `test_zones.c`: `points_in_very_many_zones` |
| A table may be read by nobody else | `test_every_zone_has_the_points_that_lie_in_it` |
| A table that failed stays behind | `test_fault.c`: `man_add_two_zones` |
| A table gets its name before it is on the disk | `test_fault.c`: `zones_make` |
| A table that can't be read isn't there | `test_the_zonal_route` |
| A pipe with a table's name stops the program | `test_the_zonal_route` |
| A refused table stays open | `test_zones.c`: `tables_of_other_data_are_refused` |
| A set of zones may have any name | `test_the_zonal_route` |
| Only the last set of zones is found | `test_the_zonal_route` |
| An answer is kept for ever though the zones may change | `test_the_zonal_route` |
| An answer is kept for ever though the points may change | `test_the_zonal_route` |
| An answer is about other zones than were asked for | `test_the_zonal_route` |
| A question without zones is taken for the list | `test_the_zonal_route` |
| An unknown parameter of zonal is ignored | `test_the_zonal_route` |
| A second every is ignored | `test_the_zonal_route` |
| An unknown format is JSON | `test_the_zonal_route` |
| A folder that can't be read has no zones | `test_the_zonal_route` |
| A new segment gets no tables | `test_zones_of_a_manifest` |
| A new segment keeps a table of older zones | `test_zones_of_a_manifest` |
| Zones that can't be read are dropped without a word | `test_fault.c`: `man_add_two_zones` |
| Tables of a commit that failed stay | `test_fault.c`: `man_add_two_zones` |
| A commit that failed drops the tables of files that are there | `test_fault.c`: `man_add_two_zones_there` |
| Cleaning takes the tables of segments that are there | `test_zones_of_a_manifest` |
| Cleaning leaves unfinished tables | `test_zones_of_a_manifest` |
| Cleaning leaves tables whose segment is gone | `test_zones_of_a_manifest` |
| Zones takes a window that ends before it begins | `test_the_zones_command_refuses_and_leaves_nothing` |
| Zones takes half a window | `test_the_zones_command_refuses_and_leaves_nothing` |
| A question's options are ignored when counting | `test_the_zones_command_refuses_and_leaves_nothing` |
| --mem is ignored in a question | `test_the_zones_command_refuses_and_leaves_nothing` |
| A set's long name is cut | `test_the_zones_command_refuses_and_leaves_nothing` |
| Tables for a manifest are made while another command changes it | `test_zones_of_a_manifest` |
| Verify doesn't count again | `test_the_zones_command_refuses_and_leaves_nothing` |
| A server's table isn't compared with what the sidecar says | `test_a_sidecar_of_other_data` |
| The list of sets doesn't say what the sidecar names | `test_a_server_gives_the_same_answers_as_the_disk` |
| Zones that are opened again are there twice | `test_a_server_gives_the_same_answers_as_the_disk` |
| A table that isn't here yet is a wrong one | `test_a_server_gives_the_same_answers_as_the_disk` |
| Tables are opened one after the other from a server | `test_a_server_gives_the_same_answers_as_the_disk` |
| Wrong bytes of a table aren't fetched again | `test_a_server_gives_the_same_answers_as_the_disk` |
| A block is asked for only when its row is here | `test_a_server_gives_the_same_answers_as_the_disk` |
| The wrong set of tables is asked in the reader | `conformance.mjs` |
| A set of zones opens although a table is missing | `conformance.mjs` |
| A picked table is taken for zones of data that isn't open | `conformance.mjs` |
| The reader's answer is about other zones than were asked for | `conformance.mjs` |
| The reader's answer is kept for ever though the zones may change | `conformance.mjs` |
| The reader ignores a zone's id that is too long | `conformance.mjs` |
| A login page in a table's place stays for the visit | `step-48.sh`, the part about web hosts |
| A table's size is never known | `step-48.sh`, the part about web hosts |
| Tables of other zones are taken from the browser's store | `step-48.sh`, the part about web hosts |
| Tables of other data are taken from the browser's store | `step-48.sh`, the part about web hosts |
| A table that can't be opened is never fetched again | `step-48.sh`, the part about web hosts |
| A table is judged before all of it is here | `step-48.sh`, the part about web hosts |
| A dataset loses its zones when the sidecar can't be read just then | `step-48.sh`, the part about web hosts |
| New zones in the sidecar aren't noticed | `step-48.sh`, the part about web hosts |
| What is wrong with a table is said of the sidecar | `step-48.sh`, the part about web hosts |
| A wrong file in a table's place keeps its size | `step-48.sh`, the part about web hosts |
| A set without a table for each file goes to the sidecar | `test_site_folder` |
| Tables of different zones go to one sidecar | `test_site_folder` |
| A table that verify refuses goes to a server | `test_site_folder` |
| A table that is replaced meanwhile isn't noticed | `test_site_folder` |
| A set with capital letters in its name goes to a server | `test_site_folder` |
| A tool for degrees takes meters | `test_the_tool_refuses_what_it_does_not_understand` |
| An edge around the world is taken as it stands | `test_the_tool_refuses_what_it_does_not_understand` |
| An edge across the 180th meridian goes the long way | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A ring around a pole is taken | `test_the_tool_refuses_what_it_does_not_understand` |
| A polygon that crosses itself is taken | `test_the_tool_refuses_what_it_does_not_understand` |
| --even-odd is ignored | `test_the_tool_refuses_what_it_does_not_understand` |
| Edges that touch are said to cross | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Rounding makes two edges cross | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Two neighbors are cut at different places | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| What lies beyond the map's northern end is squeezed onto it | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A part beyond 180 degrees is lost | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Long edges are straight on the map, not in degrees | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Corners on long edges are too few near the poles | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Corners on an edge are in the wrong order one way | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A corner at 180 degrees is outside of the map | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Features with the same id but other names become one zone | `test_the_tool_refuses_what_it_does_not_understand` |
| A file in other coordinates is taken | `test_the_tool_refuses_what_it_does_not_understand` |
| An id with control characters is written | `test_the_tool_refuses_what_it_does_not_understand` |
| An id that is too long is written | `test_the_tool_refuses_what_it_does_not_understand` |
| A zones file may be of any size | `test_the_tool_refuses_what_it_does_not_understand` |
| A zones file can be read only by whoever made it | `test_the_tool_refuses_what_it_does_not_understand` |
| A failed zones file stays behind | `test_the_tool_refuses_what_it_does_not_understand` |
| A hole belongs to its zone | `test_the_numbers_of_the_zones_are_at_hand` |
| A hole adds to a zone's square kilometers | `test_the_area_of_a_zone` |
| Of two zones on top of each other the larger one answers | `test_the_numbers_of_the_zones_are_at_hand` |
| The small zones are painted first | `test_every_zone_has_the_color_of_its_points` |
| The zones answer in one copy of the world only | `test_zones_all_around_the_world_and_very_near` |
| The zones are painted in one copy of the world only | `test_zones_all_around_the_world_and_very_near` |
| A large zone near by isn't cut to the picture | `test_zones_all_around_the_world_and_very_near` |
| The shapes stay as they were at the last zoom | `test_every_zone_has_the_color_of_its_points` |
| While the map moves the zones end at the old picture's border | `test_zones_all_around_the_world_and_very_near` |
| Fewer points have the color for more | `test_every_zone_has_the_color_of_its_points` |
| A zone with few points has none | `test_every_zone_has_the_color_of_its_points` |
| A zone's area is the same for all | `test_every_zone_has_the_color_of_its_points` |
| The darkest zone is the one with the fewest points | `test_every_zone_has_the_color_of_its_points` |
| Zones of the last dataset stay chosen | `test_a_zone_is_an_area_like_any_other` |
| Area A stays when its zones are gone | `test_a_zone_is_an_area_like_any_other` |
| Two choices one after the other: the slower one wins | `test_zones_that_cannot_be_had` |
| The page waits for zones for ever | `test_zones_that_cannot_be_had` |
| A link to a zone without an area breaks the page | `test_zones_that_cannot_be_had` |
| Zones that were made again are asked for in vain | `test_zones_that_change_while_they_are_opened` |
| A zone across the 180th meridian falls into two halves | `test_zones_all_around_the_world_and_very_near` |
| The list has the zones' first order for ever | `test_the_numbers_of_the_zones_are_at_hand` |
| One point is points | `test_the_numbers_of_the_zones_are_at_hand` |
| The link for a CSV is about the time that was asked for last | `test_zones_that_cannot_be_had` |
| While the picture is behind, a zone's old number is shown | `test_zones_that_cannot_be_had` |
| A zone's points can be exported like a box's | `test_a_zone_is_an_area_like_any_other` |
| A link doesn't say that the heat map is on | `test_every_zone_has_the_color_of_its_points` |
| A link doesn't say that it is points per square kilometer | `test_every_zone_has_the_color_of_its_points` |
| A link to a zone opens the whole map | `test_a_zone_is_an_area_like_any_other` |
| A table for another fingerprint is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another fingerprint's second half is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another number of points is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another size of the data is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another epoch is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another time step is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another first step is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another last step is taken | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table for another set of zones is taken | `test_zones.c`: `tables_of_other_data_are_refused` |
| More points than there are | `test_zones.c`: `damaged_tables_give_no_wrong_numbers` |
| Totals that fall | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A zone has more points than there are in any | `test_zones.c`: `damaged_tables_give_no_wrong_numbers` |
| More points in several zones than in any | `test_zones.c`: `damaged_tables_give_no_wrong_numbers` |
| Points in a zone that are in none | `test_zones.c`: `damaged_tables_give_no_wrong_numbers` |
| Points in more zones than there are | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table that has become shorter isn't a table | `test_fault.c`: `zonal` |
| A window without a step reads the table | the test program crashed |
| The first day of all times is too far away | the test program crashed |
| A batch's points are thought to be small | `test_fault.c`: `zones_memory` |
| The lists of polygons are forgotten in the memory | `test_fault.c`: `zones_memory` |
| The lists of edges are forgotten in the memory | `test_fault.c`: `zones_memory` |
| The borders are forgotten in the memory | `test_fault.c`: `zones_memory` |
| The numbers are forgotten in the memory | `test_fault.c`: `zones_memory` |
| The size that it asks for isn't enough | `test_fault.c`: `zones_memory` |
| Only the first thread's sums count | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Two threads count the same points | `test_zones.c`: `large_files_are_counted_in_parts` |
| After a failure pieces are written behind the list | the test program crashed |
| The list of a batch's zones overflows | the test program crashed |
| Verify compares with what it couldn't read | `test_fault.c`: `zones_end` |
| Verify calls a table wrong that it couldn't read | `test_fault.c`: `zones_compare` |
| What a failed commit placed stays | `test_fault.c`: `man_add_two_zones` |
| The manifest is there before its new segments' tables | `test_fault.c`: `man_add_two_zones` |
| A table that can't get its name stays under the other | `test_fault.c`: `man_add_two_zones_there` |
| Cleaning takes somebody's file with a longer name | `test_zones_of_a_manifest` |
| Cleaning takes a table of a segment that is just being made | `test_zones_of_a_manifest` |
| A table that nobody may read isn't there | `test_the_zonal_route` |
| A file without a version for its zones is asked for them | `test_the_zonal_route` |
| Points with a 1 are read from the front | the test program crashed |
| The second half begins one point too late | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Runs with a 1 stay in reverse | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A hole one turn around the world away is elsewhere | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A hole one turn around the world away is elsewhere (shapely) | `zones_shapely.py` |
| The outline is taken for the first ring | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| Corners on long edges are too few near the poles (shapely) | `zones_shapely.py` |
| A line without an area is a zone | `test_the_tool_refuses_what_it_does_not_understand` |
| Per square kilometer is forgotten while zones are opened | `test_zones_that_change_while_they_are_opened` |
| Per square kilometer without zones breaks the page | `test_zones_that_change_while_they_are_opened` |
| Zones are forgotten when the dataset changes too soon | `test_zones_that_change_while_they_are_opened` |
| The page asks for ever for two versions that never agree | `test_zones_that_change_while_they_are_opened` |
| A list of zones that never comes is waited for | `test_zones_that_change_while_they_are_opened` |
| Two wrong answers at the beginning cost the zones | `step-48.sh`, the part about web hosts |
| The last row may lack points | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A running total starts again at 0 | the test program crashed |
| One zone's numbers must be all points | `test_the_zonal_route` |
| A .gpt gets a table | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A .gpt gets a table (the command) | `test_format_golden.c`: `golden_zones_and_tables_match_format_spec` |
| A table that couldn't get its name is no reason to stop | `test_fault.c`: `man_add_two_zones` |
| The older table keeps its second name | `test_zones_of_a_manifest` |
| Tables get their names, and nobody waits for the disk | `test_fault.c`: `zones_make` |
| A new segment keeps a table of other shapes | `test_zones_of_a_manifest` |
| Cleaning goes by names, not by files | `test_zones_of_a_manifest` |
| A segment is opened before the lock | `test_zones_of_a_manifest` |
| The corners' numbers are forgotten | `test_fault.c`: `zones_memory` |
| The polygons are forgotten | `test_fault.c`: `zones_memory` |
| A thread's borders are forgotten | `test_fault.c`: `zones_memory` |
| A thread's polygons are forgotten | `test_fault.c`: `zones_memory` |
| Merge doesn't keep to its --mem when it counts | `test_zones_keep_to_the_memory_that_was_given` |
| A file of zones takes 16 MB, whatever it has | `test_zones_keep_to_the_memory_that_was_given` |
| Zones are read although they don't fit | `test_fault.c`: `zones_memory` |
| Zones are read although they don't fit (the command) | `test_zones_keep_to_the_memory_that_was_given` |
| The list of sets reads all names | `test_zones_keep_to_the_memory_that_was_given` |
| A step from 180 to -180 goes around the world anywhere | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| No ring may go along the pole | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A ring that doesn't close along the pole is refused | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A ring's last edge isn't looked at | `test_the_tool_refuses_what_it_does_not_understand` |
| What two polygons cover counts twice | `test_the_area_of_a_zone` |
| All polygons of a zone are one | `test_the_area_of_a_zone` |
| Rows of the area end only at corners | `test_the_area_of_a_zone` |
| The earth is flat within a row | `test_the_area_of_a_zone` |
| Of many corners every second one is forgotten | `test_the_area_of_a_zone` |
| A zone's size depends on which way its rings go | `test_every_zone_has_the_color_of_its_points` |
| A pinned zone is gone when the data change | `test_zones_of_data_that_grow` |
| A pinned zone keeps the count of before | `test_zones_of_data_that_grow` |
| A pinned zone comes back in other data | `test_a_zone_is_an_area_like_any_other` |
| The pages of a damaged sidecar are read again | `test_a_server_gives_the_same_answers_as_the_disk` |
| With a damaged sidecar the zones are gone | `step-48.sh`, the part about web hosts |
| A sidecar that wasn't there is never looked for | `step-48.sh`, the part about web hosts |
| Nobody knows whether there are zones, and the reader says there are none | `step-48.sh`, the part about web hosts |
| One reopening for all faults | `step-48.sh`, the part about web hosts |
| A table that doesn't fit has the reader's own text | `step-48.sh`, the part about web hosts |
| The sidecar is looked for with every question | `step-48.sh`, the part about web hosts |
| A file that begins later than its points is opened | `test_zones.c`: `points_before_the_files_first_time` |
| Decimals are taken for exact numbers where rings touch | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A crossing by a tenth of a millimeter is taken for a touch | `test_areas_are_the_same_on_the_map_as_in_degrees` |
| A hole has the color of its zone | `test_every_zone_has_the_color_of_its_points` |
| The page waits until its scripts are unpacked, too | `test_a_look_at_the_page_costs_little` |
| Without memory to unpack it, the page is empty | `test_fault.c`: `sweep_page` |
| The page doesn't lie in front of its scripts | `test_fault.c`: `sweep_page` |

</details>

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-48.sh` | `step-48.sh: PASSED` | `step-48.sh: PASSED`. PostGIS: 10,835,328 numbers are the same; shapely: 1,063,311 random points lie in the same zones; New York is counted in 8.8 s, or in 12.1 s with `--mem 512M`, and the table is the one that DuckDB confirmed; 64 bins of all zones p50 4.6 ms; 1,800 answers from a web server that breaks are the same as gpstiles' own; Chrome, over 40 ms and 50 Mbit/s: zones on the map after 1.5 s, on the next visit after 0.4 s |
| The five commands in the README's section "Count the points in your own areas" | the map with a list "Zones", as in the picture there | the picture there is from this run |
| `gpstiles verify nyc.gpt2.taxi.gpzt` | `ok format=zones zones=260 points=668475278 …` | the same; `in_any_zone=663751912 in_several_zones=137` |

**The checks of the older steps** (`tests/validate/step-0a.sh` to `step-47.sh`) pass, with their Docker parts; only step 29's waits for the fuzzing on step 49's sources. Those of steps 0a to 3b, 5a, 6 to 12, 23, 30 and 32 to 43 ran before the last change in the server (the page is answered before its scripts are unpacked); all test suites ran after it. The ones with time limits ran one after the other, with nothing else of ours beside them. Step 27's passed at the second try: at the first one, an answer "not modified" took 0.108 ms (p50), and 0.1 is allowed. Step 0b's lets the commit hook run the whole suite twice, and the second time the page's frames took 28.9 ms (p95) instead of the 16.7 allowed, while another program used half of the processors. That part passed when it ran once more. Left out: New York and the ships in step 41's, and in step 26's and 27's three parts that need Linux itself or the result file of a race in Docker.

## Decisions

- **Tables of numbers, not shapes in the server.** Counting New York's 260 zones for each question took 0.19 s at best, from the time index. The table answers in milliseconds, for any window, and works from a web host. The price: `gpstiles zones` has to run once for each set, 7 seconds here.
- **One file for each set of zones and each data file, beside the data.** The data stay as they are, and nothing has to be built again for new zones. If the table is lost, the command makes it again.
- **Every time step is in the table**, so a window doesn't have to fit anything coarser. 41,232 steps × 260 zones fit in 11 MB because most numbers are small or zero.
- **GeoJSON is read by a tool in Python**, not by the program: it is the one part that has to understand other people's files, and it isn't on the way of a request. GeoParquet comes in through a GeoDataFrame. H3 cells need no support of their own: their borders are polygons.
- **What isn't clear is refused**, with the feature's name: another coordinate system, a border that crosses itself, two names for one id. `--even-odd` and `--dateline` say what is meant.
- **In a comparison and per square kilometer the page computes from the same numbers**; the server knows nothing of it.
- **The library, Python's `Dataset` and the DuckDB extension don't know zones yet.** `gpstiles zones … --csv` gives them a table.

## Not verified

- **The long fuzzing run for this step alone.** The 24 CPU-hours that step 29's validator asks for are made on step 49's sources, which contain this step's.
- **Speed on a quiet machine.** Another program used about half of the Mac's processors all the time. What was compared was measured under the same conditions.
- **New York's zones against PostGIS.** They were compared with DuckDB. PostGIS counted the made-up districts, which have more difficult borders.
- **The page's tests in Safari and Firefox.** They run in Chrome. In the other two engines the zones were looked at by hand, and playing them was measured.

## Next

Step 49: each point's second, below the time step of the index.

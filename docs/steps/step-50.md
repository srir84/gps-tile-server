# Step 50: What the points say

## Summary

| | |
|---|---|
| **Built** | A point can bring up to 8 values beside its place and time: numbers, like a speed or a fare, or names, like a type of ship. `gpstiles import --value` and `--category` keep them. Maps, counts and exports can then be about some of the points ("tankers under way"), and sums and averages about a column: in any box, polygon or map tile, for any window of time, for each name or each hour. The same on the command line, over HTTP, on the page, in the C library, Python, DuckDB, for manifests and in the browser reader. DuckDB read the raw files itself and gave the same answers to 10,000 random questions about 4.8 million earthquakes and 3,600 about ships, 600 of them about all 1.2 billion positions of five months. Speed, length, type and status of 1.2 billion ship positions take 10.5 bits a point. The average speed of all ships in a region over five months takes 2.3 ms (p50), that of its tankers under way 14.6 ms. Files without values are, byte for byte, what they were |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-31 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: Claude Opus 5.6, Claude Opus 5.5, Claude Fable 5.2, Gemini 4 Neon, Gemini 4 Carbon, Gemini Helium |

## Design

DESIGN [§5.11](../DESIGN.md) shows how it works, [FORMAT.md](../FORMAT.md) sections 4.10 and 5.3 where the bytes are.

![Left: eight ships' types and speeds, and the speeds bit by bit. Right: of the blocks that a box holds as a whole, the sums are already known](../images/values.svg)

| Problem | Answer |
|---|---|
| The average speed of a billion points shouldn't read a billion speeds | Each 4,096 numbers have their sum, the least and the largest one, and how many are missing in a list of their own. Only blocks that a question holds in part are read |
| With a condition on another column no sum that was prepared is of use | The numbers lie bit by bit: 64 points' first bits in one word, their second bits in the next. "Is it a tanker?" and "faster than 5?" are a few logic operations for 64 points at once, and the sum of the ones that pass is counted bits. For the speeds of a day's tankers that takes 0.12 ns a point, against 1.9 ns for numbers that are unpacked first |
| Sums of fractions depend on the order in which they are added | There are no fractions in the file: 12.5 knots are 125 tenths. Sums are whole numbers and exact, an average is one of them divided once, and the last digit that is shown is right, on the page, too: it rounds whole numbers, not a browser's fractions |
| "For each hour" needs the time of each point, and the time index gives it only after 16 steps down | It is followed only until the point's hour is certain. Moving tankers by week, for the whole world and five months: from 53 to 2.8 seconds of processor time |
| By place or by time? That depends on how many points the conditions leave over, and nobody knows that beforehand | If it matters, the program looks at 16 blocks first, spread over the place, and sees how many of their points pass |
| The average speed for each day, for the Gulf of Mexico and five months, keeps one processor busy for seconds, while the others stand idle | The points are cut into many small shares, and up to 8 threads take one after the other. A first version gave each thread one large share. With an average for each hour it was slower than a single thread, because threads that work far apart push each other's pieces of the time index out of memory. Side by side they need the same ones. That question took 15.3 s in one share and 4.3 s in 64, on a Mac whose processors were half busy with other programs |
| Every question had to be written twice, for the server and for the browser reader | Requests are read in one place (`route.c`) and answered in one (`answer.c`), and both programs use them |
| 512 KiB were nearly full | The server, the commands, sorting and merging were written anew and shorter. With all of the above the program's source is 1 % longer than before |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/{columns,names,pts,lanes,values}.{c,h}` | added | what columns there are and which text stands for which number; `.pts` files with values; writing and reading the section `VALS` |
| `src/{measure,listing,csv}.{c,h}` | added | one way to answer how many, how much and which points, for all programs; rows of an export |
| `src/{route,answer}.{c,h}`, `src/server.{c,h}`, `wasm/gpsw.c` | added, rewritten | requests and answers, taken out of the server and shared with the browser reader; the server keeps connections and threads |
| `src/main.c`, `src/cli.{c,h}`, `src/help.txt` | rewritten, added | one list of all options and one reader for them; `--value`, `--category`, `--names`, `--where`, `--of`, `--by` |
| `src/{import,build,manifest,verify,rows,ztable,countswire}.{c,h}` | changed | values are read, sorted, merged, checked, listed and sent |
| `src/{wm,gpt2,area,radix,tilefile,seconds}.{c,h}` | changed | the time index gives a point's span; one reader for pieces of a file; shorter code |
| `src/{parallel,cache}.{c,h}`, `src/{ahead,render}.c`, `src/{bits,sys}.h` | changed | threads for long questions, blocks of values that stay in memory, smaller code |
| `include/gpstiles.h`, `src/{lib,arrow}.c`, `src/lib.h` | changed | 4 more functions, conditions and values in counts, tiles, rows and Arrow streams |
| `python/src/gpstiles/`, `duckdb/gpstiles_extension.c` | changed | the same in Python and SQL (`gpstiles_measure`) |
| `www/{app.js,index.html,app.css,unpack.js}` | changed | the part "Values" on the page |
| `wasm/{worker.js,pixels.c,pixels.h,exports.txt}` | changed | whole requests go to the C code |
| `docs/{FORMAT,DESIGN,TESTING}.md`, `README.md`, `python/README.md`, `docs/images/` | changed | what it is, how it works, how to use it |
| `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | the independent reader; 112 more files |
| `bench/step50.py`, `bench/results/step50/` | added | the times below |
| `Makefile`, `tools/size-gate.sh`, `AGENTS.md`, `SECURITY.md`, `docs/SIZE-LEDGER.md` | changed | the new files and tests; how much room the program has left |
| `tests/unit/{test_values,test_import_values}.c`, `tests/fault/{fault_values,sweeps}.c`, `tests/fuzz/ask_values.h`, `tests/e2e/{test_values,test_values_page}.py`, `python/tests/test_values.py`, `tests/validate/{step-50.sh,values_duckdb.py}` | added | tests below |
| other tests | changed | see "Decisions": some older tests had to follow the program |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_values.c` | random columns, places, windows and conditions: counts, sums, least and largest number, for all points, each name, each span and each pixel, and lists of points, against a look at every point. Each question by place, by time and as the program chooses, with just enough work allowed, and with one unit less | a point counted twice where a block ends, "none" taken for a number, a price that is too low |
| the same file, `test_radix.c`, `fault_values.c`, `tests/e2e/test_values.py` | questions cut into 2 to 1,000 shares: the same answers and the same words about damage, by time also the same work, by place a little more; threads that can't be started; 20 questions at a time | a point that two threads count, or none; a log that doesn't say what is damaged |
| the same file | values with a wrong bit anywhere, under wrong and under right checksums | a file that `verify` accepts and that answers wrongly |
| `test_import_values.c`, `tests/e2e/test_values.py`, `python/tests/test_values.py` | doubles become what their text becomes, halves included, also those that no double can hold, like 1.005; and text, doubles and names become values as Python's `decimal` has it | 0.15 that becomes 0.1 |
| `test_values.c`, `fault_values.c`, `test_values.py` | questions that cost one unit more than allowed, as places, polygons, times and names; 70 points whose sum is the largest that a file may have, and the 71st | a server that works for minutes, a sum that wraps around |
| `test_values.py` | every kind of refusal, and which one comes first if there are two; answers that a browser may keep, and for how long | an old answer beside a new map |
| `test_countswire.c`, golden files | sums beside a tile's counts, packed by the format's words alone | a sum that goes to the next pixel |
| golden files | 89 files with values, 80 of them wrong in one way with every other checksum right, and 23 tiles with sums, 16 of them wrong | a reader that takes what the format forbids |
| `fault_values.c` | of the reads, the writes and the allocations the first 50, the last 50 and some 50 between them fail, one at a time, while such data are imported, built, merged, opened, asked and verified | a file that looks finished; a wrong number instead of an error; memory never given back |
| `fuzz_gpt2.c`, `fuzz_import.c`, `fuzz_wm.c` | damaged files that have values get questions, too, and right ones are compared with a plain loop | a crash, reading beyond a piece's end |
| `contract.c`, `unload.c` | what the library's header promises about values, written from the header alone; 1,000 rounds of load, use, unload | an Arrow array that dies with its file |
| `python/tests/test_values.py`, `tests/duckdb/test_duckdb.py` | the same in Python and SQL, against NumPy's and DuckDB's own answers | an average that is off in the last digit |
| `tests/e2e/test_values.py` | commands and HTTP against plain Python; merges and segments with other names in a category; what `import` says it left out | names that change places when files are joined |
| `test_values_page.py` | each pixel's color, the numbers in view, under the mouse, in a box and over time, for averages, sums, conditions and comparisons; while it plays, the numbers in view, and that the colors mean the same | a tile in the colors of the choice before |
| browser reader | the server's answers about values from a web server on which every tenth answer is wrong | an answer from a wrong piece |
| `step-50.sh` | DuckDB on the raw files | a rule that isn't the one of the raw data |

```text
make check     unit 248 passed · fault-inject 50,731 sweeps (51,325 faults) exact or a clean error · fuzz-replay 434 inputs, 430 golden files, 43 sidecars · e2e 381 passed 0 failed 0 skipped in 54 files
make sanitize  unit 248 passed · 50,737 sweeps (51,360 faults) · e2e 377 passed 0 failed 4 skipped · no report
make tsan      unit 248 passed · 50,751 sweeps (51,358 faults) · e2e 378 passed 0 failed 3 skipped · no report
contract.c     230,469 checks passed, 0 failed (macOS)
fuzzing        24.1 CPU-hours on these sources: 762,927,058 inputs, no finding (tools/fuzz.sh soak 24.0)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report
Python         37 passed (3.12), 35 passed 2 skipped (3.13, without polars) · DuckDB 1.2.2, 1.4.4 and 2.0.1: 30 passed each
FORMAT.md      575 of 575 golden files judged rightly by the independent Python reader; the browser reader's own test passes
```

The first run of the end-to-end tests under `make sanitize` had one failure: a test from step 48 stops a command twelve times and wants at least three of the stops to come while it works, and on the busy machine two did. The files were right after all twelve. Now it goes on until three came in time, and the numbers above are from a complete second run. The fuzzer stopped at one input that took more than its 10 seconds on the busy machine. Run again alone it needs 4.2 seconds of the processor's time, most of it for the fuzzer's own notes about each comparison: it makes the browser reader look for the densest places in many tiles. The normal build needs 0.07 seconds for it.

The skipped tests can't run in such a build: they load the library into Python, for example.

These numbers are from before the last corrections: of texts, the command's help among them, and of three tests that depended on the machine (see "Found after the reviews"). With those, the hook of this step's commit has run both of the first two builds once more as a whole. Under ThreadSanitizer the three ran again, one of them with all its failing system calls.

## Checked against DuckDB

DuckDB read the raw files: the 58 CSV files of the USGS, and NOAA's zipped CSV of one day of ships. It rounds and checks each value by its own rules. Then both programs got the same random questions: a box or a polygon, a window of time, and conditions on none to all of the columns, nine in ten of them met by some point.

| Data | gpstiles' file | Questions | Tiles with sums | Lists of points | Different |
|---|---|---:|---:|---:|---:|
| Earthquakes, 4,770,607 points: magnitude, depth, network, scale | to the second; the same and by time; in steps of a day; 58 files of a manifest | 4 × 2,500 | 4 × 250 | 477 with 1,709,854 points | none |
| Ships of one day, 8,156,509 points: speed, length, type, status | in steps of 5 minutes; the same and by time; to the second | 3 × 1,000 | 3 × 100 | 138 with 761,849 points | none |
| All ships of five months, 1,216,355,854 points: the same | by place and by time; 22 weeks of a manifest, to the second | 2 × 300 | 2 × 30 | 17 with 98,084 points | none |

Each question and each tile went to `gpstiles serve`, to Python and to DuckDB with our extension, and each list of points to the server and the extension. The server refused four as too much work: three about all ships in weeks, and one list of a day's ships. That is its limit, not a wrong answer. Python and the extension refused the same three at first, and gave the right answer with a higher `effort`.

The comparison about all ships needed four runs to get to its end, and each stop was the comparison's own fault: it didn't wait when the server said that it was busy; DuckDB guessed the wrong quotation mark for one of the 151 files; and the script didn't know the words of a refusal. No run had found a different answer.

`import` counts what it leaves out. DuckDB counted the same in the raw files: of the earthquakes' magnitudes, 164,478 are missing, 858 are outside of −2 to 10, and 15,518 had more than two decimals.

## How fast, and how large

1,216,355,854 ship positions on this Mac, asked through HTTP by `bench/step50.py`, one question after the other, 100 places for each number, with the files in memory. Each question was asked three times in a row, and the middle one of the three times counts: a first look, which still has to bring its pieces of the file into the program's own memory, is mostly not in the table. A region is about 6° × 5°, a city 0.8° × 0.6°, a quarter 0.1° × 0.07°. The places and days are those of step 47's race. Other programs kept about six of the 16 processors busy.

| Milliseconds, p50 / p95 | Points | Region | City | Quarter |
|---|---|---:|---:|---:|
| average speed, one day | by place | 107 / 411 | 15.0 / 39.9 | 7.1 / 17.1 |
| average speed, one day | by place and by time | 5.3 / 14.9 | 3.2 / 8.2 | 1.1 / 2.7 |
| … of tankers under way, one day | by place | 15.8 / 74.4 | 4.7 / 19.1 | 1.7 / 10.0 |
| … of tankers under way, one day | by place and by time | 6.5 / 25.0 | 3.8 / 11.5 | 0.7 / 3.8 |
| … for each type of ship, one day | by place | 110 / 537 | 14.7 / 54.1 | 6.4 / 17.9 |
| … for each type of ship, one day | by place and by time | 6.4 / 17.9 | 3.7 / 7.6 | 1.4 / 12.0 |
| … for each hour, one day | by place | 125 / 549 | 16.3 / 52.5 | 8.3 / 18.0 |
| … for each hour, one day | by place and by time | 5.0 / 17.1 | 2.5 / 8.6 | 1.3 / 3.1 |
| average speed, five months | by place | 2.3 / 6.5 | 1.0 / 2.6 | 1.2 / 3.9 |
| average speed, five months | by place and by time | 2.4 / 6.4 | 1.1 / 6.6 | 0.5 / 4.0 |
| … of tankers under way, five months | by place | 14.6 / 32.7 | 2.9 / 14.0 | 1.5 / 6.1 |
| … of tankers under way, five months | by place and by time | 14.2 / 30.6 | 4.1 / 16.3 | 0.6 / 4.6 |
| … for each type of ship, five months | by place | 17.4 / 52.6 | 7.8 / 18.1 | 2.8 / 10.0 |
| … for each type of ship, five months | by place and by time | 16.3 / 47.1 | 7.6 / 20.3 | 1.9 / 10.2 |
| … for each day, five months | by place | 496 / 1,232 (14 refused) | 49.1 / 308 | 14.4 / 47.4 |
| … for each day, five months | by place and by time | 438 / 1,835 | 51.0 / 779 | 14.0 / 53.7 |
| one map tile of averages, one day, zoom 6 / 9 / 12 | by place | 81.0 / 398 | 13.7 / 40.9 | 2.8 / 14.7 |
| one map tile of averages, one day, zoom 6 / 9 / 12 | by place and by time | 12.7 / 33.3 | 3.5 / 11.8 | 1.3 / 4.2 |
| one map tile of averages, five months, zoom 6 / 9 / 12 | by place | 11.3 / 25.3 | 5.4 / 13.2 | 2.1 / 8.2 |
| one map tile of averages, five months, zoom 6 / 9 / 12 | by place and by time | 11.8 / 28.8 | 5.4 / 14.5 | 1.1 / 7.9 |

**The goal was an average speed in less than 20 ms**, for half of the answers; that is what `step-50.sh` looks at. For five months 95 in 100 answers meet it, too, everywhere, with 2.3 / 6.5 ms for a region: sums that were prepared answer most of it. For one day of a region it needs the points by time (5.3 / 14.9 ms). By place alone, one day lies in small pieces all over the region, and it takes 107 / 411 ms. One day of a city then takes 15.0 / 39.9 ms: half of the answers are fast enough, but not 95 in 100. What takes longer is an average for each day of five months in a region: about 150 answers in one. With the points by place alone, 14 of those 100 regions are refused as too much work.

| | Points | Bits a point for the values | The file without | With values |
|---|---:|---:|---:|---:|
| Ships, January to May 2023: speed, length, type, status | 1,216,355,854 | 10.5 | 5.24 GB | 6.83 GB |
| … and with the points by time, so the values are there twice | | 32.9 | 12.11 GB | 17.11 GB |
| Earthquakes since 1900: magnitude, depth, network, scale | 4,770,607 | 22.5 | 44.4 MB | 57.8 MB |

`gpstiles build` took 4 minutes for all ships with their values, and 5 min 20 s with the points by time, too, with at most 4.3 GB of memory (`--mem 4G`; other programs used about half of the Mac's 16 processors).

**The program itself:**

| Package | Size | Room left below 524,288 B |
|---|---:|---:|
| `macos-arm64` | 488,376 B | 20,988 B |
| `linux-x86_64` | 488,032 B | 35,876 B |
| `linux-arm64` | 476,304 B | 47,700 B |

"Room" is how much code can still be added before a package passes the limit. This step's code took 18,805 B of it on macOS, three times its budget of 6,144 B. A release is now put together more thoroughly (see "After the push"), and that gave 11,307 B of them back. The 3,072 B that step 51 may add fit into these three packages. Ubuntu's own clang makes a larger program for x86-64, though, which only CI builds: 8,578 B are left there, and CI fails below 8,192 B. Step 51 has to make room there first.

**Questions without values** take as long as before. Step 47's questions about ships and taxis cost the processor 0.98 times the cycles that they cost with step 49's program (geometric mean of all classes; cycles, because other programs were at work on this Mac).

## Review

Six models read the change in eight parts, and could change nothing: Claude Opus 5.6 the arithmetic of the values, and the importer with the command line; Claude Fable 5.2 the server, and everything that calls the library; Claude Opus 5.5 the page and the texts; Gemini 4 Carbon which way a question goes, how it is cut and what it may cost; Gemini 4 Neon the format, its writer and `verify`; Gemini Helium the tests and the independent reader. (Codex, the usual reviewer, was out of usage.) Round 1 gave 58 findings, about 45 different ones. In what the server, the commands and the library say about a file that the program had written, nobody found a wrong number. The page rounded some averages wrongly. The ones that mattered most:

| Found in round 1 | Corrected |
|---|---|
| Three reviewers: a file that is wrong under right checksums could give numbers that its column can't have, like 429,496,729.4 knots where 102.2 is the end. And a list of blocks that contradicts itself could say "no tanker" about a block full of tankers | an entry of the list must be possible in itself, and so must every finished answer, or the file counts as damaged. (To look within each block would have cost a fifth more time. This costs 1 %) |
| A question "for each name" had one price, however many names lie next to each other. The worst ones could keep a processor busy for a minute instead of four seconds | each name is paid for, by the length of the numbers to add up |
| Whether a polygon was too much work depended on the way to its points, by place or by time, and with 8 threads each could use up all that one was allowed | there is one measure for all work, and for all threads together. Looks at a polygon's sides are part of it when its points are found by time. Found by place, it has the limits of step 37 beside it |
| A polygon's export with values or a condition ignored the limit of 65,536 rows, and could end in the middle with "too much work" | it is refused before its first byte, as without them |
| Map tiles of chosen points could keep all of the server's 8 workers busy | they count as long questions: 4 at a time |
| An `effort` of 2^29 or more came out as 0, and everything was refused | the limit ends at the largest number there is |
| Python and SQL refused every question "for each hour" that had an end but no beginning | the first span begins at the last multiple of an hour before the first point |
| The page divided in a browser's fractions: 0.5, 0.7, 0.8 and 0.9 have the average 0.725, and it showed 0.72. In a trial, 126 of 96,240 averages had a wrong last digit | it divides whole numbers, and a half goes away from zero, as in the server |
| 1.005 as text became 1.01, but as a double, from Python for example, 1.00: no double is 1.005, and the nearest one lies a little below | a double that is the nearest one to a half counts as this half |
| `import --names names.txt -o names.txt` wrote over the names | refused, as for the points' own files |
| About twenty changed programs would have passed the tests: a server without its limit on work, sums near 2^63 in fractions, a page that refuses a tile of exactly 1 MiB, a reader that believes a contradictory list, `build` with sums that don't fit in 64 bits, and others | each has a test now, and those named here are on the list of planted bugs below, all but the server's limit: `test_too_much_work_is_refused` looks for that |

The others were smaller: error texts that were cut within a letter, or that let control characters through; a name of 200 bytes before a CRLF that was refused; `0...5` that was taken for a range, and a range of billions the wrong way round for an empty one; a missing chart without a reason; a label that said "points" where only those with a speed were counted; sentences in the documents that promised too much. All are corrected but these:

- **A condition is looked at a second time when numbers are added up.** The first look skips 64 points at once if none of them fits. It doesn't say which ones do.
- **On a web server, opening a file doesn't check that the values in the order of time have their room.** The browser reader doesn't use them.
- **Two functions believe what the program itself hands them:** the one that packs a tile's sums, and the one that takes a point's values for writing. What comes from outside has been checked before.
- **In SQL the sum of no values is `NULL`, elsewhere it is 0.** That is what `sum()` does in SQL, and README.md says so now.
- **The price of a question depends a little on the number of its shares.** The server and the library cut it in the same way everywhere. The browser reader doesn't cut it at all, so very close to the limit it could answer what the server refuses.

Round 2: the same six models read the corrected code in seven parts, together with what had been written anew since step 49: Claude Opus 5.6 the question engine, Claude Fable 5.2 `src/gpt2.c`, then the browser reader and the library, Claude Opus 5.5 everything that writes, joins and checks files, Gemini 4 Carbon the server and its threads, Gemini 4 Neon wrong and malicious files, Gemini Helium the page and the new tests. 41 findings, about 38 different ones. Again nobody found a wrong number for a file that the program had written. The page had two more mistakes with very large sums.

| Found in round 2 | Corrected |
|---|---|
| Adding up for each span of time and for each pixel had no price of its own. Such a question could take several times as long as the limit allows | it is paid for now, and about a fifth faster |
| Two reviewers: an entry or a block that contradicts itself still passed in some places, for example where the entry alone gives the answer, and an answer was only compared with the column's largest number | the same strict rules everywhere, and [FORMAT.md](../FORMAT.md) §4.10 names each of them. A number that is possible but wrong is found by `verify` alone, as before |
| An export of the few points that meet a condition looked at all the points ahead of it again and again | it remembers how far it has looked |
| More than 100 map tiles of chosen points at once could take all of the server's connections | 80 may wait. The others get a 503 with `Retry-After`, and other requests go on |
| A polygon's sides weren't counted when the program chose between the two orders of the points, so it could choose the one that is then refused | they are counted, also those that were looked at in vain |
| `build` took a file of plain places for one with values if its first 16 bytes looked like it; and it didn't compare each file's own first and last time with its points | the length and the checksum decide; compared |
| The page: averages of columns with very large numbers were left without a color; a sum above 2^53 or a difference of two of them could be a unit off without a "≈"; the scale of the choice before colored the first moment of a new one | colored; marked; the colors wait for the new scale |
| The browser reader answered "not modified" to a wrong request that came with `If-None-Match: *` | the same refusal as the server's |
| Eight changed programs would have passed the tests, among them an `effort` above 2 that counts as 2, a list of columns whose checksum is compared in three of its four bytes, and a "not modified" that may be kept for another time than the answer itself | each has a test now |

Not changed:

- **If a file is written over in place and its time is set back, an export that is under way may still send pieces that were read before.** The rows are those of the file as it was opened. The next look at the file notices the change.
- **While its rows are listed, an export with a condition has no limit on the points that are looked at, only on the polygon's work and on the rows.** But its points are counted first, and that has the usual limit: what is too much work is refused before the first row. It is the same for a box.
- **The second look at a file right before an export starts, after it has waited,** differs from the server's own look by microseconds. No test can hit that moment.

## Found after the reviews

The last rounds of tests and measurements found these. All are corrected but one wrong word of the library (last row). The first, the second and the fourth have a test of their own. What Linux found would show again in CI, which builds with GCC and with the sanitizers. No test looks at where GCC puts a function, or at whether a read leaves `errno` alone.

| Found by | What it was |
|---|---|
| The whole test suite | A repair from round 2 went too far: when a file was already known to be damaged, an export of a box ended before its first row. It must stream up to the damage, so that the log says where that is (step 24) |
| The map page in Chrome, once from `gpstiles serve` and once from a folder of files on a web server, 72 random choices | The page from files said "Peak …" about all points, right beside the numbers of the chosen ones. It adds "(all points)" now. Everything else is the same: colors, scale, texts and numbers, also in Safari's and Firefox's engines (24 choices each) |
| GCC's machine code | GCC put the functions that add values up among the rarely used code, because each of them can call one that is. Questions about values take 9 % less time on Linux now, and 4 % fewer cycles on the Mac |
| A comparison of what a question says it costs with what it takes | "How many points in each hour" can be counted by the time index alone, or by reading the points' times. For places with a few large pieces and many small ones the first way seemed up to 8 times dearer than it is. On the five-month file such questions took 11 to 40 % longer than necessary, one of them 4.9 times as long. Now it is 1.5 %, and 1.6 times at worst |
| Linux, with GCC and its sanitizers | code that GCC refuses, memory that the test programs didn't give back, and one `NULL + 0` in `verify` |
| ThreadSanitizer on the Mac, once in 377 end-to-end tests | two threads seemed to use the same `errno`. They don't: when a thread ends, macOS gives its memory to the next one, and the tool doesn't notice that. A program of 30 lines that shares nothing gets the same report. The function that reads files doesn't touch `errno` any more unless something failed, so a real report can't hide among false ones |
| The older steps' checks, all once more at the end | A test of ours, not the program: the one that watches the page play looked 400 times, however long that took, and wanted six pictures. Under ThreadSanitizer there had been three by then. It goes by the clock now |
| Every sentence of these documents, read against the code by Claude Opus 5.6, in nine parts | Another test of ours: it wanted several threads for a long question, and with fewer than four processors there are none. GitHub's Macs have three. And about 100 sentences in the documents, in the help and here that were out of date, counted wrong or promised too much. One mistake is left for step 51, because 24 hours of fuzzing belong to exactly these sources: when a question about a box is too much work, the library may say "the polygon needs more work than allowed" |

## Proof the tests catch bugs

569 mistakes were put into a copy of the program, one at a time, and the tests ran on each. 567 are caught. 87 of them slipped through at first, or were planted where they change nothing, and were planted better. For the real gaps there are tests now.

Two make no difference that anybody can see: leaving out one of the two looks at where a page says that its blocks begin, or at whether a block ends inside its part of the file. Such a file is refused all the same, because the bytes that are read then don't match their checksum. Without either look a test fails.

<details><summary>The 567 bugs, and what caught each</summary>

<details><summary>Spans of time and what a question costs: 31 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A node is enough although a span begins in it | `test_seconds.c`: `windows_to_the_second` |
| A span's last step is taken for the next span's | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| Spans begin with the file's first step | `test_seconds.c`: `windows_to_the_second` |
| The first bucket of a window that cuts it is taken as a whole | `test_seconds.c`: `windows_to_the_second` |
| The last bucket of a window that cuts it is taken as a whole | `test_seconds.c`: `windows_to_the_second` |
| A span that begins after the file's first bucket is counted from the wrong side | `test_seconds.c`: `windows_to_the_second` |
| A span that begins before the file's first bucket is counted from the wrong side | `test_seconds.c`: `windows_to_the_second` |
| Points whose span is known get the node's number instead of its first bucket | `test_seconds.c`: `windows_to_the_second` |
| A node that is known goes on | `test_seconds.c`: `whole_steps_need_no_seconds` |
| A whole node isn't enough if a point's second was asked for | `test_seconds.c`: `whole_steps_need_no_seconds` |
| The second of a point is kept from the question before | `test_seconds.c`: `windows_to_the_second` |
| A window with no whole bucket has one | `test_seconds.c`: `windows_to_the_second` |
| Points before the window's first bucket are said to lie in it | `test_seconds.c`: `windows_to_the_second` |
| Nothing is read for spans that hold a file's first half only | `test_seconds.c`: `windows_to_the_second` |
| The time index is read although one span holds all | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| The estimate forgets the borders of spans | `test_values.c`: `few_points_are_asked_by_place` |
| The estimate forgets the borders of the window | `test_values.c`: `few_points_are_asked_by_place` |
| The estimate counts borders where spans are aligned | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| The estimate takes a level for larger than it is | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| The estimate counts no chunk | `test_wm.c`: `wm_extract_spans_reads_little_and_says_how_much` |
| A question is charged for each batch again | `test_values.c`: `few_points_are_asked_by_place` |
| A question isn't charged for reading times | `test_values.c`: `measured_in_a_file` |
| Reading times by the batch is free | `test_values.c`: `few_points_are_asked_by_place` |
| Few points are asked by time | `test_values.c`: `few_points_are_asked_by_place` |
| Many points are asked by place | `test_values.c`: `few_points_are_asked_by_place` |
| The sample takes all points for those that meet the conditions | `test_values.c`: `few_points_are_asked_by_place` |
| The sample looks at the first block only | `test_values.c`: `few_points_are_asked_by_place` |
| A tile's sample has no points | `test_values.c`: `few_points_are_asked_by_place` |
| The range of a tile ends one point early | `test_values.c`: `few_points_are_asked_by_place` |
| The index takes few pieces at a time however small they are | `test_wm.c`: `wm_walks_go_by_the_pieces_sizes` |
| Counting spans always has the price of one walk | `test_wm.c`: `wm_walks_go_by_the_pieces_sizes` |

</details>

<details><summary>A question in shares: 36 bugs</summary>

| Planted bug | Caught by |
|---|---|
| All threads together may use as much as each of them alone | `test_values.c`: `measured_in_a_file` |
| What a thread has used is counted again each time | `test_values.c`: `measured_in_a_file` |
| Only the times are charged, and no numbers | `test_values.c`: `measured_in_a_file` |
| A share by place goes on to the end | `test_values.c`: `measured_in_a_file` |
| A share by place begins at the start | `test_values.c`: `measured_in_a_file` |
| The last share by place ends too early | `test_values.c`: `measured_in_a_file` |
| No share has the last step of a window | `test_values.c`: `measured_in_a_file` |
| Two shares have the step between them | `test_values.c`: `measured_in_a_file` |
| Shares of a tile take its points without their pixels | `test_values.c`: `measured_in_a_file` |
| A share that went wrong is left out | `test_values.c`: `damage_is_told_by_shares_too` |
| Nobody hears what was wrong in another thread | `test_values.c`: `damage_is_told_by_shares_too` |
| The last thread that found something wrong is believed | `test_values.c`: `damage_is_told_by_shares_too` |
| The text of another share's error stays | `fault_values.c`: values_first_wrong_share |
| What a share looks at behind its last point costs nothing | `test_values.c`: `measured_in_a_file` |
| Only the first thread knows the polygon | the test program crashes (segmentation fault) |
| Each thread counts as a question by time | `test_values.c`: `measured_in_a_file` |
| What the threads have counted is lost | `test_values.c`: `measured_in_a_file` |
| What the asking thread has counted before is counted twice | `test_values.c`: `measured_in_a_file` |
| What the asking thread has counted before is lost | `test_values.c`: `measured_in_segments` |
| The sums of a thread aren't given back | `fault_values.c`: values_measure_shares |
| A thread's working memory isn't given back | `fault_values.c`: values_measure_shares |
| No question is ever cut into shares | `fault_values.c`: values_measure_threads |
| A thread without memory passes for one without points | `fault_values.c`: values_measure_shares |
| A thread adds to the sums of all | `test_values.c`: `measured_in_a_file` |
| A share is worked on twice, and the next one never | `test_values.c`: `damage_is_told_by_shares_too` |
| Nobody takes the second share | `test_values.c`: `damage_is_told_by_shares_too` |
| A share leaves out the interval that it begins in | `test_values.c`: `damage_is_told_by_shares_too` |
| A share begins in front of its first interval | `test_values.c`: `measured_in_a_file` |
| A thread goes on after an error | `test_values.c`: `damage_is_told_by_shares_too` |
| Nobody says which share went wrong | `fault_values.c`: values_first_wrong_share |
| Questions take all processors | `test_radix.c`: `questions_leave_half_of_the_processors` |
| Each question takes as many threads as it likes | `test_radix.c`: `questions_leave_half_of_the_processors` |
| Threads that a question had are never there again | `test_radix.c`: `questions_leave_half_of_the_processors` |
| A question that gets no thread isn't answered | `test_values.c`: `segments_with_values` |
| Nobody waits for the last shares | the test program is stopped (`trap`) |
| A thread that can't be made ends the question | `fault_values.c`: values_setup |

</details>

<details><summary>Values in a file: 20 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A range's upper end doesn't count | the replay of the fuzzers' files |
| A range's lower end is one too low | the replay of the fuzzers' files |
| Points without a value are let through by a range | the replay of the fuzzers' files |
| A condition for none is forgotten in a mixed frame | the replay of the fuzzers' files |
| A block whose least number is met counts as a whole | the replay of the fuzzers' files |
| The least number of a frame is the largest | the replay of the fuzzers' files |
| A sum counts points without a value as one more | the replay of the fuzzers' files |
| A whole block goes to the group without a name | `test_values.c`: `questions_by_time` |
| The rest of a frame after a run's end counts, too | the replay of the fuzzers' files |
| A name's points are taken twice | the replay of the fuzzers' files |
| Values are read from the frame's begin | the replay of the fuzzers' files |
| A run of points to be listed begins a point too late | the replay of the fuzzers' files |
| Points that don't pass are listed | the replay of the fuzzers' files |
| The values by time are those by place | the replay of the fuzzers' files |
| Going back to an earlier block reads another one's bytes | `test_values.c`: `questions_by_place` |
| A number that stands for no name writes behind the groups | `test_values.c`: `values_that_contradict_themselves` |
| A block outside of the section is read | `test_values.c`: `damaged_values_are_refused` |
| Frames that are longer than their block are read | `test_values.c`: `values_that_contradict_themselves` |
| Spans of time begin a second late | the replay of the fuzzers' files |
| Days begin when the first point was there | the replay of the fuzzers' files |

</details>

<details><summary>Questions, answers and segments: 33 bugs</summary>

| Planted bug | Caught by |
|---|---|
| The least and the largest number change places | `test_answers_about_values` |
| Points without a name come first | `test_answers_about_values` |
| Names that no point has are told, too | `test_answers_about_values` |
| No value is told as 0 | `test_answers_about_values` |
| A CSV's spans begin in seconds | `test_answers_about_values` |
| A span is called by its end | `test_answers_about_values` |
| A column's range is told one unit too long | `test_answers_about_values` |
| An average of all points, also those without a value | `test_answers_about_values` |
| The lowest value is added once and not for each point | `test_answers_about_values` |
| Spans of a window begin at a multiple of their length | `test_answers_about_values` |
| A name's quotes aren't escaped | `test_answers_about_values` |
| A list has the points that don't meet the conditions, too | `test_conditions_choose_points` |
| A tile with sums counts the points without a value | `test_conditions_choose_points` |
| A tile's sums begin one unit too high | `test_conditions_choose_points` |
| A polygon's export doesn't look at the conditions | `test_conditions_choose_points` |
| A second window's picture is about all points | `test_conditions_choose_points` |
| A name with a comma isn't in quotes in an export | `test_conditions_choose_points` |
| A quote in a name stands alone in an export | `test_conditions_choose_points` |
| An export's numbers are one unit too high | `test_conditions_choose_points` |
| Values stand beside the next point | `test_conditions_choose_points` |
| A plus in a condition stays a plus | `test_conditions_choose_points` |
| Names are counted by the numbers they have in one file | `test_values_survive_merges_and_segments` |
| A listed point keeps its file's number for a name | `test_values_survive_merges_and_segments` |
| What is outside isn't counted | `test_import_says_what_it_left_out` |
| What is outside counts as missing, too | `test_import_says_what_it_left_out` |
| --strict takes what can't be read | `test_import_says_what_it_left_out` |
| Half a unit goes to zero | `test_answers_about_values` |
| Half a unit below zero goes up | `test_answers_about_values` |
| A double is cut off instead of rounded | `test_raw_records_give_what_their_text_gives` |
| A double's NaN can't be read | `test_raw_records_give_what_their_text_gives` |
| The command line takes --by for --of | `test_answers_about_values` |
| The command line forgets the window's end | `test_answers_about_values` |
| A point of a wrong question gets no reason | `test_wrong_questions_about_values` |

</details>

<details><summary>Importing: 16 bugs</summary>

| Planted bug | Caught by |
|---|---|
| The conditions of a list of points are never given back | `fault_values.c`: values_measure |
| A name for which there is no memory is skipped | `fault_values.c`: values_import_raw |
| The reader of a list of names keeps its memory | `fault_values.c`: values_import_raw |
| Negative halves are rounded up | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| A name's number above the last one is taken | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| A value one unit above the range is taken | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| A double counts as exact that isn't its decimal | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| 0 isn't 'no name' in a raw record | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| The highest number of a name is the last record's | `test_import_values.c`: `raw_records_with_values` |
| The fields of a raw record are taken in order | `test_import_values.c`: `raw_records_with_values` |
| Raw records forget the first and the last time | `test_import_values.c`: `raw_records_with_values` |
| A record is written past the end of the buffer | AddressSanitizer, in `test_import_values.c`: `raw_records_with_values` |
| A name may stand twice in a list | `test_import_values.c`: `names_of_raw_records` |
| A column of numbers takes names from the list | `test_import_values.c`: `raw_records_with_values` |
| A record may use one name more than the list has | `test_import_values.c`: `names_of_raw_records` |
| A list may have one name more than its column | `test_import_values.c`: `names_of_raw_records` |

</details>

<details><summary>Lists of points: 20 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A square that only touches the box is looked at | `test_values.c`: `measured_in_a_file` |
| A square's first corner decides whether it lies beside the box | `test_values.c`: `measured_in_a_file` |
| Points that don't meet the conditions are skipped two at a time | `test_values.c`: `measured_in_a_file` |
| A listed point's time is only known to lie in the window | `test_values.c`: `measured_in_a_file` |
| Each point found counts twice against those still to come | `test_values.c`: `measured_in_a_file` |
| Points are compared with the box only where all lie inside | `test_values.c`: `measured_in_a_file` |
| A listed name keeps its segment's own number | `test_values.c`: `measured_in_segments` |
| Behind a stretch without points one point is skipped | `test_values.c`: `measured_in_a_file` |
| Of two points in one place the later file's comes first | `test_values.c`: `measured_in_segments` |
| The heap compares a child with its parent only | `test_values.c`: `measured_in_segments` |
| Rows aren't counted | `test_values.c`: `measured_in_a_file` |
| A row at which the receiver stops is counted | `test_values.c`: `measured_in_a_file` |
| A window isn't looked at if no times are asked for | `test_values.c`: `measured_in_a_file` |
| A file without points in the window is read | `test_values.c`: `measured_in_a_file` |
| A polygon without points lists all points | `test_values.c`: `measured_in_a_file` |
| The points of the last interval aren't counted beforehand | `test_values.c`: `measured_in_a_file` |
| A tile's sums count from one unit too low | `test_values.c`: `measured_in_a_file` |
| A tile with sums counts points without a value | `test_values.c`: `measured_in_a_file` |
| A count above 5,000 is one too high | `test_values.c`: `measured_in_a_file` |
| No segment's names are put into the common order | `test_values.c`: `measured_in_segments` |

</details>

<details><summary>The library: 38 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A scan counts points that don't meet the conditions | `contract.c` |
| A segment's names keep their own numbers in a scan | `contract.c` |
| Values stay where points were left out | `contract.c` |
| A reader of rows keeps the columns that were asked for before | `test_values.c`: `asked_through_the_library` |
| A reader of rows goes on with the file before | `contract.c` |
| The least number is told one unit too large | `contract.c` |
| A sum counts from one unit too high | `contract.c` |
| A tile's sums count from one unit too low | `contract.c` |
| A scan takes rows from memory although a column is missing there | the test program crashes (segmentation fault) |
| Values are written from the start of the block again | `contract.c` |
| A scan reads the conditions and lets all points through | `contract.c` |
| A count of all points forgets the conditions | `contract.c` |
| Arrow's validity bits in the wrong order | `test_values.c`: `asked_through_the_library` |
| Names in Arrow are one too high | `test_values.c`: `asked_through_the_library` |
| After points were left out, all values are there in Arrow | `test_values.c`: `asked_through_the_library` |
| An Arrow array of values doesn't keep its memory | the test program crashes (segmentation fault) |
| A manifest has as many points as its first file | `contract.c` |
| A window that ends before it begins asks files | `contract.c` |
| A scan's conditions are never given back | `fault_values.c`: values_library |
| A struct of a size that no version of the header has is taken | `contract.c` |
| Data without values say that they have a column | `contract.c` |
| A name behind the last one is given | `contract.c` |
| An answer is written behind the caller's room | `contract.c` |
| The first span of time begins at 0 | `contract.c` |
| A column's highest value is one unit too high | `contract.c` |
| Conditions on data without values are ignored | `contract.c` |
| A reserved field may hold anything | `contract.c` |
| A column has one name more than there are | `contract.c` |
| A span is a second longer than was asked for | `contract.c` |
| A scan's reader is never given back | `unload.c` |
| An answer's sums are never given back | `unload.c` |
| Large numbers go through a double | `test_values.c`: `numbers_beyond_a_double` |
| What is left behind the point is forgotten | `test_values.c`: `numbers_beyond_a_double` |
| Bits that are pushed out are forgotten | `test_values.c`: `numbers_beyond_a_double` |
| A rest isn't told to the last bit | `test_values.c`: `numbers_beyond_a_double` |
| A negative number loses its sign | `test_values.c`: `numbers_beyond_a_double` |
| A point after the last time gets a span that isn't there | `test_values.c`: `points_outside_of_the_times` |
| A point before the first span gets the last one | `test_values.c`: `points_outside_of_the_times` |

</details>

<details><summary>The Python package: 40 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A float32's digits are those of its double | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| A float32 is only tried with the column's decimals | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| Names that no point has are kept | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| Names are handed over in the wrong order | `test_answers_about_values` (Python's package) |
| No empty line behind a column's last name | `test_whole_numbers_and_booleans_as_names` (Python's package) |
| Pandas' NA is taken for a text | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| A name may hold control characters above 127 | `test_whole_numbers_and_booleans_as_names` (Python's package) |
| A name's size is counted in letters, not in bytes | `test_whole_numbers_and_booleans_as_names` (Python's package) |
| True and False aren't 'true' and 'false' | `test_whole_numbers_and_booleans_as_names` (Python's package) |
| Columns are told in the reverse order | `test_answers_about_values` (Python's package) |
| Arrow's decimals go through a double | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| A percent sign in a name isn't written as %25 | `test_answers_about_values` (Python's package) |
| The name 'any' means any name | `test_answers_about_values` (Python's package) |
| A semicolon in a name ends the condition | `test_answers_about_values` (Python's package) |
| None means any value | `test_answers_about_values` (Python's package) |
| Names without points are listed | `test_answers_about_values` (Python's package) |
| The points without a name come first | `test_answers_about_values` (Python's package) |
| A value is one unit too high | `test_rows_with_values_in_other_programs_hands` (Python's package) |
| A column is asked for by its place in the question | `test_rows_with_values_in_other_programs_hands` (Python's package) |
| A column's numbers land in another one's array | `test_rows_with_values_in_other_programs_hands` (Python's package) |
| A point without a name gets the first one in pandas | `test_rows_with_values_in_other_programs_hands` (Python's package) |
| Sums beyond 2^53 are divided as doubles | `test_numbers_that_a_double_cannot_tell_apart` (Python's package) |
| An average is rounded twice | `test_answers_about_values` (Python's package) |
| Spans are twice as long as asked for | `test_a_server_says_the_same` (Python's package) |
| An export doesn't ask for the values | `test_a_server_says_the_same` (Python's package) |
| A text with a zero byte ends there | `test_refusals_say_what_to_do` (Python's package) |
| A pixel's average is rounded three times | `test_a_server_says_the_same` (Python's package) |
| Where points were left out, the others get the wrong values | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| Each part of an array gets the first part's values | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| From_duckdb forgets by_time | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| From_parquet forgets by_time | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| A tile's sums forget the conditions | `test_answers_about_values` (Python's package) |
| Measure() forgets the effort | `test_refusals_say_what_to_do` (Python's package) |
| A caller can change the data set's own columns | `test_refusals_say_what_to_do` (Python's package) |
| Groups of time begin at midnight, not where the library says | `test_answers_about_values` (Python's package) |
| A category may have one name more than it should | `test_refusals_say_what_to_do` (Python's package) |
| The mask of missing numbers gets lost | `test_answers_about_values` (Python's package) |
| The least of no values is a number | `test_answers_about_values` (Python's package) |
| The first column of values isn't read from a Parquet file | `test_the_same_file_from_every_kind_of_column` (Python's package) |
| Arrow columns of names have no missing values | `test_rows_with_values_in_other_programs_hands` (Python's package) |

</details>

<details><summary>DuckDB's extension: 34 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A number is one unit too high | `test_duckdb.py` |
| Every 64th value of a batch is missing | `test_duckdb.py` |
| A sum has no more digits than a value | `test_duckdb.py` |
| A column of 19 digits says that it has 18 | `test_duckdb.py` |
| Two lists of names of the same size count as the same | `test_duckdb.py` |
| The points without a name stay in front | `test_duckdb.py` |
| Names without points are listed | `test_duckdb.py` |
| The last group has no name NULL | `test_duckdb.py` |
| The first span's begin is told in seconds | `test_duckdb.py` |
| An average between two doubles is always rounded up | `test_duckdb.py` |
| An average of large sums has the wrong exponent | `test_duckdb.py` |
| The sum of no values is 0, not NULL | `test_duckdb.py` |
| The least value is the largest one | `test_duckdb.py` |
| An interval of months is taken | `test_duckdb.py` |
| An interval with a part of a second is taken | `test_duckdb.py` |
| A filter that is NULL lets all points through | `test_duckdb.py` |
| A message about the filter speaks of where | `test_duckdb.py` |
| A pixel gets another one's sum | `test_duckdb.py` |
| All columns share the first one's room | `test_duckdb.py` |
| A negative sum's upper half is 0 | `test_duckdb.py` |
| A prepared question uses the columns that the file had before | `test_duckdb.py` |
| All names are the first one | `test_duckdb.py` |
| The numbers of any column are those of the first | `test_duckdb.py` |
| The filter is read, but not used | `test_duckdb.py` |
| The number of rows that is foreseen is wrong | `test_duckdb.py` |
| A measured column that has changed isn't noticed | `test_duckdb.py` |
| A change in columns that nobody asked for is refused | `test_duckdb.py` |
| Gpstiles_measure doesn't take wkb | `test_duckdb.py` |
| Each batch's spans begin at the first one again | `test_duckdb.py` |
| The average of a sum of 0 is 1 | `test_duckdb.py` |
| A text is taken for an interval | `test_duckdb.py` |
| Columns with other names and decimals count as the same | `test_duckdb.py` |
| The third column isn't told | `test_duckdb.py` |
| An empty text is taken for a column's name | `test_duckdb.py` |

</details>

<details><summary>The map page: 88 bugs</summary>

| Planted bug | Caught by |
|---|---|
| An average is shown where one of the times has no points | `test_two_times_of_a_choice_compared` |
| A sum's change misses the pixels that are new | `test_two_times_of_a_choice_compared` |
| A change has the wrong sign | `test_two_times_of_a_choice_compared` |
| The scale goes from the least to the largest average | `test_averages_sums_and_filters_have_their_colors` |
| A decrease doesn't count for the scale | `test_two_times_of_a_choice_compared` |
| The scale goes by the first tiles | `test_the_scale_of_many_pixels_and_large_numbers` |
| Sums begin at a 100,000th of the largest | `test_the_scale_of_many_pixels_and_large_numbers` |
| Sums begin above the tenth part | `test_averages_sums_and_filters_have_their_colors` |
| The colors change while it plays | `test_playing_under_a_choice` |
| The colors stay those of the first picture | `test_playing_under_a_choice` |
| -0.0 | `test_the_scale_of_many_pixels_and_large_numbers` |
| A sum that isn't exact looks as if it were | `test_the_scale_of_many_pixels_and_large_numbers` |
| An average has no more digits than a number | `test_averages_sums_and_filters_have_their_colors` |
| Before and now are swapped in words | `test_two_times_of_a_choice_compared` |
| A sum of numbers below 0 | `test_the_address_keeps_the_choice` |
| A name in an address written in another way | `test_the_address_keeps_the_choice` |
| A shade too dark | `test_averages_sums_and_filters_have_their_colors` |
| Shades are cut instead of rounded | `test_averages_sums_and_filters_have_their_colors` |
| What hasn't changed has a color | `test_two_times_of_a_choice_compared` |
| A range from above to below is asked for | `test_the_panel_chooses_what_is_shown` |
| The word none is asked for as a name | `test_the_panel_chooses_what_is_shown` |
| A condition is lost when the next one is chosen | `test_the_panel_chooses_what_is_shown` |
| A column stays chosen without its last condition | `test_the_panel_chooses_what_is_shown` |
| The list counts under its own condition | `test_the_panel_chooses_what_is_shown` |
| The list forgets the other conditions | `test_the_panel_chooses_what_is_shown` |
| A ticked name without points isn't in the list | `test_a_long_list_of_names` |
| A ticked name with few points isn't in the list | `test_a_long_list_of_names` |
| A list of thousands of names | `test_a_long_list_of_names` |
| The names with the fewest points come first | `test_the_panel_chooses_what_is_shown` |
| Zones can be chosen beside values | `test_a_choice_beside_zones_hotspots_and_new_data` |
| A choice is lost when the data grow | `test_a_choice_beside_zones_hotspots_and_new_data` |
| The chart over time counts all points | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| The line of averages falls where they rise | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| Points without a number count for an average | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A sum isn't in units of the last decimal | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A box counts all points | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| An export has points without a number | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| An export has the points that the average leaves out | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| An export without the values | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A whole tile's sum is its number of points | `test_averages_sums_and_filters_have_their_colors` |
| Zones and values at once from an address | `test_a_choice_beside_zones_hotspots_and_new_data` |
| The address says nothing of a sum | `test_the_address_keeps_the_choice` |
| The address says nothing of the choice | `test_the_address_keeps_the_choice` |
| Hotspots of all points under a choice | `test_a_choice_beside_zones_hotspots_and_new_data` |
| Hover says the number under the mouse as the sum | `test_averages_sums_and_filters_have_their_colors` |
| Hover's place without points says an average | `test_averages_sums_and_filters_have_their_colors` |
| The count of an area is kept for another choice | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| Two areas compared by their points | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| The higher of two areas is the other one | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| The legend doesn't say that it is a sum | `test_averages_sums_and_filters_have_their_colors` |
| The legend's middle is an average's on a log scale | `test_averages_sums_and_filters_have_their_colors` |
| The insight line forgets the average | `test_averages_sums_and_filters_have_their_colors` |
| The insight line forgets the conditions | `test_averages_sums_and_filters_have_their_colors` |
| The first tiles have the colors of the choice before | `test_the_colors_wait_for_the_new_choice` |
| Fewer points for a pixel don't change the scale | `test_the_panel_chooses_what_is_shown` |
| The sums of two boxes are those of the first | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| The bins of the chart begin a step late | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A choice isn't said to be there | `test_a_choice_beside_zones_hotspots_and_new_data` |
| Clear leaves the conditions | `test_the_panel_chooses_what_is_shown` |
| The list of columns isn't built anew | `test_the_panel_chooses_what_is_shown` |
| A wrong range stays without a sign | `test_the_panel_chooses_what_is_shown` |
| A refused choice says nothing | `test_the_address_keeps_the_choice` |
| A chart that takes long says nothing | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A chart that comes at once is announced, too | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A chart is announced for ever | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| The word of a chart stays when nobody wants it any more | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| One chart's end is taken for that of all | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| A bin's length is told by its last unit only | `test_the_timeline_a_box_and_its_export_are_about_the_choice` |
| An average is rounded as a browser's fraction | `test_the_scale_of_many_pixels_and_large_numbers` |
| Halves go down | `test_the_scale_of_many_pixels_and_large_numbers` |
| A change of averages is that of the sums | `test_two_times_of_a_choice_compared` |
| A change has the wrong sign in words | `test_two_times_of_a_choice_compared` |
| No change has no sign | `test_the_scale_of_many_pixels_and_large_numbers` |
| A change that there can't be has a sign | `test_the_scale_of_many_pixels_and_large_numbers` |
| Thousands aren't told apart | `test_the_scale_of_many_pixels_and_large_numbers` |
| Tenths lose their zeros | `test_the_scale_of_many_pixels_and_large_numbers` |
| An average of far too large numbers looks exact | `test_the_scale_of_many_pixels_and_large_numbers` |
| Numbers beyond 2^51 look exact | `test_the_scale_of_many_pixels_and_large_numbers` |
| Sums that cancel each other out look exact | `test_the_scale_of_many_pixels_and_large_numbers` |
| A view of sums that cancel each other out looks exact | `test_the_scale_of_many_pixels_and_large_numbers` |
| Words about the view's chart beside that of the box | `test_a_chart_that_is_too_much_work_says_so` |
| A box's missing chart isn't mentioned | `test_a_chart_that_is_too_much_work_says_so` |
| The reason for the box's missing chart stays | `test_a_chart_that_is_too_much_work_says_so` |
| The reason stays when the box is gone | `test_a_chart_that_is_too_much_work_says_so` |
| A chart is announced that isn't there | `test_a_chart_that_is_too_much_work_says_so` |
| The label says points on screen of those with a number | `test_averages_sums_and_filters_have_their_colors` |
| The line on top says in view of those with a number | `test_averages_sums_and_filters_have_their_colors` |
| The reason for the view's missing chart stays | `test_a_chart_that_is_too_much_work_says_so` |

</details>

<details><summary>The page's worker: 21 bugs</summary>

| Planted bug | Caught by |
|---|---|
| A sum may be larger than so many points can have | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The same where the numbers are large | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Large sums are added up in doubles | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Ten decimals are taken | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A base may be too large | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A base may be too small | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Decimals without sums are taken | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A base without sums is taken | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Bytes behind the last sum are taken | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Another word that ends in of= asks for sums | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Sums stay in the file's order | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A sum of 0 may take two bytes | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A sum of 0 is refused | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Sums beyond 31 bits are cut to 32 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A sum's bytes are put together in 32 bits | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The head needn't say whether there are sums | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The base isn't added | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The decimals are forgotten | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A tile with sums may not be larger than one without | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Sums beyond 2^53 are put together from rounded parts | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Sums below 0 count for less | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |

</details>

<details><summary>Commands that fail: 11 bugs</summary>

| Planted bug | Caught by |
|---|---|
| The temporary file of a merge that failed stays | `test_failing_commands_leave_nothing_behind` |
| A merge doesn't say that the disk is full | `test_failing_commands_leave_nothing_behind` |
| A merge whose last bytes don't reach the disk succeeds | `test_failing_commands_leave_nothing_behind` |
| A read error of a question is told as damage | `test_failing_commands_leave_nothing_behind` |
| A failed read of a file's index of times counts as damage | `test_failing_commands_leave_nothing_behind` |
| A failed read of a file's points counts as damage | `test_failing_commands_leave_nothing_behind` |
| A merge says 'damaged' when it can't read an input | `test_failing_commands_leave_nothing_behind` |
| A file that couldn't be renamed is said to be there | `test_failing_commands_leave_nothing_behind` |
| A failed command takes the old file away | `test_failing_commands_leave_nothing_behind` |
| A failed command keeps its temporary file | `test_failing_commands_leave_nothing_behind` |
| A file is renamed although it isn't on the disk | `test_failing_commands_leave_nothing_behind` |

</details>

<details><summary>What the first round of reviews found: 111 bugs</summary>

| Planted bug | Caught by |
|---|---|
| An entry may have more points without a value than points | `test_values.c`: `values_that_contradict_themselves` |
| An entry may have a number that the column can't have | `test_values.c`: `values_that_contradict_themselves` |
| A block without bytes may have a CRC-32 | `test_values.c`: `values_that_contradict_themselves` |
| No point has a value, but there is a least one | `test_values.c`: `values_that_contradict_themselves` |
| No point has a value, but there is a largest one | `test_values.c`: `values_that_contradict_themselves` |
| No point has a value, but there are bytes | `test_values.c`: `values_that_contradict_themselves` |
| No point has a value, but there is a sum | `test_values.c`: `values_that_contradict_themselves` |
| The least number may be 0 | `test_values.c`: `values_that_contradict_themselves` |
| The least number may be larger than the largest | `test_values.c`: `values_that_contradict_themselves` |
| Different numbers may have no bytes | `test_values.c`: `values_that_contradict_themselves` |
| The same number may have bytes | `test_values.c`: `values_that_contradict_themselves` |
| The first and the last name may be missing | `test_values.c`: `values_that_contradict_themselves` |
| Only the last name must be there | `test_values.c`: `values_that_contradict_themselves` |
| Only the first name must be there | `test_values.c`: `values_that_contradict_themselves` |
| There may be a name before the first one | `test_values.c`: `values_that_contradict_themselves` |
| A sum may be too small by what one point has more | `test_values.c`: `values_that_contradict_themselves` |
| A sum may be too large by what one point has less | `test_values.c`: `values_that_contradict_themselves` |
| More than 63 names in a row are one | `test_values.c`: `values_that_contradict_themselves` |
| Names behind the 64th fall out of the set | `test_values.c`: `values_that_contradict_themselves` |
| An answer isn't looked at | `test_values.c`: `values_that_contradict_themselves` |
| A least number of 0 is possible | `test_values.c`: `a_number_that_wraps_around` |
| A number that the column can't have is possible | `test_values.c`: `values_that_contradict_themselves` |
| A sum that the numbers can't have is possible | `test_values.c`: `values_that_contradict_themselves` |
| Only the first group is looked at | `test_values.c`: `values_that_contradict_themselves` |
| Such an answer has no reason | `test_values.c`: `values_that_contradict_themselves` |
| A loaded block isn't looked at | `test_values.c`: `values_that_contradict_themselves` |
| A frame's names cost nothing | `test_values.c`: `names_have_their_price` |
| A name costs the same however wide the numbers are | `test_values.c`: `names_have_their_price` |
| A double's half is told from its product | `test_import_values.c`: `doubles_give_what_their_text_gives` |
| A column's range may be 0...5 | `test_values.c`: `columns_from_options` |
| A name of 200 bytes with \r behind it is too long | `test_import_values.c`: `names_of_raw_records` |
| A name may have 201 bytes | `test_import_values.c`: `names_of_raw_records` |
| An import may write over the list of names | `test_raw_records_give_what_their_text_gives` |
| Half a character is shown | `test_values.c`: `conditions_as_text` |
| Control characters are shown as they are | `test_values.c`: `conditions_as_text` |
| Huge numbers may be the wrong way round | `test_values.c`: `conditions_as_text` |
| Numbers may be the wrong way round where the column doesn't tell them apart | `test_values.c`: `conditions_as_text` |
| A file's name is shown as it is | `test_wrong_questions_about_values` |
| Another file's list of names is taken for the one read before | `test_values.c`: `built_from_several_files` |
| A list may be shorter than its head and a column | `test_import_values.c`: `heads_of_points_with_values` |
| A list may have any length | `test_import_values.c`: `heads_of_points_with_values` |
| The rows' values bring a polygon more rows | `test_exports_of_a_polygon_have_one_limit` |
| A limit doesn't help | `test_exports_of_a_polygon_have_one_limit` |
| A polygon's work isn't looked at before the head | `test_exports_of_a_polygon_have_one_limit` |
| Rows by place are told to ask by time | `test_exports_of_a_polygon_have_one_limit` |
| Tiles of chosen points take every worker | `test_tiles_of_chosen_points_leave_workers_for_others` |
| Tiles of chosen points are refused like counts | `test_tiles_of_chosen_points_leave_workers_for_others` |
| Tiles of averages take every worker | `test_tiles_of_chosen_points_leave_workers_for_others` |
| Tiles with conditions take every worker | `test_tiles_of_chosen_points_leave_workers_for_others` |
| A tile of chosen points gets any worker | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| A waiting tile takes a count's place | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| Too many waiting counts have tiles refused | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| A tile that goes gives a count's place back | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| A tile that goes gives no place back | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| Names and times at once are refused too late | `test_wrong_questions_about_values` |
| Values of a damaged file are worked out | `test_nobody_works_for_an_answer_that_is_thrown_away` |
| Chosen points of a damaged file are worked out | `test_nobody_works_for_an_answer_that_is_thrown_away` |
| Averages in tiles of a damaged file are worked out | `test_nobody_works_for_an_answer_that_is_thrown_away` |
| Whoever asks isn't counted | `test_radix.c`: `questions_leave_half_of_the_processors` |
| Whoever asked is counted for good | `test_radix.c`: `questions_leave_half_of_the_processors` |
| A look at a side costs nothing | `test_values.c`: `looks_at_sides_are_work` |
| A look at a side costs one number | `test_values.c`: `looks_at_sides_are_work` |
| So many looks as numbers are allowed at the start | `test_values.c`: `looks_at_sides_are_work` |
| So many looks as numbers are allowed later on | `test_values.c`: `looks_at_sides_are_work` |
| Only the first helper knows the polygon | the test program crashes (segmentation fault) |
| More effort allows no more pieces of a box | `fault_values.c`: values_too_much_work |
| One's own question may have only so many pieces | `fault_values.c`: values_too_much_work |
| Too many pieces refuse a question by time, too | `fault_values.c`: values_too_much_work |
| Too many pieces refuse a question that could be asked by time | `fault_values.c`: values_too_much_work |
| Any number of seconds is a span | `test_values.c`: `spans_begin_at_multiples` |
| Spans begin where a window without a beginning begins | `test_values.c`: `measured_in_a_file` |
| Much work times much effort is little | `test_values.c`: `looks_at_sides_are_work` |
| Effort doesn't matter | `fault_values.c`: values_too_much_work |
| Work isn't told from the start | `fault_values.c`: values_too_much_work |
| Whole files' spans begin anywhere | `test_values.c`: `measured_in_a_file` |
| The last span of far-away times is wrong | `test_duckdb.py` |
| Any effort is allowed | `test_duckdb.py` |
| A huge span is taken for a small one | `test_refusals_say_what_to_do` (Python's package) |
| The first header's struct may have values | `contract.c` |
| Averages of huge counts are divided as if they were small | `test_averages_of_more_points_than_fit_in_31_bits` (Python's package) |
| A file may be built whose sums don't fit | `test_sums_as_large_as_a_file_can_have` |
| Segments may have sums that don't fit together | `test_sums_as_large_as_a_file_can_have` |
| Numbers below 0 don't count | `test_values.c`: `sums_that_fit` |
| How many numbers there are doesn't count | `test_values.c`: `sums_that_fit` |
| A point more than fits | `test_values.c`: `sums_that_fit` |
| A point less than fits is too much | `test_values.c`: `sums_that_fit` |
| Only the first column is looked at | `test_values.c`: `sums_that_fit` |
| The average of a large sum goes through a double | `test_sums_as_large_as_a_file_can_have` |
| A body with sums may be no longer than one without | `test_countswire.c`: `bodies_have_a_limit` |
| A body without sums may be as long as one with them | `test_countswire.c`: `bodies_have_a_limit` |
| A body may be a byte too long | `test_countswire.c`: `bodies_have_a_limit` |
| A body may not be as long as it may | `test_countswire.c`: `bodies_have_a_limit` |
| The page takes a body that is a byte too long | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The page refuses the longest body | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The page takes 2 MiB of any tile | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A condition of 1,000 bytes is too long | `test_wrong_questions_about_values` |
| A condition may have 1,001 bytes | `test_wrong_questions_about_values` |
| A plus is a plus | `test_wrong_questions_about_values` |
| Another version is told before damage | `test_wrong_questions_about_values` |
| Another version of an export is told before damage | `test_wrong_questions_about_values` |
| A polygon's mistake is told before another version | `test_wrong_questions_about_values` |
| An exported polygon's mistake is told before another version | `test_wrong_questions_about_values` |
| Tilejson doesn't name the columns | `test_answers_about_values` |
| A tile's tag doesn't know the column | `test_answers_with_conditions_are_kept_like_others` |
| A tile's tag doesn't know the condition | `test_answers_with_conditions_are_kept_like_others` |
| Sums are kept for good though nobody named a version | `test_answers_with_conditions_are_kept_like_others` |
| Sums of a version aren't kept | `test_answers_with_conditions_are_kept_like_others` |
| An export has the values although nobody wants them | `test_conditions_choose_points` |
| An export has the times although nobody wants them | `test_conditions_choose_points` |
| Another version is told before damage about a plain box | `test_wrong_questions_about_values` |
| The independent reader takes a number of any length | `format_ref.py test` |

</details>

<details><summary>What the second round found: 68 bugs</summary>

| Planted bug | Caught by |
|---|---|
| Points whose numbers are at hand cost nothing | `test_values.c`: `few_points_are_asked_by_place` |
| Points of a frame's second group cost nothing | `test_values.c`: `few_points_are_asked_by_place` |
| A frame's first group costs as much as its others | `test_values.c`: `few_points_are_asked_by_place` |
| A point gets the number of the one beside it | `test_values.c`: `measured_in_a_file` |
| Points whose numbers are at hand meet every condition | `test_values.c`: `measured_in_a_file` |
| The numbers at hand stay those of the frame before | `test_values.c`: `questions_by_time` |
| Numbers are taken for unpacked that aren't | `test_values.c`: `questions_by_time` |
| Numbers are unpacked although none are wanted | the test program crashes (segmentation fault) |
| The least and the largest number miss single points | `test_values.c`: `measured_in_a_file` |
| A single point without a value counts as one with 0 | the test program crashes (segmentation fault) |
| A block may have more bytes than there can be | `test_values.c`: `values_that_contradict_themselves` |
| A block may have more names than points | `test_values.c`: `values_that_contradict_themselves` |
| A single point may have two names | `test_values.c`: `values_that_contradict_themselves` |
| A frame may be wider than its block's numbers | `test_values.c`: `values_that_contradict_themselves` |
| A frame may begin above its block's largest number | `test_values.c`: `values_that_contradict_themselves` |
| A frame with points without a value has no room for their 0 | `test_values.c`: `blocks_as_the_format_says` |
| The last block may end behind its section | `test_values.c`: `values_that_contradict_themselves` |
| The choice doesn't ask what a look at a polygon takes | `test_values.c`: `few_points_are_asked_by_place` |
| Looks at a polygon's sides aren't estimated | `test_values.c`: `few_points_are_asked_by_place` |
| Looks for places that were in vain cost nothing | `test_values.c`: `few_points_are_asked_by_place` |
| Where the world begins is looked for | `test_values.c`: `few_points_are_asked_by_place` |
| A list of columns comes in pieces of 1 KB | `test_a_server_gives_the_same_answers_as_the_disk` |
| The rest of a long list isn't read | `test_values.c`: `long_lists_of_names` |
| The next points are looked for each time | `test_values.c`: `pages_with_all_their_blocks` |
| The next points are looked for up to the end of the file | `test_values.c`: `pages_with_all_their_blocks` |
| A list ends if none of many points meets the conditions | `test_values.c`: `pages_with_all_their_blocks` |
| Rows may be too much work the second time | `test_values.c`: `exports_of_a_polygon` |
| A head's checksum isn't looked at | `test_import_values.c`: `heads_of_points_with_values` |
| A file's length doesn't tell what it is | `test_a_file_is_what_its_length_says` |
| Codes that look like a head are refused | `test_build.c`: `what_an_input_begins_with` |
| A head may promise more points than there can be | `test_build.c`: `what_an_input_begins_with` |
| A file's points may be earlier than its head says | `test_values.c`: `built_from_several_files` |
| A file's points may be later than its head says | `test_values.c`: `built_from_several_files` |
| Nobody misses a file's first time | `test_values.c`: `built_from_several_files` |
| Nobody misses a file's last time | `test_values.c`: `built_from_several_files` |
| Any number of tiles of chosen points may wait | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| A waiting count takes a tile's place | `test_server.c`: `api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap` |
| Waiting tiles of chosen points look as if they waited for any worker | `test_tiles_of_chosen_points_leave_workers_for_others` |
| Too many tiles are called too many counts | `test_tiles_of_chosen_points_leave_workers_for_others` |
| Zones of a damaged file are worked out | `test_nobody_works_for_an_answer_that_is_thrown_away` |
| An export of a damaged file goes on to the end | `test_an_export_ends_when_its_file_turns_out_to_be_damaged` |
| A sum may have more than 64 bits | `test_countswire.c`: `wrong_sums_are_refused` |
| The reserved byte may be anything | `test_countswire.c`: `wrong_sums_are_refused` |
| The page takes a tile that unpacks to fewer bytes | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The page takes a sum of eleven bytes | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| The page takes a sum of 2^64 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| DEL is shown as it is | `test_values.c`: `conditions_as_text` |
| A change of numbers that aren't exact looks exact | `test_numbers_at_the_limits_have_colors_and_words` |
| Numbers that aren't exact are the same | `test_numbers_at_the_limits_have_colors_and_words` |
| Half a point has a color | `test_a_choice_that_no_point_meets` |
| Steps of the scale that no number has | `test_numbers_at_the_limits_have_colors_and_words` |
| A scale without length | `test_numbers_at_the_limits_have_colors_and_words` |
| A new choice begins with the colors of the last one | `test_playing_under_a_choice` |
| Another dataset begins with the colors of the last one | `test_the_colors_wait_for_the_new_choice` |
| The window's lines stay those of the chart before | `test_a_chart_that_is_too_much_work_says_so` |
| &sum=0 shows sums | `test_the_address_keeps_the_choice` |
| &heat=0 shows the heat map | `test_every_zone_has_the_color_of_its_points` |
| &km2=0 shows points for each square kilometer | `test_every_zone_has_the_color_of_its_points` |
| An export stops before the log can say what is wrong | `test_http_5xx_structured_stderr_logging` |
| The estimate counts the spans of time before the first point, too | `test_timeorder.c`: `a_window_from_before_the_first_point` |
| By time, a segment's empty steps are read one by one | `test_timeorder.c`: `a_window_from_before_the_first_point` |
| A window that begins before the first point has a start all the same | `test_seconds.c`: `windows_to_the_second` |
| A page's reserved bytes aren't looked at | `test_format_golden.c`: `golden_values_match_format_spec` |
| Where a page's first block begins isn't looked at | `test_values.c`: `values_that_contradict_themselves` |
| Only pages read before are looked at | `test_format_golden.c`: `golden_values_match_format_spec` |
| The advice on memory counts bytes, not records | `test_the_memory_that_it_asks_for_is_enough` |
| A server takes any number of seconds for a span | `test_a_server_says_the_same` (Python's package) |
| The unpacker reads on behind the last byte | AddressSanitizer, in the fuzz replay |

</details>

</details>

## After the push

Three of GitHub's jobs failed. No answer was wrong, and nothing was left behind in memory. Both causes are repaired in a commit of their own.

| What failed there | Why | Why it hadn't failed here |
|---|---|---|
| Step 31's check on Ubuntu for ARM and step 40's on the Mac: the package leaves too little room, 6,648 B and 5,231 B. They want 8,192 B | This step took more room than it was given. Ubuntu's own GCC makes a larger program than the one in the package that people download, and the Mac there has an older compiler than ours, which leaves 5,231 B where ours leaves 9,681 B | The checks ran on this Mac only. Ubuntu's sizes had been measured, but not held against these two checks |
| `make tsan` on the Mac: after 1,000 times loading and unloading the library the process had grown by 684 MB, and 537 MB were allowed | ThreadSanitizer keeps records of every address ever used, and macOS 15 puts the library and its large blocks at new ones each time. The bytes that the program itself holds had stayed the same: 1.56 MB after 100 rounds, 1.58 MB after 1,000 | Newer versions of macOS use the same addresses again. If they are kept from that, the same thing happens here: 395 KB a round with this step's questions, 20 KB without them, and 1 to 2 KB without the sanitizer |

**GCC and Apple's clang now go over the whole program once more when they link a release** (`make RELEASE=1`, which `tools/release.sh` uses; `make` alone builds as before). That makes the packages 4,352 B to 16,672 B smaller, and Ubuntu's own for ARM 20,912 B. Questions take as long as before: 0.99 times the cycles on the Mac (27 kinds of questions), 0.99 times the processor time on Linux for ARM (12 kinds). The end-to-end tests pass with these programs as well: on the Mac all 378 that can run there; in Ubuntu's image for ARM 299, and one more compares the program's version with the library's, which weren't built together in that trial. The other 81 need Chrome or another tool that the image doesn't have.

**Under a sanitizer the unloading test looks only at the bytes that the program holds.** They may grow by 72 in each round. The plain build goes through the same rounds on the same machines, and there the whole process counts, as before: a single page that stays in each round makes the test fail.

Before a push, GitHub's checks are now run in Ubuntu's image for ARM, too, and not on this Mac alone.

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-50.sh` | `step-50.sh: PASSED` | `step-50.sh: PASSED`, 360 s, with the time limit |
| `STEP50_LARGE=1 bash tests/validate/step-50.sh` (all ships; 90 minutes on a busy Mac, and 90 GB for a while) | the same | `step-50.sh: PASSED`, 5,368 s |
| The map page of a day of ships in three browsers, from `gpstiles serve` and from a folder on a web server: 2 places, with and without a window of time, 6 choices of values (`of=speed`, `where=type:Cargo,Tanker;speed:0.5..`, …) | both show the same numbers, scales and colors | WebKit, Firefox and Chrome: the same in all 72 views, for example an average of 10.63 knots over 470,369 positions |

**The checks of the older steps** (`tests/validate/step-0a.sh` to `step-49.sh`) ran on this program, with their Docker parts, and step 29's with the long fuzz run on these sources. Every number and picture is right, and all of them pass. The Mac was never quiet: another program used about six of its processors. These needed more than one try:

| Check | Its limit | What happened |
|---|---|---|
| Step 24's: all tests under ThreadSanitizer | none may fail | The test that watches the page play failed (see "Found after the reviews"). With that test repaired, none does |
| Step 25's: 12 tiles in Docker, with nothing of the file in Linux's memory | p50 at most 15 ms | 15.3 ms, then 14.7 |
| Step 40's: as fast as step 38's program | no question more than a quarter slower, and all together at most 5 % | Missed twice in a night when far more was running than the Mac has processors for; met at the third try |
| Step 46's: the page's timeline plays 60 steps | each step's numbers within 16.7 ms (p95) | Missed four times in the same night (27 to 30 ms). On the calmer Mac met three times out of three, and by step 49's program, in turns with this one, too |
| Step 48's: the browser reader answers as the server does | every answer the same | Once an answer differed: not in its bytes, but only in whether it may be kept for ever. The check itself had just made links to the files that were being compared, and the server takes that for a change. It makes copies now |

Left out: New York and the ships in step 41's, and in step 26's and 27's three parts that need Linux itself or the result file of a race in Docker.

## Decisions

- **A column's range is said beforehand** (`speed=SOG:1:0..102.2`). So `import` needs to read the data only once, files made on different days fit together, and what can't be true is counted instead of kept: NOAA writes 102.3 knots for "not available".
- **What is missing, unreadable or outside is "none", and the point stays.** A count without conditions counts it, a sum and an average don't. `import` says how many there were of each, and with `--strict` a value that can't be read makes it fail.
- **At most 64 bits a point, in up to 8 columns.** The roadmap asked for one to four. Eight cost nothing more where they aren't used, because each column lies by itself.
- **Only files with times can have values.**
- **No index of its own for one category.** The roadmap left that open (`.gpf`) for the case that tankers alone would take too long. They don't: for a region and five months, half of the answers take at most 14.6 ms, 95 in 100 at most 32.7 ms. A second index would cost more disk and make only one kind of question faster.
- **A long question may use up to 8 threads, but gets them only while all such questions together have fewer than half of the processors.** Map tiles don't have to wait then. The library and the browser reader still use one thread. How a question is cut doesn't depend on the machine, so what is refused as too much work is the same on every machine.
- **All work has one measure.** Numbers to look at, times to read and looks at a polygon's sides are added up in the same unit, about an eighth of a nanosecond each. The server and the library allow about four seconds of it, however a question finds its points, and `effort` allows more. Three limits stand beside it: how many pieces of a file a box may be cut into, those of step 37 for a polygon that is walked by place, and the 65,536 rows of a polygon's export. If a place has too many pieces, the file knows the order of time, and the question has a window or asks for spans of time, it goes that way instead of being refused for its pieces. The command has neither the four seconds nor the limit on pieces. A polygon whose points are found by place has the limits of step 37 there, too.
- **"Where to look", `/histogram` and zones stay about all points.** Zones are read from tables that were counted beforehand, and the other two only count points, by place and with the time index, without looking at values. The page says so, and while a choice of values is on, it doesn't offer zones. Its charts over time do follow the choice: they ask `/values` for spans of time. Only the chart of the view stays that of all points for data on a web server; the chart of a selected area follows the choice there, too.
- **The page's scale goes by what is on the screen.** An average has no "most in the whole file" that would tell anything. The scale is worked out again when the map comes to rest, not while it moves.
- **Some older tests had to follow the program.** Each of them checks at least as much as before, but for two limits: in the browser reader's comparison with the server up to half of the random questions may be refused (30 % before), and the test that loads the library 1,000 times lets the memory in use grow by 8 MiB instead of 2, but now also counts the bytes that the program holds:
  - The library's structs grew at their ends, so tests of "a size that doesn't exist" moved to the new sizes. Its header has 22 functions instead of 18.
  - Five messages name the new parameters, or are now the same for all commands.
  - C tests that list the points of a box, sort numbers or shorten how long an answer may be kept call the functions that took the place of older ones.
  - The browser reader's comparison with the server asks for whole requests instead of calling single C functions. It now also compares what both say about wrong ones.
  - Tests that count the golden files count more of them.
- **An option given twice.** Commands that ask a question refuse it, as before, and now `zones` does, too; the message says that it was given more than once. With `count --t0 5 --t0 6` nobody can know which one was meant. `import`, `build`, `merge`, `serve` and `demo` still take the last one, as scripts rely on that, except for `--raw`, `--grid`, `--slot` and `--allow-frame-origin`, which were refused before, too. A wrong text before the last one (`--delim`, `--format`, `--cors`) no longer stops them.
- **A second input file whose name begins with `-`.** `import` and `serve` now refuse it, as `build` and `merge` always did: it is more likely an option in the wrong place. `./-b.csv` works.
- **The browser reader's answers now have the server's texts and ETags.** Step 48's report says that it sends none: that ended with the shared code. And `/api/datasets?x=1`, which it refused, gets the list now, as from the server.

## Not verified

- **Times are from one Mac**, with the files in memory and with other programs running. Cold disks, a machine of its own, and the same questions put to ClickHouse come with the bare-metal step.
- **The large files are checked here, not by CI:** it has neither the raw data nor the room.
- **One kind of damaged file gets past the reader.** If somebody changes a file on purpose and makes its checksums right again, a number in it can need more than 32 bits, and it is then read as a small one. `gpstiles verify` finds that. A reviewer of step 51 noticed it, after this step's tests had been run; step 51 refuses such a file.
- **WebKit and Firefox** were tried by hand, in Playwright's builds (see "Validate it yourself"). The page's tests run in Chrome. WebKit writes on its console that Leaflet's file fails its integrity check whenever it asks whether its copy is still good, as it did with step 46's page; the page then works all the same. Why it says so isn't known.
- **CI runs a part of the older steps' checks only.** Step 34's wants an exact number of golden files with counts. That number hadn't been raised for all that this step added (17 before, 40 now), so the check was red, and nobody saw it before all of them ran at the end.
- **On Linux** the tests written in C and those of the browser reader ran here, on arm64 with GCC and clang. For x86-64, which this Mac only imitates, it was the browser reader's with GCC, and the unit tests with both. Everything else on Linux is left to CI.
- **The independent reader** (`tools/format_ref.py`) got 76 single conditions for this step. 14 of them can be taken out without a golden file noticing. Six of these are about the files between `import` and `build`. Of the others, some stand before a check that notices the same (a block that ends behind its section has a wrong checksum, too), and some have no file, such as a list of columns of more than 16 MiB.
- **Most logs of these runs are gone.** The Mac was restarted on 2026-12-27, which emptied its folder for temporary files, with the fuzzer's own notes in it. The numbers here had been written down before that. What the speed measurements wrote is in `bench/results/step50/`.

## Next

Step 51: entities and tracks: how many different ships, and where one of them went.

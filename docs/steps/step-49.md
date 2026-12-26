# Step 49: From 12:10:17 to 13:44:03

## Summary

| | |
|---|---|
| **Built** | `gpstiles build --seconds`: the file knows each point's exact second, not only its time step. A window may begin and end at any second, in counts, tiles, exports, quantiles, the C library, Python, DuckDB, manifests and the browser reader. For 620 places each in New York (668 million points), among 1.2 billion ship positions and in Beijing, nearly all with windows that begin and end in the middle of a time step, the counts are those of the raw data. New York's file gets 29 % larger, the ships' 26 %. Without the option nothing changes |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-26 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: Claude Opus 5.6, Claude Opus 5.5, Claude Fable 5.2, Gemini 4 Neon, Gemini 4 Carbon, Gemini Helium |

## Design

DESIGN [§5.10](../DESIGN.md) shows how it works, [FORMAT.md](../FORMAT.md) section 4.9 where the bytes are.

![A window from 12:10:17 to 13:44:03 over four half hours](../images/seconds.svg)

| Problem | Answer |
|---|---|
| 65,536 time steps for two years are half hours. A finer index would need more levels, and every question would walk through them | The steps stay as they are. Only the first and the last step of a window can be cut, so only the points of these two, and of these only the ones in the box, are looked at one by one |
| Which second belongs to which point? | No numbers are needed for that. The walk down the index ends with the points in an order of its own, and the seconds lie in that order |
| A file with a wrong second looks like a right one | Each 4 KiB has a checksum that also covers the place of the piece and the whole list. Pieces from another place or another file don't fit |
| Files of both kinds in one dataset | One rule for the whole: a manifest answers to the second if all of its segments can, otherwise by steps. `merge` refuses a mixture, because it would have to forget the seconds that are there |
| What did a window mean before? | A point counted if the beginning of its step was in the window. That stays so for files without the seconds. The page now asks up to the last second of its last step, which is the same for them |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/seconds.{c,h}` | added | writes the list, in as many goes as the memory allows |
| `src/wm.{c,h}` | changed | windows that cut a step; the points of one step in many intervals; the seconds as the last level that is read; one loop that counts where there were two, and a faster writer (from step 50, see Decisions) |
| `src/cache.c`, `src/bits.h`, `src/sys.h` | changed, added | simpler bookkeeping in the cache; counting bits in a file of its own; marks for functions that are to be small (from step 50, see Decisions) |
| `src/gpt2.{c,h}`, `src/build.{c,h}` | changed | the section `SECS` and its flag, read and written; the points in the order of time answer such windows, too |
| `src/{area,rows,lib,tilefile,manifest,zones,ztable,verify}.{c,h}` | changed | every question takes the window as it is; one way to write rows with their times where there were two; `verify` checks each second, and the order of points with the same place |
| `src/{main,server}.c`, `src/help.txt` | changed | `--seconds`; `info`, `/api/datasets` and `verify` say what a file knows |
| `wasm/gpsw.c`, `src/remote.h` | changed | the browser reader fetches the seconds that a question needs |
| `python/src/gpstiles/{_ingest,_lib}.py`, `include/gpstiles.h` | changed | `seconds=True`; words |
| `www/app.js` | changed | a window ends with the last second of its last step; a link's window counts to the second in everything that the page asks |
| `docs/FORMAT.md`, `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | section 4.9, the independent reader, 24 files |
| `tests/unit/test_seconds.c`, `tests/e2e/test_seconds.py`, `tests/validate/step-49.sh` | added | tests below |
| `bench/queries.py`, `bench/results/step49/` | changed, added | questions whose windows begin and end at any second, answered from the raw files |
| `tests/validate/{everywhere.py,step-44.sh}` | added, changed | step 44's 2,000 questions for every program are a file of their own, for files with the seconds, too |
| `tests/unit/{test_timeorder,test_verify,test_lib,test_zones,test_manifest,test_wm,test_cache}.c`, `tests/fault/test_fault.c`, `tests/fuzz/`, `tests/lib/`, `tests/e2e/test_{time,step28,paint,polygon_page,zones_page,by_time}.py`, `tests/validate/step-28.sh` | changed | the same for files with the seconds, and the page's new window |
| `tests/wasm/conformance.mjs`, `tests/e2e/test_remote.py`, `tests/validate/online.py` | changed | the browser reader is asked about files with the seconds, too |
| `wasm/worker.js`, `tests/wasm/remote_host.h`, `tests/fuzz/fuzz_sidecar.c` | changed | a file on a web server ends where a file on a disk does (see the long fuzz run) |
| `tests/validate/area-sources.txt`, `tests/validate/step-{19,29,33,35,36,37,38}.sh` | added, changed | these seven compile `src/area.c` by themselves; what else it needs now stands in one list |
| `tests/e2e/test_export.py`, `tests/e2e/browser.py`, `tests/validate/step-0a.sh` | changed | a test with a slow reader depended on the machine's speed: it now reads by the clock. If Chrome doesn't answer, the message says what it was asked. Step 0a's check says which test failed |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_seconds.c` | the list as the format describes it, packed a second time in the test; windows from any second to any second, counted, listed and drawn, against each point's own time; wrong bits | a point beside the window's first or last second; seconds in the order of the points in the file |
| `test_timeorder.c` | the same windows from the points in the order of time, and that the time index isn't asked for them | a second of the point next to it; a slow way where a fast one is there |
| `test_verify.c` | seconds that are too large, bits behind the last one, a first or last time that isn't the header's, two points of one place in the wrong order: each with right checksums | a file that `verify` accepts and that answers wrongly |
| `test_lib.c`, `contract.c`, `test_library.py` | counts, histograms with free edges, quantiles and rows through the library, also over days of a manifest | a quantile rounded to its step |
| `test_manifest.c` and `test_seconds.py` | segments that touch in the middle of a step; one that doesn't know the seconds; `drop --before` | a point counted twice, or in no segment |
| `test_zones.c` | windows that cut a step are refused, but not where the data have no points | a zone's number for another window than the one asked for |
| `test_seconds.py`, the page | the time line, the counts and the zones of data with the seconds | a step too many on the time line; the last step without most of its points |
| `test_seconds.py`, a link's window | the box, its CSV, area A, a comparison, the colors and new data all go by the window in the address; any move of a handle ends it for good | an export of other points than the ones on the map |
| golden files | 24 files, 19 of them wrong in one way: in the seconds, in what the header says about them, in the last time step, or in a file without points | a reader that takes what the format forbids |
| `test_fault.c` | each read, write and allocation fails in turn, with so little memory that the list is written in many goes | a file that looks finished |
| `fuzz_gpt2.c` | any two windows that touch add up to one; each point's second is less than the step | a crash, a wrong number |
| browser reader | the answers of the native program from a web server on which every tenth answer is wrong | an answer from a wrong piece |
| `step-49.sh` | raw points of T-Drive, and of New York by DuckDB | a rule that isn't the one of the raw data |

```text
make check     unit 195 passed 0 failed · fuzz-replay 410 inputs across 8 targets and 332 golden files passed · 39 sidecars passed
               fault-inject 39657 sweeps (39812 faults injected) — 100% exact or clean error · e2e 349 passed 0 failed 0 skipped
make sanitize  the same: unit 195, fuzz-replay 410 and 332, 39 sidecars, fault-inject 39657 sweeps, e2e 345 passed 0 failed 4 skipped, no report
make tsan      the same: unit 195, fuzz-replay 410 and 332, 39 sidecars, fault-inject 39657 sweeps, e2e 346 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     169,312 checks passed, 0 failed (macOS)
fuzzing        27.6 CPU-hours on these sources: 949,964,392 inputs, no finding (tools/fuzz.sh soak 24.0)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report
Python         27 passed (3.12), 26 passed 1 skipped (3.13, without polars) · DuckDB 1.2.2, 1.4.4 and 2.0.1: 24 passed each
FORMAT.md      463 of 463 golden files judged rightly by the independent Python reader; the browser reader's own test passes
```

## Checked against other programs

| Who counted | Data | Result |
|---|---|---|
| DuckDB, on New York's raw Parquet files | 600 boxes and 18 map tiles; every window begins and ends at any second of two years | the same number each time: by place, by time, and as the program chooses. The boxes also over HTTP |
| A C program that shares no code with gpstiles ([`bench/raw_oracle.c`](../../bench/raw_oracle.c)), on the ships' 151 raw archives | the same for five months, 596 windows from the middle of a step | the same |
| The same program, on the raw text of T-Drive | the same for a week, 501 windows from the middle of a step | the same |
| NumPy, on T-Drive's raw points | step 44's 2,000 questions: counts, histograms with edges at any second, quantiles, rows. To one file, to seven days, and to seven days with a rollup | the same from HTTP, the browser reader, Python and DuckDB with our extension |

New York's coordinates are rounded, so its boxes are a hard case: 51,983 times a point lies within 2 cm of a box's edge. DuckDB and gpstiles agree about each of them.

## How fast, and how large

| | T-Drive | New York | Ships |
|---|---:|---:|---:|
| Points | 10,064,891 | 668,475,278 | 1,216,355,854 |
| The file | 57.6 MB | 3.18 GB | 5.24 GB |
| With the seconds | 62.6 MB | 4.10 GB | 6.61 GB |
| … and with the points by time | 126 MB | 6.86 GB | 13.48 GB |
| `build --seconds --by-time` | 1.5 s | 130 s | 228 s |
| `verify` reads all of that in | 0.7 s, with 10 MiB of memory | 288 s, with 12 MiB | 648 s, with 14 MiB |

How long a question takes whose window cuts two steps, and in brackets the same place with a window of whole steps:

| Milliseconds for a question (median) | New York, by place | with the points by time | Ships, by place | with the points by time | T-Drive, by place |
|---|---:|---:|---:|---:|---:|
| a region, one day | 4.80 (4.13) | 1.09 (0.89) | 3.40 (2.59) | 3.53 (2.66) | 1.75 (1.55) |
| a region, one hour | 4.82 (4.22) | 0.14 (0.04) | 3.40 (3.08) | 0.29 (0.24) | 1.63 (1.47) |
| a city, one day | 14.1 (12.4) | 2.20 (1.83) | 1.26 (1.19) | 1.30 (1.21) | 1.19 (0.91) |
| a city, one hour | 12.8 (11.4) | 0.20 (0.08) | 1.23 (1.15) | 0.13 (0.11) | 1.04 (1.23) |
| a quarter of it, one day | 6.64 (5.46) | 0.92 (0.73) | 0.47 (0.48) | 0.48 (0.49) | 0.41 (0.38) |
| a quarter of it, one hour | 5.57 (5.86) | 0.06 (0.04) | 0.57 (0.50) | 0.11 (0.10) | 0.38 (0.35) |
| a map tile, one day | 40.6 (43.9) | 4.63 (4.56) | 1.15 (0.79) | 1.18 (0.80) | 0.90 (0.81) |
| a map tile, one hour | 59.1 (48.3) | 0.39 (0.11) | 0.95 (1.18) | 0.17 (0.17) | 0.75 (0.63) |

The files were in memory, and each question ran in one thread. Another program used about half of the Mac's processors. "With the points by time" means that the program chooses between the two orders itself.

**A window of whole steps costs nothing more.** The same file, asked as if it had no seconds, takes the same time within a few percent. A window that cuts two steps takes up to a fifth longer in boxes that hold many points, and with the points by time at most 0.4 ms more in New York and 0.9 ms among the ships.

## Review

Six models read the change, each a part of it, and could change nothing: Claude Opus 5.6 the counting, Gemini 4 Carbon what is built on it (boxes, rows, manifests, zones), Gemini 4 Neon the format, its writer and `verify`, Gemini Helium the tests and the independent reader, Claude Fable 5.2 the server, the library and the browser reader, Claude Opus 5.5 the page and the texts. (Codex, the usual reviewer, was out of usage.) Round 1 gave 38 findings, about 30 different ones. None was a wrong count for a file that the program had written. The ones that mattered most:

| Found in round 1 | Corrected |
|---|---|
| A link to the page with a window from 12:03:17 to 12:04:43, which lies within one step of five minutes, showed all time instead, without a word | a link's window counts to the second, until a handle or a button changes it |
| `merge` believed the first and the last second in its inputs' headers. From an input with a wrong header it made a new file with the same mistake and right checksums | the writer compares both with the points it has written, and stops |
| An export without times read the second of every point in the window as soon as the window cut one step. A polygon could be refused as too expensive for that | seconds are read only in the steps that are cut |
| A histogram with 4,096 edges at any second took 432 ms, one along the steps 18 ms (T-Drive, 1.5 million points in the box, on a busy machine) | all edges are asked in one walk down the index: 22 ms |
| Exports of a short window unpacked each block that had points in the steps at the window's ends, also if none was in the window | such blocks are skipped |
| In a file with a time grid, a window over all of the data was still answered through the time index | the window is compared with the data's first and last second, at both ends |
| `start` in an answer about zones was wrong for a window that begins at the smallest time a number can say. The test did the same arithmetic and didn't notice | a simpler rule for cut steps; the test computes in wider numbers |
| `build --seconds` without a step refused data that span 90 to 136 years | it takes the longest step that can have seconds |
| Ten changed programs would have passed the tests: a `verify` that looks at the order of points with the same place only in the first step, a reader that takes a second as large as the step, a rollup that answers for part of a step, and others | each has a test now, also for steps of 2, 4,096 and 65,536 seconds and for manifests in which only some files know the seconds |

The others were smaller: error texts, untimed input that was refused only after sorting, a piece of the index that the browser reader fetched for nothing, sentences that promised too much. All are corrected but two:

- **Readers believe the first and the last second in a file's header.** Only `verify` compares them with the points, as with everything that isn't needed to stay within the file. FORMAT.md says so now.
- **The independent reader looks at the seconds of files with up to 100,000 points.** It is written to be read, not to be fast. Larger files are compared with the raw points by the validator.

Round 2: five models read the corrected code, and the loops that had come from step 50. Claude Opus 5.5 took the reading side of the index and found nothing; its task was to break the argument that lets the loops go without some comparisons, and it held. Claude Fable 5.2 read the cache and the index's writer, Claude Opus 5.6 the page, the texts and the tests, Gemini 4 Carbon the windows and histograms, Gemini 4 Neon wrong and malicious files. Again nobody found a wrong count for a file that the program had written.

| Found in round 2 | Corrected |
|---|---|
| `verify` said "ok" about a file without points that had a section it doesn't know, or bytes where only zeros may be | files with and without points get the same last word |
| `merge -o` took an input whose header names a last time step in which there is no point, and wrote a file that `verify` refuses | the writer compares the first and the last step with the points it has written, and the seconds if the file knows them |
| A window that cuts a step, asked of an index without the seconds, was refused only if a point's second was needed. In one place, which no command and no address leads to, the program would have followed a pointer to nothing | such a window is always refused |
| A link that names zones which the data don't have was rounded to whole steps, without a word | it stays as it is until the zones are there |
| A link's window came back when a handle was moved away and back within one drag; a link that compares two parts of one time step showed all time instead; three minutes got the colors of a whole step | gone with the first move; compared; colors go by the window's length |
| README.md promised the points of zones for any window | for whole time steps, and it says so |
| Eleven changed programs would have passed the tests: one that takes a piece of the index whose number of 1-bits isn't the one in the list, one whose cache keeps no count of who reads a piece until it is too late, and pages that forget the link's window in a box, a comparison, while playing, or when new data come | each has a test now |

## Proof the tests catch bugs

211 bugs, one at a time, in copies of the tree: each one is caught, by the test named here. Two more on the list can't give a wrong answer: one makes the browser reader ask for a piece of the seconds a little later, which cost no measurable time, and the other needs a window that no question can lead to.

34 of the first 180 slipped through at first. More than half of these had only been tried with a test that isn't about them. But 15 got past every test program there was. One of these changes no answer. For the others there are cases now, among them: an index without seconds that is asked for them, a very long run of points of which only the first part is read, points of one place in any order, a time step of one second that counts as no seconds at all, and files that `merge` refuses because they begin at different seconds.

Then a script changed single operators and numbers in `src/wm.c` and `src/cache.c`, 888 of them, and ran the tests after each: 551 changes were noticed. The other 337 were read one by one. Most of them change how fast something is, how much memory it takes, or what an error is called. The rest belongs to parts that these tests don't reach, but others do: running out of memory, reading in small pieces, the browser. Two were real gaps in older tests, and both have a test now: the table of automatic time steps, and sorting points of the very first second.

That Linux's leak checker sees what is never given back was tried, too, with two leaks: a page of the cache that a question keeps, and pages that are forgotten when a file is closed. It names both.

**The long fuzz run stopped twice, both times over a mistake in the test itself.** The first time was after 6 CPU-hours and 213 million inputs. It had cut the end off a table of zones. On a disk such a table isn't even opened: "no such zones". On its imitation of a web server, which didn't say how long the table is, it was opened, and refused only when a question needed the rows that were missing: "can't be read". No answer was wrong, and in the page this can't happen, because it compares what arrives with the length that the table itself names. The imitation now treats a table that is too short or too long as the page does.

The second time was after 11 CPU-hours and 433 million inputs. It had moved points in a sidecar's histogram to other bins of time and made all checksums right again. The reader shows what such a histogram says. It can't know better without counting all points, and [FORMAT.md](../FORMAT.md) §7.6 says so. But the test expected the file's own numbers. It now compares the histogram with the file before it expects that. To find any other mistake of this kind at once, a small program turned over every single bit of the 36 sidecars that the run starts from, one at a time and with right checksums, and then tried 60,000 pairs of changes in each: 3.9 million changed sidecars. With the old test it finds the known mistake, with the new one nothing. Three more inputs keep the cases, and the run began again from the start. This time it found nothing, in 27.6 CPU-hours and 950 million inputs. Two of them took more than ten seconds by the clock on the busy machine, but only 3.4 and 4.1 seconds of a processor's time (the limit is 5).

<details><summary>The 211 bugs, and the test that caught each</summary>

| Planted bug | Caught by |
|---|---|
| A window that begins within a step leaves that step out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A file without seconds counts a step that begins before the window | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| A window's first second is forgotten | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A file without seconds is asked for them at a window's begin | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| A file without seconds is asked for them at a window's end | `test_render.c`: `render_tile_max_and_time_max_override_log_scale_on_v1_and_v2` |
| A window's last second isn't in it | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window with all points looks at seconds | `test_seconds.c`: `windows_to_the_second` |
| A step that ends with the window is looked at second by second | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window that only cuts the first step is taken for none | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window that only cuts the last step is taken for none | `test_timeorder.c`: `a_part_of_a_long_step` |
| A window before the first point isn't empty | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| A point's second is looked at in every bucket | `test_seconds.c`: `windows_to_the_second` |
| A second at a window's end is in it | `test_seconds.c`: `windows_to_the_second` |
| A chunk is filled up to its end | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| One chunk more than needed | `test_seconds.c`: `the_section_as_the_format_says` |
| The section of a step of one second isn't empty | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The seconds' last chunk ends where the index's levels do | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The index's chunks end where the seconds' last one does | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A chunk's checksum isn't looked at | `test_seconds.c`: `wrong_seconds_are_refused` |
| A chunk of another file passes | `test_seconds.c`: `the_section_as_the_format_says` |
| A chunk of another place passes | `test_seconds.c`: `the_section_as_the_format_says` |
| A second as large as the step passes | `test_seconds.c`: `wrong_seconds_are_refused` |
| A wrong second is counted beside the list | the unit tests under AddressSanitizer |
| The last second of a part isn't counted | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The second half of a batch's points is read from the wrong end | the unit tests, which crash |
| An index without seconds is asked for them | `test_seconds.c`: `steps_only` |
| The seconds of a step keep the error of the question before | `test_seconds.c`: `wrong_seconds_are_refused` |
| The seconds of runs keep the error of the question before | `test_seconds.c`: `a_question_forgets_the_error_before` |
| A wrong chunk of seconds isn't fetched again | `test_a_server_gives_the_same_answers_as_the_disk` |
| A chunk of seconds that isn't here yet is called wrong | `test_a_server_gives_the_same_answers_as_the_disk` |
| Made-up seconds are kept for the next question | `test_a_server_gives_the_same_answers_as_the_disk` |
| The seconds are fetched one level after the others | `test_a_server_gives_the_same_answers_as_the_disk` |
| Neighbors of a chunk of seconds aren't fetched with it | `test_a_server_gives_the_same_answers_as_the_disk` |
| A very long run is read only to its first part | `test_fault.c`: `long_runs` |
| Long runs have no room | the fault tests under AddressSanitizer |
| A window within the file's first step counts everything | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A cut first step counts as a whole | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A cut last step counts as a whole | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window within one step ends with it | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window from a step's first second on within it counts nothing | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window within one step is counted twice | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The sum of a tile's pixels leaves cut steps out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| All intervals together leave cut steps out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Points of neighbors in one interval are given to the first one | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Rows of a window that cuts a step are given without the seconds | `test_seconds.c`: `windows_to_the_second` |
| A file without seconds leaves what was in the list | `test_seconds.c`: `windows_to_the_second` |
| The last level's runs have no room | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Points at the last level lose their run | `test_seconds.c`: `windows_to_the_second` |
| A stretch longer than the room for it is read | `test_seconds.c`: `wrong_seconds_are_refused` |
| Whether a time is in the window is asked without its second | `test_seconds.c`: `windows_to_the_second` |
| Times are given without their seconds | `test_seconds.c`: `windows_to_the_second` |
| Buckets are written by their numbers | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A bucket that isn't there gets a place | the unit tests under AddressSanitizer |
| A wrong bucket in the temporary file is used | the unit tests under AddressSanitizer |
| Changed seconds in the temporary file aren't noticed | `test_seconds.c`: `the_section_as_the_format_says` |
| Changed buckets in the temporary file aren't noticed | `test_seconds.c`: `the_section_as_the_format_says` |
| A cut temporary file is read as if it were whole | `test_seconds.c`: `the_section_as_the_format_says` |
| A full last chunk is followed by an empty one | the unit tests under AddressSanitizer |
| With little memory the writer never ends | the unit tests, which never end |
| The next go begins one point too early | `test_seconds.c`: `the_section_as_the_format_says` |
| Numbers of more than nine bits lose their highest ones | `test_seconds.c`: `the_section_as_the_format_says` |
| The chunks' checksums aren't mended | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Seconds in a file without times pass | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| A section with seconds in a file without times passes | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| A section with seconds without the flag passes | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| A time step too long for seconds passes | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| The size of the section isn't looked at | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Points of one place come in any order | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| A point before the epoch or after the last step is written | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| A temporary file is a whole stage short | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| Too long a step is taken for a file with seconds | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| A file with seconds and a step of one second has no flag | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| By time, a window's first step counts as a whole | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| By time, a window's last step counts as a whole | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| By time, the second at a window's end counts in each step | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| By time, the seconds before a window's begin are left out in each step | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Runs of two pixels are joined | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Runs that don't touch each other are joined | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| There is no room for a block's runs | the unit tests under AddressSanitizer |
| The runs' room isn't emptied | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A later block's seconds are the first one's | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Within a block all seconds are its first ones | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The buckets' seconds lie in the order of time | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A step's last runs aren't counted | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A file without seconds is asked for them by time | the unit tests under UndefinedBehaviorSanitizer |
| A known section is reported as unknown | `test_fault.c`: `man_compact_seconds` |
| Hidden seconds can't be used again | `test_manifests_of_files_with_seconds` |
| A file without seconds is said to have them | `test_manifests_of_files_with_seconds` |
| A tile's total is counted by whole steps | `test_windows_begin_and_end_at_any_second` |
| Rows of a box outside the window are given | `test_windows_begin_and_end_at_any_second` |
| Rows of a polygon outside the window are given | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| A file that begins in the middle of its first step begins with it | `test_seconds.c`: `windows_to_the_second` |
| A file without seconds shows its first point's second | `test_manifest.c`: `manifest_rollup_answers_for_its_segments` |
| A file ends with the start of its last step | `test_windows_begin_and_end_at_any_second` |
| A file without seconds shows its last point's second | `test_wm.c`: `wm_params_and_filter_respect_quantized_interval_and_partition_additivity` |
| The library doesn't say that times are exact | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| The library's times are the starts of steps | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| The library's list of times has room for buckets only | the unit tests under AddressSanitizer |
| A histogram's edge within a step is moved to its begin | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| The seconds of another edge's step are used | `test_seconds.c`: `many_moments_in_one_go` |
| A row without a second counts from its step's end on | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A second's own points are earlier than it | `test_seconds.c`: `many_moments_in_one_go` |
| The window's first second isn't the histogram's | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| The window's last second isn't the histogram's | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A quantile's second is one too early | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Two quantiles in different steps share the first one's seconds | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Rows are looked up as if every time counted | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A row's second is asked for only with its time | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A manifest's segments answer each by its own rule | `test_manifests_of_files_with_seconds` |
| A segment whose last points lie in a window's first step is left out | `test_manifests_of_files_with_seconds` |
| The rollup answers for a window that cuts a segment's last step | `test_manifests_of_files_with_seconds` |
| Drop --before takes a segment with a point at that time | `test_manifests_of_files_with_seconds` |
| Rows of a segment outside the window are given | `test_manifests_of_files_with_seconds` |
| Rows of a segment's polygon outside the window are given | `test_manifests_of_files_with_seconds` |
| A polygon's rows without a window have none | `test_a_server_gives_the_same_answers_as_the_disk` |
| A merge writes the starts of steps | `test_merged_files_keep_the_seconds` |
| A merge of both kinds of files is made | `test_merged_files_keep_the_seconds` |
| A file with steps of a second counts as one without seconds | `test_merged_files_keep_the_seconds` |
| A merge rounds the first and the last time | `test_a_merge_notices_that_the_first_or_last_second_is_not_true` |
| Files that begin at different seconds can't be merged | `test_merged_files_keep_the_seconds` |
| A merge forgets the seconds | `test_merged_files_keep_the_seconds` |
| A merge doesn't see that a manifest hides seconds | `test_manifests_of_files_with_seconds` |
| A manifest says that its first time is its first step's | `test_manifests_of_files_with_seconds` |
| A manifest's first step begins with its first point | `test_manifests_of_files_with_seconds` |
| Verify doesn't look at a chunk's checksum | `test_verify.c`: `verify_notices_every_flipped_bit_of_the_seconds` |
| Verify passes a second as large as the step | the replay of the fuzzers' files |
| Verify passes numbers behind the last point's | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify passes a wrong first time | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify passes points of one place in the wrong order | `test_verify.c`: `verify_finds_equal_codes_out_of_the_order_of_their_seconds` |
| Verify passes a section of another size | the replay of the fuzzers' files |
| Verify passes seconds without the flag | the replay of the fuzzers' files |
| Zones count a window that begins within a step | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Zones refuse a window that begins after all points | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Zones leave out the first step of a window that begins before the first point | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Zones count a window that ends within a step | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Zones refuse a window that ends after all points | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Zones count the points after a window that ends before the first one | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| A series' first bin begins within a step | `test_zones.c`: `counts_like_a_look_at_every_edge` |
| Build forgets --seconds | `test_windows_begin_and_end_at_any_second` |
| Build takes --seconds for data without times | `test_build_refuses_seconds_that_it_cannot_keep` |
| Build takes --seconds for a .gpt | `test_build_refuses_seconds_that_it_cannot_keep` |
| The data list doesn't say where the first step begins | `test_the_page_shows_data_with_seconds` |
| Zones are asked without the data's first and last time | `test_zones_count_whole_steps` |
| A window on the page ends with its last step's first second | `test_the_page_shows_data_with_seconds` |
| The page's timeline begins with the first point | `test_the_page_shows_data_with_seconds` |
| The page's timeline is a step too long | `test_the_page_shows_data_with_seconds` |
| Python doesn't pass seconds=True on | `test_a_file_can_keep_the_seconds` (Python) |
| Python takes seconds for points without times | `test_a_file_can_keep_the_seconds` (Python) |
| Python's build() doesn't pass seconds=True on | `test_a_file_can_keep_the_seconds` (Python) |
| A count that decides whether rows are read ignores the seconds (a box, piece by piece) | `test_wm.c`: `timed_gpt2_render_area_and_export_match_brute_force_oracle` |
| The same for a node of a box | `test_wm.c`: `timed_gpt2_render_area_and_export_match_brute_force_oracle` |
| The same for a polygon | `test_a_few_seconds_of_a_long_step_can_be_listed` |
| The same for a block of a manifest | `test_manifest.c`: `manifest_answers_do_not_depend_on_where_segments_count_time_from` |
| The same for a node of a manifest | `test_manifest.c`: `manifest_answers_do_not_depend_on_where_segments_count_time_from` |
| The same for a manifest's polygon | `test_a_few_seconds_of_a_long_step_can_be_listed` |
| The writer believes a wrong first or last second | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| Without --time-step, long times can't have seconds | `test_seconds_of_more_than_a_century` |
| A wrong second in the temporary file is used | `test_seconds.c`: `the_section_as_the_format_says` |
| A second just as large as the step passes | `test_seconds.c`: `wrong_seconds_are_refused` |
| The seconds of points in whole steps are read, too | `test_seconds.c`: `whole_steps_need_no_seconds` |
| A file with a slot shows its grid's begin | `test_manifest.c`: `manifest_rollup_is_asked_to_the_second` |
| A question about a second within a step is answered with the step's begin | `test_seconds.c`: `wrong_seconds_are_refused` |
| The rollup answers for a window that cuts a segment's first step | `test_manifest.c`: `manifest_rollup_is_asked_to_the_second` |
| Verify takes numbers of one bit more | `test_verify.c`: `verify_finds_equal_codes_out_of_the_order_of_their_seconds` |
| Verify refuses the longest step | `test_verify.c`: `verify_finds_equal_codes_out_of_the_order_of_their_seconds` |
| Verify looks at the order of one place's points only without the points by time | `test_verify.c`: `verify_finds_equal_codes_out_of_the_order_of_their_seconds` |
| The browser reader's zones don't know that the data have seconds | `conformance.mjs` |
| Times that surely count are looked up second by second | `test_wm.c`: `wm_window_up_to_the_last_bucket_has_one_border` |
| A row has the second of the row before | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A cut window is asked of an index without seconds where no point lies | `test_timeorder.c`: `short_windows_are_read_by_time` |
| Rows of a cut window are given though the index doesn't know the seconds | `test_seconds.c`: `steps_only` |
| The size of the seconds goes around | `test_seconds.c`: `no_size_goes_around` |
| The last chunk with a number of 32 bits is refused | `test_seconds.c`: `no_size_goes_around` |
| Hidden seconds are used by time | `test_timeorder.c`: `short_windows_are_read_by_time` |
| The writer believes a wrong first or last step | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| The writer believes a wrong last step | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| The writer believes a wrong first step | `test_wm.c`: `corrupt_wm_sections_and_bad_headers_are_rejected` |
| A chunk with another number of 1-bits than the header says passes, read with its neighbors | `test_wm.c`: `wm_read_batch_spans_carry_hit_fence_generation_and_corrupt` |
| The same on its way into the cache | `test_wm.c`: `wm_read_batch_spans_carry_hit_fence_generation_and_corrupt` |
| What comes into the cache is counted as held only after the lock | the unit tests under AddressSanitizer |
| A shard without memory for a longer list takes one more | the fault tests under AddressSanitizer |
| A shard without memory for a larger table takes no more | `test_fault.c`: `shards` |
| Verify doesn't look at the gaps of a file without points | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify says nothing of an unknown section in a file without points | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| A link's window is rounded because it names zones | `test_a_links_window_holds_for_all_that_the_page_does` |
| Zones are counted in a window that cuts a step | `test_a_link_to_the_page_keeps_its_window` |
| A box is counted by whole steps | `test_a_links_window_holds_for_all_that_the_page_does` |
| Play shows the link's window as one of its frames | `test_a_links_window_holds_for_all_that_the_page_does` |
| A comparison is made of the link's window and as many steps before it | `test_a_links_window_holds_for_all_that_the_page_does` |
| The link's window comes back when a slider was let go at another place | `test_a_links_window_holds_for_all_that_the_page_does` |
| The link's window comes back within one drag | `test_a_links_window_holds_for_all_that_the_page_does` |
| The link's window becomes a baseline of whole steps | `test_a_links_window_holds_for_all_that_the_page_does` |
| New data round the link's window | `test_a_links_window_holds_for_all_that_the_page_does` |
| New data round the windows that are compared | `test_a_links_window_holds_for_all_that_the_page_does` |
| Two parts of one step aren't compared | `test_a_links_window_holds_for_all_that_the_page_does` |
| A comparison of two parts of one step can't be ended | `test_a_links_window_holds_for_all_that_the_page_does` |
| A window's colors go by its steps | `test_a_links_window_holds_for_all_that_the_page_does` |
| A window's colors count the time before the first point | `test_a_links_window_holds_for_all_that_the_page_does` |
| The reference reader takes seconds in another order | `format_ref.py test` |
| The reference reader passes seconds in a file without times | `format_ref.py test` |
| The reference reader passes a section with seconds in a file without times | `format_ref.py test` |
| The reference reader passes too long a step | `format_ref.py test` |
| The reference reader passes a section of another size, or one without the flag | `format_ref.py test` |
| The reference reader passes a chunk with a wrong checksum | `format_ref.py test` |
| The reference reader passes bits behind a chunk's last number | `format_ref.py test` |
| The reference reader passes another checksum of all chunks | `format_ref.py test` |
| The reference reader passes a number behind the last point's | `format_ref.py test` |
| The reference reader passes a second as large as the step | `format_ref.py test` |
| The reference reader passes another first time | `format_ref.py test` |
| The reference reader passes another last time | `format_ref.py test` |
| The reference reader passes points of one place in the wrong order | `format_ref.py test` |

</details>

## After the push

GitHub's run found three things that ours had not. No answer was wrong. All are repaired in a commit of their own.

| What failed there | Why | Why it hadn't failed here |
|---|---|---|
| Step 45's check. An export without times fetched as many bytes from a web server as the same one with times: 531,077 | A window that begins before a file's first point needs no start. This step had given it one, the first point's time step, and so the time index looked for a border with nothing in front of it. Now the two exports fetch 522,245 and 524,613 bytes, exactly as before this step | It ran here with T-Drive's points. GitHub doesn't have them, and makes up its own |
| `test_remote.py` under GCC's sanitizers. 3 of 60 questions were about zones, and it wanted 4 | The questions are drawn by lot, and the limit was too close. Now there are 150, and it wants 4 of them. In 768 runs with other lots the least were 6 | The test's flights are computed with the platform's own sine, so each platform draws other questions |
| `make tsan` with GCC ran out of its 60 minutes. For step 48 it had needed 38 | This step has 14,000 more reads, writes and allocations that fail in turn, and on GitHub's machine that day all parts were slower: 19 minutes for the unit tests, 22 for the failing calls. `make check` and its two sanitizer runs now do these two side by side, and the limit is 90 minutes | A Mac with 16 processors has time to spare |

`test_seconds.c` had even demanded the start that nobody needs. It now demands that there is none, and `test_timeorder.c` has a case for it: 20,000 points in the middle of a slot, and windows from before the first one. Four mistakes were planted at this place, and each is caught.

After the repair: `make check` and `make sanitize` pass (unit 196, end-to-end 349 and 345, no report), and so do the tests on Linux with both compilers, plain and with sanitizers. Before a push, the checks that GitHub runs are now run here in the same way, in a copy without `data/`: steps 30 to 33, 35 to 38, 40 and 45 pass.

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-49.sh` | `step-49.sh: PASSED` | `step-49.sh: PASSED`. T-Drive: without `--seconds` the bytes of before, with it 5,038,080 more, 4.00 bits a point; 600 boxes and 18 tiles, 501 of them from the middle of a step, have as many points as the raw data, by place, by time and as the program chooses; for 2,000 questions to one file, to 7 days and to 7 days with a rollup the server, the browser reader, Python, NumPy and DuckDB agree (1,844 aren't empty); 1,800 answers from a web server that breaks are the same as gpstiles' own. With `STEP49_LARGE=1`, which takes 28 minutes and needs the raw data, New York and the ships as in the tables above |
| `gpstiles build --seconds -o trips.gpt2 trips.pts`, then `gpstiles info trips.gpt2` | the first and the last time of your data to the second, and `seconds_bytes=…` | T-Drive: `time_min=1201959045`, `time_max=1202492359`, `seconds_bytes=5038080`. And `gpstiles count trips.gpt2 --bbox 116.3,39.8,116.5,40.0 --t0 1201982597 --t1 1201982683`, 87 seconds from the middle of one step to the middle of another, says `points=1557`, as many as one line of `awk` finds in the raw text files. Without `--seconds` it says 1,430 |

**The checks of the older steps** (`tests/validate/step-0a.sh` to `step-48.sh`) ran on this program, with their Docker parts, and step 29's with the long fuzz run on these sources. Every number and picture is right. All of them pass but step 16's, which misses a time limit, and step 25's needed nine tries to meet one. The Mac was never quiet: another program used five of its processors and half of its memory. So step 48's program was asked in turns with this one, and it is just as slow:

| Check | Its limit | This time | Step 48's program | This one, in turns |
|---|---|---|---|---|
| Step 16's: tiles of OpenStreetMap's 2.7 billion points from a file of the first format. It has 21 GB, and they didn't stay in memory | the worst p99 under 100 ms | 2,194 to 3,874 ms in seven tries | 2,692 and 1,930 ms | 1,850 and 1,767 ms |
| Step 25's: 12 tiles in Docker, with nothing of the file in Linux's memory | p50 at most 15 ms | 18.1 to 33.6 ms in seven tries, and 14.6 ms in the ninth. In the second another limit was missed: 1.6 ms for a count instead of 1.2 (p50) | 21.8 ms (median of 8 rounds) | 21.6 ms |

The others with time limits ran one after the other, with nothing else of ours beside them. Those of steps 13, 15, 17, 18, 26, 40, 44, 46 and 47 passed at the first try. Step 28's took two (once a histogram of the whole world took 1.7 ms instead of 1.0, p95), and step 14's took five, until its file had been read into memory right before. Step 27's took 19: until the machine got calmer, a tile of one day took 2.0 to 2.3 ms instead of 2.0 (p50), or an answer "not modified" 0.12 to 0.15 ms instead of 0.1. Step 0a's failed once beside the fuzz run without saying in which test. It says so now, and passed. Step 0b's lets the hooks run the whole suite several times: once the page's frames took 22.6 ms instead of 22.0 while it played (p95), and the second run passed. Left out: New York and the ships in step 41's, and in step 26's and 27's three parts that need Linux itself or the result file of a race in Docker.

## Decisions

- **An option, not the rule.** The seconds make a file a quarter larger (New York's, the ships'), and most maps never ask for a part of a step.
- **A packed list, not more levels of the index.** The roadmap planned the seconds as 9 to 11 further levels. A level more answers "how many of these are in this range" without looking at a point, which pays for thousands of points and more. Here only the points of two steps are looked at, and of these only the ones in the box: for 600 boxes of New York at most 41,205 a step, for the ships' at most 8,460. Reading their seconds takes less than walking through 11 levels, and the list is an eighth smaller. Both outside opinions that were asked, with these numbers, said the same.
- **Not sorted like the file.** In the order of the file the seconds of one step would be spread over all of it. In the order of the index's last level they lie together.
- **No rounding where the answer can't be exact.** Tables of zones know time steps only. For data with the seconds, a window that cuts a step is refused there, with a message that says how to ask.
- **The page's handles still move from step to step.** But a link's window is counted and shown to the second, until a handle or a button changes it. With zones on the map it is widened to whole steps, because their tables know no others.
- **The newer index and cache came from step 50.** With the seconds, three of the four Ubuntu builds had less room under 512 KiB than the plan asks for. Step 50 had already rewritten the index's counting loops, its writer and the cache's bookkeeping, with tests of their own: less code, and most of it faster. They came along here; the limit stayed as it was. On the whole the program is as fast as step 48's or faster: twelve kinds of question take 3 % fewer processor cycles (geometric mean, measured twice: 0.966 and 0.972 of step 48's), from 0.74 for a map tile of one hour to 1.06 for an export with times. Seven commands (`import`, three builds, `merge`, `verify`, `count`) take 15 % fewer, from 0.71 for building T-Drive's file to 1.04 for counting a box.

## Not verified

- **The long fuzz run** was on the sources before the last repair ("After the push"), which changed five lines of `src/wm.c` and `src/gpt2.c`. Step 50's run will cover them.
- **Times are from one Mac**, with the files in memory and with other programs running. Cold disks and a machine of its own come with the bare-metal step.
- **One older time limit**, step 16's, isn't met on this busy machine, with this program or with step 48's. Whether a quiet one meets it has to be measured there.
- **The large files are checked here, not by CI:** it has neither the raw data nor the room for 20 GB.
- **WebKit and Firefox** were tried by hand, in Playwright's builds: a link with a window inside one time step, its count, and a move of a handle. The page's tests run in Chrome.
- **The independent reader** checks the seconds of files with up to 100,000 points only.

## Next

Step 50: columns: categories and measures beside each point (sum, average, smallest, largest).

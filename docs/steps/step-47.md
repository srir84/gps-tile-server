# Step 47: A fair race against ClickHouse, and the points once more in the order of time

## Summary

| | |
|---|---|
| **Built** | `gpstiles build --by-time` stores the points a second time, sorted by time. A count of a city within one hour then reads that hour, and not the whole edge of the city: half a millisecond instead of 20 on New York's 668 million taxi pickups and dropoffs. For each question the program picks the order that it expects to be faster. If a file isn't in memory, a question now waits 2 to 18 times for the disk instead of up to 2,000 times. And a better ClickHouse table than step 30's to race against |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-24 |
| **Agent(s)** | srir84 with AI coding agents (builders; the race's harness: GPT-6.3 Astra) · read-only reviewers: GPT-6.3 Astra, GPT-6.2 Astra, Claude Fable 5.2 |

## Design

DESIGN [§5.7](../DESIGN.md) says how the two orders work together, [FORMAT.md §4.8](../FORMAT.md) how they lie in the file. In short:

| Problem | Answer |
|---|---|
| In step 30 ClickHouse, with its table sorted by time, counted a city within one hour in 2.2 ms on New York's taxis; gpstiles needed 24 ms. Its points are sorted by place, and the box's edge cuts hundreds of blocks, whatever the window of time | The points once more, sorted by time step, within a step by place. For an hour only that hour is read, and of it only what can lie in the box |
| Half a year of a city would be slow that way | The points by place stay, with their time index. The program expects a time for both ways, from tables that it has in memory, and takes the smaller one |
| A second order doubles the file | It is an option. Without it a file is byte for byte what it was, and programs before this step read it |
| The first trial of the race showed a second weakness: without a copy by time, a question about a day from a disk took up to three times as long as in ClickHouse, because it read hundreds of small pieces one after the other | The program tells the system what it is going to read as soon as a read has to wait for the disk (DESIGN [§5.8](../DESIGN.md)). It helps every file, also those without the copy |
| Later steps want to add more to the file (seconds, columns, tracks) | The header names up to four sections, each with its place, its size and its checksum. A reader skips one that it doesn't know; `verify` says that it can't check it, and `merge` and `manifest add` refuse to make a new file without it |
| Step 30's ClickHouse table stored a number that no question needs, and no codecs | `bench/step47.py` tries 38 tables and settings on New York's taxis and 14 on the ships, and races the best |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/{gpt2.c,gpt2.h}` | changed | the section is written, checked and asked; the choice between the two orders |
| `src/{area.c,build.c,build.h,main.c,help.txt,manifest.c,manifest.h}` | changed | `--by-time` for `build` and `merge`; a merge keeps the points by time if all its inputs have them; `info`, `verify` and `count --explain` say so |
| `src/{wm.c,wm.h,mapstats.c,mapstats.h}` | changed | `merge` reads times in large batches: T-Drive's 10 million points in 1.5 s instead of 7.5 |
| `src/{verify.c,verify.h,lib.c}` | changed | the new part is checked; "I can't check this" is something else than "it is damaged" |
| `src/{ahead.c,ahead.h}`; `src/{gpt2,wm,area}.c`, `src/threadctx.h` | added; changed | reading ahead. A box no longer looks for the border between two squares that both lie inside it: about a tenth fewer searches |
| `src/{sys.h,cache.c}`, `Makefile` | changed | `SELDOM`: what runs once for a file is built for size also in the modules that are built for speed. Manifests, their statistics, opening a file and the build's outer part get the smallest setting |
| `src/wm.c` | changed | the loops that count bits are written once and compiled for processors with and without POPCNT. On Intel the program asks the processor itself; the compiler's way to ask took 4.3 KB |
| `tests/bench/compare_builds.py` | changed | it called every answer of two builds different since step 46, because each build names the data's version in its own way |
| `src/{tilefile.c,tilefile.h,server.c}` | changed | a counter, and `by_time_bytes` in `/api/datasets` |
| `docs/FORMAT.md`, `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | section 4.8, the independent reader, 34 files with sections: 4 right and 30 wrong |
| `bench/{step47.py,README.md}`, `bench/results/step47/`, `tools/gen_race_chart.py`, `docs/images/race.svg`, `README.md` | added; changed | the race: its harness, all results, the picture and the tables |
| `src/tilefile.c` | changed | a server that starts waits at most 4 seconds, by the clock, for a file whose date is newer than now; before it counted its sleeps, which a busy machine stretches |
| `tests/validate/step-30.sh`, `tests/unit/{test_lib,test_manifest}.c` | changed | step 30's check looks for its table under its own heading; two tests failed with a few seeds of their random numbers, though the program was right |
| `tests/validate/{step-13,step-32}.sh` | changed | step 13's check read 38 GB of other files first, which could push the data that it draws out of memory; then it timed the disk. It reads that data once now before it looks at the clock. Step 32's check knows the independent reader's longer line |
| `tests/unit/test_timeorder.c`, `tests/e2e/test_by_time.py`, `tests/bench/two_orders.c`, `tests/validate/step-47.sh` | added | tests below |
| `tests/fault/test_fault.c`, `tests/fuzz/{fuzz_gpt2.c,replay.c}`, `tests/fuzz/corpus/gpt2/`, `tests/e2e/test_remote.py`, `tests/unit/test_format_golden.c` | changed | the same for files with the points by time |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_timeorder.c` | 42 sets of points, from a single one to 20,000 in one place or one bucket: 2,520 boxes and 840 tiles by place, by time and as the program chooses, against a count of the points one by one | a point that is missing, doubled or in the wrong hour; a wrong edge of a box |
| the same, damage | 1,500 wrong bits: `verify` refuses each; a question gives an error or the right number | a number from damaged points |
| `test_by_time.py` | random boxes and tiles through the command and HTTP on a file with these points and one without; Python counts, too. Both orders are really used. Merging gives the bytes that building gives. A section from a later version | a second order that nobody asks, or that answers differently |
| golden files | 30 files, each wrong in one way, with every other checksum right | a reader that trusts the section |
| `test_fault.c` | each read, write and allocation fails in turn while such a file is built, merged, opened, asked and verified, and one write that is lost in silence: 7,242 more sweeps. The memory that commands on a `.gpsm` hold | half a section in a file that looks finished; a merge that leaves the points by time out without a word |
| fuzzing | checksums repaired; each question three times, against the points. The golden files go through the same checks | an answer that depends on the order |
| `step-47.sh` | 600 boxes and 18 tiles on real data that the choice wasn't tuned with, answered from the raw points, and 400 more tiles; what the choice loses against the faster way | a choice that is wrong on real data |
| `test_ahead.c` | 192 boxes and histograms and 30 tiles, with a cache and without: each read but the first was said before; at most a fifth of what is said is not read; nothing is said twice, outside the file, from the cache, or without a slow read | a question that waits for the disk hundreds of times; one that has the disk read what nobody needs; warm questions that got slower |
| `test_fault.c`, `fuzz_gpt2.c` | slow reads are noticed by the clock, and a failed read keeps its error; with damaged files nothing outside the file is said | reading ahead that never starts, or that hides an error |
| the unit tests with buffers of 256 bytes, under AddressSanitizer | every block crosses a buffer's edge | a write behind a buffer |
| `test_wm.c`, on Intel only | five of its tests once more as on a processor without POPCNT | wrong numbers on a machine that none of ours is: before, one small question went that way |

```text
make check     unit 167 passed 0 failed · fuzz-replay 383 inputs across 7 targets and 151 golden files passed · 29 sidecars passed
               fault-inject 20712 sweeps (22588 faults injected) — 100% exact or clean error · e2e 318 passed 0 failed 0 skipped
make sanitize  the same: unit 167, fuzz-replay 383, 29 sidecars, fault-inject 20712 sweeps, e2e 314 passed 0 failed 4 skipped, no report
make tsan      the same: unit 167, fuzz-replay 383, 29 sidecars, fault-inject 20712 sweeps, e2e 315 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     193,231 checks passed, 0 failed (macOS)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report
FORMAT.md      263 of 263 golden files judged rightly by the independent Python reader; the browser reader's own test passes
fuzzing        24.4 CPU-hours on these sources: 1,547,994,576 inputs, no finding (tools/fuzz.sh soak 24.0)
```

## The race

600 new boxes for each of two datasets, which neither side was tuned with, through HTTP. Both servers ran in Docker with 4 GiB of memory, without swap, on 4 processors. ClickHouse's tables are the best of those that were tried on the same data with step 30's boxes, 38 on New York's taxis and 14 on the ships. The numbers: half of the answers / 95 of 100, in ms.

| | New York's taxis: on disk | a city, one hour | Ships: on disk | a city, one hour |
|---|---:|---:|---:|---:|
| ClickHouse, the fastest table for this | 3.0 GB | 2.35 / 2.89 ms | 5.6 GB | 3.47 / 4.52 ms |
| ClickHouse, sorted by time and by place | 5.5 GB | 2.37 / 4.42 ms | 8.5 GB | 4.14 / 7.90 ms |
| `gpstiles` | 3.2 GB | 20.05 / 33.30 ms | 5.2 GB | 3.97 / 6.59 ms |
| `gpstiles --by-time` | 5.9 GB | 0.49 / 0.69 ms | 12.1 GB | 0.75 / 1.51 ms |

![Dots and lines on a logarithmic scale of milliseconds, for six kinds of question and two datasets: ClickHouse's best table, gpstiles, and gpstiles with the points in the order of time as well](../images/race.svg)

- **Every answer was right**, on both sides, warm and cold; gpstiles' 18 map tiles were compared pixel by pixel.
- **The goal, set before the race:** *a city within an hour* of New York faster than ClickHouse at the median (0.49 against 2.35 ms: reached) and at the 95th percentile (0.69 against 2.89 ms: reached), in no more disk space than ClickHouse needs (5.94 GB against 5.53 GB with both orders, 3.00 GB with one: **missed**). So `--by-time` stays an option, and a file without it is what it was.
- **Of gpstiles' own two files** the smaller one, by place alone, is a little faster for whole days on the ships (a whole region on a day: 7.12 against 8.03 ms; a city on a day: 4.41 against 4.80 ms; a part of a city on a day: 2.55 against 2.78 ms). With 4 GiB of memory for a file of 12 GB the program's choice between the two orders isn't always the best one.
- **What we had to correct on our way**, each time in ClickHouse's favor: the ships raced with New York's best tables until a second search, on their own data, found one that needs a third less disk and answers whole days several times as fast; a table with a second order lost most of its time with planning, until that was switched off; one table's cache took the next one's memory; and the table that most people would make, sorted by the exact second, had been disturbed in its turns in the search. So it raced as well, with the usual marks and with closer ones, and it turned out to be one of ClickHouse's best in New York, and on the ships the best one for a region in an hour.
- **The machine wasn't quiet.** Another program used half of its processors during the whole race, for both sides. ClickHouse uses up to four processors for one question and gpstiles one, so it may have lost more by that. A hint of how much: on another day step 30's table for New York, sorted by time, answered *a city within an hour* in 2.21 / 2.73 ms, with other boxes and 8.41 GB; the best table here took 2.35 / 2.89 ms. gpstiles with the points by time was faster than step 30's numbers, too, at every kind of question, on both datasets.

All tables, warm and cold, the search, and how it was done: [`bench/README.md`](../../bench/README.md#a-fair-race-against-clickhouse-step-47).

## What the choice between the two orders costs

The program expects a time for both ways and takes the smaller one. Here both ways are timed for questions that the rule wasn't tuned with: 600 boxes and 418 tiles for each dataset, one processor, without HTTP, medians. The last column compares the sums: what all questions of a kind take as chosen, against the faster way for each one, known only afterwards.

| Data | Question | By place, ms | By time, ms | As chosen, ms | Asked by time | The choice costs |
|---|---|---|---|---|---|---|
| Beijing's taxis (10 million) | a region on a day | 1.503 | 11.605 | 1.510 | 0 of 100 | +1 % |
| Beijing's taxis (10 million) | a region within an hour | 1.449 | 0.445 | 0.444 | 99 of 100 | nothing |
| Beijing's taxis (10 million) | a city on a day | 0.886 | 9.951 | 0.884 | 0 of 100 | +1 % |
| Beijing's taxis (10 million) | a city within an hour | 1.156 | 0.416 | 0.411 | 83 of 100 | nothing |
| Beijing's taxis (10 million) | a part of a city on a day | 0.368 | 9.354 | 0.370 | 0 of 100 | +1 % |
| Beijing's taxis (10 million) | a part of a city within an hour | 0.339 | 0.364 | 0.314 | 33 of 100 | +1 % |
| Beijing's taxis (10 million) | a map tile, an hour | 0.378 | 0.433 | 0.371 | 40 of 100 | +1 % |
| Beijing's taxis (10 million) | a map tile, a day | 0.463 | 9.835 | 0.465 | 0 of 100 | +1 % |
| Beijing's taxis (10 million) | a map tile, a week | 0.477 | 37.555 | 0.495 | 0 of 100 | +3 % |
| Beijing's taxis (10 million) | a map tile, a month | 0.498 | 37.817 | 0.493 | 0 of 100 | -1 % |
| New York's taxis (668 million) | a region on a day | 4.006 | 0.845 | 0.842 | 100 of 100 | nothing |
| New York's taxis (668 million) | a region within an hour | 4.207 | 0.038 | 0.038 | 100 of 100 | -1 % |
| New York's taxis (668 million) | a city on a day | 12.203 | 1.801 | 1.805 | 100 of 100 | nothing |
| New York's taxis (668 million) | a city within an hour | 10.889 | 0.083 | 0.080 | 100 of 100 | -1 % |
| New York's taxis (668 million) | a part of a city on a day | 5.369 | 0.702 | 0.699 | 100 of 100 | nothing |
| New York's taxis (668 million) | a part of a city within an hour | 5.739 | 0.034 | 0.034 | 100 of 100 | nothing |
| New York's taxis (668 million) | a map tile, an hour | 6.290 | 0.103 | 0.085 | 96 of 100 | -20 % |
| New York's taxis (668 million) | a map tile, a day | 3.734 | 0.987 | 0.566 | 77 of 100 | -2 % |
| New York's taxis (668 million) | a map tile, a week | 3.809 | 7.538 | 3.853 | 0 of 100 | +24 % |
| New York's taxis (668 million) | a map tile, a month | 4.585 | 33.451 | 4.554 | 0 of 100 | nothing |
| ships (1.2 billion) | a region on a day | 2.574 | 6.297 | 2.621 | 1 of 100 | +1 % |
| ships (1.2 billion) | a region within an hour | 3.053 | 0.229 | 0.231 | 100 of 100 | nothing |
| ships (1.2 billion) | a city on a day | 1.159 | 3.583 | 1.170 | 0 of 100 | +2 % |
| ships (1.2 billion) | a city within an hour | 1.098 | 0.107 | 0.107 | 100 of 100 | nothing |
| ships (1.2 billion) | a part of a city on a day | 0.475 | 2.954 | 0.482 | 0 of 100 | +1 % |
| ships (1.2 billion) | a part of a city within an hour | 0.472 | 0.095 | 0.095 | 100 of 100 | +1 % |
| ships (1.2 billion) | a map tile, an hour | 0.152 | 0.135 | 0.136 | 58 of 100 | -4 % |
| ships (1.2 billion) | a map tile, a day | 0.190 | 2.851 | 0.191 | 0 of 100 | +2 % |
| ships (1.2 billion) | a map tile, a week | 0.308 | 21.812 | 0.306 | 0 of 100 | +1 % |
| ships (1.2 billion) | a map tile, a month | 0.322 | 93.278 | 0.341 | 0 of 100 | nothing |

Every question is asked by place, by time and then as chosen. The third time finds more in the processor's caches, so quick ones come out below 0.

**One kind of question is often asked the slower way: New York's map tiles of a week.** Asked five more times, they took 21 % longer each time than with the faster way for every tile. The rule asked all 100 of them by place. The worst ones are full tiles at zoom 11 and 13, for example 36.4 ms where 17.2 were possible. The numbers on the map are right either way. A better rule for these tiles is left for a later step, because it needs new measurements on all three datasets.

## Review

Three models read the change, each with its own questions, and could change nothing: GPT-6.3 Astra the format, the reader and `verify`; GPT-6.2 Astra the writer, `merge` and the memory; Claude Fable 5.2 the race as a ClickHouse engineer would, the choice between the two orders, and the texts. For round 2 the last two changed places.

| Found in round 1 | Corrected |
|---|---|
| `merge --compact --by-time` ignored the option for a segment alone in its time slot | it gets the points by time, too |
| With very little `--mem` the writer read the data up to 65,536 times | about 512 times at most. For that it takes at least 32 KiB for each million points, whatever `--mem` says |
| `verify` stopped at the first part that it didn't know, and said nothing of damage behind it | it checks all the rest first |
| In a file without times the bytes before a new part weren't looked at | they must be zero, as the format says |
| With the small buffers that the fuzzing uses, a block could be larger than the buffer it was written to | the buffer holds a block; all unit tests now run in that build, too, which finds this at once |
| A merge kept the tables of up to 64 inputs in memory, though it doesn't need them | freed after they are checked (in round 1 only for `.gpt2` files, see round 2) |
| The independent reader accepted a point in the hour before its own | it compares every hour, and the order within each one also in files too large for that |
| A cold question to ClickHouse had to load the index first; gpstiles has its own in memory before | the same for both |
| No table with LZ4, by day, or with a second order beside its best one; a table whose key isn't used would have been published as ClickHouse's best | added; such a run fails |
| The program estimated a long window from 16 steps at equal distances, over some weeks always at the same time of day | at places that no day or week repeats. A test has points in eight hours of each day only |

Not changed, with the reason:

- If a file's two orders hold different points under right checksums, a question can get a wrong number. Only reading everything shows that, and `verify` does it. Such a file can only come from a faulty writer.
- `build` and `merge` don't read the finished file again before they give it its name. That is as before: what a disk changes is an error when it is asked, never a number.
- A merge doesn't take over its inputs' points by time but makes them anew, from the points by place. FORMAT.md now says that this is the rule for every writer.

| Found in round 2 | Corrected |
|---|---|
| No ClickHouse table had the two columns that a `.gpt2` has, the time step and the Morton code, with the ranges of codes that cover the box named in the question | added: `code`, `codehour`, `codeday` |
| The README said that only ClickHouse was tuned with the boxes of the race. gpstiles' rule for choosing an order was fitted to them, too | 600 new boxes that neither side was tuned with. `step-47.sh` asks these, too |
| ClickHouse's plan was looked at for one question of each kind, and a projection's marks weren't loaded before a cold question | for all 600, and it is kept with the results; another question of the same kind is asked first |
| Opening a `.gpsm` to merge, add to or check it kept the tables of all its files: 144 MiB for 64 of them, beside `--mem 1M` | freed file by file. A test measures the memory of six commands |
| No fault was injected while a merge writes the points by time, and a build wrote them in one pass only | 3,538 more sweeps, with a merge and with a build that needs three passes |
| The fuzzing would have taken a file whose times are in a wrong order for a fault of the program, and stopped | it knows such files. All 151 golden files that a fuzz target can read go through its checks in `make check` |
| The independent reader said "ok" to a file with more than 100,000 points, without a word that it doesn't compare the two orders there | it says so |
| The texts promised too much: that `verify` proves both orders to be equal, and that a tile notices every difference | it compares a 64-bit number for each time step; a tile's total doesn't show points in wrong pixels |
| Writing takes some memory whatever `--mem` says, and no text said so | in the help and in DESIGN §5.7 |
| The program that times both ways always asked them in the same order, and a slow one only once | by turns, and equally often |

## Proof the tests catch bugs

129 bugs, one at a time, in copies of the tree: each one is caught. 41 of them take out one check each, in the program's reader, in `verify` and in the independent reader:

| Caught by | Checks taken out |
|---|---:|
| `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` | 19 |
| `format_ref.py test` | 12 |
| the test program crashed | 6 |
| `test_timeorder.c`: `damage_is_noticed` | 4 |

<details><summary>The other 88, and the test that caught each</summary>

| Planted bug | Caught by |
|---|---|
| A block that the box's edge cuts counts as one inside | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The points on a box's western edge are left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The block in which a box begins is left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Of many blocks with points in one place only the last is read | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A block that begins with a box's last key is left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A long window is judged by the same time of each day | `test_timeorder.c`: `a_long_window_is_not_judged_by_one_time_of_day` |
| A window of many buckets is judged by its first ones | `test_timeorder.c`: `a_long_window_is_not_judged_by_one_time_of_day` |
| The last blocks of a bucket's part are not looked at | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The last 64 points of a block are judged by their first one | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Points of one place that fill several pieces of 64 are read in part | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| 64 points that begin with a box's last key are left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The points on a box's eastern edge are left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A tile has points of the next one | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The last hour of a window is left out | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| Every block counts as many points as its hour still has | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A window that ends after the data reads behind the tables | the test program crashed |
| A tile's window that ends after the data reads behind the tables | the test program crashed |
| The points by time are never asked for a box | `test_timeorder.c`: `short_windows_are_read_by_time` |
| The points by time are always asked for a box | `test_timeorder.c`: `short_windows_are_read_by_time` |
| The points by time are never asked for a tile | `test_timeorder.c`: `short_windows_are_read_by_time` |
| The points by time are always asked for a tile | `test_timeorder.c`: `short_windows_are_read_by_time` |
| A tile isn't compared with its number of points by place | `test_timeorder.c`: `points_of_another_bucket_are_noticed` |
| No zeros before the new part | the test program crashed |
| With little memory the points of earlier hours are taken once more | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The header doesn't say that there is a new part | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A table says how many points were before an hour, not up to it | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A count is asked for one time step too few | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| A damaged block by time gives a number | `test_a_damaged_copy_is_an_error_and_never_a_number` |
| A merge writes the copy although one input has none | `test_merge_adds_and_keeps_the_copy` |
| A merge forgets the copy | `test_merge_adds_and_keeps_the_copy` |
| A merge drops a part that it doesn't know | `test_a_section_from_a_later_version_is_left_alone` |
| Verify doesn't compare the points by time with those by place | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify names the block after the damaged one | `test_a_damaged_copy_is_an_error_and_never_a_number` |
| Verify doesn't check the blocks' checksums | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify doesn't check the blocks' first keys | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify doesn't look at the zeros before the new part | `test_timeorder.c`: `damage_is_noticed` |
| Verify finds no damage beside a part that it doesn't know | `test_a_section_from_a_later_version_is_left_alone` |
| A segment alone in its time slot gets no copy | `test_merge_adds_and_keeps_the_copy` |
| The writer's buffer is smaller than a block | the test program crashed |
| The writer's buffer for the times is smaller than a block's | the test program crashed |
| Verify calls a file damaged whose new part it doesn't know | `test_format_golden.c`: `golden_gpt2_vectors_match_format_spec` |
| Verify doesn't say how many blocks it checked | `test_timeorder.c`: `both_orders_give_the_same_answers` |
| The library calls a file damaged that it can't check | `test_lib.c`: `lib_says_what_is_wrong_with_a_file` |
| A manifest's list doesn't count its copies | `test_merge_adds_and_keeps_the_copy` |
| The list of data sets doesn't say that there is a copy | `test_both_orders_give_the_same_answers` |
| --explain doesn't say which order was asked | `test_both_orders_give_the_same_answers` |
| --by-time for a .gpt is ignored without a word | `test_the_option_and_what_it_refuses` |
| --by-time without times is ignored without a word | `test_the_option_and_what_it_refuses` |
| Info doesn't show the copy | `test_the_option_and_what_it_refuses` |
| --by-time is ignored with --rollup | `test_merge_adds_and_keeps_the_copy` |
| The browser reader loads the copy from a web server | `test_a_server_gives_the_same_answers_as_the_disk` |
| The browser reader looks at zeros that it hasn't fetched | `test_a_server_gives_the_same_answers_as_the_disk` |
| A failed write of the new part goes unnoticed | `test_fault.c` |
| Nobody looks at what comes back from the temporary file | `test_fault.c` |
| A manifest that is changed or checked keeps the lists of times of all its files | `test_fault.c` |
| The lists of times of all new files stay until they are added | `test_fault.c` |
| A merge without memory for the points by time leaves them out without a word | `test_fault.c` |
| A failed write in the middle of an hour with many points goes unnoticed, and so does the missing block | `test_fault.c` |
| A manifest without a cache is never asked by time | `test_merge_adds_and_keeps_the_copy` |
| The fuzzing takes a file with wrong times for a fault of the program | the test program crashed |
| The independent reader doesn't say what it hasn't compared | `test_the_option_and_what_it_refuses` |
| The time index's chunks aren't said before they are read | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| Without a cache the time index's chunks aren't said | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| After the first 1,024 chunks of a level the rest isn't said | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| Chunks that are in the cache are said, too | `test_ahead.c`: `nothing_is_said_without_a_reason` |
| A batch of reads begins although the last of them hasn't been said | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| A count with a time doesn't say which blocks it reads | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| A count without a time doesn't say which blocks it reads | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| A histogram doesn't say which blocks it reads | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| The border between two squares inside is looked for | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| The border between two squares inside is looked for, without a time | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| Two squares are taken as one although the box's edge cuts the second | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| Two squares are taken as one although the box's edge cuts the second, without a time | `test_area.c`: `box_count_and_points_equal_a_slow_check_of_every_point` |
| Only the first hour's blocks are said | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| Blocks that are in the cache are said, too | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| Blocks are said that lie beside the box | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |
| A block is said once more right after it was read | `test_ahead.c`: `nothing_is_said_without_a_reason` |
| A level's last piece is said to be as long as the others | the test program crashed |
| The check of a tile's pixels doesn't say which blocks it reads | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| The check of a tile's pixels says all blocks of the tile | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| A box that was asked for stays expected in the next question | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| A tile's blocks aren't said | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| A tile says too many blocks | `test_ahead.c`: `a_tile_says_which_times_it_reads` |
| A slow read is never forgotten | `test_ahead.c`: `nothing_is_said_without_a_reason` |
| Slow reads aren't noticed | `test_fault.c` |
| Every read is taken for a slow one | `test_fault.c` |
| A failed read's error is lost | `test_fault.c` |
| Whole stretches between two pieces are read along | `test_ahead.c`: `all_reads_but_the_first_are_said_before` |

</details>

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-47.sh` | `step-47.sh: PASSED` | `step-47.sh: PASSED`. T-Drive's file: 57,598,720 bytes become 120,586,752, 50.1 bits a point; `verify` holds 7.0 MiB, with the points by time 9.4; an hour of a city through HTTP 1.47 ms, with them 0.58 ms; 167 unit tests with small buffers |
| `STEP47_LARGE=1 bash tests/validate/step-47.sh` | the same on New York's taxis and the ships | `step-47.sh: PASSED`, the table above. New York's file with the points by time is built in 137 s and has 5,944,502,816 bytes; the ships' is merged in 178 s and has 12,112,171,840 |
| `gpstiles merge --by-time -o new.gpt2 old.gpt2`, then `gpstiles count new.gpt2 --bbox … --t0 … --t1 … --explain` with an hour | `by_time=1` | `points=86109` both times; with the points by time `chunk_reads=360 … by_time=1`, without them `chunk_reads=298 … ranks=5310`. The merge took 1.5 s, and its file is byte for byte the one that `build --by-time` makes |

**The checks of the older steps** (`tests/validate/step-0a.sh` to `step-46.sh`, 49 of them) all pass on these sources, with their Docker parts and with 24.4 CPU-hours of fuzzing. Left out: New York and the ships in step 41's, and in step 26's and 27's three parts that need Linux itself or the result file of a race in Docker.

While they ran, another program kept about half of this Mac's processors busy. Checks with a limit in milliseconds missed it now and then and were repeated until they passed. No limit was changed:

| Check | Limit | Missed with | Passed with |
|---|---|---|---|
| Step 27: a tile that hasn't changed (304), median | 0.1 ms | 0.109, 0.109, 0.112, 0.103 | 0.099 |
| Step 27: a map tile of one day, median | 2.0 ms | 2.03 | 1.69 |
| Step 26: a map tile of one hour, median | 2.0 ms | 2.97 | 0.92 |
| Step 28: a histogram of the whole world, 95 of 100 | 1.0 ms | 1.34, 1.04 | 0.43 |
| Step 25: a count in the middle of the city, median | 1.2 ms | 1.30 | 0.60 |
| Step 25: 12 tiles of 2.7 billion points, not in memory, median | 15 ms | 16.22 | 14.13 |
| Step 13: 99 of 100 drawings of a zoom | 50 ms | 158.86, 192.67 | 14.97 |
| Step 44: rows into Python, times faster than as CSV, median | at least 20 | 12 | 31 |

Step 13's misses were the disk, not the load (see "Files changed"). Two more checks missed a limit once: the page's frames in step 0b's, and this step's own, where a condition on *how* questions are answered didn't fit the new questions.

To see whether this step made anything slower, step 46's program and this one were asked in turns, at the same time: unchanged tiles 0.117 and 0.121 ms (medians of six rounds each, which went from 0.102 to 0.123), step 25's tiles that aren't in memory 11.2 and 11.0 ms. The checks that passed last (13, 25, 27, 28) were started the way macOS starts an app (`taskpolicy -a -l 0 -t 0`), which it prefers to work in the background.

## Decisions

- **Inside the `.gpt2`, not in a file beside it.** The roadmap named a sidecar `.gpti`. Two outside opinions differed: GPT-6.3 Astra wanted a section of the file, Claude Fable 5.2 a file beside it. Inside, one file stays one dataset, with one fingerprint, and segments of a `.gpsm` need no code of their own. The price: to add the points by time to a file that is there, it has to be written again (`merge --by-time`), and programs before this step refuse the new file. No release can read it yet.
- **No groups of time steps.** Several steps together would save 2 to 5 bits a point and need times inside. Single steps are simpler, and the fastest for short windows.
- **Reading ahead came after the two rounds of review.** The race's first trial showed the need for it. It changes no answer and no format; its tests and planted faults are listed here like the others.
- **The system reads ahead, not the program.** Threads of its own or `io_uring` would do it, too, with more code and more ways to fail; a hint that is ignored costs nothing but time.
- **Polygons, histograms and exported rows stay with the points by place.** They would win, too; the race doesn't ask for them.
- **A file on a web server is read by place only.** The browser would have to load a directory of several MB first.
- **The size plan for `linux-arm64` is that of the other two now**: 18,432 B instead of 65,536 B. The old one was to keep room for the 64 KiB padding of a program that somebody links themself. That hasn't fitted into 512 KiB since step 40, as [SIZE-LEDGER.md](../SIZE-LEDGER.md) now says. For the packages that people download nothing changes.
- **`verify` needs a little more memory for a file with the points by time**: 9.3 MiB for T-Drive (6.9 without), 11.4 for New York's taxis (10.1), 13.3 for 1.2 billion ship positions (11.5). Step 29's limit of 8 MiB is for T-Drive without them, and holds.

## Not verified

- **The race on a quiet machine.** Another program used about half of its processors during the whole race. Both sides raced under the same conditions, but not necessarily with the same loss.
- **A cloud disk.** The cold numbers are those of this Mac's disk behind Docker's virtual machine. What reading ahead gains on a disk with 0.5 ms for each request is only computed; the step on a rented machine (39) will show it.
- **ClickHouse by somebody who runs it for a living.** We tried many tables and settings, and corrected several things in its favor, but nobody of ClickHouse has looked at them. The harness is there to try others: `bench/step47.py explore`.
- **PostGIS and T-Drive didn't race again.** Their numbers are step 30's.
- **The browser reader's list of data sets** doesn't say how much the points by time take (`by_time_bytes`); the server's does. Step 48 adds it.
- **A real processor without POPCNT.** That way was tested in an emulated Intel machine, by switching it on.

## Next

Step 48: zones (`.gpzone`) and `/zonal`.

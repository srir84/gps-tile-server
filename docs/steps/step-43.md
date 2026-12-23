# Step 43: libgpstiles

## Summary

| | |
|---|---|
| **Built** | The reader as a C library: 17 functions, one header. A program asks a `.gpt2` or `.gpsm` file directly, without a server, HTTP or CSV in between: counts, histograms between any times, exact quantiles of time, map tiles, and rows for as many threads as it likes |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-22 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

Until now every other program had to start `gpstiles serve` and read JSON or CSV. The next steps (Python in one process, DuckDB) and everybody else's programs need the engine itself. [`include/gpstiles.h`](../../include/gpstiles.h) is the whole interface and its manual.

| What a host program fears | What the library does |
|---|---|
| Threads, signal handlers, exit handlers or output it didn't ask for | None. A test reads which system functions the library imports |
| A crash when a plug-in is unloaded | Nothing stays in the host's threads: each call borrows a context from the dataset and gives it back. Loaded, used and unloaded 1,000 times while the threads that used it live on |
| A small stack | 128 KiB are enough, tested with such a thread |
| Memory that grows with the data | The cache has the size the host says, and several datasets can share one. A scan remembers 16 bytes for each block of 4,096 points and for each run of points that the edges of a place cut out: 5 MB for 1.2 billion points |
| A new version that breaks old programs | Each struct that can grow begins with its size. What a library doesn't know, it refuses; it never ignores it |
| Its symbols collide with ours | Only `gpstiles_*` is visible, in the static library too |

- **Rows for many threads.** A scan is a plan: the blocks that have rows, already without those that have none in the time window. Each thread has a handle and takes the next piece. Every row comes exactly once, with its number in the dataset: always the same, so that sorting by it gives the order of the file. If one thread meets a damaged block, all of them end with that error, so nobody takes half an answer for a whole one.
- **Exact quantiles of time, new.** The time index stores the times bit by bit. Going down it once finds the row with a given rank: "half of the ships had passed by 14:35". That needs no new bytes in the file. The definition is SQL's `percentile_disc`, DuckDB's `quantile_disc`: the first time that at least a share `q` of the points has reached.
- **Histograms between any times**: calendar months, shifts, 4,096 uneven bins. The same walk down the index answers all edges together, in a limited amount of memory.
- **The server's limits, adjustable.** A polygon question that the server refuses with `422` can be asked with `effort` up to 1,000 times higher: a program at home may wait for it.

**Speed**, warm, the slower of two runs on the developer's Mac (M3 Max), which was busy with other programs (load average 30 to 40):

| | T-Drive: 1.5 of 10 million points in the box | NYC taxis: 120 of 668 million | Ships: 36 of 1,216 million |
|---|---:|---:|---:|
| Open and close the file | 0.1 ms | 1.2 ms | 3.3 ms |
| Count | 0.41 ms | 3.8 ms | 0.17 ms |
| Count in a sixth of the time | 0.42 ms | 4.4 ms | 0.19 ms |
| Histogram with 24 uneven bins | 0.86 ms | 8.6 ms | 0.45 ms |
| with 720 | 5.9 ms | 54 ms | 4.9 ms |
| with 4,096 | 15 ms | 470 ms | 18 ms |
| Quantiles 0.5, 0.9 and 0.99 | 0.40 ms | 5.0 ms | 0.25 ms |
| Read every row, 1 thread | 0.10 s | 7.2 s | 2.2 s |
| 8 threads | 0.04 s | 3.2 s | 1.0 s |

The first question reads and checks the blocks it needs, so it takes longer: up to 1.9 s for 720 bins over the 120 million taxi rides.

Reading the times of many rows used to be the slowest part, because each row walked down the index alone. Now up to 262,144 rows go down together: from 212 to 22 ns a row for the ships, from 308 to 19 for the taxis, from 152 to 13 for T-Drive (one thread, on a quiet machine).

## Files changed

| File | Change | Why |
|---|---|---|
| `include/gpstiles.h` | added | the interface and its manual |
| `src/lib.c` | added | checks what the host hands over, contexts, errors, scans |
| `src/rows.{h,c}` | added | which rows answer a question: histograms, quantiles, the plan of a scan |
| `src/wm.{h,c}` | changed | `wm_order_many()`: rank and quantile questions in one walk down the time index |
| `src/threadctx.{h,c}`, `src/parallel.c` | changed | a context can be lent to a thread and taken back; no threads inside the library |
| `src/area.{h,c}`, `src/manifest.{h,c}` | changed | `effort`; which files a question needs; polygons are refused with the exact reason |
| `src/{gpt2,tilefile,radix,mapstats}.c` | changed | an I/O error is told apart from damage, and damage from a newer format |
| `src/tilefile.{h,c}`, `src/verify.c` | changed | `verify`, in the program too, notices a change in the same tick of Linux's clock as the change before |
| `Makefile`, `tools/install-lib.sh`, `tools/gpstiles.pc.in` | changed, added | `make lib`, `make install-lib` |
| `src/sys.h` | changed | `fstat()` can fail in tests, too |
| `examples/library/count.c` | added | a complete small program |
| `tests/unit/test_lib.c`, `tests/unit/unit_files.{h,c}`, `tests/fault/test_fault.c`, `tests/e2e/test_library.py`, `tests/e2e/gpslib.py`, `tests/lib/` | added, changed | tests below |
| `tests/validate/step-43.sh`, `tests/validate/points.py` | added | this step's validation |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_lib.c` | every function against a count over the points; every wrong call and its message; damaged, unfinished, old and foreign files; how scans end; six threads on one dataset; a thread with 128 KiB of stack | a wrong number; a half-written result after an error; a scan that reports success although a row is missing |
| `test_fault.c` | each allocation, read and `fstat()` of the library failing in turn, for a `.gpt2` and a `.gpsm` with a rollup; then everything asked again. A file that is renamed, or gets a wrong byte and its old date back, during any of the reads of `gpstiles_verify()` | a leak, an open file, a wrong error code, or a wrong answer after a failure; a damaged file that is called sound |
| `test_tilefile.c` | 100 times: a file changes, settles and changes again; made-up dates from the past, the future and file systems with whole seconds | on Linux two changes within one tick have the same date, so a file with a wrong byte is called sound; a wait without an end after the clock was set back |
| `test_library.py` | the library and the server on the same files: same counts, histograms, tiles, rows, same refusals; which functions it exports and imports; a program built with `pkg-config` against the installed library starts | two surfaces with two answers; a guest that prints or starts threads; an installed library that the loader doesn't find |
| `tests/lib/contract.c`, `unload.c` | written by another model from the header alone: what the header promises, not what the code does | a promise that the header makes and the code doesn't keep |
| `step-43.sh` | 240 questions by 8 threads on 10 million real points in three kinds of file, against NumPy; quantiles against DuckDB; all rows and their numbers, read by 1, 4 and 16 threads | any wrong answer that needs real data to show |

```text
make check     unit 150 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed
               fault-inject 13361 sweeps (14327 faults injected) — 100% exact or clean error · e2e 272 passed 0 failed 0 skipped
make sanitize  the same: unit 150, fuzz-replay 380, fault-inject 13361 sweeps, e2e 269 passed 0 failed 3 skipped, no report
make tsan      the same: unit 150, fuzz-replay 380, fault-inject 13361 sweeps, e2e 270 passed 0 failed 2 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     191,248 checks passed, 0 failed (macOS); on Linux with GCC and clang, plain, ASan+UBSan and TSan: 0 failed
Linux arm64    unit, fault-inject, fuzz-replay, contract with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan: all pass, no report
```

## Review

Round 1: GPT 6.2 Astra, Claude Opus 5.5 and Claude Fable 5.2, each alone and read-only. Round 2, after all corrections and with new code for reading times: GPT 6.3 Astra, Opus 5.5 and Fable 5.2. Two rounds are the limit. What was corrected after round 2 has tests, but no third reader. The last rows were found while step 44 was reviewed, and by our own runs on Linux and with sanitizers.

| Finding | What happened |
|---|---|
| 1 · GPT 6.2, Opus | High: a dataset could be closed while another thread still asked it something | the header says when a handle may be closed |
| 1 · GPT 6.2 | High: `gpstiles_verify()` passed a file that had grown or changed since it was opened | sizes and dates are compared before and after, for each segment too |
| 1 · GPT 6.2 | High: histograms, quantiles and scans forgot what a polygon had already used of its limits | one budget for the whole question |
| 1 · Fable | High: reading the times of a scan's rows needed about four blocks of the index for each row of a large file | up to 262,144 rows in one walk down the index: see Speed |
| 1 · GPT 6.2 | High: a file of version 1 was mapped into memory before it was refused | the first 8 bytes are read, then the right reader gets the open file |
| 1 · Opus | High: on a Mac, a program built with `pkg-config` didn't start | the installed library knows its own place |
| 1 · Opus | High: a program couldn't tell which fields of a struct an older library had filled | `struct_size` is written back |
| 1 · GPT 6.2 | Medium: the reason of a failed read got lost in manifests | carried through; and again in round 2 |
| 1 · Fable | Medium: a narrow time window read whole blocks for a few rows | only the 64-point parts that have some |
| 1 · Fable | Low: a box had a limit on memory for each file, not for all | one for all, and the message names it |
| 1 · Fable | Low: the choice between walking down the index and reading every time was wrong for many short runs of rows | measured: by up to 2,003 times. Changed; and again in round 2 |
| 1 · Opus | Medium: no test ran the library that ships | `tests/lib/contract.c`, written from the header alone, uses the static one, `unload.c` the shared one |
| 1 · GPT 6.2, Opus | Medium, low: rules that the header didn't say: `fork()`, polygons wider than 180 degrees, the exact latitude limit, the formula of y, structs above 4,096 bytes, 64-bit POSIX systems only, what can be cancelled | in the header |
| 1 · all | Medium, low: the first time of a segment opened alone, the rollup's bytes, a block's end near 2^64, names cut inside a letter, odd versions in the `.pc` file, a batch changed by `GPSTILES_DONE` | corrected |
| 1 · Opus | Medium: wrong implementations that passed the tests: `effort`, extreme times, edges of boxes, longitude 180 | a test for each |
| 1 · GPT 6.2 | Medium: an unknown version number under a wrong checksum is called "newer" | stays, and the message says both: a later version may keep its checksum elsewhere |
| 2 · GPT 6.3 | High: a wrong byte written during `gpstiles_verify()`, with the file's date set back, went unnoticed | a file whose status has changed is read again, three times at most; a test changes it at every read |
| 2 · GPT 6.3 | High: the header let a program take a scan for complete although one of its handles had failed | the rule is in the header, and every test follows it |
| 2 · GPT 6.3, Fable | Medium: a box whose files had used up the limit exactly had no limit in the next one | exact now, also at 0 |
| 2 · Opus | High: on Linux, a program built as documented didn't find the library | `pkg-config` gives it the place; a test builds and starts one |
| 2 · GPT 6.3, Opus | Medium: a batch's `order` could be read in two ways, and rows had no number of their own | each row now has the point's number in the dataset, the same in every scan |
| 2 · Fable | Medium: a walk down the index took 72 bytes for each run of rows, 4.5 GB at the limit of a box; and with thousands of edges it walked the index again and again | histograms go through the rows a part at a time, with 65,536 runs in memory, up to 30 times faster; a box may have 4,194,304 runs instead of 67 million |
| 2 · Fable | Medium: the rule for quantiles should count the walks | measured: the old rule chooses right, the proposed one would read too often. Not changed |
| 2 · GPT 6.3 | Medium: the errno of an unreadable file was lost in the statistics; one internal code could be mistaken for the system's `EAGAIN` | both corrected; tests with `ESTALE` |
| 2 · GPT 6.3, Opus | Medium: tests too weak: scans that ended with an error, a library that is never unloaded, forbidden functions under other names, a handle closed at the end of its piece | stricter |
| 2 · Opus | Medium: file names that aren't UTF-8 gave messages that aren't | every message is valid text without control characters |
| 2 · Opus | Medium: a later struct with a gap at its end could break old programs | the header promises that there will be none |
| 2 · Opus | Medium: without the taxi data, `step-43.sh` checked nothing | installing, building and unloading need no data now |
| 2 · Opus | Low: a `.gpsm` can't be opened through a symbolic link | the header and the message say so |
| 2 · Opus | Low: `sudo make install-lib` could build again as root; `-pthread` for older systems; an example that named a file that nothing makes | README, Makefile and example corrected |
| 2 · GPT 6.3 | Low: counters of users could wrap after 2^32 handles; sizes of a manifest with a rollup could exceed 64 bits | 64-bit counters; refused |
| 2 · GPT 6.3 | Low: a polygon's sides were checked against the limit before or after it grew with the number of segments, depending on the surface | after, everywhere |
| 2 · GPT 6.3 | Low: giving a thread its context back could fail | it can't: the thread already has the room for it |
| after round 2 · our own run on Linux | Medium: a file that changed twice within one tick of Linux's clock (1 to 10 ms), the second time while it was being checked, could be called sound | `verify` waits for the next tick before it reads. macOS dates changes finely enough and had never shown it |
| step 44's second review · Opus | Medium: the header allowed `gpstiles_scan_cancel()` in "any thread", and in a signal handler it could wait for itself | "not a signal handler" |
| step 44's second review · Opus | Low: the design said that memory never depends on the data; the plan of a scan does | said, with its size |
| step 44's second review · GPT 6.3 | Low: a quantile's rank followed DuckDB up to 2.0.0, where a share that a `double` can't hold gives the next point: 0.55 of 100 was the 56th | the rule of DuckDB 2.0.1: 2⁻⁵⁰ is forgiven. Shares written as decimals now give the same in all four versions tried |
| after round 2 · our own run | Low (a test): loading and unloading the library 1,000 times failed under AddressSanitizer, whose own memory for each load was taken for ours; on macOS it can't unload at all | the test knows how much the sanitizer keeps, and is skipped with it on macOS |
| after the push · GitHub's checks | High: the browser reader (`make wasm`) no longer compiled, because a constant was defined where only the program sees it. `make check` doesn't build that reader, and nobody had built it by hand after the last correction | corrected in the next commit. From now on `make check` compiles the browser reader's sources with the normal compiler, in half a second (`tests/e2e/test_wasm_sources.py`) |

Left for the developer to decide: none.

## Proof the tests catch bugs

55 bugs, one at a time, in copies of the tree: each one is caught now. The first run of the final list missed one: with `effort` raised, the look at a polygon's sides cost nothing. The limits are now a function of their own (`rows_limits()`), with a test of its numbers. An earlier list of 39 missed 4, and each of these gaps got a test, too.

<details><summary>All 55 and the test that caught each</summary>

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 0.55 of 100 points is the 56th, because a double holds a little more | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| An edge between two steps of time belongs to the earlier one | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A histogram also counts rows outside the time window | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Quantiles forget the rows before the window | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Quantiles come back sorted instead of in the order asked | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| The time window of a scan is one step too long | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A handle closed in the middle doesn't end the scan | `test_lib.c`: `lib_ends_scans_as_promised` |
| A handle that failed tells the others nothing | `test_lib.c`: `lib_says_what_is_wrong_with_a_file` |
| A longer struct with something in it is accepted | `test_lib.c`: `lib_refuses_wrong_calls` |
| An unknown condition is ignored | `test_lib.c`: `lib_refuses_wrong_calls` |
| The first corner given again counts as a corner | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A scan doesn't keep its dataset alive | the test program crashed |
| A time column wanted later in a block isn't read | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A batch says that it begins with its chunk's first row | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A question about time of points without times is answered | `test_lib.c`: `lib_refuses_wrong_calls` |
| A damaged segment is called an I/O error | `test_lib.c`: `lib_says_what_is_wrong_with_a_file` |
| A rollup is asked about times | the test program crashed |
| A rollup is asked although the window cuts a segment | `test_manifest.c`: `manifest_rollup_answers_for_its_segments` |
| `effort` changes nothing | `test_lib.c`: `lib_answers_right_or_refuses` |
| A histogram writes into the program's array before it is done | `test_fault.c` |
| A failed read while recognising the file means: not ours | `test_fault.c` |
| Too little memory for a block is called an I/O error | `test_fault.c` |
| A call leaves its context in the program's thread | the test program crashed |
| A scan that couldn't be opened keeps the dataset | `test_fault.c` |
| The library starts threads | `test_the_library_is_a_guest` |
| A function of the engine can be seen from outside | `test_the_library_is_a_guest` |
| The library's longitudes are a unit's west edge | `test_the_library_answers_like_the_server` |
| A closed ring's box is used instead of the polygon | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Verify is content with a file that is longer than the one that was opened | `test_lib.c`: `lib_verify_notices_a_changed_file` |
| Verify calls a file changed whose dates have changed | `test_fault.c` |
| A run of rows takes the count of 1-bits from where another run ended | `test_area.c`: `polygon_10000_seeded_differential_v1_and_v2` |
| A row outside the time window is taken for one inside | `test_wm.c`: `wm_extract_many_matches_the_points` |
| After a chunk with rows outside the window, the times of the next one are taken from the wrong place | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Rows after a skipped block get the times of earlier ones | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Of an interval that is too long to be read at once only the first part counts | `test_wm.c`: `wm_order_many_matches_sorting` |
| A polygon's questions about times have no limit | `test_lib.c`: `lib_answers_right_or_refuses` |
| A segment opened alone says that its slot is its first time | `test_lib.c`: `lib_opens_a_segment_alone` |
| A long file name is cut in the middle of a letter | `test_lib.c`: `lib_cuts_names_between_characters` |
| A 7-byte file that begins like a manifest is taken for one | `test_lib.c`: `lib_says_what_is_wrong_with_a_file` |
| A file that changes while it is verified is called sound | `test_fault.c` |
| A segment that changes while it is verified is called sound | `test_fault.c` |
| A histogram of many runs of rows forgets what its earlier parts have counted | `test_wm.c`: `wm_order_many_matches_sorting` |
| The rows of every segment are numbered from 0 | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A row after one outside the time window gets that one's number | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A box may have one run of rows less than promised | `test_lib.c`: `lib_limits_the_runs_of_a_box` |
| The edges of a box with too many runs give a part of the answer | `test_lib.c`: `lib_limits_the_runs_of_a_box` |
| Why the system couldn't read is lost on the way | `test_fault.c` |
| Why the statistics couldn't be read is lost on the way | `test_fault.c` |
| A manifest whose sizes don't fit in 64 bits with the rollup is opened | `test_manifest.c`: `manifest_refuses_what_would_answer_wrongly` |
| Looking at a polygon's sides costs nothing | `test_lib.c`: `lib_answers_right_or_refuses` |
| A file that can't be looked at stays open | `test_fault.c` |
| Reading the times of few long intervals gives wrong ranks | `test_wm.c`: `wm_order_many_matches_sorting` |
| A file that was changed just now isn't waited for | `test_tilefile.c`: `a_file_that_changes_after_settling_gets_another_date` |
| A file system with whole seconds is taken for a fine one | `test_tilefile.c`: `a_file_that_changes_after_settling_gets_another_date` |
| After the clock was set back, verify waits for minutes | `test_tilefile.c`: `a_file_that_changes_after_settling_gets_another_date` |

</details>

The code was restored exactly afterwards: yes (scratch copies only).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-43.sh` | `step 43: PASSED` | `step 43: PASSED` in 2:15: all 10,064,891 rows, each once, with 1, 4 and 16 threads, on one file, on 7 days and with a rollup · 240 boxes, polygons and time windows asked by 8 threads = NumPy's counts (218 not empty) · 375 scans with 14,546,982 rows = the `.pts` file · 1,347 quantiles = DuckDB's `quantile_disc` · a program built with the installed library starts |
| `make lib && cc -Iinclude -o count examples/library/count.c build/lib/libgpstiles.a -lz -lm -lpthread && ./count data/build/tdrive-timed.gpt2 116.3 39.9 116.4 40` | the count, the median time and the first rows | `10064891 points` · `in the box: 1479967` · `half of them came until 1202145805, 90% until 1202400385` · `116.301160 39.999310` … |

## Deploy (after approval)

Not deployed: `make deploy` waits for the developer's word. The program itself gains nothing in this step but clearer refusals for polygons.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.3 Astra | contract tests from the header alone |
| GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5 | reviews |

## Decisions

- **A share means what is written.** A `double` can't hold 0.55, only a number a little above it, so a strict reading makes the 0.55 quantile of 100 points the 56th. We forgive 2⁻⁵⁰ of a share, and it is the 55th. DuckDB does the same since 2.0.1, and in every version if the share is written as a decimal.
- **One header, no second manual.** What isn't in the header isn't promised.
- **No `/quantiles` over HTTP and no command.** They would have taken more than this step's share of the program's 512 KiB, and nobody asked for them. The library, and with step 44 Python and SQL, have them.
- **A scan gives rows in batches of the host's arrays**, not pointers into our memory: the file is compressed, so there is nothing to point at, and copied rows stay valid as long as the host wants.
- **Damage or a newer format?** The first needs a new copy of the file, the second an update of the library, so they have two error codes. A wrong header checksum is damage. Unknown flags under a right one are a newer format. An unknown version number can be either, because a later version may keep its checksum elsewhere: the message says both.
- **zlib stays a shared library**, as in the program: every system has it, and security updates reach it.
- **64-bit only, no Windows**, like the program.

## Not verified

- What was corrected after the second review, the wait in `verify` and the rank of a share among it, was not read by a third person or model.
- No other language than C and Python has called the library.
- Linux on x86-64 ran in CI and in an emulator, not on a machine of our own; macOS older than 15 wasn't tried (the library is built for 13).
- The 24 CPU-hours of fuzzing (step 29) weren't run on this step's sources. On step 42's they ended after 20.8 hours without a crash (see its report). The new functions `wm_order_many()` and `wm_extract_many()` were fuzzed for minutes only. Since then 24.4 CPU-hours on step 44's sources, which contain them, found nothing ([its report](step-44.md)).
- Files on a network drive that disappears while a scan runs: only simulated, with reads that fail.

# Step 44: Arrow, Python and DuckDB without a server

## Summary

| | |
|---|---|
| **Built** | Three ways into the C library of step 43 for people who don't write C: rows as an Arrow stream, `pip install gpstiles` that answers inside the Python process, and a DuckDB extension. `SELECT … FROM gpstiles_scan('ships.gpt2', bbox := …) JOIN …` works on the file where it lies |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing. The extension isn't signed by DuckDB, and nothing is on PyPI: both need the developer's word |
| **Date** | 2026-12-22 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

| Before | Now |
|---|---|
| Python started a server and read JSON and CSV from it | Python loads the library with `ctypes`: one wheel for every Python version. Rows are decoded straight into NumPy arrays by several threads |
| Polars, PyArrow, GeoPandas: write CSV, read CSV | `polars.DataFrame(ds.rows(box))`: an Arrow stream, whose batches belong to the reader |
| DuckDB: export first | `LOAD '…/gpstiles.duckdb_extension'`, and the file is a table, a scalar function, or an answer for every row of another table |

- **One answer everywhere.** Python and SQL hand their questions to the same C functions as the server. The validator asks 2,000 questions four ways and compares them with a count in NumPy.
- **Only the columns that are asked for are read.** `count(*)` decodes no point. `SELECT date_trunc('hour', time) …` decodes times and no places.
- **One file for DuckDB 1.2 to 2.x**, because the extension uses DuckDB's stable C interface. The price: that interface hands an extension no `WHERE` conditions, so place and time are parameters.
- **What changes while it is open.** A dataset in Python answers from the file it opened, also when the path gets a new one. A statement in DuckDB looks for the file anew each time it runs, and each call answers from one version of it.
- **No new bytes in the program.** The library, the extension and the wheel are files of their own: `libgpstiles-VERSION-OS-ARCH.tar.gz` beside the program's package.

**Speed**, warm, on the developer's Mac (M3 Max), which was busy with other programs (load average 21 to 24). The same box each time:

| | T-Drive: 1.5 of 10 million points in the box | NYC taxis: 163 of 668 million | Ships: 115 of 1,216 million |
|---|---:|---:|---:|
| Count: from the server | 0.77 ms | 4.4 ms | 0.99 ms |
| Python, in its own process | 0.30 ms | 3.8 ms | 0.66 ms |
| DuckDB, `gpstiles_count` | 0.51 ms | 4.2 ms | 0.79 ms |
| When half of them had come: Python | 0.37 ms | 4.8 ms | 0.80 ms |
| DuckDB, `gpstiles_quantile` | 0.64 ms | 4.9 ms | 0.82 ms |
| By the hour (taxis: by the day): Python, `histogram` | 1.6 ms | 118 ms | 130 ms |
| DuckDB, `GROUP BY` over the rows | 31 ms | 3.3 s | 2.8 s |
| Counts for 1,000 small boxes: DuckDB, from a table | 30 ms | 266 ms | 11 ms |
| Python, one after the other | 32 ms | 452 ms | 13 ms |
| Every row in the box: into NumPy, 8 threads | 42 ms | 3.8 s | 3.5 s |
| into a `pyarrow.Table`, as a stream, 1 thread | 114 ms | 11.4 s | 9.7 s |
| `avg(lat), max(time)` over them, DuckDB | 33 ms | 3.4 s | 3.0 s |
| `count(*)` of the whole file, DuckDB | 1.9 ms | 54 ms | 62 ms |

Single counts gain little from leaving the server out, because most of their time is the count itself. Rows gain the most: 49 times faster into Python than as CSV (median of 30 questions, 10 to 123 times).

## Files changed

| File | Change | Why |
|---|---|---|
| `src/arrow.c`, `src/lib.h`, `src/lib.c`, `include/gpstiles.h` | added, changed | `gpstiles_scan_to_arrow()`, the 18th function; scans that read only the wanted columns |
| `python/src/gpstiles/{_lib,_server,_binary,__init__}.py`, `python/hatch_build.py`, `python/README.md` | added, changed | questions in this process; the wheel holds the library too |
| `duckdb/gpstiles_extension.c`, `duckdb/footer.py`, `duckdb/vendor/` | added | the extension; DuckDB's two C headers, unchanged |
| `tools/release.sh`, `tools/release-lib.sh`, `tools/pack.py`, `tools/glibc_floor.py`, `tools/check-wheel.py`, `tools/README-library.md`, `tools/install-lib.sh`, `tools/gpstiles.pc.in` | added, changed | a second package with the library and the extension, built and tried like the program's; a release that is interrupted leaves nothing behind |
| `tools/fuzz.sh` | changed | a fuzzer that has to wait for a processor is no finding, and a finding no longer ends the run without its summary |
| `Makefile`, `.github/workflows/wheels.yml` | changed | `make duckdb`; wheels with the library; the extension's tests on every platform |
| `tests/unit/test_lib.c`, `tests/fault/test_fault.c`, `tests/duckdb/`, `python/tests/test_library.py`, `tests/e2e/test_{library,release_script,wheel_tools,fuzz_soak}.py` | added, changed | tests below |
| `tests/validate/step-44.sh` | added | this step's validation |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_lib.c` | each of the 127 sets of columns, batches of eight lengths, two streams of one scan; Arrow's structs moved, taken apart and released by three threads at once; which columns are read, on a file with a damaged block | a column under the wrong name, a crash long after the stream has been closed, memory for rows that never come, places read for `count(*)` |
| `test_fault.c` | each allocation and read failing in turn while two streams share a scan | a lost batch, a leak, a stream that goes on after an error |
| `python/tests/test_library.py` | 150 random questions against NumPy; times of every kind, in Kolkata's time; rows for NumPy, PyArrow, pandas and DuckDB; Ctrl-C once, twice and three times; `fork()`; files that are replaced | an hour in the computer's own zone, a crash on the second Ctrl-C, two processes that answer from two files |
| `tests/duckdb/test_duckdb.py` | 24 tests against the raw points: windows, polygons, WKB, joins, tiles, a polygon that is too much work, quantiles = `quantile_disc`, prepared statements, eight connections at once, open files | a text that becomes 1970, an unknown harbor that gets the answer of the whole world, an old file in a prepared statement |
| `tests/e2e/test_release_script.py` | the part of `release.sh` that tags and names files, with Ctrl-C or TERM after every command it calls, and with commands that fail; `make install-lib` that fails half-way | a tag without packages, a package that takes the place of another, a lock that stays |
| `tests/e2e/test_wheel_tools.py` | what may go into a wheel, and 14 wrong wheels | a program for a newer macOS or glibc than the wheel's name promises, a missing file |
| `tests/e2e/test_fuzz_soak.py` | how the long fuzzing run judges its fuzzers, with small programs in their place | a day of fuzzing that ends with a false alarm, or a crash that passes for a busy machine |
| `step-44.sh` | 2,000 random questions to one file, to 7 days and to 7 days with a rollup, asked over HTTP, in the browser reader, in Python and in DuckDB, against a count in NumPy; 60 places of a table joined with our file = joined with the raw points in DuckDB's own table; the rows of 30 questions as arrays, as a stream, as a table, in DuckDB and in `export.csv`; the package is built, tried, and the same when it is built again | an answer that differs between two ways in |

```text
make check     unit 156 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed
               fault-inject 13469 sweeps (14434 faults injected) — 100% exact or clean error · e2e 285 passed 0 failed 0 skipped
make sanitize  the same: unit 156, fuzz-replay 380, fault-inject 13469 sweeps, e2e 281 passed 0 failed 4 skipped, no report
make tsan      the same: unit 156, fuzz-replay 380, fault-inject 13469 sweeps, e2e 282 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     159,557 checks passed, 0 failed (macOS)
Linux arm64    unit, fault-inject, fuzz-replay, contract with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan: all pass, no report
Python         26 passed on 3.12 with pandas, Polars, PyArrow, GeoPandas and DuckDB; 13 passed 1 skipped (no Polars) on 3.13
DuckDB         24 tests, 0 failed: 1.2.2, 1.4.4, 2.0.0, 2.0.1
fuzzing        24.4 CPU-hours on these sources: 1,468,322,366 inputs, no finding (tools/fuzz.sh soak 24.0)
```

## Review

Round 1: GPT 6.2 Astra (extension, release), Claude Fable 5.2 (Arrow, C) and Claude Opus 5.5 (Python, documents), each alone and read-only. Round 2, after all corrections: GPT 6.3 Astra (extension; release scripts and wheels), Fable 5.2 (Python, documents) and Opus 5.5 (Arrow, C). Two rounds are the limit. What was corrected after round 2 has tests, but no third reader: that is above all `known`, the extension's list of open files, who owns a handle in Python, and the publishing part of `tools/release.sh`.

| Finding | What happened |
|---|---|
| 1 · GPT 6.2 | High: a prepared statement could mix two versions of a file: the rows of the old one, and the count of the new one | each run looks for the file anew. If it has other columns by then, the statement says so |
| 1 · GPT 6.2 | High: `t0 := '…+01:00'` meant another hour in DuckDB 1.4 and later; a nanosecond bound let in earlier points; a text or BLOB that is no time became 1970 | `t0` and `t1` are read as the type they have. Whatever isn't a date or a timestamp is refused |
| 1 · GPT 6.2 | High: a path with a NUL byte in it opens the file named before that byte | scalar functions refuse it. For table functions DuckDB's interface gives the text without its length, so they can't see it: a comment in the code says so |
| 1 · GPT 6.2 | High: an open `.gpsm` goes on answering when one of its segments has been deleted | meant to be so: it keeps the files that its manifest names until the manifest changes. An answer is from one version, never from a mixture |
| 1 · GPT 6.2 | High: two releases to one folder could mix their files, and a full disk could leave half a release | one function publishes to every folder: a lock in the folder, all files under temporary names, and everything undone if a step fails |
| 1 · GPT 6.2 | High: a release could pass with an extension for the wrong platform | the platform is compared with the package's own, and DuckDB is left out only if Python has none |
| 1 · GPT 6.2 | High: DuckDB's rules for files (`enable_external_access`, `allowed_directories`) don't hold for an extension that opens files itself | said in the README and in SECURITY.md |
| 1 · GPT 6.2 | Medium: rows arrive before a later row's error | that is how DuckDB streams; the statement still ends with the error |
| 1 · GPT 6.2 | Medium: 16 idle `.gpsm` could hold more than 1,000 open files | one counts as 8 files, and all idle ones are closed when the system has no more descriptors |
| 1 · GPT 6.2 | Medium: a file on a slow disk held up all other questions while it was opened | opened, asked and closed without the lock |
| 1 · GPT 6.2 | Medium: two different DuckDBs in one process that load the same extension file | the second one is refused, with the reason |
| 1 · GPT 6.2 | Medium: `t0 := '-infinity'` on a file without times gave every point | refused, like every other time |
| 1 · GPT 6.2 | Medium: three tests that wrong code could pass | row numbers together with their places, cursors on different files, lists of more than 2,048 elements |
| 1 · GPT 6.2 | Medium: the library wasn't checked for 64 KiB pages, nor for functions private to glibc; on the Mac a dependency on our own library would have been overlooked | all three are checked |
| 1 · GPT 6.2 | Medium: in the README's query, an unknown harbor got the median of the whole world; and "ships" counted positions | an argument that is `NULL` gives `NULL`, in every function; "everywhere" is said by leaving the place out |
| 1 · GPT 6.2 | Low: rounding, ends of windows and bins, tiles, `gpstiles_info` and files without times were described inexactly; a candidate for a release had version 0.0.0 for `pkg-config`; the package could contain a stray file | corrected, and the package's list of files is checked |
| 1 · Fable | Medium: the fault test compared the Arrow answer only with itself | its rows are counted against the box's count, and a stream that has failed must fail again in the same way |
| 1 · Fable | Medium: no test had a last batch that fills most of its memory, but not all | a stream of 40,000 rows a batch over 30,000 |
| 1 · Fable | Low: a stream reserved memory for full batches even when few rows, or none, were left | never more than for the rows that can still come. No memory for a batch now ends the scan, like any other error |
| 1 · Fable | Low: the documents allowed the library to be unloaded while batches live; the header didn't say that a stream released early ends the others of its scan, or that one column keeps its batch's memory | said |
| 1 · Fable | Low: moving, taking apart and releasing Arrow's structs in several threads, other time steps, windows, and which columns are read, were untested | two new tests |
| 1 · Opus | High: pressing Ctrl-C twice while threads read rows could crash Python | a handle belongs to the thread that reads with it, and only that one closes it |
| 1 · Opus | Medium: after `fork()` a child process could answer from a newer file than its parent | it raises `SnapshotChanged`; a loop or stream that began before the `fork()` is refused |
| 1 · Opus | Medium: the README's hours were those of the session's time zone | in UTC, tested with a session in Kolkata |
| 1 · Opus | Medium: arrays could take twice the memory they needed | given back in place, and tested |
| 1 · Opus | Medium: the test against local times couldn't fail on a computer in UTC | runs in Kolkata's time |
| 1 · Opus | Low: a stream or loop left half-read when Python ends; handles lost when Ctrl-C came at a bad moment; a finished table lost because the dataset had been closed | each handle closes itself, and nothing is asked after the rows |
| 1 · Opus | Low: `pandas.DataFrame(rows)` gave a row for each batch; times and edges beyond 64 bits got another meaning; an older library failed without a reason; `verify()` could praise a file that isn't the one that answers | refused with a reason, or right |
| 1 · Opus | Low: `pip install -e` gave a package without its library; a wheel built on a newer Linux promised an older one; Python 3.13 wasn't tested; the workflow didn't watch all files it uses | all four |
| 2 · GPT 6.3 | High: if a path led to another file and back while the extension opened it, the wrong file was kept under that path, and every later question got its answers | the library itself says whether a path still leads to the file that is open (`gpstiles_options.known`). A test switches a path all the time, and the old extension fails it |
| 2 · GPT 6.3 | High: a statement with both a scan and a count could show the rows of one version and the count of the next | each call answers from one version. Two calls in one statement can see two, if the file is replaced in between: the README says so |
| 2 · GPT 6.3 | High: scalar functions still cut nanoseconds and time zones off, and the smallest `TIMESTAMP_NS` meant minus infinity | they too read each time as the type it has |
| 2 · GPT 6.3 | High: Ctrl-C, a failed command or a full disk during a release could leave a tag without packages, delete older packages, or replace a link; and the message said "nothing released" | publishing written anew: a folder of its own, a tag, then the names, the checksums last. Stops are looked at between two steps, only what this run has made is undone, and what can't be undone is named. A test presses Ctrl-C after every command |
| 2 · GPT 6.3 | High: a failed question to git counted as "there is no such tag" | the release stops |
| 2 · GPT 6.3 | High: a failed `make install-lib` left a new header beside an old library | everything is copied first, then renamed |
| 2 · GPT 6.3 | High: `--package-only` without a folder replaces the packages of the run before | stays: that is the build's own work folder. Other folders are safe |
| 2 · GPT 6.3 | Medium: a check passed if the tool it asks had failed; a release passed without DuckDB, and said "works" | each tool's answer is looked at first. A release needs DuckDB, or says that the extension was NOT tried |
| 2 · GPT 6.3 | Medium: the static library was built for the newest macOS; the packages' bytes depended on the builder's `umask`; `pkg-config` failed in a folder with a space | built for macOS 13 and checked; one `umask`; right with pkgconf from 1.8 on. Older ones can't: `README-library.md` says so |
| 2 · GPT 6.3 | Medium: a wheel could hold a program that needs a newer Linux or macOS than its name says, lack Python files, or carry another version | the wheel's list of files, versions and platform are compared one by one, and a test tries 14 wrong wheels |
| 2 · GPT 6.3 | Medium: a prepared `gpstiles_info()` refused a replaced file; prepared statements kept old files open; a `.gpsm` counted by its name, not by its files; a `NULL` time on a file without times was an error | all four corrected |
| 2 · GPT 6.3 | Medium: ten wrong versions of the extension that pass the tests | each has a test now, but for one: a prepared statement keeps the estimate of its number of rows when the file is replaced. DuckDB asks for that only when it prepares, and no answer depends on it |
| 2 · GPT 6.3 | Low: `quantile_disc` of DuckDB 2.0.1 takes a share as it is written; the README promised too much about `NULL`, pandas and GeoPandas | the same rule in the library (step 43's report); README corrected |
| 2 · Fable | Medium: Ctrl-C at the moment when a scan becomes a stream could close it twice, and one during `open()` lost the file | the library writes each handle right into the Python object that owns it, so there is always one owner. A test raises Ctrl-C after every single call |
| 2 · Fable | Medium: the test of Ctrl-C passed without any cancelling | the threads now stand still until somebody cancels |
| 2 · Fable | Low: `touch` made a dataset "changed", and a deleted file gave another error than a changed one | compared by the data's fingerprint; both are `SnapshotChanged` |
| 2 · Fable | Low: a stream that a child process inherits isn't refused | said: it belongs to the parent. A child's Python can't be kept from calling it |
| 2 · Fable | Low: masked edges were used without their mask; a date as `t1` is its first second | refused; said |
| 2 · Fable | Low: a failing test in the wheels' workflow showed nothing; Python 3.14, Polars, GeoPandas and `pip install -e` weren't tested; `www/` and four more files weren't watched | all corrected |
| 2 · Opus | Medium: streams that share a scan each reserved memory for all of it, and the call that only finds the end could fail for lack of it | reserved for what is left of the whole scan, and nothing for the end |
| 2 · Opus | Low: the header didn't say that one stream's end isn't the end of the answer; the design allowed the library to be unloaded too early | said |
| 2 · Opus | Low: tests let through a stream that is released half-way without stopping the others, batches out of order, two threads, and times read in vain; one test went on with a thread after it had failed | a test for each |
| after round 2 · our own run | Low (a tool): the day of fuzzing for step 42 ended after 20.8 of 24 CPU-hours with "timeouts": the machine was busy, and libFuzzer counts seconds of the clock. Each of these inputs takes 0 to 15 ms. The script then ended without its summary | an input that is called slow runs again alone, and only the processor's time counts. Tested with small programs in the fuzzers' place |
| after round 2 · our own run | Medium: Python read the rows of large files 3 to 4 times slower than it could. Its cache was too small to keep one piece of the time index for each of its branches, so the same pieces were read again for every batch | 256 MiB by default, which is always enough. The extension had them already |
| after round 2 · our own run | Medium: a polygon that needs too much work was refused in SQL without saying what helps | the message names `gpstiles_scan()` and its `effort` |
| after round 2 · our own run | Low: small answers were read by one thread for too long; the README's `LOAD` had a relative path, which DuckDB's own program on macOS refuses | a thread for each 25,000 rows, up to 8; full paths |
| after round 2 · our own run | Low (tests): four planted bugs got through; the test of Ctrl-C depended on when a thread starts; validator 23 looked for DuckDB in another place than the others; a variable that only GCC calls hidden | sharper tests; it presses until it is noticed; one place; renamed |

Left for the developer to decide: whether to submit the extension to DuckDB's community repository, where it would be signed; and PyPI.

## Proof the tests catch bugs

77 bugs, one at a time, in copies of the tree: each one is caught now. The first run of the list missed four: rows that are lost when there is no memory for a batch, a date in SQL that is taken for seconds, a child process that releases its parent's stream, and a release that Ctrl-C ends at once. Each has a sharper test now.

<details><summary>All 77 and the test that caught each</summary>

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| A program that wants only latitudes gets those of the block before | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| Places wanted later in a block aren't read | `test_lib.c`: `lib_answers_like_a_count_of_the_points` |
| A column that somebody took out of a batch doesn't keep its memory alive | `test_lib.c`, which crashed |
| A damaged file looks like the end of the stream | `test_lib.c`: `lib_reads_only_the_columns_asked_for` |
| The last batch of a stream says that it is full | `test_lib.c`, which crashed |
| A point's y is its longitude | `test_lib.c`: `lib_streams_rows_to_arrow` |
| The stream doesn't say how coarse its times are | `test_lib.c`: `lib_streams_rows_to_arrow` |
| Rows that were read are lost when there is no memory for a batch | `test_fault.c` |
| Python: pieces of several threads aren't put in order | `test_library.py`: `test_answers_are_those_of_a_count_of_the_points` |
| Python: a datetime without a zone is local time | `test_library.py`: `test_times_as_python_writes_them` |
| Python: t1 between two seconds takes the later one | `test_library.py`: `test_times_as_python_writes_them` |
| Python: a child process goes on with its parent's file | `test_library.py`: `test_threads_close_and_fork` |
| Python: closing a dataset doesn't wait for the threads that use it | `test_library.py`: `test_threads_close_and_fork` |
| Python: NaT is a time long ago | `test_library.py`: `test_times_as_python_writes_them` |
| Python: `effort` isn't passed on | `test_library.py`: `test_effort_lets_a_polygon_do_more` |
| Python: weeks begin on Thursday, like Unix time | `test_library.py`: `test_times_as_python_writes_them` |
| SQL: a TIMESTAMPTZ is taken for local time | `test_moments` |
| SQL: a text that is no time means 1970 | `test_moments` |
| A file with the same size and another date is taken for the one that is open | `test_replacement` |
| SQL: a histogram's bins that lie within one second move the next ones | `test_histograms` |
| SQL: a big-endian polygon is read as a little-endian one | `test_places_and_quantiles` |
| SQL: a polygon with a hole is taken without the hole | `test_reject_wkb` |
| SQL: a list of corners that isn't the first in its column takes the first one's | `test_dictionary_join` |
| SQL: the file of the row before is asked | `test_paths` |
| A stream reserves memory for more rows than can come | `test_lib.c`: `lib_streams_rows_to_arrow` |
| A stream goes on after it had no memory | `test_fault.c` |
| Places are read, and fail, for those who want times or numbers only | `test_lib.c`: `lib_reads_only_the_columns_asked_for` |
| Every stream says that its time step is 60 | `test_lib.c`: `lib_leaves_arrow_batches_to_others` |
| A stream takes the columns of its last batch for the next one | `test_lib.c`: `lib_streams_rows_to_arrow` |
| Python: Ctrl-C closes the handles while threads still read with them | `test_library.py`: `test_ctrl_c_while_threads_read` |
| Python: Ctrl-C doesn't stop the threads | `test_library.py`: `test_ctrl_c_while_threads_read` |
| Python: a child process answers from the file that has taken the place of its parent's | `test_library.py`: `test_threads_close_and_fork` |
| Python: a child process reads on in its parent's scan | `test_library.py`: `test_threads_close_and_fork` |
| Python: a small batch keeps the memory of a big one | `test_library.py`: `test_rows_in_other_programs_hands` |
| Python: uint64 edges beyond the end of time are taken for times before 1970 | `test_library.py`: `test_times_as_python_writes_them` |
| Python: verify() calls another file sound | `test_library.py`: `test_segments_and_files_that_change` |
| Python: an edge between two seconds lets in the second before it | `test_library.py`: `test_times_as_python_writes_them` |
| Python: an old library is found out in the middle of a question | `test_library.py`: `test_refusals_say_why` |
| SQL: an unknown place is everywhere | `test_nulls` |
| SQL: a scan of an unknown place reads everything | `test_nulls` |
| SQL: files that nobody asks stay open without a limit | `test_prepared_statements` |
| SQL: -infinity as t0 asks a file without times for everything | `test_plain` |
| SQL: nanoseconds are read as microseconds | `test_moments` |
| SQL: a statement that was prepared earlier answers from the old file | `test_prepared_statements` |
| SQL: after an error the file stays in use | `test_prepared_statements` |
| A dataset that is given back isn't counted | `test_lib.c`, which crashed |
| A path that leads nowhere is called unchanged | `test_lib.c`: `lib_opens_only_what_is_new` |
| SQL: each open .gpsm counts as one file | `test_idle_limit` |
| SQL: a date is a number of seconds | `test_moments` |
| SQL: t1 between two seconds takes the later one | `test_windows` |
| SQL: a file that changes while a statement begins is answered from the wrong one | `test_prepared_statements` |
| Python: a dataset that is touched or copied counts as changed | `test_library.py`: `test_segments_and_files_that_change` |
| Python: a file that isn't there any more is no change, but an error of its own | `test_library.py`: `test_segments_and_files_that_change` |
| Python: a child process closes its parent's handles | `test_library.py`: `test_threads_close_and_fork` |
| Python: a scan is closed by its stream and by itself | `test_library.py`: `test_rows_in_other_programs_hands` |
| Python: Ctrl-C just after the stream was made closes its scan twice | `test_library.py`: `test_ctrl_c_just_as_a_call_returns` |
| Python: a child process releases its parent's stream | `test_library.py`: `test_threads_close_and_fork` |
| Python: masked edges are taken as if they weren't | `test_library.py`: `test_times_as_python_writes_them` |
| Release: Ctrl-C ends it at once | `test_ctrl_c_at_any_step_leaves_nothing_or_everything` |
| Release: what has taken the name meanwhile is replaced | `test_a_release_is_whole_and_replaces_nothing` |
| Release: a failure removes files of others | `test_a_release_is_whole_and_replaces_nothing` |
| Release: a tag that somebody else has made is removed | `test_what_cannot_be_undone_is_said` |
| Release: it says that nothing is left without looking | `test_what_cannot_be_undone_is_said` |
| Release: the checksums come before the packages | `test_a_release_is_whole_and_replaces_nothing` |
| Release: a second one writes beside the first | `test_two_releases_do_not_mix` |
| Wheel: a program for macOS 14 goes into a wheel for 13 | `test_only_files_for_the_platform_go_into_a_wheel` |
| Wheel: the library takes the program's place | `test_only_files_for_the_platform_go_into_a_wheel` |
| Wheel: a file too many isn't noticed | `test_a_wrong_wheel_is_noticed` |
| Wheel: its list isn't compared with its files | `test_a_wrong_wheel_is_noticed` |
| Wheel: another version in its metadata | `test_a_wrong_wheel_is_noticed` |
| SQL: a polygon that is refused, and no word about a way out | `test_too_much_work` |
| A count refuses a polygon in the server's words | `test_library.py`: `test_effort_lets_a_polygon_do_more` |
| Release: a git that fails means that there is no such tag | `test_git_that_cannot_answer_is_not_a_no` |
| Make install-lib: the header takes its place before anything else is there | `test_a_failed_installation_changes_nothing` |
| Make install-lib: a space in the folder's name ends a flag | `test_a_program_finds_the_installed_library` |
| Fuzzing: what is called late is never looked at again | `test_a_busy_machine_is_not_a_finding` |
| Fuzzing: a crash without a saved input isn't a finding | `test_a_busy_machine_is_not_a_finding` |

</details>

The code was restored exactly afterwards: yes (scratch copies only).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-44.sh` | `step 44: PASSED` | `step 44: PASSED` in 1:40: 2,000 questions × 3 datasets agree (1,844 with points, up to 10,064,891; too much work for 2 polygons: refused by all, and right with `effort`) · the same in DuckDB, 711 to 1,192 questions a second · 60 joined places = DuckDB alone · rows the same everywhere |
| `make duckdb`, then `duckdb -unsigned`, with the full path of this folder: `LOAD '/…/build/duckdb/gpstiles.duckdb_extension'; SELECT gpstiles_count('data/build/tdrive-timed.gpt2', [116.3, 39.9, 116.4, 40.0]);` | `1479967` | `1479967` (DuckDB 2.0.1) |

## Deploy (after approval)

Not deployed, nothing published: `make deploy`, PyPI and DuckDB's repository wait for the developer's word.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5 | reviews |

## Decisions

- **`ctypes`, not a compiled Python module.** One wheel for all Python versions, and the same library that C programs use. A call costs about a microsecond more, which no question here notices.
- **"Decoded batches", not "zero-copy".** The file is compressed. Rows are decoded once, into memory that the reader then owns.
- **An argument that is `NULL` gives `NULL`, or no rows.** Everywhere is said by leaving the place out. Otherwise an unknown harbor would get the answer of the whole world.
- **Times in SQL must be dates or timestamps.** DuckDB's versions read the same text with a zone in different ways, so a text is refused instead of being guessed.
- **No `pushdown` of `WHERE lon BETWEEN …`.** The stable interface doesn't offer it. DuckDB's internal C++ interface does, but it would need another build for each DuckDB version. `WHERE` works, and reads every point first.
- **The extension opens files itself**, not through DuckDB, so DuckDB's rules about files don't hold for it. README and SECURITY.md say so.

## Not verified

- What was corrected after the second review was not read by a third person or model. It has tests.
- The fuzzers try the reader's sources, not the extension's or Python's own code.
- The extension ran in DuckDB 1.2.2, 1.4.4, 2.0.0 and 2.0.1 on macOS, and on Linux arm64 and x86-64 in containers, x86-64 emulated. Not on Windows, and not in DuckDB's browser version.
- Polars, pandas, PyArrow and GeoPandas were tried in one or two recent versions each.
- Installing from PyPI: nothing has been published there.

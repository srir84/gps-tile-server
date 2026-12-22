# Step 41: Segments repaired

## Summary

| | |
|---|---|
| **Built** | A dataset in segments (`.gpsm`, step 38) no longer takes more disk than one file, rarely rereads its whole history when a day is added, and with an optional rollup draws maps of all time as fast as one file. `gpstiles verify` checks a large file in seconds, not minutes |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-22 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.3 Astra, GPT 6.2 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

Step 38 made appending and dropping data possible. Measured on real data it had four flaws, and this step repairs them:

| Flaw | Cause | Repair |
|---|---|---|
| NYC in months took more disk than one file (3.36 GB instead of 3.18 GB) | each segment's time index counted from the start of its slot, so a month late in its slot needed up to 16 bits per point | it counts from just before its own first point: 11 or 12 bits for a month (`GPT2_FLAG_LOCAL_WM_BASE`, [FORMAT §4.6](../FORMAT.md)) |
| Adding a day read every point there was | the map's color scale needs the densest pixel of all files together, and its start view the middle 90% of all points: finding them meant merging everything | the manifest keeps notes about both, so most commits read only the files that come or go: adding a day to 22 weeks of ships (1.2 billion points) reads 34.6 MB of 5.32 GB, 0.65% |
| A map of all time asked every segment (5.6 times slower in step 35) | no file held all points | `gpstiles merge --rollup` adds one that does, without times |
| Polygons that one file answers were refused as too much work (22 of 300 questions about NYC in months) | all segments shared the limits made for one file | the limits grow with the square root of the number of files: none of the 300 is refused |

- **Why the start is a multiple of a power of two.** Histograms add up the segments' bins. A segment's index can only be split at certain places, and with this rule they are always places where bins begin. So the histogram of 28 months stays exact without reading a single point.
- **How the notes work** (`src/mapstats.{h,c}`, [FORMAT §6.4](../FORMAT.md)). For each zoom they hold the 64 densest pixels with their points, and one number, `rest`, that no other pixel exceeds. For each edge of the start view they hold the points in 256 narrow strips around it. A new file adds its points to these, a dropped one takes them away. As long as the densest noted pixel has more points than `rest`, and each edge stays within its strips, the statistics are exact without a look at the other files. The notes are 34 KB, and `gpstiles verify` counts every number in them again.
- **When everything is read after all.** `rest` grows with each file that comes and doesn't fall when one goes, so in the end the notes can't tell any more which pixel is the densest. Then the commit reads all points once and the notes begin anew. Measured with ships, a month of daily files that moves on day by day: 15 of 242 commits read everything, in 0.8 s, at most 1.6 s (with a window of only a week it is 72 of 288). The others take 0.70 s to add a day and 0.04 s to drop one. Data in which no place repeats, such as phone positions with many decimals, needs it at every commit. The result is exact either way.
- **Reading everything got faster too.** Several threads each read a piece of the map, and points that share a pixel with the one before cost almost nothing. `verify` works the same way, and `manifest add` checks several new files at the same time.
- **What a rollup costs.** It repeats every point without its time, about half as much disk again: 1.65 GB on top of 3.09 GB for NYC. It is never made by itself, `manifest drop --file` removes it, and `manifest add` keeps it for the segments it covers. It answers when the question has no time window, or when the window holds all of its points.
- **Why the square root.** A polygon is answered by dividing the map into squares until one lies inside, outside, or holds at most 64 points. K files with a K-th of the points each stop log₂(K)/2 levels earlier, and every level doubles the squares along the border: 1/√K of the work for each file, √K for all of them. Measured on NYC's 28 months (√28 = 5.3), segments need 5.0 to 5.3 times the work of one file in the median, and at most 6.2 times, for each of the limits: squares, searches, comparisons with the border, points looked at, pieces found. A whole limit is about 20 ms of computing, so 64 segments end within about 0.2 s.
- **Files stay readable.** Segments of step 38 open as before and may be mixed with new ones. A manifest of step 38 gets its notes at its next commit. A program of step 38 refuses the new kinds by their flags, instead of answering wrongly. No released version has written `.gpsm` files yet.

| NYC, 668 million rides | Disk | Time index | Tiles of all time |
|---|---:|---|---:|
| one file | 3,180,606,944 B | 16 bits | 1.92 ms |
| 28 months, step 38 | 3,362,094,726 B | 11 to 16 bits | |
| 28 months | 3,088,242,334 B | 11 or 12 bits; 1 to 9 for the four last ones, which hold 2,090 points | 3.16 ms |
| 28 months and a rollup | 4,738,666,600 B | | 1.93 ms |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/gpt2.{h,c}`, `src/build.c`, `src/wm.{h,c}`, `src/area.{h,c}` | changed | the local start of the time index, and histograms whose bins fit it |
| `src/mapstats.{h,c}`, `tests/unit/test_mapstats.c` | added | the map's statistics: from notes and the files that change, or by reading everything |
| `src/parallel.{h,c}` | added | independent jobs on several threads |
| `src/tempfile.{h,c}` | added (moved out of `main.c`) | temporary files of every command disappear when a signal ends it |
| `src/manifest.{h,c}`, `src/main.c`, `src/server.c` | changed | commits that keep notes, rollups, checks before a manifest is published |
| `src/verify.c` | changed | time order checked in batches; work per pixel instead of per point and zoom |
| `wasm/gpsw.c`, `wasm/worker.js`, `www/app.js` | changed | the browser reader opens rollups; the page draws bins that begin before the first point |
| `docs/FORMAT.md`, `tools/format_ref.py`, `tools/gen_golden_format.py`, `tests/golden/format/` | changed | the three format additions, 43 new golden files (129 in all) |
| `tests/unit/`, `tests/fault/`, `tests/fuzz/`, `tests/e2e/test_manifest.py`, `tests/wasm/conformance.mjs` | changed | tests below |
| `tests/bench/split_pts.c`, `tests/validate/step-41.sh` | added | the check on real data |
| `docs/{DESIGN,TESTING,SIZE-LEDGER}.md`, `README.md`, `tools/size-gate.sh` | changed | commands, modules, budget |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_manifest.c`, `test_format_golden.c`, `format_ref.py` | width and start of the index against trying all widths; one dataset built the new way, step 38's way and mixed answers alike; what the format forbids is refused by C, Python and every command | an index wider than needed, histogram bins in the wrong place, a file that `verify` accepts and the server refuses |
| `test_mapstats.c`, `test_manifest.py` | statistics and every number in the notes = a count of the points one by one, after files come and go; notes with one wrong number are refused exactly when the number is untrue, and notes that contradict themselves always; one to eight threads count alike | a color scale or start view that is slightly wrong after a commit; points lost where one thread's part ends |
| `test_manifest.py`, `test_manifest.c` | a signal at any moment, also between two renames, leaves the old state or the new one and no other file; import, build, demo, render and merge refuse to write over a manifest or its files | copies of every added file left by Ctrl-C; a segment replaced by a picture |
| `test_manifest.c`, `test_manifest.py`, `conformance.mjs` | rollups through adding, joining and dropping, in C, over HTTP and in WASM; only the rollup is asked where it can answer | points counted twice or not at all |
| `test_fault.c` | every read, write, sync, rename and allocation failing in turn, for 10 kinds of commit and for `verify`; a wrong bit written silently at any place, also in the times that wait in temporary files; no file and no handle left behind | a manifest that names a missing or damaged file; `verify` calling a file corrupt because the disk or the memory failed |
| `test_verify.c` | times out of order across batches | a file with swapped times accepted |
| `test_manifest.py` | the Python reader takes a file of more than 100,000 timed points with two at one place | the reader stopping with a Python error: this step's new check of the time order did that until step 32's validator ran into it |
| `test_manifest.c` | polygons with 5,000 pieces in each of four segments are answered like in one file; a caller's own limits stay as they are | a year in months refusing what the same year in one file answers |
| `step-41.sh` | the same questions to one file, segments, and segments with a rollup, on real data; disk, speed and bytes read | any of the four flaws coming back |

```text
make check     unit 132 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed
               fault-inject 8041 sweeps (8902 faults injected) — 100% exact or clean error · e2e 243 passed 0 failed
make sanitize  the same tests, before the merge with the importer's correction: e2e 238 passed 0 failed 3 skipped
make tsan      also before it: unit 132, fuzz-replay 380, fault-inject 8041 sweeps, e2e 241 passed, no report
make check-data  all nine real datasets ok
```

## Review

Two rounds, both by all four reviewers, who could read but not change anything. Every finding is in the table. Three small changes came after the second round and were not reviewed again, only tested: the limits for polygons, a signal handler that keeps `errno`, and a table of zeros that had made the program 34 KB larger.

| Round | Finding | What happened |
|---|---|---|
| 1 · GPT 6.2, Opus | High: `gpstiles verify` accepted a time index that starts one bucket too early, which everything else refuses | fixed: one shared rule; a golden file for it |
| 1 · GPT 6.2 | High: a manifest that says a rollup covers other segments than it does gives wrong counts until `verify` is run | the server now compares their bounds and refuses. Only `verify` compares every point, as with the tiles stored in a file |
| 1 · GPT 6.3, GPT 6.2 | High: merged files were published without the full check the format document promises | fixed, with a test that writes a wrong bit |
| 1 · GPT 6.3 | High: `merge -o` of plain files could write over a segment that a manifest needs | refused |
| 1 · GPT 6.3 | High: after a power cut, a manifest could be on disk without the name of a file it needs | the folder is synced before the manifest; tested |
| 1 · GPT 6.3 | High: a commit could replace a good manifest with one that can't be opened, if the old one's numbers were wrong | checked before publishing |
| 1 · GPT 6.3 | High: if the last sync fails, the command reports an error although the new manifest is in place | kept, and now documented: both manifests are complete, and no file of either is removed |
| 1 · GPT 6.3 | High: two compactions at once, each into the other's folder, swap their contents | kept, and documented: each reads the other as it is at that moment, and no point is lost |
| 1 · Opus | Medium: a commit searched the other files for the densest pixels, and the limit on that search didn't count the part for the start view | the search is gone: measured on five months of ships it could still read half of all data, so the notes replaced it |
| 1 · GPT 6.2 | Medium: the Python reader didn't check the time order of repeated places | fixed; a golden file for it |
| 1 · GPT 6.2 | Medium: a file whose last time bucket is said to hold points but doesn't opens, and `info` shows that time | kept: counts stay right, and `verify` finds it. Checking it on every open would read more of each file |
| 2 · GPT 6.2 | High: notes with a right checksum could contradict themselves, and later commits would build on them | the reader now refuses them by five rules, in C and Python, with golden files; what a query reader must check is written down |
| 2 · GPT 6.3 | High: a wrong bit in the times that wait in temporary files during a merge changed times, and nothing noticed | the sum of all times is compared on every pass; tested by damaging every single write |
| 2 · GPT 6.3 | High: the manifest itself wasn't read back before it replaced the old one | done, and tested |
| 2 · GPT 6.3 | High: a plain merge that runs while a file is added could write over the new segment; a second look at the folder saw nothing | commands refuse the names that manifests give, so no moment is unguarded; each look opens the folder anew |
| 2 · GPT 6.3 | High: on a disk that ignores capitals, `-o fleet.GPSM` replaced `fleet.gpsm` | files are compared, not only names |
| 2 · GPT 6.3 | High: a wrong rollup could leave traces in the notes | statistics are always read from the segments |
| 2 · GPT 6.3 | High: a commit could publish a manifest that its reader refuses | what is written is parsed first, as every reader will |
| 2 · GPT 6.3 | High: `verify`'s last look at the open files left out the notes | done |
| 2 · GPT 6.3 | High: another program could exchange a new file just before it gets its name | not changed: whoever can write in the folder can exchange any file at any time. The reader compares each file's fingerprint when it opens |
| 2 · GPT 6.3, Opus | Medium: Ctrl-C during `manifest add` left complete copies behind | removed now, like the temporary files of the other commands |
| 2 · GPT 6.3, Fable, Opus | Medium: a failed read was called "wrong notes" or "wrong rollup" | `verify` tells a failed read, too little memory and damage apart |
| 2 · Fable | Medium: "as long as a noted pixel stays the densest" was wrong, and full reads come back in rolling windows | corrected and measured. The notes list 64 pixels instead of 16 now, which halves them |
| 2 · Opus, Fable | Medium: the threads were tested only on computers with several processors | tests use one to eight parts everywhere |
| 2 · Opus | Low: an error in a new file leads to "read everything" | not changed: never wrong, only slower when something fails anyway |
| 2 · all | Low: a test that read outside its table, a check that can't fail, a file mode, expected numbers in the browser test, this report's wording | fixed |
| 1 · Opus, Fable | Low: messages that called a rollup a segment, a wrapper only tests used, two checks that can never fail, help texts, histogram bars while the page still has old times | fixed |

Left for the developer to decide: none.

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| A segment's index is one bit wider than needed | `test_format_golden.c`, `test_manifest.c` |
| Two bins that meet inside a segment become one | `test_manifest.c`: histograms of the three ways to build |
| A new file's densest pixel is forgotten in the notes | `test_mapstats.c`, `test_manifest.c`: numbers differ from a count of the points |
| An edge of the start view that lies before the noted strips is taken all the same | `test_mapstats.c` |
| A pixel that goes on in the next thread's part counts as two | `test_mapstats.c`, after a new case; see below |
| A thread's part that lies inside one pixel is forgotten | `test_mapstats.c` |
| `verify` doesn't look at the notes | `test_manifest.c`: false notes with a valid checksum |
| `verify` ends a pixel one zoom too late | `test_verify.c` |
| Tiles ask the segments although the rollup would do | `test_manifest.c`: segments with overwritten points |
| A rollup is kept after its segments changed | `test_manifest.c` |
| A rollup isn't compared with its segments' bounds | `test_manifest.c`: a mask that names another segment |
| A manifest is published without checking that it opens | `test_manifest.c` |
| `verify` doesn't check where the time index starts | `test_format_golden.c` |
| A new file isn't read back | `test_fault.c`: "a damaged merged file got into the manifest" |
| The other new files stay when one of them is damaged | `test_fault.c`: "leaked temp file in manifest directory" |
| The folder isn't synced before the manifest | `test_fault.c`: "manifest in place before the names of its files were synced" |
| A wrong bit in times that wait in a temporary file isn't noticed | `test_fault.c`: "a wrong bit changed the merged data, and nobody noticed" |
| The manifest isn't read back | `test_fault.c`, the same message |
| A signal can cut the commit's last steps apart | `test_manifest.py`: a signal after each rename |
| Ctrl-C leaves temporary files | `test_manifest.py` |
| A failed commit leaves its new files, under their final or their temporary names (two breaks) | `test_fault.c` |
| A file that a manifest needs may be written over; only names are compared (two breaks) | `test_manifest.c` |
| Import, build, demo and render don't ask what they may write over | `test_manifest.py` |
| All segments share the polygon limits of one file | `test_manifest.c`: four days with 5,000 pieces each |
| A pixel may have more points than the one around it; two edges may count the same places differently (two breaks) | `test_format_golden.c`, `test_mapstats.c` |
| `verify` calls a file corrupt that can't be read | `test_fault.c`: each read of `verify` fails in turn |

The pixel that counts as two first went unnoticed: no test had a dense pixel across two threads' parts. The new case puts 800,000 points in a harbour, so that every part begins and ends inside one. The code was restored exactly afterwards: yes (scratch copies only).

## GitHub's checks

They were red after steps 38 and 40, for reasons that have nothing to do with wrong answers. All are repaired here:

| Job | Cause | Repair |
|---|---|---|
| Linux, GCC, ThreadSanitizer | `gpstiles verify` looked up the time of one pair of points after the other: 44 s for 70,000 points | this step's batches: 0.1 s |
| macOS | the job was stopped after 30 minutes; it needs about 35 on GitHub's machine | 60 minutes |
| Linux, Clang | `step-38.sh` wanted an answer within 0.1 ms on a machine that is shared with others, and that takes longer even for a single file | 64 segments are compared with one file, asked in turns; the 0.1 ms still hold on the developer's machine |

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-41.sh` (10 seconds) | `step 41: PASSED` | `ok  T-Drive as one file, 7 days, and 7 days with a rollup: 600 questions, the same answers (492 not empty, 1 refused)` · `ok  time bits per day [13, 14, 14, 14, 14, 14, 14] (the week: 16)` · `step 41: PASSED` |
| `STEP41_LARGE=1 bash tests/validate/step-41.sh` (6 minutes, 40 GB of disk) | NYC and AIS lines too | `ok  NYC as one file, 28 months, and with a rollup: 300 questions, the same answers (242 not empty, 1 refused)` · `ok  adding a day to 22 weeks of ships (1,216,355,854 points) read 34.6 MB of 5.32 GB (0.65%), 0.8 s in all` · `ok  a month of daily files that moves on for 121 days (255,724,383 points at the end): 15 of 242 commits read everything (0.8 s, at most 1.6 s); else adding a day takes 0.70 s and dropping one 0.04 s` · `step 41: PASSED` |
| `make wasm && bash tests/validate/step-36.sh` | the browser reader answers like the program | 117 of 117 golden files, 2,000 of 2,000 random questions, 100 of 100 flipped bits refused; `gpstiles.wasm` has 252,529 B |

## Deploy (after approval)

Not deployed: `make deploy` waits for the developer's word. The running service is still step 38's program.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.3 Astra, GPT 6.2 Astra (Codex), Claude Fable 5.2, Claude Opus 5.5 | reviews |

## Decisions

- **The start is stored in the file's header field that was there already**, with a flag. A new version of the time index would have made every reader carry two decoders.
- **The rollup is a whole `.gpt2` file, not just the pyramid of dense tiles.** Tiles that aren't dense need the points themselves, and a normal file can be checked, cached and served by code that exists.
- **A commit trusts the statistics and notes in the manifest it starts from.** They are protected by checksums, and `gpstiles verify M.gpsm` counts all of them again from the points.
- **Notes instead of a search.** A first version looked for the densest pixels in the other files' directories. It was right, but with ships that lie at anchor for months it read 2.5 of 5.3 GB to add one day. 34 KB of notes in the manifest settle the same questions, mostly without reading anything.
- **64 pixels per zoom.** A simulation on five months of daily ship positions, which predicts the program's own numbers, says: with 16 pixels 28 of 242 commits in a rolling month read everything, with 32 it is 17, with 64 it is 13, with 128 still 11. A separate `rest` for each file changes nothing.
- **What a merge can't check.** `build` sorts more points than fit into memory with temporary files, and a wrong bit in those isn't noticed. The points it was given are still there. A merge, whose sources `gc` may delete, checks everything it writes.
- **Not built:** a rollup with times (it would be the whole dataset twice), and rollups per year or month (the time index already answers those).

## Not verified

- Nothing here was measured on Linux or on a server disk; that is step 39, at the end of the roadmap. The tests run on Linux in GitHub's checks.
- The three small changes after the second review round had no second reader.
- The new readers were fuzzed for four minutes each (23 million runs, nothing found). The 24 CPU-hours that step 29 asks for run once for steps 41 and 42 together, and step 42's report has the result.
- `build`'s own temporary files aren't checked for wrong bits (see Decisions).

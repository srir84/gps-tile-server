# Step 52: Many clients at once

## Summary

| | |
|---|---|
| **Built** | The server answers many clients at the same time. Before, it refused questions that count points from the 21st client on, and whoever asked for little waited behind those who asked for much. Now it has room for 1,024 connections, as many threads as suit the processors, and places of their own for answers that take long. On this Mac 64 clients get 27,134 answers a second, where 73 of 100 questions were refused before, and whoever asks for little waits 0.1 to 0.4 ms beside 16 clients who ask for much, where it took 15 to 160 ms. Every answer is the same as before |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2027-01-02 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: Claude Fable 5.2 and Claude Opus 5.6 |

This step wasn't in the plan. The machine of its own (step 39) is to be asked by 1, 8, 32 and 64 clients. A first try of that on this Mac showed what it would have found.

## Design

DESIGN [§7.4](../DESIGN.md#74-many-questions-at-once-step-52) shows how it works.

| Problem | Answer |
|---|---|
| At most 4 of 8 threads counted, and 16 more questions could wait. The next one got a `503` | Three quarters of all connections may be questions that count. They all wait, until their time is over |
| 8 threads, on every machine | One for each processor and a quarter more, 8 to 64. `serve --workers N` sets another number |
| A question about all ships of five months takes a tenth of a second, one about a harbor a tenth of a millisecond. A few of the first kind hold up hundreds of the second | Who takes longer than 2 ms needs a place, and there are fewer places than threads (from three threads on). So a thread for short answers is free within 2 ms |
| Nobody knows before how long an answer will take. There are estimates for some kinds of question, but none for a tile, a histogram, busy places or zones | Nobody has to know. Each answer begins as a short one. If it still works after 2 ms and no place is free, it stops, waits for a place, and begins again |
| How can an answer stop anywhere, in any of a hundred functions, without leaving something behind? | As if the disk were broken: this read fails, and all that follow. Each function has a way out for that, and the tests with failing disks (since step 29) take those ways again and again |
| 128 connections, and whoever found them taken waited until somebody left | 1,024. And while somebody waits at the door, every eighth answer is the last one on its connection |
| In a container with a limit of two processors on a machine with 16, 20 threads use up the share of a tenth of a second at once, and then all of them stand still | The limit is read, and there is one thread more than it allows processors |
| With 1,024 connections, answers that nobody reads can fill the memory | All of them together may take 512 MiB. If one more doesn't fit, a client who is behind loses its answer, or the new one is refused: [see below](#answers-that-nobody-reads) |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/countswire.c`, `src/measure.c` | changed | small functions stay inside the loops that call them ([why](#found-on-the-way)) |
| `src/server.{c,h}` | changed | the queue with its four kinds, places, connections, who gets one when all are taken or no file is left, how many files the process asks for, which of the answers that nobody reads is given up |
| `src/threadctx.{c,h}`, `src/cache.{c,h}`, `src/ahead.{c,h}`, `src/ztable.{c,h}` | changed | a thread can be told to ask, after so much time, whether it may go on; each look into the cache and each read does that |
| `src/radix.{c,h}`, `src/parallel.c` | changed | how many processors the process may use |
| `src/sys.h`, `src/{area,cli,gpt2,main,manifest,measure,rows,values,verify}.c`, `src/manifest.h`, `Makefile` | changed | smaller release programs: 41 functions are no longer copied into the ones that call them, and the large structs have their small fields first, where an instruction reaches them with a short offset |
| `src/help.txt`, `src/main.c`, `src/cli.{c,h}` | changed | `serve --workers`; `gpstiles help metrics`: what each number in `/metrics` means, packed until somebody asks |
| `src/import.c`, `tests/unit/test_import.c` | changed | which characters can be in a number is no longer looked up in a list ([why](#found-on-the-way)) |
| `bench/clients.c`, `bench/step52.py`, `bench/results/step52/` | added | clients that compare every answer, what this step measures with them, and the results |
| `bench/unread.py` | added | the simulation [below](#answers-that-nobody-reads) |
| `tests/e2e/test_clients.py`, `tests/validate/step-52.sh` | added | tests below |
| `tests/unit/{test_server,test_threadctx,test_ahead,test_radix}.c`, `tests/fault/{fault_inject.{c,h},fault_values.c}` | changed | the queue, the places, the clock; each kind of question stopped at each look at the clock |
| `tests/e2e/{test_server,test_fast_server,test_values,test_step27,test_step28,test_snapshot_basemap,test_cli,test_review_script}.py`, `tests/validate/step-{22,27}.sh` | changed | they wanted the old limits: 128 connections, and 20 questions that count; or the lists of options and steps |
| `docs/{DESIGN,TESTING,SIZE-LEDGER}.md`, `docs/steps/README.md`, `docs/images/how-it-works.svg`, `README.md`, `SECURITY.md`, `bench/README.md` | changed | what it is, how it works, how to measure it |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_clients.py` | 200 clients ask at once, twice, each something else | a question that is refused because others ask in the same moment; a client that gets another one's answer |
| the same file | short questions while long ones of every kind wait, with 2, 3, 8 and 12 threads; who leaves while it waits, is put back or is answered; a question that is put back late | long ones that take all threads; a place that is never given back; a question that waits for twice as long as it may |
| the same file | 1,024 connections and one more; few files, and fewer than the connections need; a manifest that is replaced while few files may be open; 128 clients that go on asking while one more waits | a server that takes more connections than it can open files; old numbers told for ever; somebody who waits for ever |
| the same file | answers that nobody reads beside some that are read slowly, or that are small | memory that fills up; an answer that is broken off although its client reads it fast enough |
| `fault_values.c` | 17 questions of every kind, each stopped at one look at the clock after the other (if there are more than 150, at the first 50, the last 50 and some between), then asked again | a function that takes "stopped" for "there is nothing" and gives a wrong answer; memory or files left behind |
| `test_server.c`, `test_threadctx.c` | the queue's order; how many threads and places; that somebody is asked once, after the time that was set, although only each 16th look into the cache looks at the clock | one kind that is forgotten in the queue; a clock that is looked at too often, or never |
| `test_clients.py`, last test | `bench/clients.c` against a server that gives wrong answers | a measurement that calls wrong answers fast |
| `step-52.sh` | 1 to 700 clients with 600 questions about taxis, whose answers come from the raw points; 1,100 clients with tiles; short questions beside long ones about all ships; a container | an answer that is wrong only when many ask |

```text
make check     unit 283 passed · fault-inject 60,095 sweeps (61,322 faults) exact or a clean error · fuzz-replay 446 inputs, 472 golden files, 43 sidecars · e2e 415 passed 0 failed 0 skipped in 57 files
make sanitize  unit 283 passed · 60,054 sweeps (61,031 faults) · e2e 411 passed 0 failed 4 skipped · no report
make tsan      unit 283 passed · 60,195 sweeps (61,859 faults) · e2e 412 passed 0 failed 3 skipped · no report
contract.c     719,238 checks passed, 0 failed (macOS)
Linux arm64    GCC and Clang, each plain and under both sanitizers: unit 283 passed · 60,019 to 60,160 sweeps (60,887 to 61,331 faults) · fuzz-replay 446 inputs, 43 sidecars · contract.c 718,968 to 751,862 checks · the browser reader's own test 5 passed · no report
make check     in Ubuntu with GCC, without Chrome: unit 283 · e2e 329 passed 0 failed 86 skipped
FORMAT.md      617 of 617 golden files judged rightly by the independent Python reader; the browser reader's own test passes
```

Four of the end-to-end tests were run again on their own, in each of the three builds: three that need DuckDB, which wasn't there in the first run, and one that had failed because of how it was started ([Found on the way](#found-on-the-way)).

## How many clients

T-Drive's 10,064,891 positions of taxis, and 600 questions of step 47's race: how many points are in this box, in this hour or on this day? Each client has a connection of its own and asks the next question as soon as it has its answer, for 4 seconds. Each answer is compared with the right one, which comes from the raw points. Both programs ran on this Mac with its 16 processors, and the clients beside them.

| Clients | Step 51: right answers a second | Half / 95 of 100 within | Refused | **Step 52** | Half / 95 of 100 within | Refused |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 3,144 | 0.30 / 0.61 ms | none | **3,261** | 0.29 / 0.58 ms | none |
| 8 | 16,291 | 0.47 / 0.82 ms | none | **21,244** | 0.35 / 0.76 ms | none |
| 32 | 12,273 | 1.71 / 2.27 ms | 70% of 161,602 | **27,110** | 1.13 / 1.89 ms | none |
| 64 | 11,133 | 2.47 / 3.24 ms | 73% of 166,802 | **27,134** | 2.30 / 3.33 ms | none |
| 200 | 10,571 | 5.26 / 7.59 ms | 75% of 167,663 | **26,018** | 7.62 / 9.50 ms | none |

Step 51 gave a `503` to all the others. With step 52 the longest answer of these 20 seconds took 36 ms.

Map tiles don't count as questions that count points, and were never refused. They come faster as well. These are 27 tiles of Beijing, as numbers, the way the page asks for them:

| Clients | Step 51: tiles a second | Half / 95 of 100 within | **Step 52** | Half / 95 of 100 within |
|---:|---:|---:|---:|---:|
| 1 | 1,470 | 0.68 / 0.94 ms | **1,560** | 0.64 / 0.89 ms |
| 8 | 10,631 | 0.72 / 1.25 ms | **11,404** | 0.67 / 1.15 ms |
| 32 | 10,730 | 2.94 / 3.59 ms | **18,036** | 1.63 / 2.72 ms |
| 64 | 10,493 | 6.06 / 6.71 ms | **17,289** | 3.53 / 5.22 ms |
| 200 | 10,197 | 12.50 / 13.42 ms | **15,769** | 12.64 / 17.05 ms |

With 200 clients half of step 51's tiles look just as fast, because it let only 128 clients in. The others waited at the door for up to 1.3 seconds.

## Short questions beside long ones

4 clients ask how many ships were ever in a box as large as a harbor, among 1,216,355,854 positions of five months. Alone that takes 0.07 to 0.08 ms. Now 16 others ask for much at the same time. Half of the 4 clients' answers, and 95 of 100 of them, took at most:

| What the 16 ask for | Step 51 | **Step 52** | The 16 clients' answers a second, before and now |
|---|---:|---:|---:|
| The points in a polygon over five months, in 256 pieces of time | 55.6&nbsp;/&nbsp;69.9&nbsp;ms | **0.24&nbsp;/&nbsp;0.73&nbsp;ms** | 231 → 211 |
| The busiest places of a sea in some weeks | 151&nbsp;/&nbsp;199&nbsp;ms | **0.20&nbsp;/&nbsp;0.67&nbsp;ms** | 82 → 66 |
| The points in a polygon in some weeks | 24.4&nbsp;/&nbsp;28.7&nbsp;ms | **0.37&nbsp;/&nbsp;1.04&nbsp;ms** | 540 → 743 |
| The points in a box in some weeks | 21.0&nbsp;/&nbsp;25.2&nbsp;ms | **0.41&nbsp;/&nbsp;1.11&nbsp;ms** | 629 → 740 |
| A map tile of a whole sea in some weeks | 14.8&nbsp;/&nbsp;31.0&nbsp;ms | **0.25&nbsp;/&nbsp;0.81&nbsp;ms** | 575 → 460 |
| How many different ships of each type in a box | 160&nbsp;/&nbsp;219&nbsp;ms | **0.09&nbsp;/&nbsp;0.24&nbsp;ms** | 79 → 99 |

99 of 100 took at most 1.8 ms. The longest one took 141 ms.

Who asks for much pays for it in three of the six cases: 9 % fewer histograms, and a fifth fewer lists of busy places and tiles of a whole sea. A thread stays free for the short ones, and what was stopped begins again. In the other three cases there are more threads than before and so 18 to 38 % more answers.

## Answers that nobody reads

A client can ask for 12 MB and then read nothing. The answer waits for it in the server's memory, and with 1,024 connections that could be many GB. So all answers that wait may take 512 MiB together. What if one more doesn't fit?

| Rule | What is wrong with it |
|---|---|
| The one that has waited longest goes | The first version. One bad client with 50 connections is enough, and everybody with a slow line loses the answer: a phone that reads 0.6 MB in ten seconds is always older than the bad ones, which ask again at once |
| The one with the most left goes | Whoever has just begun goes, and so does everybody who asks for much |
| **The one who would have to hurry most goes** | This step. Each client has a minute for an answer (6 times `--timeout`). Whoever has used half of it and has read clearly less than half is behind. Of those who are behind, the one goes that would have to read fastest from now on |

Nobody loses an answer for nothing: if giving up all who are behind doesn't make enough room, or if the new answer is so large that its own client would have to hurry as much, the new one is refused with a `503`, and nobody else loses anything.

Two small margins belong to it. The first bytes of an answer take a while, so nobody is behind by less than a fiftieth of their time: else an honest client would lose a large answer that has only just begun. And an answer goes only if its client would have to hurry at least a tenth more than the new one's: else clients that read nothing would take each other's places, again and again, and the honest ones would find none.

The server asks the system how much of an answer is still on its way (`SO_NWRITE` on macOS, `TIOCOUTQ` on Linux). Linux takes up to 2.5 MB of an answer at once from a server on the same machine, and without that question a client that reads nothing would look like one who has read everything.

`bench/unread.py` plays 100 seconds of the first rule and of this server's, with honest and bad clients. Each cell has the honest clients' answers: got whole / **broken off** / refused before they began. Most clients ask again a second later; where 37 a second come, each asks only once. The two systems differ in how much of an answer they take out of the server's hands: 0.4 MB on each side for macOS, 0.1 MB for Linux, which is little for Linux and so the harder case.

| Who reads badly | Honest clients read | macOS, oldest first | macOS, this server | Linux, oldest first | Linux, this server |
|---|---|---:|---:|---:|---:|
| 50 clients read nothing of 12 MB | 0.6 MB at 60 KB/s | 100 / **5,885** / 0 | 2,800 / 0 / 11 | 0 / **5,868** / 0 | 1,100 / 0 / 0 |
| 50 clients read 12 MB at 1 KB/s | 0.6 MB at 60 KB/s | 100 / **5,885** / 0 | 2,800 / 0 / 11 | 0 / **5,868** / 0 | 1,100 / 0 / 0 |
| 50 clients read nothing of 12 MB, and there are more honest ones | 0.6 MB at 60 KB/s | 100 / **6,540** / 0 | 2,800 / 0 / 11 | 0 / **6,575** / 0 | 1,100 / 0 / 0 |
| | 3 MB at 0.3 MB/s | 0 / **1,318** / 0 | 220 / 0 / 0 | 0 / **1,312** / 0 | 200 / 0 / 0 |
| | 12 MB at 2 MB/s | 0 / **331** / 0 | 18 / 0 / 372 | 0 / **330** / 0 | 30 / 0 / 302 |
| 850 clients read nothing of 0.7 MB | 0.6 MB at 60 KB/s | 647 / **5,875** / 0 | 2,667 / 0 / 436 | 0 / **6,038** / 0 | 1,001 / 0 / 1,056 |
| | 3 MB at 1 MB/s | 85 / **589** / 0 | 340 / 0 / 32 | 10 / **602** / 0 | 22 / 0 / 898 |
| 200 clients read nothing of 3.3 MB | 0.6 MB at 60 KB/s | 100 / **7,011** / 0 | 2,702 / 0 / 364 | 0 / **7,061** / 0 | 1,100 / 0 / 0 |
| | 3 MB at 0.3 MB/s | 0 / **1,414** / 0 | 203 / 0 / 109 | 0 / **1,418** / 0 | 200 / 0 / 0 |
| | 12 MB at 2 MB/s | 0 / **357** / 0 | 5 / 0 / 454 | 0 / **355** / 0 | 5 / 0 / 453 |
| all are honest, and a few too many | 3 MB at 0.5 MB/s, 37 a second | 0 / **3,522** / 0 | 3,168 / 0 / 356 | 0 / **3,522** / 0 | 2,843 / 0 / 682 |
| all are honest, and far too many | 3 MB at 0.5 MB/s, 300 clients | 0 / **11,712** / 0 | 3,204 / 0 / 11,634 | 0 / **11,712** / 0 | 2,848 / 0 / 11,644 |
| the same, and some ask for more | 3 MB at 0.5 MB/s, 300 clients | 0 / **15,324** / 0 | 2,716 / 0 / 14,457 | 0 / **15,324** / 0 | 2,340 / 0 / 14,720 |
| | 12 MB at 2 MB/s, 20 clients | 0 / **1,024** / 0 | 120 / 0 / 1,219 | 0 / **1,024** / 0 | 127 / 0 / 1,153 |

With this server's rule no honest client lost an answer that had begun, in any of these cases. Bad clients still cost something: while they are there, new answers are refused, the larger the more often. Of those of 12 MB at least nine in ten were, of those of 0.6 MB between none and half. Without the bad clients none of them would be, as all honest answers in these cases together take 180 MB at most.

## Against ClickHouse

The same kind of test with step 47's two large datasets, its questions and ClickHouse's tables that did best there. Each server has a container with 4 processors and 4 GiB of memory to itself, and the clients are in another one. ClickHouse 26.11.20.21 ran three times: with one thread for a question, which suits many clients; with four, which suits few; and with one while it takes only 4 questions at a time and lets the others wait. The tables have the right answers a second, and the milliseconds that half / 95 of 100 of them took at most. Nobody was refused, and no answer was wrong.

**New York's taxis,** 668,475,278 points:

| Clients at once: | 1 | 8 | 32 | 64 | 200 | Quick ones alone | Quick ones beside 16 |
|---|---:|---:|---:|---:|---:|---:|---:|
| `gpstiles --by-time` | 778/s<br>0.53&nbsp;/&nbsp;4.03 | 2,253/s<br>3.25&nbsp;/&nbsp;7.12 | 2,245/s<br>13.8&nbsp;/&nbsp;19.6 | 2,159/s<br>28.8&nbsp;/&nbsp;36.2 | 2,137/s<br>90.9&nbsp;/&nbsp;101 | 0.10&nbsp;/&nbsp;0.15 | 9.90&nbsp;/&nbsp;12.0 |
| `gpstiles`, points by place only | 92/s<br>9.70&nbsp;/&nbsp;23.4 | 182/s<br>43.9&nbsp;/&nbsp;67.5 | 172/s<br>193&nbsp;/&nbsp;227 | 171/s<br>388&nbsp;/&nbsp;428 | 170/s<br>1,226&nbsp;/&nbsp;1,294 | 15.9&nbsp;/&nbsp;26.3 | 70.6&nbsp;/&nbsp;89.6 |
| ClickHouse, one thread a question | 251/s<br>2.90&nbsp;/&nbsp;7.82 | 668/s<br>6.13&nbsp;/&nbsp;56.3 | 746/s<br>28.4&nbsp;/&nbsp;97.6 | 767/s<br>83.7&nbsp;/&nbsp;191 | 738/s<br>242&nbsp;/&nbsp;596 | 1.95&nbsp;/&nbsp;2.56 | 7.20&nbsp;/&nbsp;62.6 |
| ClickHouse, 4 threads a question | 249/s<br>2.72&nbsp;/&nbsp;7.93 | 655/s<br>6.39&nbsp;/&nbsp;56.2 | 707/s<br>29.6&nbsp;/&nbsp;98.0 | 732/s<br>86.0&nbsp;/&nbsp;195 | 691/s<br>279&nbsp;/&nbsp;615 | 1.89&nbsp;/&nbsp;3.11 | 8.62&nbsp;/&nbsp;65.0 |
| ClickHouse, one thread a question, 4 questions at a time | 235/s<br>3.29&nbsp;/&nbsp;8.21 | 691/s<br>9.03&nbsp;/&nbsp;34.1 | 666/s<br>47.0&nbsp;/&nbsp;66.4 | 672/s<br>95.1&nbsp;/&nbsp;110 | 672/s<br>297&nbsp;/&nbsp;325 | 2.13&nbsp;/&nbsp;3.51 | 35.1&nbsp;/&nbsp;54.6 |

**Ships,** 1,216,355,854 points:

| Clients at once: | 1 | 8 | 32 | 64 | 200 | Quick ones alone | Quick ones beside 16 |
|---|---:|---:|---:|---:|---:|---:|---:|
| `gpstiles`, points by place only | 364/s<br>2.11&nbsp;/&nbsp;7.47 | 992/s<br>6.91&nbsp;/&nbsp;16.0 | 902/s<br>29.5&nbsp;/&nbsp;63.9 | 844/s<br>61.0&nbsp;/&nbsp;128 | 858/s<br>190&nbsp;/&nbsp;386 | 0.80&nbsp;/&nbsp;2.25 | 18.2&nbsp;/&nbsp;38.8 |
| ClickHouse, one thread a question | 156/s<br>3.78&nbsp;/&nbsp;18.7 | 442/s<br>7.39&nbsp;/&nbsp;68.1 | 508/s<br>56.9&nbsp;/&nbsp;191 | 510/s<br>97.4&nbsp;/&nbsp;324 | 506/s<br>317&nbsp;/&nbsp;968 | 2.55&nbsp;/&nbsp;4.16 | 10.9&nbsp;/&nbsp;69.1 |
| ClickHouse, 4 threads a question | 162/s<br>3.65&nbsp;/&nbsp;18.4 | 430/s<br>7.85&nbsp;/&nbsp;70.3 | 465/s<br>65.3&nbsp;/&nbsp;197 | 495/s<br>98.0&nbsp;/&nbsp;351 | 462/s<br>389&nbsp;/&nbsp;974 | 2.55&nbsp;/&nbsp;4.45 | 11.0&nbsp;/&nbsp;68.8 |
| ClickHouse, one thread a question, 4 questions at a time | 154/s<br>3.82&nbsp;/&nbsp;19.1 | 552/s<br>11.3&nbsp;/&nbsp;34.6 | 440/s<br>73.8&nbsp;/&nbsp;100 | 441/s<br>142&nbsp;/&nbsp;183 | 446/s<br>447&nbsp;/&nbsp;496 | 2.65&nbsp;/&nbsp;4.26 | 79.0&nbsp;/&nbsp;99.5 |

*Quick ones* are the smallest boxes within an hour, asked by 4 clients: first alone, then beside 16 clients who ask for the widest boxes within a day.

- **With the points in the order of time as well** gpstiles gives 2.8 to 3.3 times as many answers a second as the best of ClickHouse's three runs in New York.
- **By place only** it gives 22 to 37 % of ClickHouse's there: an answer takes 11 to 15 ms of a processor, where ClickHouse's takes 4 to 6 with one thread. On the ships it gives 1.7 to 2.3 times as many.
- **Quick ones beside long ones** have to wait here: 9.9 and 18.2 ms for half of them, more than with ClickHouse (7.2 and 10.9 ms). For the slowest 5 of 100 it is the other way round: 12 and 39 ms against 63 and 69. A wide box within a day takes gpstiles 1 to 3 ms in New York, so most of these count as short ones, too. On the ships it takes longer, but that shows only when the first 2 ms are over. Either way the quick ones stand in one queue with them.
- **One of the four processors is idle** with gpstiles: of the 5 threads it has there, only 3 may count. By time and on the ships it used 3.0 processors, by place only 2.4 to 2.6, and ClickHouse all four.

The last two are the server's own fault, and [what comes next](#next).

## How large, and how much memory

| Package | Size | After step 51 | Below 524,288 B |
|---|---:|---:|---:|
| `macos-arm64` | 500,320 B | 500,272 B | 23,968 B |
| `linux-x86_64` | 504,808 B | 507,104 B | 19,480 B |
| `linux-arm64` | 495,560 B | 492,992 B | 28,728 B |

What the new code takes is saved elsewhere: the help texts of `/metrics` are packed, functions that run once for a file or a question are no longer copied into the ones that call them, and five more files are compiled for size. CI also builds packages with Ubuntu's compilers. The largest of these, GCC's for x86-64, has room for 8,593 B more, and CI wants at least 8,192 B.

The memory that one question takes, measured with all 8,092,890 positions of ships of one day (2023-01-15), without the cache:

| Question | Most memory of the process |
|---|---:|
| How many different ships in each minute, in a file without tracks | 106 MB |
| The same for each five minutes | 66 MB |
| Average speed in each two seconds (43,200 groups) | 43 MB |
| Average speed in each minute | 31 MB |
| How many different ships in each minute, or the average speed of each ship, in a file with tracks | 3 to 5 MB |

The first one isn't the most there is: a question may find 8,388,608 different pairs of a group and a name, and twice as many lie in memory before they are put in order. That is 135 MB, and a few more for each of its threads.

## Review

Four readers (Claude Fable 5.2) read one part each: the queue and its places, the way an answer stops, connections and limits, the tests. They only read. Then four others (Claude Opus 5.6) tried to refute each finding. All 20 were right. Three of the repairs that came with them would have done harm, though, and others took their places.

| Finding (severity) | What happened |
|---|---|
| A manifest that was replaced is never opened again if the process may only open few files, because all of them were kept for connections: the old numbers are told for ever (high) | fixed: two versions of each manifest have their files. Tested |
| Long counts that come one after the other can take all connections: each was tried at once and then put back, and nobody looked how many wait already (medium) | fixed: whoever counts is counted first. Tested |
| The files of zones' tables weren't counted (medium) | fixed, tested |
| Answers that nobody reads can take many GB with 1,024 connections (medium) | fixed: 512 MiB together; beyond that, those lost theirs who had had the most time. (The second reading showed what was wrong with that.) Tested |
| In a container with a limit of processors there were as many threads as the machine has processors (medium) | fixed: `cpu.max` is read. Tested |
| Questions about zones were never asked whether they take long (medium) | fixed, tested |
| The tests didn't show for each kind of question that it is stopped; zones weren't there at all; nor was the real limit of 2 ms, as the tests use a shorter one (3 × medium) | tests added |
| Two tests summed up 40,000 numbers for each answer in Python, so that connections were closed in the meantime, or the questions never came together (medium, low) | the sums are made once before |
| A question that was put back could wait for twice as long as it may; with two threads a long count held up the map; `demo` didn't ask the system for more files; `--workers`' default in the help was wrong; the documents told the old limits; an answer that had stopped still told the system what it was going to read; two older checks wanted the old limits; tests for 1,024 connections and the number of threads were missing (9 × low) | fixed, tested |

A second round read all of it anew, with the repairs: four readers (two of each model), and for each one of the other model that tried to refute what was found. They had 39 findings, 10 medium and 29 low, and none was refuted. Two of the repairs from the first round had faults of their own.

| Finding (severity) | What happened |
|---|---|
| One client that reads nothing makes everybody on a slow line lose the answer that is on its way; and with a little too much load hardly anybody gets a whole one (medium, low) | fixed: [another rule](#answers-that-nobody-reads). Tested |
| If no file is left for a connection that waits, nobody makes room for it, and macOS turns it away (low) | fixed: for two seconds the server behaves as if it were full. Tested |
| Files for zones were counted with the parts that a manifest has at the start, but it may grow; and for plain files none were counted (2 × low) | fixed: as many parts as there may ever be. Tested |
| A question may find no place although one is free, if two ask at the same moment (low) | fixed |
| `step-52.sh` said "all right" although some of 1,100 clients never got an answer (medium) | fixed: `clients.c` counts them, and the check wants none |
| The measuring clients counted refusals and wrong answers in the rate, so that a server that refuses much looked fast (medium) | fixed: only right answers count |
| The race gave ClickHouse four threads for a question and three processors, and the limit punishes just that (medium) | fixed: it runs with one thread and with as many as there are processors, and the table shows both |
| A planted bug wasn't caught; tests that open more than 128 connections in a row, or that wait for the crowd, could fail on a busy Mac (medium, 2 × low) | fixed |
| No test saw it when the files of a replaced manifest are never given back (medium) | test extended |
| `step-52.sh` compared two speeds without any tolerance (medium) | fixed |
| The README's picture still showed 8 workers; "every answer can be kept" by a proxy; a command that failed as it was written (3 × medium) | fixed |
| A function was kept apart that is called once for each imported row; comments, words and numbers that were out of date or unclear; what the table of `bench/step52.py` left out; how long a question waits and how much memory the server may take were told nowhere but here (21 × low) | fixed |
| A limit of processors above the container isn't seen (low) | told in the README and below |

Two rounds are the limit. But so much was repaired in the second one that the repairs, and only they, were read once more: by three readers, and by one of the other model for each. Of 35 findings they confirmed 31, 4 of them medium and 27 low. For the second finding below, both suggested repairs would have let questions that count take all connections again, so a third one took their place.

| Finding (severity) | What happened |
|---|---|
| An answer that has just begun counts as one that is behind, as nobody has read anything yet: so a steady client can lose a large answer to a smaller new one (medium) | fixed: the two margins [above](#answers-that-nobody-reads). In the simulation 74 to 90 such answers were broken off before, now none. Tested |
| For two seconds after the system had no file for one more connection, a server with one to three connections refused all questions that count (medium) | fixed: the share is rounded up. Tested |
| The same two seconds came after any other error of `accept()`, too, like a client that gives up at the door (low) | fixed: only if files or memory are missing. Tested |
| Two tests had too little time for a slow machine, and one waited for ever if the server hung up (2 × medium) | fixed |
| In tests and tools: loops without an end if nothing is right, three chances to fail on a busy Mac, numbers that the tables left out, a wait that was counted nowhere, and how ClickHouse is asked in the race (13 × low) | fixed |
| In the documents: words that said too much, too little, or not what the program does (13 × low) | fixed |

## Found on the way

| Found by | What it was |
|---|---|
| The first load test, before anything was changed | The server gives a `503` from 21 clients on: 37,583 of 47,890 questions of 64 clients. And with 200 clients 72 wait for a connection |
| The first version, beside 16 clients with long questions | More threads alone don't help: short counts took 107 ms instead of 223. Only places for long answers do |
| The second version, which asked only questions with an estimate | It asked at the moment when the price was known. Histograms, busy places and polygons have no such moment, and short questions took 42 and 102 ms beside them |
| A full server | Whoever finds all connections taken gets one only after somebody has asked 100 questions: with slow ones that is never. So every eighth answer makes room |
| The start of the server | It took 18 ms longer and 32 MB more: the help texts of `/metrics`, which are packed since this step, were unpacked at once. Now that is done for the first one who asks for `/metrics`: once in the server's life nobody else is answered for about 20 ms |
| Measuring step 51 once more | `import` took 31 % more processor time than after step 50, and its source was the same: 1.85 instead of 1.41 billion cycles for 2 million rows. It looked up each character in a list of the 15 that a number can have. macOS searches such a list in pieces that begin at a multiple of 16 bytes, and in the program that this Mac's compiler had made the list had moved across such a border. In the packages that GitHub's compiler makes it hadn't. Now each character is compared instead: with both compilers `import` takes 12 to 13 % less than after step 50, and writes the same bytes |
| Measuring step 51 beside this step once more, at the end | Map tiles as numbers took 12 % longer than before, and questions by the hour 8 to 10 %. To keep the programs small, this step has five files compiled for size alone (`-Oz`), and then the compiler hardly ever copies a function into the ones that call it, not even one of three instructions that is called for each of a tile's 65,536 cells. Now those few are always copied, and the cells' places come from a table of 16 instead of being worked out one by one. It takes about 100 bytes. Writing a tile's numbers takes 0.33 ms on macOS, as before, and on Linux 0.30 to 0.32 ms instead of 0.48. Questions by the hour are within 2 % of step 51 |
| The last run of all tests, which was started in the background | The test of a `build` that is stopped with Ctrl-C failed in all three builds: a shell starts what runs in the background with Ctrl-C ignored, and `gpstiles` keeps that on purpose. The test now starts it the way a terminal does |
| The measuring clients | On macOS a connection that waits to be accepted is turned away if 128 others wait as well, whatever the program asks for. They try again |

## Proof the tests catch bugs

99 mistakes were put into a copy of the program and of what measures it, one at a time, and the tests ran on each. All 99 are caught by the tests as they are now, and the same tests pass without them. 11 of them slipped through at least once before, because a test was missing or not sharp enough, or because they were planted where they change nothing.

<details><summary>The 99 bugs, and what caught each</summary>

| Planted bug | Caught by |
|---|---|
| No more than 16 questions may wait, as before | `test_two_hundred_clients_at_once_get_their_answers` |
| One question less may wait than there is room for | `test_tiles_of_chosen_points_leave_workers_for_others` |
| As many questions may wait as there are connections, so that nobody else gets one | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| Everybody who takes long gets a place | `test_who_is_put_back_still_gets_the_right_answer` |
| Those who count may take all places | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| A tile gets no place while those who count have theirs | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| There are as many places as workers | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| All who count may do so for long | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| No long question gets a place again after it was put back | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| The place that was taken for a question that turned out to be quick is never given back | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| A tile that gets a place takes one of those who count, too | `test_who_is_put_back_still_gets_the_right_answer` |
| A place isn't given back when the answer is there | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| A place isn't given back when its client has left | `test_who_leaves_gives_its_place_back` |
| Who has left still waits | `test_who_leaves_gives_its_place_back` |
| Who was put back gets the place, but is broken off again | `test_who_is_put_back_still_gets_the_right_answer` |
| An answer that was broken off is given | `test_who_is_put_back_still_gets_the_right_answer` |
| A tile that was broken off is given | `test_who_is_put_back_still_gets_the_right_answer` |
| Nobody is asked whether it takes long | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| Tiles may take as long as they like | `test_who_is_put_back_still_gets_the_right_answer` |
| Histograms, busy places and zones may take as long as they like | `test_who_is_put_back_still_gets_the_right_answer` |
| Who finds everything in the cache isn't asked | `fault_values.c`: zones, for each ten minutes |
| Who reads isn't asked | `test_who_is_put_back_still_gets_the_right_answer` |
| A file that isn't read any more looks as if it had ended | `fault_values.c`: a tile |
| Who was broken off goes on at the next look | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| The time that the last answer took counts for the next one | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| Who ended once ends at once the next time | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| Who waits for a place for long ones goes before everybody | `test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much` |
| The first one in the queue goes on, whatever it waits for | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| The number of workers is ignored | `test_the_number_of_workers_can_be_chosen` |
| All workers may count | `test_the_number_of_workers_can_be_chosen` |
| The last connections are never looked at | `test_there_are_as_many_connections_as_the_system_allows` |
| When one leaves, the ones behind it are forgotten | `test_there_are_as_many_connections_as_the_system_allows` |
| When a new one takes a free place, the ones behind it are forgotten | `test_there_are_as_many_connections_as_the_system_allows` |
| As many connections as there are places, however few files there may be | `test_there_are_as_many_connections_as_the_system_allows` |
| With few files there are fewer than 128 connections | `test_there_are_as_many_connections_as_the_system_allows` |
| A connection that ends leaves its place taken | `test_many_requests_in_a_row_are_all_answered` |
| Who finds no place waits until somebody leaves | `test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking` |
| All lose their places for one who waits | `test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking` |
| They still lose them when nobody waits any more | `test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking` |
| A full server looks all the time whether somebody waits | `test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking` |
| A full server never looks whether somebody waits | `test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking` |
| A container's limit isn't looked at | `test_a_container_gets_one_worker_more_than_it_may_use` |
| Half a processor is no limit | `test_a_container_gets_one_worker_more_than_it_may_use` |
| A container's share is rounded up | `test_a_container_gets_one_worker_more_than_it_may_use` |
| A limit above the number of processors counts | `test_a_container_gets_one_worker_more_than_it_may_use` |
| The number of processors is the container's, but not the number of workers | `test_a_container_gets_one_worker_more_than_it_may_use` |
| A container's limit is more than what --workers says | `test_a_container_gets_one_worker_more_than_it_may_use` |
| The measuring clients don't look at a wrong body's last bytes | `test_the_measuring_clients_find_every_wrong_answer` |
| The measuring clients take a longer answer for the right one | `test_the_measuring_clients_find_every_wrong_answer` |
| The measuring clients take a refusal for an answer | `test_the_measuring_clients_find_every_wrong_answer` |
| The measuring clients forget who got no answer | `test_the_measuring_clients_find_every_wrong_answer` |
| Refusals make the measured server faster | `test_the_measuring_clients_find_every_wrong_answer` |
| The measuring clients don't tell who never got an answer | `test_the_measuring_clients_find_every_wrong_answer` |
| Whom macOS turned away counts as a lost answer | `test_the_measuring_clients_find_every_wrong_answer` |
| What was wrong in the warm-up isn't told | `test_the_measuring_clients_find_every_wrong_answer` |
| The files of a replaced manifest are never given back | `test_a_manifest_is_replaced_although_few_files_may_be_open` |
| A count that was tried and put back isn't counted among those who wait | `test_those_who_count_leave_connections_for_everybody_else` |
| Who is put back may wait for as long again | `test_who_is_put_back_does_not_wait_twice_as_long` |
| Who is put back may only wait for a sixth of the time | `test_who_is_put_back_keeps_its_time` |
| Two seconds are short in the program itself | `test_two_milliseconds_are_long` |
| No files are kept for a manifest that is replaced | `test_a_manifest_is_replaced_although_few_files_may_be_open` |
| With few files no manifest is ever replaced | `test_a_manifest_is_replaced_although_few_files_may_be_open` |
| The files of a manifest are counted once only | `test_there_are_as_many_connections_as_the_system_allows` |
| Only the parts that a manifest has now are counted for zones | `test_there_are_as_many_connections_as_the_system_allows` |
| The files of zones aren't counted for a file alone | `test_there_are_as_many_connections_as_the_system_allows` |
| The server doesn't ask for more files | `test_the_server_asks_for_as_many_files_as_it_needs` |
| The server asks for too few files | `test_the_server_asks_for_as_many_files_as_it_needs` |
| Nobody looks at how much is unread | `test_answers_that_nobody_reads_do_not_fill_the_memory` |
| The oldest of the unread answers is given up, whatever its size | `test_answers_that_nobody_reads_do_not_fill_the_memory` |
| The new answer is sent although there is no room | `test_answers_that_nobody_reads_do_not_fill_the_memory` |
| A new answer never gets the room of those who don't read | `test_answers_that_nobody_reads_do_not_fill_the_memory` |
| Who reads steadily loses the answer as well | `test_who_reads_steadily_keeps_the_answer` |
| Nobody makes room when there are no files | `test_without_files_for_more_connections_somebody_makes_room` |
| After that there is never room for more again | `test_without_files_for_more_connections_somebody_makes_room` |
| Somebody is turned away twenty times a second | `test_without_files_for_more_connections_somebody_makes_room` |
| One unread answer more than necessary is given up | `test_answers_that_nobody_reads_do_not_fill_the_memory` |
| An answer is given up although that doesn't help | `test_nobody_loses_an_answer_for_nothing` |
| Of two workers only one may take long | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| Half of the workers may take long | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| Eight workers, however many processors there are | `test_server.c`: `as_many_workers_as_the_processors_keep_busy` |
| More workers than there is room for | `test_server.c`: `as_many_workers_as_the_processors_keep_busy` |
| Questions about zones may take as long as they like (the server) | `test_who_is_put_back_still_gets_the_right_answer` |
| Questions about zones may take as long as they like (each look) | `fault_values.c`: zones |
| An answer that has ended says of everything in the cache that it is going to read it | `test_ahead.c`: `after_its_end_an_answer_says_nothing_more` |
| Who finds all in the cache is asked after millions of looks | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| Each look into the cache costs a look at the clock | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| Who may go on is asked again and again | `test_threadctx.c`: `who_looks_for_data_for_too_long_is_asked_once` |
| Histograms may take as long as they like | `test_who_is_put_back_still_gets_the_right_answer` |
| Busy places may take as long as they like | `test_who_is_put_back_still_gets_the_right_answer` |
| Values may take as long as they like | `test_who_is_put_back_still_gets_the_right_answer` |
| An answer that has just begun counts as one that nobody reads | `test_server.c`: `who_has_to_hurry` |
| Whoever is alone may not count when there is no file for one more | `test_whoever_is_there_is_answered_although_a_newcomer_cannot_be_let_in` |
| Of two or three, one may not count when there is no file for one more | `test_server.c`: `whoever_takes_long_waits_behind_the_others` |
| Nobody else gets in when there are few files and all count | `test_without_files_for_more_connections_those_who_count_leave_some` |
| Whoever goes again before the server lets them in makes it full | `test_whoever_is_there_is_answered_although_a_newcomer_cannot_be_let_in` |
| Those who ask for the same again and again get each other's places | `test_server.c`: `who_has_to_hurry` |
| A number may be hexadecimal | `test_import.c`: `plain_decimals_parse_and_nothing_else_does` |
| A number can't begin with a plus | `test_import.c`: `plain_decimals_parse_and_nothing_else_does` |
| A point may stand between two columns | `test_import.c`: `delimiters_cannot_be_part_of_a_number` |

</details>

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-52.sh` | `step-52.sh: PASSED` | `step-52.sh: PASSED`, all 17 checks. 1, 8, 32, 64, 200 and 700 clients: 3,011, 20,810, 25,424, 24,671, 23,706 and 21,648 answers a second, none wrong or refused |
| `python3 bench/step52.py own --program build/gpstiles --small data/build/tdrive-timed.gpt2 --out /tmp/clients.json` (T-Drive's taxis with their times, from step 21) | a line for each number of clients: answers a second, and none wrong, refused or failed | 1, 8, 32, 64 and 200 clients: 3,101, 20,166, 23,532, 26,233 and 24,820 answers a second, none wrong, refused or failed |

## Decisions

- **DESIGN changed with this step:** §7.4 is new; §9.1 and §9.2 tell the new limits.
- **Stop and begin again, rather than hold.** A thread whose answer takes long could also be put to sleep while short ones go first. But then it holds its memory and its files, and a server with 700 long questions needs 700 threads. Stopping costs 2 ms of work, once for a question, and only if no place is free for it.
- **No estimates.** They exist for values and tracks, but are made for choosing between ways, not for a clock: a cold disk makes each of them wrong.
- **The wall clock, not the processor's.** A thread that waits for the disk holds up the others just as one that computes.
- **A `503` is left for three cases:** whoever counts and finds three quarters of the connections taken by others who do; whoever has waited for 6 times `--timeout`, a minute by default; and an answer for which there is [no room beside those that nobody reads](#answers-that-nobody-reads). All of them tell the client to try again in a second.
- **`poll()` stays.** It looks at every connection each time, which takes much of the time of the thread that reads and writes, above some 200 clients. A server for thousands of clients that all ask at once belongs behind a proxy that keeps answers. With `--public-cache` it may keep tiles, busy places, values and zones whose address names the version of the data, as the map page's tiles do. Counts, histograms and exports come from the server each time.
- **No limit for one address.** Behind a proxy all clients have the same one.

## Not verified

- **Times are from one Mac** with other programs running. The clients run on the same machine and take processors from the server. A machine of its own comes with step 39.
- **Ships with their points by time** weren't asked by many clients.
- **A file of the old format** (`.gpt`) lies in memory as a whole. Nobody looks at the clock there, so its answers never stop.
- **Helper threads aren't asked,** only the question's own thread. It stops at its next look, and the helpers finish the pieces that they have.
- **Answers that only compute** for more than 2 ms without a look into the cache, like writing 262,144 numbers as text, go on to their end.
- **Other limits of processors** aren't read: cgroup v1, cpusets, one that is set above the container (as Amazon ECS does for a task), any with `docker run --cgroupns=host`, and systemd's `CPUQuota=`. `--workers` is there for them.
- **Fuzzing for hours wasn't repeated** for this step alone. The 446 saved inputs pass, also under the sanitizers. The next long run (24 processor hours) comes once, with the sources of step 55, which contain these.

## Next

Step 53: the rivals for the last race at their best, and one script that runs all of its comparisons. Then: a file's blocks opened in half the time, and a queue that leaves no processor idle and no quick question behind a row of longer ones (54), who went silent and who has to be forgotten (55), and step 39, the last one: everything once on a machine of its own, and what the developer decides about publishing.

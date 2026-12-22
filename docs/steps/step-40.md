# Step 40: Room to grow

## Summary

| | |
|---|---|
| **Built** | The program is 46 KB smaller on macOS and no longer grows in jumps on Linux arm64, so the features of stage 10 fit under 512 KiB. State kept per thread now lives in one place, which a C library (step 43) needs. GitHub's checks were red for every step from 33 to 38 except 37; the four causes in this repo are fixed |
| **Status** | done and committed. The developer asked on 2026-12-22 for the whole roadmap, wave by wave; that is taken as approval to commit each verified step |
| **Blocked on** | nothing |
| **Date** | 2026-12-22 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.3 Astra, GPT 6.2 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

- **The problem.** After step 38 the macOS program had 6,312 B left under the 524,288 B limit. Files grow in pages, so one more byte of code could cost 16 KiB on macOS or 64 KiB on Linux arm64.
- **One context per thread** (`src/threadctx.{h,c}`). Query counters, the last error and reusable buffers used to be `_Thread_local` variables with five `pthread_once` keys and `atexit` calls. Now there is one structure per thread behind one key. This saves a whole 16 KiB page on macOS, and nothing runs at exit any more.
- **Shrunk page files** (`tools/minify.py`). Our own JavaScript, CSS and HTML lose comments and spaces while the program is built. The script refuses anything it can't prove harmless. Leaflet stays byte for byte as published.
- **Size settings per file.** Seven files that plan queries or run once are built with `-Os`; the command line, HTTP text and demo generator with `-Oz`. The code that queries spend their time in stays at `-O2`.
- **Linux arm64 without padding** (`tools/release.sh`). GNU ld fills the file with up to 64 KiB of zeros so that data made read-only at start ends on a page. The release now pads in memory instead, with the same protection.
- **A gate that measures room** (`tools/size-gate.sh --min-gap plan`): how much code and constants can still be added, wherever they go. Free bytes alone say too much.

| Package | Step 38 | Step 40 | Room for more code before | Room now | Stage 10 may use |
|---|---:|---:|---:|---:|---:|
| macOS arm64 | 517,976 B | **471,320 B** | under 6,312 B | **46,556 B** | 40,960 B |
| Linux arm64 (manylinux) | 461,512 B | **440,832 B** | 14,888 B | **83,292 B** | 40,960 B |
| Linux x86-64 (manylinux) | 477,888 B | **473,592 B** | under 46,400 B | **45,542 B** | 40,960 B |

What the size settings do (macOS, code only; speed over 12 kinds of query on AIS, NYC and T-Drive):

| Build | Code | Speed against `-O2` everywhere |
|---|---:|---|
| `-O2` everywhere | 355,900 B | |
| + `-Os` for seven files | 344,076 B | |
| + `-Oz` for three files (chosen) | 293,864 B | −0.1 % time on average, single queries −5.8 % to +3.0 % |

`-Oz` for all ten files was tried too. Counts and polygons took 4 to 13 % longer, so only three files use it.

### Why GitHub was red

| Cause | Fix |
|---|---|
| GCC 13 warns in `import.c` at `-Os` | the code no longer triggers it |
| Linux arm64 (clang) was 2,188 B from its next 64 KiB jump; the job wants 8,192 B | the packed layout |
| A speed check of `import --raw` measured GitHub's slow shared disks | it measures the program's own CPU time, user and system |
| `deploy-test` gave all refused programs together one time limit | each program has its own |
| "The job was not acquired by Runner" | GitHub had no machine free; nothing to fix here |

## Files changed

| File | Change | Why |
|---|---|---|
| `src/threadctx.{h,c}`, `tests/unit/test_threadctx.c` | added | one context per thread, and its tests |
| `src/{area,cache,gpt2,import,main,render,server,tilefile,wm}.c`, `src/{gpt2,server,tilefile,wm}.h` | changed | use the context; no static thread state or exit handlers left |
| `tools/minify.py`, `tools/embed.sh`, `tests/e2e/test_minify.py` | added / changed | the shrunk page and the proof that it is the same page |
| `Makefile` | changed | hidden symbols, size setting per file |
| `tools/size-gate.sh`, `tools/release.sh` | changed | room instead of free bytes; the packed arm64 layout, checked on every package |
| `tools/deploy-test.sh` | changed | a time limit per program; a deploy that hangs is stopped |
| `Dockerfile`, `bench/Dockerfile.gpstiles`, `bench/{engines,run,step30}.py` | changed | the builds need `tools/minify.py` too |
| `tests/bench/compare_builds.py` | added | same answers and speed of two builds, 12 kinds of query; for the coming steps |
| `tests/validate/step-40.sh`, and steps 19, 21, 29, 32, 33, 35–38 | added / changed | this step's checks; older scripts follow the moved code (below) |
| `.github/workflows/{linux,wheels}.yml` | changed | the gate's plan on every platform |
| `docs/DESIGN.md` §6 and §12.10, `docs/TESTING.md` §9, `docs/SIZE-LEDGER.md`, `README.md` | changed | the roadmap of stage 10 (steps 40–51), budgets per step, source links |

Step 21's check had been failing since v2.2.0, unnoticed: the page began to ask `/healthz`, which answers `503` once a damaged file was read, and that check's server holds one on purpose. The browser now gets a server with healthy files only.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_threadctx.c` (3 tests) | threads never share a context; buffers are freed exactly once; every allocation failing in turn; a key that can't be made now is made later | one thread overwriting another's buffer; a leak or double free when a thread ends |
| `test_minify.py` (3 tests) | acorn reads the same program, names and literals included; Chrome reads the same styles and page; hard cases are kept or refused | a page that is broken or subtly different because a space or line break was removed |
| `test_fault.c` | the context's allocation fails at every place it is used | a crash or a wrong answer instead of an error |
| `step-40.sh`, gate | real programs grown by exactly the room reported still fit, for code, tables and pointers at two page positions | a gate that promises room that isn't there, or says there is none |
| `step-40.sh`, layout | 51 program sizes linked with the release's own script have no padding and stay protected | padding that returns at some program sizes only |
| `step-40.sh`, speed | 12 kinds of query against step 38's program, every answer compared | a slower query, or a different answer |

```text
make check      unit 119 passed 0 failed · fuzz-replay 372 inputs across 7 targets passed
                fault-inject 4407 sweeps (4774 faults injected) — 100% exact or clean error
                e2e 236 passed 0 failed · ALL PASSED (build)
make sanitize   the same counts under AddressSanitizer + UBSan · 0 reports
make tsan       the same counts under ThreadSanitizer · 0 reports
make check-data T-Drive, GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC: all pass
make deploy-test  DEPLOY-TEST PASSED
```

## Review

Two rounds, all read-only: four models in the first, two in the second. No High finding was left open.

| Round | Finding | What happened |
|---|---|---|
| 1 · GPT 6.3 | High: the new check for thread state missed some forms; three source links in the README had moved | fixed |
| 1 · GPT 6.2 | High: the thread key outlives a library that is unloaded | step 43, which builds that library; noted in `threadctx.h` |
| 1 · GPT 6.2 | Medium: the shrinker could change JavaScript, CSS and HTML in seven unusual cases (none in our files) | each is now kept or refused, with a test |
| 1 · all | Medium: the gate counted alignment gaps as room, and didn't apply to x86-64 | the gate was rewritten around "room" and is tested by growing real programs |
| 1 · Opus, GPT 6.2 | Medium: the CPU time check of `import --raw` left out time in the kernel | fixed |
| 1 · GPT 6.2 | Medium: no speed comparison, so a slower query couldn't fail this step | `compare_builds.py` |
| 2 · Fable, GPT 6.3 | Medium: the arm64 layout is padding-free only for some program sizes | **confirmed: up to 62,156 B of padding for about half of all sizes.** Fixed, and 51 sizes are checked |
| 2 · GPT 6.3 | Medium: both Docker images no longer build | fixed; both built again |
| 2 · GPT 6.3 | Medium: wrong answers after the first could pass the speed comparison | every timed answer is compared |
| 2 · both | Medium / Low: the pointer probe had one pointer; a missing dataset was skipped silently; comments and documents without evidence | fixed |

Left for the developer to decide: none.

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| A thread key that couldn't be made is never tried again | `build/tests/unit` crashes in the `threadctx` tests |
| A second buffer in one slot replaces the first | `build/tests/unit` crashes in the `threadctx` tests |
| `?poly=` on a request without a buffer isn't refused | `build/tests/unit` crashes in the server tests |
| A line break before `*` is dropped from the page's script | `test_minify.py`: `SyntaxError: Unexpected token` for `class C{async*gen(){}…` |
| The gate counts every free byte as room | `step-40.sh`: "74206 B more code made 148928 B: over the limit of 141734 B the gate promised" |
| The arm64 layout as it was before the second review | `step-40.sh`: "0 KiB of code, 10 pointers: … 3 LOAD segments on 64 KiB pages" instead of no padding |

The fifth break first went unnoticed: all probes happened to end just after a page boundary. The probes now use sizes half a page apart.

The code was restored exactly afterwards: yes (scratch copies only).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `STEP40_REQUIRE_ALL=1 bash tests/validate/step-40.sh` (1 minute) | `STEP 40 VALIDATION PASSED`, nothing skipped | passed; against step 38's program: "12 queries, the same answers, +0.5% time on average" |
| The same comparison on Linux arm64 (GCC 14, in Docker) | no query much slower | "12 queries, the same answers, +1.3% time on average", single queries −2.1 % to +3.8 % |
| `docker build -t gpstiles . && docker run --rm -p 8080:8080 gpstiles` | the demo map on port 8080 | image built, `gpstiles 2.3.0` |
| The other steps' validators | pass | 40 of 42 passed, 30 of these before the second review's last fixes. **15** fails since v2.1.0 because of an importer bug that has nothing to do with this step: a row was refused if text follows a quoted word (ship `"LANDON" LOBSTAH`), so 30 positions were lost. The next commit fixes it. **29** wants 24 CPU-hours of fuzzing of this exact source, see below |

## Deploy (after approval)

Not deployed: `make deploy` waits for the developer's word. The running service is still step 38's program.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.3 Astra, GPT 6.2 Astra (Codex) | reviews in rounds 1 and 2, and 1 |
| Claude Fable 5.2, Claude Opus 5.5 | reviews in rounds 1 and 2, and 1 |

## Decisions

- **Step numbers.** The new roadmap is steps 40–51. Step 39, the bare-metal benchmark, keeps its number and runs last, as the roadmap asks.
- **One key for all threads' state,** not one per module: fewer resources taken from a host program, and one place to free them.
- **Our own small shrinker** instead of a JavaScript package: the build needs nothing but Python, and anything doubtful stops it.
- **Link-time optimization was not tried.** There is room enough without it, and it would blur the size setting per file.
- **Hidden symbols** by compiler flag on every platform, not by Apple's linker option, so the library of step 43 can use the same flag.

## Not verified

- **This commit on GitHub.** The run starts with the push.
- **24 CPU-hours of fuzzing for this exact source** (`tests/validate/step-29.sh` asks for it after every source change). It is planned for the end of the first wave, after step 42; until then that script is red.

## Next

- Step 41: `.gpsm` repair. A time index as small as in one file, statistics without rereading the history, and an optional copy for maps without a time window.

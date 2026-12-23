# Step 42: The same features everywhere

## Summary

| | |
|---|---|
| **Built** | A polygon can be asked about from every side: the command, HTTP, Python, the browser reader and with the mouse on the page. `snapshot=` makes sure that several questions are about the same data. The map's background can come from your own server, or from nobody |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-22 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.3 Astra, GPT 6.2 Astra, Claude Fable 5.2, Claude Opus 5.5 |

## Design

Step 37 taught the server to count inside a polygon, but only the server. This step brings what it can do to the other ways in, without a second implementation of anything:

| Way in | Polygon | Snapshot | How |
|---|---|---|---|
| `gpstiles count` | `--poly LON,LAT,...` | one run opens the data once | the server's own functions |
| HTTP | `poly=` (step 37) | `snapshot=V`, new | |
| Python | `poly=` as pairs or an array | `snapshot=`, raises `SnapshotChanged` | asks the server |
| Browser reader (WASM) | `poly=`, new | `snapshot=`, new | the same C code, compiled to WASM |
| The page | draw with clicks, 3 to 64 corners | pins every count to the version it shows | asks the server or the browser reader |

- **What a snapshot is for.** A page or a notebook asks for a count, a histogram and an export of the same area. If a day of data arrives in between, the three don't fit together, and nobody notices. With `snapshot=V` (the dataset's `v` in `/api/datasets`) the answer is about that version, or it is `409` with the new version's name. A question is answered from the version that was there when it came in, even if data arrives while it waits in line. The page uses it itself: when it gets a `409`, it counts everything again.
- **The page's polygon tool.** Click to set corners. The first corner, a double click or Enter closes the shape, Backspace takes a corner back, Escape stops. Then it has all a box has: count, density, histogram, export, comparison of two areas, and a link that brings it back. Its area in km² is that of the shape on the globe.
- **`serve --basemap URL|none`.** Until now the page always loaded OpenStreetMap's tiles. A company can now name its own tile server, or none: then the page asks no other computer for anything, which the page's security policy enforces.
- **Also:** the example `examples/gpstiles-counts.js` kept the last 256 tiles, up to 128 MiB of a browser's memory; it now stays within a number of bytes. Steps 37's and 38's reports, README and SECURITY said things that weren't so; they are corrected.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/main.c` | changed | `count --poly`, `serve --basemap`, `--basemap-credit` |
| `src/server.{h,c}` | changed | `snapshot=`, `409`, the page's security policy names the base map's host; a polygon whose text is too long is refused by the worker that would answer it, after the version |
| `python/src/gpstiles/`, `python/README.md`, `python/tests/` | changed | `poly=`, `snapshot=`, `SnapshotChanged`, `basemap=` |
| `wasm/gpsw.c`, `wasm/worker.js`, `wasm/exports.txt`, `tests/wasm/conformance.mjs` | changed | polygons and snapshots in the browser reader, compared with the server byte for byte |
| `www/app.js`, `www/index.html`, `www/app.css` | changed | the polygon tool, the base map's choice |
| `examples/gpstiles-counts.js` | changed | a limit in bytes |
| `src/area.c` | changed | an empty polygon gets the same words from the command as from the server |
| `tests/e2e/test_polygon_page.py`, `tests/e2e/test_snapshot_basemap.py`, `tests/e2e/test_examples.py` | added | tests below |
| `tests/unit/test_server.c`, `tests/unit/test_countswire.c`, `tests/fuzz/fuzz_http.c` | changed | the new parameters in the server's request reader; the fuzzer knows them |
| `tests/e2e/test_poly.py`, `tests/e2e/test_review_script.py`, `tools/size-gate.sh` | changed | the command's polygons, the new step's number, the step's share of the program's size |
| `tests/validate/step-42.sh`, `tests/wasm/ask.mjs` | added | one set of questions through every way in |
| `README.md`, `SECURITY.md`, `docs/{DESIGN,TESTING,SIZE-LEDGER}.md`, `docs/steps/step-3{7,8}.md` | changed | the rules, and corrections |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_poly.py` | `count --poly` on each kind of file, with and without times, against a winding number in whole numbers; every refusal and its exit code | the box counted instead of the polygon; a partial count when the work limit is reached |
| `test_polygon_page.py` | shapes drawn in Chrome with real clicks, keys and a tap: count, density, histogram and exported rows = the points Python finds; the address brings the shape back; the 180° line and repeated worlds; two areas compared while a day of data is added | a drawn shape that isn't the one counted; two areas compared with counts of different data |
| `test_snapshot_basemap.py` | every refusal and its text; hundreds of questions while another process adds and drops segments; the security policy and what Chrome really asks for | an answer from another version than the one named; a request to OpenStreetMap although `none` was chosen |
| `test_gpstiles.py` | 64 corners at full precision arrive bit for bit; pairs, flat lists and NumPy arrays; `SnapshotChanged` | a corner moved by rounding |
| `conformance.mjs` | polygons, snapshots and every refusal: status, words and bytes like the server's | the browser reader says something else |
| `step-42.sh` | the same 160 polygons through every way in, on 10 million real points, against NumPy | any two of them apart, or all of them wrong |

Four older tests changed. `test_export.py` and `test_step28.py` expect the page's new addresses (`limit=`, `snapshot=`). `test_step25.py` and `test_step26.py` read the server's log through a file handle of their own: test and server shared one, so each moved the place where the other read or wrote, and under ThreadSanitizer a line was lost now and then.

```text
make check     unit 132 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed
               fault-inject 8041 sweeps (8902 faults injected) — 100% exact or clean error · e2e 266 passed 0 failed 0 skipped
make sanitize  the same: unit 132, fuzz-replay 380, fault-inject 8041 sweeps, e2e 266 passed 0 skipped, no report
make tsan      the same: unit 132, fuzz-replay 380, fault-inject 8041 sweeps, e2e 266 passed 0 skipped, no report
Python         12 passed, none skipped (Python 3.13, NumPy 2.5.4, pandas 3.1.0, pyarrow 26.0.0, duckdb 2.0.0)
browser reader WASM NODE CONFORMANCE PASSED: 2,000 random questions, 178 with a polygon, 1,422 with a snapshot
```

## Review

Two rounds: the first by all four reviewers, the second by GPT 6.3 Astra and Claude Opus 5.5, who read the corrections. They could read but not change anything. What the second round found is fixed and tested, but had no third reader.

| Round | Finding | What happened |
|---|---|---|
| 1 · GPT 6.3, GPT 6.2 | High: a question that waited in line for a free worker was answered from the version that was current when it came in, and the test couldn't see that | kept, and now the rule in DESIGN: a question is about the version that was there when it arrived. A test makes one wait while the data changes |
| 1 · GPT 6.3 | High: the page compared two areas, or a count and its histogram, from different versions | every question of the page names the version it shows; after a `409` it loads the new one and asks everything again |
| 1 · GPT 6.2, Fable | High, or low: the server and the browser reader give the same file different versions | documented: a version also stands for the pictures that a program draws, so it is valid for the program that gave it |
| 1 · GPT 6.3 | Medium: an export of a polygon with more than 65,536 points was offered and then refused | the link asks for the rows the server gives |
| 1 · GPT 6.3 | Medium: a slow click close to the last corner was lost | only the second click of a double click is ignored |
| 1 · GPT 6.3 | Medium: an address could bring a shape back one world away from what the map shows | it is drawn on the copy of the world that is on screen |
| 1 · GPT 6.3 | Medium: after Backspace and Escape the old polygon stayed in the address | removed |
| 1 · GPT 6.3 | Medium: a refused second area said "updating…" for ever; the old density stayed on screen during a new count | both cleared |
| 1 · GPT 6.3, GPT 6.2 | Medium: a `#` in the base map's address was accepted, and every tile was the same | refused |
| 1 · GPT 6.2, Fable, GPT 6.3 | Medium: with two mistakes in one request, or a damaged file, server and browser reader answered differently | one order of refusals, written down in DESIGN and tested in both |
| 1 · Opus, Fable | Medium: `count --poly` judged the polygon before the times and before it opened the file | the same order as everywhere |
| 1 · Fable | Medium: the limit on bytes read counts only what isn't cached, so the cache decides whether a polygon is refused | measured (see Decisions) and documented, not changed |
| 1 · Opus, Fable | Medium: this report named a Python test that didn't exist | written: 64 corners at full precision |
| 1 · Opus | Low: `step-42.sh` took the width of the histogram's bins from the server, and didn't compare the command's words | it checks both itself |
| 1 · GPT 6.2 | Medium: the browser reader gives no `ETag` for counts | documented; it has no network to save |
| 1 · Opus, Fable | Low: Python takes a closed ring, the others don't | documented as a convenience of Python |
| 1 · GPT 6.3 | Low: a base map's credit that reads `constructor` isn't shown | not changed: that is inside Leaflet, which stays as published |
| 2 · GPT 6.3 | High: the share of the view was made of the old view's count and the new area's | both are asked again and shown together |
| 2 · GPT 6.3 | High: the number under a resting pointer stayed from the old data | asked again |
| 2 · GPT 6.3, Opus | Medium: a tile could cancel the page's only second try after a `409`; if `/api/datasets` failed once, a count waited for ever | asked again after 2 seconds, until it answers |
| 2 · GPT 6.3 | Medium: an export with an old version hid that the file is damaged | damage is checked first |
| 2 · GPT 6.3, Opus | Medium: a polygon with too long a text was refused before the version was looked at | the worker judges it, after the version |
| 2 · GPT 6.3, Opus | Medium: an export stopped at the number on screen, which can be old | it asks for all rows it may get |
| 2 · GPT 6.3, Opus | Medium: a wide shape was turned to the world copy of its first corner | to that of its middle |
| 2 · GPT 6.3 | Medium: no test noticed histograms without a version | one does now |
| 2 · GPT 6.3 | Low: a `snapshot` in another form than documented was compared, not refused | the document now says which forms are compared |

Left for the developer to decide: none.

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| The command forgets the time window of a polygon | `test_poly.py` |
| The command judges the polygon before the times | `test_poly.py` |
| A snapshot is compared with the newest version, not with the one that answers | `test_snapshot_basemap.py`, while segments come and go |
| An export ignores the snapshot | `test_snapshot_basemap.py` |
| An export compares versions before it looks for damage | `conformance.mjs`, `test_snapshot_basemap.py` |
| OpenStreetMap stays allowed with `--basemap none` | `test_snapshot_basemap.py`: the security policy |
| The base map's credit is put into the page as HTML | `test_snapshot_basemap.py`, in Chrome |
| The page's counts, or its histograms, don't name the version | `test_polygon_page.py`: two areas compared while a day of data arrives |
| The page asks about the polygon's bounding box | `test_polygon_page.py`: Python counts other points |
| A polygon across the 180° line is sent as if it went around the world | `test_polygon_page.py` |
| A shape from the address is drawn a world away | `test_polygon_page.py` |
| The number under the pointer, or the share of the view, stays from the old data | `test_polygon_page.py` |
| Nobody asks again when `/api/datasets` has failed | `test_polygon_page.py` |
| The browser reader answers for any snapshot; or checks it before the box | `conformance.mjs` |
| Python rounds corners to seven decimals | `test_gpstiles.py`: 64 corners arrive bit for bit |
| Python treats `409` like any other error | `test_gpstiles.py` |
| The example's cache counts tiles, not bytes | `test_examples.py` |
| 12 more of the same kinds | each failed the test meant for it |

The code was restored exactly afterwards: yes (scratch copies only).

**Found after the commit:** CI's browser job stopped, because the README's link to `server_run()` led to a line 25 lines too far down. The link is right again, and `tests/e2e/test_docs.py` now checks all 203 links in the documents with every `make check`.

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `make wasm && bash tests/validate/step-42.sh` | `step 42: PASSED` | `step 42: PASSED`: on 10,064,891 points, as one file and as 7 days, the command, HTTP, Python and the browser reader count what NumPy counts in all 160 polygons (138 not empty, up to 1,100,176 points). Histograms and exported rows of 40 of them too; 12 forbidden polygons are refused by all four with the same words; after a day is dropped (2,771,081 → 2,462,469 points) the old version is refused |
| `gpstiles serve data/build/tdrive-timed.gpt2`, press the polygon button, click three corners, press Enter | count, density and histogram of the shape; the address has `poly=` | looked at in Chrome: seven corners over the middle of Beijing give 1,307,321 points on 58.5 km², 22,362 per km², 18.9% of the view; the export link says "the first 65,536 of 1,307,321 points"; the address has `poly=116.348991,39.947911,…` |
| `gpstiles serve --basemap none FILE` | the page without a background, and no request to another host | the same counts; Chrome asked no other host than 127.0.0.1, and the page has no switch for a background |
| `bash tools/fuzz.sh soak 24.0` | no finding | no crash in 1,255,611,590 inputs, on exactly these sources. But the run ended early, after about 20.8 of the 24 CPU-hours: it reported nine inputs as too slow (10 to 48 seconds) while all 12 fuzzers had been moved to the computer's four slow cores, to make room for the tests of step 43. Run again alone, each of the nine takes 0 to 15 ms |

## Deploy (after approval)

Not deployed: `make deploy` waits for the developer's word. The running service is still step 38's program.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.3 Astra, GPT 6.2 Astra, Claude Fable 5.2, Claude Opus 5.5 | reviews |

## Decisions

- **`snapshot=` names a version; it doesn't keep one.** The server has no store of old versions, so it can only answer for the one it has. Refusing is honest and costs nothing. Keeping old versions would mean files that can't be deleted.
- **The order of refusals is fixed:** what is wrong with the request, then a damaged file, then the snapshot, then the polygon's shape. The browser reader does it in the same order, so that a client sees the same message from both.
- **The version belongs to the program that gave it.** It also stands for the pictures a program draws, because the map's tiles use it to stay in the browser's cache. So the server and the browser reader can give the same file different versions, and a new release of the program gives new ones.
- **The limit on bytes read stays a protection for the disk.** Step 37 counts only what isn't in the cache, so in theory a polygon close to it is refused with an empty cache and answered with a full one. Measured with an empty cache on 300 random polygons of all sizes (AIS and NYC), it was used up to 62%, and wherever it was above 30% another limit had long said no.
- **`--basemap` is a choice of the person who runs the server**, not of the person who opens the page: the security policy has to name the host before the page loads.
- **Not built:** polygons with holes and several parts (that is step 48's `.gpzone`), and a polygon across the 180° line (the page asks for one on each side).

## Not verified

- **The fuzzing ended after about 20.8 of 24 CPU-hours**, see above. Step 44, whose script no longer takes a fuzzer that has to wait for a processor for a finding, ran it whole: 24.4 CPU-hours without one ([its report](step-44.md)).
- Chrome is the only browser that was tried, with a mouse, keys and a simulated tap. Safari, Firefox and a real phone weren't.
- `--basemap` was tried with the test's own small tile server, not with a real map service.
- What the second review round led to is tested, but had no third reader.
- Nothing was measured on Linux or on a server disk; that is step 39, at the end of the roadmap.

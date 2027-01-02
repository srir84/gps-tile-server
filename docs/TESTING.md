# gps-tile-server: Testing and feedback loop

How every step is tested, and how agents get fast feedback while building. Summary in `DESIGN.md` §11.2. This file has the details. Each step's real output, planted bugs and reviews: [docs/steps/](steps/README.md).

---

## 1. The closed loop

Agents build, test, review, validate and fix on their own inside a step. The developer is needed only at the approval gate, and before publishing a release.

![Flowchart](diagrams/TESTING-d1-02baf29c.png)

<details><summary>Diagram source (mermaid — flowchart)</summary>

```mermaid
flowchart TB
  B["1 BUILD<br/>agent writes code + tests"] --> V["2 VERIFY · make verify<br/>check · sanitize · check-data<br/>validate script · break on purpose"]
  V -->|red| FX["Fix<br/>max 3 tries per problem"]
  FX --> B
  V -->|green| R["3 REVIEW<br/>Codex, fresh context, read-only<br/>tools/review.sh"]
  R -->|findings| FX
  R -->|clean| VA["4 VALIDATE<br/>run it for real: CLI output,<br/>headless Chrome screenshot"]
  VA -->|wrong| FX
  VA -->|matches| SF["Write docs/steps/step-N.md<br/>everything pasted in"]
  SF --> H{"5 DEVELOPER<br/>approves?"}
  H -->|changes asked| FX
  H -->|yes| C["6 COMMIT<br/>pre-commit hook: check + sanitize"]
  C --> D["7 DEPLOY · make deploy<br/>local service on this Mac"]
  D --> SM{"Smoke test<br/>passes?"}
  SM -->|no| RB["Automatic rollback<br/>to previous version"]
  RB --> FX
  SM -->|yes| DONE["Step done<br/>step file set to approved"]
  FX -->|3 tries failed| BL["STOP<br/>write Blocked on in the step file<br/>developer decides"]
```

</details>

| Gate | Command / tool | Pass rule | On fail | Details |
|---|---|---|---|---|
| 1 Build | Agent | Compiles, no warnings | Fix | AGENTS.md |
| 2 Verify | `make verify` | Every check green, at least 2 deliberate breaks caught | Fix | §2–§9, §12.1 |
| — Enforce | Claude Code Stop hook | Agent cannot end its turn while `make check` is red | Keeps fixing | §12.2 |
| 3 Review | `tools/review.sh` → `codex exec` (read-only) | No high-severity findings | Fix, or explain in the step file. Max 2 rounds, then the developer decides | §12.3 |
| 4 Validate | `tests/validate/step-N.sh` · headless Chrome | Output equals DESIGN §12.2 expected · screenshot looks right | Fix | §12.4 |
| 5 Developer | Step file | Approval | Back to fix | AGENTS.md |
| 6 Commit | Pre-commit hook | `make check` + `make sanitize` green | Commit refused | §12.5 |
| 7 Deploy | `make deploy` (from step 5b) | Smoke test green | Automatic rollback | §12.6 |
| Release | `make release` (from step 9) | Smoke test of the packaged build green | No tag, no package | §12.7 |
| CI | GitHub Actions (`.github/workflows/linux.yml`), every push | `make check` + `make sanitize` + `make tsan` green on Linux x86-64 (gcc, clang), Linux arm64 (clang), and macOS arm64 (clang), plus x86-64 `popcnt` and 2M demo smoke; beside them the packages, their sizes, the browser reader, and the validators that need no data | Red badge in the README | — |

---

## 2. Test levels

| Level | What it is | Where | Runs in | Time budget |
|---|---|---|---|---|
| 1. Unit | One function, known input → known answer | `tests/unit/` (C) | `make check` | seconds (levels 1–2) |
| 2. Random input | Thousands of random inputs from a fixed seed, each checked against a rule that must always hold | `tests/unit/` (C) | `make check` | seconds (with level 1) |
| 3. Bad input | Broken rows, broken files, broken requests → clean error, never a crash | `tests/unit/` + `tests/e2e/` | `make check` | about 10 min with level 4 (most of it the browser and download-script tests) |
| 4. End-to-end | Start the real server on a small test file, send real HTTP requests | `tests/e2e/` (Python) | `make check` | (with level 3) |
| 5. Memory safety | Levels 1–4 again with AddressSanitizer + UndefinedBehaviorSanitizer | same | `make sanitize` | about 12 min |
| 6. Real data | Each downloaded dataset (9: T-Drive … GBIF) against `awk`, Python or DuckDB | `tests/data/` (Python + awk) | `make check-data` | minutes |

Levels 1–5 use only the small files in `tests/fixtures/`, so they never need `data/`. Level 6 needs `data/`. If it is missing, `make check-data` prints `SKIPPED: <reason>` and exits 0. A skip is not a pass: the step file lists it under "Not verified".

---

## 3. Commands

| Command | Does | Exit code |
|---|---|---|
| `make check` | Build, then levels 1–4 | 0 = all passed |
| `make sanitize` | Rebuild with sanitizers, then levels 1–4 | 0 = all passed, no memory errors |
| `make check-data` | Level 6 on every downloaded dataset (missing ones SKIPPED) | 0 = every known answer matched |
| `TEST_SEED=N make check` | Re-run random tests with a given seed | same as `make check` |

What `make check` prints (short, so it can be pasted into a step file):

```text
unit        39 passed   0 failed
e2e        156 passed   0 failed
ALL PASSED (build)
```

On a failure: file, line, test name, the bug it was written to catch, expected vs actual, and the seed.

```text
FAIL tests/unit/test_geo.c:57 tile_beijing_z10
  catches: y axis flipped (north/south swapped)
  expected 10/843/388   got 10/843/635
```

---

## 4. Rules

| Rule | Why |
|---|---|
| Expected answers come from somewhere else (section 6), never from our program's own output | A test that copies the program's answer can't catch the program being wrong |
| Every test has a `catches:` line naming the real bug it would find | No filler tests. A reviewer can see what each one protects |
| Random tests use a fixed seed and print it on failure | Any failure can be repeated exactly |
| Each step proves its tests work by breaking the code on purpose (section 8) | A test that never fails proves nothing |
| No test is weakened or deleted to make it pass | AGENTS.md "Never" list |
| No new installs. C runner = one header in the repo. Python = built-in modules only, run with `python3 -I -B` (no bytecode files left in the repo) | Anyone can run the tests on a fresh Mac |
| Tests write only to a temp folder and delete it | Running tests leaves the repo clean |

---

## 5. Where tests live

```text
tests/
├── check.h, check.c     tiny C test runner: CHECK(), CHECK_EQ_U64(), catches: label, seed (step 0a), check_rand() (step 1)
├── unit/
│   ├── main.c, suites.h  runs every suite; each step adds its module's suite      (step 0a)
│   └── test_<module>.c  one file per module: test_runner.c, test_geo.c, ...
├── selftest/
│   └── always_fails.c   fails on purpose: proves a failing test fails the run      (step 0a)
├── e2e/
│   ├── run.py           runs every test_*.py, requires a catches: docstring; a test returning "SKIPPED: why" is counted apart (0a, 6)
│   ├── test_cli.py      command-line exit codes and messages                       (step 0a)
│   ├── test_check_runner.py  runs selftest/always_fails, checks the runner fails loudly (step 0a)
│   ├── test_e2e_runner.py    runs run.py on fake test folders, checks it fails loudly    (step 0a)
│   ├── test_stop_gate.py     tools/stop-gate.sh with a fake check                        (step 0b)
│   ├── test_review_script.py tools/review.sh with a fake codex                           (step 0b)
│   ├── test_where.py         `gpstiles where` vs places.csv and the OSM formula, bad input (step 1)
│   ├── test_import.py        `gpstiles import` vs the fixtures and oracle/import_rules.py, bad input (step 2), GeoLife's layout (step 10), polylines (step 12), GPX (step 16)
│   ├── test_build.py         `gpstiles build` vs oracle/gpt_rules.py, big and tiny --mem, file errors, killed builds (step 3a)
│   ├── test_info_count.py    `gpstiles info` / `count` vs oracle/gpt_rules.py and slow counts, broken_*.gpt (step 3b)
│   ├── test_render.py        `gpstiles render`: PNGs decoded by oracle/tile_rules.py, pixel by pixel (step 4)
│   ├── test_server.py        `gpstiles serve` over real HTTP: endpoints, bad requests, 50 at once (step 5a)
│   ├── test_page.py          the map page: Leaflet's pinned hashes, CSP, headless Chrome clicks (step 6)
│   ├── browser.py            drives headless Chrome over its DevTools pipe: open, run JavaScript, mouse, screenshot (step 6)
│   ├── test_area.py          box counts and hover boxes vs oracle/box_rules.py slow counts; hover and a drawn box in Chrome (step 7)
│   ├── test_export.py        CSV export vs slow counts, row limit, clients that hang up or stop reading, the page's Export link (step 8)
│   ├── test_bench.py         `gpstiles bench`: one row per zoom, p50 ≤ p99 ≤ max, the tiles Python expects (step 9)
│   ├── test_fetch_usgs.py    tools/fetch-usgs.py against a fake USGS: windows, counts, errors, resuming (step 11)
│   ├── test_nyc_taxi.py      tools/nyc-taxi.py on tiny Parquet files (needs DuckDB in data/tools/venv, else SKIPPED) (step 14)
│   ├── test_fetch_ais.py     tools/fetch-ais.sh against a fake server: whole days only, resuming (step 15)
│   ├── test_fetch_opensky.py tools/fetch-opensky.py against a fake S3 bucket: whole hours only (size, MD5 or multipart ETag), pages, resuming (step 17)
│   ├── test_fetch_gbif.py    tools/fetch-gbif.py against a fake GBIF: one request, waiting, whole zip only, the login file (step 18)
│   └── test_<feature>.py   real HTTP against a running server                       (step 5a+)
├── validate/
│   ├── lib.sh           shared helpers: scratch copy, the deliberately failing test    (step 0b)
│   └── step-N.sh        each step's validation (§12.4): step-0a.sh, step-0b.sh, ...   (step 0b+)
├── data/
│   ├── check_tdrive.py  level 6: real-data checks (`make check-data`): import (step 2), build (step 3a), info + count (step 3b), render (step 4)
│   ├── check_geolife.py the same for GeoLife: counts = awk = DESIGN §13, codes = Python, tiles add up, known places (step 10)
│   ├── check_usgs.py    the same for the USGS earthquakes, worldwide (step 11)
│   ├── check_porto.py   the same for the Porto taxis: polylines, counts = csv + json, a many-runs build (step 12)
│   ├── check_nyc.py     the same for the NYC taxis 2009–2010: counts and places = DuckDB, 680 million points (step 14)
│   ├── check_ais.py     NOAA AIS, light: 3 of 151 days = awk, a day's codes and 3 ports = Python (step 15)
│   ├── check_osm.py     OpenStreetMap's GPS traces 2013, light: 3 GPX files = the Python rules = Python's XML parser = metadata.xml (step 16)
│   ├── osm_count.py     the whole OSM dump's track points, file by file (run by hand: the answer source, step 16)
│   ├── check_opensky.py OpenSky 2022-06-27, light: 2 of 24 hours = awk, an hour's codes and 2 airports = Python (step 17)
│   ├── check_gbif.py    GBIF 2024, light: the zip = download.json, the header's columns, 500,000 rows = awk = the Python rules (step 18)
│   └── row_counts.awk   the row rules in awk, any columns: independent counts           (step 2; any columns from step 10)
├── oracle/
│   └── *.py             independent answers: slow counts, plain sorts, PNG decoding
└── fixtures/
    └── small files with known answers (section 7)
```

---

## 6. Where expected answers come from

| Answer | Independent source |
|---|---|
| Place → map square | OpenStreetMap tile formula, computed by hand or in Python |
| Row counts, skipped rows | `awk` over the raw files; for polylines (Porto), Python's own `csv` and `json` modules; for Parquet (NYC), DuckDB's SQL |
| Sorted order | Python `sorted()` on the same `.pts` |
| Points in a square or a box | Python slow count: look at every point |
| Tile picture | Python decodes the PNG (`zlib`) and checks pixel colors and the transparent pixels |
| Row counts in an export | Python reads the CSV and checks each point is inside the box |
| Known T-Drive numbers | `DESIGN.md` §13 |
| GeoLife's number of points | its own user guide (Figure 7), and `awk` |
| USGS rows per period | USGS's own count service, asked for each period and each window by `tools/fetch-usgs.py` (`MANIFEST.txt`) |
| OSM GPX track points | Python's XML parser on sample files · `tests/data/osm_count.py` over the whole dump · the dump's own `metadata.xml` |
| AIS and OpenSky rows | `awk` over every day (AIS) or hour (OpenSky), streamed from the archives |
| NYC places in a box | DuckDB's count of the places inside the box's edges |

---

## 7. Test files (fixtures)

| File | Contents | Known answer | Step |
|---|---|---|---|
| `places.csv` | Named places: Beijing, NYC, the 4 world corners | Their squares at several zooms | 1 |
| `tdrive_small.txt` | 50 real-style rows incl. (0,0), out-of-range, CRLF, no final newline | Kept and skipped counts | 2 |
| `bad_rows.txt` | Empty lines, letters for numbers, missing columns (the 1 MB line is made by the test, not stored) | Empty lines skipped and not counted as rows (DESIGN §8). Every other line counted as malformed. No crash | 2 |
| Generated `.pts` | Random codes from a seed (made by the test, not stored) | Plain sort of the same codes | 3a |
| `tiny.gpt` | A few hundred points built by the test | Slow counts per square | 3b |
| `broken_*.gpt` | Wrong label, cut short, size mismatch | Refused with a clear message | 3b |
| `two_datasets/` | Two tiny `.gpt` files | Each listed with its own count | 5a |
| `small.gpx` | OpenStreetMap's GPX layout: track points with `ele` and `time`, either order and quote, a tag over several lines, self-closing tags, a waypoint, `<trkptx>`, (0,0), latitude 91.5, a missing `lon`, a doubled `lat` | 9 rows, 5 kept, 1 at (0,0), 1 off the map, 2 malformed | 16 |
| `porto_small.csv` | Porto's layout with made-up trips: quoted fields, an empty trip, a trip with (0,0), one with a latitude of 192, a list with a trailing comma, spaces inside a list | 8 rows, 16 points, 14 kept, 1 at (0,0), 1 off the map, 1 malformed row | 12 |
| `geolife_small.plt` | GeoLife's real layout with made-up places near Beijing: the 6 header lines, CRLF, latitude first, an altitude of -777, and a latitude of 400 as in the real data | 12 rows, 11 kept, 1 out of range | 10 |

---

## 8. Proof the tests catch bugs

| Do | Detail |
|---|---|
| 1. Copy | Copy the repo to a scratch folder. Never break the real tree |
| 2. Break | Make one realistic mistake, e.g. swap x/y, `<` → `<=`, compare with `a - b`, drop the last point of a slice |
| 3. Run | `make check`. At least one test must fail, and its `catches:` line should match the mistake |
| 4. Record | Put the mistake and the failing test in the step file's "Proof the tests catch bugs" table |
| 5. Clean up | Delete the scratch copy. `git status` in the real tree is unchanged |

At least 2 deliberate breaks per step from step 1 on. Steps 0a and 0b use a setup proof instead: 0a, a deliberately failing test makes `make check` fail. 0b, the same failing test is caught by `make verify`, the Stop hook and the pre-commit hook (run in a scratch copy, §12.4).

---

## 9. Tests added in each step

| Step | Unit + random | Bad input + end-to-end |
|---|---|---|
| 0a | Do-nothing test proves the runner works and a failing test turns the exit code non-zero | none |
| 0b | none | A deliberately failing test: the Stop hook blocks, the pre-commit hook refuses, `make verify` is red · `tools/review.sh 0b` returns a review |
| 1 | Known places → known squares · random place → code → back gives the same place within 1 world unit on each axis (≈ 0.93 cm), longitude compared across the ±180 wrap | Latitude just past ±85.05112877980659 (rejected) and exactly at it (accepted, south edge clamped) · longitude 180 wraps to x = 0 · NaN, infinity |
| 2 | `tdrive_small.txt` counts | `bad_rows.txt`, empty file, no final newline, CRLF |
| 3a | Random codes, tiny `--mem` (many runs) = plain sort · same input gives a byte-identical file | Missing temp folder, unwritable output → clean error, no temp files left |
| 3b | Square count = sum of its 4 smaller squares (random data) · count = slow count | `broken_*.gpt` refused |
| 4 | Pixel counts for a hand-made square · PNG decodes to the expected colors | Empty square → fully transparent tile |
| 5a | none | Status, content type and body per endpoint · bad URLs, 10 KB request line, unknown dataset → error and the next request still works · 50 requests at once |
| 5b | none | Smoke test after deploy · a deliberately broken build is rolled back automatically · the service is back after a restart |
| 6 | none | Page loads, asks for the right tile URLs, dataset list matches the served files |
| 7 | Box count = slow count for random boxes, incl. boxes on square edges and pixel-sized boxes (hover) | West > east, NaN, outside the world → 400 |
| 8 | Export rows = box count · every row inside the box | Row limit respected · client disconnects halfway → server fine |
| 9 | `bench` records speed (not pass/fail) | `make release`: the unpacked package passes the smoke test on its own |
| 10 | `geolife_small.plt` (the real layout: 6 header lines, CRLF, latitude first, the real glitch at latitude 400) → known counts and codes · `row_counts.awk` gives the Python rules' counts on every fixture | One header line too few (`--skip 5`) → that line is a malformed row · the columns swapped → no point kept · `tools/review.sh 10` runs with its own rows only, `100` and `05` are refused |
| 11 | `fetch-usgs.py` against a fake USGS: pages joined with no row lost or doubled where a page ends (several quakes at the last row's time), each period = the fake's count | A server error retried, then a clean failure that leaves no half-written file · a period whose rows ≠ its count refused · an empty period · an unexpected header refused |
| 12 | `porto_small.csv` (Porto's layout: quoted fields, an empty trip, a trip with a point at (0,0) and one off the map) → known counts and codes = the Python rules (their own CSV and list reader) · random polylines = the Python rules | Broken lists (unclosed, a missing number, a trailing comma, letters, 3 numbers in a pair), an unclosed quote, a row over 1,000,000 bytes → malformed rows, nothing of them imported · `--polyline` with `--lon-col` refused |
| 13 | Random dense tiles (clusters, repeats, every zoom 0–24): the new pixel counts = counting point by point · the old render tests (Python pixel counts) unchanged | A tile with one point, an empty tile, a whole tile in one pixel |
| 14 | `tools/nyc-taxi.py` on tiny Parquet files made by DuckDB (2009's and 2010's column names; NULL, NaN, infinity, (0,0), the map's edges): known counts (SKIPPED without DuckDB) | Output to a file and a file with zone numbers refused · `make check-data`: counts = DuckDB's own SQL count and DESIGN §13; a build in several runs; Manhattan's tile and 3 places = DuckDB's counts inside their edges · `step-14.sh`: the API at JFK = DuckDB, the page, bench |
| 15 | `tools/fetch-ais.sh` against a fake server: a whole day kept, a corrupt one (right size) refused with nothing left, a rerun resumes, a missing day, impossible or backwards dates refused, a damaged or empty kept day fetched again, a 2-CSV zip and a size other than stated refused | `make check-data`: 4 days = `awk` (one with skipped rows, one with a ship's name in quotes and text after it), a day's every code and 3 ports = Python, 4 days in several runs = in 1 · `step-15.sh`: 151 days = DESIGN §13 (`awk`), a build in several runs = with a 2 GiB buffer, tiles add up, the page, p99 at 1.2 billion points |
| 16 | GPX tags: attributes in any order, `'` or `"`, spaces and newlines, self-closing `<trkpt .../>`, a tag split by the read buffer, many on a line, `<trkptx>` not a track point, a tag of 4,096 bytes kept and 4,097 refused, `>` inside a quoted value, a missing or bad `lat`/`lon` · a tag at each of 40 places before the 1 MiB edge · random GPX = the Python rules | A tag cut by the end of the stream, a stray or unclosed quote, a `<` or NUL inside a tag → one malformed row, the next track point still read · `--gpx` with column options, `--delim` or `--skip` refused |
| 17 | `tools/fetch-opensky.py` against a fake S3 bucket: hours kept only when size and ETag match (MD5, or a multipart ETag from its 5 MiB parts), a wrong one refused with nothing left, a damaged kept hour fetched again, a listing in pages read to its end, a tar with two or no CSVs refused, bad days refused | A wrong MD5, a wrong multipart ETag, an ETag that is neither, a day with no files → refused, no `.part` left |
| 18 | `tools/fetch-gbif.py` against a fake GBIF: the query (2024, with coordinates, simple CSV), one request (a rerun asks nothing), waiting until SUCCEEDED, the zip kept whole, the password never printed · `row_counts.awk` with `DELIM` | A login file others can read, a placeholder or wrong login, a FAILED download, a zip of another size or with two files → refused, nothing kept |
| 19 | `tilefile_lower_bound` / `_counted` on exact-sized ASan buffers (empty/single/duplicate/sentinel-guarded subranges + O(log n) probes vs linear scan) · `area.c` parent-narrowing exactness (west-half skip, `UINT64_MAX` level-32, `limit=0`, exact-sized unsorted `.gpt` under ASan) + inner-quadrant actual probe-count drop · `render_tile` on a dense 300,000-point exact-sized unsorted `.gpt` under ASan (forces `count_cell` subdivision) | `import`/`build`/`render` in a non-readable (`0o300`) parent dir or with folder/symlink-to-folder/`dir/`/`.`/`..` outputs fail upfront before input work with 1 stderr line and old output untouched · replacing a symlink to a `0600` file keeps `0600` · parent-dir rotation publishes into the pinned dir fd · relative `-o` paths succeed · `tools/review.sh` parses all steps 19–23 with 2 DESIGN rows and 1 TESTING row (no §8/§9 table leak) · `step-19.sh` verifies Python oracle + `2a15d22` count/CSV/dense-PNG parity, measured OSM Berlin probe drop, and `fsync` → `renameat(pinned dir)` → dir `fsync` order + `EIO`/`EROFS`/`EBADF`/`EINVAL` for both absolute and relative paths |
| 20 | `FOR-64` round-trip (zeros, repeats, `UINT64_MAX`, random runs), CRC32 corruption detection, sparse pyramid counts = brute force, parallel radix sort = plain sort | `.gpt2` vs v1 `.gpt` parity on CLI and HTTP · truncated/corrupt blocks refused cleanly without crash · v1 `.gpt` files still open and serve |
| 21 | Wavelet Matrix rank/select and 2D+time range counts = brute force on random `(code, time)` points (ties, extremes, empty ranges) · level-synchronous BFS and early pruning match full scan | Bad `t0`/`t1` (`t0 > t1`, non-integer, overflow) → 400 · `?t0=&t1=` on tiles, `/count`, `/export.csv` matches Python brute-force · Chrome Time Slider updates view and counts |
| 22 | Indexed PNG (`PLTE`+`tRNS`+LUT, plus automatic RGBA fallback for tiles with > 255 distinct colors such as counts 1..1,000) decodes to the exact same RGBA pixels as `tile_rules.py` for empty, single-point, max-density, > 255-color and random tiles | HTTP/1.1 keep-alive (multiple requests per socket, idle timeout, bad request closes cleanly) · `ETag` / `If-None-Match` → 304 · concurrent slow exports do not starve tile workers |
| 23 | Benchmark harness config/parser unit checks (no live DB required in `make check`) | `make release-test` smoke test for `1.0.0` · Dockerized 2 GiB / 4 GiB benchmark script validation in `step-23.sh` (SKIPPED without Docker) |
| 24 | Multi-threaded concurrency stress unit test on shared `.gpt2` + Wavelet Matrix (`sb_verified`/`pidx_verified` atomics, `gpt2_tile_counts`, `gpt2_tile_counts_time`, `area_count_checked_time`, `wm_range_count_many`) under `make tsan` · runtime `popcnt` parity against scalar SWAR on edge bit patterns | `gpstiles --version` & `version` (exit 0, rejects extra args with exit 2) · HTTP 5xx responses write one structured sanitized stderr line with `gpt2`/`wm` detail · `/api/datasets` `"format"` field + Chrome UI `.gpt` vs `.gpt2` badge · `make demo-build` (2M synthetic timed flights) verified against independent count & decoded PNG · Linux x86-64 GCC/Clang `objdump` confirms `popcnt` instruction in `step-24.sh` |
| 25 | Bounded sharded refcounted CLOCK cache concurrency + eviction + admission-CRC tests · partial 64-key sub-block `gpt2_lower_bound` parity vs full-superblock decode · `--explain` counter invariants | Cold-cache bit-flip → `500` (never wrong count) · warm repeat `bytes_crc == 0` · 8-worker 1 MiB cache TSan/ASan stress · OSM CLI single-pass dir load parity |
| 26 | Shared empty-dropping level-synchronous WM interval-count unit tests · 10,000-case random bbox × window differential fuzz vs brute-force (degenerate edges, `UINT32_MAX`, `lo == hi`) · pyramid-prefix-sum timed tile counts = brute force | T-Drive `time-compare` 9/9 parity & warm p50 `≤ 5 ms` (beating `clickhouse_morton`) · canonical chunk-ordered PNG identical to `v1.0.0` (step 27 deflate tuning) · `wm_extracts == 0` on `/count` |
| 27 | Pre-render strong ETag determinism + ABI golden-bytes test · `fstat()` mutation bypass + fail-closed corrupt latch unit checks · Prometheus `/metrics` format & monotonic counters | `304` p50 `≤ 0.1 ms` with 0 `pread`s (`strace`) and 0 PNG encodes · post-warm-hit corruption still returns `500` + `no-store` · tile p95 `≤ 2×` idle under 8 counts + 4 slow exports · `promtool check metrics` |
| 28 | WM `/histogram` exactness (`Σ bins == /count`, power-of-two bins `64\|128\|256`) · `?max=N` bounds validation & ETag inclusion | Raw-CSV & ClickHouse `GROUP BY` histogram parity · headless Chrome 60-frame scrub (p95 `≤ 16.7 ms`, 0 blank frames) + URL hash restore |
| 29 | `gpstiles verify` 100% `.gpt2` single-bit-flip + CRC-repaired semantic forgery + concurrent-mutation detection (v1 `checksums=none` + `[0,2,15]->[0,3,15]` boundary) · 341-file libFuzzer corpus replay with anti-vacuity counters in `make check` (`for64`, `gpt2`, `wm`, production `server_head_decide` HTTP, `import`) · `1,368`-sweep `src/sys.h` Nth-fault injection (`fault_unit`) | 24+ CPU-h CRC-repairing libFuzzer soak (`26.871` CPU-h, `1.755B` execs, 0 crashes/hangs/mismatches) · Linux Clang LSan (`--leak-canary`) + required 5s/target libFuzzer `detect_leaks=1` CI smoke · 1,000-run interrupted-build crash harness (`ENOSPC`, `EFBIG`, `SIGKILL`/`SIGTERM`, publish boundaries) |
| 30 | Frozen held-out query generator determinism + DuckDB oracle schema tests (no live DB required in `make check`) | 1.2B timed AIS + 668M timed NYC 4 GiB 5-engine Docker benchmark parity & latency · multi-arch release tarball smoke tests (`≤ 512 KiB` stripped) |
| 40 | Two threads never share a context, the main thread's is freed on request, each buffer is destroyed once · every allocation failing in turn while a thread has no context | The shrunk JavaScript has the same syntax tree (acorn, every name and literal included) and Chrome reads the same styles and page · programs grown by exactly the room `size-gate.sh` reports still fit · same answers and speed as step 38's program (`compare_builds.py`) · `step-40.sh` |
| 41 | Time-index width and start for every first and last bucket below 140 and 20,000 random ones = trying all widths · histograms, counts and exports of a dataset don't depend on where its segments count time from · statistics and notes after random files are added and dropped = a count of the points one by one, and notes with one wrong number are refused exactly when it is untrue · one to eight threads count alike · rollups after adding between, joining and dropping segments = counting the points one by one, and only the rollup is asked · every fault injected into add, drop, compact and rollup leaves the old manifest or the new one, no temporary file and no open handle; a wrong bit in any write of a merge is refused or leaves no trace; names are synced before the manifest · `verify` with each read or allocation failing never says that a file is damaged | A manifest that says a rollup covers other segments, or peaks that are too low → refused; the same without notes → the next commit puts it right · notes that contradict themselves → refused · a missing or exchanged rollup → refused · a signal at any moment of a commit, also after each rename → the old state or the new one, no other file · `import`, `build`, `demo`, `render` and `merge -o` onto a manifest or its files → refused · CLI, HTTP and WASM answer alike with and without a rollup, during 50 commits too · time order of repeated places checked by C and Python · `step-41.sh`: T-Drive, and with `STEP41_LARGE=1` NYC in months, AIS plus one day, and a month of AIS that moves on day by day |
| 42 | Random polygons and time windows: `count --poly`, HTTP, Python, the browser reader and an exact winding number in Python give the same counts · a polygon drawn in Chrome with real clicks: count, density, histogram and exported rows = the points Python finds in it; the address brings it back · `snapshot=`: the answer is about the version named or it is `409`, while segments are added and dropped · Python's 64 corners at full precision arrive bit for bit | Polygons that cross themselves, are too wide or too much work: the same refusal and exit code everywhere, and the server's words on the page · Backspace, Enter, Escape, a double click, a tap, the 65th corner, a repeated world, the 180° line · a wrong, repeated or badly escaped `snapshot`; one for a `.gpt` · `--basemap`: 26 wrong URLs and 14 wrong credits refused, the Content-Security-Policy names only that host, a credit with `<b>` stays text, with `none` Chrome asks no other host · the counts example stays within its byte limit |
| 43 | The library on one file, on segments and with a rollup = a count of the points one by one: counts, histograms between uneven times, 256 quantiles, tiles, every row exactly once for 1 to 4 handles and batches from one row up, with the same row number each time · the library = the HTTP server, exported rows digit for digit · ranks of quantiles = DuckDB's `quantile_disc` · on 10 million taxi points: NumPy, DuckDB, and all rows read by 1, 4 and 16 threads · each allocation, read and `fstat()` failing in turn: the right answer or the right error, on every handle of a scan, no open file, nothing left in the thread · a file or a segment that is renamed, or written into and its date set back, during any read of `gpstiles_verify()` · `tests/lib/`, written by another model from the header alone: each of its promises, and 1,000 rounds of load, use, unload | Every wrong call names its argument and changes nothing · structs of older, newer and impossible sizes, unknown bits · damaged, cut, unfinished, old and newer files, each with its own error · a scan cancelled by another thread, closed halfway, or whose dataset and files are gone · a thread with 128 KiB of stack · times at the ends of 64 bits, longitude 180, both poles · a hidden function that can be seen, or a call to `pthread_create`, `signal`, `printf`, `exit` or `getenv` in the library |
| 44 | Arrow: each of the 127 sets of columns, batches of several lengths, two streams of one scan = a count of the points one by one; arrays taken out of a batch outlive the batch, the stream and the dataset, and are released by two threads at once · each allocation and read failing in turn · Python on 300,000 points against NumPy: 150 random questions, times of every kind, rows for NumPy, PyArrow, pandas and DuckDB · DuckDB against the raw points: windows, polygons, WKB, joins, tiles, quantiles = `quantile_disc`, 8 connections at once · `step-44.sh`: 2,000 questions through HTTP, the browser reader, Python and DuckDB | A stream that is dropped halfway, cancelled, or still open when Python ends · a child process after `fork()`, a dataset closed while other threads ask · times without a zone, with one, and `NaT`; a `TIMESTAMPTZ` in SQL, and a text that is no time · NULL as place or time · WKB of other kinds, with holes, in another SRID, cut short · a file that is replaced, damaged or removed between two statements · the extension built for one DuckDB, loaded into four versions |
| 45 | The browser reader's C code, compiled for this machine, reads from a simulated server: a byte can be read only after it was asked for and has come, and is garbage before. Random questions get the same answers as from the file · 94 sidecars, 85 of them wrong in one way, one for each rule, for the independent reader of FORMAT.md, and 93 of them for the browser reader · the folder that `tools/site.py` makes · fuzzing sidecars and their files with repaired checksums: where a sidecar belongs to its file, the answers must be the file's · `step-45.sh`: 2,000 questions to a web server that breaks in 19 ways, a server that does nothing but break in one of them, and Chrome | Pieces with wrong bytes: the reader has to name exactly those · a question that is given up halfway, and the one after it · other data under the same address from one moment to the next · damage that stays: an error, never another answer · no sidecar, a server that sends only whole files · files of a dataset that are gone · more questions at once than there is memory for · other pages of the same web site, with addresses like ours · two files with one name · a request without an answer while others get theirs · a server that never says how long a file is, or sends less than it is asked for each time · the browser's own store: lost, spoiled, full or silent · one of several datasets slow to open · an export that fails · files without points or without times |
| 46 | Golden `.counts` files, and 83 of our own: the page's worker takes the right ones, with the numbers of the independent reader, and refuses the wrong ones, each of which breaks a rule of the format · every pixel that Chrome shows = Python's own counts and colors: three painters (the loop, WebGL computed, WebGL on the card), ten looks (times, comparisons, colors, sliders) · points in view and under the mouse at random places = counting them in Python, without a request · looked at in the middle of a change: the picture, the time written under it and the numbers belong together, or the map is pale · every answer names its version, on every route, also `304` and `HEAD` · `step-46.sh`: the same against the server's PNGs on four real datasets | Numbers around every border: 255, 65,535, 4,095, 2³² − 1, 2⁴⁰ · a change beside the edge between two shades · the 180° line, a repeated world, beyond the poles · colors exactly between two shades · a map that rests between two pixels · a tile that is damaged, of another place or time, an error, or doesn't come · late tiles, an answer that never comes or stops in the middle, Play pressed while a window is on its way, somebody who drags the time all along, a browser window that grows meanwhile, by one pixel too · a jump in the middle of a zoom · a worker that ends or falls silent, a graphics card that is lost, a tab in the background · two servers with two versions, data added while the page asks, a proxy that drops headers · controls changed before the page has started · an address with nonsense in it |
| 47 | The points in the order of time against a count of the points one by one: 2,520 random boxes and 840 tiles both ways, on 42 sets of points: random ones, towns, all in one place or in one bucket, a single point · 1,500 wrong bits in it: an error or the right number, and `verify` refuses every one · random boxes and tiles through the command and HTTP, on a file with the copy and one without · a merge gives byte for byte the file that `build` gives · 34 golden files with sections, 30 of them wrong in one way, for the independent reader, the program's reader and `verify` · each read, write and allocation failing in turn while such a file is built, merged, opened, asked and verified · fuzzing with repaired checksums asks every question three times: both ways, and as the program chooses · reading ahead: a list of what a question says it will read, and of what it reads: all but the first read were said before, little is said in vain, and nothing twice, outside the file, or if it is in the cache or no read was slow · every unit test with buffers of 256 bytes under AddressSanitizer · `step-47.sh`: 1,800 boxes and 1,200 tiles on three real datasets both ways, what the program's choice loses, and how often a question waits for a disk | A window from before the first point to after the last one, and of one step · a box of one point, or with nothing in it · a file built with 1 MiB of memory: the same bytes · damage in the copy: an error for a question that needs it, the right answer for the others · points in the copy that are not those of the index, with every checksum right → `verify` refuses them · a section from a later version: the file can be read, `verify` says that it can't check it, `merge` and `manifest add` refuse it · a manifest of segments with and without the copy, its rollup never with one · reading from a web server doesn't load the section |
| 48 | Points in zones against a look at every edge of every zone, in whole numbers without a limit: random shapes with holes, islands, zones on top of each other, borders in common, and points on corners and borders · the zones tool against rules of our own in Python: the same places as in degrees, across the 180° line, beyond the map's edge, neighbors without a gap · the answers of the command, HTTP and the browser reader are the same, byte for byte · 149 golden files, 139 of them wrong in one way, for the independent reader, the program's reader and `verify` · the most memory that counting ever holds is below `--mem`: with many polygons, long borders, many numbers, many points at once · each read, write, allocation and rename failing in turn, and a signal at any time, while tables are made: a whole table or none · fuzzing with repaired checksums · each zone's color, number and place in the list on the page = Python's own, while it plays, in comparisons and per square kilometer · `step-48.sh`: PostGIS on T-Drive, DuckDB's numbers for New York, shapely on a million points beside random borders, and a web server on which every tenth answer is wrong | A zone of the whole world, of one point, without an area; at the world's corner · a file so large that it is counted in parts · a window from before the first step to after the last, of one step, of none; bins that don't fit into the window · 262,144 numbers and one more · ids and names with quotes, backslashes, other scripts; control characters are refused · a table of other data or other zones under the right name, a row of another table, two runs of zeros in a row · a segment that is added while a set of zones is incomplete; a commit that fails; a pipe with a table's name · a login page in a table's place on a web server · zones made anew while the page is open, zones that never come, a zone across the 180° line and one that fills the screen many times over · a hole whose corners are given one turn around the world away from its outline; a border that steps from 180° to −180° in the middle of the map · a rename that fails when some of a manifest's tables already have their names · a manifest that spells a file's name with other capitals than the folder |
| 49 | Windows from any second to any second against a look at every point's own time, on random points with steps of 1 to 65,536 seconds: counts, tiles, exports, the library's quantiles and histograms, both orders of points, one file or a manifest · the packed list = one packed here by the words of the format, also when it is written in many goes · a merge gives byte for byte the file that `build` gives · files without the seconds answer as before · 20 golden files, 16 of them wrong in one way with every other checksum right, for the independent reader, the program's reader and `verify` · a single flipped bit anywhere in the list: `verify` refuses it, and a question gives the right number or an error · each read, write and allocation failing in turn while such a file is built, merged, opened, asked and verified · fuzzing with repaired checksums: a window's two halves, cut at any second, add up to the whole · the page's windows, number by number, for data with and without the seconds · `step-49.sh`: the raw points of T-Drive, and of New York by DuckDB, against the command, HTTP, Python, DuckDB's extension and the browser reader | A window of one second, one within a single step, one that ends with the last second of a step or begins with its first · the first and the last point in the middle of a step · a step of one second (nothing to store), of 65,536 (16 bits), of 65,537 (refused) · a chunk that is exactly full · a step with more points than are read at once · points of one place and one step in the order of their seconds · a manifest where one segment doesn't know them: all by steps · `merge` of both kinds, refused · a zone's table asked for a part of a step: 422 |
| 50 | Random columns, points, places, windows and conditions against a look at every point: counts, sums, least and largest numbers, for each name, span of time and pixel, and lists of points; by place, by time and as the program chooses; one file, segments, merged files · the work that a question is said to cost is just enough for it, and one unit less is refused; too much of it is 422 from the server and nothing from the command line · blocks whose list contradicts itself under right checksums · every kind of refusal over HTTP, and which one comes first · answers that a browser may keep, and for how long · a question cut into 2 to 1,000 shares gives the same answer and says the same about damage, also with 20 questions at a time; it costs the same by time, and a little more by place · a merge gives byte for byte the file that `build` gives · text, doubles and names become values as Python's `decimal` has it, halves included · averages have the right last digit, also in SQL's `DOUBLE` · 89 golden files with values, 80 of them wrong in one way with every other checksum right, and 23 `.counts` with sums, 16 of them wrong, for the independent reader, the program's reader, `verify` and the page · of the reads, writes and allocations the first 50, the last 50 and some 50 between them failing, one at a time, while such data are imported, built, merged, opened, asked and verified · fuzzing of rows, raw records, conditions and files · the library's promises about values, written from the header alone, and 1,000 rounds of load, use, unload · the page: each pixel's color, the numbers in view, under the mouse, in a box and over time = what Python works out from the points, for averages, sums, conditions and comparisons; while it plays, the numbers in view · `step-50.sh`: DuckDB reads the raw files of all earthquakes and a day of ships, or of all ships, and answers thousands of random questions; a web server on which every tenth answer is wrong | A column without a single value, with one value, of 32 bits; eight columns, 64 bits together, and one more · a category that is full, names of 200 bytes and of 201, in other scripts, with commas, semicolons, quotes and percent signs, two that differ in case only · a block whose numbers are all the same, one without values · numbers at both ends of a range and one beyond · a condition that nothing meets, or everything · points of one place and time with different values · spans of time before 1970, 65,536 of them and one more, a window that cuts one · fewer points, blocks or steps than shares · sums beyond 2⁵³ and the largest that 64 bits hold, and one point more · tiles of exactly as many bytes as allowed, and one more · conditions of 1,000 bytes and of 1,001 · one pixel with nearly all points · data without values: the same files byte for byte, and clear refusals |
| 51 | How many different names there are, for all points, each name of another category, each span of time and each pixel, against a set of names for each: by place, by time, ship by ship and as the program chooses, cut into shares, over several files · the N names with the most points, and the order of those with as many · rows ship by ship against a sorted list of all points, with a place, a window, conditions and `every`; from HTTP, the command, the library, Python and DuckDB · the work that is announced is enough, one unit less is refused · of the ways to answer a question, the program doesn't choose one that takes much more work than another: for hundreds of random questions, and for kinds of them that each way is best for; and how many blocks it looks at before it chooses · a file that is built, merged and read by the independent reader is the same, byte for byte · 41 golden files with tracks, 35 of them wrong in one way with every other checksum right · `verify` finds a point that is missing in the tracks, is somebody else's, or stands out of order · the first 50, the last 50 and some 50 between them of the reads, the writes and the allocations failing one at a time while tracks are written, merged, opened, asked and verified · fuzzing with repaired checksums · the library's promises about tracks, written from the header alone, with handles that take turns · the page: who is in the list, in which order and with how many points; each line's points in their order, its dashes, its place on the screen and its dot; whom a click finds; what is said next to a track; the export; the same while it plays, over the 180° line, and for tracks of years · `step-51.sh`: DuckDB reads the raw file of one day of ships, or of all ships, and finds the same tracks and as many different ships | Points of nobody · a category without any name · pages that are right one by one, but say together that a name ends before it begins · a name with one point, with none in the window, with more than a block · two points of a name in one second, at one place, with different values · 509 names and one more (a page is full) · names in several segments, in only one, under other numbers · `every` that begins before the first point, before 1970, longer than the whole time · as many groups as an answer may have, and one more · more names than the hundred that the page's list shows, on both sides of the 180° line · a name in the address that nobody has · a ship that is silent for an hour, and for a second more · a track of more seconds than the page draws · an answer that comes after its question is no longer asked, is cut off, or is refused · files without tracks: the same byte for byte, and clear refusals |
| 52 | 200 clients that ask at the same moment, twice: everybody gets the answer to the own question, and nobody is refused · each kind of question (counts, histograms, busy places, values, zones, tiles) broken off at one look at the clock after the other, and then asked again: the right answer, and no memory and no file left behind · the same over HTTP: each kind leaves a thread for others while it waits, and what was read before is read again, as proof that it was broken off · short questions beside long ones that wait · clients that leave while they wait, while they are put back and while they are answered · the processors' number, a container's limit and `--workers` against the number of threads and of places · 1,024 connections, and one client more · a server that may only open few files: how many connections it has then, that it still opens a manifest that was replaced, also the fourteenth time, and that somebody makes room when the system has no file for one more · answers that nobody reads, until they are too many: who reads steadily keeps the answer, and nobody loses one for nothing · `bench/clients.c` against a server that gives wrong answers, refuses, or turns connections away · `step-52.sh`: up to 700 clients with frozen questions about taxis, whose counts come from the raw points; 1,100 that want tiles; short questions beside long ones about all ships | Two threads · a long question that has nearly waited for as long as it may when somebody looks at it · long counts that come one after the other · a client that leaves with its place · 128 connections where only 192 files may be open · the client that comes when all connections are taken and all others go on asking · half a processor, "max", more processors than there are, and nonsense in `cpu.max` · everything in the cache, so that nothing is read · a new answer that is as large as all that wait, or larger than what giving up all of them would free · a wrong answer that differs in one bit, is one byte longer, or never comes |

---

## 10. What the code must offer so it can be tested

| Feature | Used by | Step |
|---|---|---|
| Every command exits non-zero on error with a one-line message | All test levels | 0a+ |
| `TEST_SEED` env var for random tests (default 1) | Level 2 | 0a |
| `build --mem SIZE --tmp DIR` | Many-run sort tests | 3a |
| `serve --port 0` picks a free port and prints it on the first line | End-to-end tests run side by side | 5a |
| Pure functions for the math, counting and drawing (no files, no network) | Unit tests | 1–4 |

---

## 11. Decisions

| Decision | Chosen | Rejected and why |
|---|---|---|
| End-to-end and answer checks | Python, built-in modules only | C: more code for the same checks. Extra Python packages: an install step |
| Real-data checks | Separate `make check-data` | Inside `make check`: needs 447 MB of data and takes minutes |
| Fuzzing tool | Stage 7 (step 29, approved 2026-12-17): 5 Clang libFuzzer targets with a CRC-repairing custom mutator (CI smoke + multi-core local soak), with the minimized regression corpus replayed inside `make check` | Unreplayed ad-hoc fuzzing or heavy AFL daemon in `make check` |
| Thread safety | Stage 7 (step 24, approved 2026-12-17): `make tsan` (ThreadSanitizer) on macOS and Linux CI alongside `make sanitize` (ASan + UBSan) | Valgrind Helgrind: slower and redundant with TSan + ASan |
| Code coverage | Not measured | `llvm-cov` report: not set up |
| CI | GitHub Actions across Linux x86-64 (gcc, clang), Linux arm64 (clang), and macOS arm64 (clang) (`make check` + `make sanitize` + `make tsan`, every push) · the local pre-commit hook and `make verify` on macOS | The real-data checks run only on the developer's Mac (the data isn't in the repo) |
| Closed loop | Codex reviewer · Stop hook · local service + release (decision 2026-10-28); from step 3a also a separate Claude skeptic agent, in its own copy | Public server: out of scope (DESIGN §14) |

---

## 12. Closed loop details

### 12.1 `make verify`

| Runs, in order | Stops at first failure |
|---|---|
| `make check` → `make sanitize` → `make check-data` → `tests/validate/step-N.sh` for every step done so far | Yes, prints which part failed |

| Rule | Value |
|---|---|
| Exists from | Step 0b. In step 0a, run `make check` + `make sanitize` instead |
| `make check-data` before step 2 | Prints `check-data: no real-data checks yet` and passes |
| Data-dependent parts | `check-data` and any validation script that needs `data/` print `SKIPPED: <reason>` when the data is missing. A skip is not a pass: list it under "Not verified" in the step file |

The "break on purpose" proof is not part of `make verify`. The agent does it by hand (§8) and records it in the step file.

### 12.2 Stop hook (Claude Code)

| Item | Value |
|---|---|
| Where | `.claude/settings.json` (in git) → `tools/stop-gate.sh` |
| When | Every time a Claude agent tries to end its turn |
| Does | If `src/`, `tests/` or the `Makefile` differ from the last commit (new files included), run `make -s check` |
| Red | Block the stop (exit 2) and send the last 40 lines back to the agent |
| Loop guard | After 3 blocks in a row, let the agent stop. It must write the problem under "Blocked on" in the step file. Counter: `build/stop-gate.count` (ignored, cleared by `make clean`). A green check resets it |
| Time | `make check` takes about 10 minutes now (the browser and download-script tests are most of it). The hook has 300 seconds (`.claude/settings.json`), so it is ended before it can block anything: run `make check` yourself before you end a turn. The pre-commit hook has no such limit |
| Codex as builder | Codex has no Stop hook. AGENTS.md rule instead: run `make check` before ending a turn |

### 12.3 Codex review

| Item | Value |
|---|---|
| Command | `tools/review.sh N` → `codex exec -s read-only -C <repo> -o .review/step-N/round-K.md` |
| Files | `.review/step-N/`: `round-K.diff` (input), `round-K.prompt.md`, `round-K.md` (findings), `round-K.log`. Git-ignored, and outside `build/` so `make clean` can't delete them |
| Codex gets | The step's full change, new files included, built in a temporary index so the real one is untouched: `git add -A` then `git diff --cached <base>`. `<base>` = the last commit (the last approved step), or the empty tree before the first commit. The step file is left out. Plus its DESIGN §12.2 rows · TESTING §9 row · AGENTS.md rules. **Not** the builder's summary or opinion |
| Codex is asked for | Bugs, missing tests, security problems at inputs (files, HTTP), drift from DESIGN. Each finding: severity, `file:line`, how it fails |
| Codex never | Edits files. The sandbox is read-only |
| Builder then | Fixes each finding, or writes why not in the step file under "Review" |
| Rounds | Max 2, enforced: round 2 is told to check each round-1 finding, a 3rd run is refused. A failed Codex run, or a reply that doesn't end with `SUMMARY: high=N medium=N low=N`, doesn't use up a round. One review per step at a time (lock `.review/step-N.lock`). Findings left after round 2 → listed for the developer to decide |
| In the step file | Review round count, findings, and what happened to each |

### 12.4 Validation scripts

| Item | Value |
|---|---|
| Where | `tests/validate/step-N.sh`, one per step, written in that step. Shared helpers in `tests/validate/lib.sh` |
| Does | Runs the step's DESIGN §12.2 "validate by" commands and compares with "expected" |
| Visual steps (4, 6) | Headless Chrome (already installed, nothing to add) saves a screenshot to `build/validate/`. The script checks what it can (tile not empty, bright pixels at the airport). The agent looks at the screenshot too and says what it sees in the step file |
| Kept forever | Later steps re-run all earlier scripts through `make verify`, so old behavior can't silently break |
| Never recursive | A validation script never calls `make verify`. Step 0b's guard checks (failing test → hooks block) run in a scratch copy with a deliberately failing test, never in the real tree |
| Before approval | Steps 5b and 9 validate with `make deploy-test` and `make release-test`: temporary folders in `build/`, test service label, free port, no tag. Removed afterwards. The real `make deploy` / `make release` run only after approval |

### 12.5 Pre-commit hook

| Item | Value |
|---|---|
| Where | `tools/pre-commit` · `make hooks` installs it into `.git/hooks/` |
| Runs | `make check` + `make sanitize` on exactly the staged files, exported to a temp folder (`git checkout-index`). Unstaged edits can't make a commit pass or fail |
| Red | Commit refused |

### 12.6 Deploy: local service on this Mac

| Item | Value |
|---|---|
| When | After the developer approves and the commit is made. From step 5b on |
| Install folder | `~/.local/gpstiles/releases/<commit>/` · `current` link → the running version · `previous` link → the one before |
| Datasets | `~/.local/gpstiles/datasets.conf`: one `.gpt` path per line |
| Service | macOS launchd user agent `local.gpstiles.serve`: starts at login, restarts if it crashes, listens on 127.0.0.1:8080 |
| Logs | `~/.local/gpstiles/logs/` |
| `make deploy` | Build → `make check` → copy to `releases/<commit>` → switch `current` → restart service → smoke test |
| Smoke test | `/api/datasets` lists every file in `datasets.conf` · one tile per dataset returns a real PNG · a bad URL returns 404 |
| Smoke red | Switch `current` back to `previous`, restart, run the smoke test again, exit non-zero. First install (no `previous`): stop and unload the service, remove `current`, exit non-zero |
| Other commands | `make rollback` · `make undeploy` (stop the service, keep the files) · `make status` · `make deploy-test` (pre-approval check, §12.4) |
| Tests and the service | Tests use `serve --port 0`, so they never clash with the service on 8080 |

### 12.7 Release (a package others can install)

| Item | Value |
|---|---|
| When | From step 9. Only on an approved commit with a clean tree |
| `make release-test` | Same package and smoke test in `build/release-test/`, no tag. Used before approval |
| `make release VERSION=x.y.z` | Optimized build of the commit itself (`git archive`), for macOS 13 or later → `dist/gpstiles-x.y.z-macos-arm64.tar.gz` (binary, README, Leaflet's license, and the MIT `LICENSE`) + `.sha256` file → local git tag `vx.y.z` |
| Smoke test | Unpack into a temp folder. The unpacked `gpstiles` imports a 10-row CSV the test writes there, builds it, serves it on `--port 0`, and the smoke checks run against it |
| The library's package (from step 44) | `libgpstiles-x.y.z-…tar.gz`, made in the same run: an example program is built with it in three ways, Python loads it, and the DuckDB extension is loaded into DuckDB. `RELEASE_DUCKDB_PYTHON` names a Python that has DuckDB (default: `data/tools/venv`). Without one there is no release, unless it is `none`; then the output says that the extension was NOT tried |
| Ctrl-C, a full disk, a second release at the same time | Everything is written into a folder of its own in `dist/` first, then come the tag and the names, the checksums last. Whatever goes wrong, nothing is left, or the message names what is (`tests/e2e/test_release_script.py`) |
| Publishing | Uploading anywhere (e.g. GitHub Releases) is outward-facing: only after the developer says so |
| Linux | `tools/release.sh --package-only x.y.z DIR` in the pinned manylinux_2_28 containers, x86-64 and arm64: for glibc 2.28 or later. No tag |

### 12.8 Limits that stop runaway loops

| Limit | Value | Then |
|---|---|---|
| Fix tries for the same problem | 3 | Stop, "Blocked on" in the step file |
| Review rounds | 2 | Developer decides on the leftover findings |
| Stop-hook blocks in a row | 3 | Agent may stop, must record the blocker |
| Builder and reviewer disagree | none | Developer decides. Neither one overrules the other |


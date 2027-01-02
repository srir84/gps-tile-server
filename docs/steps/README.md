# Step reports

gpstiles is being built in small, reviewed steps across ten stages (v1 in stages 1–5; v2 in stage 6; world-class hardening & optimization in stage 7; v2.4.0 ecosystem & WASM in stage 8; v3.0.0 spatial/epoch moat in stage 9; embedding and analytics in stage 10). Each report has the real command output, the bugs planted to prove the tests, and what the reviewers found.

| Stage | Step | Built |
|---|---|---|
| 1 · T-Drive, 10 M points | [0a](step-0a.md) | Makefile, C and Python test runners (themselves tested) |
| | [0b](step-0b.md) | `make verify`, pre-commit and Stop hooks, the Codex review script |
| | [1](step-1.md) | Map math: place → Z-order code → tile |
| | [2](step-2.md) | Importer, checked against `awk` on real T-Drive |
| | [3a](step-3a.md) | External merge sort → `.gpt` file |
| | [3b](step-3b.md) | Reading `.gpt`: memory map, binary search, `info` and `count` |
| | [4](step-4.md) | Tile drawing: per-pixel counts, log color scale, PNG |
| | [5a](step-5a.md) | HTTP server: JSON and PNG tiles |
| | [5b](step-5b.md) | macOS background service, smoke test, automatic rollback |
| | [6](step-6.md) | The map page (Leaflet 1.9.4) |
| | [7](step-7.md) | Exact count in any box, and its API |
| | [8](step-8.md) | Streamed CSV export |
| | [9](step-9.md) | Benchmarks, release package, stage 1 report |
| 2 · new formats, worldwide | [10](step-10.md) | GeoLife, 24,876,977 points, with import options only |
| | [11](step-11.md) | USGS earthquakes worldwide, 4,770,607 points, against USGS's own counts |
| 3 · polylines | [12](step-12.md) | Porto taxi trips, 83,409,386 points, against Python's `csv` and `json` |
| 4 · over a billion | [13](step-13.md) | Fast tiles: a world tile in 0.6 ms instead of 164 ms |
| | [14](step-14.md) | NYC taxis 2009–2010, 668,475,278 points, against DuckDB |
| | [15](step-15.md) | NOAA AIS ships, **1,216,355,854 points**, stage 4 report |
| 5 · GPX, world datasets | [16](step-16.md) | GPX reader; OpenStreetMap GPS traces, **2,675,901,374 points**, stage 5 report |
| | [17](step-17.md) | OpenSky aircraft, 56,869,562 points |
| | [18](step-18.md) | GBIF species sightings of 2024, 287,450,825 points, against GBIF's own record count |
| 6 · v2: out-of-RAM + time | [19](step-19.md) | v1 cleanup + v2 foundation: prior-art citations, narrowed area search, POSIX `fsync` on outputs and parent dirs |
| | [20](step-20.md) | `.gpt2` out-of-RAM format: superblocked `FOR-64` + CRC32, sparse pyramid, pure `pread()`, parallel in-place radix sort |
| | [21](step-21.md) | Optional Wavelet-Matrix time index: `--time-col`, `GPSTWM1\0` pure-`pread()` BFS queries, `?t0=&t1=`, browser Time Slider |
| | [22](step-22.md) | Fast server + indexed PNG: 8-bit `PLTE`+`tRNS` (RGBA fallback > 255 colors), reactor + worker pools, keep-alive, `ETag`/`304`, export isolation |
| | [23](step-23.md) | Dockerized 2 GiB / 4 GiB benchmark suite (`bench/`) vs ClickHouse, PostGIS, `datamaps`, and v1; updated `README.md`; `v1.0.0` release |
| 7 · world-class hardening | [24](step-24.md) | Reconciled `origin/main` (2-parent merge preserving `v1.0.0`), cross-platform CI + `make tsan`, x86-64 runtime `popcnt`, `--version`, async 5xx logging, UI `.gpt2` badge, 2M timed `make demo` |
| | [25](step-25.md) | 16-shard refcounted CLOCK checked-data cache (`--cache-mib 64`), partial 64-key `for64_lower_bound`, persistent TLS worker cursors, single-pass open + sparse-file streaming pre-validation, `--explain` / `count --bbox` |
| | [26](step-26.md) | Sub-5 ms spatio-temporal engine: level-synchronous empty-dropping batched WM (`wm_range_count_{many,total,partition}`), two-phase coalesced timed `/count` (`wm_extracts=0`), pyramid-prefix-sum adaptive timed tile render (`v1.0.0` byte-identical PNG), 9/9 wins over ClickHouse & PostGIS (0.12–0.79 ms) |
| | [27](step-27.md) | Reactor-inline strong `304` (122K–159K QPS, 0 `pread64`s, 0 encodes) + `fstat()` mutation/ctime guards & fail-closed latches, 4-of-8 `/count` cap, 4 KiB/s slow-export floor, `Z_RLE` deflate tuning (`11/1686/776` 0.93–1.57 ms), reactor-inline Prometheus `/metrics` (`promtool` clean), lock-free SPSC `--access-log`, dead-section GC (`460–495 KiB` stripped) |
| | [28](step-28.md) | Interactive time analytics & 60 fps scrub UX: top-level WM `/histogram` (0.15–0.26 ms viewport, 0.54–1.35 ms city, 21/21 raw-CSV + pinned ClickHouse parity), opt-in `?max=N` contrast folded into ETag, `?v=<fp>` `private, immutable` tiles + inline `304`, rate-normalized canvas sparkline + brush + 60 fps Play/Pause + zero-blank double-buffered tile swaps (`ready p95=6.40 ms`, `commit avg=16.66 ms`, 0 blank frames) + pixel-exact URL hash, zlib-compressed embedded `.js`/`.css` (`330–395 KiB` stripped) |
| | [29](step-29.md) | Adversarial verification: O(1)-RAM streaming `gpstiles verify` (100% `.gpt2` single-bit-flip + CRC-repaired semantic forgery + concurrent-mutation detection, `1.88–3.17 MiB` RSS), 5 CRC-repairing libFuzzer targets + `gpt2_small` (`26.871` CPU-h / `1.755B` execs, 0 crashes, 341-file replay corpus), zero-overhead `src/sys.h` fault seam (`1,368` Nth-fault sweeps / `1,527` faults), 1,000-run interrupted-build crash harness, profile-gated FOR-64/CRC (`keep_clean_c11`), 4 real production bugs fixed |
| | [30](step-30.md) | Billion-scale timed proof & multi-arch release: 4 GiB (`swap=0`) build/verify (`0` B overshoot, `oom_kill=0`) & uniform 5-engine held-out suite across T-Drive 10.1M, NYC 668M, and NOAA AIS 1.2B (`5.79 / 17.87 ms` warm & `14.18 ms` VM-cold on 1.2B AIS vs `≤50/≤100 ms` gate, `0` count/pixel mismatches), deterministic multi-arch USTAR `release.sh` (`macos-arm64`, `linux-arm64`, `linux-x86_64`), CI release smoke, demo-first `README.md` & `bench/README.md` |
| 8 · v2.4.0 ecosystem & WASM | [31](step-31.md) | `manylinux_2_28` baseline, `tools/size-gate.sh` + `docs/SIZE-LEDGER.md`, HTML gzip compression (`-4,096 B` headroom), README AIS caption accuracy fix |
| | [32](step-32.md) | Frozen `docs/FORMAT.md`, 41 golden conformance vectors, Python 3.9+ reference reader `tools/format_ref.py`, `import --raw 16\|24` binary streaming, Step 28 CI flake fixes |
| | [33](step-33.md) | Compressed numerical `.counts` tiles (`GPSCNT1`, `src/countswire.{h,c}`), TileJSON 3.0.0 (`/tilejson.json`), opt-in `--allow-frame-origin`, 16 golden `.counts` vectors, libFuzzer target 6 (`counts`) |
| | [34](step-34.md) | `pip install gpstiles` platform wheels (`python/`), NumPy/PyArrow/GeoParquet/DuckDB streaming bridge, Jupyter `show()`, MapLibre GL JS 4.7.1 & deck.gl 9.0.34 `examples/`, `wheels.yml`, `VERIFY.md`, `SECURITY.md` (`0 B` C growth) |
| | [35](step-35.md) | Zero-code NYC 668M monthly-vs-monolith ABBA proof (`3,292` DuckDB-verified checks: `1.93×–3.58×` faster on timed classes, `5.60×` slower on `wide_full` → monolith stays default) + Sans-I/O `ReadBatch` (`src/read_batch.h`, `src/wm.c`, `src/gpt2.c`, opt-in `WILLNEED`, `445,008 B` x86_64) |
| | [36](step-36.md) | Browser-local WASM reader (`make wasm`, `231 KiB` `.wasm`, `0 B` net native growth): synchronous `FileReaderSync` + persistent OPFS + multi-tab Service Worker driving unmodified `www/`, verified on 45 golden vectors, 2,000 live queries, 100 bit-flips, and headless Chrome (`v2.4.0` complete) |
| 9 · v3.0.0 spatial & epochs | [37](step-37.md) | Exact single-polygon `GET ?poly=` (`/count`, `/histogram`, `/export.csv`, `0 B` `.gpt2` format change): exact C11 integer `ST_Covers` kernel (`<= 64` vertices), 9 hard work budgets + HTTP `422`, PostGIS SRID-0 40/40 differential, `461,392 B` x86_64 (`+62,896 B` headroom) |
| | [38](step-38.md) | Opt-in immutable disjoint time-epoch segments (`build --grid/--slot`), `.gpsm` binary manifest (`K <= 64`, `fcntl(F_SETLKW)` dir lock, stage-then-verify, cross-manifest `gc`), live `dsview` hot-reload (`K=64` inline-304 `0.085 ms`), streaming M-way `merge`, and WASM multi-file `.gpsm` drop (`249.8 KiB` `.wasm`), `477,888 B` x86_64 (`+46,400 B` under `512 KiB` hard cap) |
| 10 · room, embedding, analytics | [40](step-40.md) | Room to grow: one context per thread, shrunk page files, size settings per file and an arm64 layout without padding. macOS 517,976 → 471,320 B; room for 45 KB more code on every platform, checked by a gate that grows real programs |
| | [41](step-41.md) | Segments repaired: each counts time from inside its slot (NYC in months: 11 or 12 bits per point instead of 11 to 16), adding data rarely rereads history (a day of ships added to 1.2 billion points: 0.65%), and an optional rollup makes maps of all time as fast as one file. 129 golden files, 28 planted bugs |
| | [42](step-42.md) | Same features everywhere: `poly` in the browser reader, Python, `count` and a drawing tool on the page; `?snapshot=` answers about the version you name or `409`; `--basemap URL\|none` |
| | [43](step-43.md) | `libgpstiles`: the reader as a C library with one header and 17 functions: counts, histograms between any times, exact time quantiles, tiles, rows for many threads; no threads, handlers or output of its own |
| | [44](step-44.md) | Three ways into the library without C and without a server: rows as an Arrow stream, Python answers in its own process, and a DuckDB extension whose functions work on the file where it lies |
| | [45](step-45.md) | A map as a folder on any web server or object storage: the browser fetches only the parts of the files that an answer needs, checks each, and computes exact answers itself; `tools/site.py` makes the folder |
| | [46](step-46.md) | The page gets numbers instead of pictures and paints them itself: the points under the mouse, the points in view and other colors need no request, a comparison fetches only the window that moved |
| | [47](step-47.md) | A second race against ClickHouse, with the tables that suit it best, and an option that stores the points once more in the order of time: a city within one hour reads only that hour |
| | [48](step-48.md) | Zones: districts, regions or any areas from GeoJSON, with holes and islands. Their points are counted once, for each time step; then the map, HTTP and the browser reader know every zone's number for any window at once |
| | [49](step-49.md) | Exact to the second: a file can keep each point's second, so a window from 12:10:17 to 13:44:03 is no longer one of whole half hours |
| | [50](step-50.md) | What the points say: up to eight numbers and names for each point, like a speed or a type of ship. Exact sums and averages, and conditions like "only tankers under way", on the map and everywhere else |
| | [51](step-51.md) | Whose points: exactly how many different ships were in a place, which ones, and the track of each one, on the map, in CSV, SQL, Python and C |
| | [52](step-52.md) | Many clients at once: 1,024 connections, none of 700 clients refused, and whoever asks for little doesn't wait behind those who ask for much |

## Where the evidence is

- **Bugs planted to prove the tests:** every report's "Proof the tests catch bugs" section. Step 13 shows a planted bug that first slipped through, and the test that was strengthened to catch it.
- **Independent answer sources** (never gpstiles's own output): [TESTING.md §6](../TESTING.md#6-where-expected-answers-come-from).
- **Memory safety and fuzzing:** every step runs its tests under AddressSanitizer and UBSan; step 12's reviewer also fuzzed the importer with 3,000 random files against the Python rules.
- **Billions of points, checked end to end:** steps [15](step-15.md) and [16](step-16.md).

Reports cite `PROGRESS.md` and `PROJECT_IDEAS.md`: the builder's working notes, kept outside the repo.

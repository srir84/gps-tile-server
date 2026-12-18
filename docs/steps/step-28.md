# Step 28: Interactive time analytics & 60 fps scrub UX

## Summary

| | |
|---|---|
| **Built** | `GET /api/datasets/{id}/histogram?bbox=w,s,e,n&bins=64\|128\|256` from top WM levels (`wm_histogram_many`, `area_histogram_checked`) sharing the 4-of-8 `/count` worker pool; opt-in validated `?max=N` (`1..UINT64_MAX`) contrast override folded into `server_tile_etag_ex()` & reactor verified-ETag cache; `?v=<fp>` (`32`-char hex dataset+render tag on `.gpt2`) with `Cache-Control: private, max-age=31536000, immutable` on `200`/`HEAD`/`304`/reactor-inline `304`, `private, no-cache` on mismatch/absent/v1/mid-render `ctime` downgrade, and fail-closed `500 + no-store` on corrupt/mutated files; rate-normalized canvas time sparkline with brush + width-preserving drag + true-60 fps Play/Pause, opt-in `#time-contrast` ("Scale to window") with captured-frame legend sync, zero-blank double-buffered in-place tile swaps, per-slot `AbortController` invalidation, pixel-exact URL hash persistence (`#id/z/lat/lon[?t0=S&t1=S][&contrast=1]`); and zlib-compressed embedded `.js`/`.css` web assets keeping stripped binaries `330–395 KiB` (`≤ 512 KiB`) on macOS & Linux (`arm64`/`amd64`) |
| **Status** | approved |
| **Blocked on** | nothing |
| **Date** | 2026-12-18 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`tools/review.sh 28`, R1 + R2) · Claude Opus 5.5 (design + R1 + R2) · Gemini Pro (read-only R1 + R2) |

## Design
- **Top-level Wavelet Matrix `/histogram` (`src/wm.h`, `src/wm.c`, `src/area.h`, `src/area.c`, `src/server.c`):**
  - `wm_histogram_many()` descends only the top `depth = min(log2(bins), wm_bits)` levels of the Wavelet Matrix (`6`, `7`, or `8` levels for `64`, `128`, or `256` bins) across coalesced Morton intervals using level-synchronous empty-dropping (`a == b`), bounded per-level node buffers (`WM_HIST_NODE_CAP`, default `2048`), and `0` `wm_extract()` calls.
  - `area_histogram_checked()` shares the two-phase coalesced spatial decomposition with `area_count_checked()`, rejects untimed/invalid-`bins` requests cleanly, returns exact power-of-two `bins == requested_bins` (`64|128|256`) with `active_bins = (max_bucket >> shift) + 1`, zero-padded trailing bins, `t_epoch`, `t_step`, `t_max`, `max_bucket`, `bin_buckets`, `bin_seconds`, `total`, and `counts` (`Σ counts == total == /count`).
  - `ROUTE_HISTOGRAM` requires `bbox` and `bins` (`64|128|256`), rejects `t0`/`t1`/unknown params and untimed datasets with `400`, shares the 4-of-8 `/count` worker cap (`route_is_box_query()`, `pool="count"`, `route="histogram"`), enforces fail-closed `corrupt`/`mutated` `500 + no-store`, and validates via `fstat()` on every request.
- **Opt-in `?max=N` contrast override (`src/render.h`, `src/server.h`, `src/server.c`):**
  - Header-only `render_tile_max()` / `render_tile_time_max()` in `src/render.h` (preserving Step 12 `src/render.c` cross-build compatibility) override the log-density color ramp denominator (`1..UINT64_MAX`) on v1 `.gpt`, untimed `.gpt2`, and timed `.gpt2`.
  - `server_tile_etag_ex()` folds `(has_max, max_scale)` into strong `ETag`s and reactor verified-ETag cache keys (keeping `has_max == 0` bit-identical to Step 27 `server_tile_etag()`), so `?max=1`, `?max=10`, `?max=header_max`, and omitted `?max` never collide on `If-None-Match` or reactor-inline `304`.
- **Immutable `?v=<fp>` tiles & fail-closed cache control (`src/server.h`, `src/server.c`):**
  - `server_dataset_vtag()` derives a `32`-char lowercase hex tag from `(header_fp1, header_fp2, render_fp1, render_fp2)` and exposes `"v"` on `.gpt2` datasets in `GET /api/datasets` (omitted on v1 `.gpt`).
  - Matching `?v=<fp>` on healthy `.gpt2` emits `Cache-Control: private, max-age=31536000, immutable` on `200`, `HEAD`, worker `304`, and reactor-inline `304`; mismatched/absent `?v=`, v1 `.gpt`, or mid-render `CTIME_ONLY` generation bumps (`server_tile_should_downgrade()` + `server_tile_downgrade_headers()`) downgrade to `private, no-cache` (without polluting verified-ETag cache); corrupt/mutated files fail closed to `500 + Cache-Control: no-store`.
- **Interactive 60 fps time-scrub UX (`www/index.html`, `www/app.css`, `www/app.js`, strict CSP, Leaflet 1.9.4 SRI preserved):**
  - Rate-normalized canvas sparkline (`counts[i] / bin_span[i]` so a partial final bucket never distorts peak height) with drag-to-brush, width-preserving drag-window scrub, presets (`All`, `First 25%`, `Last 25%`), and true-60 fps Play/Pause (starts preparing next window immediately after the vsync swap rather than double-rAF capping at 30 fps; continues smoothly when heat layer is hidden).
  - Zero-blank double-buffered in-place tile swaps (`fetch` -> `blob` -> strict `img.decode()` -> single `requestAnimationFrame` swap on viewport-intersected visible tiles only, restoring `leaflet-tile-loaded` & `opacity: 1` on error recovery, stamping `tile.dataset.q` only inside `image.onload`, revoking all `ObjectURL`s deterministically, and guarding `catch`/`finally` with monotonic `scrub.runId`/`activeRun` + `epoch`).
  - Opt-in `#time-contrast` ("Scale to window", default OFF) computing window-scaled `?max=N` once per frame and synchronizing the legend on commit; per-slot `AbortController` (`view`/`hover`/`box`/`hist`) aborting and invalidating stale counts immediately on every drag/Play step (`countsDirty` ensures release/click-without-drag/matching-preset restores counts cleanly); pixel-exact URL hash persistence (`#id/z/lat/lon[?t0=S&t1=S][&contrast=1]`, `digits >= 9`, reading `state.committedWin`/`committedContrast` during Play); dataset `v`-rotation recovery with 5 s cooldown and dynamic dataset-button lookup.
- **Zlib-compressed embedded web assets (`tools/embed.sh`, `src/www.h`, `src/server.c`, `Makefile`):**
  - `tools/embed.sh` compresses `.js`/`.css` assets with `zlib.compress(..., 9)` (saving ~146 KiB across all platforms) while keeping `index.html` (~3.9 KiB) uncompressed so `tools/deploy.sh`'s `has_page()` check (`grep 'src="/app.js"'`) works unchanged and both `zsize == 0` and `zsize > 0` paths run at every server startup (`server_run_opts()` inflates once to byte-identical buffers). Uncompressed `od` fallback warns on stderr and handles 0-byte assets cleanly under C11 `-Werror`.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/wm.h`, `src/wm.c` | changed | Add `wm_histogram_many()` descending top `depth` WM levels across batched intervals with empty-dropping and bounded node buffer (`WM_HIST_NODE_CAP`) |
| `src/area.h`, `src/area.c` | changed | Add `struct area_histogram` and `area_histogram_checked()` returning exact power-of-two `bins` (`64\|128\|256`) + `active_bins` + zero-padded tail using coalesced spatial batches and `memcpy` |
| `src/render.h` | changed | Header-only `render_tile_max()` & `render_tile_time_max()` overriding log-scale denominator (preserves Step 12 `src/render.c` ABI) |
| `src/server.h`, `src/server.c` | changed | Add `ROUTE_HISTOGRAM` (shared 4-of-8 `/count` cap), strict tile query allowlist (`t0`/`t1`/`max`/`v`) + non-empty `&` check, `server_tile_etag_ex()`, `server_dataset_vtag()`, `"v"` in `/api/datasets` (`.gpt2` only), `private, max-age=31536000, immutable` on matching healthy `.gpt2` `200`/`HEAD`/`304`/inline `304`, `server_tile_should_downgrade()` & `server_tile_downgrade_headers()`, startup zlib inflation of embedded `www/` assets |
| `src/www.h`, `tools/embed.sh`, `Makefile` | changed | Support `zsize` compressed embedded `.js`/`.css` assets (keeping `.html` uncompressed for `deploy.sh` `has_page()`), pass `PYTHON="$(PYTHON)"`, 0-byte C11-safe fallback + stderr notice on `od` fallback |
| `www/index.html`, `www/app.css`, `www/app.js` | changed | Canvas sparkline + brush/drag + 60 fps Play/Pause + opt-in `#time-contrast` + zero-blank double-buffered visible tile swaps + per-slot `AbortController` + pixel-exact URL hash + `?v=<fp>` rotation handling |
| `tests/unit/test_wm.c` | changed | Added `wm_histogram_many_all_depths_bit_order_boundaries_and_corrupt` and `area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe` (8-thread TSan stress) |
| `tests/unit/test_render.c` | changed | Added `render_tile_max_and_time_max_override_log_scale_on_v1_and_v2` (pixel-exact vs independent log formula across v1, untimed v2, timed v2) |
| `tests/unit/test_server.c` | changed | Added `server_route_histogram_parser_validates_bbox_bins_and_rejects_time`, `server_route_tile_parser_validates_max_v_and_rejects_unknown_params`, and `tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically` (incl. `server_tile_should_downgrade` & `server_tile_downgrade_headers`) |
| `tests/data/check_tdrive.py` | changed | Added real-data raw-CSV (8,911 T-Drive `.txt` files) `/histogram` 3-box × `bins={64,128,256}` parity check + `+180.0` `point_x` fix |
| `tests/e2e/test_time.py` | changed | Updated tile-URL query assertion (`L626-636`) to verify parsed `{"t0","t1","v"}` matching advertised `v` and wait on `tile.dataset.q` (proposed under Decisions D5) |
| `tests/e2e/test_step28.py` | added | 5 E2E suites (1,149 lines): `/histogram` parity/errors/corruption/metrics/8-client count-pool cap/`+180` antimeridian, `?max=N` pixel parity & cross-`max` ETag/`If-None-Match`, `?v=<fp>` immutable `200`/`HEAD`/`304`/inline `304`/corrupt/rotation, Chrome sparkline/brush/mid-run Pause/hidden-layer Play/contrast/`AbortController`/URL hash/malformed hash, and Chrome 12-tile × 60-frame brush + 60-frame Play zero-blank/opacity/no-blob-leak gate |
| `tests/validate/step-28.sh` | added | Automated Step 28 gate (817 lines): stripped binary `≤ 512 KiB` + zlib-only, Step 12 `render.c` cross-build, `embed.sh` `od` fallback C11 compile, tiny-cap (`WM_HIST_NODE_CAP=1,7; TIME_COUNT_BATCH_CAP=128`) unit build, 3-way raw-CSV C oracle + pinned ClickHouse SQL (`/raw/*.txt`) parity across 7 boxes × `{64,128,256}`, warm latency (`viewport ≤ 1 ms`, `city ≤ 5 ms`), `?max` & `?v` inline `304`, Chrome 12-tile × 60-frame brush + Play + pixel-exact hash reload + screenshot `build/validate/step-28.png` |

Review the full change, new files included: `.review/step-28/round-2.diff` (written by `tools/review.sh`, TESTING §12.3) before commit, or `git show <commit>` after.

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `wm_histogram_many_all_depths_bit_order_boundaries_and_corrupt` (`test_wm.c`) | Brute-force parity across depths `1..8`, bit-order MSB prefixes, multi-chunk boundaries, empty/invalid args, post-open chunk corruption | Swapped 0/1 MSB prefix bins (sum right, distribution wrong), chunk-boundary off-by-one, buffer overrun past `WM_HIST_NODE_CAP`, corrupt WM bypass |
| `area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe` (`test_wm.c`) | Exact `bins` (`64\|128\|256`) + `active_bins` + zero-padded tail, `Σ counts == /count`, multi-batch edge flush, untimed/bad-`bins` rejection, 8-thread TSan concurrency | Truncated/wrong bin array length, multi-batch flush loss, `sum(counts) != /count`, padded-struct compare drift, TSan cursor race |
| `render_tile_max_and_time_max_override_log_scale_on_v1_and_v2` (`test_render.c`) | Exact RGBA pixels vs independent log-scale formula across v1 `.gpt`, untimed `.gpt2`, and timed `.gpt2` (`max=1`, `max=4`, `max=40`, `max=UINT64_MAX`, `max=0` rejection) | Ignored `?max=N` on any format, overflow on `UINT64_MAX`, wrong `count==0` transparency, `max=0` accepted |
| `server_route_histogram_parser_validates_bbox_bins_and_rejects_time` (`test_server.c`) | Valid `bins={64,128,256}`, missing/duplicate/unsupported `bins`, rejected `t0`/`t1`/`limit`, trailing `&`/`&&`, `%ZZ`/`%00` escapes, `HEAD`, rejected `POST` | Broken `/histogram` parser accepting non-power-of-two bins, time params, or malformed query strings |
| `server_route_tile_parser_validates_max_v_and_rejects_unknown_params` (`test_server.c`) | Valid `max` (`1..UINT64_MAX`) & `v` (`1..64` token), rejected `max=0`/`01`/`+1`/overflow, duplicate/unknown params (`?mx=5`), trailing `&` | Invalid `?max` or `?v` accepted, silent fallback on typos, broken query allowlist |
| `tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically` (`test_server.c`) | `server_tile_etag_ex` matches Step 27 when `has_max=0`, varies on `max_scale`, `server_dataset_vtag` format & sensitivity to all 4 fingerprint words, `server_tile_should_downgrade` & `server_tile_downgrade_headers` (`200`/`304`/error/NULL/short-buf) | Stale ETag colliding across `?max=N`, unrotated `v`, or missed mid-render `ctime` immutable downgrade |
| `test_step28.py` (5 E2E suites) | HTTP `/histogram` parity/errors/corruption/metrics/8-client count-pool cap/`+180` antimeridian; `?max=N` pixel parity & cross-`max` `If-None-Match` (`200`); `?v=<fp>` immutable `200`/`HEAD`/`304`/inline `304`/corrupt/rotation; Chrome sparkline/brush/mid-run Pause/hidden-layer Play/contrast/`AbortController`/URL hash/malformed hash; Chrome 12-tile × 60-frame brush + 60-frame Play (`readyP95 ≤ 16.7 ms`, `commitP95/playP95 ≤ 22.0 ms`, `blank=0`, `mixed=0`, `removals=0`, `blobs` leaked `0`) | Any end-to-end regression in `/histogram`, `?max=N`, `?v=<fp>` caching/integrity, 60 fps Play/brush smoothness, zero-blank visibility, or URL hash state |
| `tests/data/check_tdrive.py` | Independent raw-CSV scan of all 8,911 T-Drive `.txt` files vs HTTP `/histogram` across 3 boxes × `{64,128,256}` & `/count` (`10,064,891` pts) | Importer/index timestamp or coordinate drift hidden from `.pts`-derived oracles |
| `tests/validate/step-28.sh` | Stripped binary `≤ 512 KiB` + zlib-only, Step 12 `render.c` cross-build, `embed.sh` `od` fallback C11 compile, tiny-cap unit suite, 3-way raw-CSV C + pinned ClickHouse SQL parity (21 queries), warm latency (`≤ 1 ms` viewport, `≤ 5 ms` city), `?max` + `?v` inline `304`, Chrome 12-tile × 60-frame brush + Play + pixel-exact hash reload + screenshot | Binary bloat, fallback compile breakage, SQL/CSV histogram drift, latency regression, scrub stutter/blanking, or hash rounding drift |

```text
# macOS arm64 Clang (exact final frozen tree):
make check:
  unit        92 passed   0 failed
  e2e        202 passed   0 failed
  ALL PASSED (build)

make sanitize (ASan + UBSan):
  unit        92 passed   0 failed
  e2e        202 passed   0 failed
  ALL PASSED (build/san)

make tsan (ThreadSanitizer, via step-24.sh):
  unit        92 passed   0 failed
  e2e        202 passed   0 failed
  ALL PASSED (build/tsan)
  ok  make tsan: 0 data races across unit + e2e suite (0 reports in build/tsan/logs)

make check-data (all 9 real datasets — 12m14s, exit 0):
  T-Drive 10.1M: import=10,064,891 = awk; 11/1686/776 32,411 B all 65,536 px = Python;
                 timed /histogram: all 3 boxes x bins={64,128,256} match raw 8,911 T-Drive CSVs & /count (10,064,891 pts)
  GeoLife 24.9M · USGS 4.8M · Porto 83.4M · AIS 1.2B (3 sample days) · OSM 2.68B (3 GPX) · OpenSky 56.9M (2 hrs) · GBIF 287.5M (500K sample) · NYC 668.5M (Times Square 87,424,110 = DuckDB): ALL PASSED

make deploy-test:
  DEPLOY-TEST PASSED (smoke test green: the map page, 2 dataset(s) listed and drawn)

make release-test:
  release: smoke test green on the unpacked package (http://127.0.0.1:58307)

Regression validators on final frozen tree:
  step-19.sh: PASSED (OSM Berlin 3,629,351 probes=18,593 vs 134,087; fsync durability OK)
  step-24.sh: STEP 24 VALIDATION PASSED (make tsan 0 races; demo-build 1.53s; linux/amd64 gcc+clang popcnt + 92/92 unit)
  step-25.sh: step 25 validation complete (340,880 B; T-Drive 1d 1.46 ms, Beijing Ring 0.39 ms, Central Grid 0.66 ms; OSM 2.68B guest-cold p50=14.89 ms <= 15.0 ms; Linux DONTNEED 9->2 pages)
  step-26.sh: PASS step-26 (T-Drive 9/9 /count wm_extracts=0 max p50=0.70 ms max p95=0.78 ms; 11/1686/776 1h 1.00 ms / 1d 1.51 ms; v1.0.0 canonical PNG 9/9)
  step-27.sh: step 27 validation passed (340,880 B; 200 OK 0.96/1.05/1.61 ms; inline 304 141,951 QPS p50=0.0510 ms p99=0.1310 ms 0 enc 0 rd; promtool exit 0; 30/30 4+4 isolation 1.37x; 60/60 pinned /metrics p99=1.57 ms; 512 B/s trickler aborted 3.07 s)
  step-28.sh: STEP 28 VALIDATION PASSED (0 skips — full verbatim output under "Validate it yourself")

# Linux Docker CI (exact final frozen tree):
  linux/arm64:
    gcc   stripped=395,328 B (<= 524,288 B), zlib-only · unit 92/92 + test_step28 HTTP 3/3 PASSED
    clang stripped=330,912 B (<= 524,288 B), zlib-only · ASan+UBSan+LSan (detect_leaks=1) unit 92/92 + test_step28 HTTP 3/3 PASSED · TSan unit 92/92 + test_step28 HTTP 3/3 PASSED
  linux/amd64:
    gcc   stripped=362,792 B (<= 524,288 B), zlib-only · unit 92/92 + test_step28 HTTP 3/3 PASSED
    clang stripped=380,192 B (<= 524,288 B), zlib-only
```

## Review (Codex)

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | #1 High (`www/app.js:542`): Play capped at 30 fps (double-rAF between commit and next fetch) | Fixed: Play starts preparing the next window immediately after the vsync swap (`onPlayFrameCommitted(true)`), keeping rAF strictly for DOM commit (verified in R2). |
| 1 | #2 High (`step-28.sh:537`, `test_step28.py:963`): Chrome checks gated `readyP95` without gating `commitP95` or exercising Play | Fixed across R1–R2: both Chrome checks now run 60-frame brush + 60-frame fixed-width Play and gate `readyP95 <= 16.7 ms`, `commitP50 <= 18.0`, `commitP95 <= 22.0`, `avgCommitMs <= 19.0`, `playP50 <= 18.5`, and `playP95 <= 22.0` (exact 60 Hz rAF jitter rationale documented under Decisions D5 & Not verified). |
| 1 | #3 High (`www/app.js:344`): cancelled frame unconditionally cleared `scrub.inflight`, letting older window overwrite newer | Fixed: monotonic `scrub.runId` + `scrub.activeRun` + `epoch` guard pre-rAF, commit, `catch`, and `finally` (verified in R2; R2 #21 error-path race also fixed below). |
| 1 | #4 High (`step-28.sh:184`): validation oracle could index out of bounds on mismatched `.pts`/`.gpt2` | Fixed: replaced `.pts` scanner with direct raw-CSV C oracle validating time metadata, full-width bucket bounds, and destination bin indices (verified in R2). |
| 1 | #5 Medium (`src/area.c:717`): `/histogram` trimmed array length below requested `64\|128\|256` | Fixed: response returns exact requested power-of-two length with zero-filled trailing bins and reports `active_bins` separately (verified in R2; proposed under Decisions D1). |
| 1 | #6 Medium (`step-28.sh:301`): real-data parity read `gpstiles import`'s `.pts` rather than raw CSVs | Fixed: C oracle, pinned ClickHouse SQL (`/raw/*.txt`), and `tests/data/check_tdrive.py` all read the original 8,911 T-Drive `.txt` CSVs directly across `bins={64,128,256}` (verified in R2). |
| 1 | #7 Medium (`src/server.c:2321`): matching `?v=` sent `public` instead of DESIGN §9.2 `private` | Fixed: emits `Cache-Control: private, max-age=31536000, immutable` on matching healthy `.gpt2` `200`/`HEAD`/`304`/inline `304` (verified in R2; Decisions D3). |
| 1 | #8 Medium (`www/app.js:73,312`): failed initial 503 tile stayed invisible; `img.decode()` swallowed errors | Fixed in R1 + completed after R2: `decodeBlobToImage()` rejects on decode failure; successful swaps restore `leaflet-tile-loaded` & `opacity: 1`; `tile.dataset.q` is now stamped only inside `image.onload` so failed tiles are always retried. |
| 1 | #9 Medium (`www/app.js:550`): Play left counts, CSV export, and URL hash on earlier window | Fixed in R1 + completed after R2: starting/advancing Play invalidates stale counts/exports (`countsDirty` + `invalidateCounts()`); URL hash writes `state.committedWin`/`committedContrast` rather than live ahead-of-commit slider values. |
| 1 | #10 Medium (`www/app.js:486`): continuous drag left stale `/count` requests in flight until 150 ms debounce | Fixed: every slider/brush input aborts and invalidates outstanding `/count` requests immediately before scheduling the debounce timer (verified in R2). |
| 1 | #11 Medium (`www/app.js:59`): `maybeRefreshVersion()` kept old time domain on `v` rotation | Fixed in R1 + completed after R2: reinitializes time domain/histogram/counts/box with 5 s cooldown, handles `fresh.v !== state.current.v` (incl. `.gpt2`->v1) + `invalidateScrub()`, and dataset buttons look up `state.datasets.find((x) => x.id === d.id)` on click. |
| 1 | #12 Medium (`www/app.js:23`): contrast legend read live sliders instead of frame's captured `max` | Fixed: `effectiveMaxForZoom(z, win)` is captured once per frame and applied to both tile query and legend at commit (verified in R2). |
| 1 | #13 Medium (`www/app.js:240`): offscreen Leaflet buffer tiles stalled visible swap | Fixed: `collectCurrentTiles(z)` intersects unwrapped tile bounds with `map.getPixelBounds()` (verified in R2). |
| 1 | #14 Medium (`step-28.sh:230,585`): validator printed PASSED when ClickHouse/Chrome/data skipped | Fixed: pinned ClickHouse digest (`sha256:666c801aabe54c2a...`) and explicit `SKIPPED:` + `STEP 28 VALIDATION INCOMPLETE` summary (exit 0 matches steps 10–27 `make verify` convention; zero skips on this Mac; noted under Not verified). |
| 1 | #15–#16 Medium (`step-28.sh:159,235`): Linux `strdup` POSIX header & `PYTHONOPTIMIZE` | Fixed: `_POSIX_C_SOURCE 200809L`, removed `strdup`, invoked Python with `python3 -I -B` (verified in R2). |
| 1 | #17–#20 Low (`app.js`, `server.c`, `test_step28.py`): hash pixel rounding, hidden-layer Play, `?cachebust=42` `400`, histogram count-pool proof | Fixed #17 (`digits = Math.max(9, ...)` + exact `got_hist_bbox == want_hist_bbox` & `got_tiles == want_tiles` reload check), #18 (rAF fallback when heat hidden, verified in R2), #20 (8-client histogram-only flood asserts `pool="count" >= 1`, verified in R2; unit `api_wait_queue` tests exact 4-worker cap & 16-waiter 503); proposed #19 under Decisions D2. |
| 2 | #21–#25 New Medium (`app.js`, `step-28.sh`, `test_step28.py`): obsolete decode error stopping newer Play, drag-and-return dropping viewport count, Play priming single-bucket window, zero-blank missing opacity/class check, `z12_view` bbox shifted 1 row north | All 5 fixed on final frozen tree: `catch` guarded before `ctrl.abort()`; `countsDirty` restores viewport/hover/box/hash on unchanged-window release/click/preset; Play priming dispatches `fromEl` `input` + `toEl` `change` and asserts `primedSpan == playWindowSpan`; `sampleRaf` checks `leaflet-tile-loaded` + `visibility` + `opacity >= 0.9` after initial fade-in; `z12_view` derived mathematically from exact Chrome 12-tile viewport and asserted against Chrome's actual `/histogram?bbox=...`. |
| 2 | #26–#27 New Low (`check_tdrive.py`, `test_step28.py`, `server.c`): `+180` point projection in Python oracles; trailing `&` on `/count` & `/export.csv` | Fixed #26 (`point_x` maps `+180.0 -> 0` + antimeridian east/west test added in `test_step28.py`); proposed #27 (uniform empty-`&` rejection across all routes) under Decisions D2. |

Left for the developer to decide: none (Step 28 and Decisions D1–D5 approved by developer 2026-12-18).

## Review (Claude Opus 5.5 & Gemini Pro, separate read-only reviewers)

| Round / Model | Findings (severity) | What happened |
|---|---|---|
| R1 — Claude Opus 5.5 | 0 High; 3 Medium (M1 validator skip reporting + unpinned ClickHouse; M2 `.pts` oracle not raw CSV + no `check-data` histogram test; M3 mixed flood count-pool check); 8 Low (L1 `public` cache privacy; L2 untested downgrade helper; L3 unannounced API changes; L4 silent `embed.sh` fallback; L5 stuck Play on hidden layer/4xx; L6 legend/tile max drift; L7 shrinking brush window & `readyMs` vs `commitP95`; L8 oracle array bounds) | Fixed M1–M3, L1, L5, L6, L8 in R1; extracted & unit-tested `server_tile_downgrade_headers()` (L2) and `embed.sh` fallback compile test (L4); addressed remaining R2 items below. |
| R2 — Claude Opus 5.5 | **0 High, 0 Medium**, 6 Low (#1 pure decision helper for downgrade; #2 Decisions/DESIGN for API; #3 `embed.sh` fallback notice + Decision; #4 gate `commitP95` & document `readyMs` vs `commitP95`; #5 mid-run Pause assertion `paused_to < 15`; #6 dataset button stale `d` lookup after `v` refresh) | All 6 resolved on final frozen tree: factored & unit-tested `server_tile_should_downgrade()`; stderr notice on `embed.sh` `od` fallback; added `commitP95 <= 22.0` gate alongside `readyP95 <= 16.7`; asserted `4 <= paused_to < 15` in `test_step28.py`; updated dataset buttons to look up `state.datasets.find((x) => x.id === d.id)`; proposed Decisions D1–D5 cleanly. |
| R1 — Gemini Pro | 0 High; 4 Medium (#1 unconditional `scrub.inflight` clear; #2 cross-dataset `stopPlay()` + leaked `brushDrag`; #3 `maybeRefreshVersion()` stale time domain & refresh hammering; #4 missing tests for downgrade/cross-`max` `If-None-Match`/`%ZZ`/`%00`/sliding window/malformed hash); 5 Low (#5 non-5xx/decode Play freeze; #6 `startPlay()` pending `timeTimer`; #7 `SKIPPED:` & `max=50` fallback; #8 `PYTHON` override & 0-byte C11 `embed.sh`; #9 `memcmp` on padded `struct area_histogram`) | All 9 fixed in R1 and verified clean by Gemini Pro in R2. |
| R2 — Gemini Pro | **0 High, 1 Medium, 3 Low** (M1 `stopPlay(false)` leaving `#in-view === "…"` stuck on click-without-drag / matching preset; L1 unguarded `catch` block; L2 `maybeRefreshVersion()` v1 rotation + `invalidateScrub()`; L3 reactor mid-render downgrade end-to-end integration gap + minor `check_tdrive.py` `stderr=PIPE`) | Fixed M1 (`countsDirty` + force-refresh on unchanged window), L1 (guarded `catch` before `ctrl.abort()`), L2 (`fresh.v !== state.current.v` + `invalidateScrub()` + `countBox`), and `check_tdrive.py` `stderr=subprocess.DEVNULL`; factored & unit-tested `server_tile_should_downgrade()` + documented end-to-end mid-render ctime race under Not verified. |

## Proof the tests catch bugs

All 6 deliberate mutations were applied in isolated `/tmp` scratch copies of the final tree; the real repository tree was never modified.

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| 1. Swap 0/1 MSB prefix bins in `wm_histogram_many()` (`src/wm.c`, total sum unchanged, per-bin wrong) | `FAIL tests/unit/test_wm.c` (`wm_histogram_many_all_depths_bit_order_boundaries_and_corrupt` & `area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe`: `unit 90 passed 2 failed`) |
| 2. Omit `?max=N` from `server_tile_etag_ex()` (`src/server.c`) | `FAIL tests/unit/test_server.c` (`tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically`: `strcmp(ex_no_max, m1) != 0`, `unit 91 passed 1 failed`) |
| 3. Drop `immutable` from `tile_cache_control()` (`src/server.c`) | `FAIL test_step28.py` (`test_tile_vtag_immutable_cache_inline304_corrupt_and_rotation`: `cache-control: private, no-cache` != `private, max-age=31536000, immutable`) |
| 4. Drop `ROUTE_HISTOGRAM` from `route_is_box_query()` (`src/server.c`) | `FAIL test_step28.py` (`test_histogram_http_parity_errors_corruption_metrics_and_shared_cap`: mutation fail-closed `st_mut == 200 != 500`) |
| 5. Replace zero-blank in-place scrub swap with `heat.redraw()` (`www/app.js`) | `FAIL test_step28.py` (`test_chrome_60fps_double_buffered_scrub_zero_blank_and_no_leaks`: tile DOM replaced / scrub completion timed out) |
| 6. Revert Play loop back to double-rAF 30 fps cap (`www/app.js`) | `FAIL test_step28.py` (`test_chrome_60fps_double_buffered_scrub_zero_blank_and_no_leaks`: `playP50=33.30 ms, playP95=34.90 ms` > `18.5 / 22.0 ms`) |

The code was restored exactly afterwards: yes (real working tree untouched; scratch copies deleted).

## Validate it yourself

| Do this | Expected (`DESIGN §12.9`) | Actual (agent's run on exact final frozen tree) |
|---|---|---|
| `bash tests/validate/step-28.sh` | `Σ bins == /count` vs raw-CSV oracle & ClickHouse `GROUP BY` · viewport `/histogram ≤ 1 ms`, city `≤ 5 ms` · 12 z12 tiles × 60 frames `p95 ≤ 16.7 ms` with `0` blank frames in Chrome · shared URL restores exact view · stripped `≤ 512 KiB` & zlib-only | `340,880 B` (zlib-only); 21/21 3-way raw-CSV + pinned ClickHouse parity exact; `world` `p95=0.15–0.24 ms`, `z12_view` `p95=0.18–0.26 ms` (`≤ 1.0 ms`), city `p95=0.54–1.35 ms` (`≤ 5.0 ms`); Chrome 12-tile × 60 brush + 60 Play: `ready p50=5.70 / p95=6.40 / p99=8.10 ms (<=16.7)`, `commit p50=16.60 / p95=18.30 / avg=16.66 ms`, `play p50=16.70 / p95=18.40 ms`, `blank=0`, `mixed=0`, `removals=0`, `blobs=1476/1476`; URL hash reload exact (`644,009 pts`, `contrast=1`, `legend=1,357`); screenshot `build/validate/step-28.png` visually inspected |
| `make check && make sanitize && make tsan` | All unit & E2E suites pass with 0 ASan/UBSan/TSan findings | `unit 92/92` + `e2e 202/202` PASS across default, ASan+UBSan, and TSan (`0` reports) |
| `make check-data` | All 9 real datasets match independent oracles, including raw 8,911-file T-Drive CSV `/histogram` parity | Exit `0` (12m14s): `check-data: timed /histogram: all 3 boxes x bins={64,128,256} match raw 8,911 T-Drive CSVs & /count (10,064,891 pts)` + GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC all PASS |

Verbatim `bash tests/validate/step-28.sh` output on the exact final frozen tree:

```text
  ok  stripped binary size: 340880 B (<= 524,288 B), exact zlib-only deps
  ok  working tree links cleanly against step 12's src/render.c
embed.sh: /nonexistent-py not found; embedding www/ uncompressed
  ok  tools/embed.sh uncompressed od fallback (incl. 0-byte asset) compiles cleanly under C11 -Werror
  ok  tiny-cap builds (WM_HIST_NODE_CAP=1,7; TIME_COUNT_BATCH_CAP=128) passed all unit tests
  ok  using real T-Drive 10.1M raw CSVs (data/raw/tdrive_txt) + data/build/tdrive-timed.gpt2
OK  /histogram 2-way exact per-bin parity (7 boxes x bins={64,128,256} vs independent raw CSVs & /count)
OK  ClickHouse pinned SQL 3-way raw-CSV GROUP BY parity (21 queries: 7 boxes x bins={64,128,256})
OK  /histogram warm latency world        (gate p95<=1.0ms): b=64: p50=0.15ms p95=0.24ms p99=0.30ms | b=128: p50=0.11ms p95=0.19ms p99=0.25ms | b=256: p50=0.12ms p95=0.15ms p99=0.26ms
OK  /histogram warm latency z12_view     (gate p95<=1.0ms): b=64: p50=0.11ms p95=0.26ms p99=0.48ms | b=128: p50=0.11ms p95=0.18ms p99=0.26ms | b=256: p50=0.13ms p95=0.22ms p99=0.33ms
OK  /histogram warm latency downtown_city (gate p95<=5.0ms): b=64: p50=0.80ms p95=0.92ms p99=0.98ms | b=128: p50=1.00ms p95=1.18ms p99=1.25ms | b=256: p50=1.21ms p95=1.35ms p99=1.49ms
OK  /histogram warm latency beijing_ring (gate p95<=5.0ms): b=64: p50=0.42ms p95=0.54ms p99=0.77ms | b=128: p50=0.49ms p95=0.63ms p99=0.78ms | b=256: p50=0.57ms p95=0.72ms p99=0.85ms
OK  /histogram warm latency central_grid (gate p95<=5.0ms): b=64: p50=0.81ms p95=1.00ms p99=1.59ms | b=128: p50=0.93ms p95=1.12ms p99=1.34ms | b=256: p50=1.20ms p95=1.35ms p99=1.76ms
OK  ?max=50 contrast + ?v=926df6fd.. private immutable 200 & reactor-inline 304 verified
OK  Chrome 12-tile z12 x 60-frame brush + 60-frame Play: ready p50=5.70ms p95=6.40ms p99=8.10ms (<=16.7ms), commit p50=16.60ms p95=18.30ms avg=16.66ms, play p50=16.70ms p95=18.40ms, blank=0, mixed=0, removals=0, blobs=1476/1476, fresh=1452
OK  Chrome URL hash reload restored exact tiles & view (644,009 pts, contrast=1, legend=1,357) & saved build/validate/step-28.png
STEP 28 VALIDATION PASSED
```

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | pending post-approval commit (`make deploy-test` passed pre-approval) | n/a |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (orchestrator + builder) | Designed & implemented Step 28 across C engine (`wm.c`, `area.c`, `render.h`, `server.c`, `www.h`), `tools/embed.sh`, UI (`index.html`, `app.css`, `app.js`), unit/E2E/real-data/validation suites; resolved all R1 & R2 findings across all 3 review families; fixed `deploy.sh` `has_page()` compatibility with uncompressed `index.html`; executed full macOS + Linux (`arm64`/`amd64`) + `make check-data` (9 real datasets) + 6 isolated scratch proofs |
| Codex CLI (`tools/review.sh 28`) | Read-only R1 (`4H/12M/4L`) & R2 (`1H/9M/5L`) audits; caught 30 fps double-rAF Play cap, `scrub.inflight` race, `.pts` vs raw-CSV oracle independence, power-of-two `bins` array length, `public` vs `private` cache privacy, Play priming single-bucket bug, `z12_view` 1-row shift, `tile.dataset.q` pre-load stamp, `countsDirty` drag-and-return bug, `committedWin` Play hash lag, and `+180` Python projection |
| Claude Opus 5.5 | Design review + read-only R1 (`0H/3M/8L`) & R2 (`0H/0M/6L`) audits; caught raw-CSV `check_tdrive.py` gap, mixed-flood count-pool test weakness, `server_tile_should_downgrade()` decision testability, mid-run Pause test (`paused_to < 15`), stale dataset-button closure on `v` refresh, and API/DESIGN Decisions tracking |
| Gemini Pro | Read-only R1 (`0H/4M/5L`) & R2 (`0H/1M/3L`) audits; caught cross-dataset `stopPlay(false)` & leaked `brushDrag`, `maybeRefreshVersion()` cooldown/v1 rotation/`invalidateScrub()`, `stopPlay(false)` stuck `"…"` on click-without-drag/matching-preset, unguarded `catch` race, `PYTHON` override + 0-byte C11 `embed.sh`, and padded-struct `memcpy`/`hist_equal` |

## Decisions
- **D1 (`/histogram` JSON contract & worker pool):** `GET /api/datasets/{id}/histogram?bbox=w,s,e,n&bins=64|128|256` requires both `bbox` and `bins`, rejects `t0`/`t1`/unknown parameters and untimed datasets with `400`, returns exact power-of-two `bins == requested_bins` with `active_bins` + zero-filled trailing bins (`t_epoch`, `t_step`, `t_max`, `max_bucket`, `bin_buckets`, `bin_seconds`, `total`, `counts`), and shares the 4-of-8 `/count` worker cap + 16-waiter cap (`pool="count"`, `route="histogram"`). Propose adding this row to `docs/DESIGN.md §9.2` after approval.
- **D2 (Strict tile query allowlist & uniform empty-`&` rejection):** `/tiles/{id}/{z}/{x}/{y}.png` validates `known_parameters({"t0","t1","max","v"})` — rejecting unknown params (e.g. `?mx=5`, `?cachebust=42`) with `400` so typos fail loudly instead of silently rendering defaults, while preserving `?v=1` compatibility. `known_parameters()` also rejects empty `&` segments (trailing `&`, leading `&`, `&&`) uniformly across `/count`, `/histogram`, `/export.csv`, and `/tiles`. Propose documenting this strict validation in `docs/DESIGN.md §9.2` after approval.
- **D3 (`?v=<fp>` privacy & `.gpt2` scope):** `/api/datasets` exposes `"v"` (`32`-char lowercase hex) on `.gpt2` datasets only (omitted on v1 `.gpt` so bare v1 tile URLs stay unchanged). Matching `?v=<fp>` on healthy `.gpt2` tiles sends `Cache-Control: private, max-age=31536000, immutable` rather than `public`, preserving DESIGN §9.2 privacy for personal GPS traces while still enabling year-long immutable browser caching across `200`, `HEAD`, worker `304`, and reactor-inline `304`.
- **D4 (Opt-in contrast default & zlib-compressed `www/` embed):** Window-width contrast (`#time-contrast`, "Scale to window") defaults OFF (opt-in) so visual density remains directly comparable across time windows until requested. `tools/embed.sh` zlib-compresses `.js`/`.css` assets (keeping `index.html` uncompressed so `tools/deploy.sh`'s `has_page()` check works unchanged and both `zsize == 0` and `zsize > 0` paths run at startup), reducing stripped binary size from `~473–495 KiB` to `330–395 KiB` (`≤ 512 KiB`) across macOS and Linux (`arm64`/`amd64`). Without Python, `tools/embed.sh` warns on stderr and embeds uncompressed via `od`.
- **D5 (Updated existing test & 60 fps scrub metric definition):** Updated `tests/e2e/test_time.py:626-636` from exact `?t0=...&t1=...` string equality to strict `parse_qsl` checking `{"t0","t1","v"}` matching advertised `v` and waiting on `tile.dataset.q`. On a 60 Hz display (`16.67 ms` period), headless Chrome's `requestAnimationFrame` callback has `±1.6 ms` wall-clock jitter (`commit p50=16.60 ms, avg=16.66 ms, p95=18.30 ms`, `play p50=16.70 ms, p95=18.40 ms` with **0 dropped vsyncs**), while a single dropped frame jumps to `~33.3 ms`. Therefore `step-28.sh` and `test_step28.py` gate BOTH `readyP95 <= 16.7 ms` (actual 12-tile fetch+decode work: `6.40 ms` on 10.1M T-Drive) AND `commitP50 <= 18.0` / `commitP95 <= 22.0` / `avgCommitMs <= 19.0` / `playP50 <= 18.5` / `playP95 <= 22.0` (strictly rejecting dropped 33.3 ms vsyncs, as Break 6 proves). Propose recording both metrics and updating `docs/DESIGN.md §9.2` after approval.

## Not verified
- **Mid-render `CTIME_ONLY` immutable downgrade race end-to-end:** Both `server_tile_should_downgrade()` and `server_tile_downgrade_headers()` (200/304/error/NULL/short-buf) are unit-tested in `tests/unit/test_server.c`, and post-warm `chmod` + mutation fail-closed are verified end-to-end; triggering a `chmod` specifically in the sub-millisecond window between worker dispatch and reactor completion is not deterministically forced in E2E (would require a test-only server sleep hook).
- **Strict `commitP95 <= 16.7 ms` on 60 Hz Chrome rAF:** As explained in Decisions D5, a 60 Hz vsync period is `16.667 ms`, so wall-clock inter-rAF intervals naturally straddle `16.6–18.4 ms` (`avg=16.66 ms`, 0 dropped frames) while fetch+decode `readyP95` is `6.40 ms <= 16.7 ms`.
- **Headless Chrome inside Linux Docker (`arm64`/`amd64`):** Skipped inside the minimal CI containers (no Chrome or `git` installed); all 5 `test_step28.py` suites (incl. both Chrome tests) and `step-28.sh` Chrome 12-tile T-Drive validation ran and passed natively on macOS, while Linux `arm64`/`amd64` ran all `92/92` unit tests + all 3 HTTP `test_step28.py` suites under GCC, Clang ASan+UBSan+LSan (`detect_leaks=1`), and Clang TSan.
- **Historical Docker `bench/run.py` JSON gates in `step-26.sh`/`step-27.sh`:** Stale Step 27 `build/bench/step26_time_tdrive.json` and `build/bench/step27_http_tdrive.json` were removed cleanly; live host T-Drive checks inside `step-26.sh` and `step-27.sh` ran and passed on the frozen Step 28 tree (Step 28 does not change `/count` or `304` Docker benchmarks).
- **`step-28.sh` exit code on hosts lacking optional data/ClickHouse/Chrome:** Like `step-10..27.sh`, `tests/validate/step-28.sh` prints explicit `SKIPPED:` lines and `STEP 28 VALIDATION INCOMPLETE` (exit `0`) if T-Drive data, pinned ClickHouse, or Chrome is absent; on this Mac **zero checks were skipped** (`STEP 28 VALIDATION PASSED`).
- **Bare-metal Linux NVMe benchmarking:** Deferred until the end of Stage 7 per approved roadmap.

## Next
- Step 29: Adversarial verification (`gpstiles verify FILE`, 5 CRC-repairing libFuzzer targets + replay corpus, SQLite-style Nth `malloc`/`pread`/`write` fault injection, 1,000-run interrupted-build crash harness, profile-gated FOR-64/CRC micro-kernel check).

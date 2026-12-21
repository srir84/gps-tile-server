# Step 36: Browser-Local WASM Reader (`make wasm`, `0 B` Native Growth)

## Summary

| | |
|---|---|
| **Built** | Pure-C11 WebAssembly reader (`make wasm` -> `wasm/dist/gpstiles.wasm` `231 KiB` + `gpstiles.js` `9.4 KiB`, zero Asyncify, zero Emscripten FS, `0 B` net native growth across all 3 platforms), minimal `GPSTILES_WASM` seams in [`src/sys.h`](../../src/sys.h), [`src/gpt2.c`](../../src/gpt2.c), [`src/tilefile.c`](../../src/tilefile.c), and [`src/verify.c`](../../src/verify.c), synchronous `gps_read` bridge [`wasm/io_wasm.c`](../../wasm/io_wasm.c) + [`wasm/io_library.js`](../../wasm/io_library.js), full read-only WASM API [`wasm/gpsw.c`](../../wasm/gpsw.c) + [`wasm/exports.txt`](../../wasm/exports.txt), zero-copy `FileReaderSync` + persistent OPFS Worker [`wasm/worker.js`](../../wasm/worker.js), multi-tab Service Worker [`wasm/sw.js`](../../wasm/sw.js), drop-zone shell [`wasm/index.html`](../../wasm/index.html) driving unmodified `www/`, Node conformance suite [`tests/wasm/conformance.mjs`](../../tests/wasm/conformance.mjs), Chrome E2E validation [`tests/validate/step-36.sh`](../../tests/validate/step-36.sh), and CI `wasm-conformance` job in [`.github/workflows/linux.yml`](../../.github/workflows/linux.yml) |
| **Status** | approved (user-approved Master Plan `v2.4.0` completion — Step 36 finishes `v2.4.0`) |
| **Blocked on** | nothing |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Gemini Helium XHigh read-only reviewer (2 rounds) |

## Design & Architecture
- **0 B native growth seam:**
  - `src/sys.h`: under `#ifdef GPSTILES_WASM`, declares external `sys_pread()` and `sys_close()`; on native production builds, compiles to identical `static inline` pass-throughs (`pread`/`close`).
  - `src/gpt2.c`: routes `gpt2_close`'s `close(g->fd)` through `sys_close(g->fd)` (1-line-for-1-line, zero line shift, preserves `README.md` anchors).
  - `src/tilefile.c` & `src/verify.c`: `#ifndef GPSTILES_WASM` guards POSIX `open`/`fstat`/`mmap`/`munmap`/`close` paths (`tilefile_open`, `tilefile_check_stat_against`, `tilefile_verify_path`), keeping `tilefile_check`, `gpt2_open_fd`, `tilefile_verify_fd`, and all query paths intact.
  - `Makefile`: adds standalone `make wasm` target (excluded from default `make` and `tools/embed.sh`), using local `emcc` when installed or digest-pinned multi-arch `emscripten/emsdk@sha256:b65cf3fb6a6737d45401458342164e1e5a1f20b5917bc4dc6c445bae6a0f10c1` (`--user "$(id -u):$(id -g)" --cache build/emcache`).
- **Synchronous zero-Asyncify WASM engine (`wasm/io_wasm.c`, `wasm/io_library.js`, `wasm/gpsw.c`):**
  - Compiles `gpt2.c`, `wm.c`, `for64.c`, `geo.c`, `area.c`, `render.c`, `countswire.c`, `tilefile.c`, `cache.c`, `import.c`, `verify.c`, `io_wasm.c`, `gpsw.c` with `-std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -Os -flto -DGPSTILES_WASM -sUSE_ZLIB=1 -sFILESYSTEM=0 -sENVIRONMENT=worker,node -sMODULARIZE=1 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=2GB`.
  - `.gpt2` files open via `gpt2_open_fd()` (zero full-file copy, zero cache so every read sees underlying mutations immediately); v1 `.gpt` files cap at `512 MiB` via `tilefile_check()`.
  - Full read-only API: `gpsw_open`, `gpsw_close`, `gpsw_is_bad`, `gpsw_latch_mutated`, `gpsw_verify_handle`, `gpsw_verify_counts_wire`, `gpsw_info_json`, `gpsw_tilejson`, `gpsw_tile_png` (incl. diverging Time Diff), `gpsw_tile_counts`, `gpsw_tile_etag`, `gpsw_count`, `gpsw_histogram`, `gpsw_hotspots`, `gpsw_export_csv`, `gpsw_explain_json`.
- **Browser UX (`wasm/index.html`, `wasm/worker.js`, `wasm/sw.js`):**
  - Serves unmodified `www/{index.html,app.css,app.js,leaflet/*}` (preserving Leaflet 1.9.4 SRI hashes) inside an iframe, intercepting `/api/*`, `/tiles/*`, `/healthz`, `/metrics` via a multi-tab-isolated Service Worker (`tabPorts`, `clientToTab`, `clients.get(clientId)` recovery after idle SW restart, `clients.claim()` on Shift-reload).
  - Supports **Read in place** (zero-copy `FileReaderSync`, per-request liveness probe failing closed on `NotReadableError` with HTTP `500` + `no-store` even on conditional `If-None-Match` requests) and **Keep in browser** (serialized OPFS streaming copy with truncation/post-copy mutation checks, `NoModificationAllowedError` cross-tab preservation, and orphan blob GC).
  - Note: serve `wasm/dist/` at origin root `/` (e.g., `python3 -m http.server 8000 --directory wasm/dist`) because unmodified `www/app.js` uses root-absolute `/api/*` and `/tiles/*` URLs.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/sys.h`, `src/gpt2.c`, `src/tilefile.c`, `src/verify.c` | changed | Minimal `#ifdef GPSTILES_WASM` I/O seam (`0 B` net native growth) |
| `Makefile`, `.gitignore`, `.github/workflows/linux.yml` | changed | Standalone `make wasm` target (digest-pinned `emsdk` + `--user` + cache), gitignore `wasm/dist/`, CI `wasm-conformance` job & exact `445,008 B` x86_64 size gate |
| `wasm/io_wasm.c`, `wasm/io_library.js`, `wasm/gpsw.c`, `wasm/exports.txt` | added | Synchronous `gps_read` bridge and exported C11 WASM read/verify/query API |
| `wasm/index.html`, `wasm/worker.js`, `wasm/sw.js` | added | Local drag-and-drop shell, `FileReaderSync` + OPFS Worker, and multi-tab Service Worker driving unmodified `www/` |
| `tests/wasm/conformance.mjs`, `tests/validate/step-36.sh` | added | Node conformance (45 golden vectors, 2,000 live native-vs-WASM queries, 100-flip parity, `worker.js` VM router/RFC 9110/OPFS suite) & headless Chrome multi-tab/swap/OPFS E2E |
| `docs/SIZE-LEDGER.md`, `docs/steps/step-36.md`, `docs/steps/README.md` | added/changed | Recorded Step 36 `0 B` native growth, `231 KiB` WASM size, and step report |

## Review (Gemini Helium XHigh, 2 Rounds)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Helium H1–H4 | Unserialized async Worker ops; OPFS mid-copy truncation infinite loop; single global `workerPort` clobbering multi-tab / 30 s hang; missing `worker.js` HTTP/RFC 9110/ETag/same-size overwrite/multi-tab tests | Added `runExclusive` mutex, strict `buf.byteLength === want` + post-copy `size`/`lastModified` check, per-tab `tabPorts` + `map.html?tab=` + `rejectPending` + dead-port cleanup, and full Node VM + Chrome Test A–D suite |
| R1 Helium M1–M6 + L1–L3 | Reverted unrelated `step-32.sh` edit; strict RFC 9110 `If-None-Match` & `HEAD`/`*` `/export.csv`; `parseIntStrict` length/`-0`/`%00`/`?v=` validation; `offBig > BigInt(MAX_SAFE_INTEGER)` before `Number()` + strict `io_library.js` int check; error-path handle cleanup + orphan OPFS GC; Docker `--user` + CI `STEP36_REQUIRE_ALL=1`; `INT64_MAX` guard in `read_exact_handle` | All fixed |
| R2 Helium M1–M4 + L1–L5 | Cross-tab OPFS `NoModificationAllowedError` blob preservation + publish dataset only after `writeOpfsMeta`; idle SW restart `clientToTab` recovery via `clients.get(clientId)`; non-vacuous `fakeSize = 2^53+2` `gpsRead` test; Chrome Test C `old_tab !== new_tab` reload barrier; `SERVER_MAX_ID = 32`, standalone `*` in `etagMatches`, required `bins` on `/histogram` + reject empty `?bbox=` on `/hotspots`, `index.html` `.catch()` & single-flight `bridgeServiceWorker` | All fixed and re-verified green |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Omit `ds->corrupt = 1;` inside `wasm/gpsw.c:latch_area_rc()` | `tests/wasm/conformance.mjs` (`AssertionError: expected corrupt latch == 1`) |
| Skip `probeHandleAlive(ds)` before inline `304` in `wasm/worker.js` | `tests/wasm/conformance.mjs` (`AssertionError: mutated file returned 304 instead of 500!`) |
| Collapse `wasm/sw.js` `tabPorts` lookup to `latestTabId` | `tests/validate/step-36.sh` Chrome Test D (`AssertionError`: Tab 1 saw `['tab2-only']` instead of `['sf-v1']`) |

The code was restored exactly afterwards: yes (real working tree untouched).

## Verification Output
- `STEP36_REQUIRE_ALL=1 bash tests/validate/step-36.sh`: **`STEP 36 VALIDATION PASSED`** (0 skips):
  - Native `build/gpstiles` SHA-256 byte-identical before/after `make wasm` (`wasm/dist/gpstiles.wasm = 231,040 B <= 409,600 B`, excluded from `build/gen/www.c`).
  - Step 19 standalone `area.o` link & Step 30 README anchors green.
  - `tests/wasm/conformance.mjs`: 45/45 reader golden vectors (29 `.gpt`/`.gpt2` + 16 `GPSCNT1`), 2,000/2,000 seeded live native-vs-WASM queries (`700` `.counts`, `450` `.png`, `50` Time Diff PNG, `400` `/count`, `200` `/histogram`, `100` `/hotspots`, `100` `/export.csv` across `plain-v1`, `untimed-v2`, `dense-timed`, and real 10.1M `tdrive-timed`), `gpsw_tile_etag`, 100/100 single-bit flip parity vs `gpstiles verify` + runtime corrupt latch, `-EIO` sticky latch, and `worker.js` VM router/RFC 9110/`304`-after-mutation/`5 GiB` & `2^53+1`/OPFS lock/truncation/GC tests.
  - Headless Chrome E2E: Test A (`v1 .gpt` + dense 132k `.gpt2` painted pixels, Time Diff, hotspots, TileJSON, `HEAD`/`GET` export, `POST` `405`, 0 errors), Test B (same-size in-place overwrite -> `If-None-Match` returns `500 no-store`, never `304`, `/healthz 503`), Test C (OPFS survives disk unlink + normal reload & Shift-reload with distinct `tabId`, 0 errors), Test D (2-tab same-origin isolation: Tab 1 `['sf-v1']`, Tab 2 `['tab2-only']`, 0 errors).
  - Native & `manylinux_2_28` (`arm64` + `x86_64`) size gates passed with **`0 B` native growth**.
- `make check` + `make sanitize`: verified via `pre-commit` hook.
- `make tsan`: verified green.

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`445,008 B`** (`+0 B` vs Step 35, `+79,280 B` headroom under `524,288 B`)
- `manylinux_2_28-aarch64`: **`461,392 B`** (`+0 B` vs Step 35, `ceiling_gap = 61,848 B`, `+62,896 B` headroom)
- `macos-arm64`: **`464,200 B`** (`+0 B` vs Step 35 `d367394`, `+60,088 B` headroom)
- `wasm/dist/gpstiles.wasm`: **`231,040 B`** (`225.6 KiB`, `gpstiles.js` = `9,620 B`)

## Not verified
- Safari & Firefox OPFS `FileSystemSyncAccessHandle` manual browser verification (automated E2E tested in Chrome/Chromium).
- External release publication (GitHub Release / TestPyPI / PyPI — held for explicit developer approval per AGENTS.md).
- Live GitHub Actions CI run for Step 36 `wasm-conformance` job (runs automatically on push).

## Next
- `v2.4.0` engineering steps (Steps 31–36) are complete; deploy locally to `127.0.0.1:8090` via `make deploy`.
- Step 37 (`v3.0.0`): Exact single-polygon `GET ?poly=...` (`/count`, `/histogram`, `/export.csv`, `<= 64` vertices, `ST_Covers` oracle, HTTP `422` budgets, `<= +16,384 B`).

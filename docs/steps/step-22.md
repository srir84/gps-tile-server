# Step 22: Fast server + 8-bit indexed PNG

## Summary

| | |
|---|---|
| **Built** | 8-bit indexed palette PNG (`PLTE` + 1-byte `tRNS=[0]` + 1,024-entry exact color memo + per-thread reusable scratch & `z_stream`) with automatic 32-bit RGBA fallback above 255 distinct non-empty colors; single `poll()` reactor (`SERVER_MAX_CONNECTIONS = 128`, `TCP_NODELAY`, non-blocking `writev()` response drain, non-blocking `accept()` backoff, incremental `O(N)` header scan); fixed 8-thread API pool (`CONN_API_WAIT` pre-render RST discard) + isolated 4-thread export pool (`CONN_EXPORT_WAIT` FIFO promotion, RFC 9112 §9.6 half-close preservation, confirmed-RST cancel, `503` + `Retry-After: 1`); HTTP/1.1 keep-alive (`max=100`, `idle_timeout = min(timeout, 2)`) & pipelining; strong 128-bit `ETag`, `Cache-Control: private, no-cache`, RFC 9110 `If-None-Match` -> `304 Not Modified`, and `Date` on all responses |
| **Status** | approved (2026-12-17) |
| **Blocked on** | nothing |
| **Date** | 2026-12-16 |
| **Agent(s)** | Antigravity (Orchestrator + Builder) · Pre-build council: Claude Opus 5.5, Gemini 4 Neon Medium, Codex CLI · Reviewers: Codex CLI (`tools/review.sh 22`, rounds 1–2), Claude Opus 5.5 (skeptic, rounds 1–2), Claude Fable 5.2 (security/HTTP/1.1, round 1), Gemini 4 Neon Medium (Round 1 Judge + Post-Round-2 Sign-Off: `PASS`) |

## In numbers (measured on this Mac: Apple M3 Max, 16 cores, 128 GB, final binary)

| Metric | Before (Step 20/21 RGBA + thread-per-conn) | After (Step 22 Indexed PNG + worker-pool reactor) | Change |
|---|---:|---:|---:|
| **T-Drive `11/1686/776` PNG size** (`33,090` lit px, `223` colors) | `52,467 B` (`color_type=6`) | **`34,118 B`** (`color_type=3`, `PLTE`+`tRNS=[0]`) | **-35.0%** (`-18,349 B`, 65,536/65,536 RGBA pixels identical) |
| **T-Drive `.gpt2` `bench` z0 p50 / p99** (`step-20.sh`) | `0.66 / 0.73 ms` | **`0.24 / 0.27 ms`** | **2.75× faster p50 · 2.70× faster p99** |
| **T-Drive `.gpt2` `bench` z10 p50 / p99** (`step-20.sh`) | `5.28 / 5.96 ms` | **`2.85 / 3.38 ms`** | **1.85× faster p50 · 1.76× faster p99** |
| **T-Drive `.gpt2` `bench` worst p99 (z0–24)** (`step-20.sh`) | `11.45 ms` | **`4.38 ms`** | **2.61× faster worst p99** |
| **Porto 83M `.gpt` `bench` z0 p50 / p99** (`step-13.sh`) | `0.94 ms` | **`0.16 / 0.17 ms`** | **5.5× faster** (`z0–13` worst p99 `21.73 ms`) |
| **Export + slow-reader isolation** (`step-22.sh` live T-Drive) | thread-per-conn (no export cap, blocking writes) | **32 concurrent tiles in `27.8–33.6 ms`** under 8 pinned exports (9th -> `503`) + 12 non-reading clients | Zero API worker pinning, zero tile starvation |
| **Per-tile heap churn** (`src/render.c`) | `~1.1 MiB/tile` (`counts` + `raw` + `compress2` deflate tables) | **0 scratch allocs** (per-thread TLS + `deflateReset`; only exact compressed PNG `malloc`) | Eliminated ASan quarantine RSS spike & allocator churn |

## Design
- **8-bit indexed PNG with automatic >255-color RGBA fallback (`src/render.h`, `src/render.c`):**
  - `render_png()` scans the `256×256` pixel counts in deterministic raster order. Count `0` maps directly to palette index `0` (transparent via a 1-byte `tRNS = [0]` chunk). Non-zero counts look up `render_color(count, max)` through a 1,024-entry (`PNG_MEMO_BITS = 10`) direct-mapped memo keyed by the full 64-bit `count` (collisions recompute directly from `render_color()`, guaranteeing bit-exact RGB parity) and assign deterministic raster-order indices `1..255` via a 512-slot open-addressed RGB table (`PLTE` = `3 * ncolors` bytes).
  - If a 256th distinct non-empty RGB color appears, `render_png()` switches cleanly to 32-bit RGBA (`color_type = 6`) for that tile so zero precision is ever lost.
  - Per-thread reusable scratch `struct render_tls` (`counts[65536]`, `memo[1024]`, `pal_key[512]`, `pal_index[512]`, `plte[768]`, `raw[256*1025]`, `zbuf[270336]`, and a persistent `z_stream` initialized once with `deflateInit` and reset per tile via `deflateReset`) is managed via POSIX `pthread_key_t` with `render_tls_destroy()` (`deflateEnd` + `free`) on thread exit, returning an exact-sized `malloc(n)` buffer. `count_cell()` stays anchored at `src/render.c#L26` (`step-19.sh`) and `src/render.h` preserves full cross-build compatibility with `step-12:src/render.c`.
- **Non-blocking reactor + isolated worker pools (`src/server.h`, `src/server.c`):**
  - Single `poll()` reactor owns all `SERVER_MAX_CONNECTIONS = 128` accepted sockets (`O_NONBLOCK`, `FD_CLOEXEC`, `TCP_NODELAY`), a self-pipe (`wake_pipe`) for worker completion wakeups, and a non-blocking 50 ms listener retry timer (`accept_paused` / `accept_retry_at`) on `EMFILE`/`ENFILE` so established keep-alive clients never stall.
  - **API pool (`SERVER_API_WORKERS = 8`):** joinable threads (with full `queue_init` error propagation and clean stop + `pthread_join` + free on partial startup failure) execute zero socket I/O. Excess requests sit in reactor-polled `CONN_API_WAIT` where confirmed client resets (`POLLERR | POLLNVAL | SO_ERROR != 0` or non-`EAGAIN` `read() < 0`) are discarded *before* rendering, while clean `SHUT_WR` half-closes (`read_closed = 1`) and pipelined trailing bytes are preserved. Completed responses return via `ret_q` and drain non-blockingly via `writev()` in `CONN_WRITING_RESP` (`c->resp_owned_body` freed on every completion, error, or deadline path).
  - **Export pool (`SERVER_MAX_EXPORTS = 4`, `SERVER_EXPORT_QUEUE = 4`):** streaming `/export.csv` runs exclusively on its own 4-thread pool (keeping its `3*timeout` idle-write and `6*timeout` total deadlines). Excess exports wait in reactor-polled `CONN_EXPORT_WAIT` (FIFO promotion on worker return, confirmed-RST cancellation freeing wait slots immediately, clean `SHUT_WR` preserved through promotion or `timeout` -> `503` + `Retry-After: 1` per RFC 9112 §9.6, `linger_dropped` reset cleanly across slot reuse). A 9th concurrent export gets immediate `503` + `Retry-After: 1`.
- **HTTP/1.1 keep-alive, pipelining, smuggling defense, and `ETag`/`304` (`src/server.c`):**
  - Incremental `O(N)` header scanning (`scan_pos` cursor with 3-byte overlap for `\r\n\r\n` and incremental NUL scan), single leading CRLF skip even when split across reads (RFC 9112 §2.2), strict framing validation (`parse_te_tokens()` validates transfer-coding tokens, final `chunked`, and single `chunked` before method dispatch; duplicate/malformed `Content-Length`, bare CR/LF, `obs-fold`, and HTAB/SP/CTL in request targets -> `400` + close; well-formed `POST` with body -> `405` + `Allow: GET, HEAD` + close; `GET`/`HEAD` with body -> `400` + close).
  - Persistent connections (`SERVER_KEEPALIVE_MAX = 100`, `idle_timeout = min(timeout, 2)`, silent close on idle expiry, pipelined suffix preserved via `memmove`, `Host` re-checked on every request, `408` lingers cleanly, `/export.csv` always closes).
  - Strong 128-bit content-hash `ETag` (`server_etag_compute()`, folding `X-Points` into tile ETags; precomputed at startup for embedded `www/` assets) + `Cache-Control: private, no-cache` + RFC 9110 `Date` on all responses. `headers_match_etag()` validates *all* `If-None-Match` lines together as one combined field (rejecting SP/CTL in `etagc`, mixed `*` + tags across lines, duplicate `*`, and trailing malformed lines) and evaluates only *after* tile/count/export validation so corrupt `.gpt2`/WM always returns `500` + `Cache-Control: no-store`. Standalone `If-None-Match: *` on `/export.csv` returns bodyless `304` + `Cache-Control: no-store` after `area_count_checked`.

## Files changed

| File | Change | Why |
|---|---|---|
| `src/render.h`, `src/render.c` | changed | 8-bit indexed PNG (`PLTE`+`tRNS=[0]`, 1,024-entry 64-bit memo, >255-color RGBA fallback), per-thread `render_tls` + reusable `z_stream` (`deflateReset`) |
| `src/server.h`, `src/server.c` | changed | Non-blocking `poll()` reactor (`128` slots, `TCP_NODELAY`, `writev()`, `accept()` backoff), 8-thread API pool (`CONN_API_WAIT` + `CONN_WRITING_RESP`), isolated 4-thread export pool (`CONN_EXPORT_WAIT`), HTTP/1.1 keep-alive & pipelining, `ETag`/`Cache-Control`/`If-None-Match`/`304`/`Date` |
| `tools/png_check.py` | changed | Accept 8-bit indexed (`PLTE` + exact 1-byte `tRNS=[0]`) and RGBA (incl. optional valid suggested `PLTE`, filter bytes `0..4`); enforce single `IHDR`, consecutive `IDAT`, no unknown critical chunks |
| `tests/oracle/tile_rules.py` | changed | Decode 8-bit indexed (`PLTE`+`tRNS`) and RGBA (incl. optional valid suggested `PLTE`), enforce PNG chunk ordering/CRCs/critical chunks, raise `ValueError` on truncated chunks |
| `tests/unit/test_render.c` | changed | Indexed PNG unit tests (empty, 1, 255 exact cutoff, 256 RGBA fallback, 65,536 memo collisions, 64-bit aliasing, `UINT64_MAX`/extreme `max`, 8-thread concurrent reentrancy with safe partial-start cleanup) |
| `tests/unit/test_server.c`, `tests/unit/main.c`, `tests/unit/suites.h` | added / changed | Unit suite for `server_etag_compute()` determinism/byte/`X-Points` sensitivity and `server_etag_matches()` RFC 9110 weak comparison, `*`, SP/CTL rejection, and malformed lists |
| `tests/e2e/test_fast_server.py` | added | 4 E2E suites covering indexed PNG + >255 RGBA fallback + `png_check.py`/`decode_png` edge cases; HTTP/1.1 keep-alive, pipelining, Nagle timing, split CRLF, `max=100`, idle close, smuggling/TE/`POST` 405 vs 400; `ETag`/`304`/multi-line `If-None-Match`/corrupt `.gpt2`+WM anti-spoof; export isolation + FIFO promotion + `SHUT_WR` waiter preservation + confirmed-RST cancel + stalled idle-write timeout + slow-reader non-pinning + 320-conn churn + 128×2 keep-alive reuse |
| `tests/e2e/test_server.py`, `tests/e2e/test_time.py` | changed | Updated Slowloris saturation test to 136 drips (> 128 slots) with independent `408` deadline check; updated `test_time.py` to decode indexed PNGs via `tile_rules.decode_png()` |
| `tests/validate/step-13.sh`, `step-19.sh`, `step-21.sh`, `step-22.sh` | changed / added | Updated historical pre-Step-22 RGBA parity checks in `step-13.sh`/`step-19.sh` to compare all 65,536 decoded RGBA pixels (`step-21.sh` updated to decode indexed PNGs); added `step-22.sh` with independent sorted-key run-length `peak_z` oracle, >255 fallback, live isolation, and all-25-zoom `bench` check |
| `docs/DESIGN.md`, `README.md`, `docs/steps/README.md`, `docs/steps/step-22.md` | changed / added | Updated §5.5/§7/§9.2/§12.8 for indexed PNG (`1,024`-entry memo), reactor/pools, `/export.csv` `Connection: close`, `ETag`/`304`, C line count, step index, and Step 22 report |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback` (`test_render.c`) | Exact `PLTE`+`tRNS=[0]` encoding for `0`, `1`, `255` non-empty colors, automatic `color_type=6` RGBA switch at `256` colors, all 65,536 decoded pixels = `render_color()` | Broken palette assignment, missing `tRNS`, off-by-one 255/256 cutoff, wrong pixel colors |
| `indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads` (`test_render.c`) | 65,536 distinct counts (64 collisions/bucket), 64-bit aliasing (`1` vs `(1<<32)+1`), `UINT64_MAX`/`max=0`/`max=1`/`count>max`, 8 concurrent pthreads matching single-threaded bytes | 32-bit memo key truncation, collision corruption, thread-unsafe shared scratch, partial thread-start UB |
| `etag_compute_is_deterministic_and_sensitive_to_bytes_and_points` (`test_server.c`) | 128-bit quoted ETag determinism, 1-byte sensitivity, `has_points`/`X-Points` sensitivity on identical PNG bytes | Non-deterministic ETag or tile `X-Points` collision |
| `etag_matches_follows_rfc9110_weak_comparison_rules` (`test_server.c`) | Exact, `W/`, OWS, comma lists, quoted commas, standalone `*`; rejects `"other", *`, lowercase `w/`, SP (`"a b"`), CTL, unquoted, trailing junk | False `304` on malformed `If-None-Match` lists or invalid `etagc` |
| `test_indexed_png_and_rgba_fallback_over_cli_and_http` (`test_fast_server.py`) | CLI == HTTP bytes for type-3 indexed, empty, and >255 type-6 RGBA tiles; all 65,536 pixels = `tile_rules.py`; valid RGBA suggested `PLTE` accepted; malformed PNGs, `tRNS=[0,0]`, and RGBA filter `5` rejected | Broken indexed/RGBA encoding, pixel drift, overly strict/lenient PNG validator |
| `test_http11_keepalive_pipelining_nagle_limits_idle_and_smuggling` (`test_fast_server.py`) | Socket reuse, 3-req pipelining, 50 sequential tiles `< 1s` (Nagle/delayed-ACK), split leading `\r`+`\n`, bad `Host` on 2nd req, pipelined NUL, HTTP/1.0 close vs keep-alive, `max=100`, silent idle close, smuggling/`obs-fold`/`POST` 405 vs invalid-TE 400, export `Connection: close` | Keep-alive/pipelining corruption, Nagle stalls, DNS-rebinding bypass on reused sockets, smuggling |
| `test_etag_cache_control_if_none_match_304_and_corrupt_no_spoof` (`test_fast_server.py`) | `ETag`/`Cache-Control`/`Date`/`CSP` on 200 & 304 across all cacheable routes, strong/weak/split/multi-line `If-None-Match`, export `If-None-Match: *` -> `304`, corrupt `.gpt2` superblock & corrupt WM returning `500` + `no-store` under `*` | Missing headers on 304, multi-line wildcard false 304, early 304 hiding corrupt data |
| `test_export_isolation_worker_pinning_and_slot_churn_recovery` (`test_fast_server.py`) | 4 running + 4 waiters + 9th `503`, `SHUT_WR` waiter preserved through promotion, confirmed-RST waiter cancel freeing slot, 32 concurrent tiles fast under load, strict FIFO promotion order, stalled running export idle-write timeout recovery, 12 non-reading clients not pinning 8 API workers, 24 API-waiter RSTs, 320-conn churn + 128 simultaneous sockets completing 2 keep-alive requests each | Export starvation, broken/out-of-order waiter promotion, dropped half-close waiters, leaked wait/conn slots, slow-reader API worker pinning |
| `tests/validate/step-22.sh` | Real 10,064,891-pt T-Drive (and 250k fallback): indexed PNG size & all 65,536 pixels vs independent sorted-key run-length `peak_z=8145` oracle, >255 RGBA fallback, keep-alive/pipelining/`304`/corrupt-500, 8 exports + 12 slow readers isolation, all-25-zoom `bench` p50 gate | Real-scale indexed PNG drift, blank-tile bypass, worker pinning, perf regression |

```text
unit        65 passed   0 failed
e2e        172 passed   0 failed
ALL PASSED (build)                                    make check
unit        65 passed   0 failed
e2e        172 passed   0 failed
ALL PASSED (build/san)                                make sanitize
check-data: T-Drive (10.1M, render 11/1686/776: bytes=34118, all 65,536 px = Python),
            GeoLife (24.9M), USGS (4.8M), Porto (83.4M), AIS (3 days + 4-run merge),
            OSM (3 GPX), OpenSky (2 hours), GBIF (500k + download.json),
            NYC (668.5M = DuckDB): ALL PASSED (0 skipped)
cc -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -Wframe-larger-than=8192
   -D_FILE_OFFSET_BITS=64 -pthread -Isrc -fsyntax-only src/render.c src/server.c: 0 warnings
Linux GCC 12.2.0 -Werror -Wframe-larger-than=8192 -D_FILE_OFFSET_BITS=64 -pthread
   (rust:1-slim-bookworm, read-only): src/server.c -> LINUX_GCC12_SERVER_OK
Working-tree step-12:src/render.c cross-build: STEP12_CROSSBUILD_OK
--- tests/validate/step-0a.sh … step-12.sh: ALL PASSED (incl. step-5b deploy/rollback, step-6 Chrome, step-9 release-test)
--- tests/validate/step-13.sh: ALL PASSED (all 20 .gpt files = step 12 pixel for pixel; Porto z0 p99 0.17 ms, worst z0–13 21.73 ms)
--- tests/validate/step-19.sh: ALL PASSED (OSM Berlin 2.68B probes=18593 vs 134087, fsync durability OK)
--- tests/validate/step-20.sh: ALL PASSED (T-Drive 0.429x, peak RSS 9.8 MiB, vmmap 0 regions, bench worst p99 4.38 ms)
--- tests/validate/step-21.sh: ALL PASSED (T-Drive timed .gpt2, peak RSS 8.3 MiB, Chrome Time Slider Full=8,529,173 -> First 25%=2,672,219)
--- tests/validate/step-22.sh (T-Drive, 10,064,891 pts):
  ok  T-Drive (10,064,891 pts) indexed PNG 11/1686/776: type=3 34118 B (33090 lit px, peak=8145, all 65,536 = oracle) · >255-color RGBA fallback OK
  ok  keep-alive (10 reqs + 3-req pipeline), ETag/304, Date, corrupt .gpt2 If-None-Match:* -> 500, png_check rejects bad tRNS
  ok  isolation: 8 pinned exports (9th -> 503) + 12 slow readers, 32 concurrent tiles served in 33.6 ms (server clean)
  ok  bench T-Drive (10,064,891 pts) .gpt2 (indexed PNG): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:0.28/0.34 5:1.62/3.04 10:3.54/13.58 15:1.22/6.05 20:0.21/1.17 · worst p50/p99: 3.96/13.58 ms (step 21 z0/z10 p50: 0.66/5.28 ms)
--- tests/validate/step-22.sh (250k fallback without data/raw/tdrive_txt):
  ok  250k fixture indexed PNG 11/1686/776: type=3 29634 B (64117 lit px, peak=14, all 65,536 = oracle) · >255-color RGBA fallback OK
  ok  keep-alive (10 reqs + 3-req pipeline), ETag/304, Date, corrupt .gpt2 If-None-Match:* -> 500, png_check rejects bad tRNS
  ok  isolation: 8 pinned exports (9th -> 503) + 12 slow readers, 32 concurrent tiles served in 37.6 ms (server clean)
  ok  bench 250k fixture .gpt2 (indexed PNG): zoom 0, 5, 10, 15, 20 p50/p99 (ms): 0:0.15/0.18 5:0.15/0.16 10:0.41/0.61 15:0.17/0.18 20:0.15/0.15 · worst p50/p99: 5.44/5.7 ms (step 21 z0/z10 p50: 0.66/5.28 ms)
--- make deploy-test: DEPLOY-TEST PASSED
```

## Review (Codex)

Run with `tools/review.sh 22` (read-only, fresh context, max 2 rounds). Files in `.review/step-22/`.

| Round | Finding (severity, file:line) | What happened |
|---|---|---|
| 1 | Medium #1–#4 (`server.c`: blocking API writes stalling tile workers; unpolled export wait slots leaking on cancel; partial worker startup & `queue_init` error handling; quadratic fragmented header scan) | Fixed & verified in Round 2 (`CONN_WRITING_RESP` `writev()`, reactor-polled `CONN_EXPORT_WAIT`, joinable workers + full error cleanup, incremental `scan_pos`) |
| 1 | Medium #5–#8 (`server.c`: export `If-None-Match: *` -> `304`; `step-22.sh` blank-tile bypass; `test_fast_server.py` export isolation proof; `test_server.py` 70 vs 128 Slowloris coverage) | #5 & #8 fully fixed & verified in Round 2; #6 & #7 hardened further after Round 2 (below) |
| 1 | Low #9–#14 (`/export.csv` `Connection: close` documented & tested; mixed `"old", *` rejected; `POST` with body -> `405`; `Date` on all responses; `png_check.py` `tRNS` check; `DESIGN.md` `1,024`-entry memo) | #9, #11, #12, #14 fully fixed & verified in Round 2; #10 & #13 hardened further after Round 2 (below) |
| 2 | Medium (R1-#7 partly fixed): `test_fast_server.py` never proved waiting exports promote to `200 OK` | Fixed post-R2: release running exports before waiter timeout, assert all 4 waiters return `200 OK` with exact `X-Rows` & CSV bodies, plus strict FIFO order test (`w_first` starts before `w_second`) |
| 2 | Medium (New #1): `server.c:1875` queued export dropped on clean `SHUT_WR` half-close (`RFC 9112 §9.6`) | Fixed post-R2: `read() == 0` with `SO_ERROR == 0` sets `read_closed = 1` (omitted from `pollfd[]`, preserved through promotion or expiry); confirmed TCP RST (`POLLERR`/`SO_ERROR`/`read < 0`) still cancels immediately; both tested in `test_fast_server.py` |
| 2 | Medium (New #2): `server.c:1539,1710` queued API requests not visible to reactor on client reset | Fixed post-R2: added `CONN_API_WAIT` state (`running_api` capped at `SERVER_API_WORKERS = 8`); reactor discards confirmed resets before rendering while preserving `SHUT_WR` and pipelined bytes |
| 2 | Medium (New #3): `server.c:1741` `nanosleep(50ms)` inside `accept()` error loop stalled established clients | Fixed post-R2: replaced with non-blocking `accept_paused` + `accept_retry_at = ms_from_now(50)` folded into `poll_ms` |
| 2 | Low (R1-#6, #10, #13 partly fixed + New #4–#11): independent `peak_z` from sorted keys (`step-22.sh`), combined multi-line `If-None-Match` + `etagc` SP rejection, exact `tRNS == b"\x00"`, split leading `\r`+`\n`, `linger_dropped` reset, `Transfer-Encoding` final-`chunked` check before method dispatch, RGBA row filter `0..4`, valid RGBA suggested `PLTE` accepted, partial `pthread_create` cleanup (`test_render.c`), 128-socket 2nd keep-alive request (`test_fast_server.py:715-730`), all-25-zoom numeric `bench` check (`step-22.sh`) | All 11 fixed post-R2 and verified under normal + ASan/UBSan builds |

## Review (Claude skeptic & Fable security auditor, separate agents)

| Round | Agent & Finding (severity) | What happened |
|---|---|---|
| 1 | Claude Opus 5.5 (`REQUEST CHANGES`, `high=0 medium=2 low=7`): M1 slow readers pinning 8 API workers; M2 missing worker-pinning & 300-conn slot-churn tests; L1 partial worker-spawn cleanup; L2 queued export deadline/disconnect; L3 stale comments (`render.h`, `step-13.sh`); L4 inline `render_tile_time` allocation; L5 `step-22.sh` speedup & `proc.poll()`; L6 PNG chunk ordering/critical chunks; L7 ASan timing scale | Fixed M1, M2, L1–L3, L5–L7 in Round 1 fixes; L4 deferred to preserve `step-12:src/render.c` cross-build (documented under **Decisions**) |
| 1 | Claude Fable 5.2 (`REQUEST CHANGES`, `high=1 medium=3 low=8`): H1 slow readers pinning 8 API workers; M1 Nagle + delayed-ACK (`TCP_NODELAY` + `writev()`); M2 `CONN_EXPORT_WAIT`; M3 `test_server.py` 136 drips + `408` timing; L1 `Date` on all responses; L2 reject `*` in list; L3 linger on `408`; L4 `tRNS` & truncated-chunk `ValueError`; L5 `step-22.sh` oracle/speedup; L6 docs sync; L7 leading CRLF & absolute-form target; L8 security regression tests (`Host` on 2nd req, split `If-None-Match`, pipelined NUL, `obs-fold`, CSP on 304, corrupt WM `*`) | All fixed except absolute-form target (deferred — origin-form only, documented under **Decisions**) |
| 2 | Claude Opus 5.5 (`REQUEST CHANGES`, `high=0 medium=1 low=4`): M1 waiting export promotion & FIFO order never tested; L1 `linger_dropped` inherited across reused slot; L2 multi-line `If-None-Match` mixed wildcard / trailing junk; L3 queued export dropped on `SHUT_WR`; L4 split leading CRLF (`\r` then `\n`) | All 5 fixed post-R2 and verified |

## Review (Gemini 4 Neon Medium Judge & Post-Round-2 Sign-Off)

| Round | Agent & Role | Outcome |
|---|---|---|
| Pre-build | Gemini 4 Neon Medium (HTTP/1.1 & Concurrency Architect) | Specified reactor state machine, export isolation, smuggling defenses, and ETag/304 anti-spoof rules |
| Post-R1 | Gemini 4 Neon Medium (Independent Judge) | Consolidated all 3 Round 1 reviews into 15 Must-Fixes + 4 Explicit Rulings (`.review/step-22-council/r1_judge.md`) |
| Post-R2 | Gemini 4 Neon Medium (Independent Sign-Off Auditor) | Audited all Round 2 fixes against Codex R2 & Opus R2; confirmed **0 High, 0 Medium** open and issued **`SIGN-OFF: PASS`** (`.review/step-22-council/post_r2_signoff.md`; the 128-socket second-request loop at `tests/e2e/test_fast_server.py:715-730` fell past the 680-line prompt slice and was verified directly under both normal and ASan/UBSan runs) |

## Proof the tests catch bugs

Every deliberate break was planted in a throwaway scratch copy in `/tmp` (deleted immediately afterwards); the real tree was never modified.

| # | Deliberate break (in a scratch copy) | Test that failed |
|---|---|---|
| B1 | `src/render.c`: truncate memo key comparison to `(uint32_t)e->count != (uint32_t)count` | `tests/unit/test_render.c:175,185` (`indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads`) |
| B2 | `src/render.c`: clamp 256th+ distinct color to palette index `255` instead of returning `0` for RGBA fallback | `tests/unit/test_render.c:171` (`indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback`) |
| B3 | `src/render.c`: omit the 1-byte `tRNS = [0]` chunk on indexed PNGs | `tests/unit/test_render.c:173` (`a_png_has_valid_chunks_and_every_pixel` & `indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback`) |
| B4 | `src/server.c`: zero out `points` bytes in `server_etag_compute()` | `tests/unit/test_server.c:27` (`etag_compute_is_deterministic_and_sensitive_to_bytes_and_points`) |
| B5 | `src/server.c`: return `1` whenever any `If-None-Match` line is `*` (ignoring `inm_lines == 1 && !saw_tags`) | `tests/e2e/test_fast_server.py:464` (`test_etag_cache_control_if_none_match_304_and_corrupt_no_spoof`: `"old"\r\nIf-None-Match: *` got `304`) |
| B6 | `src/server.c`: disable `req.has_body` rejection for `GET`/`HEAD` requests | `tests/e2e/test_fast_server.py:362` (`test_http11_keepalive_pipelining_nagle_limits_idle_and_smuggling`: `GET` with `Transfer-Encoding: chunked` got `200`) |
| B7 | `src/server.c`: remove `reactor_promote_export_waiters()` call when an export worker returns | `tests/e2e/test_fast_server.py:569` (`test_export_isolation_worker_pinning_and_slot_churn_recovery`: waiting export got `503` instead of `200`) |
| B8 | `src/server.c`: close `CONN_EXPORT_WAIT` on clean `dr == 0` (`SHUT_WR`) instead of setting `read_closed = 1` | `tests/e2e/test_fast_server.py:546` (`test_export_isolation_worker_pinning_and_slot_churn_recovery`: half-closed waiter dropped) |

The code was restored exactly afterwards: yes (real tree was never modified during proofs).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `make check && make sanitize` | `ALL PASSED (build)` and `ALL PASSED (build/san)` | `unit 65 passed 0 failed`, `e2e 172 passed 0 failed` under both |
| `make check-data` | All 9 real datasets pass with 0 skipped | All 9 datasets passed (T-Drive `bytes=34118` 65,536/65,536 px = Python, GeoLife, USGS, Porto, AIS, OSM, OpenSky, GBIF, NYC 668.5M = DuckDB) |
| `bash tests/validate/step-22.sh` | 4 `ok` lines on real 10M T-Drive | All 4 `ok` lines passed (`type=3 34118 B`, `peak=8145`, `33090` lit px, all `65,536` = sorted-key oracle, >255 RGBA fallback, keep-alive/pipelining/`304`/corrupt-500, 32 tiles in `33.6 ms` under 8 pinned exports + 12 slow readers, all 25 `bench` zooms green) |
| `bash tests/validate/step-13.sh && bash tests/validate/step-19.sh && bash tests/validate/step-20.sh && bash tests/validate/step-21.sh` | All historical Stage 3–6 validators pass | All 4 passed (`step-13.sh` matched Step 12 pixel-for-pixel across all 20 `.gpt` files including 2.68B OSM & 1.13B AIS; `step-20.sh` worst p99 dropped to `4.38 ms`) |
| `make deploy-test` | `DEPLOY-TEST PASSED` | `DEPLOY-TEST PASSED` (21/21 checks) |

## Deploy (from step 5b, after approval)

| Command | Smoke test | Rolled back? |
|---|---|---|
| `GPSTILES_PORT=8090 make deploy` | (pending developer approval) | |

## Who did what

| Agent | Did |
|---|---|
| Antigravity (Orchestrator + Builder) | Coordinated 4-model council, implemented indexed PNG + TLS `z_stream` (`src/render.c`), non-blocking reactor + API/Export worker pools + HTTP/1.1 keep-alive/ETag/304 (`src/server.c`), updated PNG checkers & validators, resolved all Round 1 & Round 2 findings, ran full `check`/`sanitize`/`check-data`/`step-0a..13,19..22`/`deploy-test`, Linux GCC 12 check, and 8 deliberate breaks |
| Claude Opus 5.5 | Pre-build indexed PNG & concurrency architecture; Skeptic Reviewer Rounds 1 & 2 (caught blocking API writes, missing slow-reader & slot-churn tests, partial startup cleanup, PNG chunk rules, waiter promotion/FIFO test gap, `linger_dropped` reuse, multi-line `If-None-Match`, `SHUT_WR` waiter drop, split leading CRLF) |
| Claude Fable 5.2 | Round 1 Security & HTTP/1.1 Auditor (flagged H1 slow-reader worker pinning, Nagle + delayed-ACK, `CONN_EXPORT_WAIT`, Slowloris test coverage, `Date`, `408` linger, `tRNS` & truncated-chunk `ValueError`, security regression matrix) |
| Codex CLI | Pre-build compatibility audit; official `tools/review.sh 22` Reviewer Rounds 1 & 2 (caught blocking API writes, unpolled export/API waiters, quadratic header scan, export `If-None-Match: *`, blank-tile & header-peak oracle gaps, `SHUT_WR` vs confirmed RST, non-blocking `accept()` backoff, `Transfer-Encoding` validation before `405`, `tRNS=[0,0]`, RGBA filter `5` & suggested `PLTE`, `test_render.c` partial pthread cleanup, 128-socket 2nd-request proof, all-25-zoom `bench` check) |
| Gemini 4 Neon Medium | Pre-build HTTP/1.1 Architect; Round 1 Judge (15 Must-Fixes + 4 Rulings); Post-Round-2 Sign-Off Auditor (`SIGN-OFF: PASS`) |

## Decisions

1. **Historical PNG parity (`tests/validate/step-13.sh`, `tests/validate/step-19.sh`) — approved 2026-12-17:**
   - **Chosen:** Updated raw-byte PNG comparisons against pre-Step-22 RGBA binaries (`step-12`, `2a15d22`) to decode and compare all `65,536` RGBA pixels via `tile_rules.decode_png()` (keeping all count and CSV byte comparisons untouched).
   - **Why:** Step 22 intentionally switches `<= 255`-color tiles from 32-bit RGBA (`color_type=6`) to 8-bit indexed (`color_type=3`), reducing PNG bytes by ~35% while remaining bit-identical in decoded RGBA pixel output.
2. **`SERVER_MAX_CONNECTIONS = 128` and `tests/e2e/test_server.py:276` updated to `136` drips (Judge Ruling A — approved 2026-12-17):**
   - **Chosen:** Raised reactor slot capacity from `64` to `128` (needed for persistent keep-alive browsers plus slow writers) and updated the Slowloris saturation test from `70` to `136` (`128 + 8`) drips with an independent `408` timing bound.
   - **Why:** Keeping `70` drips against `128` slots would silently stop saturating the table; `136` drips restores full Slowloris and request-deadline regression coverage.
3. **`/export.csv` stays `Connection: close` and honors standalone `If-None-Match: *` -> `304` (Judge Rulings B & C — approved 2026-12-17):**
   - **Chosen:** `/export.csv` (`GET` and `HEAD`) always closes the connection (documented in `docs/DESIGN.md:390` and tested in `test_fast_server.py`) and evaluates standalone `If-None-Match: *` *after* `area_count_checked`, returning bodyless `304` + `Cache-Control: no-store` + `Date` + `Connection: close`.
   - **Why:** Preserves `test_export.py`'s immediate-EOF contract, avoids handing leftover pipelined bytes back from blocking streaming export workers to the reactor, and follows RFC 9110 §13.1.2 without masking `400`/`413`/`500` errors.
4. **Origin-form request targets only & `render_tile_time` kept `static inline` in `src/render.h` (Judge Ruling D — approved 2026-12-17):**
   - **Chosen:** Keep origin-form targets only (rejecting RFC 9112 §3.2.2 absolute-form `http://host/path` safely with `400`) and keep `render_tile_time()` `static inline` in `src/render.h`.
   - **Why:** `gpstiles` is a local origin server (never an HTTP proxy), avoiding authority-vs-Host reconciliation complexity; keeping `render_tile_time` inline preserves `step-13.sh`'s cross-build against `step-12:src/render.c`.

## Not verified

- **Linux native GCC 12 link + runtime execution with `zlib1g-dev`:** Docker `rust:1-slim-bookworm` verified GCC 12.2.0 `-Werror -Wframe-larger-than=8192 -D_FILE_OFFSET_BITS=64 -pthread -fsyntax-only` on `src/server.c`, but lacked `/usr/include/zlib.h`, so `src/render.c` and live runtime execution were tested on macOS Clang + ASan/UBSan rather than linked/executed natively under Linux GCC 12.
- **`tests/validate/step-14.sh`–`step-18.sh` multi-hour full raw-dataset rebuild scripts:** Because rebuilding `build/gpstiles` invalidates their `build/validate/*.gpt` cache keys and triggers multi-hour re-imports of 22 GB `osm-gps.tar.xz` and 35 GB `gbif.zip` (while `src/import.c` and `src/build.c` were not modified in Step 22), those five rebuild scripts were not re-run in full. All 9 real datasets were verified end-to-end by `make check-data` (0 skipped, including 668.5M NYC Taxis = DuckDB), and `step-13.sh` verified decoded pixel parity against Step 12 across all 20 built `.gpt` files including 2.68B `osm-gps.gpt` and 1.13B `ais-2023.gpt`.
- **`EMFILE`/`ENFILE` `accept()` backoff under live fd exhaustion:** Verified by static review (`src/server.c:1873-1883, 1923-1927`) and Gemini 4 Neon Sign-Off, not triggered dynamically via `ulimit -n` in an E2E test.
- **Cold OS page-cache & 2 GiB / 4 GiB RAM-cap Docker benchmarks:** Planned for Step 23 (`bench/`).

## Next
- Start **Step 23** (`docs/DESIGN.md` §12.8): reproducible Dockerized 2 GiB / 4 GiB benchmark suite (`bench/`) vs ClickHouse, PostGIS, `datamaps`, and v1; updated `README.md` with honest trade-off tables; `v1.0.0` release (`make release-test` pre-approval; `make release VERSION=1.0.0` after developer approval).

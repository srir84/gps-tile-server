# Step 33: Compressed Numerical `.counts` Tiles (`GPSCNT1`), TileJSON 3.0.0 & Opt-In `--allow-frame-origin`

## Summary

| | |
|---|---|
| **Built** | Frozen `GPSCNT1` wire codec [`src/countswire.h`](../../src/countswire.h) / [`src/countswire.c`](../../src/countswire.c) (encoder linked, `counts_wire_decode()` dead-stripped `0 B` from `gpstiles`), `GET/HEAD /tiles/{id}/{z}/{x}/{y}.counts[?t0=&t1=&v=]` with full `.png` cache/ETag/inline-304/ctime/corrupt parity, reactor-inline TileJSON 3.0.0 (`GET/HEAD /api/datasets/{id}/tilejson.json`), opt-in `--allow-frame-origin ORIGIN` CSP embedding, `docs/FORMAT.md` §5 + 16 golden `.counts` vectors (`C1–C6`, `N1–N10`, total `57` vectors in C & Python 3.9+), libFuzzer target 6 (`tests/fuzz/fuzz_counts.c` with zlib-aware custom mutator), fault-injection sweep, and `tests/e2e/test_v24.py` |
| **Status** | approved (user-approved Master Plan `v2.4.0` execution) |
| **Blocked on** | nothing |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high), Claude CLI (`fable-5.2`), & Gemini Helium XHigh read-only reviewers (2 rounds) |

## Design
- **`GPSCNT1` wire format (`docs/FORMAT.md` §5, `src/countswire.{h,c}`):** Fixed 80-byte little-endian header (`"GPSCNT1\0"`, `header_size=80`, `cell_order=1` Morton 16-bit, deterministic `codec = (raw_len > 64) ? 1 : 0`, `z`, `flags` bit 0 `HAS_TIME`, `x`, `y`, full signed `int64_t` `t0 <= t1`, `points`, `max_cell`, `raw_len`, `raw_crc32`, `body_len <= 1,048,576`, `header_crc32`). Body reuses `gpt2_encode_leb128()` (`count << 1`, `(zrun << 1) | 1`, canonical LEB128 summing to 65,536 cells, zlib level 6 when `codec=1`). Pure numerical payload (no `max_pixel_count[z]`), served with `Content-Type: application/vnd.gpstiles.counts` and NO `Content-Encoding` (proxy-safe). `counts_wire_decode()` is linked into unit/fuzz/fault binaries and dead-stripped (`0 B`) from `build/gpstiles`.
- **`.counts` route & cache parity (`src/server.{h,c}`, `src/area.{h,c}`):** Served through `ROUTE_TILE` (`tile_fmt = 1`, rejecting `?max`, `?t0b`, `?t1b` with `400`). Supports `.gpt` v1 (via exported `area_v1_tile_counts()`, keeping Step 19 standalone `area.o` link free of `countswire.o`/`server.o`), `.gpt2` v2 untimed, and `.gpt2` v2 timed. Distinct ETag kind byte `'C'` vs PNG `'T'` (leaving PNG ETags byte-identical to `v2.3.0`) + format bit in `etag_slot.zoom_flags` (zero inline-304 cache collision, `0` preads at `p50 = 0.056 ms`). Full `?v=` immutable caching, ctime-only downgrade preserving `application/vnd.gpstiles.counts`, fail-closed `500` + `no-store` on corrupt/mutated datasets, and Prometheus `route="counts_tile"` series.
- **TileJSON 3.0.0 (`GET/HEAD /api/datasets/{id}/tilejson.json`):** Reactor-inline, rejects any query string (`400`), checks dataset `fstat` health (`500` + `no-store` if corrupt/mutated), clamps `center` strictly inside `bounds` (TileJSON §3.6, verified on 1-point datasets), publishes absolute `tiles` and `gpstiles.counts` URLs from validated `Host` (port strictly `1..65535`, no leading zeros; HTTP/1.0 `--host 0.0.0.0` maps to `127.0.0.1`), and honors `X-Forwarded-Proto: https` strictly when `Host` matches a configured `--allow-host` entry.
- **Opt-in Jupyter iframe embedding (`--allow-frame-origin ORIGIN`):** Default `serve` retains strict `frame-ancestors 'none'`. Passing `--allow-frame-origin` once with a valid CSP3 `http(s)://host[:port]` origin (rejecting wildcards, paths, IPv6 brackets, leading-zero ports, or duplicate flags with `exit 2`) sets `frame-ancestors 'self' <ORIGIN>` on both `200` and `304` responses.
- **Code-size discipline (`src/server.c`):** Consolidated 6 duplicated inline reactor epilogues (`reactor_finish_inline`), shared `WWW_CSP_BASE`, shared `.counts`/`.png` post-render response tail (`finish_tile_resp`), and shared tile error mapping (`set_tile_counts_error`), holding `manylinux_2_28-x86_64` to **`+4,096 B`** (`<= +6,144 B` step cap).

## Files changed

| File | Change | Why |
|---|---|---|
| `src/countswire.h`, `src/countswire.c` | added | Frozen `GPSCNT1` wire encoder & strict fail-closed decoder (`decode` dead-stripped from `gpstiles`) |
| `src/gpt2.h`, `src/gpt2.c` | changed | Export `gpt2_encode_leb128()` for shared canonical pyramid/counts token encoding |
| `src/area.h`, `src/area.c` | changed | Export `area_v1_tile_counts()` for v1 `.gpt` `.counts` support without breaking standalone `area.o` link |
| `src/server.h`, `src/server.c`, `src/main.c` | changed | `.counts` route, `ROUTE_TILEJSON`, `--allow-frame-origin`, `valid_port_str()`, `X-Forwarded-Proto` proxy gating, TileJSON health/center fixes, reactor deduplication |
| `docs/FORMAT.md`, `tools/format_ref.py`, `tools/gen_golden_format.py` | changed | Added §5 `GPSCNT1` spec, Python 3.9+ strict zip-bomb-safe `decode_counts()`, and 16 golden `.counts` vectors (`57` total) |
| `tests/golden/format/*` | added/changed | Committed `counts_c1..c6`, `counts_n1..n10`, and updated `manifest.json` (`57` cases) |
| `tests/unit/test_countswire.c`, `test_format_golden.c`, `suites.h`, `main.c` | added/changed | Round-trip, 64/65-byte codec boundary, full negative decode suite, routing/ETag/Host-port/downgrade-MIME/CSP checks, 57-vector C golden suite |
| `tests/fuzz/fuzz_counts.c`, `fuzz_http.c`, `fuzz_targets.h`, `replay.c`, `tools/fuzz.sh`, `Makefile`, `tests/fuzz/corpus/*` | added/changed | libFuzzer target 6 (`counts`) with codec=1 inflate/mutate/recompress custom mutator, `fuzz.sh` soak plan inclusion, `tdrive` HTTP seeds + `tile_fmt`/`host` comparison |
| `tests/fault/test_fault.c` | changed | Added `sweep_counts_wire` (`ENOMEM` fault injection on encode + decode) |
| `tests/e2e/test_v24.py`, `tests/validate/step-33.sh`, `.github/workflows/linux.yml` | added/changed | Full E2E matrix (v1/v2/timed/int64/split/cache/ctime/corrupt/mutate/TileJSON/HTTPS/0.0.0.0/CSP), shallow-CI-safe Step 33 validation, CI x86_64 `442,960 B` size gate |
| `README.md`, `docs/SIZE-LEDGER.md` | changed | Updated `server_run()` anchor (`src/server.c#L4449`) and recorded Step 33 stripped binary sizes |

## Review (Codex `gpt-6.3-astra`, Claude `fable-5.2` & Gemini Helium XHigh, 2 Rounds)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Codex HIGH #1 | `step-33.sh` called `step-19.sh` requiring commit `2a15d22` (breaks shallow `depth=1` CI) | Replaced with direct standalone `area.o` compile+link+run check inside `step-33.sh` |
| R1 Codex HIGH #2 + Fable HIGH #1 | Out-of-domain `t0`/`t1` returned `500` on `.counts` GET vs `304` on `*` | Allowed full signed `int64_t` `t0 <= t1` uniformly across `FORMAT.md`, `countswire.c`, `format_ref.py`, and `server.c`; added `INT64_MIN`/`INT64_MAX` unit & E2E tests |
| R1 Codex MED #3 | Single-point TileJSON `center` fell outside `bounds` (TileJSON §3.6) | Clamped `cx`/`cy` to `[min_x, max_x]` / `[min_y, max_y]` in `add_tilejson()` + E2E check on 1-pt v1 & v2 |
| R1 Codex MED #4 + Fable MED #4 | `format_ref.py:decode_counts` called unbounded `dobj.flush()` (zip-bombable) | Removed `flush()`; fail closed on `unconsumed_tail`, `len > raw_len`, `not eof`, `unused_data` |
| R1 Codex MED #5 + Fable MED #3 | `compressBound()` check caused C/Python divergence across zlib builds | Standardized uniform `COUNTSWIRE_MAX_BODY = 1,048,576` (`1 MiB`) in `FORMAT.md`, `countswire.c`, `format_ref.py` + `Z_SYNC_FLUSH` test |
| R1 Codex MED #6 + Fable MED #2 | Port `99999` accepted in `Host`; `--host 0.0.0.0` published `0.0.0.0`; hard-coded `http://` behind TLS proxy | Added `valid_port_str()` (`1..65535`, no leading zeros), mapped `0.0.0.0` → `127.0.0.1` for `default_host`, honored `X-Forwarded-Proto: https` when `Host` matches `--allow-host` |
| R1 Codex MED #7 + Fable LOW #9 | CSP3 rejects IPv6 `[...]` literals; leading-zero ports & duplicate `--allow-frame-origin` accepted | Restricted `server_valid_frame_origin()` to CSP3 host-source (`valid_port_str()`) and rejected duplicate flag with `exit 2` |
| R1 Codex MED #8 + Fable LOW #7 | `ctime_changed` delta not asserted; corrupt test bumped `mtime`; `.counts` downgrade MIME untested | Asserted exact `ctime_changed` `+1` delta; restored nanosecond `mtime` on superblock bitflip (`corrupt==1 && mutated==0`); tested mutation separately; added `server_tile_downgrade_headers_ct()` unit test |
| R1 Codex MED #9 + LOW #10–13 + Fable MED #5–6, LOW #8, #10 | CI x86_64 cap, golden metadata/Morton asserts, HTTP fuzz seeds/comparison, `fuzz.sh` soak plan, `step-33.sh` running C suites & high-zoom splits, `fuzz_counts` zlib mutator, negative decoder tests, TileJSON health check | All fixed and verified |
| R2 Codex + Helium HIGH #1 | `edit_file` replaced `--max-bytes 524288` on `.github/workflows/linux.yml:202` (`check` job lacked `matrix.max_bytes`) | Restored `--max-bytes 524288` on line 202 while keeping `442960` / `524288` in `manylinux-size-gate` |
| R2 Codex + Helium LOW #1–5 | `inflate()` `Z_MEM_ERROR` → `-2`, tighter `X-Forwarded-Proto` matching `--allow-host` host, `fuzz_counts` raw cap `COUNTSWIRE_MAX_RAW`, comment nits | All fixed and verified |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Swap `px`/`py` Morton index in `src/countswire.c:counts_wire_encode()` | `unit` (`countswire_roundtrip_threshold_and_bounds` & `golden_counts_vectors_match_format_spec`: `104 passed 2 failed`) |
| Disable deterministic `codec != want_codec` check in `src/countswire.c` | `unit` (`golden_counts_vectors_match_format_spec` on `counts_n10_wrong_codec`: `105 passed 1 failed`) |
| Collapse `'C'` to `'T'` in `src/server.c:server_tile_etag_fmt()` | `unit` (`counts_tilejson_routing_etag_and_frame_origin`: `104 passed 2 failed`) |
| Disable `cx`/`cy` bounds clamping in `src/server.c:add_tilejson()` | `test_v24.py` (`test_tilejson_schema_host_etag_304_and_errors`: `('one1', [-74.0, 40.7, -74.0, 40.7], [-74.00116, 40.7, 16])`) |

The code was restored exactly afterwards: yes (real working tree untouched).

## Verification Output
- `make check`: `unit 106 passed 0 failed` · `fuzz-replay 362 inputs across 6 targets passed (gpt2_verified=14 wm_open=38 http_ok=20 counts_ok=6)` · `fault-inject 1407 sweeps (1553 faults injected)` · `e2e 224 passed 0 failed` · `ALL PASSED (build)`
- `make sanitize`: `ALL PASSED (build/san)`
- `make tsan`: `ALL PASSED (build/tsan)`
- `bash tools/fuzz.sh smoke 5`: all 6 libFuzzer targets passed (`counts`: `288,063` execs, `48,010 exec/s`, `0` crashes/hangs/mismatches)
- `tests/validate/step-19.sh`, `step-30.sh`, `step-31.sh`, `step-32.sh`: all PASSED
- `tests/validate/step-33.sh`: `STEP 33 VALIDATION PASSED` (`57/57` golden vectors in C + Python 3 + `/usr/bin/python3` 3.9.6, `counts_wire_decode` dead-stripped `0 B`, `2,000`-tile `.counts` oracle `z=0..18` 100% cell-exact + 20 multi-zoom timed splits + inline-304 `p50=0.056 ms`, standalone `area.o` link & `step-30` anchors intact, `manylinux_2_28` arm64 & x86_64 size-gates green)

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`440,912 B`** (`+4,096 B` delta vs Step 32, `<= +6,144 B` cap, `+83,376 B` headroom)
- `manylinux_2_28-aarch64`: **`461,392 B`** (`+62,896 B` headroom, `ceiling_gap=62,896 B`, `next_64k_step_gap=64,584 B`, 2 `LOAD`s `Align=0x10000`)
- `macos-arm64`: **`447,672 B`** (`+76,616 B` headroom)

## Not verified
- Live GitHub Actions CI run for Step 33 (runs automatically on push).

## Next
- Step 34: `pip install gpstiles` Python wheel (`python/`, DuckDB/GeoParquet/PyArrow/NumPy/Jupyter bridge) + MapLibre & deck.gl `examples/` (`0 B` in C binary).

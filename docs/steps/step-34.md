# Step 34: `pip install gpstiles` Python Wheel, DuckDB/GeoParquet/PyArrow Bridge & MapLibre / deck.gl Examples

## Summary

| | |
|---|---|
| **Built** | Platform-tagged `gpstiles` Python package & wheel (`python/`: `pyproject.toml`, `hatch_build.py`, `LICENSE`, `LEAFLET-LICENSE`, `README.md`, `src/gpstiles/{__init__,__main__,_version,_binary,_counts,_ingest,_server}.py`, `tests/test_gpstiles.py`), zero-dependency browser `GPSCNT1` decoder + MapLibre GL JS 4.7.1 & deck.gl 9.0.34 examples (`examples/{gpstiles-counts.js,maplibre.html,deckgl.html}`), `.github/workflows/wheels.yml` (3 platform wheels + 4 Linux distro matrix + TestPyPI/PyPI OIDC publishing + SLSA provenance), `docs/VERIFY.md`, `SECURITY.md`, `tests/validate/step-34.sh`, plus `tests/unit/test_countswire.c` ARM64 `.rodata` over-read fix (`0 B` in C binary) |
| **Status** | approved (user-approved Master Plan `v2.4.0` execution) |
| **Blocked on** | nothing |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high) & Gemini Helium XHigh read-only reviewers (2 rounds) |

## Design
- **Zero-byte C growth (`git diff src/ www/` empty):** The Python wheel bundles the exact stripped release binary (`gpstiles/_bin/gpstiles`, `0755`, SHA-256 identical to the release tarball) via Hatchling's `python/hatch_build.py`, which verifies Mach-O/ELF magic + CPU architecture + `<= 524,288 B` ceiling, refuses unsupported sdist builds, and bundles both MIT `LICENSE` and Leaflet BSD-2-Clause `LEAFLET-LICENSE`.
- **Bounded-memory Python/Arrow/GeoParquet/DuckDB ingestion (`python/src/gpstiles/_ingest.py`):**
  - Streams `<= 1,000,000`-row batches over `/dev/stdin` directly into `gpstiles import --raw 16|24` (0 B C changes) and `gpstiles build`, publishing explicit outputs atomically (`os.replace()` for `overwrite=True`, kernel-atomic `os.link()` for `overwrite=False` preventing TOCTOU races and dangling-symlink bypasses).
  - Handles NumPy (`float`/`int`/masked arrays, `datetime64` any unit/step/endianness with `NaT` restoration before integer floor division, signed `int64` overflow & coarse `Y`/`M` wraparound guards, explicit `timedelta64` rejection), PyArrow (all timestamp units + tz, `pa.null()`, chunked arrays, pre-1970 sub-second floor division, Arrow `ExtensionType` unwrapping, strict unambiguous column resolution even on 0-row tables & tables wrapped in iterables), GeoParquet WKB/EWKB Point + GeoArrow `{x, y}` structs (strict type whitelist, exact byte length, SRID `0`/`4326`, GeoParquet `primary_column` discovery, per-fragment CRS validation rejecting explicit `crs: null`, `EPSG:3857`, `EPSG:43260`, and `PROJCRS` WKT across multi-file globs), and DuckDB queries/relations (`to_arrow_reader()`).
  - Enforces exact stream accounting (`rows_sent == stats.rows == imported + skipped_*`) and rejects `BrokenPipeError`/mid-stream truncation atomically with zero partial output file left behind.
- **Managed local server & Jupyter embedding (`python/src/gpstiles/_server.py`):**
  - Bounded `start_timeout` (`select()`), continuous daemon `stderr` ring drain, no unsafe multithreaded `preexec_fn` (on Linux, `posix_spawn`s a tiny single-threaded `-I -B` execv trampoline that arms `PR_SET_PDEATHSIG=SIGTERM`, verifies `ppid`, and `execv()`s `gpstiles` in place so abrupt `SIGKILL` of Python kills `gpstiles` immediately with zero resident wrapper process).
  - Typed HTTP client (`datasets`, `dataset`, `tilejson`, `count`, `histogram`, `counts_tile`, `export_csv`), Jupyter `Dataset.show()` with opt-in `--allow-frame-origin` CSP embedding, `_SHOW_RETENTION` lifecycle guard (keeping one-liner `gt.from_numpy(...).show()` alive until `close()` or exit), and HTML-escaped `_HtmlFrame` fallback (`http(s)://` check + `referrerpolicy="no-referrer"`).
- **Exact `GPSCNT1` Python & browser JS decoders (`_counts.py`, `examples/gpstiles-counts.js`):** Match `docs/FORMAT.md` §5 and all 16 golden `.counts` vectors (`C1–C6`, `N1–N10`) byte-for-byte with zip-bomb caps and `BigInt`/`uint64` exact counts.
- **MapLibre GL JS 4.7.1 & deck.gl 9.0.34 examples (`examples/maplibre.html`, `examples/deckgl.html`):** Pinned SHA-384 SRI hashes, validated `http(s)://` API/TileJSON template URLs, bounded LRU `CountsTileCache` (`256` tiles, in-flight dedup, no duplicate grid maps), instant client-side palette recolor (`heat`/`ice`/`viridis`, **0 extra HTTP fetches**), exact zoom-aligned hover counts (**0 HTTP calls**), and lazy 2-dataset category share composition (`cargo` vs `tanker`).
- **CI & Trust Docs:** `.github/workflows/wheels.yml` (all actions SHA-pinned, `manylinux_2_28` images digest-pinned, `shell: bash`, 4-distro install matrix, fail-on-skip pytest, TestPyPI/PyPI OIDC split environments with strict PEP 440 tag regex + SLSA attestation), `docs/VERIFY.md`, and `SECURITY.md`.
- **ARM64 CI test fix (`tests/unit/test_countswire.c:199,204`):** Passed `NULL` instead of 3-byte `empty_tok` to `make_custom_wire()` when `raw_len` is `655361`/`65`, eliminating the Linux ARM64 `.rodata` over-read segfault in Step 33 CI (`run 50861415762`, job `156983965471`).

## Files changed

| File | Change | Why |
|---|---|---|
| `tests/unit/test_countswire.c` | changed | Pass `NULL` for synthetic oversized `raw_len` cases (`199`, `204`), fixing Linux ARM64 CI segfault (`0 B` binary impact) |
| `python/pyproject.toml`, `python/LICENSE`, `python/LEAFLET-LICENSE`, `python/README.md`, `python/hatch_build.py` | added | Hatchling platform-tagged wheel packaging (`py3-none-{macosx_13_0_arm64,manylinux_2_28_x86_64,manylinux_2_28_aarch64}`), binary magic/arch/512 KiB gate, MIT + Leaflet BSD notices |
| `python/src/gpstiles/{__init__,__main__,_version,_binary,_counts,_ingest,_server}.py` | added | Python API, CLI wrapper, strict `GPSCNT1` NumPy decoder, bounded-memory NumPy/PyArrow/GeoParquet/DuckDB ingestion, managed server + Jupyter `show()` |
| `python/tests/test_gpstiles.py` | added | 9 pytest suites: 16 golden `.counts`, 1M NumPy + edge cases, PyArrow vs CSV byte-identical parity, GeoParquet WKB/CRS, 5M-row DuckDB × 50 timed boxes + histograms, mid-stream truncation, multi-dataset `serve`/`show()`, and full R1 + R2 regression coverage |
| `examples/{gpstiles-counts.js,maplibre.html,deckgl.html}` | added | Zero-dep JS `GPSCNT1` decoder + LRU tile cache + SRI-pinned MapLibre GL JS 4.7.1 & deck.gl 9.0.34 live examples |
| `.github/workflows/wheels.yml` | added | Multi-arch wheel builds, 4-distro Linux test matrix, SLSA attestation & TestPyPI/PyPI OIDC publishing |
| `docs/VERIFY.md`, `SECURITY.md` | added | 3-command independent verification guide and security policy / vulnerability reporting |
| `tests/validate/step-34.sh` | added | Automated native + Docker `manylinux_2_28` (`aarch64` & `x86_64`) wheel build/verify, 0-skip pytest, Linux `PR_SET_PDEATHSIG` check, and headless Chrome offline + live CDN MapLibre/deck.gl + 16 JS golden + zip-bomb check |

## Review (Codex `gpt-6.3-astra` & Gemini Helium XHigh, 2 Rounds)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Codex + Helium HIGHs (6) | Missing/duplicate Arrow columns read `column(-1)`; `hatch_build.py` fallback picked debug `build/gpstiles` & omitted `LICENSE`; `wheels.yml` dead `paths:` + tag regex + relative `BIN` + unpinned Actions + unsafe `preexec_fn` + `BrokenPipeError` + WKB type/len/SRID/CRS bypasses + `NaT`/endian/overflow + XSS in `_HtmlFrame` + missing SRI hashes + `hoverCount` zoom | Fixed every R1 HIGH, MEDIUM, and LOW finding across `python/`, `examples/`, `wheels.yml`, `VERIFY.md`, `SECURITY.md`, and `step-34.sh` |
| R2 Codex HIGH #1 | `wheels.yml:191` used `set -euo pipefail` under container default `/bin/sh` (`dash` exit 2 on Debian 12) | Added `shell: bash` to both Linux container jobs in `.github/workflows/wheels.yml` |
| R2 Codex HIGH #2 | `overwrite=False` checked existence before build (TOCTOU race between overlapping builds) | Staged explicit outputs in `out_path.parent` and published via kernel-atomic `os.link()` (`overwrite=False`) / `os.replace()` (`overwrite=True`) in both `_stream_import_and_build()` and `build()` |
| R2 Helium MED #1 | `_stream_import_and_build` closed `proc.stderr` before `proc.terminate()`, blocking on `err_thread`'s `BufferedReader` lock | Reordered exception cleanup to `stdin.close()` → `terminate()` → `wait()`/`kill()` → `err_thread.join()` → close `stdout`/`stderr` |
| R2 Helium MED #2 + Codex MED #1 | Mixed-CRS Parquet glob slipped past unified `dataset.schema`; explicit `crs: null`, `"EPSG:43260"`, and `PROJCRS` WKT bypassed CRS check | Validated every fragment's `physical_schema` metadata; rejected explicit `crs: null` per GeoParquet 1.1.0, `PROJCRS`/`PROJCS`, and non-exact CRS strings |
| R2 Helium LOW #3 + Codex MED #2 | Signed int64 `lim_lo` floor wraparound, coarse `datetime64[Y]`/`[M]` mod-`2^64` wraparound to 1970, `timedelta64` accepted as integer seconds | Fixed `lim_lo = -(_INT64_MAX // mult)`, bounded coarse `Y`/`M` before `.astype("datetime64[s]")`, explicitly rejected `timedelta64` |
| R2 Codex MED #3 | Removing `preexec_fn` lost Linux parent-death cleanup on abrupt `SIGKILL` | Added multithread-safe `posix_spawn` single-threaded `-I -B` `prctl(PR_SET_PDEATHSIG, SIGTERM)` + `ppid` check + `os.execv()` trampoline on Linux, verified with `SIGKILL` inside both `manylinux_2_28` Docker containers |
| R2 Codex MED #4 | `gt.from_numpy(...).show()` with IPython `IFrame` dropped dataset/server reference and immediately closed server | Added `_SHOW_RETENTION` + `atexit` cleanup + `_gpstiles_owner` attribute, verified in pytest |
| R2 Codex MED #5–8 + Helium LOW #4–7 | `deckgl.html` hover zoom off-by-1 (`tileSize: 256`); unbounded `loadedKeys` leaking grids; `step-34.sh` offline-only Chrome check & `skipped` flag; missing `LEAFLET-LICENSE` in wheel; `SECURITY.md` Host/fstat wording; `gpstiles-counts.js` `writeErr` & shared `AbortSignal`; empty Arrow table in iterable & 0-len batch mismatch | All fixed and verified (incl. live CDN MapLibre 4.7.1 + deck.gl 9.0.34 WebGL + hover-zoom parity in `step-34.sh`) |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy of `python/src`) | Test that failed |
|---|---|
| Relax WKB exact length check (`len(b) != want_len` → `len(b) < want_len`) in `gpstiles/_ingest.py` | `test_r1_audit_regressions_...` (`imported=1 != 0`, trailing 4-byte garbage WKB accepted) |
| Drop `sec[nat] = _INT64_MIN` restore in `gpstiles/_ingest.py:_numpy_time_to_i64_sec()` | `test_numpy_1m_and_edge_cases_exact_stats_and_count` (`skipped_malformed=2 != 3`, `NaT` turned into year 1677) |
| Drop `html.escape(self.src, quote=True)` in `gpstiles/_server.py:_HtmlFrame._repr_html_()` | `test_r1_audit_regressions_...` (`'onerror="'` found in rendered iframe HTML) |

The code was restored exactly afterwards: yes (real working tree untouched).

## Verification Output
- `git diff --stat src/ www/`: empty (**`0 B` C binary growth**; stripped sizes unchanged from Step 33: `440,912 B` `linux-x86_64`, `461,392 B` `linux-arm64`, `447,672 B` `macos-arm64`).
- `bash tests/validate/step-34.sh`:
  - `wheel gpstiles-2.4.0.dev0-py3-none-macosx_13_0_arm64.whl: mode=0o755, MIT+Leaflet licenses included, sha256=28e90547560b00f1... == release tarball`
  - `python/tests`: **`9 passed in 2.52s`** (0 skips: 16 golden `.counts` + 1M NumPy + PyArrow vs CSV + GeoParquet WKB/CRS + 5M DuckDB × 50 boxes/histograms + truncation + R1/R2 regressions)
  - `headless Chrome`: verified `examples/maplibre.html` & `examples/deckgl.html` (`offline` + live CDN MapLibre 4.7.1 & deck.gl 9.0.34 WebGL + hover-zoom parity + 16 JS golden vectors + zip-bomb rejection, `0` console errors, `0` refetches on recolor, 2-dataset share OK)
  - `manylinux_2_28 (aarch64)` & `manylinux_2_28 (x86_64)` Docker wheels: built, `size-gate.sh` passed, SHA-256 + MIT/Leaflet licenses verified, installed & smoke-tested (`OK test pdeathsig=verified`)
  - **`STEP 34 VALIDATION PASSED`**
- `make check` & `make sanitize`: verified via `pre-commit` hook on commit (all unit/fuzz-replay/fault-inject/E2E suites green).

## Not verified
- Live GitHub Actions `CI` and `Wheels` workflow runs (run automatically on push / tag; external PyPI publication is not triggered until a release tag is explicitly approved and pushed).

## Next
- Step 35: Zero-code monthly-NYC ABBA proof (`bench/nyc_monthly.py`, 4 GiB `swap=0`, binding GO/NO-GO gate for Step 38) + Sans-I/O `ReadBatch` (`src/read_batch.h`, `<= +5,120 B`).

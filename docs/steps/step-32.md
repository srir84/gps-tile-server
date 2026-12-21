# Step 32: Frozen `docs/FORMAT.md`, Golden Conformance Suite & `import --raw 16|24`

## Summary

| | |
|---|---|
| **Built** | Authoritative byte-level specification [`docs/FORMAT.md`](../FORMAT.md) (`.pts`, `.gpt` v1, `.gpt2` v2 with `FOR-64`, sparse Morton pyramid, and `GPSTWM1\0` Wavelet Matrix + `import --raw 16\|24`), independent Python 3.9+ reference decoder [`tools/format_ref.py`](../../tools/format_ref.py), deterministic generator [`tools/gen_golden_format.py`](../../tools/gen_golden_format.py) + 41 committed positive/negative golden conformance vectors (`tests/golden/format/`), C conformance suite `tests/unit/test_format_golden.c`, `gpstiles import --raw 16\|24 [--strict]` (64 KiB output-batched stream + regular-file premature-EOF guard), CI validation wiring, and Step 28 software-Chrome CI flake fixes |
| **Status** | approved (user-approved Master Plan `v2.4.0` execution) |
| **Blocked on** | nothing |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high) + Claude CLI (`fable-5.2`) read-only reviewers (2 rounds) |

## Design
- **Frozen `docs/FORMAT.md` (single source of truth):** Consolidates `.pts` (untimed `8*N` & timed `GPSTPTT\0` `36 + 16*N`, including mod-8/stream auto-detection), `.gpt` (v1), and `.gpt2` (v2, `FOR-64`, zoom-descending contiguous sparse pyramid, `GPSTWM1\0` Wavelet Matrix including minimal `wm_bits`, endpoint-presence, and stable-partition level permutation rules), plus exact Web Mercator parenthesization `lat * (PI / 180.0)`. `docs/DESIGN.md` §9.3 now links directly to `docs/FORMAT.md`.
- **Independent Python 3.9+ reference decoder (`tools/format_ref.py`):** Stdlib-only (`python3 -I -B`, zero third-party deps, compatible with macOS `/usr/bin/python3` 3.9.6). Fail-closed CLI and auto-dispatcher; verifies every header CRC, exact `bounds`/`max_pixel_count[0..24]`/`view_box` stats, canonical `FOR-64` bit widths & trailing pad bits, zoom-descending pyramid blob contiguity + full per-pixel/completeness parity against decoded superblocks, and `O(wm_bits)` WM bucket-domain & endpoint-presence invariants.
- **41 Golden Conformance Vectors (`tests/golden/format/` + `tools/gen_golden_format.py`):** Covers untimed `.pts` (incl. 40-byte magic-prefix collision), timed `.pts` (incl. out-of-range `INT64_MIN` ts), `.gpt` v1, and `.gpt2` v2 (incl. a real 131,072-point 25-tile dense-pyramid `.gpt2`, CRC-repaired FOR-64 trailing-pad & non-minimal `bw`, non-canonical LEB128, adjacent zero-runs, overlapping blobs, missing dense tile, non-minimal `wm_bits`, WM endpoint violation, WM `prefix1` discontinuity, and pre-WM alignment pad). Every negative case asserts its exact failure reason (`error_match` in Python, `vr.section` in C).
- **Binary ingest (`gpstiles import --raw 16|24 [--strict]`):** Little-endian `(f64 lon, f64 lat[, i64 ts])` decoded safely via `memcpy` (zero UB / strict-aliasing issues), keeping C's exact `geo_world_x/y` projection. Uses a 64 KiB output buffer (**5.0× faster** than CSV on 1M timed rows: `0.033s` vs `0.163s`). Strictly rejects duplicate `--raw` or conflicting text/GPX/polyline flags (`exit 2`), counts non-finite floats (`NaN`, `±Inf`), out-of-range timestamps (`INT64_MIN`), and EOF partial tails as `skipped_malformed` (atomic `--strict` refusal with `record` diagnostics), and guards regular files against premature EOF or concurrent size change (`ftello(in) != st_size || st_after != st_size`).
- **Step 28 CI stability fix (`tests/e2e/test_step28.py`):** Fixed two software-Chrome CI races exposed on `ubuntu-24.04` runners (`step 8c` toggling `#time-loop` + waiting for histogram peak load so Play stays active without mid-click `#insight-line` layout shifts; `test_chrome_60fps_...` bounding `history.replaceState` calls by actual elapsed wall time / 200 ms throttle rather than assuming 120 software-Chrome frames finish in <= 2.0 s).

## Files changed

| File | Change | Why |
|---|---|---|
| `docs/FORMAT.md` | added | Frozen byte-level format spec for `.pts`, `.gpt`, `.gpt2`, and `--raw 16\|24` |
| `docs/DESIGN.md` | changed | Link §9.3 directly to `docs/FORMAT.md` as authoritative single source of truth |
| `tools/format_ref.py` | added | Independent stdlib-only Python 3.9+ verifier & golden test runner |
| `tools/gen_golden_format.py` | added | Deterministic generator for all 41 positive/negative golden vectors |
| `tests/golden/format/*` | added | 41 golden conformance binaries + `manifest.json` (`316 KiB` total) |
| `src/import.h`, `src/import.c`, `src/main.c` | changed | `import_raw_record()`, 64 KiB batched `raw_stream()`, `--raw 16\|24` CLI, regular-file premature-EOF guard |
| `tests/unit/test_format_golden.c`, `suites.h`, `main.c` | added/changed | C golden conformance suite checking all 41 vectors via `build_add_mode`, `tilefile_verify_buf`, `gpt2_read_code`, `wm_access` |
| `tests/unit/test_import.c` | changed | Raw classification, `>1 MiB` carry, partial tail, empty/`< rec`, `--raw 16` stream, multi-file carry isolation |
| `tests/fuzz/fuzz_import.c` + 3 seeds | changed/added | Exact-size `malloc(16\|24)` ASan over-read checks + byte-exact streamed raw oracle |
| `tests/fault/test_fault.c` | changed | `--raw 16` & `--raw 24` sweeps across `ENOMEM`, `ENOSPC`, `EIO`, `SHORT`, `EINTR` with count/byte verification |
| `tests/e2e/test_step28.py` | changed | Fix software-Chrome CI layout/throttle races in step 8c & 60fps scrub test |
| `tests/validate/step-32.sh`, `.github/workflows/linux.yml` | added/changed | Automated Step 32 validation & CI wiring |
| `docs/SIZE-LEDGER.md` | changed | Recorded Step 32 stripped sizes across all 3 platforms |

## Review (Codex `gpt-6.3-astra` high & Claude `fable-5.2`, 2 Rounds)

| Round / Reviewer | Finding | Resolution |
|---|---|---|
| R1 Codex HIGH | Premature EOF on regular file (`pread:1:eof` / `pread:2:eof`) silently overwrote destination | Fixed in `src/main.c:import_files()` (`fstat` + `ftello(in) != ist.st_size` + post-`fstat` check) + regression proof in `step-32.sh` via `gpstiles-fi` |
| R1 Fable HIGH + Codex MED | `FORMAT.md` & `format_ref.py` missed minimal `wm_bits`, bucket-domain & endpoint-presence WM rules | Documented in `FORMAT.md`, enforced via O(`wm_bits`) `rank1` check in `format_ref.py`, added `gpt2_bad_wm_bits` & `gpt2_bad_wm_endpoint` vectors |
| R1 Codex + Fable MED | `format_ref.py` pyramid validation, exact header stats, fail-closed CLI auto-detect, Python 3.9 `bit_count` crash, `.pts` magic disambiguation | All fixed in `tools/format_ref.py` and verified on both Python 3.12 and macOS `/usr/bin/python3` 3.9.6 |
| R1 Codex MED | `FORMAT.md` projection formula missing `lat * (PI / 180.0)` parentheses; duplicate `--raw 24 --raw 16` silently accepted | Fixed `FORMAT.md` §1 and rejected duplicate `--raw` with exit 2 in `src/main.c` |
| R1 Fable MED | `FORMAT.md` §2.3 `--raw` vs CSV `±Inf` classification wording | Documented exact `--raw` IEEE-754 non-finite rule in `FORMAT.md` §2.3 |
| R1 Codex + Fable MED | Thin golden coverage (no pyramid/untimed `.pts`/exact `error_match`), `test_format_golden.c` didn't verify decoded values or production `build_add_mode` | Committed `tools/gen_golden_format.py`, expanded to 41 CRC-repaired vectors with exact `error_match` & `vr.section`, upgraded `test_format_golden.c` to use `build_add_mode` + check exact codes & WM buckets |
| R1 Codex + Fable LOW | `fuzz_import.c` exact-size raw buffer, `test_fault.c` `SHORT`/`EINTR`/`--raw 16`, `test_import.c` empty/short/carry isolation, multi-file `--strict` `record` label, `FORMAT.md` bounds/WM permutation algorithm, 3-run median throughput | All fixed and verified |
| R2 Fable (0 HIGH, 0 MED, 2 LOW) | `decode_pts` mod-8 file-length dispatch + explicit size-change error text in `src/main.c` | Both fixed immediately |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Remove `!isfinite(lon) \|\| !isfinite(lat)` guard in `src/import.c` | `unit` (`raw_binary_records_classify_and_stream_identically_to_csv`: `import_raw_record(rec, 16u, ...) == IMPORT_MALFORMED`) |
| Disable trailing partial-record accounting (`if (0 && carry > 0u)`) in `src/import.c` | `unit` (`raw_binary_records_classify_and_stream_identically_to_csv`: `101 passed 1 failed`) |
| Disable non-zero FOR-64 trailing pad bit rejection in `src/for64.c` | `unit` (`test_for64` AND `test_format_golden`: `vst != VERIFY_OK`, `100 passed 2 failed`) |
| Disable regular-file premature-EOF guard in `src/main.c` | `step-32.sh` (`gpstiles-fi import --raw 16 --strict` under `GPSTILES_FAULT=pread:1:eof` exited `0` instead of `1`) |

The code was restored exactly afterwards: yes (real working tree untouched).

## Verification Output
- `make check`: `unit 102 passed 0 failed` · `fuzz-replay 344 inputs across 5 targets passed` · `fault-inject 1398 sweeps (1547 faults injected)` · `e2e 220 passed 0 failed` · `ALL PASSED (build)`
- `make sanitize`: `ALL PASSED (build/san)`
- `make tsan`: `ALL PASSED (build/tsan)`
- `tests/validate/step-19.sh`, `STEP30_SKIP_DOCKER=1 tests/validate/step-30.sh`, `STEP31_SKIP_DOCKER=1 tests/validate/step-31.sh`: all PASSED
- `tests/validate/step-32.sh`: `STEP 32 VALIDATION PASSED` (`41/41` golden vectors on Python 3 & `/usr/bin/python3` 3.9.6, `10,000`-row CSV vs `--raw 16|24` byte-identical, `140k` dense pyramid `.gpt2` verified identically by C & `format_ref.py`, `1,000,000`-row timed import **5.0× faster** (`0.033s` vs `0.163s`), `manylinux_2_28` arm64 & x86_64 size-gates green)

## Measured Sizes (`docs/SIZE-LEDGER.md`)
- `manylinux_2_28-x86_64`: **`436,816 B`** (`+87,472 B` / `85.4 KiB` headroom)
- `manylinux_2_28-aarch64`: **`395,856 B`** (`+128,432 B` headroom, `ceiling_gap=72,008 B`, `next_64k_step_gap=6,472 B`, 2 `LOAD`s `Align=0x10000`)
- `macos-arm64`: **`447,304 B`** (`+76,984 B` headroom)

## Not verified
- Live GitHub Actions CI run for Step 32 + Step 28 Chrome race fix (runs automatically on push).

## Next
- Step 33: Compressed numerical `.counts` tiles (`GPSCNT1` wire format + golden vectors C1–C6/N1–N10) + `/api/datasets/{id}/tilejson.json` + opt-in `--allow-frame-origin` for Jupyter embedding.

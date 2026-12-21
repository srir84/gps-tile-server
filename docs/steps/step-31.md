# Step 31: `manylinux_2_28` baseline, binary-size gate, HTML compression & README accuracy

## Summary

| | |
|---|---|
| **Built** | Digest-pinned `manylinux_2_28` (`GLIBC <= 2.28`, PIE + full RELRO, `DT_RELR`-free) Linux release baseline, `tools/size-gate.sh` (`<= 524,288 B` + AArch64 64 KiB cliff guard), `docs/SIZE-LEDGER.md`, zlib compression of `www/index.html` (`12,155 B -> 3,761 B`) with RELRO-safe root self-check preserving `deploy.sh`, PEP 440 `rcN` support in `tools/release.sh`, CI size-gate jobs, README factual fixes, and `tests/validate/step-31.sh` |
| **Status** | approved (user-approved Master Plan `v2.4.0` execution) |
| **Blocked on** | nothing |
| **Date** | 2026-12-21 |
| **Agent(s)** | Antigravity (orchestrator + builder) · Codex CLI (`gpt-6.3-astra`, high) + Claude CLI (`fable-5.2`) read-only reviewers |

## Design
- **Unified `manylinux_2_28` Linux release baseline:** Digest-pinned `quay.io/pypa/manylinux_2_28_{x86_64,aarch64}` (`GCC 14.2.1`, `glibc 2.28`) produces ONE Linux binary per arch covering Debian 10+, Ubuntu 20.04+, RHEL 8+, and Google Colab. Adds Linux release hardening (`-fPIE -pie -Wl,-z,relro,-z,now`), drops unused C++ `.eh_frame` unwind tables from stripped C11 releases (`-fno-asynchronous-unwind-tables -fno-unwind-tables`), and matches Ubuntu 24.04 ARM64's 2-`LOAD` `0x10000` layout (`-Wl,-z,noseparate-code` on `arm64` only), preventing binutils 2.41's 4-`LOAD` separate-code padding from pushing ARM64 over `512 KiB` (`528,136 B -> 395,856 B`).
- **Fail-closed GLIBC & ABI floor:** `tools/release.sh` enforces `GLIBC <= 2.28` (and rejects `GLIBC_ABI_*` / `DT_RELR`) on all versioned Linux releases (`x.y.z` and PEP 440 `x.y.zrcN`), while keeping `test` builds on Ubuntu 24.04 CI runners working (`<= 2.39` unless `RELEASE_MAX_GLIBC=2.28`).
- **Binary-size CI gate (`tools/size-gate.sh` + `docs/SIZE-LEDGER.md`):** Enforces `<= 524,288 B`, optional `--baseline` / `--max-delta`, and conservative AArch64 64 KiB `LOAD` cliff accounting (`ceiling_gap` clamped to `headroom`, accounting for simultaneous multi-segment jumps, fail-closed when `readelf` is missing or `LC_ALL=C` header parsing fails).
- **Compressed `www/index.html` (`tools/embed.sh`, `src/server.c`):** Compresses `www/index.html` (`12,155 B -> 3,761 B`, `-8,394 B` in `.rodata`) while `server_www_prepare_file()` verifies `src="/app.js"` after inflating `"/"` through a `static const char *const volatile` pointer in `.data.rel.ro`, preserving `tools/deploy.sh:100`'s `has_page()` check on stripped binaries and keeping both compressed and uncompressed (`zsize == 0`) paths unit-tested.
- **README factual fixes:** Corrected Lake Superior shipping closure dates (mid-January to late March), separated the 14-day GIF window from the 1h/1d held-out benchmark without tripping `step-30.sh` first-occurrence guards, clarified NOAA AIS coverage as US waters, and aligned binary size wording to `≤ 512 KiB`.

## Files changed

| File | Change | Why |
|---|---|---|
| `tools/embed.sh` | changed | Compress `www/index.html` with zlib level 9 (`-8,394 B`) |
| `src/server.h`, `src/server.c` | changed | Add `server_www_prepare_file()` with `const volatile` marker in `.data.rel.ro` + root check |
| `tests/unit/test_server.c` | changed | Unit test compressed/uncompressed `www_file`, corrupt zlib, and missing root script rejection |
| `tools/release.sh` | changed | PEP 440 `rcN`, Linux PIE+RELRO+`noseparate-code`(arm64), `GLIBC <= 2.28` + `DT_RELR` check, stripped `has_page` check, default `out_dir` no-clobber fix |
| `tools/size-gate.sh` | added | Binary ceiling, delta, and AArch64 64 KiB ELF cliff gate with `$GITHUB_STEP_SUMMARY` output |
| `docs/SIZE-LEDGER.md` | added | Pinned `manylinux_2_28` digests, measured sizes across all 3 platforms, and Steps 31–38 budgets |
| `.github/workflows/linux.yml` | changed | Add `manylinux-size-gate` jobs (`x86_64` + `aarch64`), `size-gate.sh` on release smoke, and `step-31.sh` |
| `README.md`, `Dockerfile` | changed | Factual AIS/Lake Superior/US waters/size (`≤ 512 KiB`) accuracy fixes |
| `tests/validate/step-31.sh` | added | End-to-end validation for Step 31 across native + `manylinux_2_28` |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `www_prepare_file_handles_compressed_uncompressed_and_root_check` | Inflates real `www_files[]`, synthetic zlib-compressed & `zsize==0` root/CSS fixtures, rejects corrupt zlib and root missing `src="/app.js"` | Broken HTML inflate, broken `od` fallback, memory leaks on corrupt zlib, or lost `has_page` root check |
| `tests/validate/step-31.sh` | Compressed `index.html`, uncompressed fallback unit build, README caption parity + `step-30.sh`, stripped `has_page`, `size-gate.sh` `+1 B` ceiling/delta/missing-`readelf` failures, `2.4.0rc1` positive + negative usage checks, `deploy-test`, and `manylinux_2_28` (`arm64` + `x86_64`) reproducible `2.4.0rc1` + exact `ceiling_gap` boundary | Silent `size-gate` fail-open, `has_page` dead-strip regression, broken `rcN` regex, GLIBC > 2.28 leak, or ARM64 64 KiB cliff overshoot |

## Review (Codex `gpt-6.3-astra` & Claude `fable-5.2`, Round 1)

| Reviewer | Finding (severity, file) | What happened |
|---|---|---|
| Codex + Fable | MEDIUM `tools/size-gate.sh`: 4-LOAD simultaneous growth + tail `.data` growth overstated `ceiling_gap` | Fixed: divided extra 64 KiB steps by `len(loads)-1` and clamped `ceiling_gap = min(..., headroom)` |
| Codex + Fable | MEDIUM `tools/size-gate.sh`: missing `readelf` or non-C locale failed open on ELF | Fixed: `LC_ALL=C` + fail closed when `--min-arm64-gap` is set on uninspected ELF + negative test in `step-31.sh` |
| Codex + Fable | MEDIUM `tools/release.sh`: `objdump -T` missed `GLIBC_ABI_DT_RELR` / `DT_RELR` (needs glibc ≥ 2.36) | Fixed: inspect `readelf -V` (`GLIBC_ABI_*`) and `readelf -d` (`RELR`/`RELRSZ`/`RELRENT`) when ceiling < 2.36 |
| Codex | MEDIUM `tools/release.sh`: `--package-only VER` without `out_dir` rejected its own `$work` archive | Fixed: only run no-clobber check when `dest != work` + regression test in `step-31.sh` |
| Codex | MEDIUM `tests/unit/test_server.c`: asserting `zsize > 0` broke `PYTHON=/nonexistent-py` uncompressed fallback | Fixed: test both paths cleanly via `compress2()` fixture + verify `PYTHON=/nonexistent-py` unit suite in `step-31.sh` |
| Fable | MEDIUM `.github/workflows/linux.yml`: `step-31.sh` not wired into CI; negative runs could pollute `$GITHUB_STEP_SUMMARY` | Fixed: wired `STEP31_SKIP_DOCKER=1 bash tests/validate/step-31.sh` into `linux.yml` and cleared `GITHUB_STEP_SUMMARY` on negative calls |
| Fable + Codex | LOW `src/server.c`, `README.md`, `Dockerfile`, `docs/SIZE-LEDGER.md`, `step-31.sh` (`const volatile` RELRO, `<= 512 KiB`, `89.4 KiB`, stripped `has_page` check in `release.sh`, exact `ceiling_gap` boundary, caption parity) | All fixed and verified |

## Proof the tests catch bugs

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| Weaken `bytes_contain_lit()` in `src/server.c` to always return 1 | `unit` (`www_prepare_file_handles_compressed_uncompressed_and_root_check`: `server_www_prepare_file(&uncomp_bad_root, ...) == -1`) |
| Revert `tools/embed.sh` to skip `.html` compression | `unit` & `step-31.sh` (`www/index.html` compression check) |
| Disable `cand_bytes > max_bytes` check in `tools/size-gate.sh` | `step-31.sh` synthetic `524,289 B` (`+1 B`) negative guard |

The code was restored exactly afterwards: yes (real working tree untouched).

## Measured Results (`docs/SIZE-LEDGER.md`)

- `macos-arm64`: **`447,240 B`** (`+77,048 B` headroom, `has_page` OK)
- `manylinux_2_28-aarch64`: **`395,856 B`** (`+128,432 B` headroom, `GLIBC_2.28`, `ceiling_gap=74,008 B`, `next_64k_step_gap=8,472 B`, 2 `LOAD`s `Align=0x10000`, `2.4.0rc1` reproducible)
- `manylinux_2_28-x86_64`: **`432,720 B`** (`+91,568 B` / `89.4 KiB` headroom, `GLIBC_2.28`, `popcnt` verified, `2.4.0rc1` reproducible)

## Not verified
- Live GitHub Actions `manylinux-size-gate` runner execution (verified locally inside identical digest-pinned Docker images; CI runs automatically on push).

## Next
- Step 32: Frozen `docs/FORMAT.md` (`.pts`/`.gpt`/`.gpt2`) + golden conformance vectors + `tools/format_ref.py` + `gpstiles import --raw 16|24`.

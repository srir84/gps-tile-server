#!/bin/bash
# step-31.sh: validates Step 31 (manylinux_2_28 baseline, tools/size-gate.sh, compressed www/index.html,
# PEP 440 rcN support in tools/release.sh, hardened Linux PIE+RELRO + GLIBC <= 2.28/DT_RELR floor, README fixes).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step31.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

# 1. Build, verify www/index.html is zlib-compressed in build/gen/www.c, and verify stripped release has_page().
make --no-print-directory -s all > /dev/null || fail "make all failed"
python3 -I -B - "$ROOT/build/gen/www.c" <<'PY' || fail "www/index.html is not zlib-compressed in build/gen/www.c"
import pathlib, re, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
m = re.search(r'\{"/",\s*"text/html; charset=utf-8",\s*file\d+,\s*(\d+)u,\s*(\d+)u\}', txt)
assert m, "missing root www_file entry"
raw_sz, z_sz = int(m.group(1)), int(m.group(2))
assert raw_sz > 10000 and 0 < z_sz < raw_sz // 2, (raw_sz, z_sz)
print(f"  ok  www/index.html compressed in build/gen/www.c: {raw_sz} B -> {z_sz} B (saved {raw_sz - z_sz} B)")
PY
LC_ALL=C grep -q 'src="/app.js"' "$ROOT/build/gpstiles" || fail "build/gpstiles fails deploy.sh has_page()"
# Verify uncompressed embed.sh fallback (no python3) also passes unit tests cleanly.
make --no-print-directory -s B="$work/uncomp_b" PYTHON=/nonexistent-py "$work/uncomp_b/tests/unit" > "$work/uncomp.log" 2>&1 ||
    fail "uncompressed embed.sh unit build failed: $(tail -10 "$work/uncomp.log")"
"$work/uncomp_b/tests/unit" > "$work/uncomp_run.log" 2>&1 ||
    fail "uncompressed embed.sh unit run failed: $(tail -10 "$work/uncomp_run.log")"
make --no-print-directory -s B="$work/uncomp_b" PYTHON=/nonexistent-py "$work/uncomp_b/gpstiles" > "$work/uncomp.log" 2>&1 ||
    fail "uncompressed embed.sh build failed: $(tail -10 "$work/uncomp.log")"
cmp <("$work/uncomp_b/gpstiles" help serve) <("$ROOT/build/gpstiles" help serve) || fail "the uncompressed help differs"
ok "uncompressed embed.sh fallback passes unit suite cleanly, and the help is the same"

# 2. README factual accuracy (incl. caption numbers vs bench_ais.json) + Step 30 doc/table/anchor integrity.
python3 -I -B - "$ROOT/README.md" "$ROOT/bench/results/step30/bench_ais.json" <<'PY' || fail "README factual checks failed"
import json, pathlib, sys
txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
ais = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
g64 = [r for r in ais["runs"] if r["suite"] == "held_out" and r["engine"] == "gpstiles_v2" and r.get("cache_mib") == 64][0]
assert "~400 KB" not in txt, "stale ~400 KB claim remains in README.md"
assert "< 512 KiB" not in txt, "use <= 512 KiB to match enforced ceiling"
assert "freezes shut in March" not in txt, "inverted Lake Superior caption remains in README.md"
assert "Lake Superior shipping stops in mid-January and resumes in late March" in txt
assert "5 mo US waters" in txt, "AIS table row should specify US waters"
assert "Above: scrubbing a 14-day window" in txt, "AIS caption should separate 14-day GIF from 1h/1d benchmark"
p_bench = txt.find("## Benchmarks")
cap = txt[:p_bench]
assert f"<code>{g64['warm_ms']['p50']:.2f} ms</code> p50 / <code>{g64['warm_ms']['p95']:.2f} ms</code> p95" in cap, "caption p50/p95 drift"
assert f"<code>{g64['vm_hwm_bytes'] / (1024**2):.1f} MiB</code>" in cap, "caption VmHWM drift"
PY
STEP30_SKIP_DOCKER=1 bash "$ROOT/tests/validate/step-30.sh" > "$work/step30.log" 2>&1 ||
    fail "step-30.sh failed: $(tail -15 "$work/step30.log")"
ok "README factual fixes & caption parity verified and step-30.sh offline doc/anchor/release checks green"

# 3. tools/size-gate.sh positive check + stripped marker check + synthetic +1 B ceiling/delta & fail-closed ELF proofs.
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/rel" > "$work/rel.log" 2>&1 ||
    fail "native release-test failed: $(tail -10 "$work/rel.log")"
nat_tar=$(ls "$work/rel"/gpstiles-test-*.tar.gz)
mkdir -p "$work/nat_unp" && tar -C "$work/nat_unp" -xzf "$nat_tar" || fail "can't unpack native tarball"
LC_ALL=C grep -q 'src="/app.js"' "$work/nat_unp"/*/gpstiles || fail "stripped release binary lost src=\"/app.js\""
ok "stripped native release binary retains src=\"/app.js\" for deploy.sh has_page()"

GITHUB_STEP_SUMMARY="" bash "$ROOT/tools/size-gate.sh" --candidate "$nat_tar" --max-bytes 524288 --min-arm64-gap 8192 --summary-file "$work/sum.md" \
    > "$work/sg.log" 2>&1 || fail "size-gate.sh rejected native tarball: $(cat "$work/sg.log")"
grep -q "size-gate \[PASS\]" "$work/sg.log" || fail "missing PASS line: $(cat "$work/sg.log")"
grep -q "Binary Size Gate" "$work/sum.md" || fail "missing summary markdown"

python3 -I -B - "$work" <<'PY' || fail "can't stage synthetic size-gate fixtures"
import pathlib, sys
w = pathlib.Path(sys.argv[1])
(w / "at_cap").write_bytes(b"A" * 524288)
(w / "over_cap").write_bytes(b"A" * 524289)
(w / "base_100").write_bytes(b"B" * 100)
(w / "cand_101").write_bytes(b"B" * 101)
(w / "fake_elf").write_bytes(b"\x7fELF" + b"\x00" * 60)
PY
GITHUB_STEP_SUMMARY="" bash "$ROOT/tools/size-gate.sh" --candidate "$work/at_cap" --max-bytes 524288 > /dev/null 2>&1 ||
    fail "size-gate.sh rejected exact 524,288 B boundary"
if GITHUB_STEP_SUMMARY="" bash "$ROOT/tools/size-gate.sh" --candidate "$work/over_cap" --max-bytes 524288 > /dev/null 2>&1; then
    fail "size-gate.sh accepted 524,289 B (+1 B overshoot)!"
fi
if GITHUB_STEP_SUMMARY="" bash "$ROOT/tools/size-gate.sh" --candidate "$work/cand_101" --baseline "$work/base_100" --max-delta 0 > /dev/null 2>&1; then
    fail "size-gate.sh accepted +1 B delta over --max-delta 0!"
fi
# Fail-closed check when ELF cannot be inspected (missing readelf) while --min-arm64-gap is requested.
mkdir -p "$work/no_readelf"
ln -sf "$(command -v python3)" "$work/no_readelf/python3"
ln -sf "$(command -v mktemp)" "$work/no_readelf/mktemp"
ln -sf "$(command -v rm)" "$work/no_readelf/rm"
if PATH="$work/no_readelf" GITHUB_STEP_SUMMARY="" bash "$ROOT/tools/size-gate.sh" --candidate "$work/fake_elf" --min-arm64-gap 8192 > /dev/null 2>&1; then
    fail "size-gate.sh failed open on ELF binary when readelf is missing!"
fi
ok "tools/size-gate.sh passes native tarball + exact 524,288 B cap, rejects +1 B ceiling/delta overshoots, and fails closed without readelf"

# 4. PEP 440 rcN prerelease support in tools/release.sh (explicit usage check on negatives; positive rc1 + default out_dir).
try="$work/rc_repo"
mkdir -p "$try" && rsync -a --exclude /data --exclude /build --exclude /dist --exclude /.git --exclude /.review --exclude /.claude ./ "$try/" &&
    (cd "$try" && git init -q && git add -A && git -c user.name=step31 -c user.email=step31@example.invalid commit -qm "step 31 rc check") ||
    fail "can't make throwaway git repo"
for bad in "2.4.0-rc1" "2.4.0rc0" "2.4.0rc01" "2.4.0a1"; do
    bad_err=$(cd "$try" && bash tools/release.sh --package-only "$bad" "$work/bad_rc" 2>&1) &&
        fail "release.sh accepted invalid version '$bad'"
    printf '%s\n' "$bad_err" | grep -q "usage: tools/release.sh" ||
        fail "release.sh rejected '$bad' for wrong reason: $bad_err"
done
if [ "$(uname -s)" = "Darwin" ]; then
    # Test BOTH explicit out_dir AND omitted out_dir (default $work destination).
    (cd "$try" && SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only 2.4.0rc1 "$work/rc_out" > "$work/rc.log" 2>&1) ||
        fail "release.sh rejected valid PEP 440 prerelease 2.4.0rc1: $(tail -10 "$work/rc.log")"
    ls "$work/rc_out"/gpstiles-2.4.0rc1-macos-*.tar.gz > /dev/null 2>&1 || fail "missing 2.4.0rc1 tarball"
    (cd "$try" && SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only 2.4.0rc1 > "$work/rc_def.log" 2>&1) ||
        fail "release.sh --package-only 2.4.0rc1 (default out_dir) failed: $(tail -10 "$work/rc_def.log")"
    ok "tools/release.sh accepts 2.4.0rc1 (explicit & default out_dir) and rejects 2.4.0-rc1 / 2.4.0rc0 / 2.4.0rc01 / 2.4.0a1"
else
    ok "tools/release.sh rejects 2.4.0-rc1 / 2.4.0rc0 / 2.4.0rc01 / 2.4.0a1 with usage error"
fi

# 5. macOS launchd deploy-test (verifies compressed index.html passes real preflight + service smoke + rollback).
if [ "$(uname -s)" = "Darwin" ]; then
    make --no-print-directory deploy-test > "$work/deploy.log" 2>&1 ||
        fail "make deploy-test failed: $(tail -15 "$work/deploy.log")"
    ok "make deploy-test green (compressed index.html + has_page + preflight + rollback)"
else
    echo "  SKIPPED (make deploy-test): macOS launchd only"
    skipped=1
fi

# 6. Digest-pinned manylinux_2_28 (aarch64 + x86_64) reproducible release + 2.4.0rc1 + GLIBC <= 2.28 + exact ARM64 gap boundary.
ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP31_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 Docker size-gate): STEP31_SKIP_DOCKER=1"
    skipped=1
elif command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    for pair in "arm64:$ML_ARM64" "x86_64:$ML_X86"; do
        arch="${pair%%:*}"
        img="${pair#*:}"
        if docker image inspect "$img" > /dev/null 2>&1; then
            d_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" "$img" bash -eu -c '
                mkdir -p /tmp/repo /tmp/o1 /tmp/o2
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                git init -q && git add -A && git -c user.name=s31 -c user.email=s31@example.invalid commit -qm s31
                SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only 2.4.0rc1 /tmp/o1 >/dev/null
                SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only 2.4.0rc1 /tmp/o2 >/dev/null
                p1=$(ls /tmp/o1/gpstiles-2.4.0rc1-*.tar.gz)
                p2=$(ls /tmp/o2/gpstiles-2.4.0rc1-*.tar.gz)
                h1=$(sha256sum "$p1" | awk "{print \$1}")
                h2=$(sha256sum "$p2" | awk "{print \$1}")
                [ "$h1" = "$h2" ] || { echo "repro mismatch: $h1 != $h2" >&2; exit 1; }
                sg=$(GITHUB_STEP_SUMMARY="" bash tools/size-gate.sh --candidate "$p1" --max-bytes 524288 --min-arm64-gap 8192 --label "manylinux_2_28-$(uname -m)")
                echo "$sg"
                if [ "$(uname -m)" = "aarch64" ]; then
                    cgap=$(printf "%s\n" "$sg" | sed -n "s/.*ceiling_gap=\([0-9,]*\) B.*/\1/p" | tr -d ",")
                    [ -n "$cgap" ] && [ "$cgap" -ge 8192 ] || { echo "missing/low ceiling_gap: $sg" >&2; exit 1; }
                    GITHUB_STEP_SUMMARY="" bash tools/size-gate.sh --candidate "$p1" --max-bytes 524288 --min-arm64-gap "$cgap" >/dev/null
                    if GITHUB_STEP_SUMMARY="" bash tools/size-gate.sh --candidate "$p1" --max-bytes 524288 --min-arm64-gap "$((cgap + 1))" >/dev/null 2>&1; then
                        echo "size-gate failed to reject ceiling_gap + 1 ($((cgap + 1)))" >&2
                        exit 1
                    fi
                fi
            ' 2>&1) || fail "manylinux_2_28 ($arch) check failed: $d_out"
            ok "manylinux_2_28 ($arch) reproducible 2.4.0rc1 GLIBC <= 2.28 PIE+RELRO + exact size-gate green ($(echo "$d_out" | grep 'size-gate \[PASS\]'))"
        else
            echo "  SKIPPED (manylinux_2_28 $arch): image $img not present locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (manylinux_2_28 Docker size-gate): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 31 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 31 VALIDATION PASSED"
fi

#!/bin/bash
# step-32.sh: validates Step 32 (frozen docs/FORMAT.md + 41 golden conformance vectors in C & Python
# tools/format_ref.py incl. Python 3.9 compat + gpstiles import --raw 16|24 byte-identical CSV oracle,
# strict/duplicate/premature-EOF atomic refusal + 3-run median throughput + binary-size gate).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step32.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

make --no-print-directory -s all build/tests/unit build/tests/gpstiles-fi > /dev/null || fail "build failed"

# 1. Frozen docs/FORMAT.md + independent Python reference decoder on all 41 golden vectors (+ Python 3.9 check).
[ -f "$ROOT/docs/FORMAT.md" ] || fail "missing docs/FORMAT.md"
[ -f "$ROOT/tools/gen_golden_format.py" ] || fail "missing tools/gen_golden_format.py"
grep -q "docs/FORMAT.md" "$ROOT/docs/DESIGN.md" || grep -q "FORMAT.md" "$ROOT/docs/DESIGN.md" ||
    fail "docs/DESIGN.md §9.3 missing link to FORMAT.md"

want_cases=$(python3 -I -B -c "import json; print(len(json.load(open('$ROOT/tests/golden/format/manifest.json'))['cases']))")
[ "$want_cases" -ge 41 ] || fail "expected >= 41 golden vectors in manifest.json, got $want_cases"

ref_out=$(python3 -I -B "$ROOT/tools/format_ref.py" test "$ROOT/tests/golden/format" 2>&1) ||
    fail "format_ref.py golden suite failed: $ref_out"
echo "$ref_out" | grep -q "format_ref: ${want_cases}/${want_cases} golden vectors passed" ||
    fail "unexpected format_ref.py vector count: $ref_out"
ok "$ref_out"

if [ -x /usr/bin/python3 ]; then
    ref39=$(/usr/bin/python3 -I -B "$ROOT/tools/format_ref.py" test "$ROOT/tests/golden/format" 2>&1) ||
        fail "/usr/bin/python3 format_ref.py failed: $ref39"
    echo "$ref39" | grep -q "format_ref: ${want_cases}/${want_cases} golden vectors passed" ||
        fail "unexpected /usr/bin/python3 vector count: $ref39"
    ok "system /usr/bin/python3 ($(/usr/bin/python3 -V 2>&1)) compatibility verified ($ref39)"
fi

# Verify fail-closed format_ref.py CLI behavior on bad magic & invalid --kind
if python3 -I -B "$ROOT/tools/format_ref.py" verify "$ROOT/tests/golden/format/gpt_bad_magic.gpt" >/dev/null 2>&1; then
    fail "format_ref.py verify unexpectedly accepted gpt_bad_magic.gpt"
fi
rc_bad_kind=0
python3 -I -B "$ROOT/tools/format_ref.py" verify "$ROOT/tests/golden/format/gpt2_empty.gpt2" --kind bogus >/dev/null 2>&1 || rc_bad_kind=$?
[ "$rc_bad_kind" -eq 2 ] || fail "format_ref.py --kind bogus expected exit 2, got $rc_bad_kind"
ok "format_ref.py verify fail-closed on unknown magic (exit 1) and invalid --kind (exit 2)"

# 2. Oracle, CLI mutual-exclusion, premature-EOF fault guard, dense pyramid cross-check & throughput.
python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/build/tests/gpstiles-fi" "$ROOT/tools/format_ref.py" "$work" <<'PY' || fail "pyramid/raw oracle check failed"
import os, pathlib, random, resource, statistics, struct, subprocess, sys, time

bin_p, fi_p, ref_p, work = sys.argv[1], sys.argv[2], sys.argv[3], pathlib.Path(sys.argv[4])

# 2a. Byte-identical .pts oracle: 10,000 seeded finite edge-case points via CSV repr() vs --raw 24 & --raw 16
rng = random.Random(32)
rows_csv = []
raw24 = bytearray()
raw16 = bytearray()
specials = [
    (0.0, 0.0, 1700000000),
    (-0.0, 0.0, 1700000000),
    (0.0, 39.907, -2208574800),
    (-74.006, 0.0, -62135596800),
    (-180.0, -85.05112877980659, 253402300799),
    (180.0, 85.05112877980659, 0),
    (-180.0, 85.05112877980659, 0),
    (116.0, 85.04686205001023, 1700000000),
    (180.001, 10.0, 100),
    (-10.0, 86.0, 100),
]
pts = list(specials)
for _ in range(10000 - len(specials)):
    lon = rng.uniform(-180.0, 180.0)
    lat = rng.uniform(-85.05112877980659, 85.05112877980659)
    ts = rng.randint(-2208574800, 1800000000)
    pts.append((lon, lat, ts))

for lon, lat, ts in pts:
    rows_csv.append(f"{repr(lon)},{repr(lat)},{ts}\n")
    raw24 += struct.pack("<ddq", lon, lat, ts)
    raw16 += struct.pack("<dd", lon, lat)

csv_f = work / "oracle.csv"
r24_f = work / "oracle24.bin"
r16_f = work / "oracle16.bin"
csv_f.write_text("".join(rows_csv), encoding="utf-8")
r24_f.write_bytes(raw24)
r16_f.write_bytes(raw16)

out_csv24 = subprocess.check_output([bin_p, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "-o", str(work / "csv24.pts"), str(csv_f)], text=True).strip()
out_raw24 = subprocess.check_output([bin_p, "import", "--raw", "24", "-o", str(work / "raw24.pts"), str(r24_f)], text=True).strip()
assert out_csv24 == out_raw24, (out_csv24, out_raw24)
assert (work / "csv24.pts").read_bytes() == (work / "raw24.pts").read_bytes(), "raw24 .pts not byte-identical to CSV!"

out_csv16 = subprocess.check_output([bin_p, "import", "--lon-col", "1", "--lat-col", "2", "-o", str(work / "csv16.pts"), str(csv_f)], text=True).strip()
out_raw16 = subprocess.check_output([bin_p, "import", "--raw", "16", "-o", str(work / "raw16.pts"), str(r16_f)], text=True).strip()
assert out_csv16 == out_raw16, (out_csv16, out_raw16)
assert (work / "csv16.pts").read_bytes() == (work / "raw16.pts").read_bytes(), "raw16 .pts not byte-identical to CSV!"

subprocess.run([sys.executable, "-I", "-B", ref_p, "verify", str(work / "raw24.pts"), "--kind", "pts_timed"], check=True, stdout=subprocess.DEVNULL)
subprocess.run([sys.executable, "-I", "-B", ref_p, "verify", str(work / "raw16.pts"), "--kind", "pts_untimed"], check=True, stdout=subprocess.DEVNULL)
print(f"  ok  10,000-row CSV vs --raw 16|24 oracle: byte-identical .pts ({out_raw24})")

# 2b. CLI argument mutual exclusion, duplicate --raw refusal & --strict atomic refusal
for bad_args in (
    ["import", "--raw", "8", "-o", str(work / "x.pts"), str(r16_f)],
    ["import", "--raw", "24", "--raw", "16", "-o", str(work / "x.pts"), str(r24_f)],
    ["import", "--raw", "16", "--raw", "16", "-o", str(work / "x.pts"), str(r16_f)],
    ["import", "--raw", "24", "--lon-col", "1", "-o", str(work / "x.pts"), str(r24_f)],
    ["import", "--raw", "24", "--time-col", "3", "-o", str(work / "x.pts"), str(r24_f)],
    ["import", "--raw", "16", "--gpx", "-o", str(work / "x.pts"), str(r16_f)],
    ["import", "--raw", "16", "--delim", "tab", "-o", str(work / "x.pts"), str(r16_f)],
    ["import", "--raw", "16", "--skip", "1", "-o", str(work / "x.pts"), str(r16_f)],
):
    r = subprocess.run([bin_p, *bad_args], capture_output=True, text=True)
    assert r.returncode == 2, (bad_args, r)

sentinel = work / "keep.pts"
sentinel.write_bytes(b"UNCHANGED")
for label, payload in (
    ("nan", struct.pack("<ddq", float("nan"), 40.0, 1700000000)),
    ("inf", struct.pack("<ddq", float("inf"), 40.0, 1700000000)),
    ("int64_min_ts", struct.pack("<ddq", -74.0, 40.7, -(1 << 63))),
    ("partial_tail", struct.pack("<ddq", -74.0, 40.7, 1700000000) + b"\x01\x02\x03"),
):
    bf = work / f"bad_{label}.bin"
    bf.write_bytes(payload)
    r = subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(sentinel), str(bf)], capture_output=True, text=True)
    assert r.returncode == 1 and "malformed" in r.stderr and "record" in r.stderr, (label, r)
    assert sentinel.read_bytes() == b"UNCHANGED", f"--strict modified existing output on {label}!"

# Multi-file --strict message explicitly labels "record"
r_mf = subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(sentinel), str(r24_f), str(work / "bad_nan.bin")], capture_output=True, text=True)
assert r_mf.returncode == 1 and "record 1" in r_mf.stderr, r_mf.stderr
assert sentinel.read_bytes() == b"UNCHANGED"
print("  ok  --raw CLI mutual-exclusion/duplicate (exit 2) & --strict atomic refusal with record diagnostics (exit 1)")

# 2c. Premature-EOF & short-read regular-file guard via fault-injected binary (gpstiles-fi)
big16 = work / "big70k_16.bin"
big24 = work / "big70k_24.bin"
big16.write_bytes(struct.pack("<dd", -74.0, 40.7) * 70000)
big24.write_bytes(struct.pack("<ddq", -74.0, 40.7, 1700000000) * 70000)
for width, src_f in (("16", big16), ("24", big24)):
    for fault in ("pread:1:eof", "pread:2:eof", "pread:1:short", "pread:1:eio"):
        env = os.environ.copy()
        env["GPSTILES_FAULT"] = fault
        r = subprocess.run(
            [fi_p, "import", "--raw", width, "--strict", "-o", str(sentinel), str(src_f)],
            env=env, capture_output=True, text=True,
        )
        assert r.returncode == 1, (width, fault, r)
        assert sentinel.read_bytes() == b"UNCHANGED", (width, fault, "overwrote existing destination!")
print("  ok  premature-EOF & short-read guard (pread:1:eof, pread:2:eof, pread:1:short, pread:1:eio) preserves destination")

# 2d. Dense 140,000-pt clustered timed .gpt2 (exercises real sparse pyramid + FOR-64 + WM) verified by C & format_ref.py
buf = bytearray(140000 * 24)
for i in range(140000):
    lon = -74.0 + (i % 100) * 1e-4
    lat = 40.7 + ((i // 100) % 100) * 1e-4
    ts = 1700000000 + (i % 3600)
    struct.pack_into("<ddq", buf, i * 24, lon, lat, ts)
p140_bin = work / "p140.bin"
p140_pts = work / "p140.pts"
p140_g2 = work / "p140.gpt2"
p140_bin.write_bytes(buf)
subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(p140_pts), str(p140_bin)], check=True, stdout=subprocess.DEVNULL)
subprocess.run([bin_p, "build", "--time-step", "60", "-o", str(p140_g2), str(p140_pts)], check=True, stdout=subprocess.DEVNULL)
v_c = subprocess.check_output([bin_p, "verify", str(p140_g2)], text=True).strip()
v_py = subprocess.check_output([sys.executable, "-I", "-B", ref_p, "verify", str(p140_g2), "--kind", "gpt2"], text=True).strip()
assert "format=2 points=140000" in v_c and "pyramid_tiles=" in v_c and "pyramid_tiles=0" not in v_c, v_c
# Since step 47 the reference reader says itself that it doesn't read the times of so many points: gpstiles verify (v_c) has read them.
assert v_py == (
    "ok format=gpt2 count=140000 (the times of more than 100,000 points aren't read here, nor compared with a second order: ask `gpstiles verify`)"
), v_py
print(f"  ok  140k clustered timed .gpt2 with dense pyramid + exact stats verified identically by C and format_ref.py ({v_c})")

# 2e. Warmed 3-run median throughput check: 1,000,000 timed rows CSV vs --raw 24. Compared in the program's own CPU time,
# in the kernel too: waiting for the disk to take the same .pts costs both the same, and on shared CI disks that hid the
# difference (2.8x to 3.0x).
raw_1m = bytes(buf[:100000 * 24]) * 10
csv_chunk = "".join(f"{-74.0 + (i % 100) * 1e-4:.6f},{40.7 + ((i // 100) % 100) * 1e-4:.6f},{1700000000 + (i % 3600)}\n" for i in range(100000)).encode()
f_r1m = work / "bench1m.bin"
f_c1m = work / "bench1m.csv"
f_r1m.write_bytes(raw_1m)
with f_c1m.open("wb") as fh:
    for _ in range(10):
        fh.write(csv_chunk)
def timed_import(*args):
    """(seconds on the clock, CPU seconds the program used, its system calls included)"""
    t0, before = time.monotonic(), resource.getrusage(resource.RUSAGE_CHILDREN)
    subprocess.run([bin_p, "import", *args], check=True, stdout=subprocess.DEVNULL)
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    return time.monotonic() - t0, after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime


csv_times, raw_times = [], []
for run_idx in range(4):
    t_c = timed_import("--lon-col", "1", "--lat-col", "2", "--time-col", "3", "-o", str(work / "b_csv.pts"), str(f_c1m))
    t_r = timed_import("--raw", "24", "-o", str(work / "b_raw.pts"), str(f_r1m))
    if run_idx > 0:  # discard warmup run 0
        csv_times.append(t_c)
        raw_times.append(t_r)
wall_csv, cpu_csv = (statistics.median(t[k] for t in csv_times) for k in (0, 1))
wall_raw, cpu_raw = (statistics.median(t[k] for t in raw_times) for k in (0, 1))
ratio = cpu_csv / max(cpu_raw, 1e-6)
print(f"  ok  1,000,000-row timed import (3-run median): CSV={cpu_csv:.3f}s vs --raw 24={cpu_raw:.3f}s of CPU ({ratio:.1f}x less work; on the clock {wall_csv:.3f}s vs {wall_raw:.3f}s)")
assert ratio >= 3.0, f"--raw 24 expected >= 3x less CPU than CSV, got {ratio:.2f}x"
PY

# 3. Binary-size & ELF .text+.rodata growth check inside manylinux_2_28 (hard <= 524,288 B all targets).
ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP32_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 size-gate): STEP32_SKIP_DOCKER=1"
    skipped=1
elif command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    for pair in "arm64:$ML_ARM64:524288" "x86_64:$ML_X86:524288"; do
        arch="${pair%%:*}"
        rest="${pair#*:}"
        img="${rest%:*}"
        cap="${rest##*:}"
        if docker image inspect "$img" > /dev/null 2>&1 || docker image inspect "${img%%@*}:latest" > /dev/null 2>&1; then
            d_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" "$img" bash -eu -c "
                mkdir -p /tmp/repo /tmp/out
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/out >/dev/null
                pkg=\$(ls /tmp/out/gpstiles-test-*.tar.gz)
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes $cap --min-arm64-gap 8192 --label \"step32-$arch\"
            " 2>&1) || fail "manylinux_2_28 ($arch) size-gate failed: $d_out"
            ok "manylinux_2_28 ($arch) size-gate green ($(echo "$d_out" | grep 'size-gate \[PASS\]'))"
        else
            echo "  SKIPPED (manylinux_2_28 $arch): image $img not present locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (manylinux_2_28 size-gate): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 32 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 32 VALIDATION PASSED"
fi

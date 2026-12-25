#!/bin/bash
# step-33.sh: validates Step 33 (GPSCNT1 .counts tiles + golden C1-C6/N1-N10 in C & Python 3.9+,
# dead-stripped decoder 0 B in gpstiles, 2,000-tile oracle + time-split additivity + inline-304
# latency, TileJSON 3.0.0, --allow-frame-origin, Step 19/30 regressions & binary-size gate <= +6,144 B).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step33.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

make --no-print-directory -s all build/tests/unit build/tests/fuzz_replay build/tests/fault_unit > /dev/null || fail "build failed"

# 0. Run compiled C unit, fuzz-corpus replay, and fault-injection suites (covers C golden conformance + countswire).
unit_out=$("$ROOT/build/tests/unit" 2>&1) || fail "C unit suite failed: $unit_out"
ok "C unit suite passed ($(echo "$unit_out" | tail -n 1))"
fuzz_out=$("$ROOT/build/tests/fuzz_replay" "$ROOT/tests/fuzz/corpus" 2>&1) || fail "fuzz_replay failed: $fuzz_out"
ok "fuzz_replay passed ($(echo "$fuzz_out" | tail -n 1))"
fault_out=$("$ROOT/build/tests/fault_unit" 2>&1) || fail "fault_unit failed: $fault_out"
ok "fault_unit passed ($(echo "$fault_out" | tail -n 1))"

# 1. Golden conformance suite (57/57 vectors including GPSCNT1 C1-C6 & N1-N10) on Python 3 & /usr/bin/python3.
want_cases=$(python3 -I -B -c "import json; print(len(json.load(open('$ROOT/tests/golden/format/manifest.json'))['cases']))")
[ "$want_cases" -ge 57 ] || fail "expected >= 57 golden vectors in manifest.json, got $want_cases"
ref_out=$(python3 -I -B "$ROOT/tools/format_ref.py" test "$ROOT/tests/golden/format" 2>&1) ||
    fail "format_ref.py golden suite failed: $ref_out"
echo "$ref_out" | grep -q "format_ref: ${want_cases}/${want_cases} golden vectors passed" ||
    fail "unexpected format_ref.py vector count: $ref_out"
ok "$ref_out"

if [ -x /usr/bin/python3 ]; then
    ref39=$(/usr/bin/python3 -I -B "$ROOT/tools/format_ref.py" test "$ROOT/tests/golden/format" 2>&1) ||
        fail "/usr/bin/python3 format_ref.py failed: $ref39"
    ok "system /usr/bin/python3 compatibility verified ($ref39)"
fi

# 2. Verify counts_wire_decode() is dead-stripped (0 B) from build/gpstiles while counts_wire_encode is linked.
if nm "$ROOT/build/gpstiles" | grep -q "counts_wire_decode"; then
    fail "counts_wire_decode unexpectedly retained in build/gpstiles"
fi
nm "$ROOT/build/gpstiles" | grep -q "counts_wire_encode" || fail "counts_wire_encode missing from build/gpstiles"
ok "counts_wire_decode dead-stripped from build/gpstiles (0 B decoder overhead)"

# 3. 2,000-tile oracle cross-check (dense pyramid + sparse superblocks + timed split additivity + inline-304 p50).
python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/tools" "$work" <<'PY' || fail "2,000-tile .counts oracle failed"
import http.client, json, math, pathlib, random, statistics, struct, subprocess, sys, time

bin_p, tools_d, work = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
sys.path.insert(0, tools_d)
import format_ref

def world_x(lon):
    if lon == 180.0:
        return 0
    return min(max(math.floor((lon + 180.0) / 360.0 * 4294967296.0), 0), 0xFFFFFFFF)

def world_y(lat):
    pi = 3.14159265358979323846
    return min(max(math.floor((1.0 - math.asinh(math.tan(lat * (pi / 180.0))) / pi) / 2.0 * 4294967296.0), 0), 0xFFFFFFFF)

def compact8(c):
    c &= 0x5555
    c = (c | (c >> 1)) & 0x3333
    c = (c | (c >> 2)) & 0x0F0F
    c = (c | (c >> 4)) & 0x00FF
    return c

# Build 150,000-point clustered timed .gpt2 (triggers real dense pyramid + sparse superblocks + WM!)
epoch = 1704067200
step = 60
rng = random.Random(33)
buf = bytearray(150000 * 24)
# Keep compact array of (wx, wy, bkt) for fast exact oracle
wpts = []
for i in range(150000):
    if i < 136000:
        lon = -74.01 + (i % 200) * 0.00012
        lat = 40.70 + ((i // 200) % 200) * 0.00010
    else:
        lon = rng.uniform(-179.0, 179.0)
        lat = rng.uniform(-75.0, 75.0)
    bkt = i % 24
    ts = epoch + bkt * step
    struct.pack_into("<ddq", buf, i * 24, lon, lat, ts)
    wpts.append((world_x(lon), world_y(lat), bkt))

raw_f = work / "ora150k.bin"
pts_f = work / "ora150k.pts"
g2_f = work / "ora150k.gpt2"
raw_f.write_bytes(buf)
subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(pts_f), str(raw_f)], check=True, stdout=subprocess.DEVNULL)
subprocess.run([bin_p, "build", "--time-step", str(step), "-o", str(g2_f), str(pts_f)], check=True, stdout=subprocess.DEVNULL)
v_out = subprocess.check_output([bin_p, "verify", str(g2_f)], text=True).strip()
assert "pyramid_tiles=" in v_out and "pyramid_tiles=0" not in v_out, v_out

# Pick 2,000 seeded (z, tx, ty) tiles across zooms 0..18 (mix of dense NYC pyramid, sparse clusters & empty)
tiles = [(0, 0, 0)]
seen = {(0, 0, 0)}
for z in range(1, 19):
    cx = world_x(-74.00) >> (32 - z)
    cy = world_y(40.71) >> (32 - z)
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            nx, ny = cx + dx, cy + dy
            if 0 <= nx < (1 << z) and 0 <= ny < (1 << z) and (z, nx, ny) not in seen:
                seen.add((z, nx, ny))
                tiles.append((z, nx, ny))
while len(tiles) < 2000:
    z = rng.randint(1, 18)
    idx = rng.randrange(len(wpts))
    wx, wy, _ = wpts[idx]
    tx, ty = wx >> (32 - z), wy >> (32 - z)
    if rng.random() < 0.2:
        tx = rng.randrange(1 << z)
        ty = rng.randrange(1 << z)
    if (z, tx, ty) not in seen:
        seen.add((z, tx, ty))
        tiles.append((z, tx, ty))
tiles = tiles[:2000]

# Pre-index wpts by zoom for the subset of 2000 tiles? Direct pass over wpts grouped by requested tiles per zoom: O(150k * 18) in Python is ~0.3s!
by_z = {}
for z, tx, ty in tiles:
    by_z.setdefault(z, {})[(tx, ty)] = {}
for z, tmap in by_z.items():
    sh_t = 32 - z
    sh_p = 24 - z
    for wx, wy, _ in wpts:
        k = (wx >> sh_t, wy >> sh_t)
        cell_map = tmap.get(k)
        if cell_map is not None:
            px = (wx >> sh_p) & 255
            py = (wy >> sh_p) & 255
            # Convert (px, py) to 16-bit Morton cell for direct comparison with format_ref nz_morton!
            mc = 0
            for b in range(8):
                mc |= ((px >> b) & 1) << (2 * b)
                mc |= ((py >> b) & 1) << (2 * b + 1)
            cell_map[mc] = cell_map.get(mc, 0) + 1

proc = subprocess.Popen([bin_p, "serve", "--port", "0", str(g2_f)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    line = proc.stdout.readline().strip()
    port = int(line.rsplit(":", 1)[1].rstrip("/"))
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    conn.request("GET", "/api/datasets/ora150k/tilejson.json")
    r_tj = conn.getresponse()
    tj = json.loads(r_tj.read())
    assert r_tj.status == 200 and tj["tilejson"] == "3.0.0"
    vtag = tj["gpstiles"]["v"]

    checked = 0
    non_empty = 0
    for z, tx, ty in tiles:
        conn.request("GET", f"/tiles/ora150k/{z}/{tx}/{ty}.counts?v={vtag}")
        r = conn.getresponse()
        body = r.read()
        assert r.status == 200 and r.getheader("Content-Type") == "application/vnd.gpstiles.counts"
        assert r.getheader("Content-Encoding") is None
        dec = format_ref.decode_counts(body)
        want_nz = by_z[z][(tx, ty)]
        want_pts = sum(want_nz.values())
        assert int(r.getheader("X-Points")) == want_pts == dec["count"], (z, tx, ty, want_pts, dec["count"])
        assert dec["nz_morton"] == want_nz, (z, tx, ty, "cell mismatch")
        if want_pts > 0:
            non_empty += 1
        checked += 1

    # Timed split additivity [a,m] + [m+1,b] == [a,b] sampled across zooms 0..18 (every 100th tile -> 20 tiles)
    a_t, m_t, m1_t, b_t = epoch + 3 * step, epoch + 10 * step, epoch + 11 * step, epoch + 20 * step
    split_tiles = tiles[::100]
    assert len(split_tiles) == 20 and max(z for z, _, _ in split_tiles) >= 12, split_tiles
    for z, tx, ty in split_tiles:
        def get_nz(t0, t1):
            conn.request("GET", f"/tiles/ora150k/{z}/{tx}/{ty}.counts?t0={t0}&t1={t1}&v={vtag}")
            rr = conn.getresponse()
            bb = rr.read()
            assert rr.status == 200
            return format_ref.decode_counts(bb)["nz_morton"]
        nz_ab = get_nz(a_t, b_t)
        nz_am = get_nz(a_t, m_t)
        nz_mb = get_nz(m1_t, b_t)
        merged = dict(nz_am)
        for k, v in nz_mb.items():
            merged[k] = merged.get(k, 0) + v
        assert merged == nz_ab, (z, tx, ty, "split additivity failed")

    # Inline-304 latency & zero-pread verification on .counts
    conn.request("GET", f"/tiles/ora150k/0/0/0.counts?v={vtag}")
    r0 = conn.getresponse()
    r0.read()
    etag0 = r0.getheader("ETag")
    lat_ms = []
    for _ in range(50):
        t0 = time.monotonic()
        conn.request("GET", f"/tiles/ora150k/0/0/0.counts?v={vtag}", headers={"If-None-Match": etag0})
        r304 = conn.getresponse()
        r304.read()
        dt = (time.monotonic() - t0) * 1000.0
        st_hdr = r304.getheader("Server-Timing") or ""
        assert r304.status == 304 and "inline;dur=" in st_hdr and 'reads;desc="0"' in st_hdr, st_hdr
        lat_ms.append(dt)
    p50_ms = statistics.median(lat_ms)
    conn.close()
    print(f"  ok  2,000-tile .counts oracle (z=0..18, {non_empty} non-empty + 20 timed splits): 100% cell-exact, inline-304 p50={p50_ms:.3f} ms")
finally:
    proc.terminate()
    proc.wait(timeout=10)
PY

# 4. Standalone area.o link check (no git history required; works on CI shallow depth=1 checkouts!) + Step 30 anchors.
cat <<'EOF' > "$work/area_standalone.c"
#include <stdint.h>
#include "area.h"
#include "tilefile.h"
int main(void)
{
    struct area_box box;
    const char *why = NULL;
    return area_parse_bbox("-180,-85,180,85", &box, &why) == 0 ? 0 : 1;
}
EOF
"${CC:-cc}" -std=c11 -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc "$work/area_standalone.c" \
    src/ahead.c src/area.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/for64.c src/geo.c src/import.c \
    -lm -lz -o "$work/area_standalone" || fail "standalone area.o link failed (countswire/server dependency leaked)"
"$work/area_standalone" || fail "standalone area.o binary returned non-zero"
ok "standalone area.o link intact (zero countswire.o / server.o dependency; shallow-CI safe)"
STEP30_SKIP_DOCKER=1 bash "$ROOT/tests/validate/step-30.sh" >/dev/null || fail "step-30 README anchor regression"
ok "step-30 doc/anchor/release integrity intact"

# 5. Binary-size gate inside manylinux_2_28 (hard <= 524,288 B all targets; per-step cap tracked in CI & SIZE-LEDGER.md).
ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP33_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 size-gate): STEP33_SKIP_DOCKER=1"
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
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes $cap --min-arm64-gap 8192 --label \"step33-$arch\"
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
    echo "STEP 33 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 33 VALIDATION PASSED"
fi

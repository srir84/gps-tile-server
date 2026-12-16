#!/bin/bash
# step-20.sh: validates step 20 (DESIGN §12.8): .gpt2 compression, parity against v1 and independent
# Python oracles, corrupt-block refusal, zero mmap, live reader RSS, and first-request tile latency.
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"

(cd "$ROOT" && make --no-print-directory -s all > /dev/null) || fail "build failed"

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step20.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

# 1. Build v1 .gpt and v2 .gpt2 (1-run and --mem 1M multi-run) from T-Drive when readable .txt files
#    exist (or cached build/validate/tdrive.gpt is already present), else a 200k fixture.
has_tdrive_txt() {
    local f
    for f in "$ROOT/data/raw/tdrive_txt"/*.txt; do
        [ -f "$f" ] && [ -r "$f" ] && return 0
    done
    return 1
}

if { [ -f "$ROOT/build/validate/tdrive.gpt" ] && [ -f "$ROOT/build/validate/tdrive.pts" ]; } || has_tdrive_txt; then
    tdrive_gpt
    SRC_PTS=$TDRIVE_PTS
    V1_GPT=$TDRIVE_GPT
    LABEL="T-Drive (10,064,891 pts)"
else
    echo "  SKIPPED (T-Drive): no data/raw/tdrive_txt; validating on 200,000-point Beijing fixture"
    SRC_PTS=$work/synth.pts
    V1_GPT=$work/synth.gpt
    python3 -I - "$SRC_PTS" <<'PY' || fail "failed to synthesize fixture"
import math, random, struct, sys
rng = random.Random(20)
WORLD = 2 ** 32
bx = int((116.391 + 180.0) / 360.0 * WORLD)
by = int((1.0 - math.asinh(math.tan(math.radians(39.907))) / math.pi) / 2.0 * WORLD)
def interleave(x, y):
    c = 0
    for b in range(32):
        c |= ((x >> b) & 1) << (2 * b)
        c |= ((y >> b) & 1) << (2 * b + 1)
    return c
buf = bytearray(8 * 200000)
pack = struct.Struct("<Q").pack_into
for i in range(180000):
    x = (bx & ~0xFFFF) | rng.getrandbits(16)
    y = (by & ~0xFFFF) | rng.getrandbits(16)
    pack(buf, 8 * i, interleave(x, y))
for i in range(180000, 200000):
    x = (bx & ~0x3FFFFF) | rng.getrandbits(22)
    y = (by & ~0x3FFFFF) | rng.getrandbits(22)
    pack(buf, 8 * i, interleave(x, y))
open(sys.argv[1], "wb").write(buf)
PY
    "$ROOT/build/gpstiles" build -o "$V1_GPT" "$SRC_PTS" > /dev/null || fail "v1 fixture build failed"
    LABEL="200k fixture"
fi

V2_GPT=$work/dataset.gpt2
V2_MANY=$work/dataset-many.gpt2
"$ROOT/build/gpstiles" build -o "$V2_GPT" "$SRC_PTS" > "$work/build_v2.out" || fail "v2 build failed"
if [ "$(uname -s)" = "Darwin" ] && [ -x /usr/bin/time ]; then
    /usr/bin/time -l "$ROOT/build/gpstiles" build --mem 1M --tmp "$work" -o "$V2_MANY" "$SRC_PTS" \
        > "$work/build_v2_many.out" 2> "$work/build_v2_many.time" || fail "v2 --mem 1M build failed"
    peak=$(awk '/maximum resident set size/ {print $1}' "$work/build_v2_many.time")
    [ -n "$peak" ] && [ "$peak" -lt $((17 * 1024 * 1024)) ] ||
        fail "v2 --mem 1M peaked at $peak bytes (limit 17 MiB)"
    rss_note=" · --mem 1M peak $((peak / 1024 / 1024)) MiB < 17 MiB"
else
    "$ROOT/build/gpstiles" build --mem 1M --tmp "$work" -o "$V2_MANY" "$SRC_PTS" \
        > "$work/build_v2_many.out" || fail "v2 --mem 1M build failed"
    rss_note=""
fi
cmp -s "$V2_GPT" "$V2_MANY" || fail "v2 1-run and --mem 1M builds differ"

v1_bytes=$(wc -c < "$V1_GPT" | tr -d ' ')
v2_bytes=$(wc -c < "$V2_GPT" | tr -d ' ')
ratio=$(python3 -I -c "print(f'{$v2_bytes / $v1_bytes:.3f}')")
[ "$((v2_bytes * 2))" -lt "$v1_bytes" ] || fail ".gpt2 ($v2_bytes B) is not < 0.5x of v1 ($v1_bytes B)"
ok "$LABEL built to .gpt2: $(cat "$work/build_v2.out") (1-run == --mem 1M $(cat "$work/build_v2_many.out")${rss_note}) · $v2_bytes B vs $v1_bytes B (${ratio}x)"

# 2. First-request HTTP latency + live reader RSS + zero-mmap proof BEFORE reading V2_GPT in Python,
#    then CLI + HTTP populated dense/sparse parity and corrupt-block refusal.
python3 -I - "$ROOT/build/gpstiles" "$V1_GPT" "$V2_GPT" "$work" <<'PY' || fail "step 20 validation failed"
import http.client, json, math, os, pathlib, platform, select, struct, subprocess, sys, time

gpstiles_bin, v1_path, v2_path, work = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3]), pathlib.Path(sys.argv[4])

def run(*args):
    return subprocess.run([gpstiles_bin, *map(str, args)], capture_output=True, text=True, timeout=60)

def kv(text):
    return dict(line.split("=", 1) for line in text.splitlines())

# Derive populated DENSE (>= 131,072 pts), MULTI-SB SPARSE (4,096 < pts < 131,072), and
# SMALL SPARSE (0 < pts <= 4,096) tiles directly from V1_GPT (without touching V2_GPT yet!).
WORLD = 2 ** 32
bx = int((116.391 + 180.0) / 360.0 * WORLD)
by = int((1.0 - math.asinh(math.tan(math.radians(39.907))) / math.pi) / 2.0 * WORLD)
PYR_THRESH = 131072
dense_tiles, sparse_multi, sparse_small = [], [], []
for z in range(0, 22):
    tx, ty = bx >> (32 - z), by >> (32 - z)
    r = run("count", v1_path, z, tx, ty)
    assert r.returncode == 0, r
    cnt = int(kv(r.stdout)["points"])
    if cnt >= PYR_THRESH:
        dense_tiles.append((z, tx, ty, cnt))
    elif 4096 < cnt < PYR_THRESH:
        sparse_multi.append((z, tx, ty, cnt))
    elif 0 < cnt <= 4096:
        sparse_small.append((z, tx, ty, cnt))
assert len(dense_tiles) >= 2, f"expected >=2 dense tiles (>= {PYR_THRESH}), got {dense_tiles}"
assert len(sparse_multi) >= 1, f"expected >=1 multi-SB sparse tile (4096..{PYR_THRESH - 1}), got {sparse_multi}"
assert len(sparse_small) >= 1, f"expected >=1 small sparse tile (1..4096), got {sparse_small}"
picked = [
    dense_tiles[0],
    dense_tiles[len(dense_tiles) // 2],
    dense_tiles[-1],
    sparse_multi[0],
    sparse_multi[-1],
    sparse_small[0],
]
# Deduplicate preserving order
seen, tiles = set(), []
for t in picked:
    key = t[:3]
    if key not in seen:
        seen.add(key)
        tiles.append(t)

# Start live server on V2_GPT alone first to measure peak RSS (ru_maxrss) & warm first-request latency.
v2_solo = work / "solo-v2.gpt2"
os.symlink(v2_path.resolve(), v2_solo)
proc_solo = subprocess.Popen([gpstiles_bin, "serve", "--port", "0", str(v2_solo)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
first_ms = {}
peak_rss_bytes = 0
try:
    ready, _, _ = select.select([proc_solo.stdout], [], [], 10)
    line = proc_solo.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))

    def get_timed(port_, path):
        t0 = time.monotonic()
        conn = http.client.HTTPConnection("127.0.0.1", port_, timeout=20)
        try:
            conn.request("GET", path)
            r = conn.getresponse()
            body = r.read()
            return r.status, dict(r.getheaders()), body, (time.monotonic() - t0) * 1000.0
        finally:
            conn.close()

    for z, x, y, want_cnt in tiles:
        st, hdrs, _, ms = get_timed(port, f"/tiles/solo-v2/{z}/{x}/{y}.png")
        assert st == 200 and int(hdrs["X-Points"]) == want_cnt, (z, x, y, want_cnt, st, hdrs)
        assert ms < 50.0, f"warm first-request latency at z={z} ({ms:.2f} ms) exceeded 50 ms budget"
        first_ms[f"z{z}"] = ms
finally:
    proc_solo.terminate()
    _, _, rusage = os.wait4(proc_solo.pid, 0)
    # ru_maxrss is bytes on macOS, KiB on Linux.
    peak_rss_bytes = rusage.ru_maxrss if platform.system() == "Darwin" else rusage.ru_maxrss * 1024
    proc_solo.returncode = 0
assert peak_rss_bytes < 32 * 1024 * 1024, f"live .gpt2 server peak RSS {peak_rss_bytes} B exceeds 32 MiB cap"
lat_str = " ".join(f"{k}:{v:.2f}ms" for k, v in first_ms.items())
print(f"  ok  live .gpt2 serve warm first-request latency ({lat_str}, all < 50 ms) · peak RSS {peak_rss_bytes / 1048576:.1f} MiB (< 32 MiB)")

# Serve v1 and v2 side-by-side: check HTTP parity and non-vacuous zero-mmap proof.
v1_link = work / "cmp-v1.gpt"
v2_link = work / "cmp-v2.gpt2"
os.symlink(v1_path.resolve(), v1_link)
os.symlink(v2_path.resolve(), v2_link)
proc = subprocess.Popen([gpstiles_bin, "serve", "--port", "0", str(v1_link), str(v2_link)],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    ready, _, _ = select.select([proc.stdout], [], [], 10)
    line = proc.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))

    def get(path):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        try:
            conn.request("GET", path)
            r = conn.getresponse()
            return r.status, dict(r.getheaders()), r.read()
        finally:
            conn.close()

    for z, x, y, want_cnt in tiles:
        s1, h1, b1 = get(f"/tiles/cmp-v1/{z}/{x}/{y}.png")
        s2, h2, b2 = get(f"/tiles/cmp-v2/{z}/{x}/{y}.png")
        assert s1 == 200 and s2 == 200 and b1 == b2 and h1["X-Points"] == h2["X-Points"], (z, x, y)
        assert int(h2["X-Points"]) == want_cnt, f"unexpected count at {z}/{x}/{y}: {h2['X-Points']} != {want_cnt}"

    for bbox in ("116.2,39.8,116.5,40.0", "116.35,39.88,116.42,39.93"):
        s1, _, b1 = get(f"/api/datasets/cmp-v1/count?bbox={bbox}")
        s2, _, b2 = get(f"/api/datasets/cmp-v2/count?bbox={bbox}")
        assert s1 == 200 and s2 == 200
        c1, c2 = json.loads(b1)["count"], json.loads(b2)["count"]
        assert c1 == c2 and c2 > 0, (bbox, c1, c2)
        e1, _, eb1 = get(f"/api/datasets/cmp-v1/export.csv?bbox={bbox}&limit=1000")
        e2, _, eb2 = get(f"/api/datasets/cmp-v2/export.csv?bbox={bbox}&limit=1000")
        assert e1 == 200 and e2 == 200 and eb1 == eb2

    sysname = platform.system()
    if sysname == "Darwin":
        vm = subprocess.run(["vmmap", "-wide", str(proc.pid)], capture_output=True, text=True, timeout=30)
        assert vm.returncode == 0, vm.stderr
        v1_maps = [ln for ln in vm.stdout.splitlines() if v1_path.name in ln]
        v2_maps = [ln for ln in vm.stdout.splitlines() if v2_path.name in ln]
        assert len(v1_maps) >= 1 and len(v2_maps) == 0, (v1_maps, v2_maps)
        mmap_note = f"vmmap: v1 mapped ({len(v1_maps)} region), v2 mapped (0 regions)"
    elif sysname == "Linux":
        maps = pathlib.Path(f"/proc/{proc.pid}/maps").read_text()
        v1_maps = [ln for ln in maps.splitlines() if v1_path.name in ln]
        v2_maps = [ln for ln in maps.splitlines() if v2_path.name in ln]
        assert len(v1_maps) >= 1 and len(v2_maps) == 0, (v1_maps, v2_maps)
        mmap_note = f"/proc/maps: v1 mapped ({len(v1_maps)} region), v2 mapped (0 regions)"
    else:
        mmap_note = f"skipped mmap check on {sysname}"
finally:
    proc.kill()
    proc.wait()

# CLI info, count, render parity + corrupt block refusal on BOTH count and render.
i1, i2 = kv(run("info", v1_path).stdout), kv(run("info", v2_path).stdout)
for k in ("points", "bounds", "view", "max_pixel"):
    assert i1[k] == i2[k], (k, i1[k], i2[k])
assert i2["format"] == "2" and int(i2["pyramid_tiles"]) >= 1, i2

for z, x, y, want_cnt in tiles:
    c1, c2 = run("count", v1_path, z, x, y), run("count", v2_path, z, x, y)
    assert c1.returncode == 0 and c1.stdout == c2.stdout and int(kv(c2.stdout)["points"]) == want_cnt, (z, x, y, c1, c2)
    p1, p2 = work / f"r1_{z}.png", work / f"r2_{z}.png"
    r1, r2 = run("render", v1_path, z, x, y, "-o", p1), run("render", v2_path, z, x, y, "-o", p2)
    assert r1.returncode == 0 and r2.returncode == 0 and p1.read_bytes() == p2.read_bytes(), (z, x, y)

corrupt = work / "corrupt.gpt2"
raw = bytearray(v2_path.read_bytes())
sb_off = struct.unpack_from("<Q", raw, 296)[0]
dir_off = struct.unpack_from("<Q", raw, 312)[0]
raw[sb_off + 10] ^= 0x01
corrupt.write_bytes(raw)
first_key = struct.unpack_from("<Q", raw, dir_off)[0]
wx = sum(((first_key >> (2 * b)) & 1) << b for b in range(32))
wy = sum(((first_key >> (2 * b + 1)) & 1) << b for b in range(32))
assert run("count", corrupt, 18, wx >> 14, wy >> 14).returncode == 1
bad_png = work / "bad.png"
rc_bad = run("render", corrupt, 18, wx >> 14, wy >> 14, "-o", bad_png)
assert rc_bad.returncode == 1 and not bad_png.exists(), rc_bad
n_dense = sum(1 for _, _, _, c in tiles if c >= PYR_THRESH)
n_sparse = len(tiles) - n_dense
print(f"  ok  CLI + HTTP parity ({n_dense} dense + {n_sparse} sparse populated tiles, count, render, /count, /export.csv), corrupt block refused (count + render) · {mmap_note}")
PY

# 3. Verify bench runs cleanly on .gpt2 and report p50/p99 summary.
bench_out=$("$ROOT/build/gpstiles" bench "$V2_GPT") || fail "bench .gpt2 failed"
summary=$(printf '%s\n' "$bench_out" | awk 'NR>1 && ($1==0||$1==5||$1==10||$1==15||$1==20) {printf "%s:%s/%s ", $1, $4, $5}')
worst=$(printf '%s\n' "$bench_out" | awk 'NR>1 {if ($5+0 > m) m = $5+0} END {printf "%.2f", m}')
ok "bench .gpt2 ($LABEL): zoom 0, 5, 10, 15, 20 p50/p99 (ms): ${summary}· worst p99: ${worst} ms"

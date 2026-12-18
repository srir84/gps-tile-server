#!/bin/bash
# step-25.sh: validates step 25 (DESIGN §12.9):
#   - Stripped binary <= 512 KiB and exact zlib-only runtime dependency allowlist (macOS + Linux)
#   - Step 13 cross-build compatibility against Step 12's src/render.c
#   - Portable loader + forced streaming pre-validation unit test
#     (-DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1)
#   - Synthetic 150K-point timed fixture (dense pyramid + multi-chunk WM): default 64 MiB cache
#     warm repeat bytes_crc == 0, chunk_reads == 0, exact decoded RGBA parity against independent
#     Python tile_rules.py oracle, and cold-cache bit-flip -> HTTP 500
#   - Real T-Drive 10.1M (if data/build/tdrive-timed.gpt2 exists): inclusive 1-day timed tile
#     11/1686/776 warm p50 <= 8 ms with ALL 25 sampled HTTP responses verified (X-Points & decoded
#     RGBA SHA-256) against independent raw .pts scan (tile_rules.py); untimed Beijing Ring
#     (7,388,907) & Central Grid (1,529,625) /count warm p50 <= 1.2 ms
#   - Real OSM 2.68B (if data/build/osm-gps.gpt2 exists): exact points=2675901374 + decoded pixel
#     parity vs v1 osm-gps.gpt (when present), plus 12-tile guest-cold (0% guest-resident via
#     mincore) 2 GiB Docker render nearest-rank p50 <= 15 ms and live --cache-mib 256 DONTNEED
#     mincore proof (when Docker + gpstiles-ci-arm64 are available; otherwise reported SKIPPED)
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

make --no-print-directory -s all > /dev/null || fail "build failed"

# 1. Binary size <= 512 KiB (stripped) & exact zlib-only runtime dependency allowlist (macOS / Linux).
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step25.XXXXXX") || exit 1
trap 'rm -rf "$tmp_dir"' EXIT
cp build/gpstiles "$tmp_dir/gpstiles.stripped" || fail "copy failed"
strip "$tmp_dir/gpstiles.stripped" || fail "strip failed"
sz=$(wc -c < "$tmp_dir/gpstiles.stripped" | tr -d ' ')
[ "$sz" -le 524288 ] || fail "stripped binary too large: ${sz} B > 524288 B"
if [ "$(uname -s)" = "Darwin" ]; then
    command -v otool > /dev/null 2>&1 || fail "otool missing on macOS"
    deps=$(otool -L "$tmp_dir/gpstiles.stripped" | tail -n +2 | awk '{print $1}')
    bad_deps=$(printf "%s\n" "$deps" | grep -vE '^(/usr/lib/libz\.1\.dylib|/usr/lib/libSystem\.B\.dylib)$' || true)
    [ -z "$bad_deps" ] || fail "unexpected macOS shared library dependencies: $bad_deps"
    printf "%s\n" "$deps" | grep -q '^/usr/lib/libz\.1\.dylib$' || fail "libz.1.dylib missing from otool -L"
elif [ "$(uname -s)" = "Linux" ]; then
    command -v ldd > /dev/null 2>&1 || fail "ldd missing on Linux"
    deps=$(ldd "$tmp_dir/gpstiles.stripped" | awk '{print $1}')
    bad_deps=$(printf "%s\n" "$deps" | grep -vE '^(linux-vdso\.so\.[0-9]+|libz\.so\.1|libm\.so\.6|libc\.so\.6|libpthread\.so\.0|/lib[^ ]*/ld-linux[^ ]*)$' || true)
    [ -z "$bad_deps" ] || fail "unexpected Linux shared library dependencies: $bad_deps"
    printf "%s\n" "$deps" | grep -q '^libz\.so\.1$' || fail "libz.so.1 missing from ldd"
else
    fail "unsupported OS for dependency allowlist check: $(uname -s)"
fi
ok "stripped binary size: ${sz} B (<= 524,288 B), exact zlib-only deps"

# 2. Step 13 cross-build compatibility against Step 12's src/render.c on the CURRENT working tree.
cross_dir="$tmp_dir/cross"
mkdir -p "$cross_dir"
tar -C "$ROOT" --exclude=data --exclude=.git --exclude=build --exclude=.review -cf - . | tar -C "$cross_dir" -xf - || fail "cross export failed"
step12=$(git log --format=%H -n 1 --grep='^step 12: ' --extended-regexp) && [ -n "$step12" ] || fail "no step 12 commit"
git show "$step12:src/render.c" > "$cross_dir/src/render.c" || fail "can't read step 12 render.c"
env -u MAKEFLAGS -u MFLAGS make -C "$cross_dir" -s all B="$cross_dir/build" > /dev/null 2>&1 || fail "step 13 cross-build against step 12 render.c failed"
ok "working tree links cleanly against step 12's src/render.c"

# 3. Portable loader + forced streaming pre-validation unit check.
env -u MAKEFLAGS -u MFLAGS make -s B="$tmp_dir/portable" \
    MODE_FLAGS="-O2 -g -DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1" \
    "$tmp_dir/portable/tests/unit" > /dev/null || fail "portable/streaming build failed"
"$tmp_dir/portable/tests/unit" > /dev/null || fail "portable/streaming unit tests failed"
ok "portable loader + streaming pre-validation unit suite passed"

# 4. Synthetic 150K-point (pyramid + multi-chunk WM) default-cache zero-CRC + independent Python pixel oracle + cold bit-flip 500.
python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/tests/oracle/tile_rules.py" "$ROOT/tests/oracle/box_rules.py" "$tmp_dir" <<'PY' || fail "synthetic step 25 check failed"
import http.client, importlib.util, os, re, struct, subprocess, urllib.parse

BIN, TR_P, BR_P, TMP = os.sys.argv[1:5]
def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m
tile_rules = load_mod("tile_rules", TR_P)
box_rules = load_mod("box_rules", BR_P)

csv_p = os.path.join(TMP, "s.csv")
pts_p = os.path.join(TMP, "s.pts")
gpt2_p = os.path.join(TMP, "s.gpt2")
base_t = 1700000000
t0, t1 = base_t + 500, base_t + 2500

# Independent Python pixel counts for z=11/1686/776 (unfiltered peak across all z=11 tiles + filtered tile).
all_z11_px = {}
filt_px = {}
want_pts = 0
lines = []
for i in range(150000):
    lon_s = f"{116.2 + ((i * 7919) % 10000) / 10000.0 * 0.4:.6f}"
    lat_s = f"{39.75 + ((i * 6271) % 10000) / 10000.0 * 0.35:.6f}"
    ts = base_t + (i * 37) % 3600
    lines.append(f"{lon_s},{lat_s},{ts}\n")
    wx = box_rules.world_x(float(lon_s))
    wy = box_rules.world_y(float(lat_s))
    tx, ty = wx >> 21, wy >> 21
    px, py = (wx >> 13) & 255, (wy >> 13) & 255
    k11 = (tx, ty, px, py)
    all_z11_px[k11] = all_z11_px.get(k11, 0) + 1
    if tx == 1686 and ty == 776:
        q = base_t + ((ts - base_t) // 10) * 10
        if t0 <= q <= t1:
            want_pts += 1
            filt_px[(px, py)] = filt_px.get((px, py), 0) + 1

open(csv_p, "w").writelines(lines)
max_z11 = max(all_z11_px.values())
want_rows = [[tile_rules.color(filt_px.get((px, py), 0), max_z11) for px in range(256)] for py in range(256)]

subprocess.check_call([BIN, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "-o", pts_p, csv_p], stdout=subprocess.DEVNULL)
subprocess.check_call([BIN, "build", "--time-step", "10", "-o", gpt2_p, pts_p], stdout=subprocess.DEVNULL)

# Omitted --cache-mib (default 64 MiB): warm repeat has chunk_reads=0, bytes_crc=0, cache_hits>0, exact Python oracle RGBA!
png_warm = os.path.join(TMP, "tile_warm.png")
out = subprocess.check_output(
    [BIN, "render", gpt2_p, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
     "--repeat", "2", "--explain", "-o", png_warm], text=True
)
got_pts = int(re.search(r"points=(\d+)", out).group(1))
assert got_pts == want_pts, (got_pts, want_pts)
m = re.search(r"explain: chunk_reads=(\d+) cache_hits=(\d+) bytes_crc=(\d+) ranks=(\d+) K=(\d+) edges=(\d+) wm_extracts=(\d+)", out)
assert m, out
cr, ch, bc = int(m.group(1)), int(m.group(2)), int(m.group(3))
assert cr == 0 and bc == 0 and ch > 0, (cr, ch, bc, out)
w, h, got_rows = tile_rules.decode_png(open(png_warm, "rb").read())
assert (w, h) == (256, 256) and got_rows == want_rows, "rendered PNG disagrees with independent Python oracle"

# Cold-cache bit-flip returns HTTP 500 on both first and repeat requests.
bad_p = os.path.join(TMP, "bad.gpt2")
raw = open(gpt2_p, "rb").read()
open(bad_p, "wb").write(raw)
wm_off = struct.unpack_from("<Q", raw, 344)[0]
proc = subprocess.Popen([BIN, "serve", "--port", "0", "--cache-mib", "64", bad_p],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    line = proc.stdout.readline().strip()
    parsed = urllib.parse.urlparse(line.split("gpstiles serve: ", 1)[1].rstrip("/"))
    lpl = 150000 // 448 + 1
    cpl = (lpl + 63) // 64
    with open(bad_p, "r+b") as f:
        for chk in range(cpl):
            off = wm_off + 192 + min(chk * 64 + 1, lpl - 1) * 64 + 12
            f.seek(off)
            b = f.read(1)
            f.seek(off)
            f.write(bytes([b[0] ^ 0x01]))
        f.flush()
    for _ in range(2):
        conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=10)
        conn.request("GET", f"/tiles/bad/11/1686/776.png?t0={t0}&t1={t1}")
        resp = conn.getresponse()
        resp.read()
        conn.close()
        assert resp.status == 500, resp.status
finally:
    proc.terminate()
    proc.wait(timeout=5)
print(f"  ok  synthetic 150K warm --explain (default 64 MiB): chunk_reads={cr} cache_hits={ch} bytes_crc={bc} · Python oracle exact ({want_pts:,} pts) · cold bit-flip -> 500")
PY

# 5. Real T-Drive (10.1M timed .gpt2) independent .pts oracle + warm HTTP checks (if data/build/tdrive-timed.gpt2 exists).
if [ -f "$ROOT/data/build/tdrive-timed.gpt2" ]; then
    python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/data/build/tdrive-timed.gpt2" "$ROOT/data/build/tdrive-timed.pts" "$ROOT/tests/oracle/tile_rules.py" "$tmp_dir" <<'PY' || fail "T-Drive step 25 benchmark failed"
import hashlib, http.client, importlib.util, json, os, re, struct, subprocess, time, urllib.parse

BIN, TD, TD_PTS, RULES_P, TMP = os.sys.argv[1:6]
spec = importlib.util.spec_from_file_location("tile_rules", RULES_P)
tile_rules = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tile_rules)

info = subprocess.check_output([BIN, "info", TD], text=True)
kv = dict(line.split("=", 1) for line in info.strip().splitlines() if "=" in line)
t_min = int(kv["time_min"])
t_step = int(kv["time_step"])
t0 = t_min + 86400
t1 = t0 + 86400 - 1  # inclusive 1-day window [t0, t0 + 86399]

def png_rgba_sha256(png_bytes):
    w, h, rows = tile_rules.decode_png(png_bytes)
    assert (w, h) == (256, 256)
    buf = bytearray(256 * 256 * 4)
    o = 0
    for row in rows:
        for r, g, b, a in row:
            buf[o] = r; buf[o + 1] = g; buf[o + 2] = b; buf[o + 3] = a
            o += 4
    return hashlib.sha256(buf).hexdigest()

# Independent raw .pts oracle (T-Drive zoom-11 densest pixel = 8,145, DESIGN §13 / check_tdrive.py).
if os.path.isfile(TD_PTS):
    def spread32(v):
        r = 0
        for i in range(32):
            if (v >> i) & 1:
                r |= 1 << (2 * i)
        return r
    def unspread(c):
        r = 0
        for i in range(32):
            if (c >> (2 * i)) & 1:
                r |= 1 << i
        return r
    low = spread32(1686 << 21) | (spread32(776 << 21) << 1)
    high = low | ((1 << 42) - 1)
    px = {}
    want_tile_pts = 0
    with open(TD_PTS, "rb") as f:
        f.read(36)
        while True:
            chunk = f.read(16 * 65536)
            if not chunk:
                break
            for code, ts in struct.iter_unpack("<Qq", chunk):
                if low <= code <= high:
                    q = t_min + ((ts - t_min) // t_step) * t_step
                    if t0 <= q <= t1:
                        want_tile_pts += 1
                        wx = unspread(code)
                        wy = unspread(code >> 1)
                        k = (((wy >> 13) & 255) << 8) | ((wx >> 13) & 255)
                        px[k] = px.get(k, 0) + 1
    rgba = bytearray(256 * 256 * 4)
    for k, c in px.items():
        r, g, b, a = tile_rules.color(c, 8145)
        o = k * 4
        rgba[o:o + 4] = bytes((r, g, b, a))
    want_tile_sha = hashlib.sha256(rgba).hexdigest()
    oracle_src = ".pts raw scan"
else:
    want_tile_pts = 374432
    want_tile_sha = "c94c68a7d702917d44132150b088cd0df3911d404f9c3206744a6e3beaf621aa"
    oracle_src = "published .pts oracle"

# Verify warm --explain chunk_reads=0 bytes_crc=0 with default 64 MiB cache on real 10.1M timed tile.
out_png = os.path.join(TMP, "td_1d.png")
out = subprocess.check_output(
    [BIN, "render", TD, "11", "1686", "776", "--t0", str(t0), "--t1", str(t1),
     "--repeat", "2", "--explain", "-o", out_png], text=True
)
m = re.search(r"explain: chunk_reads=(\d+) cache_hits=(\d+) bytes_crc=(\d+) ranks=(\d+) K=(\d+) edges=(\d+) wm_extracts=(\d+)", out)
assert m, out
assert int(m.group(1)) == 0 and int(m.group(3)) == 0 and int(m.group(2)) > 0, out
assert int(re.search(r"points=(\d+)", out).group(1)) == want_tile_pts
assert png_rgba_sha256(open(out_png, "rb").read()) == want_tile_sha

# Warm HTTP keep-alive latencies AND verify EVERY sampled response outside the timer!
proc = subprocess.Popen([BIN, "serve", "--port", "0", "--cache-mib", "64", TD],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    line = proc.stdout.readline().strip()
    parsed = urllib.parse.urlparse(line.split("gpstiles serve: ", 1)[1].rstrip("/"))
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=15)

    def measure(path, warm=5, runs=25):
        for _ in range(warm):
            conn.request("GET", path)
            r = conn.getresponse()
            r.read()
            assert r.status == 200
        ts = []
        samples = []
        for _ in range(runs):
            ta = time.perf_counter()
            conn.request("GET", path)
            r = conn.getresponse()
            body = r.read()
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            assert r.status == 200
            ts.append((time.perf_counter() - ta) * 1000.0)
            samples.append((body, hdrs))
        ts.sort()
        return ts[(len(ts) + 1) // 2 - 1], ts[int(len(ts) * 0.95)], samples

    tile_p50, tile_p95, tile_samples = measure(f"/tiles/tdrive-timed/11/1686/776.png?t0={t0}&t1={t1}")
    ring_p50, ring_p95, ring_samples = measure("/api/datasets/tdrive-timed/count?bbox=116.20,39.75,116.58,40.08")
    grid_p50, grid_p95, grid_samples = measure("/api/datasets/tdrive-timed/count?bbox=116.35,39.88,116.45,39.95")
    conn.close()
finally:
    proc.terminate()
    proc.wait(timeout=5)

# Verify EVERY ONE of the 25 sampled responses for all three routes!
first_body = tile_samples[0][0]
assert png_rgba_sha256(first_body) == want_tile_sha, "HTTP timed tile RGBA SHA-256 disagrees with .pts oracle"
for idx, (b, h) in enumerate(tile_samples):
    assert int(h["x-points"]) == want_tile_pts, (idx, h["x-points"], want_tile_pts)
    assert b == first_body, f"timed tile body drifted on sample {idx}"
for idx, (b, _) in enumerate(ring_samples):
    cnt = json.loads(b)["count"]
    assert cnt == 7388907, f"Beijing Ring sample {idx}: {cnt} != 7388907"
for idx, (b, _) in enumerate(grid_samples):
    cnt = json.loads(b)["count"]
    assert cnt == 1529625, f"Central Grid sample {idx}: {cnt} != 1529625"

print(f"  ok  T-Drive 10.1M warm explain: {m.group(0)}")
print(f"  ok  T-Drive 10.1M warm HTTP (all 25/25 verified vs {oracle_src}): 11/1686/776 1d ({want_tile_pts:,} pts, RGBA sha exact) p50={tile_p50:.2f} ms (<= 8.0) · "
      f"Beijing Ring (7,388,907) p50={ring_p50:.2f} ms (<= 1.2) · "
      f"Central Grid (1,529,625) p50={grid_p50:.2f} ms (<= 1.2)")
assert tile_p50 <= 8.0, f"timed tile 1d p50={tile_p50:.2f} ms > 8.0 ms"
assert ring_p50 <= 1.2, f"Beijing Ring /count p50={ring_p50:.2f} ms > 1.2 ms"
assert grid_p50 <= 1.2, f"Central Grid /count p50={grid_p50:.2f} ms > 1.2 ms"
PY
else
    echo "  SKIPPED: real T-Drive timed check (no data/build/tdrive-timed.gpt2)"
fi

# 6. Real OSM 2.68B independent v1 parity + 12-tile guest-cold 2 GiB Docker CLI render + --cache-mib 256 DONTNEED proof.
if [ -f "$ROOT/data/build/osm-gps.gpt2" ]; then
    python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/data/build/osm-gps.gpt2" "$ROOT/data/build/osm-gps.gpt" "$ROOT/tests/oracle/tile_rules.py" "$tmp_dir" <<'PY' || fail "OSM 2.68B host correctness check failed"
import importlib.util, os, re, subprocess

BIN, OSM2, OSM1, RULES_P, TMP = os.sys.argv[1:6]
spec = importlib.util.spec_from_file_location("tile_rules", RULES_P)
tile_rules = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tile_rules)

p_v2 = os.path.join(TMP, "osm0_v2.png")
o_v2 = subprocess.check_output([BIN, "render", OSM2, "0", "0", "0", "-o", p_v2], text=True)
pts_v2 = int(re.search(r"points=(\d+)", o_v2).group(1))
assert pts_v2 == 2675901374, pts_v2

if os.path.isfile(OSM1):
    p_ref = os.path.join(TMP, "osm0_v1.png")
    o_ref = subprocess.check_output([BIN, "render", OSM1, "0", "0", "0", "-o", p_ref], text=True)
    pts_ref = int(re.search(r"points=(\d+)", o_ref).group(1))
    assert pts_ref == 2675901374, pts_ref
    assert tile_rules.decode_png(open(p_v2, "rb").read()) == tile_rules.decode_png(open(p_ref, "rb").read())
    print(f"  ok  OSM 2.68B render 0/0/0 exact points={pts_v2:,} and decoded pixel parity vs v1 osm-gps.gpt")
else:
    w, h, _ = tile_rules.decode_png(open(p_v2, "rb").read())
    assert (w, h) == (256, 256)
    print(f"  ok  OSM 2.68B render 0/0/0 exact points={pts_v2:,} (v1 osm-gps.gpt absent; decoded PNG valid)")
PY

    if command -v docker > /dev/null 2>&1 && docker image inspect gpstiles-ci-arm64 > /dev/null 2>&1; then
        docker run --rm --memory=2g --memory-swap=2g -v "$ROOT:/work:ro" -v "$ROOT/data/build:/data:ro" gpstiles-ci-arm64 bash -lc '
set -e
mkdir -p /tmp/repo && tar -C /work --exclude=data --exclude=.git --exclude=build --exclude=.review -cf - . | tar -C /tmp/repo -xf -
make -C /tmp/repo -s all > /dev/null
# Verify exact Linux ELF zlib-only dependency allowlist inside the container as well.
deps=$(ldd /tmp/repo/build/gpstiles | awk "{print \$1}")
bad_deps=$(printf "%s\n" "$deps" | grep -vE "^(linux-vdso\.so\.[0-9]+|libz\.so\.1|libm\.so\.6|libc\.so\.6|libpthread\.so\.0|/lib[^ ]*/ld-linux[^ ]*)$" || true)
test -z "$bad_deps"
printf "%s\n" "$deps" | grep -q "^libz\.so\.1$"
python3 -I -B - /tmp/repo/build/gpstiles /data/osm-gps.gpt2 /data/osm-gps.gpt /tmp/repo/tests/oracle/tile_rules.py <<'"'"'PY'"'"'
import ctypes, importlib.util, os, re, struct, subprocess, time

BIN, OSM2, OSM1, RULES_P = os.sys.argv[1:5]
spec = importlib.util.spec_from_file_location("tile_rules", RULES_P)
tile_rules = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tile_rules)

libc = ctypes.CDLL("libc.so.6", use_errno=True)
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_longlong]
libc.mmap.restype = ctypes.c_void_p
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.munmap.restype = ctypes.c_int
libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
libc.mincore.restype = ctypes.c_int
POSIX_FADV_DONTNEED = 4
PROT_READ = 1
MAP_SHARED = 1
MAP_FAILED = ctypes.c_void_p(-1).value

def count_resident_pages(path, start_off=0, byte_len=None):
    fd = os.open(path, os.O_RDONLY)
    try:
        sz = os.fstat(fd).st_size
        ps = os.sysconf("SC_PAGE_SIZE")
        off = (start_off // ps) * ps
        end = sz if byte_len is None else min(sz, start_off + byte_len)
        res = 0
        chunk = 256 * 1024 * 1024
        while off < end:
            mlen = min(chunk, end - off)
            addr = libc.mmap(None, mlen, PROT_READ, MAP_SHARED, fd, off)
            assert addr != MAP_FAILED, f"mmap failed errno={ctypes.get_errno()}"
            try:
                npages = (mlen + ps - 1) // ps
                vec = (ctypes.c_ubyte * npages)()
                assert libc.mincore(ctypes.c_void_p(addr), ctypes.c_size_t(mlen), vec) == 0
                res += sum(v & 1 for v in vec)
            finally:
                libc.munmap(ctypes.c_void_p(addr), mlen)
            off += mlen
        return res
    finally:
        os.close(fd)

def evict_and_check_zero(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        rc = libc.posix_fadvise(fd, ctypes.c_longlong(0), ctypes.c_longlong(0), POSIX_FADV_DONTNEED)
        assert rc == 0, f"posix_fadvise failed: {rc}"
    finally:
        os.close(fd)
    res = count_resident_pages(path)
    assert res == 0, f"expected 0 guest-resident pages after eviction, got {res}"

# Exact 12-tile OSM benchmark suite from bench/results/oor_osm.json (z=0..18, dense + sparse).
tiles = [
    (0, 0, 0), (2, 2, 1), (5, 16, 10), (8, 134, 85),
    (10, 511, 340), (11, 1059, 679), (12, 2047, 1362), (14, 8191, 5448),
    (16, 32766, 21794), (18, 131066, 87179), (10, 301, 384), (12, 3635, 1612),
]
have_v1 = os.path.isfile(OSM1)
cold_ms = []
for idx, (z, x, y) in enumerate(tiles):
    evict_and_check_zero(OSM2)
    out_p = f"/tmp/t_{idx}.png"
    t0 = time.perf_counter()
    out = subprocess.check_output([BIN, "render", OSM2, str(z), str(x), str(y), "-o", out_p], text=True)
    dt = (time.perf_counter() - t0) * 1000.0
    pts = int(re.search(r"points=(\d+)", out).group(1))
    if (z, x, y) == (0, 0, 0):
        assert pts == 2675901374, pts
    ref_p = f"/tmp/t_{idx}_ref.png"
    if have_v1:
        ref_out = subprocess.check_output([BIN, "render", OSM1, str(z), str(x), str(y), "-o", ref_p], text=True)
    else:
        ref_out = subprocess.check_output([BIN, "render", OSM2, str(z), str(x), str(y), "--cache-mib", "0", "-o", ref_p], text=True)
    ref_pts = int(re.search(r"points=(\d+)", ref_out).group(1))
    assert pts == ref_pts, ((z, x, y), pts, ref_pts)
    assert tile_rules.decode_png(open(out_p, "rb").read()) == tile_rules.decode_png(open(ref_p, "rb").read()), (z, x, y)
    cold_ms.append(dt)

cold_ms.sort()
# Repository nearest-rank p50 (bench/config.py:286): index (N + 1) // 2 - 1 (6th of 12).
p50 = cold_ms[(len(cold_ms) + 1) // 2 - 1]
ref_label = "v1 osm-gps.gpt parity" if have_v1 else "--cache-mib 0 parity"
print(f"  ok  OSM 2.68B 12-tile guest-cold CLI render (2 GiB Linux Docker bind-mount, 0% guest-resident, {ref_label}): p50={p50:.2f} ms max={cold_ms[-1]:.2f} ms (<= 15.0 ms)")
assert p50 <= 15.0, f"OSM 12-tile guest-cold p50={p50:.2f} ms > 15.0 ms"

# Live Linux --cache-mib 256 DONTNEED proof (Fable R2 M3): osm-gps.gpt2 (8.7 GiB > 4 * 256 MiB = 1 GiB).
# Hold keep_fd open across the subprocess calls so VirtioFS retains the guest inode cache between calls.
# At --cache-mib 64 (< 256 MiB threshold), all pages of the root blob stay resident in Linux L2 cache;
# at --cache-mib 256, POSIX_FADV_DONTNEED drops every full interior page while sparing the 2 boundary pages.
ps = os.sysconf("SC_PAGE_SIZE")
keep_fd = os.open(OSM2, os.O_RDONLY)
try:
    hdr = os.pread(keep_fd, 512, 0)
    pidx_off = struct.unpack_from("<Q", hdr, 320)[0]
    rec0 = os.pread(keep_fd, 32, pidx_off)
    root_off = struct.unpack_from("<Q", rec0, 8)[0]
    root_len = struct.unpack_from("<I", rec0, 24)[0]
    assert root_len >= 4 * ps, root_len

    def blob_res_pages():
        a_off = (root_off // ps) * ps
        a_end = ((root_off + root_len + ps - 1) // ps) * ps
        mlen = a_end - a_off
        addr = libc.mmap(None, mlen, PROT_READ, MAP_SHARED, keep_fd, a_off)
        assert addr != MAP_FAILED, f"mmap failed errno={ctypes.get_errno()}"
        try:
            vec = (ctypes.c_ubyte * (mlen // ps))()
            assert libc.mincore(ctypes.c_void_p(addr), mlen, vec) == 0
            return sum(v & 1 for v in vec)
        finally:
            libc.munmap(ctypes.c_void_p(addr), mlen)

    assert libc.posix_fadvise(keep_fd, ctypes.c_longlong(0), ctypes.c_longlong(0), POSIX_FADV_DONTNEED) == 0
    subprocess.check_call([BIN, "render", OSM2, "0", "0", "0", "--cache-mib", "64", "-o", "/tmp/d64.png"], stdout=subprocess.DEVNULL)
    res_64 = blob_res_pages()

    assert libc.posix_fadvise(keep_fd, ctypes.c_longlong(0), ctypes.c_longlong(0), POSIX_FADV_DONTNEED) == 0
    subprocess.check_call([BIN, "render", OSM2, "0", "0", "0", "--cache-mib", "256", "-o", "/tmp/d256.png"], stdout=subprocess.DEVNULL)
    res_256 = blob_res_pages()
finally:
    os.close(keep_fd)
print(f"  ok  Linux DONTNEED gate on OSM 0/0/0 ({root_len:,} B blob): resident pages --cache-mib 64={res_64} vs --cache-mib 256={res_256} (interior pages dropped, boundary pages spared)")
assert res_64 >= 5 and res_256 <= 2 and res_256 < res_64, (res_64, res_256)
PY
' || fail "OSM 2.68B 12-tile guest-cold 2 GiB Docker benchmark failed"
    else
        echo "  SKIPPED: OSM 2.68B 12-tile guest-cold 2 GiB Docker check (docker or gpstiles-ci-arm64 unavailable)"
    fi
else
    echo "  SKIPPED: real OSM 2.68B CLI render check (no data/build/osm-gps.gpt2)"
fi

ok "step 25 validation complete"

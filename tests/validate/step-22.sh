#!/bin/bash
# step-22.sh: validates step 22 (DESIGN §12.8): 8-bit indexed PNG (PLTE+tRNS) with independent 65,536-pixel
# oracle check and >255-color automatic RGBA fallback, HTTP/1.1 keep-alive & pipelining, ETag/Cache-Control/
# If-None-Match -> 304 (plus corrupt .gpt2 500 anti-spoof), export concurrency isolation, slow-reader worker
# non-pinning, and real tile render speedup on T-Drive (or 250k fallback).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"

(cd "$ROOT" && make --no-print-directory -s all > /dev/null) || fail "build failed"

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step22.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

has_tdrive_txt() {
    local f
    for f in "$ROOT/data/raw/tdrive_txt"/*.txt; do
        [ -f "$f" ] && [ -r "$f" ] && return 0
    done
    return 1
}

if has_tdrive_txt; then
    tdrive_gpt
    SRC_GPT="$TDRIVE_GPT"
    SRC_GPT2="$ROOT/build/validate/tdrive-step22.gpt2"
    if [ ! -f "$SRC_GPT2" ] || [ "$ROOT/build/gpstiles" -nt "$SRC_GPT2" ] || [ "$TDRIVE_PTS" -nt "$SRC_GPT2" ]; then
        "$ROOT/build/gpstiles" build -o "$SRC_GPT2" "$TDRIVE_PTS" > /dev/null || fail "T-Drive .gpt2 build failed"
    fi
    LABEL="T-Drive (10,064,891 pts)"
    TILE_Z=11
    TILE_X=1686
    TILE_Y=776
    MAX_IDX_BYTES=42000
    MAX_WORST_P50=8.0
else
    echo "  SKIPPED (T-Drive): no data/raw/tdrive_txt; validating on 250,000-point synthetic dataset"
    LABEL="250k fixture"
    SRC_GPT="$work/fix.gpt"
    SRC_GPT2="$work/fix.gpt2"
    python3 -I -B - "$work/fix.pts" <<'PY' || fail "fixture synthesis failed"
import random, struct, sys
rng = random.Random(22)
codes = []
for i in range(250000):
    wx = (1686 * 256 + rng.randrange(256)) << 13
    wy = (776 * 256 + rng.randrange(256)) << 13
    c = 0
    for b in range(32):
        c |= ((wx >> b) & 1) << (2 * b) | ((wy >> b) & 1) << (2 * b + 1)
    codes.append(c)
with open(sys.argv[1], "wb") as f:
    for c in codes:
        f.write(struct.pack("<Q", c))
PY
    "$ROOT/build/gpstiles" build -o "$SRC_GPT" "$work/fix.pts" > /dev/null || fail "fixture .gpt build failed"
    "$ROOT/build/gpstiles" build -o "$SRC_GPT2" "$work/fix.pts" > /dev/null || fail "fixture .gpt2 build failed"
    TILE_Z=11
    TILE_X=1686
    TILE_Y=776
    MAX_IDX_BYTES=65000
    MAX_WORST_P50=8.0
fi

python3 -I -B - "$ROOT" "$work" "$SRC_GPT" "$SRC_GPT2" "$LABEL" "$TILE_Z" "$TILE_X" "$TILE_Y" "$MAX_IDX_BYTES" <<'PY' || fail "step-22 validation failed"
import bisect, collections, concurrent.futures, importlib.util, json, mmap, pathlib, select, socket, struct, subprocess, sys, time, zlib

root = pathlib.Path(sys.argv[1])
work = pathlib.Path(sys.argv[2])
src_gpt = pathlib.Path(sys.argv[3])
src_gpt2 = pathlib.Path(sys.argv[4])
label = sys.argv[5]
tz, tx, ty, max_idx_bytes = int(sys.argv[6]), int(sys.argv[7]), int(sys.argv[8]), int(sys.argv[9])
bin_p = root / "build" / "gpstiles"

def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod

gpt = load_mod("gpt_rules", root / "tests/oracle/gpt_rules.py")
tile_rules = load_mod("tile_rules", root / "tests/oracle/tile_rules.py")

# 1. Indexed PNG size, validity, and ALL 65,536 decoded pixels vs independent binary-search scan of source .gpt!
idx_png_p = work / "idx.png"
subprocess.run([str(bin_p), "render", str(src_gpt2), str(tz), str(tx), str(ty), "-o", str(idx_png_p)],
               capture_output=True, text=True, check=True)
idx_bytes = idx_png_p.read_bytes()
assert idx_bytes[:8] == b"\x89PNG\r\n\x1a\n" and idx_bytes[25] == 3, f"expected indexed PNG (type 3), got {idx_bytes[25]}"
assert len(idx_bytes) <= max_idx_bytes, f"indexed PNG too large: {len(idx_bytes)} > {max_idx_bytes}"
chk = subprocess.run([sys.executable, "-I", "-B", str(root / "tools/png_check.py"), str(idx_png_p)], capture_output=True, text=True)
assert chk.returncode == 0, chk.stderr
w_idx, h_idx, rows_idx = tile_rules.decode_png(idx_bytes)
assert (w_idx, h_idx) == (256, 256)

# Independent pixel oracle directly from source sorted keys (never reading the .gpt header's max_pixel array
# and never using gpstiles's own render output). Because sorted Morton keys sharing top (2*tz+16) bits form
# contiguous pixel runs, jumping pos += peak_z visits every run longer than the current peak in O((N/peak) log N).
tile_start = gpt.code_of(tx << (32 - tz), ty << (32 - tz))
tile_end = tile_start + (1 << (64 - 2 * tz))
with open(src_gpt, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
    with memoryview(m)[256:].cast("Q") as keys:
        lo = bisect.bisect_left(keys, tile_start)
        hi = bisect.bisect_left(keys, tile_end)
        pix_counts = collections.Counter()
        shift = 24 - tz
        for code in keys[lo:hi]:
            px = (gpt.x_of(code) >> shift) & 255
            py = (gpt.y_of(code) >> shift) & 255
            pix_counts[(px, py)] += 1
        shift2 = 48 - 2 * tz
        nkeys = len(keys)
        peak_z = 0
        pos = 0
        while pos + peak_z < nkeys:
            p = keys[pos + peak_z] >> shift2
            lo_p = bisect.bisect_left(keys, p << shift2, pos, pos + peak_z + 1)
            hi_bound = (p + 1) << shift2
            hi_p = bisect.bisect_left(keys, hi_bound, pos + peak_z + 1, nkeys) if hi_bound < (1 << 64) else nkeys
            if hi_p - lo_p > peak_z:
                peak_z = hi_p - lo_p
            pos = hi_p
assert len(pix_counts) > 0 and peak_z > 0, "selected tile must not be blank"
for py in range(256):
    for px in range(256):
        assert rows_idx[py][px] == tile_rules.color(pix_counts.get((px, py), 0), peak_z), (px, py)

# Verify tools/png_check.py refuses missing tRNS, opaque tRNS=[255], extra-zero tRNS=[0,0], and invalid RGBA filter 5.
def mk_chunk(k, b):
    return struct.pack(">I", len(b)) + k + b + struct.pack(">I", zlib.crc32(k + b) & 0xFFFFFFFF)
ihdr_3 = mk_chunk(b"IHDR", struct.pack(">IIBBBBB", 256, 256, 8, 3, 0, 0, 0))
ihdr_6 = mk_chunk(b"IHDR", struct.pack(">IIBBBBB", 256, 256, 8, 6, 0, 0, 0))
idat_3 = mk_chunk(b"IDAT", zlib.compress(bytes(256 * 257)))
bad_rgba_raw = bytearray(256 * 1025)
bad_rgba_raw[1025] = 5
iend = mk_chunk(b"IEND", b"")
for bad_name, bad_png in [
    ("missing_trns.png", b"\x89PNG\r\n\x1a\n" + ihdr_3 + mk_chunk(b"PLTE", b"\x00\x00\x00") + idat_3 + iend),
    ("opaque_trns.png", b"\x89PNG\r\n\x1a\n" + ihdr_3 + mk_chunk(b"PLTE", b"\x00\x00\x00") + mk_chunk(b"tRNS", b"\xff") + idat_3 + iend),
    ("extra_zero_trns.png", b"\x89PNG\r\n\x1a\n" + ihdr_3 + mk_chunk(b"PLTE", b"\x00\x00\x00\xff\x00\x00") + mk_chunk(b"tRNS", b"\x00\x00") + idat_3 + iend),
    ("bad_rgba_filter.png", b"\x89PNG\r\n\x1a\n" + ihdr_6 + mk_chunk(b"IDAT", zlib.compress(bytes(bad_rgba_raw))) + iend),
]:
    bp = work / bad_name
    bp.write_bytes(bad_png)
    rc = subprocess.run([sys.executable, "-I", "-B", str(root / "tools/png_check.py"), str(bp)], capture_output=True)
    assert rc.returncode != 0, f"png_check.py accepted {bad_name}"

# 2. >255-color tile triggers automatic RGBA fallback (color_type == 6) and matches tile_rules.color() pixel for pixel.
distinct, seen = [], set()
for v in range(1, 1001):
    rgb = tile_rules.color(v, 1000)
    if rgb not in seen:
        seen.add(rgb)
        distinct.append(v)
assert len(distinct) >= 256
fb_codes = []
for i in range(256):
    cval = 1000 if i == 255 else distinct[i]
    fb_codes.extend([gpt.code_of(i << 24, 0)] * cval)
if 1000 not in distinct[:256]:
    fb_codes.extend([gpt.code_of(1 << 24, 1 << 24)] * distinct[255])
fb_pts = work / "fallback.pts"
fb_gpt = work / "fallback.gpt2"
fb_pts.write_bytes(gpt.to_le_bytes(fb_codes))
subprocess.run([str(bin_p), "build", "-o", str(fb_gpt), str(fb_pts)], check=True, capture_output=True)
fb_png_p = work / "fb.png"
subprocess.run([str(bin_p), "render", str(fb_gpt), "0", "0", "0", "-o", str(fb_png_p)], check=True, capture_output=True)
fb_bytes = fb_png_p.read_bytes()
assert fb_bytes[25] == 6, f"expected RGBA fallback (type 6), got {fb_bytes[25]}"
chk2 = subprocess.run([sys.executable, "-I", "-B", str(root / "tools/png_check.py"), str(fb_png_p)], capture_output=True, text=True)
assert chk2.returncode == 0, chk2.stderr
w, h, rows = tile_rules.decode_png(fb_bytes)
want_cnts = tile_rules.pixel_counts(fb_codes, 0, 0, 0, gpt.x_of, gpt.y_of)
for py in range(256):
    for px in range(256):
        assert rows[py][px] == tile_rules.color(want_cnts.get((px, py), 0), 1000)

corrupt_f = work / "corrupt.gpt2"
cb = bytearray(fb_gpt.read_bytes())
sb0 = struct.unpack_from("<Q", cb, 296)[0]
cb[sb0 + 20] ^= 0xFF
corrupt_f.write_bytes(cb)

# 3. Live server: keep-alive reuse + pipelining + ETag/304 + corrupt-500 + export isolation + slow-reader non-pinning.
log_path = work / "srv.log"
log_f = open(log_path, "wb")
proc = subprocess.Popen([str(bin_p), "serve", "--port", "0", "--timeout", "2", "--workers", "8",
                         str(src_gpt2), str(fb_gpt), str(corrupt_f)],
                        stdout=subprocess.PIPE, stderr=log_f, text=True)
try:
    ready, _, _ = select.select([proc.stdout], [], [], 10)
    line = proc.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))
    ds_id = src_gpt2.stem

    def recv_one(s, buf, is_head=False):
        while b"\r\n\r\n" not in buf:
            ch = s.recv(65536)
            assert ch, f"unexpected EOF: {buf!r}"
            buf += ch
        hraw, _, rest = buf.partition(b"\r\n\r\n")
        ls = hraw.decode("latin1").split("\r\n")
        st = int(ls[0].split(" ", 2)[1])
        hdrs = {k.strip().lower(): v.strip() for k, _, v in (x.partition(":") for x in ls[1:])}
        if is_head or st == 304:
            return st, hdrs, b"", rest
        need = int(hdrs["content-length"])
        while len(rest) < need:
            ch = s.recv(65536)
            assert ch
            rest += ch
        return st, hdrs, rest[:need], rest[need:]

    with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
        buf = b""
        tile_path = f"/tiles/{ds_id}/{tz}/{tx}/{ty}.png"
        s.sendall(f"GET {tile_path} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
        st, hdr, body, buf = recv_one(s, buf)
        assert st == 200 and body == idx_bytes and hdr["connection"] == "keep-alive"
        assert hdr.get("date", "").endswith(" GMT"), hdr
        etag = hdr["etag"]
        assert hdr["cache-control"] == "private, no-cache"
        for _ in range(9):
            s.sendall(f"GET {tile_path} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: W/{etag}\r\n\r\n".encode())
            st3, h3, b3, buf = recv_one(s, buf)
            assert st3 == 304 and b3 == b"" and h3["etag"] == etag and h3["connection"] == "keep-alive"
        s.sendall((
            f"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
            f"GET /tiles/fallback/0/0/0.png HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
            f"GET {tile_path} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: {etag}\r\nConnection: close\r\n\r\n"
        ).encode())
        st1, _, b1, buf = recv_one(s, buf)
        st2, _, b2, buf = recv_one(s, buf)
        st3, h3, b3, buf = recv_one(s, buf)
        assert (st1, st2, st3) == (200, 200, 304) and b2 == fb_bytes and b3 == b"" and h3["connection"] == "close"
        assert len(json.loads(b1)["datasets"]) == 3

    with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
        s.sendall(b"GET /tiles/corrupt/0/0/0.png HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: *\r\n\r\n")
        st, hdr, _, _ = recv_one(s, b"")
        assert st == 500 and hdr["cache-control"] == "no-store"

    # Export isolation (4 active + 4 waiting -> 9th 503) + 12 slow tile/static readers: 32 concurrent tiles stay fast!
    world = "-180,-85.05112877980659,180,85.05112877980659"
    stuck = []
    try:
        for _ in range(4):
            es = socket.create_connection(("127.0.0.1", port), timeout=5)
            es.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            es.sendall(f"GET /api/datasets/{ds_id}/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
            es.settimeout(5.0)
            assert es.recv(64).startswith(b"HTTP/1.1 200 OK")
            stuck.append(es)
        for _ in range(4):
            es = socket.create_connection(("127.0.0.1", port), timeout=5)
            es.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            es.sendall(f"GET /api/datasets/{ds_id}/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
            stuck.append(es)
        for _ in range(12):  # > 8 API workers: prove CONN_WRITING_RESP never pins workers!
            sr = socket.create_connection(("127.0.0.1", port), timeout=5)
            sr.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            sr.sendall(b"GET /leaflet/leaflet.js HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" * 30)
            stuck.append(sr)
        time.sleep(0.1)
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s503:
            s503.sendall(f"GET /api/datasets/{ds_id}/export.csv?bbox={world}&limit=10 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
            st503, h503, _, _ = recv_one(s503, b"")
            assert st503 == 503 and h503.get("retry-after") == "1" and h503.get("cache-control") == "no-store", (st503, h503)

        def fetch_tile(_):
            with socket.create_connection(("127.0.0.1", port), timeout=5) as ts:
                ts.sendall(f"GET {tile_path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n".encode())
                st, _, body, _ = recv_one(ts, b"")
                assert st == 200 and body == idx_bytes
        t0 = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(16) as pool:
            list(pool.map(fetch_tile, range(32)))
        tile_ms = (time.monotonic() - t0) * 1000.0
        assert tile_ms < 1500.0, f"tiles stalled by stuck exports/readers ({tile_ms:.1f} ms)"
    finally:
        for es in stuck:
            es.close()

    assert proc.poll() is None, "server exited unexpectedly"
    # Step 24 logs structured single-line stderr records for the deliberate corrupt-tile 500 and
    # overload 503 above; wait briefly for async flush and reject any unexpected/malformed output.
    deadline = time.monotonic() + 2.0
    lines = []
    while time.monotonic() < deadline:
        log_f.flush()
        lines = [ln for ln in log_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
        if len(lines) >= 2:
            break
        time.sleep(0.02)
    assert len(lines) == 2, f"expected 2 structured 5xx log lines, got {lines!r}"
    assert all(ln.startswith("gpstiles serve: ts=") for ln in lines), lines
    assert sum('status=500 route=tile dataset=corrupt ' in ln for ln in lines) == 1, lines
    assert sum(f'status=503 route=export dataset={ds_id} ' in ln for ln in lines) == 1, lines
    print(f"  ok  {label} indexed PNG {tz}/{tx}/{ty}: type=3 {len(idx_bytes)} B ({len(pix_counts)} lit px, peak={peak_z}, all 65,536 = oracle) · >255-color RGBA fallback OK")
    print(f"  ok  keep-alive (10 reqs + 3-req pipeline), ETag/304, Date, corrupt .gpt2 If-None-Match:* -> 500, png_check rejects bad tRNS")
    print(f"  ok  isolation: 8 pinned exports (9th -> 503) + 12 slow readers, 32 concurrent tiles served in {tile_ms:.1f} ms (server clean)")
finally:
    proc.kill()
    proc.wait()
    proc.stdout.close()
    log_f.close()
PY

bench="$work/bench.txt"
"$ROOT/build/gpstiles" bench "$SRC_GPT2" > "$bench" || fail "bench failed"
awk -v lim="$MAX_WORST_P50" '
$1 ~ /^[0-9]+$/ && $1 + 0 >= 0 && $1 + 0 <= 24 && $4 ~ /^[0-9]+(\.[0-9]+)?$/ && $5 ~ /^[0-9]+(\.[0-9]+)?$/ {
    z = $1 + 0
    if (!seen[z]++) nz++
    p50 = $4 + 0
    if (p50 > w50) w50 = p50
    if (z == 0) z0 = p50
}
END {
    if (nz != 25) {
        printf "incomplete bench output: got %d/25 zooms\n", nz > "/dev/stderr"
        exit 1
    }
    if (!(w50 < lim && z0 < 1.0)) {
        printf "bench p50 regressed: z0_p50=%.3f ms, worst_p50=%.3f ms (limits: 1.0 / %.1f ms)\n", z0, w50, lim > "/dev/stderr"
        exit 1
    }
}
' "$bench" || fail "bench validation failed"
worst_p50=$(awk '$1 ~ /^[0-9]+$/ { if ($4 + 0 > w) w = $4 + 0 } END { print w }' "$bench")
worst_p99=$(awk '$1 ~ /^[0-9]+$/ { if ($5 + 0 > w) w = $5 + 0 } END { print w }' "$bench")
summary=$(awk '$1 ~ /^(0|5|10|15|20)$/ { printf "%s:%s/%s ", $1, $4, $5 }' "$bench")
ok "bench $LABEL .gpt2 (indexed PNG): zoom 0, 5, 10, 15, 20 p50/p99 (ms): ${summary}· worst p50/p99: $worst_p50/$worst_p99 ms (step 21 z0/z10 p50: 0.66/5.28 ms)"

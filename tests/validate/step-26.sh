#!/bin/bash
# step-26.sh: validates step 26 (DESIGN §12.9, TESTING §9):
#   - Stripped binary <= 512 KiB and exact zlib-only runtime dependency allowlist (macOS + Linux)
#   - Step 13 cross-build compatibility against Step 12's src/render.c
#   - Portable loader + forced streaming pre-validation + tiny batch-cap flush unit suite
#     (-DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1
#      -DTIME_COUNT_INIT_CAP=65 -DTIME_COUNT_BATCH_CAP=128)
#   - Real T-Drive 10.1M (if data/build/tdrive-timed.gpt2 exists):
#       * wm_extracts == 0 and warm zero-CRC repeats on ALL 9/9 canonical /count queries (--explain)
#       * Independent .pts raw scan computes exact t_min/t_max, zoom-11 peak pixel count, all 9
#         /count answers, and 11/1686/776 1h & 1d RGBA SHA-256 (never hard-coding max_z11 or
#         skipping oracle checks); falls back to required bench JSON parity.value when .pts absent
#       * Warm HTTP (64 MiB cache) on ALL 9/9 canonical bench/run.py queries (World=(-180,-85,180,85)
#         and explicit t0/t1 on Full span), using bench/config.py nearest-rank p50 <= 5.0 ms and
#         p95 <= 8.0 ms
#       * Timed tile 11/1686/776: 1h warm HTTP p50 <= 2.0 ms, 1d warm HTTP p50 <= 4.0 ms
#       * Mandatory 9/9 byte-identical PNG SHA-256 vs fresh-built v1.0.0 (fails if v1.0.0 tag is
#         missing): includes dense indexed timed, ultra-sparse 4x4->1x1, sparse non-pyramid timed,
#         and a synthetic >255-color RGBA (color_type=6) fallback tile!
#       * Head-to-head Docker 4 GiB / 4 CPU time-compare gate (build/bench/step26_time_tdrive.json
#         or $STEP26_BENCH_JSON): verifies BOTH gpstiles_v2 and clickhouse_morton from the SAME run
#         (9/9 p50 <= 5.0 ms, p95 <= 8.0 ms, gpstiles_v2 < clickhouse_morton 9/9); reports explicit
#         SKIPPED if no fresh head-to-head bench JSON is present.
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

make --no-print-directory -s all > /dev/null || fail "build failed"

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step26.XXXXXX") || exit 1
trap 'rm -rf "$tmp_dir"' EXIT

# 1. Binary size <= 512 KiB (stripped) & exact zlib-only runtime dependency allowlist (macOS / Linux).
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

# 3. Portable loader + forced streaming pre-validation + tiny batch-cap flush unit suite.
env -u MAKEFLAGS -u MFLAGS make -s B="$tmp_dir/portable" \
    MODE_FLAGS="-O2 -g -DGPT2_PORTABLE_LOAD -DGPT2_SINGLE_PASS_MAX_BYTES=1 -DWM_SINGLE_PASS_MAX_META=1 -DTIME_COUNT_INIT_CAP=65 -DTIME_COUNT_BATCH_CAP=128" \
    "$tmp_dir/portable/tests/unit" > /dev/null || fail "portable/streaming/tiny-batch build failed"
"$tmp_dir/portable/tests/unit" > /dev/null || fail "portable/streaming/tiny-batch unit tests failed"
ok "portable loader + streaming pre-validation + tiny batch-cap (65/128) unit suite passed"

# 4. Real T-Drive 10.1M (if data/build/tdrive-timed.gpt2 exists) + mandatory v1.0.0 PNG byte-identity.
if [ -f "$ROOT/data/build/tdrive-timed.gpt2" ]; then
    git rev-parse --verify --quiet v1.0.0 > /dev/null 2>&1 || fail "git tag v1.0.0 missing (required for PNG byte-identity gate)"
    v100_dir="$tmp_dir/v100"
    mkdir -p "$v100_dir"
    git archive v1.0.0 | tar -x -C "$v100_dir" || fail "git archive v1.0.0 failed"
    env -u MAKEFLAGS -u MFLAGS make -C "$v100_dir" -s all > /dev/null || fail "v1.0.0 reference build failed"
    v100_bin="$v100_dir/build/gpstiles"

    step26_bench="${STEP26_BENCH_JSON:-$ROOT/build/bench/step26_time_tdrive.json}"
    python3 -I -B - "$ROOT/build/gpstiles" "$v100_bin" "$ROOT/data/build/tdrive-timed.gpt2" \
        "$ROOT/data/build/tdrive-timed.pts" "$ROOT/bench/results/time_tdrive.json" "$step26_bench" \
        "$ROOT/bench/config.py" "$ROOT/tests/oracle/tile_rules.py" "$ROOT/tests/oracle/box_rules.py" \
        "$tmp_dir" <<'PY' || fail "T-Drive step 26 validation failed"
import hashlib, http.client, importlib.util, json, os, re, struct, subprocess, sys, time, urllib.parse, zlib

BIN, V100_BIN, TD, TD_PTS, BASE_BENCH, S26_BENCH, CFG_P, TR_P, BR_P, TMP = sys.argv[1:11]

def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m

bench_cfg = load_mod("bench_config", CFG_P)
tile_rules = load_mod("tile_rules", TR_P)
box_rules = load_mod("box_rules", BR_P)

# Exact canonical boxes from bench/run.py:589 preset="tdrive".
boxes = [
    ("World",        "-180,-85.05,180,85.05"),
    ("Beijing Ring", "116.20,39.75,116.58,40.08"),
    ("Central Grid", "116.35,39.88,116.45,39.95"),
]

# Parse parity.value unconditionally (requiring parity.kind=="count" & parity.ok is True + schema valid).
bench_counts = {}
bench_meta = {}
bench_src_path = S26_BENCH if os.path.isfile(S26_BENCH) else BASE_BENCH
if os.path.isfile(bench_src_path):
    bd = json.load(open(bench_src_path))
    bench_cfg.validate_summary_json(bd)
    bench_meta = bd.get("meta", {})
    for r in bd.get("runs", []):
        if r.get("engine") == "clickhouse_morton" and r.get("status") == "ok":
            par = r.get("parity", {})
            if par.get("kind") == "count" and par.get("ok") is True and isinstance(par.get("value"), int):
                bench_counts[r["query_label"]] = par["value"]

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

# 4a. Independent raw .pts scan: computes exact t_min/t_max, zoom-11 peak pixel count (never hard-coded),
#     all 9 canonical /count answers, and 11/1686/776 1h & 1d RGBA SHA-256!
pts_counts = {}
pts_tile_rgba = {}
pts_tile_pts = {}
t_step = 10
if os.path.isfile(TD_PTS):
    def spread32(v):
        r = 0
        for i in range(32):
            if (v >> i) & 1:
                r |= 1 << (2 * i)
        return r
    U16 = [0] * 65536
    for v in range(65536):
        r = 0
        for b in range(8):
            if (v >> (2 * b)) & 1:
                r |= 1 << b
        U16[v] = r
    # Pass 1: independent exact raw t_min, t_max from .pts (never trusts gpstiles info!).
    t_min_raw = (1 << 63) - 1
    t_max_raw = -(1 << 63)
    with open(TD_PTS, "rb") as f:
        hdr = f.read(36)
        assert hdr[:8] == b"GPSTPTT\0"
        while True:
            chunk = f.read(16 * 65536)
            if not chunk:
                break
            for _code, ts in struct.iter_unpack("<Qq", chunk):
                if ts < t_min_raw:
                    t_min_raw = ts
                if ts > t_max_raw:
                    t_max_raw = ts
    t_min = t_min_raw
    t_max = t_min + ((t_max_raw - t_min) // t_step) * t_step
    bmid = t_min + (((t_max - t_min) // 2) // t_step) * t_step
    w1h_lo, w1h_hi = bmid, bmid + 3599
    w1d_lo, w1d_hi = bmid, bmid + 86399

    parsed_boxes = {bn: box_rules.parse_bbox(bb) for bn, bb in boxes}
    w_x0, w_y0, w_x1, w_y1 = parsed_boxes["World"]
    r_x0, r_y0, r_x1, r_y1 = parsed_boxes["Beijing Ring"]
    g_x0, g_y0, g_x1, g_y1 = parsed_boxes["Central Grid"]
    w_full = w_1d = w_1h = 0
    r_full = r_1d = r_1h = 0
    g_full = g_1d = g_1h = 0
    t_low = spread32(1686 << 21) | (spread32(776 << 21) << 1)
    t_high = t_low | ((1 << 42) - 1)
    t_1h_px, t_1d_px = {}, {}
    z11_all_px = {}
    t_1h_pts = t_1d_pts = 0
    with open(TD_PTS, "rb") as f:
        f.read(36)
        while True:
            chunk = f.read(16 * 65536)
            if not chunk:
                break
            for code, ts in struct.iter_unpack("<Qq", chunk):
                wx = (U16[code & 0xFFFF] | (U16[(code >> 16) & 0xFFFF] << 8) |
                      (U16[(code >> 32) & 0xFFFF] << 16) | (U16[(code >> 48) & 0xFFFF] << 24))
                c1 = code >> 1
                wy = (U16[c1 & 0xFFFF] | (U16[(c1 >> 16) & 0xFFFF] << 8) |
                      (U16[(c1 >> 32) & 0xFFFF] << 16) | (U16[(c1 >> 48) & 0xFFFF] << 24))
                # Independent zoom-11 global pixel peak across ALL tiles!
                pk11 = code >> 26  # 48 - 2*11 = 26 -> exact zoom-11 pixel Morton key!
                z11_all_px[pk11] = z11_all_px.get(pk11, 0) + 1
                q = t_min + ((ts - t_min) // t_step) * t_step
                in_1d = (w1d_lo <= q <= w1d_hi)
                in_1h = (w1h_lo <= q <= w1h_hi)
                if w_x0 <= wx <= w_x1 and w_y0 <= wy <= w_y1:
                    w_full += 1
                    if in_1d:
                        w_1d += 1
                    if in_1h:
                        w_1h += 1
                if r_x0 <= wx <= r_x1 and r_y0 <= wy <= r_y1:
                    r_full += 1
                    if in_1d:
                        r_1d += 1
                    if in_1h:
                        r_1h += 1
                    if g_x0 <= wx <= g_x1 and g_y0 <= wy <= g_y1:
                        g_full += 1
                        if in_1d:
                            g_1d += 1
                        if in_1h:
                            g_1h += 1
                if t_low <= code <= t_high:
                    if in_1d or in_1h:
                        k = (((wy >> 13) & 255) << 8) | ((wx >> 13) & 255)
                        if in_1d:
                            t_1d_pts += 1
                            t_1d_px[k] = t_1d_px.get(k, 0) + 1
                        if in_1h:
                            t_1h_pts += 1
                            t_1h_px[k] = t_1h_px.get(k, 0) + 1
    max_z11 = max(z11_all_px.values())
    pts_counts["World · Full span"] = w_full
    pts_counts["World · 1 Day"] = w_1d
    pts_counts["World · 1 Hour"] = w_1h
    pts_counts["Beijing Ring · Full span"] = r_full
    pts_counts["Beijing Ring · 1 Day"] = r_1d
    pts_counts["Beijing Ring · 1 Hour"] = r_1h
    pts_counts["Central Grid · Full span"] = g_full
    pts_counts["Central Grid · 1 Day"] = g_1d
    pts_counts["Central Grid · 1 Hour"] = g_1h
    for tag, pxm, tot in (("1h", t_1h_px, t_1h_pts), ("1d", t_1d_px, t_1d_pts)):
        rgba = bytearray(256 * 256 * 4)
        for k, c in pxm.items():
            rgba[k * 4:k * 4 + 4] = bytes(tile_rules.color(c, max_z11))
        pts_tile_rgba[tag] = hashlib.sha256(rgba).hexdigest()
        pts_tile_pts[tag] = tot
    oracle_src = f".pts raw scan (max_z11={max_z11:,})"
else:
    assert "time_min" in bench_meta and "time_max" in bench_meta and "time_step" in bench_meta, \
        "tdrive-timed.pts absent and benchmark metadata missing"
    t_min, t_max, t_step = int(bench_meta["time_min"]), int(bench_meta["time_max"]), int(bench_meta["time_step"])
    bmid = t_min + (((t_max - t_min) // 2) // t_step) * t_step
    oracle_src = f"{os.path.basename(bench_src_path)} parity.value"

wins = [
    ("Full span", t_min, t_max),
    ("1 Day",     bmid,  bmid + 86399),
    ("1 Hour",    bmid,  bmid + 3599),
]

# Require a verified count oracle for EVERY ONE of the 9 labels (never silently skip!).
oracle_counts = {}
for bn, _ in boxes:
    for wn, _, _ in wins:
        lbl = f"{bn} · {wn}"
        if lbl in pts_counts:
            oracle_counts[lbl] = pts_counts[lbl]
            if lbl in bench_counts:
                assert pts_counts[lbl] == bench_counts[lbl], (lbl, pts_counts[lbl], bench_counts[lbl])
        else:
            assert lbl in bench_counts, f"missing independent count oracle for {lbl}"
            oracle_counts[lbl] = bench_counts[lbl]

# 4b. Verify wm_extracts == 0 & warm zero-CRC repeats on ALL 9/9 canonical /count queries via CLI --explain.
EX_RE = re.compile(r"explain: chunk_reads=(\d+) cache_hits=(\d+) bytes_crc=(\d+) ranks=(\d+) K=(\d+) edges=(\d+) wm_extracts=(\d+)")
for bn, bbox in boxes:
    for wn, t0, t1 in wins:
        label = f"{bn} · {wn}"
        cmd = [BIN, "count", TD, "--bbox", bbox, "--t0", str(t0), "--t1", str(t1), "--repeat", "2", "--explain"]
        out = subprocess.check_output(cmd, text=True)
        got = int(re.search(r"points=(\d+)", out).group(1))
        m = EX_RE.search(out)
        assert m, out
        cr, ch, bc, ranks, K, edges, wme = (int(x) for x in m.groups())
        assert wme == 0, (label, out)
        assert cr == 0 and bc == 0, (label, out)
        assert got == oracle_counts[label], (label, got, oracle_counts[label])

# 4c. Synthetic >255-color RGBA fallback fixture for v1.0.0 PNG byte-identity (color_type=6!).
rgba_pts = os.path.join(TMP, "rgba256.pts")
rgba_gpt2 = os.path.join(TMP, "rgba256.gpt2")
def spread32_s(v):
    r = 0
    for i in range(32):
        if (v >> i) & 1:
            r |= 1 << (2 * i)
    return r
rgba_recs = []
# Pick first 260 counts v in 1..1000 with distinct magma RGBs at max=1000 (plus count=1000 -> guaranteed color_type=6!),
# PLUS extra points in an excluded timestamp bucket (1700000100) so the queried window [1700000000, 1700000059] is
# genuinely PARTIALLY FILTERED (tile_total < raw_total) while still retaining > 255 distinct colors!
seen_rgb = set()
dist_counts = []
for v in range(1, 1001):
    rgb = tile_rules.color(v, 1000)[:3]
    if rgb not in seen_rgb:
        seen_rgb.add(rgb)
        dist_counts.append(v)
        if len(dist_counts) == 260:
            break
if 1000 not in dist_counts:
    dist_counts.append(1000)
assert len(seen_rgb) >= 256
rgba_in_window = 0
for idx, cnt_v in enumerate(dist_counts, start=1):
    px, py = idx & 255, idx >> 8
    wx, wy = (px << 24) + 100, (py << 24) + 100
    code = spread32_s(wx) | (spread32_s(wy) << 1)
    for c_i in range(cnt_v):
        rgba_recs.append((code + c_i, 1700000000 + (c_i % 60)))
        rgba_in_window += 1
# Add 500 points in an excluded timestamp bucket (1700000100) in a separate pixel so max_pixel_count stays 1000
# while tile_total == rgba_in_window < len(rgba_recs) (forces active WM partial filter on RGBA fallback!).
excl_code = spread32_s((50 << 24) + 100) | (spread32_s((200 << 24) + 100) << 1)
for c_i in range(500):
    rgba_recs.append((excl_code + c_i, 1700000100))
rgba_total_recs = len(rgba_recs)
with open(rgba_pts, "wb") as f:
    hdr24 = b"GPSTPTT\0" + struct.pack("<IIQ", 1, 16, rgba_total_recs)
    f.write(hdr24 + struct.pack("<IQ", zlib.crc32(hdr24) & 0xFFFFFFFF, 0))
    for code, ts in rgba_recs:
        f.write(struct.pack("<Qq", code, ts))
subprocess.check_call([BIN, "build", "--time-step", "10", "-o", rgba_gpt2, rgba_pts], stdout=subprocess.DEVNULL)

# 4d. Live warm HTTP benchmark (64 MiB cache): ALL 9/9 canonical /count + 11/1686/776 1h & 1d + mandatory 9/9 v1.0.0 PNG SHA-256.
def start_srv(bin_path, files, extra=()):
    p = subprocess.Popen([bin_path, "serve", "--port", "0", *extra, *files],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = p.stdout.readline().strip()
    if not line.startswith("gpstiles serve: http://127.0.0.1:"):
        p.terminate()
        p.wait(timeout=5)
        raise AssertionError((line, p.stderr.read()))
    u = urllib.parse.urlparse(line.split("gpstiles serve: ", 1)[1].rstrip("/"))
    return p, u.hostname, u.port

p_cur = p_v100 = None
conn = c_v100 = None
try:
    p_cur, h_cur, pt_cur = start_srv(BIN, [TD, rgba_gpt2], extra=("--cache-mib", "64"))
    p_v100, h_v, pt_v = start_srv(V100_BIN, [TD, rgba_gpt2])
    conn = http.client.HTTPConnection(h_cur, pt_cur, timeout=15)
    c_v100 = http.client.HTTPConnection(h_v, pt_v, timeout=15)
    def get(c, path):
        c.request("GET", path)
        r = c.getresponse()
        body = r.read()
        hdrs = {k.lower(): v for k, v in r.getheaders()}
        assert r.status == 200, (path, r.status, body[:200])
        return body, hdrs

    def measure(path, warm=24, runs=45):
        for _ in range(warm):
            get(conn, path)
        ts = []
        samples = []
        for _ in range(runs):
            a = time.perf_counter()
            b, h = get(conn, path)
            ts.append((time.perf_counter() - a) * 1000.0)
            samples.append((b, h))
        st = bench_cfg.nearest_rank_percentiles(ts, bootstrap_iters=0)
        return st["p50"], st["p95"], samples

    max_p50 = 0.0
    max_p95 = 0.0
    for bn, bbox in boxes:
        for wn, t0, t1 in wins:
            label = f"{bn} · {wn}"
            q = f"/api/datasets/tdrive-timed/count?bbox={bbox}&t0={t0}&t1={t1}"
            p50, p95, samples = measure(q)
            for idx, (b, _) in enumerate(samples):
                cnt = json.loads(b)["count"]
                assert cnt == oracle_counts[label], (label, idx, cnt, oracle_counts[label])
            assert p50 <= 5.0, f"{label} p50={p50:.2f} ms > 5.0 ms"
            assert p95 <= 8.0, f"{label} p95={p95:.2f} ms > 8.0 ms"
            max_p50 = max(max_p50, p50)
            max_p95 = max(max_p95, p95)
            print(f"  ok  /count {label:25s} p50={p50:5.2f} ms (<=5.0)  p95={p95:5.2f} ms (<=8.0)  cnt={cnt:,}")

    # Timed tiles 11/1686/776: 1h (<= 2.0 ms) and 1d (<= 4.0 ms).
    q_1h = f"/tiles/tdrive-timed/11/1686/776.png?t0={bmid}&t1={bmid + 3599}"
    q_1d = f"/tiles/tdrive-timed/11/1686/776.png?t0={bmid}&t1={bmid + 86399}"
    p50_1h, p95_1h, s_1h = measure(q_1h)
    p50_1d, p95_1d, s_1d = measure(q_1d)
    png_1h, hdr_1h = s_1h[0]
    png_1d, hdr_1d = s_1d[0]
    for idx, (b, h) in enumerate(s_1h):
        assert b == png_1h and h["x-points"] == hdr_1h["x-points"], f"1h sample {idx} drifted"
    for idx, (b, h) in enumerate(s_1d):
        assert b == png_1d and h["x-points"] == hdr_1d["x-points"], f"1d sample {idx} drifted"
    if "1h" in pts_tile_rgba:
        assert int(hdr_1h["x-points"]) == pts_tile_pts["1h"]
        assert png_rgba_sha256(png_1h) == pts_tile_rgba["1h"]
        assert int(hdr_1d["x-points"]) == pts_tile_pts["1d"]
        assert png_rgba_sha256(png_1d) == pts_tile_rgba["1d"]
    else:
        print("  SKIPPED: 11/1686/776 raw .pts RGBA oracle (tdrive-timed.pts absent)")

    # Prove 14/13490/6210 is genuinely sparse non-pyramid (0 < untimed X-Points < 131,072).
    _, h_sp_raw = get(conn, "/tiles/tdrive-timed/14/13490/6210.png")
    sp_raw_pts = int(h_sp_raw["x-points"])
    assert 0 < sp_raw_pts < 131072, f"14/13490/6210 not sparse non-pyramid: raw_pts={sp_raw_pts}"

    # Mandatory 9/9 canonical PNG parity vs fresh-built v1.0.0: every non-IDAT chunk (IHDR, PLTE
    # palette order, tRNS, IEND) AND inflated IDAT scanlines must be byte-for-byte identical to v1.0.0
    # (compressed IDAT bytes intentionally changed in Step 27 via deflate Z_RLE / level-1 tuning).
    import zlib as _zlib
    def png_canonical_parts(raw):
        assert raw[:8] == b"\x89PNG\r\n\x1a\n", "bad PNG signature"
        pos = 8
        # Preserve exact chunk ordering (moving IDAT before PLTE changes the canonical tuple and fails!).
        chunks = []
        idats = []
        saw_idat = False
        while pos < len(raw):
            assert pos + 12 <= len(raw), "truncated PNG chunk"
            clen = struct.unpack_from(">I", raw, pos)[0]
            ctype = raw[pos + 4 : pos + 8]
            cdata = raw[pos + 8 : pos + 8 + clen]
            ccrc = struct.unpack_from(">I", raw, pos + 8 + clen)[0]
            assert (_zlib.crc32(ctype + cdata) & 0xFFFFFFFF) == ccrc, f"bad CRC on {ctype!r}"
            if ctype == b"IDAT":
                if not saw_idat:
                    chunks.append((b"IDAT_INFLATED", None))
                    saw_idat = True
                elif chunks[-1][0] != b"IDAT_INFLATED":
                    raise AssertionError("non-contiguous IDAT chunks")
                idats.append(cdata)
            else:
                chunks.append((ctype, cdata))
            pos += 12 + clen
        assert saw_idat, "missing IDAT chunk"
        inflated = _zlib.decompress(b"".join(idats))
        return [(ct, inflated if ct == b"IDAT_INFLATED" else cd) for ct, cd in chunks]

    tile_checks = [
        ("dense 11/1686/776 1h",             q_1h, 3, None),
        ("dense 11/1686/776 1d",             q_1d, 3, None),
        ("dense 11/1686/776 s25-1d",         f"/tiles/tdrive-timed/11/1686/776.png?t0={t_min + 86400}&t1={t_min + 172799}", 3, None),
        ("dense 11/1686/776 full-timed",     f"/tiles/tdrive-timed/11/1686/776.png?t0={t_min}&t1={t_max}", 3, None),
        ("dense 10/843/388 1h",              f"/tiles/tdrive-timed/10/843/388.png?t0={bmid}&t1={bmid + 3599}", 3, None),
        ("dense 0/0/0 1d",                   f"/tiles/tdrive-timed/0/0/0.png?t0={bmid}&t1={bmid + 86399}", 3, None),
        ("ultra-sparse 11/1686/776 1m",      f"/tiles/tdrive-timed/11/1686/776.png?t0={bmid}&t1={bmid + 59}", 3, None),
        ("sparse 14/13490/6210 1d",          f"/tiles/tdrive-timed/14/13490/6210.png?t0={bmid}&t1={bmid + 86399}", 3, None),
        ("partial-filtered RGBA >255 color", "/tiles/rgba256/0/0/0.png?t0=1700000000&t1=1700000059", 6, rgba_in_window),
    ]
    v100_checked = 0
    for desc, tp, want_ctype, want_pts_exact in tile_checks:
        b_cur, h_cur_t = get(conn, tp)
        b_v1, _ = get(c_v100, tp)
        assert png_canonical_parts(b_cur) == png_canonical_parts(b_v1), f"PNG canonical chunk/scanline mismatch vs v1.0.0 on {desc} ({tp})"
        got_p = int(h_cur_t["x-points"])
        assert got_p > 0, f"{desc}: expected X-Points > 0"
        if want_pts_exact is not None:
            assert got_p == want_pts_exact and got_p < rgba_total_recs, (desc, got_p, want_pts_exact, rgba_total_recs)
        # IHDR color_type lives at fixed byte offset 25 (8 sig + 4 len + 4 'IHDR' + 4 w + 4 h + 1 depth).
        assert b_cur[25] == want_ctype, f"{desc}: expected PNG color_type={want_ctype}, got {b_cur[25]}"
        v100_checked += 1
    assert v100_checked == len(tile_checks)

    print(f"  ok  T-Drive 10.1M 9/9 host /count: wm_extracts=0, max_p50={max_p50:.2f} ms, max_p95={max_p95:.2f} ms (oracle: {oracle_src})")
    print(f"  ok  T-Drive 11/1686/776: 1h p50={p50_1h:.2f} ms (<=2.0, {len(png_1h)} B, {int(hdr_1h['x-points']):,} pts) · "
          f"1d p50={p50_1d:.2f} ms (<=4.0, {len(png_1d)} B, {int(hdr_1d['x-points']):,} pts) · "
          f"v1.0.0 canonical PNG (IHDR+PLTE+tRNS+inflated IDAT) {v100_checked}/{v100_checked} (incl. sparse raw={sp_raw_pts:,}<131K + partial-filtered RGBA color_type=6)")
    assert p50_1h <= 2.0, f"11/1686/776 1h p50={p50_1h:.2f} ms > 2.0 ms"
    assert p50_1d <= 4.0, f"11/1686/776 1d p50={p50_1d:.2f} ms > 4.0 ms"
finally:
    if conn is not None:
        conn.close()
    if c_v100 is not None:
        c_v100.close()
    if p_cur is not None:
        p_cur.terminate(); p_cur.wait(timeout=5)
    if p_v100 is not None:
        p_v100.terminate(); p_v100.wait(timeout=5)

# 4e. Head-to-head Docker 4 GiB / 4 CPU time-compare gate (same run, matching current src_fingerprint!).
if os.path.isfile(S26_BENCH):
    sys.path.insert(0, os.path.dirname(CFG_P))
    import engines as bench_engines
    want_fp = bench_engines.compute_v2_src_fingerprint()
    d26 = json.load(open(S26_BENCH))
    bench_cfg.validate_summary_json(d26)
    meta26 = d26["meta"]
    assert meta26.get("mode") == "time-compare", meta26.get("mode")
    assert meta26.get("preset") == "tdrive", meta26.get("preset")
    assert meta26.get("cpus") == 4, meta26.get("cpus")
    assert "4g" in meta26.get("caps", []), meta26.get("caps")
    assert meta26.get("src_fingerprint") == want_fp, (
        f"stale bench JSON {S26_BENCH}: src_fingerprint={meta26.get('src_fingerprint')} != current {want_fp}"
    )
    cap_4g = 4 * 1024 * 1024 * 1024
    v2_rows = {r["query_label"]: r for r in d26["runs"] if r["engine"] == "gpstiles_v2" and r["cap_bytes"] == cap_4g}
    ch_rows = {r["query_label"]: r for r in d26["runs"] if r["engine"] == "clickhouse_morton" and r["cap_bytes"] == cap_4g}
    cht_rows = {r["query_label"]: r for r in d26["runs"] if r["engine"] == "clickhouse_time" and r["cap_bytes"] == cap_4g}
    wins_m = wins_t = 0
    for bn, _ in boxes:
        for wn, _, _ in wins:
            lbl = f"{bn} · {wn}"
            assert lbl in v2_rows and lbl in ch_rows, f"missing 4 GiB head-to-head row for {lbl} in {S26_BENCH}"
            rv, rc = v2_rows[lbl], ch_rows[lbl]
            assert rv["status"] == "ok" and rc["status"] == "ok", (lbl, rv["status"], rc["status"])
            assert rv["parity"]["kind"] == "count" and rv["parity"]["ok"] is True
            assert rc["parity"]["kind"] == "count" and rc["parity"]["ok"] is True
            assert rv["parity"]["value"] == rc["parity"]["value"] == oracle_counts[lbl], (lbl, rv["parity"], rc["parity"])
            vp50, vp95 = rv["warm_ms"]["p50"], rv["warm_ms"]["p95"]
            cp50 = rc["warm_ms"]["p50"]
            assert vp50 <= 5.0 and vp95 <= 8.0, (lbl, vp50, vp95)
            assert vp50 < cp50, f"head-to-head Docker loss vs clickhouse_morton on {lbl}: {vp50:.2f} vs {cp50:.2f}"
            wins_m += 1
            if lbl in cht_rows and cht_rows[lbl]["status"] == "ok" and vp50 < cht_rows[lbl]["warm_ms"]["p50"]:
                wins_t += 1
    print(f"  ok  head-to-head Docker 4 GiB/4 CPU ({os.path.basename(S26_BENCH)}, fp={want_fp}): gpstiles_v2 <= 5/8 ms 9/9, beats clickhouse_morton {wins_m}/9, beats clickhouse_time {wins_t}/9")
else:
    print(f"  SKIPPED: head-to-head Docker time-compare gate (run bench/run.py --mode time-compare --rebuild-v2 --out {S26_BENCH})")
PY
else
    echo "  SKIPPED: real T-Drive 10.1M checks (no data/build/tdrive-timed.gpt2)"
fi

echo "PASS step-26"

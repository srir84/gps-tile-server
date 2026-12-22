#!/bin/bash
# step-21.sh: validates step 21 (DESIGN §12.8): optional Wavelet-Matrix time index on real T-Drive
# (fallback 320k Beijing timed fixture when data/raw/tdrive_txt is absent): timed import, 1-run vs
# --mem 1M streaming WM byte parity, independent raw-CSV Python oracle across multiple windows &
# disjoint partitions, unfiltered parity, zero-mmap after filtered queries, corrupt WM HTTP 500,
# bench --t0 --t1, and headless Chrome Time Slider screenshot (build/validate/step-21.png).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"

(cd "$ROOT" && make --no-print-directory -s all > /dev/null) || fail "build failed"

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step21.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

has_tdrive_txt() {
    local f
    for f in "$ROOT/data/raw/tdrive_txt"/*.txt; do
        [ -f "$f" ] && [ -r "$f" ] && return 0
    done
    return 1
}

if has_tdrive_txt; then
    mkdir -p "$ROOT/build/validate"
    SRC_MODE="tdrive"
    RAW_DIR="$ROOT/data/raw/tdrive_txt"
    TIMED_PTS="$ROOT/build/validate/tdrive-timed.pts"
    TIMED_GPT2="$ROOT/build/validate/tdrive-timed.gpt2"
    tdrive_gpt
    V1_GPT="$TDRIVE_GPT"
    if [ ! -f "$TIMED_PTS" ] || [ "$ROOT/build/gpstiles" -nt "$TIMED_PTS" ]; then
        (cd "$ROOT" && build/gpstiles import --time-col 2 --lon-col 3 --lat-col 4 \
            -o build/validate/tdrive-timed.pts data/raw/tdrive_txt/*.txt) > "$work/import.out" ||
            fail "T-Drive timed import failed"
    fi
    LABEL="T-Drive (10,064,891 pts)"
else
    echo "  SKIPPED (T-Drive): no data/raw/tdrive_txt; validating on 320,000-point timed Beijing fixture"
    SRC_MODE="fixture"
    RAW_DIR="$work/raw"
    mkdir -p "$RAW_DIR"
    python3 -I -B - "$RAW_DIR/fixture.txt" <<'PY' || fail "failed to synthesize timed fixture"
import datetime, random, sys
rng = random.Random(21)
base = datetime.datetime(2008, 2, 2, 0, 0, 0, tzinfo=datetime.timezone.utc)
with open(sys.argv[1], "w", encoding="utf-8") as f:
    for i in range(320000):  # 320k * 4 B = 1.28 MiB > --mem 1M -> guarantees streaming WM path
        off = rng.randrange(0, 7 * 86400)
        dt = base + datetime.timedelta(seconds=off)
        if i < 20:
            lon, lat = 116.35, 39.90
        else:
            lon = 116.20 + rng.random() * 0.40
            lat = 39.75 + rng.random() * 0.35
        f.write(f"{i % 100},{dt.strftime('%Y-%m-%d %H:%M:%S')},{lon:.6f},{lat:.6f}\n")
PY
    TIMED_PTS="$work/fixture-timed.pts"
    TIMED_GPT2="$work/fixture-timed.gpt2"
    UNTIMED_PTS="$work/fixture-untimed.pts"
    V1_GPT="$work/fixture.gpt"
    "$ROOT/build/gpstiles" import --time-col 2 --lon-col 3 --lat-col 4 \
        -o "$TIMED_PTS" "$RAW_DIR/fixture.txt" > "$work/import.out" || fail "fixture timed import failed"
    "$ROOT/build/gpstiles" import --lon-col 3 --lat-col 4 \
        -o "$UNTIMED_PTS" "$RAW_DIR/fixture.txt" > /dev/null || fail "fixture untimed import failed"
    "$ROOT/build/gpstiles" build -o "$V1_GPT" "$UNTIMED_PTS" > /dev/null || fail "fixture v1 build failed"
    LABEL="320k timed fixture"
fi

# 1. Build timed .gpt2 (1-run / default mem) and --mem 1M (multi-run + streaming WM) and verify byte identity.
TIMED_MANY="$work/timed-many.gpt2"
"$ROOT/build/gpstiles" build -o "$TIMED_GPT2" "$TIMED_PTS" > "$work/build_1.out" || fail "timed .gpt2 build failed"
if [ "$(uname -s)" = "Darwin" ] && [ -x /usr/bin/time ]; then
    /usr/bin/time -l "$ROOT/build/gpstiles" build --mem 1M --tmp "$work" -o "$TIMED_MANY" "$TIMED_PTS" \
        > "$work/build_m.out" 2> "$work/build_m.time" || fail "timed --mem 1M build failed"
    peak=$(awk '/maximum resident set size/ {print $1}' "$work/build_m.time")
    [ -n "$peak" ] && [ "$peak" -lt $((32 * 1024 * 1024)) ] ||
        fail "timed --mem 1M peaked at $peak bytes (limit 32 MiB)"
    rss_note=" · --mem 1M peak $((peak / 1024 / 1024)) MiB < 32 MiB"
else
    "$ROOT/build/gpstiles" build --mem 1M --tmp "$work" -o "$TIMED_MANY" "$TIMED_PTS" \
        > "$work/build_m.out" || fail "timed --mem 1M build failed"
    rss_note=""
fi
cmp -s "$TIMED_GPT2" "$TIMED_MANY" || fail "timed 1-run and --mem 1M builds differ"
timed_bytes=$(wc -c < "$TIMED_GPT2" | tr -d ' ')
ok "$LABEL timed .gpt2 built: $(cat "$work/build_1.out") (== --mem 1M $(cat "$work/build_m.out")${rss_note}) · ${timed_bytes} B"

# 2. Independent raw-CSV Python oracle + CLI/HTTP parity (including decoded 256x256 RGBA PNG
#    pixels) + disjoint partition sum + zero-mmap after filtered query + live RSS + corrupt WM 500
#    + current-run headless Chrome Time Slider screenshot.
SCREENSHOT="$ROOT/build/validate/step-21.png"
mkdir -p "$ROOT/build/validate"
rm -f "$SCREENSHOT"
python3 -I -B - "$ROOT/build/gpstiles" "$V1_GPT" "$TIMED_GPT2" "$RAW_DIR" "$work" "$SCREENSHOT" "$ROOT" <<'PY' || fail "step 21 validation failed"
import calendar, csv, glob, heapq, http.client, importlib.util, io, json, math, os, pathlib, platform, select, struct, subprocess, sys, time, zlib

gpstiles_bin = sys.argv[1]
v1_path = pathlib.Path(sys.argv[2])
v2_path = pathlib.Path(sys.argv[3])
raw_dir = pathlib.Path(sys.argv[4])
work = pathlib.Path(sys.argv[5])
screenshot_path = pathlib.Path(sys.argv[6])
repo_root = pathlib.Path(sys.argv[7])

spec_box = importlib.util.spec_from_file_location("box_rules", repo_root / "tests/oracle/box_rules.py")
box_rules = importlib.util.module_from_spec(spec_box)
spec_box.loader.exec_module(box_rules)

spec_tile = importlib.util.spec_from_file_location("tile_rules", repo_root / "tests/oracle/tile_rules.py")
tile_rules = importlib.util.module_from_spec(spec_tile)
spec_tile.loader.exec_module(tile_rules)

spec_gpt = importlib.util.spec_from_file_location("gpt_rules", repo_root / "tests/oracle/gpt_rules.py")
gpt_rules = importlib.util.module_from_spec(spec_gpt)
spec_gpt.loader.exec_module(gpt_rules)

spec_exp = importlib.util.spec_from_file_location("test_export", repo_root / "tests/e2e/test_export.py")
export_mod = importlib.util.module_from_spec(spec_exp)
spec_exp.loader.exec_module(export_mod)

spec_br = importlib.util.spec_from_file_location("browser", repo_root / "tests/e2e/browser.py")
browser = importlib.util.module_from_spec(spec_br)
spec_br.loader.exec_module(browser)

def decode_png_raw(png_bytes):
    w, h, rows = tile_rules.decode_png(png_bytes)
    assert (w, h) == (256, 256), (w, h)
    out = bytearray()
    for row in rows:
        out.append(0)
        for rgba in row:
            out.extend(rgba)
    return bytes(out)

def oracle_rgba(pixel_counts, max_pixel_z):
    out = bytearray()
    for py in range(256):
        out.append(0)
        row_off = py * 256
        for px in range(256):
            out.extend(tile_rules.color(pixel_counts[row_off + px], max_pixel_z))
    return bytes(out)

def run(*args):
    return subprocess.run([gpstiles_bin, *map(str, args)], capture_output=True, text=True, timeout=120)

def kv(text):
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)

info1 = kv(run("info", v1_path).stdout)
info2 = kv(run("info", v2_path).stdout)
for k in ("points", "bounds", "view", "max_pixel"):
    assert info1[k] == info2[k], (k, info1[k], info2[k])
for k in ("time_min", "time_max", "time_step", "time_bits"):
    assert k in info2 and k not in info1, (k, info1, info2)

t_epoch = int(info2["time_min"])
t_max = int(info2["time_max"])
t_step = int(info2["time_step"])
t_bits = int(info2["time_bits"])
max_bucket = (t_max - t_epoch) // t_step
total_points = int(info2["points"])

# Pick 3 meaningful windows + 2-way disjoint partition split across the dataset's time span.
span = max(t_max - t_epoch, t_step)
mid = t_epoch + (span // 2)
w_day1 = (t_epoch, min(t_epoch + 86400 - 1, t_max))
w_rush = (t_epoch + min(3600 * 10, span // 3), t_epoch + min(3600 * 11 - 1, span // 3 + 3599))
w_tail = (mid + 1, t_max)
w_head = (t_epoch, mid)
windows = [("day1", *w_day1), ("1h_rush", *w_rush), ("head", *w_head), ("tail", *w_tail)]

def filter_buckets(t0, t1):
    if t1 < t_epoch:
        return None
    lo = 0 if t0 <= t_epoch else (t0 - t_epoch + t_step - 1) // t_step
    if lo > max_bucket:
        return None
    hi = min((t1 - t_epoch) // t_step, max_bucket)
    return (lo, hi) if lo <= hi else None

win_ranges = {name: filter_buckets(t0, t1) for name, t0, t1 in windows}

# Independent raw-CSV scan directly from the source text files (never gpstiles's own output!).
# Counts: total valid points, raw min/max timestamp, tile 10/843/388 (Beijing) per window,
# world tile 0/0/0 per window, and Beijing central box per window.
bj_bbox_str = "116.30,39.85,116.45,39.96"
bj_box = box_rules.parse_bbox(bj_bbox_str)
MAX_LAT = 85.05112877980659

def parse_iso_utc(s):
    # YYYY-MM-DD HH:MM:SS (T-Drive / fixture)
    y = int(s[0:4]); mo = int(s[5:7]); d = int(s[8:10])
    h = int(s[11:13]); mi = int(s[14:16]); sc = int(s[17:19])
    return calendar.timegm((y, mo, d, h, mi, sc, 0, 0, 0))

raw_files = sorted(glob.glob(str(raw_dir / "*.txt")))
assert raw_files, f"no txt files in {raw_dir}"

raw_valid = 0
raw_tmin = None
raw_tmax = None
world_cnt = {name: 0 for name, _, _ in windows}
tile10_cnt = {name: 0 for name, _, _ in windows}
tile10_px = {name: [0] * (256 * 256) for name, _, _ in windows}
box_cnt = {name: 0 for name, _, _ in windows}
box_top50 = {name: [] for name, _, _ in windows}  # max-heap of (-code, x, y) for first 50 Morton rows
z10_all_px = {}  # independent global zoom-10 pixel histogram (never taken from gpstiles info!)

# Fast cached day-epoch table to keep 10M-row pure-Python scan under ~12 seconds.
day_cache = {}
for fpath in raw_files:
    with open(fpath, "r", encoding="utf-8", errors="strict") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if not line:
                continue
            parts = line.split(",")
            if len(parts) < 4:
                continue
            lon = float(parts[2]); lat = float(parts[3])
            if (lon == 0.0 and lat == 0.0) or lon < -180.0 or lon > 180.0 or lat < -MAX_LAT or lat > MAX_LAT:
                continue
            ts_s = parts[1]
            day_k = ts_s[:10]
            base_d = day_cache.get(day_k)
            if base_d is None:
                base_d = calendar.timegm((int(day_k[0:4]), int(day_k[5:7]), int(day_k[8:10]), 0, 0, 0, 0, 0, 0))
                day_cache[day_k] = base_d
            ts = base_d + int(ts_s[11:13]) * 3600 + int(ts_s[14:16]) * 60 + int(ts_s[17:19])
            raw_valid += 1
            if raw_tmin is None or ts < raw_tmin:
                raw_tmin = ts
            if raw_tmax is None or ts > raw_tmax:
                raw_tmax = ts
            b = (ts - t_epoch) // t_step
            wx = 0 if lon == 180.0 else box_rules.world_x(lon)
            wy = box_rules.world_y(lat)
            gk10 = ((wy >> 14) << 18) | (wx >> 14)
            z10_all_px[gk10] = z10_all_px.get(gk10, 0) + 1
            in_t10 = (wx >> 22) == 843 and (wy >> 22) == 388
            px10 = (((wy >> 14) & 0xFF) << 8) | ((wx >> 14) & 0xFF) if in_t10 else 0
            in_box = box_rules.inside(wx, wy, bj_box)
            mcode = gpt_rules.code_of(wx, wy) if in_box else 0
            for name, br in win_ranges.items():
                if br is not None and br[0] <= b <= br[1]:
                    world_cnt[name] += 1
                    if in_t10:
                        tile10_cnt[name] += 1
                        tile10_px[name][px10] += 1
                    if in_box:
                        box_cnt[name] += 1
                        hp = box_top50[name]
                        item = (-mcode, wx, wy)
                        if len(hp) < 50:
                            heapq.heappush(hp, item)
                        elif item > hp[0]:
                            heapq.heapreplace(hp, item)

max_pixel_z10 = max(z10_all_px.values())
assert max_pixel_z10 == int(info2["max_pixel"].split(",")[10]), (max_pixel_z10, info2["max_pixel"].split(",")[10])
want_csv_top50 = {
    name: [export_mod.row_of(x, y, bj_bbox_str) for _, x, y in sorted((-mc, x, y) for mc, x, y in box_top50[name])]
    for name, _, _ in windows
}

assert raw_valid == total_points, (raw_valid, total_points)
assert raw_tmin == t_epoch, (raw_tmin, t_epoch)
assert (raw_tmax - t_epoch) // t_step == max_bucket, (raw_tmax, t_epoch, t_step, max_bucket)
assert world_cnt["head"] + world_cnt["tail"] == total_points
assert tile10_cnt["head"] + tile10_cnt["tail"] == int(kv(run("count", v1_path, 10, 843, 388).stdout)["points"])
print(f"  ok  independent raw-CSV scan ({raw_valid:,} pts): time_min={t_epoch} time_max={t_max} step={t_step}s bits={t_bits}")

# Verify CLI count & render across all windows + unfiltered parity with v1.
p_v1, p_v2 = work / "unfilt_v1.png", work / "unfilt_v2.png"
assert run("render", v1_path, 10, 843, 388, "-o", p_v1).returncode == 0
assert run("render", v2_path, 10, 843, 388, "-o", p_v2).returncode == 0
assert p_v1.read_bytes() == p_v2.read_bytes()

want_rgba_by_win = {name: oracle_rgba(tile10_px[name], max_pixel_z10) for name, _, _ in windows}

for name, t0, t1 in windows:
    c0 = int(kv(run("count", v2_path, 0, 0, 0, "--t0", t0, "--t1", t1).stdout)["points"])
    c10 = int(kv(run("count", v2_path, 10, 843, 388, "--t0", t0, "--t1", t1).stdout)["points"])
    assert c0 == world_cnt[name] and c10 == tile10_cnt[name], (name, c0, world_cnt[name], c10, tile10_cnt[name])
    rp = work / f"r_{name}.png"
    rr = run("render", v2_path, 10, 843, 388, "--t0", t0, "--t1", t1, "-o", rp)
    assert rr.returncode == 0 and int(rr.stdout.split()[0].split("=")[1]) == tile10_cnt[name], (name, rr)
    assert decode_png_raw(rp.read_bytes()) == want_rgba_by_win[name], f"CLI PNG pixel mismatch for {name}"

# Serve timed .gpt2 solo first to check peak RSS (< 48 MiB) & filtered tile latency.
v2_solo = work / "timed-solo.gpt2"
os.symlink(v2_path.resolve(), v2_solo)
proc_solo = subprocess.Popen([gpstiles_bin, "serve", "--port", "0", str(v2_solo)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
lat_notes = []
try:
    ready, _, _ = select.select([proc_solo.stdout], [], [], 10)
    line = proc_solo.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))

    def get(p_, path):
        t_s = time.monotonic()
        conn = http.client.HTTPConnection("127.0.0.1", p_, timeout=30)
        try:
            conn.request("GET", path)
            r = conn.getresponse()
            body = r.read()
            return r.status, dict(r.getheaders()), body, (time.monotonic() - t_s) * 1000.0
        finally:
            conn.close()

    for name, t0, t1 in windows:
        st, hdrs, png_b, ms = get(port, f"/tiles/timed-solo/10/843/388.png?t0={t0}&t1={t1}")
        assert st == 200 and int(hdrs["X-Points"]) == tile10_cnt[name], (name, st, hdrs, tile10_cnt[name])
        assert decode_png_raw(png_b) == want_rgba_by_win[name], f"HTTP PNG pixel mismatch for {name}"
        lat_notes.append(f"{name}:{ms:.1f}ms")
        st, _, jb, _ = get(port, f"/api/datasets/timed-solo/count?bbox={bj_bbox_str}&t0={t0}&t1={t1}")
        assert st == 200 and json.loads(jb)["count"] == box_cnt[name], (name, st, jb, box_cnt[name])
        st, hdrs, csv_b, _ = get(port, f"/api/datasets/timed-solo/export.csv?bbox={bj_bbox_str}&t0={t0}&t1={t1}&limit=50")
        want_rows = min(box_cnt[name], 50)
        assert st == 200 and int(hdrs["X-Total-Points"]) == box_cnt[name] and int(hdrs["X-Rows"]) == want_rows
        got_csv_lines = csv_b.decode().splitlines()
        assert got_csv_lines[0] == "lon,lat" and got_csv_lines[1:] == want_csv_top50[name], (name, got_csv_lines[1:4], want_csv_top50[name][:3])
finally:
    proc_solo.terminate()
    _, _, rusage = os.wait4(proc_solo.pid, 0)
    peak_rss = rusage.ru_maxrss if platform.system() == "Darwin" else rusage.ru_maxrss * 1024
    proc_solo.returncode = 0
assert peak_rss < 48 * 1024 * 1024, f"timed server peak RSS {peak_rss} B exceeds 48 MiB"
print(f"  ok  HTTP filtered tiles/count/export matched raw-CSV oracle ({' '.join(lat_notes)}) · peak RSS {peak_rss / 1048576:.1f} MiB (< 48 MiB)")

# Serve v1 + timed .gpt2 + corrupt-WM .gpt2 side-by-side:
# 1) Non-vacuous zero-mmap proof AFTER filtered queries!
# 2) Corrupt WM returns HTTP 500!
# 3) Headless Chrome Time Slider screenshot -> build/validate/step-21.png!
corrupt_path = work / "corrupt-wm.gpt2"
raw_v2 = bytearray(v2_path.read_bytes())
wm_off = struct.unpack_from("<Q", raw_v2, 344)[0]
lpl = total_points // 448 + 1
cpl = (lpl + 63) // 64
assert cpl >= 3, f"expected >= 3 WM chunks per level, got {cpl}"
# Flip a byte in every interior chunk (1..cpl-2) of level 0 while leaving chunk 0 and chunk cpl-1
# intact so open() succeeds and any interior tile or box query deterministically returns HTTP 500.
for chk in range(1, cpl - 1):
    raw_v2[wm_off + 192 + chk * 64 * 64 + 16] ^= 0xFF
corrupt_path.write_bytes(raw_v2)

v1_link = work / "v1-ref.gpt"
v2_link = work / "tdrive-timed.gpt2"
os.symlink(v1_path.resolve(), v1_link)
os.symlink(v2_path.resolve(), v2_link)
proc = subprocess.Popen([gpstiles_bin, "serve", "--port", "0", str(v2_link), str(v1_link), str(corrupt_path)],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    ready, _, _ = select.select([proc.stdout], [], [], 10)
    line = proc.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))

    def get_simple(path):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        try:
            conn.request("GET", path)
            r = conn.getresponse()
            return r.status, dict(r.getheaders()), r.read()
        finally:
            conn.close()

    # Issue filtered tile + filtered count BEFORE checking vmmap so WM pread() path has actively run!
    st, _, _ = get_simple(f"/tiles/tdrive-timed/10/843/388.png?t0={w_day1[0]}&t1={w_day1[1]}")
    assert st == 200
    st, _, _ = get_simple(f"/api/datasets/tdrive-timed/count?bbox={bj_bbox_str}&t0={w_day1[0]}&t1={w_day1[1]}")
    assert st == 200
    st, _, _ = get_simple("/tiles/v1-ref/10/843/388.png")
    assert st == 200
    assert get_simple(f"/tiles/corrupt-wm/0/0/0.png?t0={w_day1[0]}&t1={w_day1[1]}")[0] == 500
    assert get_simple(f"/api/datasets/corrupt-wm/count?bbox={bj_bbox_str}&t0={w_day1[0]}&t1={w_day1[1]}")[0] == 500

    sysname = platform.system()
    if sysname == "Darwin":
        vm = subprocess.run(["vmmap", "-wide", str(proc.pid)], capture_output=True, text=True, timeout=30)
        assert vm.returncode == 0, vm.stderr
        v1_maps = [ln for ln in vm.stdout.splitlines() if v1_path.name in ln]
        v2_maps = [ln for ln in vm.stdout.splitlines() if v2_path.name in ln]
        assert len(v1_maps) >= 1 and len(v2_maps) == 0, (v1_maps, v2_maps)
        mmap_note = f"vmmap after filtered queries: v1={len(v1_maps)} region, timed .gpt2=0 regions"
    elif sysname == "Linux":
        maps = pathlib.Path(f"/proc/{proc.pid}/maps").read_text()
        v1_maps = [ln for ln in maps.splitlines() if v1_path.name in ln]
        v2_maps = [ln for ln in maps.splitlines() if v2_path.name in ln]
        assert len(v1_maps) >= 1 and len(v2_maps) == 0, (v1_maps, v2_maps)
        mmap_note = f"/proc/maps after filtered queries: v1={len(v1_maps)} region, timed .gpt2=0 regions"
    else:
        mmap_note = f"skipped mmap check on {sysname}"

    # The page asks /healthz, which answers 503 once a damaged file was read: the browser gets a server without one.
    proc.terminate()
    proc.communicate()
    proc = subprocess.Popen([gpstiles_bin, "serve", "--port", "0", str(v2_link), str(v1_link)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    ready, _, _ = select.select([proc.stdout], [], [], 10)
    line = proc.stdout.readline() if ready else ""
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))
    assert get_simple("/healthz")[0] == 200

    if browser.available():
        loaded = """(() => { const t = [...document.querySelectorAll("#map .heat-tile img")];
          return t.length > 0 && t.every((i) => i.complete && i.naturalWidth === 256); })()"""
        with browser.Browser(1280, 800) as chrome:
            chrome.open(f"http://127.0.0.1:{port}/#tdrive-timed/11/39.907/116.391")
            chrome.wait(loaded)
            chrome.wait("!document.getElementById('time-section').hidden")
            chrome.wait("document.getElementById('in-view').textContent !== '' && document.getElementById('in-view').textContent !== '–'")
            full_view = chrome.js("document.getElementById('in-view').textContent")
            chrome.click('#time-presets button[data-preset="first25"]')
            chrome.wait("!document.getElementById('time-reset').disabled")
            chrome.wait(f"document.getElementById('in-view').textContent !== {json.dumps(full_view)} && document.getElementById('in-view').textContent !== '–'")
            chrome.wait(loaded)
            in_view = chrome.js("document.getElementById('in-view').textContent")
            assert int(in_view.replace(",", "")) < int(full_view.replace(",", "")), (in_view, full_view)
            chrome.screenshot(screenshot_path)
            assert screenshot_path.is_file() and screenshot_path.stat().st_size > 1000
            assert not chrome.problems(), chrome.problems()
            chrome_note = f"Chrome Time Slider OK (Full={full_view} -> First 25%={in_view}, 0 errors -> build/validate/step-21.png)"
    else:
        raise AssertionError("Google Chrome is required for step-21 visual validation (cannot pass without current-run screenshot)")
    print(f"  ok  {mmap_note} · corrupt WM HTTP 500 · {chrome_note}")
finally:
    proc.kill()
    proc.wait()

# 3. Verify CLI bench --t0 --t1 on timed .gpt2.
bench_out = run("bench", v2_path, "--t0", w_day1[0], "--t1", w_day1[1])
assert bench_out.returncode == 0, bench_out.stderr
rows = [l.split() for l in bench_out.stdout.splitlines() if l and l[0].isdigit()]
assert len(rows) == 25, rows
summary = " ".join(f"{r[0]}:{r[3]}/{r[4]}" for r in rows if r[0] in ("0", "5", "10", "15", "20"))
worst = max(float(r[4]) for r in rows)
print(f"  ok  bench timed .gpt2 (Day 1): zoom 0, 5, 10, 15, 20 p50/p99 (ms): {summary} · worst p99: {worst:.2f} ms")
PY

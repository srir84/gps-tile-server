"""make check-data (TESTING.md level 6): `gpstiles import` on all of T-Drive, checked three ways:
the counts against DESIGN §13 and against row_counts.awk, and every code against the Python
rules in tests/oracle/import_rules.py. Then `gpstiles build` of that .pts twice, with the default
--mem and with --mem 1M (many runs): both files must be identical and equal, byte for byte, to the
file tests/oracle/gpt_rules.py makes with its own sort and counts. Then `gpstiles info` and `count` on
that .gpt: the header against DESIGN §13 and the Python header, and the Beijing tile of DESIGN §13 and
its 4 smaller tiles against a slow count over every point. Then `gpstiles render` of central Beijing
(11/1686/776, 1.8 million points): every pixel against Python's own pixel counts and color rule.
Prints SKIPPED and exits 0 when data/ is missing. Needs GPSTILES_BIN. Exit code 0 = every check passed."""
import array
import collections
import datetime
import http.client
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
TDRIVE = ROOT / "data" / "raw" / "tdrive_txt"
DESIGN_13 = "rows=10088351 imported=10064891 skipped_zero=23357 skipped_out_of_range=103 skipped_malformed=0"



def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tests" / "oracle" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


rules = load("import_rules")
gpt = load("gpt_rules")
tile = load("tile_rules")
box_rules = load("box_rules")


def fail(message):
    print(f"check-data FAILED: {message}")
    sys.exit(1)


def main():
    files = sorted(TDRIVE.glob("*.txt"))
    if not files:
        print(f"check-data: SKIPPED: no T-Drive files in {TDRIVE.relative_to(ROOT)}")
        return
    if len(files) != 8911:
        fail(f"expected 8,911 T-Drive files (DESIGN §13), found {len(files)}")

    with tempfile.TemporaryDirectory() as tmp:
        pts = pathlib.Path(tmp) / "tdrive.pts"
        start = time.monotonic()
        result = subprocess.run([os.environ["GPSTILES_BIN"], "import", "--lon-col", "3", "--lat-col", "4",
                                 "-o", str(pts), *map(str, files)], capture_output=True, text=True)
        seconds = time.monotonic() - start
        if result.returncode != 0:
            fail(f"gpstiles import exited {result.returncode}: {result.stderr.strip()}")
        ours = result.stdout.strip()

        awk = subprocess.run(["awk", "-v", "LON=3", "-v", "LAT=4", "-f", str(ROOT / "tests" / "data" / "row_counts.awk"), *map(str, files)],
                             capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})
        if awk.returncode != 0:
            fail(f"awk exited {awk.returncode}: {awk.stderr.strip()}")
        for name, answer in [("DESIGN §13", DESIGN_13), ("awk", awk.stdout.strip())]:
            if ours != answer:
                fail(f"counts differ from {name}:\n  gpstiles {ours}\n  {name:8} {answer}")
        print(f"check-data: import counts = DESIGN §13 = awk: {ours} ({seconds:.1f} s)")

        counts, codes = rules.import_files(files, 3, 4)
        if rules.counts_line(counts) != ours:
            fail(f"counts differ from the Python rules: {rules.counts_line(counts)}")
        got = array.array("Q")
        got.frombytes(pts.read_bytes())
        if sys.byteorder == "big":
            got.byteswap()
        if len(got) != len(codes):
            fail(f".pts has {len(got)} codes, the Python rules {len(codes)}")
        for i, (a, b) in enumerate(zip(got, codes)):
            if a != b:
                fail(f"code {i} differs: gpstiles {a:#018x}, Python {b:#018x}")
        print(f"check-data: all {len(codes):,} codes in the .pts = the Python rules")
        check_build(pathlib.Path(tmp), pts, got)
        check_timed_histogram(pathlib.Path(tmp), files)


def check_build(tmp, pts, codes):
    (tmp / "runs").mkdir()
    built = {}
    for name, extra in [("default", ()), ("1M", ("--mem", "1M", "--tmp", str(tmp / "runs")))]:
        out = tmp / f"{name}.gpt"
        start = time.monotonic()
        result = subprocess.run([os.environ["GPSTILES_BIN"], "build", *extra, "-o", str(out), str(pts)],
                                capture_output=True, text=True)
        if result.returncode != 0:
            fail(f"gpstiles build ({name} --mem) exited {result.returncode}: {result.stderr.strip()}")
        built[name] = out.read_bytes()
        print(f"check-data: build --mem {name}: {result.stdout.strip()} ({time.monotonic() - start:.1f} s)")
    if os.listdir(tmp / "runs"):
        fail(f"run files left in --tmp: {os.listdir(tmp / 'runs')}")
    if built["default"] != built["1M"]:
        fail("the default --mem and --mem 1M builds differ")
    print("check-data: the two builds are identical")

    expected = gpt.gpt_bytes(codes)
    ours, theirs = gpt.parse_header(built["default"]), gpt.parse_header(expected)
    if ours != theirs:
        fail(f"header differs from the Python rules:\n  gpstiles {ours}\n  Python   {theirs}")
    if ours["count"] != 10064891:
        fail(f"header count {ours['count']}, expected 10,064,891 (DESIGN §13)")
    if built["default"] != expected:
        fail("points differ from Python's sorted() of the .pts")
    print(f"check-data: .gpt = the Python rules: header (count {ours['count']:,}) and every point")
    check_read(tmp / "default.gpt", codes, theirs)


def gpstiles(*args):
    result = subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True)
    if result.returncode != 0:
        fail(f"gpstiles {' '.join(map(str, args))} exited {result.returncode}: {result.stderr.strip()}")
    return result.stdout


def check_read(path, codes, header):
    info = dict(line.split("=", 1) for line in gpstiles("info", path).splitlines())
    if info["points"] != "10064891" or int(info["bytes"]) != 256 + 8 * 10064891:
        fail(f"info says points={info['points']} bytes={info['bytes']}, expected 10,064,891 points (DESIGN §13)")
    for name in ("bounds", "view"):
        box = header[name]  # world units: min x, min y, max x, max y
        want = [gpt.lon_of_x(box[0]), gpt.lat_of_y(box[3]), gpt.lon_of_x(box[2]), gpt.lat_of_y(box[1])]
        got = [float(v) for v in info[name].split(",")]
        if len(got) != 4 or any(abs(a - b) > 2e-6 for a, b in zip(got, want)):
            fail(f"info {name}={info[name]}, the Python header gives {want}")
    print(f"check-data: info: points={info['points']} bounds={info['bounds']} view={info['view']}")

    def count(zoom, x, y):
        return int(gpstiles("count", path, zoom, x, y).strip().removeprefix("points="))

    if count(0, 0, 0) != 10064891:
        fail(f"count 0/0/0 = {count(0, 0, 0)}, expected every point")
    parent = gpt.code_of(843, 388)  # Beijing at zoom 10 (DESIGN §13): the top 20 bits of its points' codes
    slow = sum(1 for c in codes if c >> 44 == parent)
    children = collections.Counter(c >> 42 for c in codes if c >> 44 == parent)
    got = count(10, 843, 388)
    if got != slow:
        fail(f"count 10/843/388 = {got}, the slow count {slow}")
    for dx in (0, 1):
        for dy in (0, 1):
            x, y = 2 * 843 + dx, 2 * 388 + dy
            if count(11, x, y) != children[gpt.code_of(x, y)]:
                fail(f"count 11/{x}/{y} = {count(11, x, y)}, the slow count {children[gpt.code_of(x, y)]}")
    if sum(children.values()) != slow:
        fail("the 4 smaller tiles don't add up to 10/843/388")
    print(f"check-data: count 10/843/388 = {got:,} = slow count = sum of its 4 zoom-11 tiles; 0/0/0 = every point")
    check_render(path, codes, header)


def check_render(path, codes, header):
    zoom, x, y = 11, 1686, 776
    png = path.parent / "tile.png"
    out = gpstiles("render", path, zoom, x, y, "-o", png).strip()
    prefix = gpt.code_of(x, y)  # the tile's top 22 bits
    counts = collections.Counter()
    for c in codes:
        if c >> 42 == prefix:
            wx, wy = gpt.x_of(c), gpt.y_of(c)
            counts[(wx >> 13) & 255, (wy >> 13) & 255] += 1  # a pixel at zoom 11 is 2^13 world units
    if not out.startswith(f"points={sum(counts.values())} "):
        fail(f"render 11/1686/776 printed '{out}', Python counts {sum(counts.values())} points")
    width, height, rows = tile.decode_png(png.read_bytes())
    max_count = header["max_pixel"][zoom]
    wrong = [(px, py) for py in range(height) for px in range(width)
             if rows[py][px] != tile.color(counts.get((px, py), 0), max_count)]
    if (width, height) != (256, 256) or wrong:
        fail(f"render 11/1686/776: {len(wrong)} pixels differ from Python, first {wrong[:3]}")
    print(f"check-data: render 11/1686/776: {out}, all 65,536 pixels = Python's counts and colors "
          f"({len(counts):,} lit, densest pixel at zoom 11 = {max_count:,})")


def check_timed_histogram(tmp, files):
    """Independent raw-CSV Python oracle verifying /api/datasets/tdrive-timed/histogram (step 28, TESTING §9)."""
    tpts = tmp / "tdrive-timed.pts"
    tgpt2 = tmp / "tdrive-timed.gpt2"
    gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", tpts, *files)
    gpstiles("build", "-o", tgpt2, tpts)

    boxes = [
        ("world", -180.0, -85.0, 180.0, 85.0),
        ("z12_view", 116.25, 39.85, 116.50, 40.00),
        ("beijing_ring", 116.10, 39.70, 116.70, 40.15),
    ]
    wboxes = [(name, box_rules.world_x(w), box_rules.world_y(n), box_rules.world_x(e), box_rules.world_y(s))
              for name, w, s, e, n in boxes]

    proc = subprocess.Popen(
        [os.environ["GPSTILES_BIN"], "serve", "--port", "0", str(tgpt2)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
    )
    try:
        line = proc.stdout.readline().strip()
        if not line.startswith("gpstiles serve: http://127.0.0.1:"):
            fail(f"timed serve failed: {line!r}")
        port = int(line.rsplit(":", 1)[1].rstrip("/"))

        def get_json(path):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
            try:
                conn.request("GET", path)
                r = conn.getresponse()
                body = r.read()
                if r.status != 200:
                    fail(f"GET {path} -> HTTP {r.status}: {body[:200]!r}")
                return json.loads(body)
            finally:
                conn.close()

        meta = get_json("/api/datasets/tdrive-timed")
        t_epoch = meta["time"]["min"]
        t_step = meta["time"]["step"]
        wm_bits = meta["time"]["bits"]
        max_bkt = (meta["time"]["max"] - t_epoch) // t_step
        shifts = {64: wm_bits - min(6, wm_bits), 128: wm_bits - min(7, wm_bits), 256: wm_bits - min(8, wm_bits)}

        # Independent raw-CSV pass over all 8,911 T-Drive files with cached YYYY-MM-DD epoch lookup.
        day_cache = {}
        raw_hists = {(name, rb): [0] * rb for name, *_ in wboxes for rb in (64, 128, 256)}
        raw_totals = {name: 0 for name, *_ in wboxes}
        imported = 0
        min_ts, max_ts = None, None
        max_lat = rules.MAX_LAT
        for path in files:
            with open(path, "rb") as f:
                for raw_line in f:
                    if raw_line.endswith(b"\n"):
                        raw_line = raw_line[:-1]
                    if raw_line.endswith(b"\r"):
                        raw_line = raw_line[:-1]
                    if not raw_line:
                        continue
                    parts = raw_line.split(b",")
                    if len(parts) < 4:
                        continue
                    lon, lat = float(parts[2]), float(parts[3])
                    if (lon == 0.0 and lat == 0.0) or not (-180.0 <= lon <= 180.0 and -max_lat <= lat <= max_lat):
                        continue
                    ts_b = parts[1]
                    day_k = ts_b[:10]
                    day_ep = day_cache.get(day_k)
                    if day_ep is None:
                        dt = datetime.datetime(int(day_k[0:4]), int(day_k[5:7]), int(day_k[8:10]),
                                               tzinfo=datetime.timezone.utc)
                        day_ep = int(dt.timestamp())
                        day_cache[day_k] = day_ep
                    ts = day_ep + int(ts_b[11:13]) * 3600 + int(ts_b[14:16]) * 60 + int(ts_b[17:19])
                    if min_ts is None or ts < min_ts:
                        min_ts = ts
                    if max_ts is None or ts > max_ts:
                        max_ts = ts
                    imported += 1
                    bkt = (ts - t_epoch) // t_step
                    if bkt < 0 or bkt > max_bkt:
                        fail(f"raw CSV bucket {bkt} outside [0, {max_bkt}]")
                    wx = 0 if lon == 180.0 else box_rules.world_x(lon)
                    wy = box_rules.world_y(lat)
                    b64, b128, b256 = bkt >> shifts[64], bkt >> shifts[128], bkt >> shifts[256]
                    for name, x0, y0, x1, y1 in wboxes:
                        if x0 <= wx <= x1 and y0 <= wy <= y1:
                            raw_totals[name] += 1
                            raw_hists[(name, 64)][b64] += 1
                            raw_hists[(name, 128)][b128] += 1
                            raw_hists[(name, 256)][b256] += 1

        if imported != 10064891 or min_ts != t_epoch or (max_ts - min_ts) // t_step != max_bkt:
            fail(f"raw CSV time metadata mismatch: imported={imported}, min={min_ts}, max={max_ts}, meta={meta['time']}")

        for name, w, s, e, n in boxes:
            bstr = f"{w},{s},{e},{n}"
            cnt_doc = get_json(f"/api/datasets/tdrive-timed/count?bbox={bstr}")
            if cnt_doc["count"] != raw_totals[name]:
                fail(f"/count {name}: got {cnt_doc['count']} != raw CSV {raw_totals[name]}")
            for rb in (64, 128, 256):
                hdoc = get_json(f"/api/datasets/tdrive-timed/histogram?bbox={bstr}&bins={rb}")
                if hdoc["bins"] != rb or len(hdoc["counts"]) != rb:
                    fail(f"/histogram {name} bins={rb}: wrong length {len(hdoc['counts'])}")
                if hdoc["total"] != sum(hdoc["counts"]) or hdoc["total"] != raw_totals[name]:
                    fail(f"/histogram {name} bins={rb}: total {hdoc['total']} != {raw_totals[name]}")
                if hdoc["counts"] != raw_hists[(name, rb)]:
                    fail(f"/histogram {name} bins={rb}: per-bin mismatch vs raw CSV")
        print(f"check-data: timed /histogram: all 3 boxes x bins={{64,128,256}} match raw 8,911 T-Drive CSVs & /count ({imported:,} pts)")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


if __name__ == "__main__":
    main()

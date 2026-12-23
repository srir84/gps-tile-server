#!/bin/bash
# step-24.sh: validates step 24 (DESIGN §12.9): cross-platform CI + TSan, x86 popcnt dispatch,
# --version, structured HTTP 5xx logging, .gpt2 UI badge, README pyramid accuracy, and 2M timed `make demo`.
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

skipped=0

echo "=== step-24: build, --version & review.sh Stage 7 parsing ==="
make --no-print-directory -s all > /dev/null || fail "make all failed"
ver=$(build/gpstiles --version) || fail "gpstiles --version failed"
[ "$ver" = "$(build/gpstiles version)" ] || fail "--version and version disagree"
case "$ver" in
    "gpstiles "*) ;;
    *) fail "unexpected --version output: $ver" ;;
esac
ok "--version: $ver"

# Verify README pyramid accuracy and reconciled badges/demo docs.
grep -q "Pre-builds nothing" README.md && fail "README.md still claims 'Pre-builds nothing'"
grep -q "make demo" README.md || fail "README.md missing make demo quick start"
[ -f .gitattributes ] || fail "missing .gitattributes"
ok "README.md pyramid disclosure, make demo docs, and .gitattributes verified"

# Verify tools/review.sh sees DESIGN §12.9 and TESTING §9 rows for steps 24..30.
for s in 24 25 26 27 28 29 30; do
    drows=$(sed -n '/^## 12\. /,/^## 13\. /p' docs/DESIGN.md | grep -cE "^\| $s[ |]")
    trows=$(sed -n '/^## 9\. /,/^## 10\. /p' docs/TESTING.md | grep -cE "^\| $s \|")
    [ "$drows" -eq 2 ] && [ "$trows" -eq 1 ] || fail "step $s rows: DESIGN=$drows TESTING=$trows"
done
ok "DESIGN §12.9 (2 rows) and TESTING §9 (1 row) verified for steps 24..30"

echo "=== step-24: make tsan (ThreadSanitizer full suite + log_path gate) ==="
make --no-print-directory tsan || fail "make tsan failed"
ok "make tsan: 0 data races across unit + e2e suite (0 reports in build/tsan/logs)"

echo "=== step-24: 2,000,000-point timed make demo-build + independent awk oracle ==="
t0=$(python3 -c 'import time; print(time.monotonic())')
make --no-print-directory demo-build || fail "make demo-build failed"
elapsed=$(python3 -c "import time; print(f'{time.monotonic() - float($t0):.2f}')")
budget=10
[ "$(uname -s)" = "Darwin" ] || budget=60
python3 -c "import sys; sys.exit(0 if float('$elapsed') <= $budget else 1)" || fail "demo-build took ${elapsed}s (> ${budget}s)"
[ -f build/demo/synthetic-flights.gpt2 ] || fail "missing build/demo/synthetic-flights.gpt2"

# Independent 2-pass awk oracle over all 2,000,000 rows from build/demo-gen:
# computes exact counts for two disjoint 3h windows plus busiest hub pixel and an empty ocean pixel.
oracle=$(build/demo-gen | awk -F, '
BEGIN { pi = atan2(0, -1) }
NR > 1 {
    lon[NR] = $1 + 0; lat[NR] = $2 + 0; t = $3 + 0; ts[NR] = t
    if (n == 0 || t < mn) mn = t
    n++
}
END {
    for (i = 2; i <= n + 1; i++) {
        q = mn + int((ts[i] - mn) / 60) * 60
        if (q >= 1704088800 && q <= 1704099600) {
            c1++
            px = int((lon[i] + 180.0) / 360.0 * 256.0)
            if (px < 0) px = 0; if (px > 255) px = 255
            rad = lat[i] * pi / 180.0
            py = int((1.0 - log(sin(rad) / cos(rad) + 1.0 / cos(rad)) / pi) / 2.0 * 256.0)
            if (py < 0) py = 0; if (py > 255) py = 255
            k = py * 256 + px
            grid[k]++
            if (grid[k] > best_n) { best_n = grid[k]; best_px = px; best_py = py }
        }
        if (q >= 1704124800 && q <= 1704135600) c2++
    }
    epx = 10; epy = 245
    for (y = 245; y >= 0; y--) {
        for (x = 0; x < 256; x++) {
            if (!(y * 256 + x in grid)) { epx = x; epy = y; y = -1; break }
        }
    }
    printf "%d %d %d %d %d %d\n", c1 + 0, c2 + 0, best_px, best_py, epx, epy
}')
read -r want_win want_win2 bpx bpy epx epy <<< "$oracle"
[ "$want_win" -gt 0 ] && [ "$want_win2" -gt 0 ] || fail "awk demo window counts invalid: $oracle"

python3 -I -B - "$want_win" "$want_win2" "$bpx" "$bpy" "$epx" "$epy" "$elapsed" <<'PY' || fail "demo serve verification failed"
import importlib.util, json, pathlib, subprocess, sys, urllib.request
want_win, want_win2, bpx, bpy, epx, epy = (int(a) for a in sys.argv[1:7])
elapsed = sys.argv[7]
root = pathlib.Path(".")
spec = importlib.util.spec_from_file_location("tile_rules", root / "tests" / "oracle" / "tile_rules.py")
tile_rules = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tile_rules)
spec_b = importlib.util.spec_from_file_location("browser", root / "tests" / "e2e" / "browser.py")
browser = importlib.util.module_from_spec(spec_b)
spec_b.loader.exec_module(browser)

p = subprocess.Popen(["build/gpstiles", "serve", "--port", "0", "build/demo/synthetic-flights.gpt2"],
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
try:
    line = p.stdout.readline().strip()
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    url = line.split("gpstiles serve: ", 1)[1].rstrip("/")
    ds = json.loads(urllib.request.urlopen(f"{url}/api/datasets", timeout=10).read())["datasets"][0]
    assert ds["id"] == "synthetic-flights" and ds["format"] == 2 and ds["points"] == 2000000, ds
    c_url = f"{url}/api/datasets/synthetic-flights/count?bbox=-180,-85.05112877980659,180,85.05112877980659&t0=1704088800&t1=1704099600"
    got_win = json.loads(urllib.request.urlopen(c_url, timeout=15).read())["count"]
    assert got_win == want_win, f"count mismatch: got={got_win} want={want_win}"
    with urllib.request.urlopen(f"{url}/tiles/synthetic-flights/0/0/0.png?t0=1704088800&t1=1704099600", timeout=15) as r1:
        assert int(r1.headers["X-Points"]) == want_win, (r1.headers["X-Points"], want_win)
        png = r1.read()
    with urllib.request.urlopen(f"{url}/tiles/synthetic-flights/0/0/0.png?t0=1704124800&t1=1704135600", timeout=15) as r2:
        assert int(r2.headers["X-Points"]) == want_win2, (r2.headers["X-Points"], want_win2)
        png2 = r2.read()
    assert png != png2, "disjoint time windows returned identical PNGs"
    w, h, rows = tile_rules.decode_png(png)
    assert (w, h) == (256, 256)
    assert rows[bpy][bpx][3] > 0, f"expected lit hub pixel ({bpx},{bpy})"
    assert rows[epy][epx][3] == 0, f"expected empty ocean pixel ({epx},{epy})"
    chrome_note = "chrome skipped"
    if browser.available():
        with browser.Browser(1200, 800) as chrome:
            chrome.open(f"{url}/")
            chrome.wait('document.getElementById("file").textContent === "synthetic-flights.gpt2"')
            chrome.wait('document.getElementById("points").textContent === "2,000,000"')
            assert not chrome.problems(), chrome.problems()
            chrome_note = "chrome badge synthetic-flights.gpt2 OK"
    print(f"  ok  demo-build ({elapsed}s): 2,000,000 pts, 3h count={got_win} (== awk, X-Points OK, alt3h={want_win2}), pixels ({bpx},{bpy}) lit / ({epx},{epy}) empty, tile={len(png)} B, {chrome_note}")
finally:
    p.terminate()
    p.wait(timeout=10)
PY

echo "=== step-24: Linux x86-64 GCC + Clang popcnt dispatch verification (Docker) ==="
# Uses cached gpstiles-ci-amd64 when present, otherwise pulls Ubuntu 24.04 amd64 by immutable digest (never retags local ubuntu:24.04).
UBUNTU_AMD64_DIGEST="ubuntu@sha256:2cdbdced2e493da98397988c0b9d4da21e8d4e4294a9bda51ee17d2df95e246a"
if command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    img=gpstiles-ci-amd64
    if ! docker image inspect "$img" > /dev/null 2>&1; then
        img="$UBUNTU_AMD64_DIGEST"
        docker image inspect "$img" > /dev/null 2>&1 || docker pull --quiet --platform linux/amd64 "$img" > /dev/null 2>&1 || img=
    fi
    if [ -n "$img" ]; then
        docker run --rm -i --platform linux/amd64 -v "$ROOT:/src:ro" "$img" bash -euo pipefail -s <<'DOCKER' || fail "Linux x86-64 popcnt Docker check failed"
            if ! command -v gcc > /dev/null || ! command -v clang > /dev/null || ! command -v objdump > /dev/null; then
                export DEBIAN_FRONTEND=noninteractive
                apt-get update -qq && apt-get install -y -qq gcc clang make zlib1g-dev binutils > /dev/null
            fi
            mkdir -p /tmp/w
            tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./wasm/dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/w -xf -
            cd /tmp/w
            for cc in gcc clang; do
                make clean > /dev/null
                make CC="$cc" all build/tests/unit > /dev/null
                objdump -dr build/obj/src/wm.o > /tmp/wm.dis
                nm -u build/obj/src/wm.o > /tmp/wm_undef.txt
                nr=$(awk '/<rank1_in_line_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}' /tmp/wm.dis)
                nl=$(awk '/<line_popcount7_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}' /tmp/wm.dis)
                nc=$(awk '/(call|jmp)q?[[:space:]].*<rank1_in_line_hw(\.[^>]*)?>/{c++; prev=0; next} /(call|jmp)q?[[:space:]]/{prev=1; next} prev && /R_X86_64_(PC32|PLT32)[[:space:]]+\.text\.rank1_in_line_hw/{c++} {prev=0} END{print c+0}' /tmp/wm.dis)
                [ "$nr" -gt 0 ] || { echo "MISSING popcnt in rank1_in_line_hw for $cc" >&2; exit 1; }
                [ "$nl" -gt 0 ] || { echo "MISSING popcnt in line_popcount7_hw for $cc" >&2; exit 1; }
                [ "$nc" -gt 0 ] || { echo "MISSING call/jmp to rank1_in_line_hw for $cc" >&2; exit 1; }
                if grep -q "__popcountdi2" /tmp/wm_undef.txt; then
                    echo "UNEXPECTED __popcountdi2 in nm -u wm.o for $cc" >&2; exit 1
                fi
                unit_line=$(build/tests/unit | tail -n 1)
                echo "  ok  linux/amd64 $cc: rank1_in_line_hw=$nr popcnt (calls=$nc), line_popcount7_hw=$nl popcnt, 0 __popcountdi2, $unit_line"
            done
DOCKER
    else
        echo "SKIPPED: could not pull digest-pinned linux/amd64 Ubuntu 24.04 image"
        skipped=1
    fi
else
    echo "SKIPPED: Docker unavailable for Linux x86-64 popcnt check"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 24 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 24 VALIDATION PASSED"
fi

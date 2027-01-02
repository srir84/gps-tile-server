#!/bin/bash
# step-28.sh: validates step 28 (DESIGN §12.9, TESTING §9):
#   - Stripped binary <= 512 KiB and exact zlib-only runtime dependency allowlist (macOS + Linux)
#   - Step 13 cross-build compatibility against Step 12's src/render.c
#   - tools/embed.sh without python3 builds cleanly under C11 -Wpedantic -Werror
#   - Tiny-cap slice & batch-flush unit builds (-DWM_HIST_NODE_CAP=1,7 -DTIME_COUNT_BATCH_CAP=128)
#   - Real T-Drive 10.1M (8,911 raw CSVs in data/raw/tdrive_txt/ + data/build/tdrive-timed.gpt2):
#     3-way exact per-bin parity across 6 boxes x bins={64,128,256}:
#       HTTP /histogram == independent raw-CSV C oracle == pinned ClickHouse clickhouse-local SQL over raw CSVs
#     (zero shared gpstiles import / .pts path!)
#   - Warm /histogram latency gates (20 warmups + 200 keep-alive samples): viewport p95 <= 1.0 ms, city p95 <= 5.0 ms
#   - Real T-Drive ?max=N & ?v=<fp> private immutable 200 / HEAD / reactor-inline 304 (inline=1) verification
#   - Real T-Drive headless Chrome 12-tile z12 x 60-frame sliding brush scrub + 30-frame Play gate
#     (ready p95 <= 16.7 ms, 60 Hz consecutive commit & Play cadence, 0 blank/mixed/removals/blob leaks),
#     pixel-exact URL hash reload, and screenshot build/validate/step-28.png
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

make --no-print-directory -s all > /dev/null || fail "build failed"

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step28.XXXXXX") || exit 1
trap 'rm -rf "$tmp_dir"' EXIT

SKIP_REASONS=""
add_skip() {
    echo "  SKIPPED: $1"
    if [ -z "$SKIP_REASONS" ]; then
        SKIP_REASONS="$1"
    else
        SKIP_REASONS="${SKIP_REASONS}; $1"
    fi
}

# 1. Stripped binary <= 512 KiB & exact zlib-only runtime dependency allowlist.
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
git show "${step12}:src/render.c" > "$cross_dir/src/render.c" || fail "can't read step 12 render.c"
env -u MAKEFLAGS -u MFLAGS make -C "$cross_dir" -s all B="$cross_dir/build" > /dev/null 2>&1 || fail "step 13 cross-build against step 12 render.c failed"
ok "working tree links cleanly against step 12's src/render.c"

# 3. tools/embed.sh without python3, and an empty file. What comes after www is its name in the program, where there is room for 23 characters (src/www.h).
mkdir "$tmp_dir/www" && cp www/index.html www/app.css www/app.js "$tmp_dir/www/" && touch "$tmp_dir/www/empty.css"
(cd "$tmp_dir" && PYTHON=/nonexistent-py sh "$ROOT/tools/embed.sh" "$ROOT/src/help.txt" www/index.html www/app.css www/app.js www/empty.css) > "$tmp_dir/www_uncomp.c" || fail "embed.sh without python3 failed"
cc -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -Isrc -c "$tmp_dir/www_uncomp.c" -o "$tmp_dir/www_uncomp.o" || fail "embed.sh's output without python3 failed C11 compile"
ok "tools/embed.sh without python3 (and with an empty file) compiles cleanly under C11 -Werror"

# 4. Tiny-cap WM_HIST_NODE_CAP={1,7} and TIME_COUNT_BATCH_CAP=128 unit builds (proves slice & batch flush boundaries).
for cap in 1 7; do
    cap_b="$tmp_dir/cap${cap}"
    env -u MAKEFLAGS -u MFLAGS make -s B="$cap_b" \
        MODE_FLAGS="-O2 -g -DWM_HIST_NODE_CAP=${cap} -DTIME_COUNT_INIT_CAP=128 -DTIME_COUNT_BATCH_CAP=128" \
        "$cap_b/tests/unit" > /dev/null || fail "tiny-cap build failed (WM_HIST_NODE_CAP=${cap})"
    "$cap_b/tests/unit" > /dev/null || fail "tiny-cap unit tests failed (WM_HIST_NODE_CAP=${cap})"
    rm -rf "$cap_b"
done
ok "tiny-cap builds (WM_HIST_NODE_CAP=1,7; TIME_COUNT_BATCH_CAP=128) passed all unit tests"

# 5. Choose dataset: real T-Drive 10.1M raw CSVs + .gpt2 when present, else synthetic fallback (marked SKIPPED).
REAL_TDRIVE=0
if [ -f data/build/tdrive-timed.gpt2 ] && [ -d data/raw/tdrive_txt ] && [ -f data/raw/tdrive_txt/1.txt ]; then
    DS_GPT2="data/build/tdrive-timed.gpt2"
    RAW_DIR="data/raw/tdrive_txt"
    DS_ID="tdrive-timed"
    REAL_TDRIVE=1
    ok "using real T-Drive 10.1M raw CSVs ($RAW_DIR) + $DS_GPT2"
else
    DS_GPT2="$tmp_dir/synth-timed.gpt2"
    DS_PTS="$tmp_dir/synth-timed.pts"
    RAW_DIR="$tmp_dir/raw_synth"
    DS_ID="synth-timed"
    mkdir -p "$RAW_DIR"
    python3 -I -B - "$RAW_DIR/1.txt" <<'PY' || fail "synthetic CSV generation failed"
import datetime, sys
out = sys.argv[1]
t0 = 1201959045
step = 10
with open(out, "w", encoding="utf-8") as f:
    for i in range(100000):
        lon = 116.15 + ((i * 73) % 500) * 0.001
        lat = 39.72 + ((i * 151 + (i // 500)) % 420) * 0.001
        ts = t0 + ((i * 17) % 10000) * step
        dt = datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
        f.write(f"1,{dt},{lon:.5f},{lat:.5f}\n")
PY
    build/gpstiles import --lon-col 3 --lat-col 4 --time-col 2 -o "$DS_PTS" "$RAW_DIR/1.txt" > /dev/null || fail "synthetic import failed"
    build/gpstiles build --time-step 10 -o "$DS_GPT2" "$DS_PTS" > /dev/null || fail "synthetic build failed"
    add_skip "real T-Drive 10.1M raw CSVs / data/build/tdrive-timed.gpt2 absent (ran 100k synthetic fallback)"
fi

# 6. Compile completely independent C raw-CSV oracle (ZERO gpstiles import / .pts dependency, strict C11 + POSIX).
cat > "$tmp_dir/csv_oracle.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LAT 85.05112877980659

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2u;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2u ? -3u : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int parse_utc_datetime(const char *s, int64_t *ts_out) {
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (sscanf(s, "%d-%d-%d %d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc) != 6)
        return -1;
    if (mo < 1 || mo > 12 || dy < 1 || dy > 31 || hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 59)
        return -1;
    int64_t days = days_from_civil((int64_t)yr, (unsigned)mo, (unsigned)dy);
    *ts_out = days * 86400 + (int64_t)hr * 3600 + (int64_t)mn * 60 + (int64_t)sc;
    return 0;
}

static uint32_t box_x(double lon) {
    double v = floor(((lon + 180.0) / 360.0) * 4294967296.0);
    if (v <= 0.0) return 0u;
    if (v >= 4294967295.0) return UINT32_MAX;
    return (uint32_t)v;
}

static uint32_t point_x(double lon) {
    if (lon == 180.0) return 0u;
    return box_x(lon);
}

static uint32_t world_y(double lat) {
    double r = lat * 3.14159265358979323846 / 180.0;
    double y = (1.0 - asinh(tan(r)) / 3.14159265358979323846) * 0.5;
    double v = floor(y * 4294967296.0);
    if (v <= 0.0) return 0u;
    if (v >= 4294967295.0) return UINT32_MAX;
    return (uint32_t)v;
}

struct box_spec {
    char *name;
    uint32_t x0, y0, x1, y1;
    uint64_t total;
    uint64_t c64[64], c128[128], c256[256];
};

static int has_txt_suffix(const char *s) {
    size_t n = strlen(s);
    return n > 4u && strcmp(s + n - 4u, ".txt") == 0;
}

int main(int argc, char **argv) {
    /* argv: <raw_dir> <t_step> <wm_bits> <max_bucket> <name,w,s,e,n>... */
    if (argc < 6) return 2;
    const char *raw_dir = argv[1];
    uint32_t t_step = (uint32_t)strtoul(argv[2], NULL, 10);
    uint32_t wm_bits = (uint32_t)strtoul(argv[3], NULL, 10);
    uint32_t max_bucket = (uint32_t)strtoul(argv[4], NULL, 10);
    if (t_step == 0u || wm_bits == 0u || wm_bits > 16u || max_bucket >= (1u << wm_bits)) {
        fprintf(stderr, "csv_oracle: invalid time params\n");
        return 2;
    }

    int nb = argc - 5;
    struct box_spec *boxes = calloc((size_t)nb, sizeof *boxes);
    if (!boxes) return 1;
    for (int i = 0; i < nb; i++) {
        size_t len = strlen(argv[5 + i]);
        char *copy = malloc(len + 1u);
        if (!copy) return 1;
        memcpy(copy, argv[5 + i], len + 1u);
        char *p1 = strchr(copy, ',');
        if (!p1) return 2;
        *p1++ = '\0';
        double w, s, e, n;
        if (sscanf(p1, "%lf,%lf,%lf,%lf", &w, &s, &e, &n) != 4) return 2;
        boxes[i].name = copy;
        boxes[i].x0 = box_x(w);
        boxes[i].x1 = box_x(e);
        boxes[i].y0 = world_y(n);
        boxes[i].y1 = world_y(s);
    }

    /* Collect all *.txt paths in raw_dir. */
    DIR *dp = opendir(raw_dir);
    if (!dp) { perror("opendir"); return 1; }
    char **files = NULL;
    size_t nf = 0u, cap = 0u;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!has_txt_suffix(de->d_name)) continue;
        if (nf == cap) {
            cap = cap ? cap * 2u : 1024u;
            char **nf_arr = realloc(files, cap * sizeof *files);
            if (!nf_arr) return 1;
            files = nf_arr;
        }
        size_t plen = strlen(raw_dir) + 1u + strlen(de->d_name) + 1u;
        files[nf] = malloc(plen);
        if (!files[nf]) return 1;
        snprintf(files[nf], plen, "%s/%s", raw_dir, de->d_name);
        nf++;
    }
    closedir(dp);
    if (nf == 0u) { fprintf(stderr, "csv_oracle: no .txt files in %s\n", raw_dir); return 1; }

    /* Pass 1: discover independent t_min, t_max, imported count directly from raw CSVs. */
    uint64_t imported = 0u;
    int64_t t_min = INT64_MAX, t_max = INT64_MIN;
    char line[4096];
    for (size_t fi = 0u; fi < nf; fi++) {
        FILE *f = fopen(files[fi], "rb");
        if (!f) { perror(files[fi]); return 1; }
        while (fgets(line, sizeof line, f) != NULL) {
            char *c1 = strchr(line, ',');
            if (!c1) continue;
            char *c2 = strchr(c1 + 1, ',');
            if (!c2) continue;
            char *c3 = strchr(c2 + 1, ',');
            if (!c3) continue;
            double lon = strtod(c2 + 1, NULL);
            double lat = strtod(c3 + 1, NULL);
            if ((lon == 0.0 && lat == 0.0) || !(lon >= -180.0 && lon <= 180.0 && lat >= -MAX_LAT && lat <= MAX_LAT))
                continue;
            int64_t ts = 0;
            if (parse_utc_datetime(c1 + 1, &ts) != 0) {
                fprintf(stderr, "csv_oracle: bad timestamp in %s\n", files[fi]);
                fclose(f);
                return 1;
            }
            if (ts < t_min) t_min = ts;
            if (ts > t_max) t_max = ts;
            imported++;
        }
        fclose(f);
    }
    if (imported == 0u) { fprintf(stderr, "csv_oracle: zero valid rows\n"); return 1; }
    uint64_t derived_max_bkt = ((uint64_t)t_max - (uint64_t)t_min) / (uint64_t)t_step;
    if (derived_max_bkt != (uint64_t)max_bucket) {
        fprintf(stderr, "csv_oracle: raw CSV max_bucket=%llu != expected %u (stale .gpt2?)\n",
                (unsigned long long)derived_max_bkt, max_bucket);
        return 1;
    }

    uint32_t d64 = wm_bits < 6u ? wm_bits : 6u;
    uint32_t d128 = wm_bits < 7u ? wm_bits : 7u;
    uint32_t d256 = wm_bits < 8u ? wm_bits : 8u;
    uint32_t s64 = wm_bits - d64, s128 = wm_bits - d128, s256 = wm_bits - d256;

    /* Pass 2: accumulate exact per-bin histograms with strict bounds verification. */
    for (size_t fi = 0u; fi < nf; fi++) {
        FILE *f = fopen(files[fi], "rb");
        if (!f) { perror(files[fi]); return 1; }
        while (fgets(line, sizeof line, f) != NULL) {
            char *c1 = strchr(line, ',');
            if (!c1) continue;
            char *c2 = strchr(c1 + 1, ',');
            if (!c2) continue;
            char *c3 = strchr(c2 + 1, ',');
            if (!c3) continue;
            double lon = strtod(c2 + 1, NULL);
            double lat = strtod(c3 + 1, NULL);
            if ((lon == 0.0 && lat == 0.0) || !(lon >= -180.0 && lon <= 180.0 && lat >= -MAX_LAT && lat <= MAX_LAT))
                continue;
            int64_t ts = 0;
            if (parse_utc_datetime(c1 + 1, &ts) != 0 || ts < t_min || ts > t_max) {
                fclose(f);
                return 1;
            }
            uint64_t bkt64 = ((uint64_t)ts - (uint64_t)t_min) / (uint64_t)t_step;
            if (bkt64 > (uint64_t)max_bucket) {
                fprintf(stderr, "csv_oracle: bucket overflow %llu > %u\n", (unsigned long long)bkt64, max_bucket);
                fclose(f);
                return 1;
            }
            uint32_t b64 = (uint32_t)(bkt64 >> s64);
            uint32_t b128 = (uint32_t)(bkt64 >> s128);
            uint32_t b256 = (uint32_t)(bkt64 >> s256);
            if (b64 >= 64u || b128 >= 128u || b256 >= 256u) {
                fprintf(stderr, "csv_oracle: bin index OOB (%u,%u,%u)\n", b64, b128, b256);
                fclose(f);
                return 1;
            }
            uint32_t wx = point_x(lon), wy = world_y(lat);
            for (int j = 0; j < nb; j++) {
                if (wx >= boxes[j].x0 && wx <= boxes[j].x1 && wy >= boxes[j].y0 && wy <= boxes[j].y1) {
                    boxes[j].total++;
                    boxes[j].c64[b64]++;
                    boxes[j].c128[b128]++;
                    boxes[j].c256[b256]++;
                }
            }
        }
        fclose(f);
        free(files[fi]);
    }
    free(files);

    printf("{\"meta\":{\"files\":%zu,\"imported\":%llu,\"t_min\":%lld,\"t_max_q\":%lld,\"max_bucket\":%u},\"boxes\":{\n",
           nf, (unsigned long long)imported, (long long)t_min,
           (long long)(t_min + (int64_t)max_bucket * (int64_t)t_step), max_bucket);
    for (int i = 0; i < nb; i++) {
        printf("  \"%s\": {\"x0\":%u,\"y0\":%u,\"x1\":%u,\"y1\":%u,\"total\":%llu",
               boxes[i].name, boxes[i].x0, boxes[i].y0, boxes[i].x1, boxes[i].y1,
               (unsigned long long)boxes[i].total);
        const uint32_t lens[3] = {64u, 128u, 256u};
        const char *keys[3] = {"64", "128", "256"};
        const uint64_t *arrs[3] = {boxes[i].c64, boxes[i].c128, boxes[i].c256};
        for (int k = 0; k < 3; k++) {
            printf(",\"%s\":[", keys[k]);
            for (uint32_t b = 0u; b < lens[k]; b++)
                printf("%s%llu", b ? "," : "", (unsigned long long)arrs[k][b]);
            printf("]");
        }
        printf("}%s\n", i + 1 < nb ? "," : "");
        free(boxes[i].name);
    }
    printf("}}\n");
    free(boxes);
    return 0;
}
EOF
cc -O2 -std=c11 -Wall -Wextra -Werror -o "$tmp_dir/csv_oracle" "$tmp_dir/csv_oracle.c" -lm || fail "csv_oracle compile failed"

# 7. Check pinned ClickHouse image (exact digest from bench/config.py).
CLICKHOUSE_IMAGE="clickhouse/clickhouse-server@sha256:666c801aabe54c2a19be800cd569cc30f5d879fc367e11c2be16e684dbe440a9"
HAVE_CLICKHOUSE=0
if command -v docker > /dev/null 2>&1 && docker image inspect "$CLICKHOUSE_IMAGE" > /dev/null 2>&1; then
    HAVE_CLICKHOUSE=1
else
    add_skip "ClickHouse 3-way SQL parity (pinned image $CLICKHOUSE_IMAGE not cached locally)"
fi
mkdir -p build/validate

# 8. Run live server validation under `python3 -I -B` (immune to PYTHONOPTIMIZE=1).
python3 -I -B - "$DS_GPT2" "$RAW_DIR" "$DS_ID" "$REAL_TDRIVE" "$HAVE_CLICKHOUSE" "$CLICKHOUSE_IMAGE" "$tmp_dir" <<'PY' || fail "step-28 live validation failed"
import http.client
import importlib.util
import json
import math
import pathlib
import re
import subprocess
import sys
import time

ds_gpt2, raw_dir, ds_id, real_tdrive, have_ch, ch_img, tmp_s = sys.argv[1:8]
real_tdrive = int(real_tdrive)
have_ch = int(have_ch)
tmp = pathlib.Path(tmp_s)

ROOT = pathlib.Path.cwd()
spec_b = importlib.util.spec_from_file_location("browser", ROOT / "tests/e2e/browser.py")
browser = importlib.util.module_from_spec(spec_b)
spec_b.loader.exec_module(browser)

spec_t = importlib.util.spec_from_file_location("tile_rules", ROOT / "tests/oracle/tile_rules.py")
tile_rules = importlib.util.module_from_spec(spec_t)
spec_t.loader.exec_module(tile_rules)

skip_log = tmp / "py_skips.txt"
err_path = tmp / "server.err"
err_file = open(err_path, "wb")
proc = subprocess.Popen(
    ["build/gpstiles", "serve", "--port", "0", "--timeout", "10", "--access-log", ds_gpt2],
    stdout=subprocess.PIPE, stderr=err_file, text=True,
)
try:
    line = proc.stdout.readline().strip()
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].rstrip("/"))

    def http_get(path, method="GET", headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        try:
            conn.request(method, path, headers=headers or {})
            r = conn.getresponse()
            return r.status, {k.lower(): v for k, v in r.getheaders()}, r.read()
        finally:
            conn.close()

    st, _, meta_b = http_get(f"/api/datasets/{ds_id}")
    assert st == 200
    meta = json.loads(meta_b)
    vtag = meta["v"]
    t_epoch = meta["time"]["min"]
    t_step = meta["time"]["step"]
    wm_bits = meta["time"]["bits"]
    max_bucket = (meta["time"]["max"] - t_epoch) // t_step
    assert re.match(r"^[0-9a-f]{32}$", vtag), vtag

    # Exact 1024x768 z12 Beijing browser viewport (tiles x=3370..3373, y=1552..1554) computed identically to www/app.js unitBox().
    WORLD = 2 ** 32
    tile_units = 256 * (2 ** (24 - 12))
    z12_x0, z12_x1 = 3370 * tile_units, 3374 * tile_units - 1
    z12_y0, z12_y1 = 1552 * tile_units, 1555 * tile_units - 1
    lon_of_x = lambda x: (x / WORLD) * 360.0 - 180.0
    lat_of_y = lambda y: math.degrees(math.atan(math.sinh(math.pi * (1.0 - 2.0 * y / WORLD))))
    z12_bbox = ",".join(f"{v:.9f}" for v in (
        lon_of_x(z12_x0 + 0.5), lat_of_y(z12_y1 + 0.5), lon_of_x(z12_x1 + 0.5), lat_of_y(z12_y0 + 0.5)
    ))

    boxes = [
        ("world", "-180,-85,180,85"),
        ("z12_view", z12_bbox),
        ("downtown_city", "116.25,39.85,116.50,40.00"),
        ("beijing_ring", "116.10,39.70,116.70,40.15"),
        ("central_grid", "116.28,39.84,116.48,39.98"),
        ("thin_sliver", "116.10,39.900,116.70,39.915"),
        ("empty_box", "-10,-10,-9,-9"),
    ]

    # 1. Run completely independent raw-CSV C oracle directly on original *.txt files.
    oracle_cmd = [
        str(tmp / "csv_oracle"), raw_dir, str(t_step), str(wm_bits), str(max_bucket),
        *(f"{name},{bbox}" for name, bbox in boxes),
    ]
    or_proc = subprocess.run(oracle_cmd, capture_output=True, text=True, check=True)
    or_doc = json.loads(or_proc.stdout)
    or_meta = or_doc["meta"]
    oracle = or_doc["boxes"]
    assert or_meta["imported"] == meta["points"], (or_meta, meta["points"])
    assert or_meta["t_min"] == t_epoch and or_meta["t_max_q"] == meta["time"]["max"], (or_meta, meta["time"])
    if real_tdrive:
        assert or_meta["files"] == 8911 and or_meta["imported"] == 10064891, or_meta

    # Verify HTTP /histogram == raw-CSV C oracle == /count across ALL 7 boxes x {64, 128, 256} (exact power-of-two lengths!).
    for name, bbox in boxes:
        st_c, _, body_c = http_get(f"/api/datasets/{ds_id}/count?bbox={bbox}")
        assert st_c == 200
        cnt_http = json.loads(body_c)["count"]
        assert cnt_http == oracle[name]["total"], (name, cnt_http, oracle[name]["total"])
        for req_bins in (64, 128, 256):
            st_h, _, body_h = http_get(f"/api/datasets/{ds_id}/histogram?bbox={bbox}&bins={req_bins}")
            assert st_h == 200, (name, req_bins, st_h)
            doc = json.loads(body_h)
            want_counts = oracle[name][str(req_bins)]
            assert doc["bins"] == req_bins and len(doc["counts"]) == req_bins, (name, req_bins, doc["bins"], len(doc["counts"]))
            assert doc["counts"] == want_counts, (name, req_bins, doc["counts"][:8], want_counts[:8])
            assert doc["total"] == sum(doc["counts"]) == cnt_http
    print(f"OK  /histogram 2-way exact per-bin parity ({len(boxes)} boxes x bins={{64,128,256}} vs independent raw CSVs & /count)")

    # 2. Warm /histogram latency gates (20 warmups + 200 keep-alive samples). Before ClickHouse: ending its container takes
    # several processors, which a timing needs.
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        for name, bbox, gate_ms in [
            ("world", "-180,-85,180,85", 1.0),
            ("z12_view", z12_bbox, 1.0),
            ("downtown_city", "116.25,39.85,116.50,40.00", 5.0),
            ("beijing_ring", "116.10,39.70,116.70,40.15", 5.0),
            ("central_grid", "116.28,39.84,116.48,39.98", 5.0),
        ]:
            parts = []
            for req_bins in (64, 128, 256):
                path = f"/api/datasets/{ds_id}/histogram?bbox={bbox}&bins={req_bins}"
                for _ in range(20):
                    conn.request("GET", path)
                    r = conn.getresponse()
                    assert r.status == 200
                    r.read()
                samples = []
                for _ in range(200):
                    t0 = time.perf_counter()
                    conn.request("GET", path)
                    r = conn.getresponse()
                    assert r.status == 200
                    r.read()
                    samples.append((time.perf_counter() - t0) * 1000.0)
                samples.sort()
                p50, p95, p99 = samples[100], samples[190], samples[198]
                parts.append(f"b={req_bins}: p50={p50:.2f}ms p95={p95:.2f}ms p99={p99:.2f}ms")
                assert p95 <= gate_ms, f"{name} bins={req_bins} p95={p95:.2f}ms > {gate_ms}ms"
            print(f"OK  /histogram warm latency {name:12s} (gate p95<={gate_ms:.1f}ms): " + " | ".join(parts))
    finally:
        conn.close()

    # 3. Pinned ClickHouse 3-way SQL GROUP BY directly over raw CSVs at ALL 3 resolutions (64, 128, 256)!
    if have_ch:
        raw_abs = str(pathlib.Path(raw_dir).resolve())
        ch_checked = 0
        # Compute ALL 7 boxes x bins={64, 128, 256} directly from /raw/*.txt inside ClickHouse SQL!
        shift64 = wm_bits - min(6, wm_bits)
        shift128 = wm_bits - min(7, wm_bits)
        shift256 = wm_bits - min(8, wm_bits)
        bb64, bb128, bb256 = 1 << shift64, 1 << shift128, 1 << shift256
        subqueries = []
        for idx, (name, _) in enumerate(boxes):
            b = oracle[name]
            cond = f"wx >= {b['x0']} AND wx <= {b['x1']} AND wy >= {b['y0']} AND wy <= {b['y1']}"
            for req_bins, bb in ((64, bb64), (128, bb128), (256, bb256)):
                subqueries.append(
                    f"SELECT '{name}' AS bname, {req_bins} AS rbins, intDiv(bkt, {bb}) AS bin, count() AS c "
                    f"FROM pts WHERE {cond} GROUP BY bin"
                )
        sql = (
            "WITH raw AS ("
            "  SELECT toUnixTimestamp(ts) AS uts, lon, lat "
            "  FROM file('/raw/*.txt', 'CSV', 'id String, ts DateTime(\\'UTC\\'), lon Float64, lat Float64') "
            "  WHERE NOT (lon = 0 AND lat = 0) "
            "    AND lon >= -180 AND lon <= 180 "
            "    AND lat >= -85.05112877980659 AND lat <= 85.05112877980659"
            "), pts AS ("
            "  SELECT "
            "    if(lon = 180.0, toUInt32(0), toUInt32(least(greatest(floor(((lon + 180.0) / 360.0) * 4294967296.0), 0.0), 4294967295.0))) AS wx, "
            "    toUInt32(least(greatest(floor((1.0 - asinh(tan(radians(lat))) / pi()) / 2.0 * 4294967296.0), 0.0), 4294967295.0)) AS wy, "
            f"   intDiv(uts - {t_epoch}, {t_step}) AS bkt "
            "  FROM raw"
            ") "
            + " UNION ALL ".join(subqueries)
            + " FORMAT TabSeparated"
        )
        ch = subprocess.run(
            ["docker", "run", "--rm", "-v", f"{raw_abs}:/raw:ro",
             "--entrypoint", "clickhouse-local", ch_img, "-q", sql],
            capture_output=True, text=True, check=True,
        )
        ch_res = {(name, rb): [0] * rb for name, _ in boxes for rb in (64, 128, 256)}
        for ln in ch.stdout.splitlines():
            if not ln.strip():
                continue
            bname, rbins_s, bin_s, cnt_s = ln.split("\t")
            ch_res[(bname, int(rbins_s))][int(bin_s)] = int(cnt_s)
        for name, _ in boxes:
            for rb in (64, 128, 256):
                assert ch_res[(name, rb)] == oracle[name][str(rb)], (name, rb)
                ch_checked += 1
        print(f"OK  ClickHouse pinned SQL 3-way raw-CSV GROUP BY parity ({ch_checked} queries: {len(boxes)} boxes x bins={{64,128,256}})")

    # 4. Real-data ?max=N pixel contrast change + ?v=<fp> private immutable 200 / HEAD / reactor-inline 304.
    immut = "private, max-age=31536000, immutable"
    hdr_max_11 = meta["max_pixel"][11]
    test_max = 1 if hdr_max_11 == 50 else 50
    u_def = f"/tiles/{ds_id}/11/1686/776.png?v={vtag}"
    u_max = f"/tiles/{ds_id}/11/1686/776.png?max={test_max}&v={vtag}"
    st1, h1, png1 = http_get(u_def)
    st2, h2, png2 = http_get(u_max)
    assert st1 == 200 and st2 == 200 and h1["cache-control"] == immut and h2["cache-control"] == immut
    assert h1["etag"] != h2["etag"] and png1 != png2
    assert tile_rules.decode_png(png1)[:2] == (256, 256) and tile_rules.decode_png(png2)[:2] == (256, 256)
    st3, h3, _ = http_get(u_max, headers={"If-None-Match": h2["etag"]})
    assert st3 == 304 and h3["cache-control"] == immut
    st4, h4, _ = http_get(u_max, headers={"If-None-Match": h2["etag"]})
    assert st4 == 304 and h4["cache-control"] == immut
    deadline = time.monotonic() + 3.0
    got_inline = False
    while time.monotonic() < deadline:
        err_file.flush()
        if any(f"route=tile dataset={ds_id} status=304" in ln and "inline=1" in ln
               for ln in err_path.read_text(errors="replace").splitlines()):
            got_inline = True
            break
        time.sleep(0.05)
    assert got_inline, "expected reactor-inline 304 on ?max=N&v=<fp>"
    print(f"OK  ?max={test_max} contrast + ?v={vtag[:8]}.. private immutable 200 & reactor-inline 304 verified")

    # 5. Headless Chrome 12-tile z12 x 60-frame brush scrub + 30-frame Play gate + pixel-exact reload + screenshot!
    if not browser.available():
        skip_log.write_text("headless Chrome 60-frame scrub gate (no Google Chrome)\n", encoding="utf-8")
    else:
        n12 = 2 ** 12
        c_lon = (3372.0 / n12) * 360.0 - 180.0
        c_lat = math.degrees(math.atan(math.sinh(math.pi * (1.0 - 2.0 * 1553.5 / n12))))
        setup_js = """
        window.__blobCreated = 0; window.__blobRevoked = 0; window.__replaceCalls = 0;
        const _co = URL.createObjectURL.bind(URL), _ro = URL.revokeObjectURL.bind(URL);
        URL.createObjectURL = (b) => { window.__blobCreated++; return _co(b); };
        URL.revokeObjectURL = (u) => { window.__blobRevoked++; return _ro(u); };
        const _rs = history.replaceState.bind(history);
        history.replaceState = (...a) => { window.__replaceCalls++; return _rs(...a); };
        """
        loaded = """(() => { const tiles = [...document.querySelectorAll('#map .heat-tile')];
          return tiles.length === 12 && tiles.every((t) => {
            const cs = getComputedStyle(t);
            return t.classList.contains('leaflet-tile-loaded') && cs.visibility !== 'hidden' && Number(cs.opacity) >= 0.99 && t.look;
          }); })()"""
        with browser.Browser(1024, 768) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source=setup_js)
            chrome.open(f"http://127.0.0.1:{port}/#{ds_id}/12/{c_lat:.9f}/{c_lon:.9f}")
            chrome.wait(loaded)
            chrome.wait("""(() => {
                const c = document.getElementById('time-spark');
                const d = c.getContext('2d').getImageData(0, 0, c.width, c.height).data;
                let nz = 0; for (let i = 3; i < d.length; i += 4) if (d[i] > 0) nz++;
                return nz > 100;
            })()""")
            # Confirm Chrome's actual /histogram bbox matches the exact z12_view bbox benchmarked above!
            hist_urls = chrome.js("""performance.getEntriesByType('resource')
                .filter((e) => e.name.includes('/histogram?'))
                .map((e) => new URL(e.name).searchParams.get('bbox'))""")
            assert hist_urls and z12_bbox in hist_urls, (z12_bbox, hist_urls)

            win_b = max(1, min(2160, max_bucket // 10))
            step_b = max(1, (max_bucket - win_b) // 65)
            stats = chrome.js(f"""(async () => {{
                const mapEl = document.getElementById('map');
                const wrap = document.getElementById('time-spark-wrap');
                const toEl = document.getElementById('time-to');
                const fromEl = document.getElementById('time-from');
                const waitFrame = () => new Promise((res) => {{
                    window.addEventListener('gpstiles:frame', (e) => res(e.detail), {{once: true}});
                }});
                toEl.value = String({win_b});
                toEl.dispatchEvent(new Event('change', {{bubbles: true}}));
                await waitFrame();

                const rect = wrap.getBoundingClientRect();
                const xOfBucket = (b) => rect.left + ((b + 0.5) / ({max_bucket} + 1)) * rect.width;
                const cy = rect.top + rect.height / 2;

                let blankFrames = 0, mixedFrames = 0, tileRemovals = 0, rafSamples = 0;
                const replaceBefore = window.__replaceCalls;
                const mo = new MutationObserver((muts) => {{
                    for (const m of muts) for (const node of m.removedNodes)
                        if (node.nodeType === 1 && node.classList && node.classList.contains('heat-tile')) tileRemovals++;
                }});
                mo.observe(mapEl, {{childList: true, subtree: true}});
                let sampling = true;
                const sampleRaf = () => {{
                    if (!sampling) return;
                    rafSamples++;
                    const tiles = [...document.querySelectorAll('#map .heat-tile')];
                    if (tiles.length !== 12) blankFrames++;
                    const qs = new Set();
                    for (const t of tiles) {{
                        const cs = getComputedStyle(t);
                        if (!t.classList.contains('leaflet-tile-loaded') || cs.visibility === 'hidden' || Number(cs.opacity) < 0.9 ||
                            !t.look) blankFrames++;
                        qs.add(t.dataset.q || '');
                    }}
                    if (qs.size > 1) mixedFrames++;
                    requestAnimationFrame(sampleRaf);
                }};
                requestAnimationFrame(sampleRaf);

                wrap.dispatchEvent(new PointerEvent('pointerdown', {{
                    bubbles: true, button: 0, pointerId: 1, clientX: xOfBucket(0), clientY: cy
                }}));
                const ready = [], commit = [], seenQ = new Set();
                const wallStart = performance.now();
                for (let i = 1; i <= 60; i++) {{
                    const lo = i * {step_b};
                    const p = waitFrame();
                    const t0 = performance.now();
                    wrap.dispatchEvent(new PointerEvent('pointermove', {{
                        bubbles: true, button: 0, buttons: 1, pointerId: 1, clientX: xOfBucket(lo), clientY: cy
                    }}));
                    const d = await p;
                    ready.push(d.readyMs);
                    commit.push(performance.now() - t0);
                    seenQ.add(d.q);
                }}
                const wallMs = performance.now() - wallStart;
                wrap.dispatchEvent(new PointerEvent('pointerup', {{
                    bubbles: true, button: 0, pointerId: 1, clientX: xOfBucket(60 * {step_b}), clientY: cy
                }}));

                // Exercise Play mode for 60 consecutive fixed-width ~6h frames on real T-Drive!
                fromEl.value = '0';
                fromEl.dispatchEvent(new Event('input', {{bubbles: true}}));
                toEl.value = String({win_b});
                toEl.dispatchEvent(new Event('change', {{bubbles: true}}));
                let primed = await waitFrame(); // maybe one for the first of the two changes comes before it
                while (primed.t1 - primed.t0 !== {(win_b + 1) * t_step - 1}) primed = await waitFrame();
                const primedSpan = primed.t1 - primed.t0;
                const playCommits = [];
                let lastPlay = performance.now();
                let playWindowSpan = 0;
                await new Promise((resolve) => {{
                    const onF = (e) => {{
                        const now = performance.now();
                        playCommits.push(now - lastPlay);
                        lastPlay = now;
                        playWindowSpan = e.detail.t1 - e.detail.t0;
                        if (playCommits.length >= 60) {{
                            window.removeEventListener('gpstiles:frame', onF);
                            document.getElementById('time-play').click();
                            resolve();
                        }}
                    }};
                    window.addEventListener('gpstiles:frame', onF);
                    document.getElementById('time-play').click();
                }});

                sampling = false;
                mo.disconnect();
                await new Promise((r) => setTimeout(r, 30));
                ready.sort((a, b) => a - b);
                commit.sort((a, b) => a - b);
                const playTail = playCommits.slice(1).sort((a, b) => a - b);
                const pct = (a, q) => a[Math.min(a.length - 1, Math.floor(a.length * q))];
                const freshUrls = new Set(
                    performance.getEntriesByType('resource')
                        .filter((e) => e.name.includes('/tiles/{ds_id}/12/') && e.name.includes('t0=') && e.transferSize > 0)
                        .map((e) => e.name)
                );
                return {{
                    visibleTiles: document.querySelectorAll('#map .heat-tile').length,
                    distinctFrames: seenQ.size,
                    blankFrames, mixedFrames, tileRemovals, rafSamples,
                    blobCreated: window.__blobCreated, blobRevoked: window.__blobRevoked,
                    replaceDuringScrub: window.__replaceCalls - replaceBefore,
                    freshTileFetches: freshUrls.size,
                    primedSpan, playWindowSpan,
                    readyP50: pct(ready, 0.50), readyP95: pct(ready, 0.95), readyP99: ready[ready.length - 1],
                    commitP50: pct(commit, 0.50), commitP95: pct(commit, 0.95), avgCommitMs: wallMs / 60.0,
                    playP50: pct(playTail, 0.50), playP95: pct(playTail, 0.95),
                }};
            }})()""")

            assert stats["visibleTiles"] == 12, stats
            assert stats["distinctFrames"] == 60, stats
            assert stats["blankFrames"] == 0, stats
            assert stats["mixedFrames"] == 0, stats
            assert stats["tileRemovals"] == 0, stats
            assert stats["blobCreated"] == stats["blobRevoked"] == 0, stats  # tiles are painted from numbers
            assert stats["freshTileFetches"] >= 60 * 12, stats
            assert stats["primedSpan"] == stats["playWindowSpan"] == (win_b + 1) * t_step - 1, stats
            assert stats["readyP95"] <= 16.7, f"Chrome scrub ready p95 {stats['readyP95']:.2f}ms > 16.7ms ({stats})"
            assert stats["commitP50"] <= 18.0 and stats["commitP95"] <= 22.0 and stats["avgCommitMs"] <= 19.0, stats
            assert stats["playP50"] <= 18.5 and stats["playP95"] <= 22.0, stats
            print(
                f"OK  Chrome 12-tile z12 x 60-frame brush + 60-frame Play: "
                f"ready p50={stats['readyP50']:.2f}ms p95={stats['readyP95']:.2f}ms p99={stats['readyP99']:.2f}ms (<=16.7ms), "
                f"commit p50={stats['commitP50']:.2f}ms p95={stats['commitP95']:.2f}ms avg={stats['avgCommitMs']:.2f}ms, "
                f"play p50={stats['playP50']:.2f}ms p95={stats['playP95']:.2f}ms, "
                f"blank=0, mixed=0, removals=0, blobs={stats['blobCreated']}/{stats['blobRevoked']}, fresh={stats['freshTileFetches']}"
            )

            # Set active Beijing window + opt-in "Scale to window" contrast and capture screenshot!
            lo_shot = max(1, max_bucket // 4)
            hi_shot = min(max_bucket - 1, lo_shot + max(1, max_bucket // 6))
            chrome.js(f"""(() => {{
                const a = document.getElementById('time-from'), b = document.getElementById('time-to');
                a.value = '{lo_shot}'; a.dispatchEvent(new Event('input', {{bubbles: true}}));
                b.value = '{hi_shot}'; b.dispatchEvent(new Event('change', {{bubbles: true}}));
            }})()""")
            looks = "[...new Set([...document.querySelectorAll('#map .heat-tile')].map((t) => t.look))]"
            chrome.wait(f"{looks}.length === 1 && state.committedQ.includes('t0=')")
            was = chrome.js(looks)[0]
            chrome.click("#time-contrast")
            chrome.wait("document.getElementById('time-contrast').checked && location.hash.includes('contrast=1')")
            chrome.wait(f"{looks}.length === 1 && {looks}[0] !== {json.dumps(was)}")
            chrome.wait(loaded)
            chrome.screenshot(str(ROOT / "build/validate/step-28.png"))

            # Reload exact shared URL hash and verify pixel-exact bounds & full state restore!
            shared = chrome.js("location.href")
            want_leg = chrome.js("document.getElementById('legend-max').textContent")
            want_in_view = chrome.js("document.getElementById('in-view').textContent")
            want_tiles = chrome.js("[...document.querySelectorAll('#map .heat-tile')].map((t) => t.dataset.tile).sort()")
            want_hist_bbox = chrome.js("""performance.getEntriesByType('resource')
                .filter((e) => e.name.includes('/histogram?'))
                .map((e) => new URL(e.name).searchParams.get('bbox')).pop()""")
            chrome.open("about:blank")
            chrome.wait("location.href === 'about:blank'")
            chrome.open(shared)
            chrome.wait(loaded)
            chrome.wait(f"document.getElementById('in-view').textContent === {json.dumps(want_in_view)}")
            got_tiles = chrome.js("[...document.querySelectorAll('#map .heat-tile')].map((t) => t.dataset.tile).sort()")
            got_hist_bbox = chrome.js("""performance.getEntriesByType('resource')
                .filter((e) => e.name.includes('/histogram?'))
                .map((e) => new URL(e.name).searchParams.get('bbox')).pop()""")
            assert got_tiles == want_tiles and got_hist_bbox == want_hist_bbox, (got_tiles, want_tiles, got_hist_bbox, want_hist_bbox)
            assert chrome.js("document.getElementById('time-from').value") == str(lo_shot)
            assert chrome.js("document.getElementById('time-to').value") == str(hi_shot)
            assert chrome.js("document.getElementById('time-contrast').checked") is True
            assert chrome.js("document.getElementById('legend-max').textContent") == want_leg
            assert chrome.problems() == {}, chrome.problems()
            print(f"OK  Chrome URL hash reload restored exact tiles & view ({want_in_view} pts, contrast=1, legend={want_leg}) & saved build/validate/step-28.png")
finally:
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
    err_file.close()
PY

if [ -f "$tmp_dir/py_skips.txt" ]; then
    while IFS= read -r sk; do
        [ -n "$sk" ] && add_skip "$sk"
    done < "$tmp_dir/py_skips.txt"
fi

if [ -n "$SKIP_REASONS" ]; then
    echo "STEP 28 VALIDATION INCOMPLETE (SKIPPED: $SKIP_REASONS)"
else
    echo "STEP 28 VALIDATION PASSED"
fi

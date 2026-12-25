#!/bin/bash
# step-19.sh: validates step 19 (DESIGN §12.8): Stage 6 rows in DESIGN/TESTING match tools/review.sh,
# README cites prior art (datamaps, adsb.exposed) and links to count_cell() in src/render.c,
# parent-narrowed area queries and dense shared-lower-bound PNG rendering match pre-step-19 (2a15d22)
# and the independent Python oracle (full CSV export, slow counts, decoded dense-tile pixels), OSM
# Berlin (DESIGN §13: 3,629,351) shows measured actual probe reduction vs 2a15d22 when
# data/build/osm-gps.gpt exists, and real-binary durability proves FSYNC(REG, full flushed size) ->
# RENAMEAT(pinned dir) -> FSYNC(DIR, target=1, tmp=0) plus EIO/EROFS/EBADF/EINVAL for BOTH absolute
# and relative paths on macOS.
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

make --no-print-directory -s all > /dev/null || fail "build failed"

# 1. Stage 6 step tables match tools/review.sh's parser for steps 19–23.
for s in 19 20 21 22 23; do
    drows=$(sed -n '/^## 12\. /,/^## 13\. /p' docs/DESIGN.md | grep -E "^\| $s[ |]")
    trows=$(sed -n '/^## 9\. /,/^## 10\. /p' docs/TESTING.md | grep -E "^\| $s \|")
    dcount=$(printf '%s\n' "$drows" | grep -c '^|')
    tcount=$(printf '%s\n' "$trows" | grep -c '^|')
    [ "$dcount" = 2 ] && [ "$tcount" = 1 ] || fail "step $s rows in DESIGN ($dcount) / TESTING ($tcount)"
    printf '%s\n' "$drows" | grep -q '21 empty files' && fail "step $s leaked §8 table row"
done
ok "DESIGN §12.8 and TESTING §9 match tools/review.sh for steps 19–23 (2 DESIGN rows + 1 TESTING row each)"

# 2. README prior-art citations and dynamically resolved count_cell() line anchor.
compared=$(sed -n '/^### Compared with tools you may know/,/^## /p' README.md)
printf '%s\n' "$compared" | grep -q 'github.com/e-n-f/datamaps' || fail "README missing datamaps citation"
printf '%s\n' "$compared" | grep -q 'github.com/ClickHouse/adsb.exposed' || fail "README missing adsb.exposed citation"
anchor=$(sed -n 's/.*src\/render\.c#L\([0-9][0-9]*\).*/\1/p' README.md | head -n 1)
[ -n "$anchor" ] || fail "README missing src/render.c#L<N> link"
sed -n "${anchor}p" src/render.c | grep -q 'count_cell(' ||
    fail "README anchor src/render.c#L$anchor does not declare count_cell()"
ok "README cites prior art (e-n-f/datamaps and ClickHouse/adsb.exposed) and src/render.c#L$anchor declares count_cell()"

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step19.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

# 3. Area count/export + dense rendered PNG parity against pre-step-19 baseline (2a15d22) AND Python oracles.
base_commit="2a15d22"
git cat-file -e "$base_commit^{commit}" 2>/dev/null || fail "baseline commit $base_commit not found"
mkdir "$work/base" || exit 1
git archive "$base_commit" | tar -x -C "$work/base" || fail "can't export $base_commit"
env -u MAKEFLAGS -u MFLAGS make -C "$work/base" -s all B=build > /dev/null 2>&1 ||
    fail "baseline ($base_commit) failed to build"

tdrive_arg=""
if [ -f "$ROOT/data/build/tdrive.gpt" ]; then
    tdrive_arg="$ROOT/data/build/tdrive.gpt"
fi

python3 -I -B - "$work/base/build/gpstiles" "$ROOT/build/gpstiles" "$work" "$ROOT/tests" "$tdrive_arg" <<'PY' || fail "parity check failed"
import importlib.util, json, os, pathlib, random, subprocess, sys, time, urllib.request
old_bin, new_bin, work, tests, tdrive_gpt = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3]), pathlib.Path(sys.argv[4]), sys.argv[5]
def load_oracle(name):
    spec = importlib.util.spec_from_file_location(name, tests / "oracle" / f"{name}.py")
    mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
    return mod
gpt, box_rules, tile_rules = load_oracle("gpt_rules"), load_oracle("box_rules"), load_oracle("tile_rules")

opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))  # direct loopback, never proxy

rng = random.Random(19)
cx, cy = 3_536_000_000, 1_626_000_000
pts = []
while len(pts) < 10_000:
    mask = (1 << rng.randrange(8, 30)) - 1
    pts += [(cx ^ (rng.getrandbits(32) & mask), cy ^ (rng.getrandbits(32) & mask))] * rng.choice([1, 1, 3])
pts = pts[:10_000]
pts[0], pts[1] = (0, 0), (2**32 - 1, 2**32 - 1)
codes = [gpt.code_of(x, y) for x, y in pts]
sorted_xy = sorted((gpt.code_of(x, y), x, y) for x, y in pts)

pts_file = work / "cluster.pts"
gpt_file = work / "cluster.gpt"
pts_file.write_bytes(gpt.to_le_bytes(codes))
assert subprocess.run([new_bin, "build", "-o", str(gpt_file), str(pts_file)], capture_output=True).returncode == 0

# Dense 300,000-point dataset (> 262,144 split threshold) so render_count() exercises tilefile_lower_bound() at zoom 0.
dense_codes = []
while len(dense_codes) < 300_000:
    px, py = rng.randrange(256), rng.randrange(256)
    reps = rng.choice([1, 5, 50, 500])
    c = gpt.code_of((px << 24) + rng.randrange(1 << 24), (py << 24) + rng.randrange(1 << 24))
    dense_codes.extend([c] * reps)
dense_codes = dense_codes[:300_000]
dense_pts = work / "dense.pts"
dense_gpt = work / "dense.gpt"
dense_pts.write_bytes(gpt.to_le_bytes(dense_codes))
assert subprocess.run([new_bin, "build", "-o", str(dense_gpt), str(dense_pts)], capture_output=True).returncode == 0

def stop_server(proc, log):
    if proc is not None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill(); proc.wait()
    if log is not None:
        log.close()

def start_server(binary, gpt_paths, log_path):
    log = open(log_path, "w+")
    proc = subprocess.Popen([binary, "serve", "--port", "0", *map(str, gpt_paths)], stdout=log, stderr=log)
    try:
        for _ in range(50):
            log.seek(0)
            for line in log.read().splitlines():
                if line.startswith("gpstiles serve: http://127.0.0.1:"):
                    port = int(line.rsplit(":", 1)[1].rstrip("/"))
                    return proc, port, log
            if proc.poll() is not None:
                break
            time.sleep(0.1)
        raise RuntimeError(f"server did not start: {binary}")
    except Exception:
        stop_server(proc, log)
        raise

def deg_bbox(x0, y0, x1, y1):
    return f"{box_rules.lon_of_x(x0 + 0.5):.17g},{box_rules.lat_of_y(y1 + 0.5):.17g},{box_rules.lon_of_x(x1 + 0.5):.17g},{box_rules.lat_of_y(y0 + 0.5):.17g}"

def get(port, path):
    with opener.open(f"http://127.0.0.1:{port}{path}", timeout=30) as r:
        return r.read()

serve_files = [gpt_file, dense_gpt] + ([pathlib.Path(tdrive_gpt)] if tdrive_gpt else [])
old_p = old_l = new_p = new_l = None
try:
    old_p, old_port, old_l = start_server(old_bin, serve_files, work / "old.log")
    new_p, new_port, new_l = start_server(new_bin, serve_files, work / "new.log")

    boxes = ["-180,-85.05112877980659,180,85.05112877980659",
             "-180,-85.05112877980659,-180,-85.05112877980659",
             "180,85.05112877980659,180,85.05112877980659"]
    for _ in range(27):
        x, y = rng.choice(pts)
        half = 1 << rng.randrange(4, 28)
        boxes.append(deg_bbox(max(x - half, 0), max(y - half // 2, 0), min(x + half, 2**32 - 1), min(y + half, 2**32 - 1)))

    for bbox in boxes:
        box = box_rules.parse_bbox(bbox)
        slow = box_rules.slow_count(pts, box)
        c_old = get(old_port, f"/api/datasets/cluster/count?bbox={bbox}")
        c_new = get(new_port, f"/api/datasets/cluster/count?bbox={bbox}")
        assert c_old == c_new, (bbox, c_old, c_new)
        assert json.loads(c_new)["count"] == slow, (bbox, c_new, slow)
        e_old = get(old_port, f"/api/datasets/cluster/export.csv?bbox={bbox}&limit=10000")
        e_new = get(new_port, f"/api/datasets/cluster/export.csv?bbox={bbox}&limit=10000")
        assert e_old == e_new, (bbox, "CSV export differs from baseline")
        rows = e_new.decode().splitlines()
        assert rows[0] == "lon,lat" and len(rows) - 1 == slow, (bbox, len(rows) - 1, slow)
        expected_xy = [(x, y) for _, x, y in sorted_xy if box[0] <= x <= box[2] and box[1] <= y <= box[3]]
        for row, (ex, ey) in zip(rows[1:], expected_xy):
            rlon, rlat = map(float, row.split(","))
            assert abs(rlon - box_rules.lon_of_x(ex)) < 1e-5 and abs(rlat - box_rules.lat_of_y(ey)) < 1e-5, (row, ex, ey)

    # Render PNG pixel-for-pixel parity across 8 tiles (zooms 0..24) on cluster.gpt, PLUS dense 300,000-pt tile 0/0/0
    # verified both pixel-for-pixel against 2a15d22 AND against Python tile_rules.color().
    sample_tiles = [(0, 0, 0)]
    for z in (2, 4, 8, 12, 16, 20, 24):
        tx, ty = gpt.tile_of(codes[rng.randrange(len(codes))], z)
        sample_tiles.append((z, tx, ty))
    for z, tx, ty in sample_tiles:
        p_old = get(old_port, f"/tiles/cluster/{z}/{tx}/{ty}.png")
        p_new = get(new_port, f"/tiles/cluster/{z}/{tx}/{ty}.png")
        assert tile_rules.decode_png(p_old) == tile_rules.decode_png(p_new), (z, tx, ty)

    d_old = get(old_port, "/tiles/dense/0/0/0.png")
    d_new = get(new_port, "/tiles/dense/0/0/0.png")
    w, h, pixels = tile_rules.decode_png(d_new)
    assert tile_rules.decode_png(d_old) == (w, h, pixels), "dense 300,000-pt tile 0/0/0 PNG pixels differ from 2a15d22"
    assert (w, h) == (256, 256)
    expected_counts = tile_rules.pixel_counts(dense_codes, 0, 0, 0, gpt.x_of, gpt.y_of)
    max_px = max(expected_counts.values())
    for py in range(256):
        for px in range(256):
            assert pixels[py][px] == tile_rules.color(expected_counts.get((px, py), 0), max_px), (px, py)

    if tdrive_gpt:
        for bbox in ("116.3,39.85,116.5,40.0", "116.55,40.03,116.65,40.10", "116.38,39.90,116.41,39.92", "-180,-85,180,85"):
            assert get(old_port, f"/api/datasets/tdrive/count?bbox={bbox}") == get(new_port, f"/api/datasets/tdrive/count?bbox={bbox}"), bbox
            assert get(old_port, f"/api/datasets/tdrive/export.csv?bbox={bbox}&limit=1000") == get(new_port, f"/api/datasets/tdrive/export.csv?bbox={bbox}&limit=1000"), bbox
        assert tile_rules.decode_png(get(old_port, "/tiles/tdrive/0/0/0.png")) == tile_rules.decode_png(get(new_port, "/tiles/tdrive/0/0/0.png"))
        print("  ok  parity: 30 cluster boxes (= 2a15d22 = Python slow count & full CSV), 8 PNGs + dense 300k tile (= 2a15d22 = Python pixels), and T-Drive (4 boxes + world PNG)")
    else:
        print("  ok  parity: 30 cluster boxes (= 2a15d22 = Python slow count & full CSV) and 8 PNGs + dense 300k tile (= 2a15d22 = Python pixels)")
        print("  SKIPPED (T-Drive parity): no data/build/tdrive.gpt")
finally:
    stop_server(old_p, old_l)
    stop_server(new_p, new_l)
PY

# 4. Measured actual probe comparison on OSM Berlin (13.2,52.4,13.6,52.6 -> DESIGN §13: 3,629,351) vs 2a15d22.
if [ -f "$ROOT/data/build/osm-gps.gpt" ]; then
    cat <<'EOF' > "$work/osm_new.c"
#include <inttypes.h>
#include <stdio.h>
#include "area.h"
#include "tilefile.h"
int main(int argc, char **argv)
{
    struct tilefile tf;
    if (argc < 3 || tilefile_open(argv[1], &tf) != TILEFILE_OK) return 1;
    struct area_box box;
    const char *why = NULL;
    if (area_parse_bbox(argv[2], &box, &why) != 0) { tilefile_close(&tf); return 2; }
    struct area_stats st;
    uint64_t count = area_count_stats(&tf, &box, &st);
    printf("count=%" PRIu64 " searches=%" PRIu64 " probes=%" PRIu64 "\n", count, st.searches, st.comparisons);
    tilefile_close(&tf);
    return 0;
}
EOF
    cc -std=c11 -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc "$work/osm_new.c" src/ahead.c src/area.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/for64.c src/geo.c src/import.c -lm -lz -o "$work/osm_new" ||
        fail "failed to build osm_new"
    # Instrument 2a15d22's tilefile.c to count actual lower_bound probes on the exact same query (after #include "tilefile.h").
    python3 -I -B - "$work/base/src/tilefile.c" "$work/base_tilefile_counted.c" <<'PY' || fail "can't instrument baseline tilefile.c"
import pathlib, sys
src = pathlib.Path(sys.argv[1]).read_text()
inc = '#include "tilefile.h"'
needle = "        if (tilefile_code(tf, middle) < value)"
assert src.count(inc) == 1 and src.count(needle) == 1
src = src.replace(inc, inc + "\nextern uint64_t g_base_probes;", 1)
src = src.replace(needle, "        g_base_probes++;\n" + needle, 1)
pathlib.Path(sys.argv[2]).write_text(src)
PY
    cat <<'EOF' > "$work/osm_old.c"
#include <inttypes.h>
#include <stdio.h>
#include "area.h"
#include "tilefile.h"
uint64_t g_base_probes = 0;
int main(int argc, char **argv)
{
    struct tilefile tf;
    if (argc < 3 || tilefile_open(argv[1], &tf) != TILEFILE_OK) return 1;
    struct area_box box;
    const char *why = NULL;
    if (area_parse_bbox(argv[2], &box, &why) != 0) { tilefile_close(&tf); return 2; }
    uint64_t count = area_count(&tf, &box);
    printf("count=%" PRIu64 " probes=%" PRIu64 "\n", count, g_base_probes);
    tilefile_close(&tf);
    return 0;
}
EOF
    cc -std=c11 -O2 -I"$work/base/src" "$work/osm_old.c" "$work/base/src/area.c" "$work/base_tilefile_counted.c" \
        "$work/base/src/geo.c" "$work/base/src/import.c" -lm -o "$work/osm_old" || fail "failed to build osm_old"
    out_old=$("$work/osm_old" "$ROOT/data/build/osm-gps.gpt" "13.2,52.4,13.6,52.6") || fail "osm_old failed"
    out_new=$("$work/osm_new" "$ROOT/data/build/osm-gps.gpt" "13.2,52.4,13.6,52.6") || fail "osm_new failed"
    c_old=$(printf '%s\n' "$out_old" | sed 's/.*count=\([0-9]*\).*/\1/')
    p_old=$(printf '%s\n' "$out_old" | sed 's/.*probes=\([0-9]*\).*/\1/')
    c_new=$(printf '%s\n' "$out_new" | sed 's/.*count=\([0-9]*\).*/\1/')
    p_new=$(printf '%s\n' "$out_new" | sed 's/.*probes=\([0-9]*\).*/\1/')
    [ "$c_old" = 3629351 ] && [ "$c_new" = 3629351 ] || fail "OSM Berlin count old=$c_old new=$c_new expected 3629351"
    [ "$((p_new * 5))" -lt "$p_old" ] || fail "OSM Berlin probes $p_new not >5x below baseline $p_old"
    ok "OSM Berlin (2.68B pts, DESIGN §13): $out_new vs 2a15d22 $out_old"
else
    echo "  SKIPPED (OSM Berlin stats): no data/build/osm-gps.gpt"
fi

# 5. Real-binary fsync + renameat durability verification on macOS using a __DATA,__interpose dylib in $work.
if [ "$(uname -s)" != "Darwin" ]; then
    echo "  SKIPPED (fsync interpose): needs macOS (__DATA,__interpose)"
    exit 0
fi
cat <<'EOF' > "$work/fsync_shim.c"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail_code(const char *val)
{
    if (val == NULL || val[0] == '\0') return 0;
    if (strcmp(val, "EIO") == 0) return EIO;
    if (strcmp(val, "EINVAL") == 0) return EINVAL;
    if (strcmp(val, "EROFS") == 0) return EROFS;
    if (strcmp(val, "EBADF") == 0) return EBADF;
    return 0;
}

static void log_line(const char *line)
{
    const char *log_path = getenv("FSYNC_LOG");
    if (log_path != NULL && log_path[0] != '\0') {
        FILE *f = fopen(log_path, "a");
        if (f != NULL) {
            fputs(line, f);
            fputc('\n', f);
            fclose(f);
        }
    }
}

static int my_rename(const char *from, const char *to)
{
    char buf[MAXPATHLEN + 32];
    snprintf(buf, sizeof buf, "RENAME\t%s", to);
    log_line(buf);
    return rename(from, to);
}

static int my_renameat(int fromfd, const char *from, int tofd, const char *to)
{
    char fdir[MAXPATHLEN], tdir[MAXPATHLEN];
    if (fcntl(fromfd, F_GETPATH, fdir) != 0) strcpy(fdir, "?");
    if (fcntl(tofd, F_GETPATH, tdir) != 0) strcpy(tdir, "?");
    char buf[2 * MAXPATHLEN + 64];
    snprintf(buf, sizeof buf, "RENAMEAT\t%s\t%s\t%s", fdir, tdir, to);
    log_line(buf);
    return renameat(fromfd, from, tofd, to);
}

static int my_fsync(int fd)
{
    struct stat st;
    int have_stat = fstat(fd, &st) == 0;
    int is_dir = have_stat && S_ISDIR(st.st_mode);
    char path[MAXPATHLEN];
    if (fcntl(fd, F_GETPATH, path) != 0)
        strcpy(path, "?");
    char buf[MAXPATHLEN + 96];
    if (is_dir) {
        const char *target = getenv("FSYNC_EXPECT_TARGET");
        struct stat tst;
        int target_exists = (target != NULL && target[0] != '\0' && fstatat(fd, target, &tst, 0) == 0) ? 1 : 0;
        int tmp_left = 0;
        int dupfd = dup(fd);
        if (dupfd >= 0) {
            DIR *d = fdopendir(dupfd);
            if (d != NULL) {
                rewinddir(d);
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (strstr(de->d_name, ".tmp-") != NULL)
                        tmp_left = 1;
                }
                closedir(d);
            } else {
                close(dupfd);
            }
        }
        snprintf(buf, sizeof buf, "FSYNC\tDIR\t%d\t%d\t%s", target_exists, tmp_left, path);
    } else {
        snprintf(buf, sizeof buf, "FSYNC\tREG\t%lld\t%s", have_stat ? (long long)st.st_size : -1LL, path);
    }
    log_line(buf);
    int inject = fail_code(getenv(is_dir ? "FSYNC_FAIL_DIR" : "FSYNC_FAIL_REG"));
    if (inject != 0) {
        errno = inject;
        return -1;
    }
    return fsync(fd);
}

struct interpose { const void *replacement; const void *original; };
__attribute__((used, section("__DATA,__interpose")))
static const struct interpose interposes[] = {
    { (const void *)my_fsync, (const void *)fsync },
    { (const void *)my_rename, (const void *)rename },
    { (const void *)my_renameat, (const void *)renameat },
};
EOF
cc -dynamiclib -O2 "$work/fsync_shim.c" -o "$work/libfsync_shim.dylib" || fail "failed to build fsync interpose dylib"

python3 -I -B - "$ROOT/build/gpstiles" "$work" "$ROOT/tests/fixtures/tdrive_small.txt" <<'PY' || fail "fsync durability check failed"
import os, pathlib, subprocess, sys
gpstiles, work, fixture = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3]
dylib = str(work / "libfsync_shim.dylib")
out_abs = work / "fsync_abs"
out_rel = work / "fsync_rel"
out_abs.mkdir(); out_rel.mkdir()
in_pts = work / "seed.pts"
in_gpt = work / "seed.gpt"
assert subprocess.run([gpstiles, "import", "--lon-col", "3", "--lat-col", "4", "-o", str(in_pts), fixture], check=True, capture_output=True).returncode == 0
assert subprocess.run([gpstiles, "build", "-o", str(in_gpt), str(in_pts)], check=True, capture_output=True).returncode == 0

abs_cmds = [
    ("import", out_abs / "a.pts", out_abs, None, [gpstiles, "import", "--lon-col", "3", "--lat-col", "4", "-o", str(out_abs / "a.pts"), fixture]),
    ("build",  out_abs / "a.gpt", out_abs, None, [gpstiles, "build", "--tmp", str(work), "-o", str(out_abs / "a.gpt"), str(in_pts)]),
    ("render", out_abs / "a.png", out_abs, None, [gpstiles, "render", str(in_gpt), "0", "0", "0", "-o", str(out_abs / "a.png")]),
]
rel_cmds = [
    ("import-rel", out_rel / "r.pts", out_rel, out_rel, [gpstiles, "import", "--lon-col", "3", "--lat-col", "4", "-o", "r.pts", fixture]),
    ("build-rel",  out_rel / "r.gpt", out_rel, out_rel, [gpstiles, "build", "--tmp", str(work), "-o", "r.gpt", str(in_pts)]),
    ("render-rel", out_rel / "r.png", out_rel, out_rel, [gpstiles, "render", str(in_gpt), "0", "0", "0", "-o", "r.png"]),
]
all_cmds = abs_cmds + rel_cmds

def run_with_shim(cmd, log, target_name, cwd=None, fail_reg="", fail_dir=""):
    env = {**os.environ, "DYLD_INSERT_LIBRARIES": dylib, "FSYNC_LOG": str(log), "FSYNC_EXPECT_TARGET": target_name}
    if fail_reg: env["FSYNC_FAIL_REG"] = fail_reg
    if fail_dir: env["FSYNC_FAIL_DIR"] = fail_dir
    if log.exists(): log.unlink()
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=30)

# 5a. Normal run (absolute AND relative -o): require RENAMEAT with pinned parent dir fd, never pathname rename().
for name, target, expected_dir, cwd, cmd in all_cmds:
    log = work / f"log_{name}.txt"
    r = run_with_shim(cmd, log, target.name, cwd=cwd)
    assert r.returncode == 0 and r.stderr == "", (name, r)
    lines = log.read_text().splitlines()
    assert len(lines) == 3, (name, lines)
    p0 = lines[0].split("\t")
    p1 = lines[1].split("\t")
    p2 = lines[2].split("\t")
    assert p0[:2] == ["FSYNC", "REG"] and ".tmp-" in p0[3] and int(p0[2]) == target.stat().st_size > 0, (name, p0, target.stat().st_size)
    assert p1[0] == "RENAMEAT" and os.path.samefile(p1[1], expected_dir) and os.path.samefile(p1[2], expected_dir) and p1[3] == target.name, (name, p1, expected_dir)
    assert p2[:4] == ["FSYNC", "DIR", "1", "0"] and os.path.samefile(p2[4], expected_dir), (name, p2, expected_dir)

# 5b. Regular-file fsync failure (EIO and EINVAL) on BOTH abs & rel: aborts BEFORE renameat, old output untouched, zero .tmp-*.
for err, msg in [("EIO", "Input/output error"), ("EINVAL", "Invalid argument")]:
    for name, target, expected_dir, cwd, cmd in all_cmds:
        target.write_bytes(b"keep-old-bytes")
        log = work / f"log_reg_{err}_{name}.txt"
        r = run_with_shim(cmd, log, target.name, cwd=cwd, fail_reg=err)
        assert r.returncode == 1 and msg in r.stderr and len(r.stderr.splitlines()) == 1, (name, err, r)
        assert target.read_bytes() == b"keep-old-bytes", (name, err, "existing output modified")
        assert not any(".tmp-" in p.name for p in expected_dir.iterdir()), (name, err, list(expected_dir.iterdir()))
        assert all(not ln.startswith("RENAME") for ln in log.read_text().splitlines()), (name, err, log.read_text())

# 5c. Parent-dir fsync failures (EIO, EROFS, EBADF) on BOTH abs & rel: exit 1, 1 stderr line, NO "left behind".
for err, msg in [("EIO", "Input/output error"), ("EROFS", "Read-only file system"), ("EBADF", "Bad file descriptor")]:
    for name, target, expected_dir, cwd, cmd in all_cmds:
        target.write_bytes(b"old")
        log = work / f"log_dir_{err}_{name}.txt"
        r = run_with_shim(cmd, log, target.name, cwd=cwd, fail_dir=err)
        lines = r.stderr.splitlines()
        assert r.returncode == 1 and len(lines) == 1, (name, err, r)
        assert f"written, but directory sync failed ({msg})" in lines[0] and "left behind" not in lines[0], (name, err, lines)
        assert target.read_bytes() != b"old", (name, err, "renameat should have published before dir fsync")
        assert not any(".tmp-" in p.name for p in expected_dir.iterdir()), (name, err, list(expected_dir.iterdir()))

# 5d. Parent-dir fsync EINVAL on BOTH abs & rel: tolerated (exit 0).
for name, target, expected_dir, cwd, cmd in all_cmds:
    log = work / f"log_dir_einval_{name}.txt"
    r = run_with_shim(cmd, log, target.name, cwd=cwd, fail_dir="EINVAL")
    assert r.returncode == 0 and r.stderr == "", (name, r)

print("  ok  fsync durability (import, build, render; abs + rel paths): FSYNC(REG, full) -> RENAMEAT(pinned dir) -> FSYNC(DIR, target=1, tmp=0) · file EIO/EINVAL abort pre-rename · dir EIO/EROFS/EBADF fail cleanly · dir EINVAL tolerated")
PY

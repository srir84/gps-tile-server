#!/bin/bash
# step-37.sh: validates Step 37 (v3.0.0 exact single-polygon GET ?poly=):
#   - Step 19 standalone area.o link check & Step 30 README code anchor check
#   - Independent Python big-int winding oracle cross-checked against real PostGIS SRID-0 ST_Covers
#     (gpstiles-bench-postgis:pg16.16-p3.7.0) and live gpstiles serve across synthetic edge fixtures
#     AND real subsets of T-Drive / NYC / AIS when present in data/raw/
#   - make wasm compatibility check (src/area.c compiles cleanly under Emscripten -Werror)
#   - Stripped binary size gate: native + manylinux_2_28-{x86_64,aarch64} (<= +16,384 B x86_64
#     delta vs Step 36 445,008 B = <= 461,392 B; hard <= 524,288 B; ARM64 ceiling_gap >= 8,192 B)
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step37.XXXXXX") || exit 1
pg_cid=""
cleanup() {
    if [ -n "$pg_cid" ]; then
        docker rm -f "$pg_cid" >/dev/null 2>&1 || true
    fi
    rm -rf "$work"
}
trap cleanup EXIT

skipped=0
require_all="${STEP37_REQUIRE_ALL:-0}"
if [ "$require_all" = "1" ]; then
    if [ "${STEP37_SKIP_POSTGIS:-0}" = "1" ] || [ "${STEP37_SKIP_WASM:-0}" = "1" ] ||
       [ "${STEP37_SKIP_MANYLINUX:-0}" = "1" ] || [ "${STEP37_SKIP_DOCKER:-0}" = "1" ]; then
        fail "STEP37_REQUIRE_ALL=1 cannot be combined with STEP37_SKIP_* overrides"
    fi
fi

# 1. Build native binary and verify Step 19 standalone area.o link + Step 30 README anchors.
make --no-print-directory -s build/gpstiles || fail "make build/gpstiles failed"

cat <<'EOF' > "$work/area_link.c"
#include <stdint.h>
#include "area.h"
#include "tilefile.h"
int main(void) {
    struct area_polygon poly;
    return area_parse_poly("-74.02,40.70,-73.96,40.70,-73.99,40.78", &poly) == AREA_OK ? 0 : 1;
}
EOF
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc \
    "$work/area_link.c" src/ahead.c src/area.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/for64.c src/geo.c src/import.c \
    -lm -lz -o "$work/area_link" && "$work/area_link" || fail "Step 19 standalone area.o link check failed"
STEP30_SKIP_DOCKER=1 bash "$ROOT/tests/validate/step-30.sh" >/dev/null || fail "step-30.sh anchor check failed"
ok "Step 19 standalone area.o link (with polygon symbols) & Step 30 README anchors passed"

# 2. PostGIS SRID-0 ST_Covers differential cross-check vs Python big-int oracle & live gpstiles serve!
PG_IMAGE="${STEP37_POSTGIS_IMAGE:-}"
if [ -z "$PG_IMAGE" ] && command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    for cand in gpstiles-bench-postgis:pg16.16-p3.7.0 postgis/postgis:16-3.4; do
        if docker image inspect "$cand" >/dev/null 2>&1; then
            PG_IMAGE="$cand"
            break
        fi
    done
fi

if [ "${STEP37_SKIP_POSTGIS:-0}" = "1" ]; then
    echo "  SKIPPED (PostGIS SRID-0 ST_Covers cross-check): STEP37_SKIP_POSTGIS=1"
    skipped=1
elif [ -n "$PG_IMAGE" ]; then
    pg_cid=$(docker run -d --rm --cpus=2 --memory=1g \
        -e POSTGRES_PASSWORD=gpstest -e POSTGRES_USER=postgres -e POSTGRES_DB=gpstest \
        "$PG_IMAGE") || fail "failed to start PostGIS container ($PG_IMAGE)"
    ready=0
    for _ in $(seq 1 60); do
        if docker exec "$pg_cid" pg_isready -U postgres -d gpstest >/dev/null 2>&1; then
            ready=1
            break
        fi
        sleep 0.5
    done
    [ "$ready" = "1" ] || fail "PostGIS container did not become ready"
    docker exec "$pg_cid" psql -U postgres -d gpstest -v ON_ERROR_STOP=1 -c "CREATE EXTENSION IF NOT EXISTS postgis;" >/dev/null ||
        fail "failed to enable PostGIS extension"

    python3 -I -B - "$ROOT" "$ROOT/build/gpstiles" "$pg_cid" "$work" <<'PY' || fail "PostGIS SRID-0 ST_Covers differential check failed"
import csv, datetime, importlib.util, json, math, os, pathlib, random, re, struct, subprocess, sys, urllib.request, zipfile

root, bin_p, pg_cid, work = pathlib.Path(sys.argv[1]), sys.argv[2], sys.argv[3], pathlib.Path(sys.argv[4])
spec = importlib.util.spec_from_file_location("poly_rules", root / "tests/oracle/poly_rules.py")
pr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pr)

opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

def psql_query(sql):
    res = subprocess.run(
        ["docker", "exec", "-i", pg_cid, "psql", "-U", "postgres", "-d", "gpstest", "-At", "-F", "\t", "-v", "ON_ERROR_STOP=1"],
        input=sql, text=True, capture_output=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"psql failed (rc={res.returncode}): {res.stderr.strip()}")
    return [line for line in res.stdout.splitlines() if line]

def build_gpt2(name, raw_pts, time_step=60):
    raw_p = work / f"{name}.bin"
    pts_p = work / f"{name}.pts"
    out_p = work / f"{name}.gpt2"
    buf = bytearray()
    for lon, lat, ts in raw_pts:
        buf += struct.pack("<ddq", lon, lat, ts)
    raw_p.write_bytes(buf)
    subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(pts_p), str(raw_p)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([bin_p, "build", "--time-step", str(time_step), "-o", str(out_p), str(pts_p)], check=True, stdout=subprocess.DEVNULL)
    return out_p

def load_real_tdrive_subset(limit=5000):
    d = root / "data/raw/tdrive_txt"
    if not d.is_dir():
        return None
    pts = []
    for fp in sorted(d.glob("*.txt"))[:15]:
        with fp.open("r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                p = line.strip().split(",")
                if len(p) < 4:
                    continue
                try:
                    dt = datetime.datetime.strptime(p[1], "%Y-%m-%d %H:%M:%S").replace(tzinfo=datetime.timezone.utc)
                    lon, lat = float(p[2]), float(p[3])
                except ValueError:
                    continue
                if lon == 0.0 and lat == 0.0:
                    continue
                if not (-180.0 <= lon <= 180.0 and -pr.MAX_LAT <= lat <= pr.MAX_LAT):
                    continue
                pts.append((lon, lat, int(dt.timestamp())))
                if len(pts) >= limit:
                    return pts
    return pts if pts else None

def load_real_ais_subset(limit=5000):
    d = root / "data/raw/ais"
    if not d.is_dir():
        return None
    zips = sorted(d.glob("AIS_*.zip"))
    if not zips:
        return None
    pts = []
    with zipfile.ZipFile(zips[0], "r") as zf:
        csv_names = [n for n in zf.namelist() if n.lower().endswith(".csv")]
        if not csv_names:
            return None
        with zf.open(csv_names[0], "r") as raw_f:
            header = raw_f.readline()
            for raw_line in raw_f:
                p = raw_line.decode("utf-8", errors="ignore").split(",")
                if len(p) < 4:
                    continue
                try:
                    ts = int(datetime.datetime.fromisoformat(p[1].replace("Z", "+00:00")).replace(tzinfo=datetime.timezone.utc).timestamp())
                    lat, lon = float(p[2]), float(p[3])
                except ValueError:
                    continue
                if lon == 0.0 and lat == 0.0:
                    continue
                if not (-180.0 <= lon <= 180.0 and -pr.MAX_LAT <= lat <= pr.MAX_LAT):
                    continue
                pts.append((lon, lat, ts))
                if len(pts) >= limit:
                    return pts
    return pts if pts else None

def load_real_nyc_subset(limit=5000):
    p = root / "data/build/nyc-taxi-timed.pts"
    if not p.is_file():
        return None
    pts = []
    with p.open("rb") as f:
        hdr = f.read(36)
        if len(hdr) != 36 or hdr[:8] != b"GPSTPTT\x00":
            return None
        for _ in range(limit):
            rec = f.read(16)
            if len(rec) != 16:
                break
            code, ts = struct.unpack("<Qq", rec)
            wx, wy = 0, 0
            for b in range(32):
                wx |= ((code >> (2 * b)) & 1) << b
                wy |= ((code >> (2 * b + 1)) & 1) << b
            lon = ((wx + 0.5) / pr.WORLD) * 360.0 - 180.0
            y_merc = math.pi * (1.0 - 2.0 * ((wy + 0.5) / pr.WORLD))
            lat = math.degrees(math.atan(math.sinh(y_merc)))
            if -180.0 <= lon <= 180.0 and -pr.MAX_LAT <= lat <= pr.MAX_LAT:
                pts.append((lon, lat, ts))
    return pts if pts else None

# Build synthetic edge-heavy dataset + optional real T-Drive, NYC Taxi & AIS subsets
rng = random.Random(3737)
t0_syn = 1704067200
syn_pts = [
    (-74.02, 40.70, t0_syn), (-73.96, 40.70, t0_syn + 60), (-73.99, 40.78, t0_syn + 120),
    (-73.99, 40.70, t0_syn + 180), (-73.99, 40.73, t0_syn + 240), (-73.99, 40.73, t0_syn + 60),
]
for _ in range(4000):
    syn_pts.append((-74.04 + rng.random() * 0.10, 40.68 + rng.random() * 0.12, t0_syn + rng.randrange(0, 7200)))

datasets = [("syn", syn_pts, 60, [
    "-74.02,40.70,-73.96,40.70,-73.99,40.78",
    "-74.03,40.69,-73.95,40.69,-73.95,40.79,-73.97,40.79,-73.97,40.72,-74.01,40.72,-74.01,40.79,-74.03,40.79",
    "-74.01,40.71,-73.97,40.71,-73.97,40.76,-74.01,40.76",
    "-74.025,40.705,-73.98,40.715,-73.965,40.75,-73.995,40.775,-74.03,40.74",
])]

td_pts = load_real_tdrive_subset(5000)
if td_pts:
    datasets.append(("tdsub", td_pts, 300, [
        "116.25,39.82,116.52,39.82,116.45,40.02,116.28,39.98",
        "116.30,39.85,116.48,39.85,116.48,40.00,116.42,40.00,116.42,39.90,116.35,39.90,116.35,40.00,116.30,40.00",
    ]))
else:
    print("  NOTE: optional real subset skipped (tdsub: data/raw/tdrive_txt absent)")

nyc_pts = load_real_nyc_subset(5000)
if nyc_pts:
    datasets.append(("nycsub", nyc_pts, 300, [
        "-74.02,40.70,-73.95,40.70,-73.95,40.80,-74.02,40.80",
        "-74.01,40.71,-73.96,40.71,-73.96,40.79,-73.98,40.79,-73.98,40.74,-74.00,40.74,-74.00,40.79,-74.01,40.79",
    ]))
else:
    print("  NOTE: optional real subset skipped (nycsub: data/build/nyc-taxi-timed.pts absent)")

ais_pts = load_real_ais_subset(5000)
if ais_pts:
    lons = sorted(p[0] for p in ais_pts)
    lats = sorted(p[1] for p in ais_pts)
    x0, x1 = lons[len(lons)//5], lons[(4*len(lons))//5]
    y0, y1 = lats[len(lats)//5], lats[(4*len(lats))//5]
    if x1 > x0 + 0.01 and y1 > y0 + 0.01:
        xm, ym = (x0 + x1) / 2.0, (y0 + y1) / 2.0
        datasets.append(("aissub", ais_pts, 300, [
            f"{x0:.5f},{y0:.5f},{x1:.5f},{y0:.5f},{xm:.5f},{y1:.5f}",
            f"{x0:.5f},{y0:.5f},{x1:.5f},{y0:.5f},{x1:.5f},{y1:.5f},{x0:.5f},{y1:.5f}",
        ]))
else:
    print("  NOTE: optional real subset skipped (aissub: data/raw/ais absent)")

gpt2_files = []
ds_meta = {}
for name, raw_pts, tstep, polys in datasets:
    fp = build_gpt2(name, raw_pts, time_step=tstep)
    gpt2_files.append(fp)
    t_epoch = min(p[2] for p in raw_pts)
    t_max = max(p[2] for p in raw_pts)
    max_bkt = (t_max - t_epoch) // tstep
    wm_bits = max(1, max_bkt.bit_length())
    proj = [(pr.world_x_point(lon), pr.world_y(lat), ts) for lon, lat, ts in raw_pts]
    ds_meta[name] = (proj, t_epoch, t_max, tstep, wm_bits, max_bkt, polys)

    # Load snapped integer (wx, wy, ts) into PostGIS SRID-0 table
    psql_query(f"DROP TABLE IF EXISTS raw_{name}; CREATE TABLE raw_{name}(wx bigint, wy bigint, ts bigint);")
    copy_data = "\n".join(f"{wx}\t{wy}\t{ts}" for wx, wy, ts in proj) + "\n"
    res = subprocess.run(
        ["docker", "exec", "-i", pg_cid, "psql", "-U", "postgres", "-d", "gpstest", "-v", "ON_ERROR_STOP=1",
         "-c", f"COPY raw_{name}(wx, wy, ts) FROM STDIN"],
        input=copy_data, text=True, capture_output=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"psql COPY failed (rc={res.returncode}): {res.stderr.strip()}")

proc = subprocess.Popen([bin_p, "serve", "--host", "127.0.0.1", "--port", "0"] + [str(f) for f in gpt2_files],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    line = proc.stdout.readline()
    port = int(re.search(r"http://127\.0\.0\.1:(\d+)/", line).group(1))
    total_checks = 0
    for name, _, _, _ in datasets:
        proj, t_epoch, t_max, tstep, wm_bits, max_bkt, polys = ds_meta[name]
        qt0 = t_epoch + (t_max - t_epoch) // 4
        qt1 = t_epoch + (3 * (t_max - t_epoch)) // 4

        for pstr in polys:
            kind, verts = pr.parse_poly(pstr)
            assert kind == "ok", (name, pstr, kind)
            # Explicitly closed SRID-0 WKT ring in exact integer (wx, wy)
            ring_wkt = ", ".join(f"{x} {y}" for x, y in (verts + [verts[0]]))
            poly_wkt = f"POLYGON(({ring_wkt}))"
            valid = psql_query(f"SELECT ST_IsValid(ST_GeomFromText('{poly_wkt}', 0));")
            assert valid == ["t"], (name, poly_wkt, valid)

            # 1. Untimed count: PostGIS SRID-0 ST_Covers == Python big-int == gpstiles serve
            pg_cnt = int(psql_query(
                f"SELECT count(*) FROM raw_{name} p WHERE ST_Covers(ST_GeomFromText('{poly_wkt}', 0), ST_MakePoint(p.wx, p.wy));"
            )[0])
            py_cnt = pr.eval_count(proj, verts)
            srv_cnt = json.loads(opener.open(f"http://127.0.0.1:{port}/api/datasets/{name}/count?poly={pstr}").read())["count"]
            assert pg_cnt == py_cnt == srv_cnt, (name, pstr, pg_cnt, py_cnt, srv_cnt)
            total_checks += 1

            # 2. Timed count: PostGIS NUMERIC floor + BETWEEN == Python == gpstiles serve
            pg_tcnt = int(psql_query(
                f"WITH hits AS (SELECT floor((p.ts::numeric - {t_epoch}) / {tstep})::bigint AS b "
                f"FROM raw_{name} p WHERE ST_Covers(ST_GeomFromText('{poly_wkt}', 0), ST_MakePoint(p.wx, p.wy))) "
                f"SELECT count(*) FROM hits WHERE ({t_epoch} + b * {tstep}) BETWEEN {qt0} AND {qt1};"
            )[0])
            py_tcnt = pr.eval_count(proj, verts, t_epoch, tstep, qt0, qt1)
            srv_tcnt = json.loads(opener.open(f"http://127.0.0.1:{port}/api/datasets/{name}/count?poly={pstr}&t0={qt0}&t1={qt1}").read())["count"]
            assert pg_tcnt == py_tcnt == srv_tcnt, (name, pstr, pg_tcnt, py_tcnt, srv_tcnt)
            total_checks += 1

            # 3. Histogram (bins=128): PostGIS bit-shift grouping == Python == gpstiles serve
            depth = min(7, wm_bits)
            shift = wm_bits - depth
            pg_rows = psql_query(
                f"WITH hits AS (SELECT floor((p.ts::numeric - {t_epoch}) / {tstep})::bigint AS b "
                f"FROM raw_{name} p WHERE ST_Covers(ST_GeomFromText('{poly_wkt}', 0), ST_MakePoint(p.wx, p.wy))) "
                f"SELECT (b >> {shift}) AS bin, count(*) FROM hits GROUP BY 1 ORDER BY 1;"
            )
            pg_hist = [0] * 128
            for r in pg_rows:
                bi, cnt = r.split("\t")
                pg_hist[int(bi)] = int(cnt)
            py_hist = pr.eval_histogram(proj, verts, t_epoch, tstep, wm_bits, max_bkt, 128)["counts"]
            srv_hist = json.loads(opener.open(f"http://127.0.0.1:{port}/api/datasets/{name}/histogram?poly={pstr}&bins=128").read())["counts"]
            assert pg_hist == py_hist == srv_hist, (name, pstr, pg_hist, py_hist, srv_hist)
            total_checks += 1

            # 4. Timed CSV export reprojection + exact UTC timestamp check
            csv_body = opener.open(
                f"http://127.0.0.1:{port}/api/datasets/{name}/export.csv?poly={pstr}&t0={qt0}&t1={qt1}&include_time=1&limit=200"
            ).read().decode("utf-8").splitlines()
            py_tot, py_rows = pr.eval_export(proj, verts, t_epoch, tstep, qt0, qt1, limit=200)
            assert py_tot == pg_tcnt and len(csv_body) - 1 == len(py_rows)
            for line_c, (ewx, ewy, eq_ts) in zip(csv_body[1:], py_rows):
                c0, c1, c2 = line_c.split(",")
                assert (pr.world_x_point(float(c0)), pr.world_y(float(c1))) == (ewx, ewy)
                want_iso = datetime.datetime.fromtimestamp(eq_ts, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                assert c2 == want_iso, (name, c2, want_iso)
            total_checks += 1

    print(f"PostGIS SRID-0 ST_Covers + Python big-int + gpstiles serve: {total_checks}/{total_checks} checks exact (0 mismatches, datasets={[d[0] for d in datasets]})")
finally:
    proc.terminate()
    proc.wait(timeout=5)
PY
    ok "PostGIS SRID-0 ST_Covers differential cross-check passed (0 mismatches)"
elif [ "$require_all" = "1" ]; then
    fail "PostGIS container required (STEP37_REQUIRE_ALL=1) but Docker/PostGIS unavailable"
else
    echo "  SKIPPED (PostGIS SRID-0 ST_Covers cross-check): no PostGIS Docker image available"
    skipped=1
fi

# 3. Verify `make wasm` still compiles cleanly with Step 37 additions in src/area.c, src/gpt2.c, src/wm.c.
if [ "${STEP37_SKIP_WASM:-0}" = "1" ]; then
    echo "  SKIPPED (make wasm): STEP37_SKIP_WASM=1"
    skipped=1
elif command -v emcc >/dev/null 2>&1 || { command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; }; then
    make --no-print-directory -s wasm >/dev/null || fail "make wasm failed after Step 37 edits"
    ok "make wasm compiles cleanly with Step 37 changes"
elif [ "$require_all" = "1" ]; then
    fail "make wasm required (STEP37_REQUIRE_ALL=1) but neither emcc nor Docker available"
else
    echo "  SKIPPED (make wasm): neither emcc nor Docker available"
    skipped=1
fi

# 4. Binary-size gate: native + manylinux_2_28 (historical Step 37 x86_64 cap was 461,392 B; evergreen gate
#    enforces hard cap <= 524,288 B on all 3 platforms + ARM64 ceiling_gap >= 8,192 B while step-38.sh enforces Step 38's 481,872 B).
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/rel-native" >/dev/null ||
    fail "native release build failed"
pkg=$(ls "$work/rel-native"/gpstiles-test-*.tar.gz)
native_out=$(GITHUB_STEP_SUMMARY='' bash "$ROOT/tools/size-gate.sh" --candidate "$pkg" --max-bytes 524288 --min-arm64-gap 8192 --label "step37-native" 2>&1) ||
    fail "native size-gate failed: $native_out"
ok "native release size-gate passed ($(echo "$native_out" | grep 'size-gate \[PASS\]'))"

ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP37_SKIP_MANYLINUX:-${STEP37_SKIP_DOCKER:-0}}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 size gates): STEP37_SKIP_MANYLINUX=1"
    skipped=1
elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    for pair in "arm64:$ML_ARM64:524288" "x86_64:$ML_X86:524288"; do
        arch="${pair%%:*}"; rest="${pair#*:}"; img="${rest%:*}"; cap="${rest##*:}"
        use_img=""
        if docker image inspect "$img" >/dev/null 2>&1; then
            use_img="$img"
        elif docker image inspect "${img%%@*}:latest" >/dev/null 2>&1; then
            use_img="${img%%@*}:latest"
        fi
        if [ -n "$use_img" ]; then
            d_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" "$use_img" bash -eu -c "
                mkdir -p /tmp/repo /tmp/out
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./wasm/dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/out >/dev/null
                pkg=\$(ls /tmp/out/gpstiles-test-*.tar.gz)
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes $cap --min-arm64-gap 8192 --label \"step37-$arch\"
            " 2>&1) || fail "manylinux_2_28 ($arch) size-gate failed: $d_out"
            ok "manylinux_2_28 ($arch) size-gate passed ($(echo "$d_out" | grep 'size-gate \[PASS\]'))"
        elif [ "$require_all" = "1" ]; then
            fail "manylinux_2_28 ($arch) image required (STEP37_REQUIRE_ALL=1) but not present locally"
        else
            echo "  SKIPPED (manylinux_2_28 $arch): image not present locally"
            skipped=1
        fi
    done
elif [ "$require_all" = "1" ]; then
    fail "manylinux_2_28 size gates required (STEP37_REQUIRE_ALL=1) but Docker unavailable"
else
    echo "  SKIPPED (manylinux_2_28 size gates): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 37 VALIDATION PASSED WITH SKIPS"
else
    echo "STEP 37 VALIDATION PASSED"
fi

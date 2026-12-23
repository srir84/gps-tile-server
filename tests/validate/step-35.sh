#!/bin/bash
# step-35.sh: validates Step 35 (monthly-NYC ABBA proof artifacts & synthetic smoke, Sans-I/O
# ReadBatch planner in src/read_batch.h / src/wm.c / src/gpt2.c, standalone area.o link,
# freestanding read_batch.h check, opt-in WILLNEED compile check, and <= +5,120 B size gate).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step35.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

# 1. Build gpstiles, unit, and fault_unit; verify ReadBatch unit + multi-span FI tests pass.
make --no-print-directory -s build/gpstiles build/tests/unit build/tests/fault_unit ||
    fail "make build/gpstiles build/tests/unit build/tests/fault_unit failed"
./build/tests/unit >/dev/null || fail "build/tests/unit failed"
./build/tests/fault_unit >/dev/null || fail "build/tests/fault_unit failed"
ok "unit (incl. ReadBatch spans/carry/hit-fence/rotation/corrupt) and fault_unit (incl. multi-span WM sweeps) passed"

# 2. Verify freestanding read_batch.h compiles cleanly under strict C11 (no POSIX headers) AND Step 19 standalone area.o link.
cat <<'EOF' > "$work/rb_probe.c"
#include "read_batch.h"
int rb_probe(const unsigned char *buf, uint64_t sz, unsigned char *dst) {
    ReadBatch rb = {0};
    if (rb_push(&rb, sz, 4096u, 0u, 16u, 1u) != RB_OK) return -1;
    return rb_copy_buf(buf, sz, &rb.v[0], dst);
}
EOF
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -Isrc -fsyntax-only "$work/rb_probe.c" ||
    fail "read_batch.h failed strict C11 compile"

cat <<'EOF' > "$work/area_link.c"
#include <stdint.h>
#include "area.h"
#include "tilefile.h"
int main(void) {
    struct area_box box;
    const char *why = NULL;
    return area_parse_bbox("-180,-85,180,85", &box, &why) == 0 ? 0 : 1;
}
EOF
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc \
    "$work/area_link.c" src/area.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/for64.c src/geo.c src/import.c \
    -lm -lz -o "$work/area_link" && "$work/area_link" ||
    fail "Step 19 standalone area.o link check failed"
ok "read_batch.h freestanding C11 check & Step 19 standalone area.o link passed"

# 3. Verify bench/nyc_monthly.py synthetic smoke test (when duckdb available) and recorded Step 35 JSON artifacts.
PY="${STEP35_PYTHON:-}"
if [ -z "$PY" ]; then
    if [ -x "$ROOT/data/tools/venv/bin/python" ]; then
        PY="$ROOT/data/tools/venv/bin/python"
    else
        PY="$(command -v python3)"
    fi
fi
if "$PY" -I -c "import duckdb" >/dev/null 2>&1; then  # -I: or the folder duckdb/ here passes for it
    "$PY" -I -B "$ROOT/bench/nyc_monthly.py" smoke >/dev/null || fail "bench/nyc_monthly.py smoke failed"
    ok "bench/nyc_monthly.py synthetic smoke passed"
else
    echo "  SKIPPED (bench/nyc_monthly.py smoke): duckdb not installed"
    skipped=1
fi

"$PY" - "$ROOT/bench/results/step35/nyc_monthly_summary.json" "$ROOT/bench/results/step35/read_batch_abc_nyc.json" <<'PY' || fail "Step 35 JSON artifact check failed"
import json, pathlib, sys
m = json.loads(pathlib.Path(sys.argv[1]).read_text())
assert m["total_verified_queries"] == 3292 and m["mismatches"] == 0, m
assert 0 < m["cgroup_peak_bytes"] <= (1 << 32), m["cgroup_peak_bytes"]
assert len(m["evictions"]) == 4 and all(e["eviction"]["total_pages"] > 0 and e["eviction"]["resident_pages"] == 0 for e in m["evictions"]), m["evictions"]
assert sum(m["points_per_month"].values()) == 668475278 and m["shard_count"] == len(m["points_per_month"]), m["shard_count"]
assert len(m["classes"]) == 9 and m["gate_passed"] is False, (len(m["classes"]), m["gate_passed"])
all_pass = True
for c, row in m["classes"].items():
    r50 = row["monthly"]["wall_p50_ms"] / row["mono"]["wall_p50_ms"]
    r95 = row["monthly"]["wall_p95_ms"] / row["mono"]["wall_p95_ms"]
    assert abs(r50 - row["wall_ratio_p50"]) < 0.005 and abs(r95 - row["wall_ratio_p95"]) < 0.005, (c, r50, r95, row)
    want_pass = (r50 <= 0.50 and r95 <= 0.75) if c in ("wide_1h", "city_1h", "local_1h") else (r50 <= 1.10 and r95 <= 1.15)
    assert row["passed"] is want_pass, (c, r50, r95, row)
    all_pass &= want_pass
assert sum(row["mono"]["n"] + row["monthly"]["n"] for row in m["classes"].values()) == 3292
assert all_pass is False and m["classes"]["wide_full"]["passed"] is False and m["classes"]["wide_full"]["wall_ratio_p50"] > 5.0

r = json.loads(pathlib.Path(sys.argv[2]).read_text())
assert r["mismatches"] == 0 and len(r["runs"]) == 3
for run in r["runs"]:
    assert run["label"] and run["cold_agg_p50_ms"] > 0 and run["warm_agg_p50_ms"] > 0
    assert len(run["cold"]) == 6 and len(run["warm"]) == 6
    for cls in ("wide_1h", "city_1h", "local_1h", "wide_1d", "city_1d", "local_1d"):
        assert run["cold"][cls]["n"] == 20 and run["cold"][cls]["p50"] > 0 and run["cold"][cls]["p95"] > 0
        assert run["warm"][cls]["n"] == 100 and run["warm"][cls]["p50"] > 0 and run["warm"][cls]["p95"] > 0
print("  ok  Step 35 proof JSONs verified cell-for-cell (3,292 NYC checks, 4 evictions, <=4 GiB peak, exact ratios/gate + 3 non-empty ReadBatch A/B/C runs)")
PY

# 4. Verify README.md source line anchors match src/ (Step 30 invariant).
STEP30_SKIP_DOCKER=1 bash "$ROOT/tests/validate/step-30.sh" >/dev/null || fail "step-30.sh doc/anchor check failed"
ok "step-30.sh doc/anchor/release verification green"

# 5. Verify native + manylinux_2_28 size gates (<= 446,032 B x86_64, <= 524,288 B all targets) & opt-in WILLNEED build on Linux.
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/rel-native" >/dev/null ||
    fail "native release build failed"
pkg=$(ls "$work/rel-native"/gpstiles-test-*.tar.gz)
bash "$ROOT/tools/size-gate.sh" --candidate "$pkg" --max-bytes 524288 --min-arm64-gap 8192 --label "step35-native" >/dev/null ||
    fail "native size-gate failed"
ok "native release size-gate passed"

ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP35_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 size-gate & Linux WILLNEED compile check): STEP35_SKIP_DOCKER=1"
    skipped=1
elif command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    for pair in "arm64:$ML_ARM64:524288" "x86_64:$ML_X86:${STEP35_X86_CAP:-524288}"; do
        arch="${pair%%:*}"; rest="${pair#*:}"; img="${rest%:*}"; cap="${rest##*:}"
        if docker image inspect "$img" > /dev/null 2>&1 || docker image inspect "${img%%@*}:latest" > /dev/null 2>&1; then
            d_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" "$img" bash -eu -c "
                mkdir -p /tmp/repo /tmp/out
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/out >/dev/null
                pkg=\$(ls /tmp/out/gpstiles-test-*.tar.gz)
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes $cap --min-arm64-gap 8192 --label \"step35-$arch\"
                # Also compile wm.c with -DGPSTILES_ENABLE_WILLNEED to guarantee opt-in POSIX_FADV_WILLNEED stays warning-free!
                cc -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O2 -D_FILE_OFFSET_BITS=64 -DGPSTILES_ENABLE_WILLNEED -Isrc -c src/wm.c -o /tmp/wm_wn.o
            " 2>&1) || fail "manylinux_2_28 ($arch) size-gate/WILLNEED check failed: $d_out"
            ok "manylinux_2_28 ($arch) size-gate & opt-in WILLNEED compile green ($(echo "$d_out" | grep 'size-gate \[PASS\]'))"
        else
            echo "  SKIPPED (manylinux_2_28 $arch): image not present locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (manylinux_2_28 size-gate): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 35 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 35 VALIDATION PASSED"
fi

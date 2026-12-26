#!/bin/bash
# step-44.sh: validates Step 44 (Arrow streams, Python in one process, DuckDB):
#   - the library's release package: built twice, the same bytes; unpacked somewhere else, its library and its extension work
#   - the extension's own tests (tests/duckdb/), with every DuckDB there is: data/tools/venv/ and STEP44_DUCKDB="python ..."
#   With T-Drive's 10 million points as one file, as 7 daily segments, and with a rollup:
#   - 2,000 random boxes, polygons and time windows, asked through HTTP, the browser reader (if wasm/dist/ is there), Python and
#     DuckDB, there all in one statement: count, histogram and quantiles are the same everywhere, and what NumPy counts over
#     the .pts file. What one of them refuses, all refuse; with `effort` it is answered
#   - DuckDB joins places with our file, and with the raw points in a table of its own: the same answers
#   - the rows that Python hands out as arrays, as an Arrow stream and as a table, DuckDB's scan and export.csv: the same
#   - rows in Python at least 20 times faster than as CSV from the server
# Needs data/build/ and data/tools/venv/ with DuckDB, NumPy and PyArrow (SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
skip() { echo "  SKIPPED ($*)"; exit 0; }
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step44.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
python=$ROOT/data/tools/venv/bin/python
[ -x "$python" ] && "$python" -I -c 'import duckdb, numpy, pyarrow' 2> /dev/null || python=

for i in 1 2; do
    RELEASE_DUCKDB_PYTHON=${python:-none} SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test "$work/release$i" > "$work/log" 2>&1 ||
        fail "tools/release.sh failed: $(tail -5 "$work/log")"
done
said=$(sed -n 's/^release: library: //p' "$work/log")
for f in "$work"/release1/*.tar.gz; do
    cmp -s "$f" "$work/release2/$(basename "$f")" || fail "$(basename "$f") isn't the same when it is built again"
done
echo "  ok  $said, and the same bytes when built again"
[ -n "$python" ] || skip "the rest: no data/tools/venv with duckdb, numpy and pyarrow"

mkdir "$work/release" && for f in "$work"/release1/*.tar.gz; do tar -C "$work/release" -xzf "$f" || fail "can't unpack $f"; done
export GPSTILES_BIN GPSTILES_LIB GPSTILES_EXTENSION
GPSTILES_BIN=$(ls "$work"/release/gpstiles-test-*/gpstiles)
GPSTILES_LIB=$(ls "$work"/release/*/lib/libgpstiles.1.dylib "$work"/release/*/lib/libgpstiles.so.1 2> /dev/null)
GPSTILES_EXTENSION=$(ls "$work"/release/*/duckdb/gpstiles.duckdb_extension)
mkdir -p build
for p in "$python" ${STEP44_DUCKDB:-}; do
    said=$("$p" -B tests/duckdb/test_duckdb.py 2>&1) || fail "tests/duckdb/test_duckdb.py with $p: $(grep -v ^PASS <<< "$said" | tail -15)"
    echo "  ok  $("$p" -I -c 'import duckdb; print("DuckDB", duckdb.__version__)'): $(tail -1 <<< "$said")"
done

[ -f data/build/tdrive-timed.pts ] || skip "the rest: no data/build/tdrive-timed.pts"
cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"
wasm=1
command -v node > /dev/null || wasm=0
if [ $wasm = 1 ] && { [ ! -f wasm/dist/gpstiles.wasm ] || [ -n "$(find wasm/gpsw.c wasm/exports.txt src -newer wasm/dist/gpstiles.wasm | head -1)" ]; }; then
    { docker info > /dev/null 2>&1 && make --no-print-directory -s wasm > /dev/null 2>&1; } || wasm=0
fi
[ $wasm = 1 ] || echo "  SKIPPED (no node, or wasm/dist can't be built): the browser reader"

"$python" -I -B tests/validate/everywhere.py "$work" "$ROOT" $wasm || fail "see above"
echo "step 44: PASSED"

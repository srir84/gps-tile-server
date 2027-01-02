#!/bin/bash
# step-52.sh: validates Step 52 (many clients at once) with bench/clients.c, which compares every answer:
#   - 600 frozen questions about T-Drive, whose counts come from the raw points, asked by 1 to 700 clients at the same time: every answer is right, and
#     none is refused
#   - 1,100 clients that want a map's tiles where 1,024 connections are the most, and 200 where the server may only have 256 files open, so that there are 175
#     connections: who finds no place gets one, and the tiles are the same as when nobody else asks
#   - 4 clients with boxes as small as a harbor beside 16 that ask for histograms, busy places, polygons, large boxes and tiles of weeks, all of them about
#     1.2 billion ship positions: the answers are the same as when nobody else asks, and the quick ones stay quick (STEP52_TIMES=0: times are only told, not checked)
#   - in a container that may use two processors gpstiles takes three threads, and is right there, too
#   - the README's table of many clients is the one that the results of the race make
# Needs data/build/tdrive-timed.gpt2, data/build/ais-2023-timed.gpt2, and Docker for the last one (each SKIPPED without).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step52.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s || fail "make"
small=data/build/tdrive-timed.gpt2 large=data/build/ais-2023-timed.gpt2

ask() { # NAME MODE OPTIONS...
    local name=$1
    shift
    python3 -B bench/step52.py "$@" --out "$work/$name.json" > "$work/log" 2>&1 || fail "$name: $(tail -3 "$work/log")"
}

python3 -B bench/step52.py short bench/results/step52/race-nyc.json bench/results/step52/race-ais.json > "$work/short" || fail "the race's results"
python3 - "$work/short" README.md << 'PY' || fail "README.md doesn't have this table: $(cat "$work/short")"
import pathlib, sys

table, readme = (pathlib.Path(p).read_text(encoding="utf-8") for p in sys.argv[1:])
sys.exit(readme.count(table) != 1 or table.count("\n") != 7)
PY
echo "  ok  the README's table of many clients says what the results say"

if [ ! -f $small ]; then
    echo "  SKIPPED (no $small): more and more clients, and the container"
else
    ask ladder own --program build/gpstiles --small $small --clients 1 8 32 64 200 700 --seconds 2
    ask crowd own --program build/gpstiles --small $small --tiles --clients 1100 --seconds 4
    printf '#!/bin/sh\nulimit -n 256 && exec "%s" "$@"\n' "$ROOT/build/gpstiles" > "$work/few" && chmod +x "$work/few"
    ask few-files own --program "$work/few" --small $small --tiles --clients 200 --seconds 2
    if ! docker info > /dev/null 2>&1; then
        echo "  SKIPPED (no Docker): the container"
    else
        ask container race --dataset tdrive --file $small --cpus 2 --clients 8 64 --seconds 2
    fi
fi
if [ ! -f $large ]; then
    echo "  SKIPPED (no $large): quick questions beside long ones"
else
    ask beside own --program build/gpstiles --large $large --seconds 3
fi

python3 - "${STEP52_TIMES:-1}" "$work" << 'PY' || fail "see above"
import json, pathlib, sys

timed, folder = sys.argv[1] == "1", pathlib.Path(sys.argv[2])
for name in ("ladder", "crowd", "few-files", "container", "beside"):
    if not (folder / f"{name}.json").exists():
        continue
    runs = json.loads((folder / f"{name}.json").read_text())["runs"]
    for r in runs:
        for part in [r] if r["part"] == "ladder" else [r[p] for p in ("one", "alone", "beside", "heavy") if p in r]:
            assert part["answers"] > 0 and part["wrong"] == part["refused"] == part["failed"] == part["bad_in_warm_up"] == part["never_served"] == 0, (name, part)
        if r["part"] == "ladder":
            print(f"  ok  {name}: {r['clients']:,} clients got {r['with_warm_up']:,} answers, each at least one, {'all the same as when nobody else asks' if name in ('crowd', 'few-files') else 'all right'}: {r['per_second']:,.0f} a second, "
                  f"half of them within {r['p50_ms']} ms, 99 of 100 within {r['p99_ms']} ms" + (f" (the system turned away {r['turned_away']} connections, and they came again)" if r["turned_away"] else ""))
        else:
            print(f"  ok  {name}, {r['kind']}: quick ones took {r['alone']['p50_ms']} ms, 95 of 100 at most {r['alone']['p95_ms']} ms; beside {r['heavy']['clients']} others, whose questions took {r['heavy']['p50_ms']} ms, "
                  f"{r['beside']['p50_ms']} ms and {r['beside']['p95_ms']} ms")
            assert not timed or name != "beside" or r["beside"]["p95_ms"] <= 4, r
        assert name != "container" or r["workers"] == 3, r
    if name == "ladder" and timed:
        speed = {r["clients"]: r["per_second"] for r in runs}
        assert speed[200] >= 0.7 * speed[8] and speed[700] >= 0.7 * speed[8], speed
PY
[ "${STEP52_TIMES:-1}" = 1 ] && echo "step-52.sh: PASSED" || echo "step-52.sh: PASSED (times not checked)"

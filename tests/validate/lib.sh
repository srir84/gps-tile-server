# lib.sh: helpers shared by tests/validate/step-N.sh (TESTING.md §12.4). Sourced, not run.
# Deliberate breaks happen only in a scratch copy, never in the real tree.

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
NAME=$(basename "$0" .sh)

# Leftover git variables (e.g. from a hook) would point git at the real repo.
for name in $(env | sed -n 's/^\(GIT_[A-Za-z0-9_]*\)=.*/\1/p'); do
    unset "$name"
done

fail() {
    echo "FAIL $NAME: $*"
    exit 1
}

ok() {
    echo "  ok  $*"
}

# For steps whose releases, made in copies without data/, are about dist/ and the tag: the DuckDB extension (step 44) is tried only
# if there is a DuckDB.
duckdb_for_releases() {
    [ -n "${RELEASE_DUCKDB_PYTHON:-}" ] || RELEASE_DUCKDB_PYTHON=$ROOT/data/tools/venv/bin/python
    "$RELEASE_DUCKDB_PYTHON" -I -c 'import duckdb' > /dev/null 2>&1 || RELEASE_DUCKDB_PYTHON=none
    export RELEASE_DUCKDB_PYTHON
}

# Copies the repo, without build/, data/, dist/, .git and .review, to a temp folder that is
# deleted on exit, and moves there. Logs go to $SCRATCH/log.
scratch_copy() {
    SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-$NAME.XXXXXX") || exit 1
    trap 'rm -rf "$SCRATCH"' EXIT
    mkdir "$SCRATCH/repo" || exit 1
    # Top-level names only: BSD tar's --exclude ./data would also drop tests/data.
    local item
    for item in "$ROOT"/* "$ROOT"/.[!.]*; do
        case ${item##*/} in build | data | dist | .git | .review | '.[!.]*') continue ;; esac
        cp -R "$item" "$SCRATCH/repo/" || fail "copy failed"
    done
    cd "$SCRATCH/repo" || exit 1
}

# The deliberately failing test: one passing check in tests/unit/test_runner.c made false.
break_unit_test() {
    local file=tests/unit/test_runner.c
    sed 's/CHECK(1 + 1 == 2);/CHECK(1 + 1 == 3);/' "$file" > "$file.new" && mv "$file.new" "$file"
    grep -q 'CHECK(1 + 1 == 3);' "$file" || fail "could not insert the failing test"
}

# Imports and builds T-Drive into build/validate/ with the current gpstiles, once: reused while newer
# than build/gpstiles. Sets TDRIVE_PTS and TDRIVE_GPT. Needs data/raw/tdrive_txt (check before calling).
tdrive_gpt() {
    TDRIVE_PTS=$ROOT/build/validate/tdrive.pts
    TDRIVE_GPT=$ROOT/build/validate/tdrive.gpt
    if [ "$TDRIVE_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$TDRIVE_PTS" -nt "$ROOT/build/gpstiles" ]; then
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$TDRIVE_PTS" "$TDRIVE_GPT"
    # Relative paths: 8,911 absolute ones could pass the argument size limit.
    (cd "$ROOT" && build/gpstiles import --lon-col 3 --lat-col 4 -o "$TDRIVE_PTS" data/raw/tdrive_txt/*.txt > /dev/null) ||
        fail "T-Drive import failed"
    "$ROOT/build/gpstiles" build -o "$TDRIVE_GPT" "$TDRIVE_PTS" > /dev/null || fail "T-Drive build failed"
}

# Imports and builds tdrive-sample, the first 500 T-Drive files in name order, into build/validate/ the same
# way (step 5a: a second, smaller dataset). Sets TDRIVE_SAMPLE_GPT. Needs data/raw/tdrive_txt.
tdrive_sample_gpt() {
    TDRIVE_SAMPLE_GPT=$ROOT/build/validate/tdrive-sample.gpt
    local pts=$ROOT/build/validate/tdrive-sample.pts
    if [ "$TDRIVE_SAMPLE_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$pts" -nt "$ROOT/build/gpstiles" ]; then
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$pts" "$TDRIVE_SAMPLE_GPT"
    # shellcheck disable=SC2046 # the names have no spaces
    (cd "$ROOT" && build/gpstiles import --lon-col 3 --lat-col 4 -o "$pts" $(ls data/raw/tdrive_txt/*.txt | sort | head -500) > /dev/null) ||
        fail "tdrive-sample import failed"
    "$ROOT/build/gpstiles" build -o "$TDRIVE_SAMPLE_GPT" "$pts" > /dev/null || fail "tdrive-sample build failed"
}

# GeoLife's data folder (step 10): 182 user folders, each with Trajectory/*.plt.
GEOLIFE_DATA="$ROOT/data/raw/geolife/Geolife Trajectories 1.3/Data"

# Imports and builds GeoLife (all 18,670 .plt files: 6 header lines, latitude first) into build/validate/ the same
# way. Sets GEOLIFE_PTS, GEOLIFE_GPT and GEOLIFE_COUNTS (the line import printed). Needs $GEOLIFE_DATA.
geolife_gpt() {
    GEOLIFE_PTS=$ROOT/build/validate/geolife.pts
    GEOLIFE_GPT=$ROOT/build/validate/geolife.gpt
    local counts=$ROOT/build/validate/geolife.counts key=$ROOT/build/validate/geolife.key
    local options="--lat-col 1 --lon-col 2 --skip 6" now
    # What the result depends on besides the program: the options, and every file's name, size and time.
    now=$(cd "$GEOLIFE_DATA" && { echo "$options"; ls -lnT */Trajectory/*.plt; } | shasum -a 256) || fail "can't list GeoLife"
    if [ "$GEOLIFE_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$GEOLIFE_PTS" -nt "$ROOT/build/gpstiles" ] &&
        [ "$counts" -nt "$ROOT/build/gpstiles" ] && [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        GEOLIFE_COUNTS=$(cat "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$GEOLIFE_PTS" "$GEOLIFE_GPT" "$counts" "$key"
    # Relative names, from inside the data folder: 18,670 full paths would pass the argument size limit.
    # shellcheck disable=SC2086 # $options is several words
    (cd "$GEOLIFE_DATA" && "$ROOT/build/gpstiles" import $options -o "$GEOLIFE_PTS" */Trajectory/*.plt > "$counts") ||
        fail "GeoLife import failed"
    "$ROOT/build/gpstiles" build -o "$GEOLIFE_GPT" "$GEOLIFE_PTS" > /dev/null || fail "GeoLife build failed"
    echo "$now" > "$key"
    GEOLIFE_COUNTS=$(cat "$counts")
}

# The USGS earthquakes (step 11): tools/fetch-usgs.py's files and MANIFEST.txt.
USGS_DATA="$ROOT/data/raw/usgs"

# Imports and builds the earthquakes into build/validate/earthquakes.gpt the same way, kept while the options and the
# files are the same. Sets USGS_PTS, USGS_GPT and USGS_COUNTS. Needs $USGS_DATA/MANIFEST.txt.
usgs_gpt() {
    USGS_PTS=$ROOT/build/validate/earthquakes.pts
    USGS_GPT=$ROOT/build/validate/earthquakes.gpt
    local counts=$ROOT/build/validate/earthquakes.counts key=$ROOT/build/validate/earthquakes.key
    local options="--lat-col 2 --lon-col 3 --skip 1" now
    now=$(cd "$USGS_DATA" && { echo "$options"; ls -lnT usgs-*.csv; } | shasum -a 256) || fail "can't list the USGS files"
    if [ "$USGS_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$USGS_PTS" -nt "$ROOT/build/gpstiles" ] &&
        [ "$counts" -nt "$ROOT/build/gpstiles" ] && [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        USGS_COUNTS=$(cat "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$USGS_PTS" "$USGS_GPT" "$counts" "$key"
    # shellcheck disable=SC2086 # $options is several words
    (cd "$USGS_DATA" && "$ROOT/build/gpstiles" import $options -o "$USGS_PTS" usgs-*.csv > "$counts") ||
        fail "USGS import failed"
    "$ROOT/build/gpstiles" build -o "$USGS_GPT" "$USGS_PTS" > /dev/null || fail "USGS build failed"
    echo "$now" > "$key"
    USGS_COUNTS=$(cat "$counts")
}

# Porto's taxi trips (step 12): one CSV file, the points of a trip in its POLYLINE column (the 9th).
PORTO_DATA="$ROOT/data/raw/porto/train.csv"

# Imports and builds Porto into build/validate/porto.gpt with --mem 256M (several runs), kept while the file and the
# options are the same. Sets PORTO_PTS, PORTO_GPT, PORTO_COUNTS and PORTO_BUILD (build's line). Needs $PORTO_DATA.
porto_gpt() {
    PORTO_PTS=$ROOT/build/validate/porto.pts
    PORTO_GPT=$ROOT/build/validate/porto.gpt
    local counts=$ROOT/build/validate/porto.counts key=$ROOT/build/validate/porto.key
    local options="--polyline 9 --skip 1" now
    now=$({ echo "$options"; ls -lnT "$PORTO_DATA"; } | shasum -a 256) || fail "can't list Porto's file"
    if [ "$PORTO_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$PORTO_PTS" -nt "$ROOT/build/gpstiles" ] &&
        [ "$counts" -nt "$ROOT/build/gpstiles" ] && [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        PORTO_COUNTS=$(sed -n 1p "$counts")
        PORTO_BUILD=$(sed -n 2p "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate/runs" || exit 1
    rm -f "$PORTO_PTS" "$PORTO_GPT" "$counts" "$key"
    # shellcheck disable=SC2086 # $options is several words
    "$ROOT/build/gpstiles" import $options -o "$PORTO_PTS" "$PORTO_DATA" > "$counts" || fail "Porto import failed"
    "$ROOT/build/gpstiles" build --mem 256M --tmp "$ROOT/build/validate/runs" -o "$PORTO_GPT" "$PORTO_PTS" >> "$counts" ||
        fail "Porto build failed"
    echo "$now" > "$key"
    PORTO_COUNTS=$(sed -n 1p "$counts")
    PORTO_BUILD=$(sed -n 2p "$counts")
}

# NYC's yellow-taxi trips 2009–2010 (step 14): TLC's Parquet files, turned into `lon,lat` rows by tools/nyc-taxi.py,
# which needs DuckDB in data/tools/venv.
NYC_DATA="$ROOT/data/raw/nyc-taxi"
NYC_PYTHON="$ROOT/data/tools/venv/bin/python"

# Imports and builds NYC into build/validate/nyc-taxi.gpt (5.4 GB), kept while the files are the same. Sets NYC_GPT and
# NYC_COUNTS. Needs $NYC_DATA's Parquet files and $NYC_PYTHON.
nyc_gpt() {
    NYC_GPT=$ROOT/build/validate/nyc-taxi.gpt
    local pts=$ROOT/build/validate/nyc-taxi.pts counts=$ROOT/build/validate/nyc-taxi.counts
    local key=$ROOT/build/validate/nyc-taxi.key now
    # What the result depends on besides the program: the files, the converter, DuckDB's version and import's options.
    now=$({ (cd "$NYC_DATA" && ls -lnT yellow_tripdata_20*.parquet); shasum -a 256 "$ROOT/tools/nyc-taxi.py";
        "$NYC_PYTHON" -I -c 'import duckdb; print(duckdb.__version__)'; echo "--lon-col 1 --lat-col 2 --skip 1"; } |
        shasum -a 256) || fail "can't list NYC's files"
    if [ "$NYC_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$counts" -nt "$ROOT/build/gpstiles" ] &&
        [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        NYC_COUNTS=$(cat "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$NYC_GPT" "$counts" "$key"
    "$NYC_PYTHON" -I "$ROOT/tools/nyc-taxi.py" "$NYC_DATA"/yellow_tripdata_20*.parquet |
        "$ROOT/build/gpstiles" import --lon-col 1 --lat-col 2 --skip 1 -o "$pts" /dev/stdin > "$counts"
    local status=("${PIPESTATUS[@]}")
    if [ "${status[0]}" != 0 ] || [ "${status[1]}" != 0 ]; then
        rm -f "$pts" "$counts" # a converter that stopped early leaves counts that look whole
        fail "NYC import failed (nyc-taxi.py ${status[0]}, import ${status[1]})"
    fi
    "$ROOT/build/gpstiles" build --tmp "$ROOT/build/validate" -o "$NYC_GPT" "$pts" > /dev/null ||
        { rm -f "$pts" "$counts"; fail "NYC build failed"; }
    rm -f "$pts"
    echo "$now" > "$key"
    NYC_COUNTS=$(cat "$counts")
}

# NOAA's AIS ship positions (step 15): one zip a day from tools/fetch-ais.sh, each holding one CSV (LAT 3rd, LON 4th).
AIS_DATA="$ROOT/data/raw/ais"

# Imports every day (streamed from its zip) into build/validate/ais/ (kept: 9.9 GB) and builds them into
# build/validate/ais-2023.gpt (9.7 GB) with the default --mem, kept while the zips, the program and the options are the
# same. Sets AIS_GPT, AIS_PTS_DIR, AIS_COUNTS (the days' counts added up) and AIS_BUILD (build's line). About 20
# minutes. Needs $AIS_DATA's zips.
ais_gpt() {
    AIS_GPT=$ROOT/build/validate/ais-2023.gpt
    AIS_PTS_DIR=$ROOT/build/validate/ais
    local dir=$AIS_PTS_DIR counts=$ROOT/build/validate/ais-2023.counts key=$ROOT/build/validate/ais-2023.key
    local options="--lat-col 3 --lon-col 4 --skip 1" now zip
    # What the result depends on besides the program: the zips, the options and this function's own code.
    now=$( { (cd "$AIS_DATA" && ls -lnT AIS_2023_*.zip); echo "$options"; declare -f ais_gpt; } |
        shasum -a 256) || fail "can't list the AIS zips"
    if [ "$AIS_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$counts" -nt "$ROOT/build/gpstiles" ] &&
        [ "$(cat "$key" 2> /dev/null)" = "$now" ] &&
        [ "$(ls "$dir"/AIS_2023_*.pts 2> /dev/null | wc -l)" = "$(ls "$AIS_DATA"/AIS_2023_*.zip | wc -l)" ]; then
        AIS_COUNTS=$(sed -n 1p "$counts")
        AIS_BUILD=$(sed -n 2p "$counts")
        return 0
    fi
    rm -rf "$dir" "$AIS_GPT" "$counts" "$key"
    mkdir -p "$dir" || exit 1
    # Eight days at a time, each day's counts in its own file.
    for zip in "$AIS_DATA"/AIS_2023_*.zip; do printf '%s\0' "$zip"; done |
        xargs -0 -n 1 -P 8 bash -c 'set -o pipefail; out="$2/$(basename "$3" .zip)"
            unzip -p "$3" | "$0" import $1 -o "$out.pts" /dev/stdin > "$out.counts"' \
            "$ROOT/build/gpstiles" "$options" "$dir" || { rm -rf "$dir"; fail "the import of an AIS day failed"; }
    # The days' counts added up, in import's own words.
    awk '{ for (i = 1; i <= NF; i++) { split($i, kv, "="); sum[kv[1]] += kv[2] } }
         END { printf "rows=%d imported=%d skipped_zero=%d skipped_out_of_range=%d skipped_malformed=%d\n",
               sum["rows"], sum["imported"], sum["skipped_zero"], sum["skipped_out_of_range"], sum["skipped_malformed"] }' \
        "$dir"/AIS_2023_*.counts > "$counts"
    "$ROOT/build/gpstiles" build --tmp "$ROOT/build/validate" -o "$AIS_GPT" "$dir"/AIS_2023_*.pts >> "$counts" ||
        { rm -rf "$dir" "$counts"; fail "AIS build failed"; }
    echo "$now" > "$key"
    AIS_COUNTS=$(sed -n 1p "$counts")
    AIS_BUILD=$(sed -n 2p "$counts")
}

# OpenStreetMap's public GPS traces of 2013 (step 16): one 22 GB tar.xz of GPX files.
OSM_DUMP="$ROOT/data/raw/osm-gps/gpx-planet-2013-04-09.tar.xz"

# Imports the whole dump (xz -dc | tar -xOf - | import --gpx) and builds it into build/validate/osm-gps.gpt with the
# default --mem, kept while the dump, the program and this function's code are the same. Sets OSM_GPT, OSM_COUNTS and
# OSM_BUILD. About an hour (the decompression). Needs $OSM_DUMP.
osm_gpt() {
    OSM_GPT=$ROOT/build/validate/osm-gps.gpt
    local pts=$ROOT/build/validate/osm-gps.pts counts=$ROOT/build/validate/osm-gps.counts
    local key=$ROOT/build/validate/osm-gps.key now
    now=$( { ls -lnT "$OSM_DUMP"; declare -f osm_gpt; } | shasum -a 256) || fail "can't list the OSM dump"
    if [ "$OSM_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$counts" -nt "$ROOT/build/gpstiles" ] &&
        [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        OSM_COUNTS=$(sed -n 1p "$counts")
        OSM_BUILD=$(sed -n 2p "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$OSM_GPT" "$pts" "$counts" "$key"
    xz -dc "$OSM_DUMP" | tar -xOf - | "$ROOT/build/gpstiles" import --gpx -o "$pts" /dev/stdin > "$counts"
    local status=("${PIPESTATUS[@]}")
    if [ "${status[0]}" != 0 ] || [ "${status[1]}" != 0 ] || [ "${status[2]}" != 0 ]; then
        rm -f "$pts" "$counts" # an early end leaves counts that look whole
        fail "OSM import failed (xz ${status[0]}, tar ${status[1]}, import ${status[2]})"
    fi
    "$ROOT/build/gpstiles" build --tmp "$ROOT/build/validate" -o "$OSM_GPT" "$pts" >> "$counts" ||
        { rm -f "$pts" "$counts"; fail "OSM build failed"; }
    rm -f "$pts"
    echo "$now" > "$key"
    OSM_COUNTS=$(sed -n 1p "$counts")
    OSM_BUILD=$(sed -n 2p "$counts")
}

# OpenSky's public state vectors of Monday 2022-06-27 (step 17): 24 hourly tars from tools/fetch-opensky.py, each holding
# one gzipped CSV (LAT 3rd, LON 4th).
OPENSKY_DATA="$ROOT/data/raw/opensky"

# Imports each hour (tar -xOf | gunzip | import) into build/validate/opensky/, adds up the hours' counts and builds them
# into build/validate/opensky-2022-06-27.gpt with the default --mem, kept while the tars, the options, the program and
# this function's code are the same. Sets OPENSKY_GPT, OPENSKY_COUNTS and OPENSKY_BUILD. A few minutes.
opensky_gpt() {
    OPENSKY_GPT=$ROOT/build/validate/opensky-2022-06-27.gpt
    local dir=$ROOT/build/validate/opensky counts=$ROOT/build/validate/opensky.counts key=$ROOT/build/validate/opensky.key
    local options="--lat-col 3 --lon-col 4 --skip 1" now tar hour
    now=$( { (cd "$OPENSKY_DATA" && ls -lnT states_2022-06-27-*.csv.tar); echo "$options"; declare -f opensky_gpt; } |
        shasum -a 256) || fail "can't list the OpenSky tars"
    if [ "$OPENSKY_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$counts" -nt "$ROOT/build/gpstiles" ] &&
        [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        OPENSKY_COUNTS=$(sed -n 1p "$counts")
        OPENSKY_BUILD=$(sed -n 2p "$counts")
        return 0
    fi
    rm -rf "$dir" "$OPENSKY_GPT" "$counts" "$key"
    mkdir -p "$dir" || exit 1
    for tar in "$OPENSKY_DATA"/states_2022-06-27-*.csv.tar; do
        hour=$(basename "$tar" .csv.tar)
        # shellcheck disable=SC2086 # $options is several words
        tar -xOf "$tar" '*.csv.gz' | gunzip | "$ROOT/build/gpstiles" import $options -o "$dir/$hour.pts" /dev/stdin >> "$dir/hours.txt"
        local status=("${PIPESTATUS[@]}")
        [ "${status[0]}" = 0 ] && [ "${status[1]}" = 0 ] && [ "${status[2]}" = 0 ] ||
            { rm -rf "$dir"; fail "OpenSky import of $hour failed (tar ${status[0]}, gunzip ${status[1]}, import ${status[2]})"; }
    done
    awk '{ for (i = 1; i <= NF; i++) { split($i, kv, "="); sum[kv[1]] += kv[2] } }
         END { printf "rows=%d imported=%d skipped_zero=%d skipped_out_of_range=%d skipped_malformed=%d\n",
               sum["rows"], sum["imported"], sum["skipped_zero"], sum["skipped_out_of_range"], sum["skipped_malformed"] }' \
        "$dir/hours.txt" > "$counts"
    "$ROOT/build/gpstiles" build --tmp "$ROOT/build/validate" -o "$OPENSKY_GPT" "$dir"/states_*.pts >> "$counts" ||
        { rm -rf "$dir" "$counts"; fail "OpenSky build failed"; }
    rm -rf "$dir"
    echo "$now" > "$key"
    OPENSKY_COUNTS=$(sed -n 1p "$counts")
    OPENSKY_BUILD=$(sed -n 2p "$counts")
}

# GBIF's occurrences of 2024 with coordinates (step 18): one zip from tools/fetch-gbif.py holding one tab-separated CSV
# (decimalLatitude 22nd, decimalLongitude 23rd, a header line).
GBIF_DATA="$ROOT/data/raw/gbif"

# Streams the zip (unzip -p | import) and builds build/validate/gbif-2024.gpt with the default --mem, kept while the
# zip, the options, the program and this function's code are the same. Sets GBIF_GPT, GBIF_COUNTS and GBIF_BUILD.
# About 15 minutes (161 GB to decompress).
gbif_gpt() {
    GBIF_GPT=$ROOT/build/validate/gbif-2024.gpt
    local pts=$ROOT/build/validate/gbif-2024.pts counts=$ROOT/build/validate/gbif-2024.counts key=$ROOT/build/validate/gbif-2024.key
    local options="--delim tab --lat-col 22 --lon-col 23 --skip 1" now zip
    local zips=("$GBIF_DATA"/*.zip)
    [ "${#zips[@]}" = 1 ] && [ -f "${zips[0]}" ] || fail "want exactly one GBIF zip in $GBIF_DATA"
    zip=${zips[0]}
    now=$( { ls -lnT "$zip"; echo "$options"; declare -f gbif_gpt; } | shasum -a 256) || fail "can't list the GBIF zip"
    if [ "$GBIF_GPT" -nt "$ROOT/build/gpstiles" ] && [ "$counts" -nt "$ROOT/build/gpstiles" ] &&
        [ "$(cat "$key" 2> /dev/null)" = "$now" ]; then
        GBIF_COUNTS=$(sed -n 1p "$counts")
        GBIF_BUILD=$(sed -n 2p "$counts")
        return 0
    fi
    mkdir -p "$ROOT/build/validate" || exit 1
    rm -f "$GBIF_GPT" "$pts" "$counts" "$key"
    # shellcheck disable=SC2086 # $options is several words
    unzip -p "$zip" | "$ROOT/build/gpstiles" import $options -o "$pts" /dev/stdin > "$counts"
    local status=("${PIPESTATUS[@]}")
    if [ "${status[0]}" != 0 ] || [ "${status[1]}" != 0 ]; then
        rm -f "$pts" "$counts" # a zip cut short ends the rows early: counts that look whole
        fail "GBIF import failed (unzip ${status[0]}, import ${status[1]})"
    fi
    "$ROOT/build/gpstiles" build --tmp "$ROOT/build/validate" -o "$GBIF_GPT" "$pts" >> "$counts" ||
        { rm -f "$pts" "$counts"; fail "GBIF build failed"; }
    rm -f "$pts"
    echo "$now" > "$key"
    GBIF_COUNTS=$(sed -n 1p "$counts")
    GBIF_BUILD=$(sed -n 2p "$counts")
}

# ---- For steps 50 and 51, which compare points that have values with DuckDB. Their folder is $work ----
# VALIDATE_JOBS=6 is for a machine on which somebody works: the imports, DuckDB and the questions then have about so many processors, and DuckDB 3 GB of memory for each. `gpstiles build`
# doesn't go by it: it sorts with up to 8 threads and takes up to 8 GB. A whole number from 1 on. Without it all take what there is.

# Builds the program, the library and the extension, and says where they are. Sets gps, and python: "" without DuckDB, NumPy and PyArrow in data/tools/venv.
values_tools() {
    case ${VALIDATE_JOBS:-1} in 0* | *[!0-9]*) fail "VALIDATE_JOBS is a whole number from 1 on" ;; esac
    gps=$ROOT/build/gpstiles
    python=$ROOT/data/tools/venv/bin/python
    "$python" -I -c 'import duckdb, numpy, pyarrow' 2> /dev/null || python=
    make --no-print-directory -s build/gpstiles lib duckdb PYTHON="${python:-none}" > "$work/log" 2>&1 || make --no-print-directory -s build/gpstiles lib || fail "make failed: $(tail -3 "$work/log")"
    export GPSTILES_BIN=$gps GPSTILES_EXTENSION=$ROOT/build/duckdb/gpstiles.duckdb_extension GPSTILES_LIB
    GPSTILES_LIB=$(ls "$ROOT"/build/lib/libgpstiles.1.dylib "$ROOT"/build/lib/libgpstiles.so.1 2> /dev/null)
}

# plain_files "WITHOUT WHAT": T-Drive's four files have to be the ones that step 49's program wrote.
plain_files() {
    local without=$1 kind want
    if [ ! -f data/build/tdrive-timed.pts ]; then
        echo "  SKIPPED (no data/build/tdrive-timed.pts): files $without are as before"
        return
    fi
    for kind in "58a09fd20516154757a8ef0053ea9510a4e03a56d68cbf3590e8c803b8fc3f54" "77cdd32126048b08a482593f4e613ff59a8af0587ee6a1f6b49590718bf87932 --by-time" \
        "6325f324214b284652b07fb7f91cd68ca335990ffc1abab8fb493f093bb49491 --seconds" "40ce039dda7a3bb32d8df890c3093a41cc5b9a391a73f88b75cf858ad3914421 --seconds --by-time"; do
        # shellcheck disable=SC2086 # several words
        set -- $kind
        want=$1
        shift
        "$gps" build "$@" -o "$work/plain.gpt2" data/build/tdrive-timed.pts > /dev/null || fail "build $* failed"
        [ "$(shasum -a 256 "$work/plain.gpt2" | cut -d' ' -f1)" = "$want" ] || fail "a file $without isn't the one from before ($*)"
    done
    rm -f "$work/plain.gpt2"
    ok "10,064,891 points: the four files $without that can be made of them are byte for byte those of step 49"
}

# compare KIND QUESTIONS FILE...: what values_duckdb.py finds, one process for each file. The first call has DuckDB read the raw files ($raw).
compare() {
    local kind=$1 questions=$2 file pids=() bad=0
    shift 2
    if [ ! -f "$work/$kind.duckdb" ]; then
        # shellcheck disable=SC2086 # the names have no spaces
        "$python" -B tests/validate/values_duckdb.py "$gps" "$work" "$kind" "$1" 0 $raw || fail "DuckDB and the raw files of $kind"
    fi
    for file in "$@"; do
        "$python" -B tests/validate/values_duckdb.py "$gps" "$work" "$kind" "$file" "$questions" > "$work/said.$(basename "$file")" 2>&1 &
        pids+=($!)
        [ -z "${VALIDATE_JOBS:-}" ] || wait $! || bad=1
    done
    for file in "${pids[@]}"; do wait "$file" || bad=1; done
    for file in "$@"; do sed 's/^ */  ok  /' "$work/said.$(basename "$file")"; done
    [ $bad = 0 ] || fail "gpstiles and DuckDB differ about $kind"
}

# planned FILE...: the questions about a fleet that the plan for step 51 set itself, for one file after the other, and with nothing beside them that takes time
planned() {
    local file
    for file in "$@"; do
        "$python" -B tests/validate/values_duckdb.py "$gps" "$work" fleet "$file" plan > "$work/said.plan" 2>&1 || fail "$(tail -1 "$work/said.plan")"
        sed 's/^ */  ok  /' "$work/said.plan"
    done
}

# five_months KIND QUESTIONS "BUILD'S OPTIONS" "THOSE FOR A WEEK" IMPORT'S OPTIONS...: all 151 days of ships as one file, $work/KIND.gpt2, and as 22 weeks in a manifest,
# $work/weeks/weeks.gpsm; both verified, and compared with DuckDB.
five_months() {
    local kind=$1 questions=$2 all=$3 weekly=$4 began=$SECONDS imported built week days one other raw # the script's own $raw stays as it is
    shift 4
    mkdir "$work/all" "$work/weeks" || exit 1
    raw=$(ls data/raw/ais/AIS_2023_*.zip)
    # shellcheck disable=SC2016 # for the shells that xargs starts
    for days in $raw; do printf '%s\0' "$days"; done | xargs -0 -n 1 -P "$(((${VALIDATE_JOBS:-16} + 1) / 2))" bash -c 'set -o pipefail; day=${*: -1}; out=$1/$(basename "$day" .zip)
        unzip -p "$day" | "$0" import "${@:2:$#-2}" -o "$out.pts" /dev/stdin > "$out.txt"' "$gps" "$work/all" "$@" || fail "importing the ships"
    imported=$((SECONDS - began))
    # What import said about the days, added up as if it had read them all at once (but for the numbers of names)
    awk 'BEGIN { print "files=151" }
         { row = $1 ~ /^column=/ ? $1 " " : ""; if (!(row in what)) rows[++n] = row
           for (i = row == "" ? 1 : 2; i <= NF; i++) { split($i, kv, "="); if (kv[1] == "names") continue
               if (!((row, kv[1]) in sum)) what[row] = what[row] kv[1] " "
               sum[row, kv[1]] += kv[2] } }
         END { for (j = 1; j <= n; j++) { m = split(what[rows[j]], key, " "); line = rows[j]
               for (i = 1; i <= m; i++) line = line key[i] "=" sprintf("%.0f", sum[rows[j], key[i]]) (i < m ? " " : ""); print line } }' "$work"/all/*.txt > "$work/$kind.txt"
    began=$SECONDS
    # shellcheck disable=SC2086 # several options
    "$gps" build --mem 8G --time-step 300 $all -o "$work/$kind.gpt2" "$work"/all/*.pts > /dev/null || fail "building the ships"
    built=$((SECONDS - began))
    for week in $(seq 0 21); do # from 2023-01-01 on
        days=$(python3 -c 'import datetime, sys; print(*((datetime.date(2023, 1, 1) + datetime.timedelta(7 * int(sys.argv[2]) + d)).strftime(sys.argv[1] + "/AIS_%Y_%m_%d.pts") for d in range(7) if 7 * int(sys.argv[2]) + d < 151))' "$work/all" "$week")
        # shellcheck disable=SC2086
        "$gps" build --mem 4G --grid 1672531200:300 $weekly -o "$work/weeks/week$week.gpt2" $days > /dev/null || fail "building week $week"
    done
    "$gps" manifest add "$work/weeks/weeks.gpsm" "$work"/weeks/week*.gpt2 > /dev/null && "$gps" merge --rollup "$work/weeks/weeks.gpsm" > /dev/null || fail "putting the weeks together"
    rm -rf "$work/all" "$work"/weeks/week[0-9]*.gpt2 # the manifest has its own copies
    ok "$(sed -n 's/^.*imported=\([0-9]*\).*/\1/p' "$work/$kind.txt") ship positions: imported in $imported s, built in $built s (${all:-by place}), $(wc -c < "$work/$kind.gpt2" | tr -d ' ') bytes:" \
        "$("$gps" info "$work/$kind.gpt2" | sed -nE 's/^(values|tracks)_bytes=/\1 /p' | paste -sd, -)"
    began=$SECONDS
    "$gps" verify "$work/$kind.gpt2" > "$work/verify.one" 2>&1 &
    one=$!
    [ -z "${VALIDATE_JOBS:-}" ] || wait $one || fail "verify: $(tail -1 "$work/verify.one")"
    "$gps" verify "$work/weeks/weeks.gpsm" > "$work/verify.weeks" 2>&1 &
    other=$!
    [ -z "${VALIDATE_JOBS:-}" ] || wait $other || fail "verify: $(tail -1 "$work/verify.weeks")"
    compare "$kind" "$questions" "$work/$kind.gpt2" "$work/weeks/weeks.gpsm"
    wait $one || fail "verify: $(tail -1 "$work/verify.one")"
    wait $other || fail "verify: $(tail -1 "$work/verify.weeks")"
    ok "gpstiles verify finds each block of both as it should be, beside these questions ($((SECONDS - began)) s for all)"
    [ "$kind" != fleet ] || GPSTILES_TIMES=0 planned "$work/$kind.gpt2" "$work/weeks/weeks.gpsm" # so many points can take longer than those of a day: that is only told
}

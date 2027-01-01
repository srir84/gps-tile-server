#!/bin/bash
# step-48.sh: validates Step 48 (how many points each zone has, and when).
#   - 200 made-up districts of Beijing with holes and several parts, that share borders and corners with each other and with points: PostGIS counts the
#     same points of 10 million taxis for each zone and each 10 seconds (needs Docker and the taxis; STEP48_SKIP_POSTGIS=1)
#   - zones.py makes the zones that are meant: random points lie in the same ones for shapely, which has them in degrees (needs a Python with numpy and
#     shapely, for example STEP48_SHAPELY=venv/bin/python)
#   - New York's own taxi zones over 668 million points (needs data/raw/nyc-zones/taxi_zones.geojson and data/build/): the table is the one that DuckDB
#     gave the same numbers for (bench/results/step48/), also with half of the memory, which is never exceeded; and all zones in 64 bins of time take at
#     most 15 ms through HTTP
#   - the browser's reader, with the zones beside the data on a web server: 1,800 questions while every tenth answer of the server is a wrong one; new
#     zones from one moment to the next, also where the new table looks like the old one; a table that is damaged, gone, or another one, and what is
#     asked after it has been repaired; a page to log in that comes in a table's place
#   - Chrome opens a map with zones from a folder on a web server: the numbers it lists, and how much it fetches for them (STEP48_LARGE=1: New York)
# The last two need node, and emcc or Docker for `make wasm`; Chrome is SKIPPED if there is none.
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step48.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
make --no-print-directory -s build/gpstiles build/demo-gen || fail "make failed"

# ---- PostGIS ----
python=data/tools/venv/bin/python # it has numpy
if [ -n "${STEP48_SKIP_POSTGIS:-}${SKIP_DOCKER:-}" ]; then
    echo "  SKIPPED (PostGIS): STEP48_SKIP_POSTGIS or SKIP_DOCKER"
elif [ ! -f data/build/tdrive-timed.pts ] || [ ! -x $python ]; then
    echo "  SKIPPED (PostGIS): no data/build/tdrive-timed.pts or no data/tools/venv"
elif ! docker image inspect gpstiles-bench-postgis:pg16.16-p3.7.0 > /dev/null 2>&1; then
    echo "  SKIPPED (PostGIS): no image gpstiles-bench-postgis:pg16.16-p3.7.0 (bench/README.md)"
else
    python3 -B tests/validate/districts.py data/build/tdrive-timed.pts "$work/districts.geojson" || fail "no districts"
    python3 -I python/src/gpstiles/zones.py "$work/districts.geojson" "$work/districts.gpzone" > "$work/log" 2>&1 || fail "zones.py: $(tail -3 "$work/log")"
    $python bench/step48.py postgis --pts data/build/tdrive-timed.pts --zones "$work/districts.gpzone" --time-step 10 --work "$work" --out "$work/postgis.json" \
        > "$work/log" 2>&1 || fail "PostGIS: $(tail -5 "$work/log")"
    said=$(python3 -I - "$work/postgis.json" << 'END'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["numbers_compared"] > 10_000_000 and r["counted_twice"] > 1000 and r["in_a_zone"] > 1_000_000 and r["on_a_corner"] > 100 and r["on_a_straight_edge"] > 1000, r
print("%d made-up districts with %d corners, %s points: %s numbers are the same (%s, %.1f s)" %
      (r["zones"], r["corners"], format(r["points"], ","), format(r["numbers_compared"], ","), r["program"], r["join_s"]))
END
    ) || fail "PostGIS: not what it should be"
    ok "PostGIS: $said"
fi

# ---- shapely ----
with_shapely=
for p in "${STEP48_SHAPELY:-}" python3 $python; do
    [ -n "$p" ] && "$p" -I -c "import numpy, shapely" 2> /dev/null && with_shapely=$p && break
done
if [ -n "$with_shapely" ]; then
    "$with_shapely" -B tests/validate/zones_shapely.py > "$work/log" 2>&1 || fail "zones_shapely.py: $(tail -5 "$work/log")"
    ok "$(tail -1 "$work/log")"
else
    echo "  SKIPPED (shapely): no Python with numpy and shapely (STEP48_SHAPELY names one)"
fi

# ---- New York ----
if [ -f data/raw/nyc-zones/taxi_zones.geojson ] && [ -f data/build/nyc-taxi-timed.gpt2 ]; then
    mkdir "$work/nyc"
    ln -s "$ROOT/data/build/nyc-taxi-timed.gpt2" "$work/nyc/nyc.gpt2"
    python3 -I python/src/gpstiles/zones.py data/raw/nyc-zones/taxi_zones.geojson "$work/nyc/taxi.gpzone" --id locationid --name zone > "$work/log" 2>&1 ||
        fail "zones.py: $(tail -3 "$work/log")"
    python3 -B - "$work/nyc" <<'PY' || fail "New York's table: see above"
import hashlib, os, pathlib, platform, subprocess, sys, time
folder, tables, took = pathlib.Path(sys.argv[1]), set(), []
for mib in (1024, 512):
    began = time.monotonic()
    p = subprocess.Popen(["build/gpstiles", "zones", folder / "nyc.gpt2", folder / "taxi.gpzone", "--mem", f"{mib}M"], stdout=subprocess.PIPE, text=True)
    said = p.stdout.read().strip()
    _, status, used = os.wait4(p.pid, 0)
    most = used.ru_maxrss / (1 << 20 if platform.system() == "Darwin" else 1 << 10)  # macOS counts bytes, Linux KiB
    assert status == 0 and most <= mib, f"--mem {mib}M: exit status {status}, {most:.0f} MiB"
    tables.add(hashlib.sha256((folder / "nyc.gpt2.taxi.gpzt").read_bytes()).hexdigest())
    took.append(f"{time.monotonic() - began:.1f} s and {most:.0f} of {mib} MiB")
assert len(tables) == 1, "with less memory it is another table"
print(f"  ok  New York is counted in {', or in '.join(took)}: {said}")
PY
    build/gpstiles verify "$work/nyc/nyc.gpt2.taxi.gpzt" > "$work/log" 2>&1 || fail "verify: $(tail -3 "$work/log")"
    python3 bench/step48.py serve --data "$work/nyc/nyc.gpt2" --set taxi --out "$work/serve.json" > "$work/log" 2>&1 || fail "$(tail -5 "$work/log")"
    python3 -B - "$work" <<'PY' || fail "New York: see above"
import hashlib, json, pathlib, sys
work = pathlib.Path(sys.argv[1])
known = json.loads(pathlib.Path("bench/results/step48/duckdb_nyc.json").read_text())
table = hashlib.sha256((work / "nyc/nyc.gpt2.taxi.gpzt").read_bytes()).hexdigest()
assert table == known["table_sha256"], f"the table isn't the one that DuckDB agreed with: {table}"
r = json.loads((work / "serve.json").read_text())
for what in ("all_of_the_time_in_64_bins", "windows_in_64_bins"):
    assert r[what]["p95_ms"] <= 15, r
print(f"  ok  New York: the table is the one of which DuckDB confirmed {known['numbers_compared']:,} numbers; {r['zones']} zones in 64 bins of time, over {r['points']:,} points: "
      f"p50 {r['all_of_the_time_in_64_bins']['p50_ms']:.1f} ms, p95 {r['all_of_the_time_in_64_bins']['p95_ms']:.1f} ms; in windows of time {r['windows_in_64_bins']['p50_ms']:.1f} and "
      f"{r['windows_in_64_bins']['p95_ms']:.1f} ms")
PY
else
    echo "  SKIPPED (New York): no data/raw/nyc-zones/taxi_zones.geojson or no data/build/nyc-taxi-timed.gpt2"
fi

# ---- From a web server ----
command -v node > /dev/null || { echo "  SKIPPED (no node)"; echo "step-48.sh: PASSED"; exit 0; }
if command -v emcc > /dev/null || docker info > /dev/null 2>&1; then
    made=no
    for pause in 0 5; do # Docker that has just woken up refuses the first time
        sleep $pause
        make --no-print-directory -s wasm > "$work/log" 2>&1 && made=yes && break
    done
    [ $made = yes ] || fail "make wasm failed: $(tail -5 "$work/log")"
elif [ ! -f wasm/dist/worker.js ]; then
    echo "  SKIPPED (neither emcc nor Docker for make wasm)"
    echo "step-48.sh: PASSED"
    exit 0
fi
python3 -B - "$work" "$ROOT" <<'PY' || fail "see above"
import collections, concurrent.futures, json, os, pathlib, random, re, shutil, subprocess, sys, time

work, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
sys.path[:0] = [str(root / d) for d in ("tests/validate", "tests/e2e", "tools")]
os.environ["GPSTILES_BIN"] = str(root / "build/gpstiles")
import browser, online, test_remote, test_zones

BIN, SITE = root / "build/gpstiles", work / "site"


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stdout[-500:]}{r.stderr[-1500:]}")
    return r.stdout


def ok(text):
    print(f"  ok  {text}", flush=True)


def site(*args):
    run(sys.executable, "-I", "-B", root / "tools/site.py", *args, "--gpstiles", BIN)


def flights(folder, name, seed, count):
    (folder / f"{name}.csv").write_bytes(subprocess.run([root / "build/demo-gen", "--count", str(count), "--seed", str(seed)], capture_output=True, check=True).stdout)
    run(BIN, "import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "-o", folder / f"{name}.pts", folder / f"{name}.csv")
    run(BIN, "build", "--time-step", 60, "-o", folder / f"{name}.gpt2", folder / f"{name}.pts")


# ---- The data: flights.gpt2, days.gpsm (four segments), plain.gpt2 (no times), with one or two sets of zones; newer.gpt2: other flights
test_remote.make_data(work)
flights(work, "flights", 1, 300_000)
flights(work, "newer", 2, 300_000)
areas, few = test_remote.make_zones(work)
for data in ("flights.gpt2", "days.gpsm", "plain.gpt2", "newer.gpt2"):
    run(BIN, "zones", work / data, areas)
run(BIN, "zones", work / "days.gpsm", few)
site(SITE, work / "flights.gpt2", work / "days.gpsm", work / "plain.gpt2")
site("--index-only", work / "newer.gpt2")
DATA = {"flights": "data/flights.gpt2", "days": "data/days/days.gpsm", "plain": "data/plain.gpt2"}
FAILED = (500, 502, 503, 504)


# ---- The same answers, from a server that breaks ----
# (Meanwhile nobody may make a link to one of these files: for gpstiles' server that is a change, and the answer that it is giving may then not be kept for ever.)
def ask(job):
    name, seed, n, tight = job
    here, web = online.Native(BIN, SITE / DATA[name]), online.Web(SITE)
    q, also, c = online.Zonal(here, name, seed), online.Questions(here, name, seed + 1), collections.Counter()
    reader = online.Reader(**({"KEEP": 1, "MOST": 6, "STORE": 3} if tight else {}))
    web.tell(faults=0.1, seed=seed)
    for i in range(0, n, 10):
        if i % 20 == 0:
            if i > 0:
                reader.close_dataset(name)
            said = reader.open(web.url(DATA[name]))
            assert not said["errors"], said
        paths = [q.one() if q.rng.random() < 0.8 else also.one() for _ in range(10)]
        for path, got in zip(paths, reader.view(paths) if tight else [reader.get(p) for p in paths]):
            want = here.get(path)
            if got["status"] in FAILED and want[0] == 200:  # one part was refused three or five times in a row: the page says so, and it can be asked again
                c["refused at first"] += 1
                got = reader.get(path)
            assert online.same(want, got), (name, path, want[0], want[2][:200], got["status"], got["body"][:200])
            c["same"] += 1
            c["about zones"] += "/zonal" in path
    c["wrong answers of the server"] = sum(v for k, v in web.tell()["faults"].items() if k != "store")
    for p in (reader, here, web):
        p.close()
    return c


# ---- New zones from one moment to the next ----
def twins(name):
    """Two versions of the set "two" that are hard to tell apart: their tables are equally long, so each row and block lies where the other one's does, but
    their numbers differ. -> the folders with them"""
    rng, busy, seen = random.Random(48), online.Native(BIN, SITE / DATA[name]), {}
    spots = [[(b["bbox"][i] + b["bbox"][i + 2]) / 2 for i in (0, 1)] for b in busy.json(f"/api/datasets/{name}/hotspots?bbox={online.WORLD}&k=8")["hotspots"][:2]]
    busy.close()
    stars = [test_zones.star(rng, *spot, 40, 2, 9) for spot in spots]
    for n in range(100):
        folder = work / f"twin-{name}/{n}"
        shutil.copytree((SITE / DATA[name]).parent, folder, ignore=shutil.ignore_patterns("*.gpzt", "*.gpri", *(() if name == "days" else ("plain*", "days*"))))
        zones = [test_zones.feature([[[(round(lon + 0.003 * n, 6), lat) for lon, lat in star]]], nr=nr) for nr, star in zip("ab", stars)]
        gpzone, _ = test_zones.zones_file(folder, "two", zones, "--id", "nr")
        run(BIN, "zones", folder / pathlib.Path(DATA[name]).name, gpzone)
        tables = sorted(folder.glob("*.gpzt"))
        lengths = tuple((t.stat().st_size, t.read_bytes()[64:160]) for t in tables)
        for other in seen.get(tuple(size for size, _ in lengths), ()):
            if all(t.read_bytes()[600:] != (other / t.name).read_bytes()[600:] for t in tables):
                for f in (other, folder):
                    site("--index-only", f / pathlib.Path(DATA[name]).name)
                return other, folder, n + 1
        seen.setdefault(tuple(size for size, _ in lengths), []).append(folder)
    raise SystemExit("FAIL no two sets of zones whose tables are equally long")


def replaced(job):
    """The second set takes the place of the first while a page is open: with its sidecar, or some time before that. Each answer is that of one version,
    and none of the old one comes after one of the new. This reader keeps nothing, so each question looks at the server again."""
    name, folders, late, seed = job
    rights, web, c = [online.Native(BIN, f / pathlib.Path(DATA[name]).name) for f in folders], online.Web(SITE), collections.Counter()
    at = f"/{pathlib.PurePosixPath(DATA[name]).parent}/"
    first, second = ({at + f.name: str(f) for f in folder.iterdir() if f.name.endswith((".gpzt", ".gpri"))} for folder in folders)
    web.tell(files=first)
    q, reader = online.Zonal(rights[0], name, seed), online.Reader(web.url(DATA[name]), KEEP=0)
    for i in range(80):
        if i == 20:
            web.tell(files={a: f for a, f in second.items() if not late or a.endswith(".gpzt")})
        if i == 50:
            web.tell(files=second)
            time.sleep(1.1)  # so long it doesn't look for new data again, if there were none
        path = q.one().split("&zv=")[0]  # a page that asks for the old version is told so
        got = reader.get(path)
        fits = [k for k, r in enumerate(rights) if online.same(r.get(path), got)]
        c["both" if len(fits) > 1 else fits[0] if fits else "error"] += 1
        assert fits or got["status"] in (404, 500) and re.search("[.]gpzt: (changed or damaged on the server|was made from other zones than the data's sidecar says)", got["body"]), \
            (path, got["status"], got["body"][:300])
        assert fits != [0] or not c[1], (path, "an answer of the old zones after one of the new")
        assert i < 50 or fits and fits != [0], (i, path, got["status"], got["body"][:300])
    for p in (reader, web, *rights):
        p.close()
    assert c[0] >= 5 and c[1] >= 15 and (c["error"] > 0) == late, (name, late, c)
    return c


def added(name):
    """While a page is open, its data get zones: a new sidecar for the same data. The old one's pages aren't where they were, and the first question that
    needs one of them finds the new sidecar. (It has read little of the old one so far, and keeps nothing.)"""
    folder, side = work / f"bare-{name}", f"/{DATA[name]}.gpri"
    shutil.copytree((SITE / DATA[name]).parent, folder, ignore=shutil.ignore_patterns("*.gpzt", "*.gpri", *(() if name == "days" else ("plain*", "days*"))))
    site("--index-only", folder / pathlib.Path(DATA[name]).name)
    here, web, sets = online.Native(BIN, SITE / DATA[name]), online.Web(SITE), f"/api/datasets/{name}/zonal"
    web.tell(files={side: str(folder / pathlib.Path(DATA[name]).name) + ".gpri"})
    q, reader = online.Questions(here, name, 9), online.Reader(web.url(DATA[name]), KEEP=0)
    known = [json.loads(reader.get(sets)["body"])["zones"]]
    web.tell(files={side: str(SITE / side[1:])})
    for i in range(30):
        path = q.one()
        assert online.same(here.get(path), reader.get(path)), (name, i, path)
        known.append(json.loads(reader.get(sets)["body"])["zones"])
    now = here.json(sets)["zones"]
    found = known.index(now) if now in known else 0
    assert found and known == [[]] * found + [now] * (31 - found), (name, known)
    assert online.same(here.get(f"{sets}?zones=areas"), reader.get(f"{sets}?zones=areas"))
    for p in (reader, web, here):
        p.close()
    return found


# ---- A table that is something else ----
def lies(name):
    """One table is another one than the sidecar says. The reader says so, and everything else works; and once it has been repaired, so does that."""
    folder, path = (SITE / DATA[name]).parent, f"/api/datasets/{name}/zonal?zones=areas"
    last = sorted(f.name for f in folder.glob(f"{name}*.areas.gpzt"))[-1]
    address, data = f"/{pathlib.PurePosixPath(DATA[name]).parent}/{last}", folder / last.split(".areas")[0]
    spare = work / f"spare-{name}"
    spare.mkdir()
    shutil.copyfile(data, spare / "x.gpt2")
    shutil.copyfile(few, spare / "areas.gpzone")
    run(BIN, "zones", spare / "x.gpt2", spare / "areas.gpzone")
    table = bytearray((folder / last).read_bytes())
    table[-40] ^= 4  # in its last row
    (spare / "damaged").write_bytes(table)
    (spare / "short").write_bytes(table[:-1])
    (spare / "page").write_bytes(b"<!doctype html>" * 50_000)
    (spare / "little").write_bytes(b"<!doctype html>")
    damaged, wrong = (500, "changed or damaged on the server"), []
    side = {f"/{DATA[name]}.gpri": "nowhere"}
    for what, file, status, why in (("damaged", "damaged", *damaged), ("damaged while the data's sidecar is gone", "damaged", *damaged), ("gone", "nowhere", 404, "isn't there: gpstiles zones makes it"), ("not a table", "page", *damaged),
                                    ("nearly nothing", "little", 404, "isn't a table that this program can read"), ("cut short", "short", 500, "changed"),
                                    ("of other zones", "x.gpt2.areas.gpzt", 404, "was made from other zones than the data's sidecar says: tools/site.py makes that again"),
                                    ("of other data", work / "newer.gpt2.areas.gpzt", 404, "was made from other data: gpstiles zones makes it again")):
        web, here = online.Web(SITE), online.Native(BIN, SITE / DATA[name])
        reader = online.Reader(web.url(DATA[name]))
        assert online.same(here.get(f"/api/datasets/{name}/zonal"), reader.get(f"/api/datasets/{name}/zonal"))  # now it is open
        text = f"404 {last} {why}\n" if status == 404 else f"500 {last}: {why}"
        web.tell(files={address: str(spare / file), **(side if "sidecar" in what else {})})
        for _ in range(2):
            got = reader.get(path)
            assert got["status"] == status and got["body"].startswith(text), (name, what, got["status"], got["body"][:300])
        assert len(web.tell()["asked"]) <= 60, "it asks again and again"
        count = f"/api/datasets/{name}/count?bbox=-10,40,10,55"
        assert online.same(here.get(count), reader.get(count))
        web.tell(files={address: str(folder / last), **{a: str(SITE / a[1:]) for a in side}})
        got = reader.get(path)
        assert online.same(here.get(path), got), (name, what, "repaired", got["status"], got["body"][:300])
        for p in (reader, web, here):
            p.close()
        wrong.append(what)
    return wrong


def unlucky(name):
    """The first answers about the data, or about their sidecar, are wrong: three in a row don't matter. If the sidecar's are always, all but its zones is there,
    and these, too, as soon as the sidecar is. If only its pages are wrong, nothing is missing."""
    here, sets = online.Native(BIN, SITE / DATA[name]), f"/api/datasets/{name}/zonal"
    count, zones = f"/api/datasets/{name}/count?bbox=-10,40,10,55", f"{sets}?zones=areas"
    for address in (f"/{DATA[name]}", f"/{DATA[name]}.gpri"):
        right, wrong = SITE / address[1:], work / f"wrong-{pathlib.Path(address).name}"
        data = bytearray(right.read_bytes())
        data[300] ^= 1  # in its header
        wrong.write_bytes(data)
        for files, there in (([wrong] * 3 + [right], True), ([wrong], False)):
            if there or address.endswith(".gpri"):
                web, reader = online.Web(SITE), online.Reader()
                web.tell(files={address: [str(f) for f in files]})
                said = reader.open(web.url(DATA[name]))
                if there:  # it knows its zones although it can't ask for anything now
                    web.tell(faults=1.0, kinds=["503"])
                    assert online.same(here.get(sets), reader.get(sets)), address
                    web.tell(faults=0.0)
                assert not said["errors"] and online.same(here.get(count), reader.get(count)), (address, there, said)
                got = reader.get(zones)
                assert online.same(here.get(zones), got) if there else got["status"] == 404 and "the data's sidecar doesn't say so" in got["body"], (address, there, got["body"][:200])
                if not there:
                    assert json.loads(reader.get(sets)["body"])["zones"] == []
                    time.sleep(1.1)
                    web.tell(faults=1.0, kinds=["503"])
                    got = reader.get(sets)  # nobody knows whether there are any
                    assert got["status"] == 503, (address, got["status"], got["body"][:200])
                    web.tell(faults=0.0, files={address: str(right)})
                    time.sleep(1.1)
                    assert online.same(here.get(zones), reader.get(zones)) and online.same(here.get(sets), reader.get(sets)), address
                reader.close(), web.close()
    right, wrong = SITE / f"{DATA[name]}.gpri", work / f"wrong-pages-{name}"
    data = bytearray(right.read_bytes())
    for i in range(int.from_bytes(data[64 + 4 * 24 + 8 : 64 + 4 * 24 + 16], "little"), len(data), 64):  # from the first page on
        data[i] ^= 1
    wrong.write_bytes(data)
    web = online.Web(SITE)
    web.tell(files={f"/{DATA[name]}.gpri": str(wrong)})
    reader, q, also = online.Reader(web.url(DATA[name])), online.Zonal(here, name, 1), online.Questions(here, name, 2)
    for i in range(60):
        path = (q if i % 2 else also).one()
        got = reader.get(path)
        assert online.same(here.get(path), got), (name, i, path, got["status"], got["body"][:200])
    told = web.tell()["asked"]
    assert 1 <= sum(path.endswith(".gpri") for path, *_ in told) <= 12, "the sidecar is asked for again and again"
    reader.close(), web.close(), here.close()


def at_once():
    """A table is gone, and at the next moment the data are new: whoever asks about them doesn't get the answer that the first question got."""
    here, new, web = online.Native(BIN, SITE / DATA["flights"]), online.Native(BIN, work / "newer.gpt2"), online.Web(SITE)
    reader, count = online.Reader(web.url(DATA["flights"]), KEEP=0), "/api/datasets/{}/count?bbox={}"
    europe, asia = "-10,40,10,55", "60,-10,150,60"
    assert online.same(here.get(count.format("flights", europe)), reader.get(count.format("flights", europe)))
    table = f"/{DATA['flights']}.areas.gpzt"
    web.tell(files={table: "nowhere"})
    got = reader.get("/api/datasets/flights/zonal?zones=areas")
    assert got["status"] == 404 and got["body"] == "404 flights.gpt2.areas.gpzt isn't there: gpstiles zones makes it\n", got
    web.tell(files={f"/{DATA['flights']}{end}": str(work / f"newer.gpt2{end}") for end in ("", ".gpri", ".areas.gpzt")})
    # Of Europe it still has all it needs, and may go on answering for the old data. Asia it has to read.
    for box in (asia, europe):
        got, want = reader.get(count.format("flights", box)), new.get(count.format("newer", box))
        assert got["status"] == want[0] == 200, (got["status"], got["body"][:200])
        assert json.loads(got["body"])["count"] == json.loads(want[2])["count"] != json.loads(here.get(count.format("flights", box))[2])["count"], (got["body"], want[2])
    for p in (reader, web, here, new):
        p.close()


def login(seed):
    """The browser has kept a table's start from an earlier visit; now a page to log in comes in the place of the rest, or the table as a whole."""
    here, c = online.Native(BIN, SITE / DATA["flights"]), collections.Counter()
    for kind in ("login page", "whole"):
        web, visits = online.Web(SITE), work / f"visits-{kind}"
        q, reader = online.Zonal(here, "flights", seed), online.Reader(web.url(DATA["flights"]), visits=visits, STORE=64)
        assert reader.get("/api/datasets/flights/zonal?zones=areas&zone=5")["status"] == 200
        reader.close()
        reader = online.Reader(web.url(DATA["flights"]), visits=visits, STORE=64)
        reader.get("/api/datasets")  # now it is open
        for _ in range(12):
            path = q.one()
            web.tell(faults=1.0, kinds=[kind])
            with concurrent.futures.ThreadPoolExecutor(1) as pool:
                answer = pool.submit(reader.get, path)
                while not answer.done() and not web.tell()["faults"].get(kind):
                    time.sleep(0.005)
                web.tell(faults=0.0)
                got = answer.result()
            c["in spite of it"] += got["status"] == 200
            got = got if got["status"] not in FAILED else reader.get(path)
            assert online.same(here.get(path), got), (kind, path, got["status"], got["body"][:300])
            c["right"] += 1
        assert reader.get("/api/datasets")["store"]["right"] > 0
        reader.close(), web.close()
    here.close()
    return c


def visits(what, old, new):
    """Between two visits other zones, or other data, took the place of the old ones, and all files are as long as before, or nearly. The browser has kept
    pieces of the old tables: none of them is looked at. If nothing is new, they are."""
    kept, web, asked = work / f"visits-{what}", online.Web(SITE), []
    rights, at = [online.Native(BIN, f / "flights.gpt2") for f in (old, old, new)], f"/{pathlib.PurePosixPath(DATA['flights']).parent}/"
    q = online.Zonal(rights[0], "flights", 77)
    paths = [re.sub("&(snapshot|zv)=[^&]*", "", q.one()) for _ in range(40)]
    for right, folder in zip(rights, (old, old, new)):
        web.tell(files={at + f.name: str(f) for f in folder.glob("flights.gpt2*")})
        reader = online.Reader(web.url(DATA["flights"]), visits=kept, STORE=64)
        for path in paths:
            got = reader.get(path)
            assert online.same(right.get(path), got), (what, len(asked), path, got["status"], got["body"][:300])
        asked.append((got["store"]["right"], sum(".gpzt" in a[0] for a in web.tell()["asked"])))
        reader.close(), right.close()
    web.close()
    (none, first), (some, again), (stale, third) = asked
    assert none == 0 < some and again * 4 < first and stale == 0 and third * 2 > first, (what, asked)
    return some


with concurrent.futures.ThreadPoolExecutor(12) as pool:
    asked = [pool.submit(ask, (name, 100 + 7 * k, 200, k % 2 == 1)) for k in range(3) for name in DATA]
    lied = [pool.submit(lies, name) for name in DATA]
    logged = pool.submit(login, 5)
    opened = [pool.submit(unlucky, name) for name in ("flights", "days")] + [pool.submit(at_once)]
    more = [pool.submit(added, name) for name in ("flights", "days")]
    pairs = {name: pool.submit(twins, name) for name in ("flights", "days")}
    other = work / "other"  # the same zones, other data
    other.mkdir()
    for end in ("", ".gpri", ".areas.gpzt"):
        shutil.copy2(work / f"newer.gpt2{end}", other / f"flights.gpt2{end}")
    returned = [pool.submit(visits, "zones", *pairs["flights"].result()[:2]), pool.submit(visits, "data", (SITE / DATA["flights"]).parent, other)]
    changes = [pool.submit(replaced, (name, pairs[name].result()[:2], late, 30 + late)) for name in pairs for late in (False, True)]
    total = sum((a.result() for a in asked), collections.Counter())
    assert total["about zones"] > 1000 and total["wrong answers of the server"] > 100 and total["refused at first"] <= total["same"] // 50, total
    ok(f"{total['same']:,} answers from a server that breaks are the same as from gpstiles' own, {total['about zones']:,} of them about zones; {total['wrong answers of the server']} of the server's "
       f"were wrong, {total['refused at first']} questions had to be asked twice")
    c = sum((a.result() for a in changes), collections.Counter())
    ok(f"new zones, whose table is as long as the old one, while a page is open: {c[0]} answers of the old, {c[1]} of the new, {c['both']} of both, and {c['error']} errors while the "
       "table is there and its sidecar isn't")
    ok(f"zones for data that had none, while a page is open: it knows them after {' and '.join(str(m.result()) for m in more)} questions, and all answers are right")
    ok(f"a table is {', '.join(lied[0].result())}: the reader says so each time, everything else works, and when the right one is there again, so does that ({len(lied)} datasets)"
       if len({tuple(w.result()) for w in lied}) == 1 else "")
    for o in opened:
        o.result()
    ok("three wrong answers in a row at the beginning don't matter; without a sidecar only the zones are missing, until it is there; if only its pages are damaged, nothing is; "
       "new data are found also in the moment after a table was gone")
    again = [r.result() for r in returned]
    ok(f"another visit takes the tables from the browser's store ({' and '.join(map(str, again))} pieces); if the zones, or the data, are new, none of them")
    c = logged.result()
    ok(f"a page to log in, or a whole file, in the place of a part of the table: {c['right']} right answers, {c['in spite of it']} of them the first time")

# ---- Chrome ----
if not browser.available():
    print("  SKIPPED (no Google Chrome)")
    raise SystemExit(0)
large = os.environ.get("STEP48_LARGE") and (work / "nyc/taxi.gpzone").exists()
name, zones, place = ("nyc", "taxi", "11/40.7300/-73.9400") if large else ("flights", "areas", "2/30/0")
if large:
    shutil.rmtree(SITE)
    site(SITE, work / "nyc/nyc.gpt2")
READY = f"""(() => {{ const f = document.getElementById("map-frame");
  if (!f || !f.src || !f.contentDocument || new URL(f.src).search !== f.contentWindow.location.search) return false;
  const d = f.contentDocument, z = d.getElementById("zones"), list = d.getElementById("hotspots-list");
  return z && z.value === "{zones}" && list && list.children.length > 5; }})()"""
native, web, seen = online.Native(BIN, SITE / f"data/{name}.gpt2"), online.Web(SITE, "--rtt", 40, "--mbit", 50), []
total = native.json("/api/datasets")["datasets"][0]
with browser.Browser(1440, 900, webgl="software") as b:
    for visit in range(2):
        b.call("Page.navigate", url="about:blank")
        web.tell()
        t = time.monotonic()
        b.call("Page.navigate", url=f"{web.url('index.html')}#{name}/{place}?zones={zones}")
        b.wait(READY, 60)
        ms = (time.monotonic() - t) * 1e3
        parts = [a for a in web.tell()["asked"] if ".gp" in a[0]]
        seen.append((ms, sum(y - x + 1 for _, x, y, s in parts if s == 206) / 1e6, len(parts)))
        rows = b.js("""[...document.getElementById("map-frame").contentDocument.getElementById("hotspots-list").children].map((e) => [e.children[1].textContent, e.title])""")
        time.sleep(1)  # its tiles come, too: until the next visit nothing is on its way
    log = [e for e in b.log if "openstreetmap" not in e.get("url", "") and "a status of 499" not in e.get("text", "")] + b.errors
    assert not log, log
right = native.json(f"/api/datasets/{name}/zonal?zones={zones}")["counts"]
first = sorted((z for z in right if z["points"][0]), key=lambda z: -z["points"][0])[:20]  # sorted() keeps the order of equal ones, as the page does
assert [r[0] for r in rows] == [z["name"] or z["id"] for z in first] and all(f"{z['points'][0]:,}" in r[1] for r, z in zip(rows, first)), (rows, first)
assert seen[0][1] < 8 and seen[1][1] < seen[0][1], seen
ok(f"Chrome, over 40 ms and 50 Mbit/s: a map of {total['points']:,} points with {len(right)} zones, from a folder of files. The zones and their numbers are there after "
   f"{seen[0][0]:.0f} ms and {seen[0][1]:.2f} MB in {seen[0][2]} requests; on the next visit after {seen[1][0]:.0f} ms and {seen[1][1]:.2f} MB")
web.close(), native.close()
PY
echo "step-48.sh: PASSED"

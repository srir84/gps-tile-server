"""End-to-end tests of step 48: the points in areas. GeoJSON becomes a zones file (python -m gpstiles.zones), `gpstiles zones` counts into a table
beside the data, and the command or GET /api/datasets/{id}/zonal asks it. The right answers are worked out here, from the points and the GeoJSON."""

import collections
import csv
import fcntl
import fractions
import functools
import importlib.util
import io
import json
import math
import os
import pathlib
import random
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "e2e"))
import test_poly as http  # noqa: E402  (its server helpers)

TOOL = ROOT / "python" / "src" / "gpstiles" / "zones.py"
BIN, rules = http.BIN, http.poly_rules
FI_BIN = os.environ.get("GPSTILES_FI_BIN", str(ROOT / "build" / "tests" / "gpstiles-fi"))
EPOCH, STEP = 1_700_000_040, 60  # a multiple of a minute
MICRO = 10 ** 6  # where whole numbers are needed, these are millionths of a degree


def run(*args, ok=True, **more):
    r = subprocess.run([BIN, *map(str, args)], capture_output=True, text=True, timeout=120, **more)
    assert not ok or r.returncode == 0, (args, r.stderr)
    return r


def tool(*args, ok=True, **more):
    r = subprocess.run([sys.executable, "-I", str(TOOL), *map(str, args)], capture_output=True, text=True, timeout=120, **more)
    assert not ok or r.returncode == 0, (args, r.stderr)
    return r


def tool_itself():
    """The tool as a module, for what a file of a sensible size can't show."""
    spec = importlib.util.spec_from_file_location("zones_tool", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def feature(polygons, **properties):
    """A zone of polygons, which are lists of rings of (lon, lat) without the first corner again at the end."""
    closed = [[[*map(list, ring), list(ring[0])] for ring in polygon] for polygon in polygons]
    geometry = {"type": "Polygon", "coordinates": closed[0]} if len(closed) == 1 else {"type": "MultiPolygon", "coordinates": closed}
    return {"type": "Feature", "properties": properties, "geometry": geometry}


def zones_file(folder, name, features, *options):
    source = folder / f"{name}.geojson"
    source.write_text(json.dumps({"type": "FeatureCollection", "features": features}))
    said = tool(source, folder / f"{name}.gpzone", *options).stdout
    return folder / f"{name}.gpzone", said


def covers(rings, p):
    """Is the cell p in a polygon of rings of cells, or on an edge of it?"""
    inside = False
    for ring in rings:
        for a, b in zip(ring, ring[1:] + ring[:1]):
            if rules.on_closed_seg(a, b, p):
                return True
            if (a[1] > p[1]) != (b[1] > p[1]) and (rules.cross(a, b, p) > 0) == (b[1] > a[1]):
                inside = not inside
    return inside


def star(rng, lon, lat, corners, least, most, flat=1.5, limit=90.0):
    """A ring around a place that doesn't cross or touch itself."""
    while True:
        angles = sorted(rng.random() * 2 * math.pi for _ in range(corners))
        ring = [(round(lon + math.cos(a) * r, 6), round(max(min(lat + math.sin(a) * r / flat, limit), -limit), 6)) for a, r in ((a, rng.uniform(least, most)) for a in angles)]
        if simple([(round(x * MICRO), round(y * MICRO)) for x, y in ring]):
            return ring[::rng.choice((1, -1))]


def simple(ring):
    edges = list(zip(ring, ring[1:] + ring[:1]))
    return all(a != b for a, b in edges) and all(rules.cross(a, b, c) for (a, b), (_, c) in zip(edges, edges[1:] + edges[:1])) and not any(
        rules.segs_intersect_closed(*e, *f) for i, e in enumerate(edges) for j, f in enumerate(edges[:i]) if 1 < i - j < len(ring) - 1)


class Town:
    """Zones of every shape in a square of 900 m, and points between and on them. All edges are short, so no corners are added to them, and
    whether a point is in a zone follows from whole numbers alone."""

    def __init__(self, seed, count=4000, steps=600):
        rng = random.Random(seed)
        self.lon, self.lat, self.size = 13.0 + rng.random(), 50.0 + rng.random(), 0.008
        spot = lambda: (self.lon + rng.random() * self.size, self.lat + rng.random() * self.size)
        # a town of blocks with common corners, which cover the middle of the square without a gap
        n = 4
        grid = {(i, j): (self.lon + self.size * (i + 0.5 + (rng.random() - 0.5) * 0.7 * (0 < i < n)) / (n + 1),
                         self.lat + self.size * (j + 0.5 + (rng.random() - 0.5) * 0.7 * (0 < j < n)) / (n + 1)) for i in range(n + 1) for j in range(n + 1)}
        self.zones = {f"block {i}{j}": [[[grid[i, j], grid[i + 1, j], grid[i + 1, j + 1], grid[i, j + 1]][::rng.choice((1, -1))]]]
                      for i in range(n) for j in range(n)}
        lon, lat = self.lon + self.size / 2, self.lat + self.size / 2
        box = lambda r: [(lon - r, lat - r), (lon + r, lat - r), (lon + r, lat + r), (lon - r, lat + r)]
        self.zones["ring"] = [[box(0.003), box(0.0015)]]
        self.zones["hole"] = [[box(0.0015)]]  # its edge belongs to both
        self.zones["islands"] = [[star(rng, *spot(), rng.randrange(3, 9), 0.0003, 0.0009)] for _ in range(5)]
        self.zones['"Quotes", commas & Ünïcode'] = [[star(rng, *spot(), 12, 0.0004, 0.0024)]]
        self.zones["nobody"] = [[[(lon + 1.0, lat), (lon + 1.001, lat), (lon + 1.001, lat + 0.001)]]]
        for i in range(6):
            self.zones[f"star {i}"] = [[star(rng, *spot(), rng.randrange(3, 14), 0.0002, 0.0024)]]
        self.zones["frame"] = [[box(0.0005), box(0.0003)]]  # so small that it lies on the blocks, which are seen in its hole
        corners = [p for shape in self.zones.values() for polygon in shape for ring in polygon for p in ring]
        self.points = [(*spot(), rng.randrange(steps) if i else 0) for i in range(count)]  # the first one begins the first step
        self.points += [(*rng.choice(corners), rng.randrange(steps)) for _ in range(count // 20)]
        self.points += [(lon + rng.choice((-1, 1)) * 0.0015, lat + (rng.random() - 0.5) * 0.003, rng.randrange(steps)) for _ in range(count // 40)]
        self.steps = steps

    @functools.cached_property
    def inside(self):
        """For each point its step, and the zones it is in."""
        shapes = {name: [[[(rules.world_x_edge(lon), rules.world_y(lat)) for lon, lat in ring] for ring in polygon] for polygon in shape]
                  for name, shape in self.zones.items()}
        cells = [((rules.world_x_point(lon), rules.world_y(lat)), step) for lon, lat, step in self.points]
        return [(step, {name for name, shape in shapes.items() if any(covers(rings, p) for rings in shape)}) for p, step in cells]

    def features(self):
        return [feature(shape, nr=i, title=name) for i, (name, shape) in enumerate(self.zones.items(), 1)]

    def raw(self, first=0, end=None, timed=True):
        end = self.steps if end is None else end
        return [(lon, lat, EPOCH + t * STEP + (i * 7) % STEP) if timed else (lon, lat) for i, (lon, lat, t) in enumerate(self.points) if first <= t < end]

    def right(self, lo=0, hi=None, every=None, zone=None):
        """The answer for the steps lo..hi, as gpstiles gives it."""
        hi = self.steps - 1 if hi is None else hi
        every = every or hi - lo + 1
        bins = max((hi - lo) // every + 1, 1)
        points, some, several = [0] * bins, [0] * bins, [0] * bins
        counts = collections.defaultdict(lambda: [0] * bins)
        for step, zones in self.inside:
            if lo <= step <= hi:
                i = (step - lo) // every
                points[i] += 1
                some[i] += bool(zones)
                several[i] += len(zones) > 1
                for name in zones:
                    counts[name][i] += 1
        return {"points": points, "in_any_zone": some, "in_several_zones": several,
                "counts": [{"id": str(i), "name": name, "points": counts[name]} for i, name in enumerate(self.zones, 1) if zone in (None, str(i))]}


def numbers(answer):
    return {k: answer[k] for k in ("points", "in_any_zone", "in_several_zones", "counts")}


def test_every_zone_has_the_points_that_lie_in_it():
    """catches: a point that is counted in the wrong zone, twice in one, or not in both zones when it is on the edge between them; holes or parts of a zone that are ignored; a number under the wrong time or name (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        rng = random.Random(48)
        for seed in (1, 2):
            town = Town(seed)
            assert sum(len(zones) > 1 for _, zones in town.inside) > 400 and sum(not zones for _, zones in town.inside) > 50
            data = http.build_raw_dataset(tmp, f"town{seed}", town.raw(), time_step=STEP)
            zones, said = zones_file(tmp, "areas", town.features(), "--id", "nr", "--name", "title")
            assert "corners added" not in said, said
            right, mode = town.right(), (0o640, 0o604)[seed - 1]
            os.chmod(data, mode)
            assert run("zones", data, zones).stdout == (
                f"tables=1 points={len(town.points)} in_any_zone={right['in_any_zone'][0]} in_several_zones={right['in_several_zones'][0]} "
                f"bytes={(tmp / f'town{seed}.gpt2.areas.gpzt').stat().st_size}\n")
            assert (tmp / f"town{seed}.gpt2.areas.gpzt").stat().st_mode & 0o777 == mode  # who may read the points may read their numbers
            assert run("verify", tmp / f"town{seed}.gpt2.areas.gpzt").stdout.startswith(f"ok format=zones zones={len(town.zones)} points={len(town.points)} ")
            whole = json.loads(run("zones", data, "areas").stdout)
            assert numbers(whole) == right and (whole["id"], whole["zones"], whole["bins"], whole["start"]) == (f"town{seed}", "areas", 1, EPOCH)
            for _ in range(12):
                lo = rng.randrange(town.steps)
                hi = rng.randrange(lo, town.steps)
                every, zone = rng.choice([None, 1, 7, 60, 1000]), rng.choice([None, str(rng.randrange(1, len(town.zones) + 1))])
                # The window may begin and end anywhere within a step's minute: a point has the time at which its step begins.
                ask = ["--t0", EPOCH + lo * STEP - rng.randrange(STEP), "--t1", EPOCH + hi * STEP + rng.randrange(STEP)]
                ask += ["--every", every * STEP] if every else []
                ask += ["--zone", zone] if zone else []
                got, want = json.loads(run("zones", data, "areas", *ask).stdout), town.right(lo, hi, every, zone)
                assert numbers(got) == want and got["start"] == EPOCH + lo * STEP, (seed, lo, hi, every, zone)
                rows = list(csv.reader(io.StringIO(run("zones", data, "areas", *ask, "--csv").stdout)))
                length = (every or hi - lo + 1) * STEP
                assert rows == [["zone", "name", "start", "points"]] + [
                    [z["id"], z["name"], http.fmt_utc(EPOCH + lo * STEP + i * length), str(n)] for z in want["counts"] for i, n in enumerate(z["points"])]
        # the same places without times
        plain = http.build_raw_dataset(tmp, "plain", town.raw(timed=False), timed=False)
        run("zones", plain, zones)
        got = json.loads(run("zones", plain, "areas").stdout)
        assert numbers(got) == right and "start" not in got and "every" not in got
        assert run("zones", plain, "areas", "--csv", "--zone", 17).stdout == f'zone,name,start,points\n"17","ring",,{right["counts"][16]["points"][0]}\n'


def test_zones_of_a_manifest():
    """catches: numbers of a file that isn't in the data any more or is missing in them, when files are added, joined, dropped or cleaned away; tables that gc removes too early or never; a table for one file only (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town, store = Town(3, 3000, 900), tmp / "store"
        store.mkdir()
        (tmp / "copy of zones").mkdir()
        man, bounds = store / "town.gpsm", [0, 200, 330, 600, 900]
        parts = [http.build_raw_dataset(tmp, f"part{i}", town.raw(a, b), grid=f"{EPOCH}:{STEP}") for i, (a, b) in enumerate(zip(bounds, bounds[1:]))]
        zones, _ = zones_file(tmp, "areas", town.features(), "--id", "nr", "--name", "title")
        others, _ = zones_file(tmp, "other-areas", town.features()[:3], "--id", "nr")
        tables = lambda: sorted(p.name for p in store.glob("*.gpzt"))

        def check(end, every=50):
            for ask in ([], ["--every", every * STEP]):
                got = json.loads(run("zones", man, "areas", *ask).stdout)
                assert numbers(got) == town.right(0, max(t for t, _ in town.inside if t < end), every if ask else None), (end, ask)
            for name in tables():
                run("verify", store / name)
            assert not [name for name in os.listdir(store) if re.search(r"\.(tmp|old)-", name)], end
        run("manifest", "add", man, parts[0], parts[1])
        assert run("zones", man, "areas", ok=False).stderr.endswith(".areas.gpzt isn't there: gpstiles zones makes it\n")
        assert run("zones", man, zones).stdout.startswith("tables=2 ")
        check(330)
        run("zones", man, zones)  # in the place of those that are there
        check(330)
        run("manifest", "add", man, parts[2])  # counted without being asked
        assert len(tables()) == 3
        check(600)
        # What only some files have isn't carried on; what all have is.
        run("zones", man, others)
        os.unlink(store / tables()[1])
        assert ".other-areas." in run("zones", man, "other-areas", ok=False).stderr
        run("manifest", "add", man, parts[3])
        assert len(tables()) == 6
        check(900)
        # A file that comes back finds its old table, but the zones have changed since then: here two have each other's shape.
        shapes = town.features()
        shapes[0]["geometry"], shapes[1]["geometry"] = shapes[1]["geometry"], shapes[0]["geometry"]
        swapped, _ = zones_file(tmp / "copy of zones", "areas", shapes, "--id", "nr", "--name", "title")
        for others_now, first, second in ((swapped, 1, 0), (zones, 0, 1)):
            run("manifest", "drop", man, "--file", next(p.name for p in store.glob("*.gpt2") if p.read_bytes() == pathlib.Path(parts[2]).read_bytes()))
            run("zones", man, others_now)
            run("manifest", "add", man, parts[2])
            got, want = json.loads(run("zones", man, "areas").stdout)["counts"], town.right(0, max(t for t, _ in town.inside))["counts"]
            assert [z["points"] for z in got] == [want[first]["points"], want[second]["points"], *(z["points"] for z in want[2:])], first
        check(900)
        for ending in (".tmp-Ab12Yz", ".old-Ab12Yz"):
            (store / (tables()[0] + ending)).write_text("of a run that was killed")
        assert run("manifest", "gc", man).stdout.startswith("removed=2 kept=4")
        # A manifest may spell a segment "Town...": where names don't tell capitals apart, that is the same file, and its tables are needed. Elsewhere here by a second link.
        whole, segment = man.read_bytes(), tables()[0].removesuffix(".areas.gpzt")
        b, other = bytearray(whole), store / segment.replace("town", "Town")
        b[b.index(segment.encode())] ^= 32
        for at, crc in ((40, zlib.crc32(b[512 : 512 + 4 * 128])), (16, 0)):
            struct.pack_into("<I", b, at, crc)
        struct.pack_into("<I", b, 16, zlib.crc32(b[:512]))
        man.write_bytes(b)
        if not other.exists():
            os.link(store / segment, other)
        assert run("manifest", "gc", man).stdout.startswith("removed=0 kept=4") and len(tables()) == 6
        man.write_bytes(whole)
        if other.stat().st_nlink > 1:
            other.unlink()
        # Joined into one file, which gets its table; then the old ones go with their files, and only they.
        run("merge", "--compact", man)
        check(900)
        for name in ("town.s0.txt", "town.s0.0123456789abcdef.gpt2.UPPER.gpzt", "town2.s0.0123456789abcdef.gpt2.areas.gpzt", "notes.gpt2.areas.gpzt",
                     f"town.s0.0123456789abcdef.gpt2.{'a' * 33}.gpzt"):
            (store / name).write_text("not mine")
        before = tables()
        assert run("manifest", "gc", man, "--dry-run").stdout.startswith("removed=10 kept=1") and tables() == before  # 4 files, their 6 tables
        assert run("manifest", "gc", man).stdout.startswith("removed=10 kept=1")
        assert len([name for name in tables() if name.startswith("town.s0.") and ".areas." in name and "UPPER" not in name]) == 1 and len(tables()) == 5
        # Into another folder: there, too.
        copy = tmp / "copy"
        copy.mkdir()
        run("merge", "--compact", "-o", copy / "town.gpsm", man)
        assert run("zones", copy / "town.gpsm", "areas").stdout == run("zones", man, "areas").stdout
        # Counted for the segment itself: gc waits, and doesn't take the unfinished table for a leftover.
        segment = next(copy.glob("town.s0.*.gpt2"))
        slow = subprocess.Popen([FI_BIN, "zones", str(segment), str(others)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                env=dict(os.environ, GPSTILES_FAULT="pread:1:slow:sticky"))  # each read takes a millisecond
        while slow.poll() is None and not any(".gpzt.tmp-" in n for n in os.listdir(copy)):
            time.sleep(0.001)
        assert run("manifest", "gc", copy / "town.gpsm").stdout.startswith("removed=0 kept=1")
        assert slow.communicate(timeout=60)[1] == "" and slow.returncode == 0
        run("zones", copy / "town.gpsm", "other-areas")
        # It waits for a command that is changing the data, also if it is to count all of its files.
        with open(copy / ".gpstiles-manifest.lock", "r+") as lock:
            fcntl.lockf(lock, fcntl.LOCK_EX)
            waits = subprocess.Popen([BIN, "zones", str(copy / "town.gpsm"), str(zones)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            time.sleep(0.3)
            assert waits.poll() is None, waits.communicate()
        out, err = waits.communicate(timeout=60)
        assert waits.returncode == 0 and out.startswith("tables=1 ") and err == "", (out, err)
        # And then it looks what there is: here the segment has gone.
        before = sorted(p.name for p in copy.glob("*.gpzt"))
        with open(copy / ".gpstiles-manifest.lock", "r+") as lock:
            fcntl.lockf(lock, fcntl.LOCK_EX)
            waits = subprocess.Popen([BIN, "zones", str(segment), str(zones)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            time.sleep(0.3)
            assert waits.poll() is None, waits.communicate()
            for name in before:
                (copy / name).unlink()
            segment.unlink()
        out, err = waits.communicate(timeout=60)
        assert (waits.returncode, out) == (1, "") and "No such file or directory" in err and not list(copy.glob("*.gpzt")), (out, err)


def test_zones_keep_to_the_memory_that_was_given():
    """catches: --mem that is only a wish: for the file of the zones, for a manifest's new tables when files are joined, or a list of sets that reads all their zones (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town, store = Town(8, 2000, 400), tmp / "store"
        store.mkdir()
        parts = [http.build_raw_dataset(tmp, f"part{i}", town.raw(200 * i, 200 * i + 200), grid=f"{EPOCH}:{STEP}") for i in range(2)]
        zones, _ = zones_file(tmp, "areas", town.features(), "--id", "nr", "--name", "title")

        def held(*args, ok=True):
            """The most memory that the program held for a command."""
            r = subprocess.run([FI_BIN, *map(str, args)], capture_output=True, text=True, timeout=120, env=dict(os.environ, GPSTILES_FAULT="count"))
            assert not ok or r.returncode == 0, r
            return int(re.search(r"most_held=([0-9]+)", r.stderr)[1]), r

        # The fault build needs 14 MiB at least; a buffer for the largest zones file there can be wouldn't fit beside that.
        for data in (parts[0], http.build_raw_dataset(tmp, "still", town.raw(timed=False), timed=False)):
            least = int(re.search("--mem ([0-9]+)M", held("zones", data, zones, "--mem", "1M", ok=False)[1].stderr)[1])
            most, _ = held("zones", data, zones, "--mem", f"{least}M")
            assert most <= least << 20 < 24 << 20, (data, most, least)
        # Zones that need more by themselves: that is said before they are laid out in memory.
        ring = [(2 + math.cos(k * math.tau / 100000) / 9, 48 + math.sin(k * math.tau / 100000) / 9) for k in range(100000)]
        round_one, _ = zones_file(tmp, "round", [feature([[ring + ring[:1]]], nr="round")], "--id", "nr")
        most, r = held("zones", parts[0], round_one, "--mem", "1M", ok=False)
        assert r.returncode == 1 and "these zones need more memory: a larger --mem" in r.stderr and most < 1 << 20 < 12 * len(ring), (most, r)
        # Files that are joined keep their zones, but not at the price of more memory than was given.
        man = store / "town.gpsm"
        run("manifest", "add", man, *parts)
        run("zones", man, zones)
        folder = lambda: {p.name: p.read_bytes() for p in store.iterdir()}
        before = folder()
        r = run("merge", "--compact", "--mem", "1M", man, ok=False)
        assert r.returncode == 1 and re.search(r"that needs more memory: --mem [0-9]+M", r.stderr) and folder() == before, r
        run("merge", "--compact", man)
        assert numbers(json.loads(run("zones", man, "areas").stdout)) == town.right(0, max(t for t, _ in town.inside), None)
        # The list of a dataset's sets reads no names, so it doesn't notice that they are damaged. Whoever asks for the zones hears it.
        run("zones", parts[0], zones)
        table = pathlib.Path(f"{parts[0]}.areas.gpzt")
        b = bytearray(table.read_bytes())
        b[512 + 64 + 3] ^= 1
        table.write_bytes(b)
        proc, port = http.start_server([parts[0]])
        status, _, listed = http.http_req(port, "/api/datasets/part0/zonal")
        asked = http.http_req(port, "/api/datasets/part0/zonal?zones=areas")
        http.stop_server(proc)
        assert status == 200 and [(z["name"], z["count"]) for z in json.loads(listed)["zones"]] == [("areas", len(town.zones))], listed
        assert asked[0] == 404 and b"isn't a table that this program can read" in asked[2], asked


def test_stopped_commands_leave_whole_tables_or_none():
    """catches: half a table under its final name, or its temporary file, after Ctrl-C or `kill` while points are counted; the good table before it gone; or new zones for some of a manifest's files and old ones for the others (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        rng, town, store = random.Random(4802), Town(5, 9000), tmp / "store"
        store.mkdir()
        parts = [http.build_raw_dataset(tmp, f"part{i}", town.raw(200 * i, 200 * i + 200), grid=f"{EPOCH}:{STEP}") for i in range(3)]
        zones, _ = zones_file(tmp, "areas", town.features(), "--id", "nr")
        few, _ = zones_file(tmp / "store", "areas", town.features()[:2], "--id", "nr")
        man = store / "town.gpsm"
        run("manifest", "add", man, *parts[:2])
        folder = lambda: {p.name: p.read_bytes() for p in store.iterdir()}

        def put(files):
            for p in store.iterdir():
                p.unlink()
            for name, data in files.items():
                (store / name).write_bytes(data)

        def reads(command, files):
            """How often it reads: if all reads from one of them on fail, it fails, too."""
            lo, hi = 0, 1 << 14
            while hi - lo > 1:
                put(files)
                middle = (lo + hi) // 2
                r = subprocess.run([FI_BIN, *map(str, command)], capture_output=True, env=dict(os.environ, GPSTILES_FAULT=f"pread:{middle}:eio:sticky"))
                lo, hi = (middle, hi) if r.returncode else (lo, middle)
            return lo
        add, plain = ["manifest", "add", man, parts[2]], folder()
        begin = {"zones": 1, "manifest": reads(add, plain)}  # the reads before points are counted: these needn't be slow
        put(plain)
        run("zones", man, few)
        before = folder()
        for command in (["zones", man, zones], add):
            run(*command)
            done, stopped = folder(), 0
            for n, sig in enumerate((signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT) * 15):
                if n >= 12 and stopped >= 3:
                    break  # on a busy machine many signals come when the command has already ended
                put(before)
                proc = subprocess.Popen([FI_BIN, *map(str, command)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                        env=dict(os.environ, GPSTILES_FAULT=f"pread:{begin[command[0]]}:slow:sticky"))  # each takes a millisecond
                while proc.poll() is None and not any(".gpzt.tmp-" in n for n in os.listdir(store)):
                    pass
                time.sleep(rng.random() * 0.02)
                proc.send_signal(sig)
                rc, left = proc.wait(timeout=30), folder()
                assert left in (before, done), (command, sig, rc, [n for n in {*left, *before} if left.get(n) != before.get(n)])
                stopped += rc == -sig and left != done
            assert stopped >= 3, (command, stopped)
            put({**before, **{n: data for n, data in done.items() if n.endswith(".gpzt")}})
            run(*command)
            assert folder() == done
            put(before)


def test_the_zonal_route():
    """catches: /zonal with another answer than the command, one that may be kept for ever though it can change, a wrong status, or a damaged table that takes the whole dataset with it (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town = Town(4, 2000)
        data = http.build_raw_dataset(tmp, "town", town.raw(), time_step=STEP)
        old = http.build_raw_dataset(tmp, "old", town.raw(timed=False), fmt="v1", timed=False)
        plain = http.build_raw_dataset(tmp, "plain", town.raw(timed=False), timed=False)
        zones, _ = zones_file(tmp, "areas", town.features(), "--id", "nr", "--name", "title")
        few, _ = zones_file(tmp, "few", town.features()[16:18], "--id", "title")
        proc, port = http.start_server([data, old, plain])
        try:
            def ask(query="", ds="town", status=200, **headers):
                got = http.http_req(port, f"/api/datasets/{ds}/zonal{query}", headers={k.replace("_", "-"): v for k, v in headers.items()})
                assert got[0] == status, (query, got)
                return got[1], got[2].decode() if status != 200 or "gpzone" not in query else got[2]
            nothing = lambda ds: json.dumps({"id": ds, "zones": []}, separators=(",", ":")) + "\n"
            assert [ask(ds=ds)[1] for ds in ("town", "old", "plain")] == [nothing("town"), nothing("old"), nothing("plain")]
            assert ask("?zones=areas", status=404)[1] == "404 town.gpt2.areas.gpzt isn't there: gpstiles zones makes it\n"
            # A table is there as soon as it has been written.
            run("zones", data, zones)
            run("zones", data, few)
            run("zones", plain, few)
            listed = json.loads(ask()[1])
            assert [(z["name"], z["count"], z["bytes"]) for z in listed["zones"]] == [("areas", len(town.zones), zones.stat().st_size), ("few", 2, few.stat().st_size)]
            # What else lies there isn't one: names that no set can have, and a pipe, which nobody waits for.
            for name in ("UPPER", "with space", "ä", "a.b", ""):
                (tmp / f"town.gpt2.{name}.gpzt").write_bytes((tmp / "town.gpt2.few.gpzt").read_bytes())
            assert json.loads(ask()[1]) == listed
            os.mkfifo(tmp / "town.gpt2.pipe.gpzt")
            assert ask("?zones=pipe", status=404)[1] == "404 town.gpt2.pipe.gpzt isn't a table that this program can read\n"
            assert [z for z in json.loads(ask()[1])["zones"] if z["name"] != "pipe"] == listed["zones"]
            os.unlink(tmp / "town.gpt2.pipe.gpzt")
            zv, v = listed["zones"][0]["zv"], next(d["v"] for d in json.loads(http.http_req(port, "/api/datasets")[2])["datasets"] if d["id"] == "town")
            for query, args in (("", []), (f"&t0={EPOCH + 60 * STEP}&t1={EPOCH + 200 * STEP}&every={7 * STEP}", ["--t0", EPOCH + 60 * STEP, "--t1", EPOCH + 200 * STEP, "--every", 7 * STEP]),
                                ("&zone=17", ["--zone", 17]), ("&format=json", [])):
                headers, text = ask("?zones=areas" + query)
                assert text == run("zones", data, "areas", *args).stdout, query
                assert (headers["Content-Type"], headers["Cache-Control"], headers["X-Snapshot"]) == ("application/json", "private, no-cache", v)
                again = http.http_req(port, f"/api/datasets/town/zonal?zones=areas{query}", headers={"If-None-Match": headers["ETag"]})
                assert again[0] == 304 and again[2] == b""
                headers, text = ask("?zones=areas&format=csv" + query.replace("&format=json", ""))
                assert text == run("zones", data, "areas", "--csv", *args).stdout and headers["Content-Type"] == "text/csv; charset=utf-8"
            assert json.loads(ask("?zones=few&zone=ring")[1])["counts"][0]["id"] == "ring"
            assert json.loads(ask("?zones=few", ds="plain")[1])["counts"][1]["points"] == town.right(zone="18")["counts"][0]["points"]
            headers, shapes = ask("?zones=areas&format=gpzone")
            assert shapes == zones.read_bytes() and headers["Content-Type"] == "application/octet-stream"
            # Only an answer for a certain version of both the data and the zones stays right.
            for query, final in ((f"&snapshot={v}&zv={zv}", True), (f"&snapshot={v}", False), (f"&zv={zv}", False)):
                for form in ("", "&format=csv", "&format=gpzone"):
                    assert ("immutable" in ask("?zones=areas" + query + form)[0]["Cache-Control"]) == final, (query, form)
            head = http.http_req(port, "/api/datasets/town/zonal?zones=areas", method="HEAD")
            assert head[0] == 200 and head[2] == b"" and int(head[1]["Content-Length"]) == len(ask("?zones=areas")[1].encode())
            for query, status, why in (
                    ("?zones=", 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?zones=Areas", 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?zones=../areas", 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?zones=" + "a" * 33, 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?zones=areas&zones=few", 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?format=json", 400, "zones must be one set's name, 1 to 32 of a-z 0-9 - _"),
                    ("?zones=areas&bins=64", 400, "unknown parameter: zonal takes zones, t0, t1, every, zone, format, snapshot, zv"),
                    ("?zones=areas&zone=" + "1" * 65, 400, "zone must be one zone's id, at most 64 bytes"),
                    ("?zones=areas&format=xml", 400, "format must be json, csv or gpzone"),
                    ("?zones=areas&format=gpzone&format=csv", 400, "format must be json, csv or gpzone"),
                    ("?zones=areas&every=0", 400, "every must be a whole number of seconds"),
                    ("?zones=areas&every=-60", 400, "every must be a whole number of seconds"),
                    ("?zones=areas&every=60&every=120", 400, "every must be a whole number of seconds"),
                    ("?zones=areas&zone=1&zone=2", 400, "zone must be one zone's id, at most 64 bytes"),
                    (f"?zones=areas&zv={zv}&zv={zv}", 400, "zv must be the zones' version from zonal"),
                    (f"?zones=areas&snapshot={v}&snapshot={v}", 400, "snapshot is given more than once"),
                    ("?zones=areas&every=90", 400, "every must be a multiple of the data's time step"),
                    ("?zones=areas&t0=5", 400, "t0 and t1 must both be set"),
                    ("?zones=areas&snapshot=!", 400, "snapshot must be a version (v) from /api/datasets"),
                    (f"?zones=areas&zv={zv}0", 400, "zv must be the zones' version from zonal"),
                    ("?zones=areas&zv=0123", 409, f"the zones' version is now {zv}"),
                    (f"?zones=areas&snapshot={'0' * 32}&zv={zv}", 409, f"the dataset's version is now {v}"),
                    ("?zones=areas&zone=99", 404, "there is no zone with this id"),
                    ("?zones=none", 404, "town.gpt2.none.gpzt isn't there: gpstiles zones makes it")):
                said = ask(query, status=status)[1]
                assert said == f"{status} {why}\n", (query, said)
            assert ask("?zones=few&every=60", ds="plain", status=400)[1] == "400 the points have no times\n"
            assert ask("?zones=few&t0=0&t1=9", ds="plain", status=400)
            long = f"&t0=0&t1={EPOCH}&every={STEP}"
            assert ask("?zones=areas" + long, status=422)[1] == "422 more than 262144 numbers: ask for less time, a longer every, or one zone\n"
            assert ask("?zones=areas", ds="old", status=404)[1] == "404 this dataset can't have zones\n"
            # A name as programs write it into an address: a space as + or as %20, a plus as %2B. In a number a plus is as wrong as ever.
            names, _ = zones_file(tmp, "names", town.features()[:1] + [feature(town.zones["ring"], title="a+b & 5%")], "--id", "title")
            run("zones", data, names)
            for name in ("block 00", "a+b & 5%"):
                for quote in (urllib.parse.quote_plus, urllib.parse.quote):
                    assert [z["id"] for z in json.loads(ask(f"?zones=names&zone={quote(name)}")[1])["counts"]] == [name], (name, quote)
            assert ask("?zones=names&zone=a+b+%26+5%25", status=404)[1] == "404 there is no zone with this id\n"
            assert ask(f"?zones=areas&every=+{STEP}", status=400)[1] == "400 every must be a whole number of seconds\n"
            # Other zones under the same name: another version.
            zones_file(tmp, "areas", town.features()[:5], "--id", "nr")
            run("zones", data, zones)
            assert ask(f"?zones=areas&zv={zv}", status=409) and len(json.loads(ask("?zones=areas")[1])["counts"]) == 5
            # A table with one wrong byte gives no answer; everything else goes on.
            table = tmp / "town.gpt2.few.gpzt"
            right, whole = table.read_bytes(), ask("?zones=few&every=600")[1]
            answers = collections.Counter()
            for at in range(0, len(right), 7):
                wrong = bytearray(right)
                wrong[at] ^= 1 << at % 8
                (tmp / "new").write_bytes(wrong)
                os.replace(tmp / "new", table)
                got = http.http_req(port, "/api/datasets/town/zonal?zones=few&every=600")
                answers[got[0]] += 1
                assert got[0] == 200 and got[2].decode() == whole or got[0] in (404, 500), (at, got)
                if got[0] == 500:
                    assert got[2] == b"500 the zones' table is damaged: gpstiles zones makes it again\n", got
            assert answers[404] > 20 and answers[500] > 20 and answers[200] < sum(answers.values()) / 2, answers  # 200: damage in a part that isn't needed
            table.write_bytes(right[:-1])
            assert ask("?zones=few", status=404)[1] == "404 town.gpt2.few.gpzt isn't a table that this program can read\n"
            table.write_bytes(right)
            table.chmod(0)
            if os.geteuid() != 0:  # one that is there but can't be read isn't one that isn't there
                assert ask("?zones=few", status=500)[1] == "500 town.gpt2.few.gpzt Permission denied\n"
                assert ask(status=500)[1] == "500 town.gpt2.few.gpzt Permission denied\n"
                table.chmod(0o644)
                tmp.chmod(0o300)  # nor is one that can't be read a folder without tables
                try:
                    assert ask(status=500)[1] == "500 the dataset's folder can't be read\n" and ask("?zones=few")
                finally:
                    tmp.chmod(0o700)
            os.unlink(table)
            os.symlink("town.gpt2.areas.gpzt", table)
            assert ask("?zones=few")
            assert http.http_req(port, "/healthz")[0] == 200 and http.http_req(port, "/api/datasets/town/count?bbox=13,50,14.1,51.1")[0] == 200
            # The points of one file aren't those of another.
            other = http.build_raw_dataset(tmp, "town", town.raw()[1:], time_step=STEP)
            proc2, port2 = http.start_server([other])
            try:
                got = http.http_req(port2, "/api/datasets/town/zonal?zones=areas")
                assert got[0] == 404 and got[2] == b"404 town.gpt2.areas.gpzt was made from other data: gpstiles zones makes it again\n"
                assert json.loads(http.http_req(port2, "/api/datasets/town/zonal")[2])["zones"] == []
            finally:
                http.stop_server(proc2)
            assert 'route="zonal",code="200"' in http.http_req(port, "/metrics")[2].decode()
        finally:
            http.stop_server(proc)


def covers_degrees(polygon, lon, lat):
    """Is a place in a polygon whose edges are straight in degrees? The polygon may go beyond 180 degrees. None: closer than 10 cm to an edge."""
    inside = False
    for turn in (-360 * MICRO, 0, 360 * MICRO):
        p = (lon + turn, lat)
        for ring in polygon:
            for a, b in zip(ring, ring[1:] + ring[:1]):
                off, wide = rules.cross(a, b, p), math.hypot(b[0] - a[0], b[1] - a[1])
                if abs(off) / wide * 0.111 < 0.1 and min(a[0], b[0]) - 2 <= p[0] <= max(a[0], b[0]) + 2 and min(a[1], b[1]) - 2 <= lat <= max(a[1], b[1]) + 2:
                    return None
                if (a[1] > lat) != (b[1] > lat) and (off > 0) == (b[1] > a[1]):
                    inside = not inside
    return inside


def degrees(polygon):
    return [[(lon / MICRO, lat / MICRO) for lon, lat in ring] for ring in polygon]


def test_areas_are_the_same_on_the_map_as_in_degrees():
    """catches: a long slanted edge that isn't straight in degrees, an area across the 180th meridian or beyond the map's ends that is cut wrongly, or whose hole on the other side of the meridian becomes an area of its own, a gap between two neighbors (step 48)"""
    rng = random.Random(4801)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        for turn in range(3):
            m = lambda lon, lat: (round(lon * MICRO), round(lat * MICRO))
            shapes = {}
            for i in range(9):  # large stars all over the world: over the poles' ends of the map, and over the 180th meridian
                lon, lat = (180 + rng.uniform(-20, 20)) if i % 3 == 0 else rng.uniform(-100, 100), rng.choice((-60, 0, 65)) + rng.uniform(-15, 15)
                shapes[f"star {i}"] = [[m(*p) for p in star(rng, lon, lat, rng.randrange(3, 12), 3, 70, 2)]]
            shapes["frame"] = [[m(150, -40), m(210, -45), m(215, 30), m(155, 35)], [m(170, -20), m(175, 20), m(190, 25), m(195, -15)]]
            shapes["far hole"] = [[m(140, -30), m(212, -35), m(205, 41), m(151, 38)], [m(183, -20), m(189, 21), m(201, 5)], [m(157, 1), m(169, 2), m(163, 20)]]
            shapes["near hole"] = [[m(-120, 50), m(-125, 72), m(-195, 74), m(-190, 48)], [m(-186, 55), m(-181, 53), m(-184, 66)], [m(-179, 60), m(-150, 55), m(-160, 70)]]
            # Neighbors: a strip around the world, cut by slanted lines.
            cuts = [(lon + rng.uniform(-20, 20), lon + rng.uniform(-20, 20)) for lon in range(-180, 180, 60)]
            cuts.append((cuts[0][0] + 360, cuts[0][1] + 360))
            strip = {f"part {i}": [[m(a, -88), m(c, -88), m(d, 88), m(b, 88)]] for i, ((a, b), (c, d)) in enumerate(zip(cuts, cuts[1:]))}
            shapes.update(strip)
            places = [(rng.randrange(-180 * MICRO, 180 * MICRO), rng.randrange(-85 * MICRO, 85 * MICRO)) for _ in range(3000)]
            edges = [(a, b) for shape in shapes.values() for ring in shape for a, b in zip(ring, ring[1:] + ring[:1])]
            for _ in range(6000):  # close to an edge, 10 cm to 3 m, where a wrong curve would show
                a, b = rng.choice(edges)
                t, off, wide = rng.random(), rng.choice((-1, 1)) * rng.uniform(2, 30), math.hypot(b[0] - a[0], b[1] - a[1]) or 1
                lon, lat = a[0] + (b[0] - a[0]) * t - (b[1] - a[1]) / wide * off, a[1] + (b[1] - a[1]) * t + (b[0] - a[0]) / wide * off
                if abs(lat) < 85 * MICRO:
                    places.append((round(lon + 180 * MICRO) % (360 * MICRO) - 180 * MICRO, round(lat)))
            between = []
            for (a, b) in cuts[:-1]:  # on the line between two parts of the strip, as well as millionths can say it
                for _ in range(300):
                    t = rng.uniform(0.02, 0.98)
                    between.append((round((a + (b - a) * t + 180) * MICRO) % (360 * MICRO) - 180 * MICRO, round((-88 + 176 * t) * MICRO)))
            right = collections.Counter()
            for lon, lat in places[:]:
                covered = {name: covers_degrees(shape, lon, lat) for name, shape in shapes.items()}
                if None in covered.values() or (lon, lat) == (0, 0):
                    places.remove((lon, lat))
                else:
                    right.update(name for name, yes in covered.items() if yes)
            assert len(places) > 7000, len(places)
            # What is written with longitudes above 180 can also be written with a jump at the 180th meridian.
            jump = turn % 2 == 1
            wrap = lambda ring: [((lon + 180) % 360 - 180, lat) for lon, lat in ring] if jump else ring
            narrow = lambda ring: max(lon for lon, _ in ring) - min(lon for lon, _ in ring) < 180
            turned = lambda ring: ring[(k := rng.randrange(len(ring))):] + ring[:k]  # a ring may begin on either side of it
            features = [feature([[turned(wrap(ring) if all(map(narrow, degrees(shape))) else ring) for ring in degrees(shape)]], id=name)
                        for name, shape in shapes.items()]
            zones, _ = zones_file(tmp, "world", features, "--id", "id", *(["--dateline"] if jump else []))
            data = http.build_raw_dataset(tmp, "places", [(lon / MICRO, lat / MICRO) for lon, lat in places], timed=False)
            run("zones", data, zones)
            got = json.loads(run("zones", data, "world").stdout)
            assert got["points"] == [len(places)] and {z["id"]: z["points"][0] for z in got["counts"] if z["points"][0]} == dict(right), turn
            zones, _ = zones_file(tmp, "strip", [f for f in features if f["properties"]["id"] in strip], "--id", "id", "--dateline")
            data = http.build_raw_dataset(tmp, "between", [(lon / MICRO, lat / MICRO) for lon, lat in between if abs(lat) < 85 * MICRO], timed=False)
            run("zones", data, zones)
            got = json.loads(run("zones", data, "strip").stdout)
            assert got["in_any_zone"] == got["points"] and got["in_several_zones"][0] < got["points"][0] / 5, (turn, got)
        # An edge from 180 to -180 is no way at all with --dateline, but goes around the world along the poles, where that is the only way to close the ring.
        antarctic = [(-180, -84), (-90, -70), (0, -75), (90, -66), (180, -84), (180, -90)]
        for name, ring, same, options in (
                ("with both ends", [(170, -10), (180, -10), (-180, -10), (-170, -10), (-170, 10), (-180, 10), (180, 10), (170, 10)],
                 [(170, -10), (180, -10), (190, -10), (190, 10), (180, 10), (170, 10)], ["--dateline"]),
                ("over the map's end", [(170, 80), (170, 89), (180, 89), (-180, 89), (-170, 89), (-170, 80), (-180, 80), (180, 80)],
                 [(170, 80), (170, 89), (180, 89), (190, 89), (190, 80), (180, 80)], ["--dateline"]),
                ("from the other side", [(-170, 80), (-170, 89), (-180, 89), (180, 89), (170, 89), (170, 80)],
                 [(-170, 80), (-170, 89), (-180, 89), (-190, 89), (-190, 80)], ["--dateline"]),
                ("Antarctic", [*antarctic, (-180, -90)], [*antarctic, (0, -90), (-180, -90)], []),
                ("Antarctic again", [*antarctic, (-180, -90)], [*antarctic, (0, -90), (-180, -90)], ["--dateline"]),
                ("world", [(-180, -90), (180, -90), (180, 90), (-180, 90)], [(-180, -90), (0, -90), (180, -90), (180, 90), (0, 90), (-180, 90)], []),
                ("world again", [(-180, -90), (180, -90), (180, 90), (-180, 90)], [(-180, -90), (0, -90), (180, -90), (180, 90), (0, 90), (-180, 90)], ["--dateline"])):
            a, b = (zones_file(tmp, f"way{i}", [feature([[r]])], *options)[0].read_bytes() for i, r in enumerate((ring, same)))
            assert a == b, name
        # Which ring is the outline can be seen: it is the widest. (GeoJSON wants it first, but what an odd number of edges encloses is the same in any order.)
        outline, hole, there = [(170, -20), (195, -20), (195, 20), (170, 20)], [(-179, -5), (-170, -5), (-170, 5)], [(181, -5), (190, -5), (190, 5)]
        a, b = (zones_file(tmp, f"order{i}", [feature([rings])])[0].read_bytes() for i, rings in enumerate(([hole, outline], [there, outline])))
        assert a == b
    zones = tool_itself()
    cells = lambda *rings: zones.read(feature([list(rings)]))[0][0][2]
    # Two neighbors are cut in the same place at the 180th meridian. These edges cross it just beside the border of two cells: worked out from the other end, it would be the other one.
    for (a, b), c, d in ((((142.2, -59.1), (192.6, 19.7)), (150.0, 60.0), (200.0, -70.0)), (((174.8, 5.4), (232.0, -54.0)), (230.0, 60.0), (171.0, -70.0)),
                         (((125.6, -54.4), (222.7, 42.7)), (130.0, 60.0), (215.0, -70.0)), (((175.1, -2.5), (216.4, 50.0)), (171.0, 60.0), (210.0, -70.0))):
        cuts = [{y for polygon in cells(ring) for r in polygon for x, y in r if x in (0, zones.WORLD - 1)} for ring in ([a, b, c], [b, a, d])]
        assert len(cuts[0]) == len(cuts[1]) == 2 and len(cuts[0] & cuts[1]) == 1, (a, b, cuts)
    # A hole may touch its outline, and a ring itself, in a corner that lies on an edge. Written with decimals it lies a little beside it; that is no crossing.
    beside = collections.Counter()
    for _ in range(400):
        (x, y), (dx, dy), n = (rng.randrange(-900, 900), rng.randrange(-600, 600)), (rng.randrange(1, 40), rng.randrange(-20, 20)), rng.randrange(3, 9)
        at = lambda k, off=0: ((10 * x + k * 10 * dx - off * dy) / 100, (10 * y + k * 10 * dy + off * dx) / 100)
        k = rng.randrange(1, n)
        outline, hole = [at(0), at(n), at(n, 60), at(0, 60)], [at(k), at(n - 0.5, 30), at(0.5, 30)]
        beside[(at(n)[0] - at(0)[0]) * (at(k)[1] - at(0)[1]) == (at(n)[1] - at(0)[1]) * (at(k)[0] - at(0)[0])] += 1
        assert len(cells(outline, hole)[0]) == 2 and len(cells([at(0), at(k), *hole[1:], at(k), *outline[1:]])[0]) == 1, (outline, hole)
        try:
            cells(outline, [at(k, -1e-7), *hole[1:]])  # a tenth of a millimeter or more beyond the edge
            raise AssertionError(f"a hole that crosses its outline is taken: {outline}, {hole}")
        except zones.ZonesError as error:
            assert "crosses itself near" in str(error), error
    assert beside[False] > 40 and beside[True] > 40, beside


def test_the_tool_refuses_what_it_does_not_understand():
    """catches: areas that are taken although they mean something else (another coordinate system, crossed edges, two zones with one id), an error without a reason, or a good file that is lost with it (step 48)"""
    square = [(1, 1), (2, 1), (2, 2), (1, 2)]
    one = lambda ring, **more: {**feature([[ring]], **{"id": 1, "name": "a", **more})}
    all_of = lambda *features, **more: {"type": "FeatureCollection", "features": list(features), **more}
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        out = tmp / "out.gpzone"
        good = tool("-", out, input=json.dumps(all_of(one(square))))
        assert good.stdout == f"{out}: 1 zones, 1 polygons, 4 corners, {out.stat().st_size} bytes\n" and good.stderr == ""
        first = out.read_bytes()
        nyc = {"type": "name", "properties": {"name": "urn:ogc:def:crs:EPSG::2263"}}
        hint = "Convert the file first, for example with ogr2ogr -t_srs EPSG:4326"
        eight = [(1, 1), (2, 2), (2, 1), (1, 2)]
        for source, options, why in (
                ("{", (), "Expecting property name"),
                ([1, 2], (), "this isn't GeoJSON"),
                ({"features": []}, (), "this isn't GeoJSON"),
                (all_of(), (), "there are 0 zones, and a zones file has 1 to 4,096"),
                (all_of(*(one(square, id=i) for i in range(4097))), ("--id", "id"), "there are 4,097 zones, and a zones file has 1 to 4,096"),
                (all_of(one(square), crs=nyc), (), "the file is in urn:ogc:def:crs:EPSG::2263, not in WGS 84. " + hint.replace("the file", "it")),
                (all_of(one([(1e6, 2e5), (1e6, 3e5), (2e6, 3e5)])), (), f"feature 1 has a corner at 1e+06, 200000: these aren't degrees of longitude and latitude (WGS 84). {hint}"),
                (all_of(one(square), one([(170, 1), (-170, 1), (-170, 2)])), (), "feature 2 has an edge from longitude 170 to -170. If it is meant to go the short way, across the 180th meridian, say so with --dateline; if it is meant to be that long, give it a corner on the way\n"),
                (all_of(one([(-180, -23), (180, -23), (180, 23), (-180, 23)])), (), "feature 1 has an edge from longitude -180 to 180. If it is meant to go the short way, across the 180th meridian, say so with --dateline; if it is meant to be that long, give it a corner on the way\n"),
                (all_of(one([(175, -9), (180, -9), (-180, -9), (-175, -9), (-175, 9), (175, 9)])), (), "feature 1 has an edge from longitude 180 to -180. If it is meant to go the short way, "),
                (all_of({"type": "Polygon", "coordinates": [[[170, 1], [0, 9], [-170, 1]]]}), (), "feature 1 has an edge from longitude -170 to 170. If it is meant to go the short way, "),  # a ring that isn't closed
                (all_of(one([(-90, 60), (0, 60), (90, 60), (180, 60), (270, 60)])), ("--dateline",), "feature 1 goes around a pole: cut it at the 180th meridian first"),
                (all_of(one(eight)), (), "feature 1 crosses itself near 1.500000, 1.500000. Repair it (ST_MakeValid, make_valid), or take what an odd number of its edges encloses with --even-odd"),
                (all_of(one(square)), ("--id", "nr"), "feature 1 has no property 'nr', only 'id', 'name'"),
                (all_of(one(square, id=None)), ("--id", "id"), "feature 1 has no id"),
                (all_of(one(square, id="")), ("--id", "id"), "feature 1: its id must have 1 to 64 bytes, and '' has 0"),
                (all_of(one(square, id="ü" * 33)), ("--id", "id"), f"feature 1: its id must have 1 to 64 bytes, and '{'ü' * 33}' has 66"),
                (all_of(one(square, name="x" * 201)), ("--name", "name"), f"feature 1: its name must have 0 to 200 bytes, and '{'x' * 40}'... has 201"),
                (all_of(one(square, name="a\nb")), ("--name", "name"), "feature 1: its name 'a\\nb' has control characters"),
                (all_of(one(square), one(square, name="b")), ("--id", "id", "--name", "name"), "feature 2 (1) is named 'b', but an earlier feature with this id is 'a'"),
                (all_of({"type": "Feature", "properties": {}, "geometry": {"type": "Point", "coordinates": [1, 2]}}), (), "feature 1 is a Point, but a zone needs polygons"),
                (all_of({"type": "Feature", "properties": {}, "geometry": {"type": "Polygon"}}), (), "this GeoJSON is broken: KeyError('coordinates')"),
                (all_of(one([(1, 1), (2,), (2, 2)])), (), "this GeoJSON is broken: IndexError('"),
                (all_of({**one(square), "properties": ["a", 1]}), ("--id", "a"), "this GeoJSON is broken: "),
                (all_of({**one(square), "geometry": 5}), (), "this GeoJSON is broken: "),
                ("[" * 200000, (), "this GeoJSON is broken: RecursionError("),
                (all_of(one(square)), ("--tolerance", "0"), "the tolerance must be above 0 meters")):
            text = source if isinstance(source, str) else json.dumps(source)
            r = tool("-", out, *options, ok=False, input=text)
            assert r.returncode == 1 and r.stdout == "" and r.stderr.startswith("gpstiles.zones: " + why) and r.stderr.count("\n") == 1, (why, r)
            assert out.read_bytes() == first and sorted(p.name for p in tmp.iterdir()) == ["out.gpzone"], why
        r = tool(tmp / "missing.geojson", out, ok=False)
        assert r.returncode == 1 and "No such file" in r.stderr, r
        (tmp / "folder.gpzone").mkdir()
        r = tool("-", tmp / "folder.gpzone", ok=False, input=json.dumps(all_of(one(square))))
        assert r.returncode == 1 and r.stderr.count("\n") == 1 and sorted(p.name for p in tmp.iterdir()) == ["folder.gpzone", "out.gpzone"], r  # and nothing half done
        (tmp / "folder.gpzone").rmdir()
        zones = tool_itself()
        shapes, _ = zones.read(all_of(one(square)))
        zones.MOST_BYTES = len(first)
        assert zones.encode(shapes) == first
        zones.MOST_BYTES -= 1
        try:
            zones.encode(shapes)
            raise AssertionError("a file of any size is made")
        except zones.ZonesError as error:
            assert str(error) == f"these zones take {len(first)} bytes, and a zones file may have {len(first) - 1}: simplify them first"
        # What it takes, and says.
        assert tool("-", out, "--even-odd", input=json.dumps(all_of(one(eight)))).returncode == 0
        flat = [one(ring, id=f"line {i}") for i, ring in enumerate(([(1, 1), (2, 1), (1, 1)], [(1, 1), (2, 1), (3, 1)], [(5, 2), (5, 4), (5, 3), (5, 1)], [(1, 1)] * 4))]
        said = tool("-", out, "--id", "id", input=json.dumps(all_of(one(square), one([(3, 3), (4, 3), (4, 4)]), *flat))).stdout
        assert "5 zones, 2 polygons, " in said and "features with the same id became one zone: 1 (2)" in said, said
        assert all(f"feature {i + 3} (line {i}) has no area" in said for i in range(4)), said
        assert "corners added to long edges, so that these are straight in degrees within 0.01 m" in said, said
        umask = os.umask(0o027)
        try:
            out.unlink()
            tool("-", out, input=json.dumps(one(square)["geometry"]))
        finally:
            os.umask(umask)
        assert out.stat().st_mode & 0o777 == 0o640


def test_the_zones_command_refuses_and_leaves_nothing():
    """catches: a wrong call that does something, a reason that isn't said, or half a table left in the folder (step 48)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        town, store = Town(5, 1500), tmp / "store"
        store.mkdir()
        data = http.build_raw_dataset(store, "town", town.raw(), time_step=STEP)
        old = http.build_raw_dataset(store, "old", town.raw(timed=False), fmt="v1", timed=False)
        zones, _ = zones_file(tmp, "areas", town.features(), "--id", "nr")
        whole = zones.read_bytes()
        (tmp / "cut.gpzone").write_bytes(whole[:-1])
        (tmp / "long.gpzone").write_bytes(whole + b"\0")
        (tmp / "UPPER.gpzone").write_bytes(whole)
        (tmp / "huge.gpzone").write_bytes(whole + bytes(17 << 20))
        (tmp / "text.gpzone").write_text("zones")
        (tmp / "folder.gpzone").mkdir()
        before = sorted(p.name for p in store.iterdir())
        usage = "(usage: gpstiles zones FILE.gpt2|.gpsm (ZONES.gpzone [--mem SIZE] | ZONES [--t0 SEC --t1 SEC] [--every SEC] [--zone ID] [--csv]))"
        for args, code, why in (
                ([data], 2, "missing arguments " + usage),
                ([data, zones, "more"], 2, "bad argument 'more'"),
                ([data, zones, "--every", 60], 2, "to count, only --mem can be given"),
                ([data, zones, "--csv"], 2, "to count, only --mem can be given"),
                ([data, "areas", "--mem", "1G"], 2, "only for counting, with ZONES.gpzone"),
                ([data, zones, "--mem", "1"], 2, "want a size from 1M to 64G, like 512M or 1G"),
                ([data, "areas", "--t0", 5], 2, "--t0 and --t1 must both be given"),
                ([data, "areas", "--t1", 5], 2, "--t0 and --t1 must both be given"),
                ([data, "areas", "--t0", 5, "--t1", 4], 2, "--t0 must be <= --t1"),
                ([data, "areas", "--every", 0], 2, "want a whole number of seconds"),
                ([data, "areas", "--t0", "noon", "--t1", 4], 2, "want a whole signed integer (Unix seconds)"),
                ([data, "areas", "--zone"], 2, "bad argument '--zone'"),
                ([data, tmp / "UPPER.gpzone"], 2, "want ZONES.gpzone to count, or ZONES to ask, with a name of 1 to 32 of a-z 0-9 - _"),
                ([data, "a" * 33], 2, "want ZONES.gpzone to count, or ZONES to ask, with a name of 1 to 32 of a-z 0-9 - _"),
                ([data, tmp / "none.gpzone"], 1, "none.gpzone: No such file or directory"),
                ([data, tmp / "folder.gpzone"], 1, "folder.gpzone: Is a directory"),
                ([data, tmp / "text.gpzone"], 1, "text.gpzone: not a zones file (.gpzone) that this program can read"),
                ([data, tmp / "cut.gpzone"], 1, "cut.gpzone: "),
                ([data, tmp / "long.gpzone"], 1, "long.gpzone: "),
                ([data, tmp / "huge.gpzone"], 1, "huge.gpzone: "),
                ([store / "none.gpt2", zones], 1, "none.gpt2: No such file or directory"),
                ([old, zones], 1, "old.gpt: it must be a .gpt2"),
                ([old, "areas"], 1, "old.gpt.areas.gpzt isn't there: gpstiles zones makes it"),
                ([data, "areas"], 1, "town.gpt2.areas.gpzt isn't there: gpstiles zones makes it")):
            r = run("zones", *args, ok=False)
            assert r.returncode == code and r.stdout == "" and why in r.stderr and r.stderr.count("\n") == 1, (args, why, r)
            assert sorted(p.name for p in store.iterdir()) == before, args
        run("zones", data, zones)
        table = store / "town.gpt2.areas.gpzt"
        for args, why in ((["--every", 90], "every must be a multiple of the data's time step"), (["--zone", "99"], "there is no zone with this id"),
                          (["--t0", 0, "--t1", EPOCH, "--every", STEP], "more than 262144 numbers: ask for less time, a longer every, or one zone")):
            r = run("zones", data, "areas", *args, ok=False)
            assert (r.returncode, r.stdout, r.stderr) == (1, "", f"gpstiles zones: {data}: {why}\n"), r
        # A table that says something else than its points: only counting again shows it.
        for name, why in (("towngpt2areas.gpzt", "a table of zones has a name like FILE.gpt2.SET.gpzt, and lies beside FILE.gpt2"), ("none.gpt2.areas.gpzt", "No such file"),
                          ("town.gpt2.none.gpzt", "town.gpt2.none.gpzt isn't there: gpstiles zones makes it")):
            r = run("verify", store / name, ok=False)
            assert r.returncode == 1 and why in r.stderr and r.stdout == "", r
        golden = ROOT / "tests" / "golden" / "format"
        (tmp / "points.gpt2").write_bytes((golden / "gpt2_zone_points.gpt2").read_bytes())
        for name in ("table_of_gpt2_zone_points", *sorted(p.stem for p in golden.glob("table_verify_*.gpzt"))):
            (tmp / "points.gpt2.some.gpzt").write_bytes((golden / f"{name}.gpzt").read_bytes())
            r = run("verify", tmp / "points.gpt2.some.gpzt", ok=False)
            assert r.returncode == (0 if "verify" not in name else 1) and (r.stdout == "") == ("verify" in name) and (r.returncode == 0 or any(
                r.stderr == f"gpstiles verify: {tmp / 'points.gpt2.some.gpzt'}: {why}\n" for why in ("the table isn't what counting the points again gives", "a broken zones file"))), (name, r)
        less = http.build_raw_dataset(tmp, "town", town.raw()[1:], time_step=STEP)
        assert run("verify", table).stdout.endswith("checksums=verified\n")
        os.replace(less, data)
        r = run("verify", table, ok=False)
        assert r.returncode == 1 and "was made from other data: gpstiles zones makes it again" in r.stderr, r
        # A folder that can't be written to.
        os.chmod(store, 0o555)
        try:
            r = run("zones", data, zones, ok=False)
            assert os.geteuid() == 0 or r.returncode == 1 and "town.gpt2.areas.gpzt: Permission denied" in r.stderr, r
        finally:
            os.chmod(store, 0o755)
        assert sorted(p.name for p in store.iterdir()) == sorted([*before, table.name])

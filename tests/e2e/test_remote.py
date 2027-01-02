"""Datasets on a web server (step 45). tools/site.py makes their sidecars. The browser reader's C code, compiled for this machine
(tests/wasm/remote_test.c), reads them as the page does, piece by piece. The page itself: tests/validate/step-45.sh."""
import concurrent.futures
import contextlib
import http.client
import importlib.util
import io
import json
import os
import pathlib
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tests" / "e2e")]
import format_ref  # noqa: E402  (the independent reader of docs/FORMAT.md)
import test_zones as zoning  # noqa: E402  (its helpers that make zones)
BIN = pathlib.Path(os.environ.get("GPSTILES_BIN", ROOT / "build/gpstiles")).resolve()
READER = pathlib.Path(os.environ.get("GPSTILES_REMOTE_BIN") or BIN.parent / "tests/remote").resolve()
SITE = ROOT / "tools/site.py"
GOLDEN = ROOT / "tests/golden/format"
SANITIZED = os.environ.get("GPSTILES_SANITIZER") == "1"
T0 = 1_700_000_000


def run(*args, ok=True):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=600)
    assert (r.returncode == 0) == ok, f"{args}: exit {r.returncode}\n{r.stdout[-1500:]}{r.stderr[-1500:]}"
    return r.stdout + r.stderr


def make_site():
    spec = importlib.util.spec_from_file_location("make_site", SITE)  # not "site": Python has its own
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def make_data(folder):
    """days.gpsm: four segments, two of them with their points by time, too (the reader has no use for these), and their rollup.
    exact.gpsm: two of these days, with steps of ten minutes and the points' seconds. cargo.gpsm: the same two with values, a tenth of which is missing, and some names of 420.
    plain.gpt2: all points without times. Most lie in a few places."""
    rng, more = random.Random(45), random.Random(50)
    places = [(rng.uniform(-170, 170), rng.uniform(-60, 70), 10 ** rng.uniform(-4, 0)) for _ in range(12)]
    everything = bytearray()
    for day in range(4):
        raw = bytearray()
        for _ in range(45_000):
            lon, lat, spread = places[min(int(rng.expovariate(0.6)), 11)]
            if rng.random() < 0.05:
                lon, lat, spread = 0.0, 0.0, 50.0
            raw += struct.pack("<ddq", max(-180, min(180, rng.gauss(lon, spread))), max(-85, min(85, rng.gauss(lat, spread / 2))),
                               T0 + day * 65536 + int(rng.triangular(0, 60000)))
        (folder / "raw").write_bytes(raw)
        everything += raw
        run(BIN, "import", "--raw", "24", "-o", folder / "day.pts", folder / "raw")
        run(BIN, "build", "--grid", f"{T0}:1", *(["--by-time"] if day % 2 else []), "-o", folder / f"day{day}.gpt2", folder / "day.pts")
        if day < 2:
            run(BIN, "build", "--grid", f"{T0}:600", "--seconds", *(["--by-time"] if day % 2 else []), "-o", folder / f"exact{day}.gpt2", folder / "day.pts")
            with (folder / "day.csv").open("w") as out:
                print("lon,lat,time,speed,kind,depth,berth", file=out)
                for i, (lon, lat, at) in enumerate(struct.iter_unpack("<ddq", raw)):  # in some places they are fast, and some kinds are only there
                    place = abs(int(lon)) % 7
                    print(f"{lon:.7f},{lat:.7f},{at}", "" if i % 10 == 0 else f"{abs(rng.gauss(place * 5, 2)):.1f}",
                          "" if i % 11 == 0 else ("Tanker", "Cargo", "a, b", "Tug; 50% off", "Fähre", "Yacht", "7")[(place + rng.randrange(1 + place)) % 7],
                          rng.randrange(-300, 40) if place else 0, f"berth {place}-{more.randrange(60):02}", sep=",", file=out)
            run(BIN, "import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "speed=speed:1:0..40", "--category", "kind=kind",
                "--value", "depth=depth", "--category", "berth=berth:1000", "-o", folder / "day.pts", folder / "day.csv")
            run(BIN, "build", "--grid", f"{T0}:60", "--tracks", "kind", *(["--by-time"] if day % 2 else []), "-o", folder / f"cargo{day}.gpt2", folder / "day.pts")
    run(BIN, "manifest", "add", folder / "days.gpsm", *(folder / f"day{day}.gpt2" for day in range(4)))
    run(BIN, "manifest", "add", folder / "exact.gpsm", *(folder / f"exact{day}.gpt2" for day in range(2)))
    run(BIN, "manifest", "add", folder / "cargo.gpsm", *(folder / f"cargo{day}.gpt2" for day in range(2)))
    run(BIN, "merge", "--rollup", folder / "days.gpsm")
    (folder / "raw").write_bytes(b"".join(everything[i : i + 16] for i in range(0, len(everything), 24)))
    run(BIN, "import", "--raw", "16", "-o", folder / "day.pts", folder / "raw")
    run(BIN, "build", "-o", folder / "plain.gpt2", folder / "day.pts")


def make_zones(folder):
    """areas.gpzone: 60 zones all over the world, which overlap. few.gpzone: two of them."""
    rng = random.Random(4545)
    stars = [[[zoning.star(rng, rng.uniform(-140, 140), rng.uniform(-55, 60), rng.randrange(3, 30), 1, 10 ** rng.uniform(0.5, 1.5))] for _ in range(1 + i % 3)]
             for i in range(60)]
    zones = [zoning.feature(star, nr=f"{i}é" if i % 5 else i, title=f'the "{i}"') for i, star in enumerate(stars)]
    return [zoning.zones_file(folder, name, those, "--id", "nr", "--name", "title")[0] for name, those in (("areas", zones), ("few", zones[:2]))]


def read(data, questions, *options):
    """-> what the reader says, and its numbers by name"""
    says = run(READER, "--questions", questions, *options, *(data if isinstance(data, list) else [data]))
    names = "questions(?=:)|empty|refused|given up|waves|for opening|KB|wrong pieces|of them in the data|questions without|answers about zones|answers about values"
    numbers = {name: float(n) for n, name in re.findall(rf"([\d.]+) ({names})", says)}
    for what in ("zones", "values"):
        numbers[f"waves for {what}"] = float((re.search(rf"about {what} after (\d+)", says) or [0, 0])[1])
    assert numbers["questions"] == questions, says
    return says, numbers


def with_sums(side):
    """The sidecar with the checksums that its sections and its header have now."""
    b = bytearray(side)
    for i in range(struct.unpack_from("<I", b, 56)[0]):
        off, size = struct.unpack_from("<QQ", b, 72 + 24 * i)
        struct.pack_into("<I", b, 68 + 24 * i, zlib.crc32(b[off : off + size]))
    struct.pack_into("<I", b, 508, zlib.crc32(b[:508]))
    return bytes(b)


def test_a_server_gives_the_same_answers_as_the_disk():
    """catches: an answer from made-up data, or with a piece missing; a page or piece whose damage isn't noticed, or a right one that
    is called wrong; one more round trip for every level of an index, or for each file of a dataset without a sidecar; what a given up
    question left behind, in the next answer; a sidecar that the independent reader of docs/FORMAT.md refuses; numbers of zones that are
    in no table, or a round trip for each part of a table; zones that are gone when only the sidecar's pages are of no use (step 48); a
    window that cuts a time step answered from seconds that aren't there yet, or one more round trip for them each time (step 49); a value
    or a name from a block that isn't there yet, and one more round trip for each level of the time index when it is asked for a few points'
    times (step 50: 17 were needed at first)"""
    n = 150 if SANITIZED else 400
    with tempfile.TemporaryDirectory(prefix="gpstiles_remote_") as t:
        work = pathlib.Path(t)
        make_data(work)
        # Two million flights: more than one page for each level of the time index.
        csv = subprocess.run([BIN.parent / "demo-gen"], capture_output=True, check=True, timeout=600).stdout
        (work / "flights.csv").write_bytes(csv)
        run(BIN, "import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "-o", work / "flights.pts", work / "flights.csv")
        run(BIN, "build", "--time-step", "60", "--seconds", "-o", work / "flights.gpt2", work / "flights.pts")
        areas, few = make_zones(work)
        names = ("flights.gpt2", "days.gpsm", "exact.gpsm", "cargo.gpsm", "plain.gpt2")
        points = {"flights.gpt2": 2_000_000, "exact.gpsm": 90_000, "cargo.gpsm": 90_000}
        for name in names:
            run(BIN, "zones", work / name, areas)
        run(BIN, "zones", work / "days.gpsm", few)
        site, jobs = make_site(), []
        for name in names:
            for pages, entries in (("large", None), ("small", (3, 1, 64))):
                side = work / pages / f"{name}.gpri"
                side.parent.mkdir(exist_ok=True)
                make = site.sidecar
                if entries:
                    site.sidecar = lambda *a, **k: make(*a, **{**k, "entries": entries})
                data = site.Dataset(str(BIN), work / name)
                site.sidecar = make
                side.write_bytes(data.sidecar)
                for f in data.files:
                    if not (side.parent / f.name).exists():
                        os.link(f, side.parent / f.name)
                found = format_ref.decode_sidecar(data.sidecar)
                assert (found["files"], found["count"]) == ({"days.gpsm": 5, "exact.gpsm": 2, "cargo.gpsm": 2}.get(name, 1), points.get(name, 180_000)), found
                wanted = [(p.stem, format_ref.decode_zones(p.read_bytes())["zv"], n, p.stat().st_size) for p, n in ((areas, 60), (few, 2))]
                assert [tuple(z) for z in found["zones"]] == wanted[: 2 if name == "days.gpsm" else 1], (name, found["zones"])
                assert pages == "large" or found["pages"] > (200 if name == "flights.gpt2" else 15), found
                jobs += [(side.parent / name, mode) for mode in ((), ("--damage",), ("--steady",))]
            jobs += [(work / name, ("--plain", mode)) for mode in ("--damage", "--steady")]
            jobs += [(work / "small" / name, ("--start", mode)) for mode in ("--damage", "--steady")]
        # Datasets that are open side by side share the reader's memory of tiles, and its one page.
        jobs += [([work / "small" / "flights.gpt2", work / "large" / "days.gpsm", work / "small" / "days.gpsm"], mode) for mode in ((), ("--damage",))]
        with concurrent.futures.ThreadPoolExecutor(6) as pool:
            done = list(pool.map(lambda job: read(job[0], n, "--seed", 45, *job[1]), jobs))
        for (path, mode), (says, got) in zip(jobs, done):
            path = path[0].parent / "several" if isinstance(path, list) else path
            what = f"{path.parent.name} {path.name} {mode}: {says}"
            assert got["empty"] < n * 0.5 and got["refused"] < n * 0.5, what  # drawn by lot, up to 35 % of all are refused
            assert ("answers about zones" in got) == ("--plain" not in mode) and got.get("answers about zones", n) > n * 0.02, what  # drawn by lot, 5 to 30 % of all
            assert ("answers about values" in got) == (path.name == "cargo.gpsm") and got.get("answers about values", n) > n * (0.08 if SANITIZED else 0.12), what
            if "--damage" in mode:
                assert got["wrong pieces"] > n / 40, what
            if "--steady" in mode:  # all that a run asks for comes at once
                if len(mode) > 1:  # without the sidecar's pages: the headers of all files, their indexes, and a look into their time indexes with a rest
                    assert 0 < got["for opening"] <= (2 if path.name == "plain.gpt2" else 3), what
                else:  # a sidecar's start says all that is needed, but for the list of the values' columns
                    assert got["for opening"] == (path.name == "cargo.gpsm"), what
                if "--plain" not in mode:  # the headers of all tables, then their rows and names, then the blocks; without times there are none
                    assert got["waves for zones"] == (2 if path.name == "plain.gpt2" else 3) and got["waves for values"] <= 8, what
                if len(mode) == 1 and not SANITIZED:  # the average of a few questions says little; that of these 400 is 1.9 to 2.9, and 2.6 for exact.gpsm
                    assert got["waves"] < {"exact.gpsm": 2.75, "cargo.gpsm": 3.8}.get(path.name, 3.0), what
        # Before the second page of a level come more 1-bits than there are bits. (An example of the format for that would need two million points.)
        side = work / "small" / "flights.gpt2.gpri"
        b = bytearray(side.read_bytes())
        root = struct.unpack_from("<Q", b, 72 + 24)[0]
        others = sum(struct.unpack_from("<2I", b, root + 24 + 16 * k)[1] for k in (0, 1))  # pages of the other two tables
        struct.pack_into("<Q", b, root + 8 + 64 + 512 + 192 + 12 * (others + 1) + 4, 1 << 40)
        side.write_bytes(with_sums(b))
        says = run(READER, work / "small" / "flights.gpt2", ok=False)
        assert "doesn't open: invalid .gpt2 file" in says, says


REFUSED = {  # what the browser reader says of the golden sidecars that it doesn't open: their numbers
    "not a gpstiles sidecar": (1, 2), "the sidecar's header is damaged": (3,), "the sidecar is of a newer version": (4, 5, 6, 7, 102, 103),
    "the sidecar's sections make no sense": (8, 10, 11, 48, 49, 50, 86, 87, 88, 100, 101), "the sidecar's root is damaged": (12, 13, 31, 99),
    "the sidecar's zones make no sense": range(89, 99),
    "the sidecar's root makes no sense": (14, 15, 19, 20, 27, 34, 38, 39, 51, 52, 53, 55, 56, 57, 58, 59),
    "the sidecar belongs to another file": (16, 45, 83, 84), "it belongs to another version of the data": (17, 42, 54),
    "the sidecar's histograms don't have all points": (18, 25, 26, 32, 46, 60, 61, 62, 63),
    "invalid .gpt2 file": (29, 33, 43, 44, *range(64, 71), 79, 80, 81), "bounds mismatch vs manifest": (47,)}


def test_golden_sidecars():
    """catches: a sidecar that breaks a rule of docs/FORMAT.md section 7 and is opened all the same, or refused for something else; an
    answer from the wrong place in the file because of one; a valid one that the browser reader refuses, or one that is wrong in one place
    and spoils every answer; a failed question that changes the next answer; the data called wrong, which are right, so that the page
    fetches them again and doesn't go on without the sidecar"""
    cases = [c for c in json.loads((GOLDEN / "manifest.json").read_text())["cases"] if c["kind"] == "sidecar" and "parent" in c]
    assert len(cases) == 112 and {c.get("reader") for c in cases} == {None, "open", "use", "trusts", "repeats"}, len(cases)
    assert sum(c["parent"].endswith(".gpsm") for c in cases) == 7 and sum("tables" in c for c in cases) == 17
    n, reasons = 60 if SANITIZED else 200, {number: why for why, numbers in REFUSED.items() for number in numbers}
    for c in cases:
        number = int(c["name"].split("_")[1][1:]) if c["expect"] == "err" else 0
        with tempfile.TemporaryDirectory(prefix="gpstiles_remote_") as t:
            data = pathlib.Path(t) / f"x{pathlib.Path(c['parent']).suffix}"
            shutil.copyfile(GOLDEN / c["parent"], data)
            shutil.copyfile(GOLDEN / c["file"], f"{data}.gpri")
            for name, golden in c.get("names", {}).items():
                shutil.copyfile(GOLDEN / golden, pathlib.Path(t) / name)
            for name, golden in c.get("tables", {}).items():
                shutil.copyfile(GOLDEN / golden, f"{data}.{name}.gpzt")
            if c.get("reader") == "open":
                says = run(READER, "--lasting", data, ok=False)
                assert f"doesn't open: {'' if '.gpsm' in c['parent'] else reasons[number]}" in says and reasons[number] in says, (c["name"], says)
                continue
            asked = 0 if c.get("reader") == "repeats" else 200 if number in (30, 40) else n  # few questions meet what is wrong in these two
            says, got = read(data, asked, "--lasting")
            assert 0 < got["questions without"] < asked if c.get("reader") == "use" else got["questions without"] == 0, (c["name"], says)
            assert ("tables" in c) == (got.get("answers about zones", 0) > asked / 20), (c["name"], says)
            # 24: only the data's checksum shows it. 30, 40: two pages disagree, and as long as the reader knows one of them, it is the same.
            wrong, data = got["wrong pieces"], got["of them in the data"]
            assert data == wrong > 0 if number == 24 else 0 < data < wrong if number in (30, 40) else data == 0, (c["name"], says)
            if c.get("reader") == "use" and number != 24:  # its pages are wrong: the reader goes on with its start, and then every question has an answer
                data = pathlib.Path(t) / f"x{pathlib.Path(c['parent']).suffix}"
                says, got = read(data, n, "--start", "--lasting")
                assert got["questions without"] == got["wrong pieces"] == 0 and ("tables" in c) == (got.get("answers about zones", 0) > n / 20), (c["name"], says)


def test_sidecar_sizes():
    """catches: pages of 256 KB, and a sidecar of hundreds of MB, for a dataset of many files, because what is said about each of them
    already fills the part that the page reads at once; a root that is longer than that for one large file, because its pages stay small;
    a reader that takes a root of more than 4 MiB, or a page with so many chunks that its products don't fit into 64 bits"""
    with tempfile.TemporaryDirectory(prefix="gpstiles_remote_") as t:
        work = pathlib.Path(t)
        make_data(work)
        site, many = make_site(), 65  # the most files that a .gpsm has, with its rollup
        day = site.File(work / "day0.gpt2", (1, 2))
        small = len(site.sidecar([day], (1, 2), 1, 1))
        side = site.sidecar([day] * many, (1, 2), 1, 1, manifest=bytes(42888), histograms=bytes(3584))
        root_end = len(side) - struct.unpack_from("<Q", side, 64 + 72 + 16)[0]
        assert root_end > 96 << 10 and len(side) < many * small + 42888, (root_end, len(side), small)
        large = site.File(work / "plain.gpt2", (1, 2))
        blocks = 3_000_000  # 12 billion points
        large.keys, large.offs, large.crcs = bytes(8 * blocks), bytes(8 * blocks + 8), bytes(4 * blocks)
        side = site.sidecar([large], (1, 2), 1, 1)
        root_end = len(side) - struct.unpack_from("<Q", side, 64 + 72 + 16)[0]
        assert 40 << 10 < root_end <= 96 << 10 and 60_000_000 < len(side) < 61_000_000, (root_end, len(side))
        data, more = work / "day0.gpt2", 4 << 20
        side = bytearray(site.Dataset(str(BIN), data).sidecar)
        hist, page = (struct.unpack_from("<QQ", side, 72 + 24 * i) for i in (2, 3))
        side[page[0] : page[0]] = bytes(more)
        for off, value in ((72 + 48 + 8, hist[1] + more), (72 + 72, page[0] + more), (48, len(side))):
            struct.pack_into("<Q", side, off, value)
        make = site.sidecar
        site.sidecar = lambda *a, **k: make(*a, **{**k, "entries": (204, 128, 65600)})
        for wrong, why in ((with_sums(side), "the sidecar's sections make no sense"), (site.Dataset(str(BIN), data).sidecar, "invalid .gpt2 file")):
            pathlib.Path(f"{data}.gpri").write_bytes(wrong)
            says = run(READER, data, ok=False)
            assert f"doesn't open: {why}" in says, says


def test_a_sidecar_of_other_data():
    """catches: a sidecar that was left lying when its data was replaced, or that lies beside the wrong file, and is believed: it says
    where to look, and what isn't there is never asked for; zones that were made again and are shown under the names, and with the
    version, that the sidecar still has of the old ones (step 48)"""
    with tempfile.TemporaryDirectory(prefix="gpstiles_remote_") as t:
        work = pathlib.Path(t)
        make_data(work)
        site = make_site()

        def sidecar_of(path, to):
            (work / to).write_bytes(site.Dataset(str(BIN), path).sidecar)
            return work / to

        shutil.copyfile(work / "days.gpsm", work / "week.gpsm")
        old = sidecar_of(work / "days.gpsm", "old.gpri")
        read(work / "days.gpsm", 20, "--side", old)
        run(BIN, "manifest", "drop", work / "days.gpsm", "--slot", 3)  # a commit: the same files but one
        few = sidecar_of(GOLDEN / "gpt2_untimed_65pts.gpt2", "few.gpri")
        read(GOLDEN / "gpt2_untimed_65pts.gpt2", 20, "--side", few)
        none = sidecar_of(GOLDEN / "gpt2_empty.gpt2", "none.gpri")
        timed = sidecar_of(work / "day0.gpt2", "timed.gpri")
        for data, side in ((work / "days.gpsm", old), (work / "plain.gpt2", few), (work / "plain.gpt2", none), (work / "day1.gpt2", timed),
                           (work / "day0.gpt2", old), (work / "days.gpsm", timed)):
            says = run(READER, "--side", side, data, ok=False)
            assert "doesn't open: it belongs to another version of the data" in says, (data, side, says)
        areas, few = make_zones(work)
        (work / "new").mkdir()
        shutil.copyfile(few, work / "new" / areas.name)
        for data in (work / "plain.gpt2", work / "days.gpsm"):
            run(BIN, "zones", data, areas)
            side = sidecar_of(data, "zones.gpri")
            got = read(data, 200, "--side", side)[1]
            assert got["answers about zones"] > 10, got
            run(BIN, "zones", data, work / "new" / areas.name)  # another set of zones takes the name of the first
            says = run(READER, "--side", side, data, ok=False)
            assert "the dataset has other zones" in says and "was made from other zones than the data's sidecar says" in says, (data, says)


def test_site_folder():
    """catches: a folder that lacks a file, or lists data under an address that isn't there; another sidecar each time; half a folder
    or a sidecar for data that is damaged, or that changed while it was read; files left over, or of which nothing is said; somebody
    else's page written over; a sidecar that more people may read than its data; zones that the page offers and can't show, because a
    table is missing, wrong or of other zones than the next one (step 48)"""
    with tempfile.TemporaryDirectory(prefix="gpstiles_remote_") as t:
        work = pathlib.Path(t)
        make_data(work)
        areas, few = make_zones(work)
        run(BIN, "zones", work / "days.gpsm", areas)
        run(BIN, "zones", work / "days.gpsm", few)
        run(BIN, "zones", work / "plain.gpt2", few)
        tables = sorted(p.name for p in work.glob("days.s*.gpzt"))
        assert len(tables) == 8, tables
        (work / next(name for name in tables if name.startswith("days.s2.") and ".few." in name)).unlink()  # that set isn't whole any more
        (work / "plain.gpt2.UPPER.gpzt").write_text("not a name for zones")
        (work / "plain.gpt2.note.txt").write_text("not a table")
        page, out = work / "page", work / "site"
        (page / "leaflet").mkdir(parents=True)
        for name in ("index.html", "gpstiles.wasm", "site.json", "leaflet/leaflet.js"):
            (page / name).write_text(f"{name} of the page")
        umask = os.umask(0o077)
        for _ in range(2):  # the second time everything is there already
            says = run(sys.executable, "-I", "-B", SITE, out, work / "days.gpsm", work / "plain.gpt2", "--page", page, "--gpstiles", BIN)
        os.umask(umask)
        for p in (out, *out.rglob("*")):  # a web server has to be able to read it
            assert p.stat().st_mode & 0o777 == (0o755 if p.is_dir() else 0o644), (p, oct(p.stat().st_mode))
        files = sorted(p.relative_to(out).as_posix() for p in out.rglob("*") if p.is_file())
        segments = sorted(f"data/days/{e['filename']}" for m in [format_ref.decode_manifest((work / "days.gpsm").read_bytes())]
                          for e in [*m["entries"], m["rollup"]])
        segments += [f"data/days/{name}" for name in tables if ".areas." in name]
        assert files == sorted(["data/days/days.gpsm", "data/days/days.gpsm.gpri", "data/plain.gpt2", "data/plain.gpt2.gpri", "data/plain.gpt2.few.gpzt",
                                "gpstiles.wasm", "index.html", "leaflet/leaflet.js", "site.json", *segments]), files
        assert re.search(r"zones few are left out: 1 of 4 files have no table, like days\.s2\.[0-9a-f]{16}\.gpt2 ", says), says
        assert re.search(r"days\.gpsm: .* its sidecar [\d,]+, with zones: areas\n", says) and re.search(r"plain\.gpt2: .*, with zones: few\n", says), says
        assert json.loads((out / "site.json").read_text()) == {"datasets": [{"url": "data/days/days.gpsm"}, {"url": "data/plain.gpt2"}]}, says
        assert "earlier runs" not in says, says
        assert (out / "index.html").read_text() == "index.html of the page"
        for name in ("data/days/days.gpsm", "data/plain.gpt2", "data/plain.gpt2.few.gpzt", *segments):
            assert (out / name).read_bytes() == (work / pathlib.Path(name).name).read_bytes(), name
        path = os.environ["PATH"]
        os.environ["PATH"] = f"{BIN.parent}{os.pathsep}{path}"
        try:
            run(sys.executable, "-I", "-B", SITE, "--index-only", work / "days.gpsm", work / "plain.gpt2", "--gpstiles", BIN.name)
        finally:
            os.environ["PATH"] = path
        for name in ("data/days/days.gpsm.gpri", "data/plain.gpt2.gpri"):
            assert (out / name).read_bytes() == (work / pathlib.Path(name).name).read_bytes(), name
        for name in ("days/days.gpsm", "plain.gpt2"):
            says, got = read(out / "data" / name, 100)
            assert got["answers about zones"] > 5, says

        # New data: the folder keeps what an open page may still read, and says so. A name that isn't an address as it is.
        run(BIN, "manifest", "drop", work / "days.gpsm", "--slot", 0)
        odd = work / "50% of #1?.gpt2"
        shutil.copyfile(work / "plain.gpt2", odd)
        odd.chmod(0o600)
        (work / "link.gpt2").symlink_to(odd.name)
        says = run(sys.executable, "-I", "-B", SITE, out, work / "days.gpsm", odd, work / "link.gpt2", "--page", page, "--gpstiles", BIN)
        still = [f"data/days/{e['filename']}" for e in format_ref.decode_manifest((work / "days.gpsm").read_bytes())["entries"]]
        gone = {name for name in segments if not name.startswith(tuple(still))}
        left = says.split("earlier runs")[1].split("): ")[1].strip().split(", ")
        assert len(gone) == 3 and sorted(left) == sorted([*gone, "data/plain.gpt2", "data/plain.gpt2.gpri", "data/plain.gpt2.few.gpzt"]), says
        assert all((out / g).exists() for g in left), left
        assert re.search(r"only you may read .*50% of #1\?\.gpt2", says), says
        assert (out / "data/50% of #1?.gpt2.gpri").stat().st_mode & 0o777 == 0o600, "it says a lot about the data"
        assert (out / "data/link.gpt2").samefile(odd) and not (out / "data/link.gpt2").is_symlink()
        listed = [d["url"] for d in json.loads((out / "site.json").read_text())["datasets"]]
        assert listed == ["data/days/days.gpsm", "data/50%25%20of%20%231%3F.gpt2", "data/link.gpt2"], listed
        read(out / "data/50% of #1?.gpt2", 40)

        # It shows the folder on this computer, with parts of files.
        with subprocess.Popen([sys.executable, "-I", "-B", str(SITE), str(out), "--serve", "0"], stdout=subprocess.PIPE, text=True) as server:
            try:
                c = http.client.HTTPConnection("127.0.0.1", int(re.search(r":(\d+)/", server.stdout.readline())[1]), timeout=60)
                whole = (out / "data/days/days.gpsm").read_bytes()
                for headers, status, want in (({}, 200, whole), ({"Range": "bytes=100-299"}, 206, whole[100:300]),
                                              ({"Range": f"bytes={len(whole) - 7}-999999"}, 206, whole[-7:]), ({"Range": f"bytes={len(whole)}-"}, 416, b"")):
                    c.request("GET", "/data/days/days.gpsm", headers=headers)
                    r = c.getresponse()
                    assert (r.status, r.read()) == (status, want), headers
                assert r.getheader("Content-Range") == f"bytes */{len(whole)}"
            finally:
                server.terminate()

        # Data that is replaced while its index is read, while its files are put into the folder, or while the next dataset is read:
        # nothing gets its name but what fits together. And a .gpsm, which names the others, comes after them.
        site = make_site()
        count, place, placed = site.histograms_of, site.place, []

        def replace(name):
            shutil.copyfile(work / "day1.gpt2", work / "new")
            os.replace(work / "new", work / name)

        def counted(program, path):
            if path.name == "day0.gpt2":
                replace("day0.gpt2")
            return count(program, path)

        def put(source, target):
            placed.append(source.name)
            place(source, target)
            if source.name == "day2.gpt2":
                replace("day2.gpt2")

        def read_next(program, path):
            replace("day3.gpt2")
            return count(program, path)

        args = ["--gpstiles", str(BIN)]
        index_only = ["--index-only", str(work / "day3.gpt2"), str(work / "link.gpt2")]
        for what, how, command, old in (("histograms_of", counted, ["--index-only", str(work / "day0.gpt2")], work / "day0.gpt2.gpri"),
                                        ("place", put, [str(work / "half"), str(work / "day2.gpt2"), "--page", str(page)], work / "half/data/day2.gpt2.gpri"),
                                        ("histograms_of", lambda *a: read_next(*a) if a[1].name == "link.gpt2" else count(*a), index_only, work / "day3.gpt2.gpri")):
            kept = getattr(site, what)
            setattr(site, what, how)
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    site.main(command + args)
                raise AssertionError(f"a sidecar of two files: {command}")
            except site.SiteError as err:
                assert "changed meanwhile" in str(err) and not old.exists() and not list(old.parent.glob(f".{old.name}*")), (command, err)
            setattr(site, what, kept)
        assert not (work / "half/site.json").exists()
        placed.clear()
        site.place = put
        with contextlib.redirect_stdout(io.StringIO()):
            site.main([str(work / "order"), str(work / "days.gpsm"), "--page", str(page), *args])
        site.place = place
        assert placed[-1] == "days.gpsm" and len(placed) == 7, placed

        # What it refuses, and what it leaves behind then: nothing.
        bad = work / "bad"
        bad.mkdir()
        data = bytearray((work / "plain.gpt2").read_bytes())
        data[5000] ^= 1
        (bad / "damaged.gpt2").write_bytes(data)
        run(BIN, "build", "--format", "v1", "-o", bad / "older.gpt", work / "day.pts")
        (bad / "PLAIN.gpt2").write_bytes((work / "plain.gpt2").read_bytes())
        shutil.copyfile(bad / "older.gpt", bad / "older.gpt2")
        shutil.copyfile(work / "days.gpsm", bad / "Bad name.gpsm")
        for e in [f for f in work.glob("days.*.gpt2")]:
            os.link(e, bad / e.name)
        (bad / "short.gpsm").write_bytes(b"GPSMAN1\0" + bytes(9))
        for how in ("another", "damaged", "two_versions", "sixty_five"):  # tables that don't fit, beside data that are right
            (bad / how).mkdir()
            run(BIN, "manifest", "add", bad / how / "both.gpsm", *(next(work.glob(f"days.s{slot}.*.gpt2")) for slot in (1, 2)))
            run(BIN, "zones", bad / how / "both.gpsm", few)
            first, second = sorted((bad / how).glob("both.s*.few.gpzt"))
            if how == "another":  # of the other segment
                shutil.copyfile(first, second)
            elif how == "damaged":
                table = bytearray(second.read_bytes())
                table[600] ^= 1
                second.write_bytes(table)
            elif how == "two_versions":  # each table is right, but they have different zones
                shutil.copyfile(areas, bad / how / "few.gpzone")
                run(BIN, "zones", bad / how / second.name.removesuffix(".few.gpzt"), bad / how / "few.gpzone")
            else:
                for k in range(65):
                    for table in (first, second):
                        os.link(table, table.with_name(table.name.replace(".few.", f".z{k}.")))
        noise = random.Random(5).randbytes(5000)
        (bad / "noise.gpsm").write_bytes(b"GPSMAN1\0" + noise[8:24] + struct.pack("<I", 1) + noise[28:])
        before = sorted(p.name for p in bad.iterdir())
        for args, why in (([bad / "damaged.gpt2"], "CRC-32"), ([bad / "older.gpt"], "a .gpt2 or .gpsm file is needed"),
                          ([bad / "older.gpt2"], "older format"), ([bad / "none.gpt2"], "none.gpt2"),
                          ([work / "plain.gpt2", bad / "damaged.gpt2"], "CRC-32"), ([work / "plain.gpt2", bad / "PLAIN.gpt2"], "same name"), ([], "no data"),
                          ([bad / "Bad name.gpsm"], "Bad name.gpsm"), *(([bad / f"{n}.gpsm"], "not a .gpsm file") for n in ("short", "noise")),
                          ([bad / "another/both.gpsm"], "was made from other data"), ([bad / "damaged/both.gpsm"], "gpzt"),
                          ([bad / "two_versions/both.gpsm"], "the other files' tables of this name are of other zones"),
                          ([bad / "sixty_five/both.gpsm"], "has more than 64 sets of zones")):
            for how in (["--index-only"], [work / "refused", "--page", page]):
                if why == "same name" and how == ["--index-only"]:
                    continue  # it matters only in a page
                says = run(sys.executable, "-I", "-B", SITE, *how, *args, "--gpstiles", BIN, ok=False)
                assert why in says and "Traceback" not in says, (args, says)
            assert not (work / "refused").exists(), args
        says = run(sys.executable, "-I", "-B", SITE, work / "refused", work / "plain.gpt2", "--page", bad, "--gpstiles", BIN, ok=False)
        assert "make wasm" in says and not (work / "refused").exists(), says
        assert sorted(p.name for p in bad.iterdir()) == before, list(bad.iterdir())
        (work / "theirs").mkdir()
        (work / "theirs/index.html").write_text("somebody's page")
        says = run(sys.executable, "-I", "-B", SITE, work / "theirs", work / "plain.gpt2", "--page", page, "--gpstiles", BIN, ok=False)
        assert "index.html" in says and [p.read_text() for p in (work / "theirs").rglob("*")] == ["somebody's page"], says

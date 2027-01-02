"""Files that have their points once more in the order of their times (step 47, docs/FORMAT.md 4.8): `build --by-time`, `merge --by-time`,
and every way in that reads such a file."""
import bisect
import contextlib
import io
import json
import math
import os
import pathlib
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest.mock

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tests" / "e2e"), str(ROOT / "tools")]
import format_ref  # noqa: E402  (the independent reader of docs/FORMAT.md)
import test_poly as http  # noqa: E402  (its server helpers)

BIN = os.environ.get("GPSTILES_BIN", str(ROOT / "build" / "gpstiles"))
START, DAY = 1_700_000_000, 86400
TOWN = "13.30,52.45,13.50,52.60"


def run(*args):
    return subprocess.run([BIN, *map(str, args)], capture_output=True, text=True, timeout=120)


def done(*args):
    result = run(*args)
    assert result.returncode == 0, (args, result.stderr)
    return result.stdout


def refused(code, *args):
    result = run(*args)
    assert result.returncode == code and result.stdout == "" and result.stderr.count("\n") == 1, (args, result)
    return result.stderr


def some_points(rng, n, first_day=0, days=3):
    """(lon, lat, time): nine of ten in one town, a tenth of these at one place; the others anywhere. The first is the first in time."""
    out = [(13.4, 52.5, START + first_day * DAY)]
    while len(out) < n:
        lon, lat = (13.4, 52.52) if rng.random() < 0.1 else (rng.uniform(13.3, 13.5), rng.uniform(52.45, 52.6))
        if rng.random() < 0.1:
            lon, lat = rng.uniform(-180, 180), rng.uniform(-80, 80)
        out.append((lon, lat, START + first_day * DAY + rng.randrange(days * DAY)))
    return out


def pts_file(work, name, rows, timed=True):
    raw = work / f"{name}.bin"
    raw.write_bytes(b"".join(struct.pack("<ddq", *row) if timed else struct.pack("<dd", *row[:2]) for row in rows))
    done("import", "--raw", "24" if timed else "16", "--strict", "-o", work / f"{name}.pts", raw)
    return work / f"{name}.pts"


def records(pts):
    """(x, y, time) of each point, as whole numbers, straight from the .pts file."""
    return [(*format_ref.split_xy(code), ts) for code, ts in struct.iter_unpack("<Qq", pts.read_bytes()[36:])]


def boxes(rng, points, n):
    """(W,S,E,N as text, x0, x1, y0, y1) of boxes in the town. No point is so near to an edge that rounding the edge could matter."""
    xs, ys = sorted(x for x, _, _ in points), sorted(y for _, y, _ in points)

    def edge(low, high, values):
        while True:
            at = rng.randrange(low, high)
            near = bisect.bisect_left(values, at - 3)
            if near == len(values) or values[near] > at + 3:
                return at

    west, east = (int((lon + 180) / 360 * 2**32) for lon in (13.28, 13.52))
    north, south = (int((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) * 2**31) for lat in (52.62, 52.43))
    for _ in range(n):
        x0, x1 = sorted((edge(west, east, xs), edge(west, east, xs)))
        y0, y1 = sorted((edge(north, south, ys), edge(north, south, ys)))
        lon = [x / 2**32 * 360 - 180 for x in (x0, x1)]
        lat = [math.degrees(math.atan(math.sinh(math.pi * (1 - y / 2**31)))) for y in (y1, y0)]
        yield f"{lon[0]:.9f},{lat[0]:.9f},{lon[1]:.9f},{lat[1]:.9f}", x0, x1, y0, y1


def section(file):
    """Where the points by time are in a file: (offset, size), or None."""
    head = file.read_bytes()[:512]
    if not struct.unpack_from("<I", head, 20)[0] & 8:
        return None
    assert head[408:412] == b"TORD" and head[432:504] == bytes(72)
    return struct.unpack_from("<QQ", head, 416)


def window(rng, minutes_in_all=3 * 1440):
    minutes = rng.choice([1, 2, 10, 60, 60, 600, 1440, minutes_in_all])
    first = rng.randrange(minutes_in_all - minutes + 1)
    return START + first * 60, START + (first + minutes) * 60 - 1


def test_both_orders_give_the_same_answers():
    """catches: points that are missing, doubled or in another minute in the second order, a wrong corner of a box, a tile that depends on
    the order it was read from, a choice that never takes the points by time, or always"""
    rng = random.Random(47)
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        pts = pts_file(work, "all", some_points(rng, 60000))
        done("build", "--time-step", 60, "-o", work / "plain.gpt2", pts)
        done("build", "--time-step", 60, "--by-time", "-o", work / "twice.gpt2", pts)
        points = records(pts)
        # Boxes against a count in Python.
        ways = []
        for box, x0, x1, y0, y1 in boxes(rng, points, 60):
            t0, t1 = window(rng)
            want = sum(1 for x, y, ts in points if t0 <= ts <= t1 and x0 <= x <= x1 and y0 <= y <= y1)
            for file in ("plain", "twice"):
                told = done("count", work / f"{file}.gpt2", "--bbox", box, "--t0", t0, "--t1", t1, "--explain").splitlines()
                assert told[0] == f"points={want}", (file, box, t0, t1, told, want)
                ways.append((file, " by_time=1" in told[1]))
        assert ("plain", True) not in ways and 20 < ways.count(("twice", True)) < 55, ways.count(("twice", True))
        # An hour of the town from the points by time, three days of it from those by place.
        hour = done("count", work / "twice.gpt2", "--bbox", TOWN, "--t0", START + DAY, "--t1", START + DAY + 3599, "--explain")
        days = done("count", work / "twice.gpt2", "--bbox", TOWN, "--t0", START + 60, "--t1", START + 3 * DAY, "--explain")
        assert " by_time=1\n" in hour and "ranks=0 " in hour and "by_time" not in days, (hour, days)

        # Everything that the server answers.
        proc, port = http.start_server([work / "plain.gpt2", work / "twice.gpt2"])
        try:
            storage = {d["id"]: d["storage"] for d in json.loads(http.http_req(port, "/api/datasets")[2])["datasets"]}
            assert storage["twice"].pop("by_time_bytes") == section(work / "twice.gpt2")[1], storage
            assert storage["twice"].pop("bytes") > storage["plain"].pop("bytes") and storage["twice"] == storage["plain"], storage
            for _ in range(40):  # tiles against a count in Python
                x, y, _ = rng.choice(points)
                zoom, (t0, t1) = rng.randrange(0, 13), window(rng)
                x, y = x >> (32 - zoom), y >> (32 - zoom)
                want = sum(1 for px, py, ts in points if t0 <= ts <= t1 and px >> (32 - zoom) == x and py >> (32 - zoom) == y)
                for name in ("plain", "twice"):
                    code, headers, _ = http.http_req(port, f"/tiles/{name}/{zoom}/{x}/{y}.counts?t0={t0}&t1={t1}")
                    assert code == 200 and int(headers["X-Points"]) == want, (name, zoom, x, y, t0, t1, headers, want)
            asked = []
            for _ in range(60):
                (t0, t1), (t2, t3) = window(rng), window(rng)
                x, y, _ = rng.choice(points)
                zoom = rng.randrange(0, 15)
                tile, times = f"/tiles/ID/{zoom}/{x >> (32 - zoom)}/{y >> (32 - zoom)}", f"t0={t0}&t1={t1}"
                west, south = rng.uniform(13.25, 13.45), rng.uniform(52.4, 52.55)
                box = f"bbox={west:.5f},{south:.5f},{west + rng.uniform(0, .2):.5f},{south + rng.uniform(0, .15):.5f}"
                asked += [f"{tile}.png?{times}", f"{tile}.png?{times}&t0b={t2}&t1b={t3}", f"{tile}.counts?{times}",
                          f"/api/datasets/ID/count?{box}&{times}"]
                if len(asked) < 80:
                    asked += [f"/api/datasets/ID/hotspots?{box}&{times}&k=4", f"/api/datasets/ID/histogram?{box}&bins=64",
                              f"/api/datasets/ID/export.csv?{box}&{times}&limit=5000"]
            for path in asked:
                (code, one, first), (_, other, second) = (http.http_req(port, path.replace("ID", name)) for name in ("plain", "twice"))
                assert code == 200 and first.replace(b"plain", b"twice") == second and one.get("X-Points") == other.get("X-Points"), path
        finally:
            assert http.stop_server(proc) == ""


def test_the_option_and_what_it_refuses():
    """catches: a copy that is left out without a word, a file left behind by a refused command, info and verify that hide the copy, other
    bytes for less memory, a build without the option that isn't what it was, an independent reader that says "ok" to what it hasn't read"""
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        rows = some_points(random.Random(48), 70000)  # 1.1 MB: with --mem 1M they are sorted in two pieces, which are then merged
        pts, untimed = pts_file(work, "timed", rows), pts_file(work, "untimed", rows, timed=False)
        told = refused(2, "build", "--by-time", "--format", "v1", "-o", work / "no.gpt", pts)
        assert "--by-time requires v2 .gpt2 format" in told, told
        assert "--by-time / --seconds / --tracks requires timed .pts input" in (told := run("build", "--by-time", "-o", work / "no.gpt2", untimed).stderr), told
        assert not list(work.glob("no.*")), list(work.iterdir())

        for name, options, pieces in (("twice", (), 1), ("little", ("--mem", "1M"), 2)):
            told = done("build", "--time-step", 600, "--by-time", *options, "-o", work / f"{name}.gpt2", pts)
            assert told.endswith(f" runs={pieces}\n"), told
        done("build", "--time-step", 600, "-o", work / "once.gpt2", pts)
        twice = (work / "twice.gpt2").read_bytes()
        assert twice == (work / "little.gpt2").read_bytes(), "other bytes with less memory"
        off, size = section(work / "twice.gpt2")
        assert f"\nby_time_bytes={size}\n" in done("info", work / "twice.gpt2")
        assert re.search(r" by_time_superblocks=\d+ fp=", done("verify", work / "twice.gpt2"))
        assert "by_time" not in done("info", work / "once.gpt2") + done("verify", work / "once.gpt2")
        # Without the copy it is the other file: everything before it, and the time index behind it.
        once = (work / "once.gpt2").read_bytes()
        index = struct.unpack_from("<Q", once, 344)[0]
        assert once[512:index] == twice[512:off] and once[index:] == twice[(off + size + 63) & -64 :] and once[404:512] == bytes(108)
        assert format_ref.decode_gpt2(twice)["codes"] == format_ref.decode_gpt2(once)["codes"]  # it compares both orders, too
        for most, compared in (format_ref.TIMES_MOST, True), (69_999, False):  # but not for very many points, and then it says so
            with unittest.mock.patch.object(format_ref, "TIMES_MOST", most), contextlib.redirect_stdout(io.StringIO()) as said:
                assert format_ref.main(["format_ref.py", "verify", str(work / "twice.gpt2")]) == 0
            assert said.getvalue().startswith("ok format=gpt2 count=70000") and ("nor compared" not in said.getvalue()) == compared, said.getvalue()


def test_merge_adds_and_keeps_the_copy():
    """catches: a merge that drops the copy, or writes one that nobody asked for; a last second that isn't the points'; a manifest whose
    files have it in part and answer differently together; a copy that isn't asked without a cache; a copy in a rollup, which has no times"""
    rng = random.Random(49)
    with tempfile.TemporaryDirectory() as td:
        work, grid = pathlib.Path(td), f"{START}:60"
        days = [some_points(rng, 20000, first_day=day, days=1) for day in range(3)]
        for day, rows in enumerate(days):
            pts_file(work, f"day{day}", rows)
        done("build", "--grid", grid, "--by-time", "-o", work / "d0.gpt2", work / "day0.pts")
        done("build", "--grid", grid, "--by-time", "-o", work / "d1.gpt2", work / "day1.pts")
        done("build", "--grid", grid, "-o", work / "d2.gpt2", work / "day2.pts")
        for name, inputs, options, copy in (("both", (0, 1), (), True), ("one", (1, 2), (), False), ("asked", (1, 2), ("--by-time",), True)):
            done("merge", *options, "--grid", grid, "-o", work / f"{name}.gpt2", *(work / f"d{i}.gpt2" for i in inputs))
            done("build", "--grid", grid, *(("--by-time",) if copy else ()), "-o", work / f"{name}-built.gpt2", pts_file(work, name, days[inputs[0]] + days[inputs[1]]))
            assert (section(work / f"{name}.gpt2") is not None) == copy, name
            assert (work / f"{name}.gpt2").read_bytes() == (work / f"{name}-built.gpt2").read_bytes(), name  # the last second, too

        done("manifest", "add", work / "all.gpsm", *(work / f"d{i}.gpt2" for i in range(3)))
        points = records(pts_file(work, "whole", sum(days, [])))
        windows = [window(rng) for _ in range(30)]
        want = [sum(1 for _, _, ts in points if t0 <= ts <= t1) for t0, t1 in windows]

        def ask(manifest):
            told = [done("count", manifest, 0, 0, 0, "--t0", t0, "--t1", t1) for t0, t1 in windows]
            assert told == [f"points={n}\n" for n in want], told
            answers = []
            for mib in 64, 0:
                boxes = [done("count", manifest, "--bbox", TOWN, "--t0", t0, "--t1", t1, "--cache-mib", mib, "--explain").splitlines() for t0, t1 in windows]
                answers.append(([b[0] for b in boxes], sum("by_time=" in b[1] for b in boxes)))
            assert answers[0] == answers[1]  # without a cache, too, the faster order is asked
            return answers[0]

        assert refused(2, "merge", "--rollup", "--by-time", work / "all.gpsm").endswith("want one MANIFEST.gpsm, and no --compact, --grid, --by-time, --tracks or -o)\n")
        done("merge", "--rollup", work / "all.gpsm")
        rollup, = work.glob("all.rollup.*.gpt2")
        assert section(rollup) is None
        answers, by_time = ask(work / "all.gpsm")
        assert by_time > 5, by_time
        proc, port = http.start_server([work / "all.gpsm"])
        try:
            storage = json.loads(http.http_req(port, "/api/datasets/all")[2])["storage"]
            assert storage["by_time_bytes"] == sum(section(f)[1] for f in work.glob("all.s0.*.gpt2") if section(f)) > 0, storage
        finally:
            assert http.stop_server(proc) == ""
        def copies(manifest):
            return [section(work / s["filename"]) is not None for s in format_ref.decode_manifest(manifest.read_bytes())["entries"]]

        done("merge", "--compact", "--by-time", work / "all.gpsm")
        assert ask(work / "all.gpsm")[0] == answers and copies(work / "all.gpsm") == [True]
        done("verify", work / "all.gpsm")
        # Alone in their time slots there is nothing to join, but the option still counts; without it, what is there stays.
        far = pts_file(work, "far", some_points(rng, 9000, first_day=50, days=1))
        done("build", "--grid", grid, "-o", work / "far.gpt2", far)
        done("manifest", "add", work / "two.gpsm", work / "d2.gpt2", work / "far.gpt2")
        for options, want_copies in ((), [False] * 2), (("--by-time",), [True] * 2), ((), [True] * 2):
            done("merge", "--compact", *options, work / "two.gpsm")
            assert copies(work / "two.gpsm") == want_copies, options
            assert done("count", work / "two.gpsm", 0, 0, 0) == "points=29000\n"
        done("verify", work / "two.gpsm")


def test_a_damaged_copy_is_an_error_and_never_a_number():
    """catches: a number from damaged points, damage that spoils questions which don't need the damaged part, verify that misses it"""
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        pts = pts_file(work, "all", some_points(random.Random(50), 40000))
        good, bad = work / "good.gpt2", work / "bad.gpt2"
        done("build", "--time-step", 3600, "--by-time", "-o", good, pts)
        off, _ = section(good)
        data = bytearray(good.read_bytes())
        data[off + 700] ^= 4  # in the first hour's points
        bad.write_bytes(data)
        half = "13.30,52.45,13.41,52.60"
        first, later = ("--t0", START, "--t1", START + 3599), ("--t0", START + 7200, "--t1", START + 2 * 7200 - 1)
        assert " by_time=1\n" in done("count", good, "--bbox", half, *first, "--explain")
        assert "checksum mismatch" in refused(1, "count", bad, "--bbox", half, *first)
        for question in (later, ("--t0", START + 60, "--t1", START + 3 * DAY), ()):
            assert done("count", bad, "--bbox", half, *question) == done("count", good, "--bbox", half, *question), question
        told = refused(1, "verify", bad)
        assert "corrupt (time_order): superblock 0 by time" in told, told
        proc, port = http.start_server([good, bad])
        try:
            path = f"/api/datasets/ID/count?bbox={half}&t0={START}&t1="
            for last, codes in ((3 * DAY, (200, 200)), (3599, (200, 500)), (3 * DAY, (200, 500))):  # once damage is seen, nothing is told
                (one, _, right), (other, _, body) = (http.http_req(port, path.replace("ID", name) + str(START + last)) for name in ("good", "bad"))
                assert (one, other) == codes and (body == right.replace(b"good", b"bad") if other == 200 else body == b"500 corrupt dataset\n"), (last, right, body)
        finally:
            log = http.stop_server(proc)
        assert "dataset=bad" in log and "superblock CRC-32 mismatch" in log and "dataset=good" not in log, log


def test_a_section_from_a_later_version_is_left_alone():
    """catches: a file that can't be read because of something that nobody asked for, verify that calls it damaged or passes it, a merge or
    a manifest that takes in what it can't check"""
    golden = ROOT / "tests/golden/format"
    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        file = work / "later.gpt2"
        shutil.copy(golden / "gpt2_section_unknown_ok.gpt2", file)
        assert done("count", file, 0, 0, 0) == "points=4206\n"
        assert done("count", file, 0, 0, 0, "--t0", START, "--t1", START + 59) == "points=1\n"
        assert re.search(r"\nby_time_bytes=\d+\n", done("info", file))
        why = "can't be checked: it has a section NOTE, which this program doesn't know. The rest is right"
        assert refused(1, "verify", file).endswith(f"{why}\n")
        damaged = bytearray(file.read_bytes())
        damaged[700] ^= 1
        (work / "damaged.gpt2").write_bytes(damaged)
        assert "corrupt (superblock): " in (told := refused(1, "verify", work / "damaged.gpt2")), told
        (work / "damaged.gpt2").unlink()
        for command in (("merge", "-o", work / "out.gpt2", file, golden / "gpt2_by_time_ok.gpt2"), ("manifest", "add", work / "m.gpsm", file)):
            assert "has a section NOTE, which this program doesn't know" in (told := refused(1, *command)), told
        assert sorted(f.name for f in work.iterdir() if f.suffix != ".lock") == ["later.gpt2"], list(work.iterdir())

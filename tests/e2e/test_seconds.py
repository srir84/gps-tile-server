"""End-to-end tests of step 49: files that keep each point's second (gpstiles build --seconds). Windows may then begin and end at any second. The right
answers are counted here, from the rows that the files were made of."""

import calendar
import collections
import itertools
import json
import pathlib
import random
import struct
import sys
import tempfile
import time
from http.client import IncompleteRead

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tests" / "e2e"), str(ROOT / "tools")]
import format_ref  # noqa: E402
import test_poly as http  # noqa: E402  (its server helpers)
import test_zones  # noqa: E402  (its zones)

rules, run = http.poly_rules, test_zones.run
START, DAY = 1_700_000_040, 86_400


def rows_of(rng, n, begin=START, end=START + 3 * DAY, spots=12):
    """Points in a few places, over and over, near these, and all over the world: (longitude, latitude, second)."""
    places, rows = [(rng.uniform(-170, 170), rng.uniform(-78, 78)) for _ in range(spots)], []
    for i in range(n):
        lon, lat = rng.choice(places)
        if i % 3 == 1:
            lon, lat = lon + rng.gauss(0, 0.5), lat + rng.gauss(0, 0.5)
        if i % 3 == 2:
            lon, lat = rng.uniform(-179, 179), rng.uniform(-84, 84)
        rows.append((lon, lat, rng.randrange(begin, end)))
    return rows


def build(folder, name, rows, *options, ok=True):
    raw, pts, out = (folder / f"{name}.{end}" for end in ("bin", "pts", "gpt2"))
    raw.write_bytes(b"".join(struct.pack("<ddq", *r) for r in rows))
    run("import", "--raw", 24, "--strict", "-o", pts, raw)
    r = run("build", *options, "-o", out, pts, ok=ok)
    return out if ok else r


def known(rows, step=1, origin=0):
    """The rows as a file knows them: (x, y, time, longitude, latitude). Without their seconds a point has the time at which its step begins."""
    return [(rules.world_x_point(lon), rules.world_y(lat), t - (t - origin) % step, lon, lat) for lon, lat, t in rows]


class Served:
    """Files on a server, for a `with`."""

    def __init__(self, *files):
        self.files = files

    def __enter__(self):
        self.process, self.port = http.start_server(self.files)
        return self

    def __exit__(self, *_):
        http.stop_server(self.process)

    def get(self, path, status=200):
        code, headers, body = http.http_req(self.port, path)
        assert code == status, (path, code, body[:300])
        return headers, body

    def json(self, path):
        return json.loads(self.get(path)[1])

    def breaks_off(self, path):
        """The server finds damage: it says so, or, if it has already begun to send rows, its answer has no end."""
        try:
            return self.get(path, 500)[1] == b"500 corrupt dataset\n"
        except IncompleteRead:
            return True

    def times(self, name):
        return next(d for d in self.json("/api/datasets")["datasets"] if d["id"] == name)["time"]


def compare(server, name, points, rng, asks, windows=()):
    """Counts, rows and tiles of these windows, five questions for each, and of random ones, which begin and end at a point's second, just beside it, or somewhere in a time step."""
    def window():
        a = rng.choice(points)[2] + rng.randrange(-1, 2)
        b = rng.choice((a, a + rng.randrange(1, 4000), rng.choice(points)[2] + rng.randrange(-1, 2)))
        return min(a, b), max(a, b)

    for i in range(5 * len(windows) + asks):
        t0, t1 = windows[i // 5] if i < 5 * len(windows) else window()
        when, what = f"t0={t0}&t1={t1}", (name, i, t0, t1)
        if i % 5 == 4:  # a tile: every pixel's count, and the difference of two windows
            zoom, (x, y, *_), (u0, u1) = rng.randrange(6), rng.choice(points), window()
            here = [p for p in points if p[0] >> 32 - zoom == x >> 32 - zoom and p[1] >> 32 - zoom == y >> 32 - zoom]
            pixel, tile = 24 - zoom, f"/tiles/{name}/{zoom}/{x >> 32 - zoom}/{y >> 32 - zoom}"
            want = collections.Counter(rules.morton_code(p[0] >> pixel & 255, p[1] >> pixel & 255) for p in here if t0 <= p[2] <= t1)
            assert format_ref.decode_counts(server.get(f"{tile}.counts?{when}")[1])["nz_morton"] == want, what
            headers = {k.lower(): v for k, v in server.get(f"{tile}.png?{when}&t0b={u0}&t1b={u1}")[0].items()}
            both = [int(headers["x-points-" + k]) for k in "ab"]
            assert both == [sum(want.values()), sum(u0 <= p[2] <= u1 for p in here)], (what, u0, u1, both)
            continue
        if i % 5 < 3:
            (_, _, _, a, b), (_, _, _, c, d) = rng.choice(points), rng.choice(points)
            place = f"bbox={min(a, c) - 0.01:.6f},{min(b, d) - 0.01:.6f},{max(a, c) + 0.01:.6f},{max(b, d) + 0.01:.6f}"
            west, south, east, north = map(float, place[5:].split(","))
            x0, x1, y0, y1 = rules.world_x_point(west), rules.world_x_point(east), rules.world_y(north), rules.world_y(south)
            inside = [p for p in points if x0 <= p[0] <= x1 and y0 <= p[1] <= y1]
        else:
            *_, lon, lat = rng.choice(points)
            wide, tall = rng.choice((0.3, 4, 60)), rng.choice((0.3, 5))
            place = "poly=" + ",".join(f"{min(179.9, max(-179.9, lon + wide * a)):.6f},{min(85, max(-85, lat + tall * b)):.6f}" for a, b in ((-1, -0.9), (0.8, -1), (1, 0.7), (-0.6, 1)))
            shape, corners = rules.parse_poly(place[5:])
            if shape != "ok":
                continue
            inside = [p for p in points if rules.covers(corners, p[:2])]
        want = sorted((rules.morton_code(x, y), t, lon, lat) for x, y, t, lon, lat in inside if t0 <= t <= t1)
        assert server.json(f"/api/datasets/{name}/count?{place}&{when}")["count"] == len(want), (what, place, len(want))
        if i % 2 == 0:
            lines = [line.split(",") for line in server.get(f"/api/datasets/{name}/export.csv?{place}&{when}&include_time=1&limit=65536")[1].decode().splitlines()[1:]]
            assert [calendar.timegm(time.strptime(line[2], "%Y-%m-%dT%H:%M:%SZ")) for line in lines] == [t for _, t, *_ in want], (what, place)
            assert all(abs(float(a) - lon) < 2e-7 and abs(float(b) - lat) < 2e-7 for (a, b, _), (_, _, lon, lat) in zip(lines, want)), (what, place)


def test_windows_begin_and_end_at_any_second():
    """catches: a point beside a window's first or last second counted, listed or drawn, or one on it not; a file that keeps the seconds but answers by steps, with or without the points by time"""
    rng = random.Random(1)
    rows = rows_of(rng, 5000)
    first, last = min(t for *_, t in rows), max(t for *_, t in rows)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        files = {"steps": (), "exact": ("--seconds",), "both": ("--seconds", "--by-time"), "short": ("--seconds", "--time-step", 7)}
        paths = [build(td, name, rows, "--time-step", 1800, *options) for name, options in files.items()]
        with Served(*paths) as server:
            for name in files:
                points = known(rows, 1800, first) if name == "steps" else known(rows)
                compare(server, name, points, rng, 45)
                times = server.times(name)
                assert (times["min"], times["max"]) == (first, last if name != "steps" else first + (last - first) // 1800 * 1800), (name, times)
                assert times.get("grid") == (None if name == "steps" else first), (name, times)
            # The histogram has bars of whole steps: the same with and without the seconds.
            bars = [server.json(f"/api/datasets/{name}/histogram?bins=64&bbox=-120,-60,130,70") for name in ("steps", "exact", "both")]
            assert len({json.dumps({**b, "id": ""}) for b in bars}) == 1, bars
        for path in paths:
            exact = path.stem != "steps"
            said = dict(line.split("=", 1) for line in run("info", path).stdout.splitlines() if "=" in line)
            assert said["time_min"] == str(first) and ("seconds_bytes" in said) == exact, (path.name, said)
            assert not exact or said["time_max"] == str(last), said
            assert ("seconds=yes" in run("verify", path).stdout) == exact, path.name
            t0, t1 = first + 1000, last - 1000
            n = int(run("count", path, "--bbox", "-180,-85,180,85", "--t0", t0, "--t1", t1).stdout.split()[-1].split("=")[-1])
            points = known(rows) if exact else known(rows, 1800, first)
            assert n == sum(t0 <= p[2] <= t1 for p in points), (path.name, n)


def test_merged_files_keep_the_seconds():
    """catches: a merge that rounds, mixes up or forgets the points' seconds, puts points of one place in another order than build, or quietly makes a file by steps from parts of both kinds"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        for seed, (step, span) in enumerate(itertools.product((1, 2, 7, 60, 1800, 4096, 65536), (90, 40_000))):
            rng = random.Random(seed)
            rows = rows_of(rng, 1200, end=START + span, spots=3)
            parts = [[] for _ in range(3)]
            for r in rows:
                rng.choice(parts).append(r)
            if step in (2, 7) and span > 90:  # files without a grid, each with steps from its own first second on: the last point of all is in a later step than its file's last one begins
                parts = [[r for r in part if r[2] % step == k % 2 or r[2] > START + 9] + [(5.0, 5.0 + k, START + k)] for k, part in enumerate(parts)]
                parts = [[r for r in part if r[2] >= START + k] for k, part in enumerate(parts)]
                rows = [r for part in parts for r in part]
                assert len({min(t for *_, t in part) % step for part in parts}) > 1, "all files' steps begin at the same seconds"
            by_time, grid = ["--by-time"] * (seed % 2), ["--grid", f"0:{step}"] if step >= 60 else ["--time-step", step]
            files = [build(td, f"p{seed}{k}", part, *grid, "--seconds") for k, part in enumerate(parts)]
            merged, whole = td / "merged.gpt2", build(td, "all", rows, *grid, *by_time, "--seconds")
            run("merge", *(grid if step >= 60 else []), *by_time, "-o", merged, *files)
            assert merged.read_bytes() == whole.read_bytes(), (seed, step)
            assert "seconds=yes" in run("verify", merged).stdout, (seed, step)
            files[1] = build(td, f"p{seed}1", parts[1], *grid)
            if step == 1:  # a file with steps of one second knows them, too
                run("merge", *by_time, "-o", merged, *files)
                assert merged.read_bytes() == whole.read_bytes(), "one file made without --seconds"
            else:
                r = run("merge", *(grid if step >= 60 else []), "-o", td / "mixed.gpt2", *files, ok=False)
                assert r.returncode == 1 and "some inputs know their points' seconds and others only time steps" in r.stderr, (r.returncode, r.stderr)
                assert not (td / "mixed.gpt2").exists()


def test_a_merge_notices_that_the_first_or_last_second_is_not_true():
    """catches: a new file with good checksums that claims another first or last second, or step, than its points have, because the file it was made from does"""
    with tempfile.TemporaryDirectory() as td:
        # the last one: a file without seconds whose last step has no points
        for which in ("seconds_not_at_the_first", "seconds_not_at_the_last", "seconds_not_at_the_first_of_a_slot", "bad_wm_last_step"):
            wrong, out = ROOT / "tests" / "golden" / "format" / f"gpt2_{which}.gpt2", pathlib.Path(td) / "out.gpt2"
            r = run("merge", "-o", out, wrong, ok=False)
            assert r.returncode == 1 and "an input's points don't have the times that its header says" in r.stderr, (which, r.returncode, r.stderr)
            assert not list(pathlib.Path(td).iterdir()), which


def test_manifests_of_files_with_seconds():
    """catches: windows across two segments that lose or repeat a point at their border; a manifest that answers by seconds in one segment and by steps in the other; a compaction that loses the
    seconds; a rollup asked though the window ends within its last step; a segment dropped before its last second"""
    rng, step = random.Random(5), 1800
    with tempfile.TemporaryDirectory() as td:
        td, begin = pathlib.Path(td), START - START % step
        days = [rows_of(rng, 1500, begin + k * DAY, begin + (k + 1) * DAY) for k in range(3)]
        rows = [r for day in days for r in day]
        first, last = min(t for *_, t in rows), max(t for *_, t in rows)
        for k, day in enumerate(days):
            build(td, f"day{k}", day, "--grid", f"0:{step}", "--seconds", *["--by-time"] * (k % 2))
        build(td, "day1s", days[1], "--grid", f"0:{step}")
        run("manifest", "add", td / "exact.gpsm", *(td / f"day{k}.gpt2" for k in range(3)))
        run("manifest", "add", td / "mixed.gpsm", td / "day0.gpt2", td / "day1s.gpt2", td / "day2.gpt2")
        # From the second half of a segment's last step on, up to the first half of the next one's first step; and within each of the two.
        ends, begins = [max(t for *_, t in day) for day in days], [min(t for *_, t in day) for day in days]
        borders = [w for a, b in zip(ends, begins[1:]) for w in ((a - a % step + 1, b), (a, a), (a - a % step + 1, a - 1), (b, b), (b + 1, b - b % step + step - 2))]
        borders = [(t0, t1) for t0, t1 in borders if t0 <= t1]
        assert len(borders) >= 8 and all(a % step > 1 and b % step < step - 2 for a, b in zip(ends, begins[1:])), (ends, begins)
        for around in range(3):  # then with a rollup of all three, and then as one segment
            with Served(td / "exact.gpsm", td / "mixed.gpsm") as server:
                compare(server, "exact", known(rows), rng, 40, borders)
                for t0, t1 in ((first, last), (first, last - 1), (first + 1, last), (first, last - last % step), (first - first % step, last - last % step + step - 1)):
                    here = sum(t0 <= t <= t1 for *_, t in rows)
                    assert server.json(f"/api/datasets/exact/count?bbox=-180,-85,180,85&t0={t0}&t1={t1}")["count"] == here, (around, t0, t1)
                    assert sum(format_ref.decode_counts(server.get(f"/tiles/exact/0/0/0.counts?t0={t0}&t1={t1}")[1])["nz_morton"].values()) == here, (around, t0, t1)
                times = server.times("exact")
                assert (times["min"], times["max"], times["grid"]) == (first, last, begin), times
                if around == 0:
                    compare(server, "mixed", known(rows, step), rng, 40)
                    times = server.times("mixed")
                    assert (times["min"], times["max"]) == (first - first % step, last - last % step) and "grid" not in times, times
            run("verify", td / "exact.gpsm")
            if around == 0:
                run("merge", "--rollup", td / "exact.gpsm")
            if around == 1:
                run("merge", "--compact", td / "exact.gpsm")
                r = run("merge", "--compact", td / "mixed.gpsm", ok=False)
                assert r.returncode == 1 and "some inputs know their points' seconds" in r.stderr, r.stderr
                run("verify", td / "mixed.gpsm")  # it is still there
        ends = max(t for *_, t in days[0])
        run("manifest", "add", td / "drops.gpsm", *(td / f"day{k}.gpt2" for k in range(3)))
        for before, left in ((ends - ends % step + 1, 4500), (ends, 4500), (ends + 1, 3000)):  # a segment is dropped when all of its points are earlier
            run("manifest", "drop", td / "drops.gpsm", "--before", before, ok=left != 4500)
            assert f"points={left}" in run("verify", td / "drops.gpsm").stdout, (before, left)


def test_zones_count_whole_steps():
    """catches: numbers of zones for another window than the one asked for: a table has whole time steps, and data with seconds let one ask for a part of a step"""
    step, rng = 1800, random.Random(9)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        rows = [(rng.uniform(0, 3), rng.uniform(0, 1), rng.randrange(START, START + DAY)) for _ in range(900)]
        first, last = min(t for *_, t in rows), max(t for *_, t in rows)
        squares = [test_zones.feature([[[(k, -1), (k + 1, -1), (k + 1, 2), (k, 2)]]], id=str(k), name=f"zone {k}") for k in range(3)]
        areas, _ = test_zones.zones_file(td, "areas", squares, "--id", "id", "--name", "name")
        data = build(td, "points", rows, "--grid", f"0:{step}", "--seconds")
        run("zones", data, areas)
        begin = first - first % step
        words = "zones are counted by the data's time steps: begin with the first second of one, and end with the last"
        with Served(data) as server:
            def zonal(t0, t1, every=0, status=200):
                return server.get(f"/api/datasets/points/zonal?zones=areas&t0={t0}&t1={t1}" + (f"&every={every}" if every else ""), status)[1].decode()

            # Whole steps; and where nothing is cut off, before the first point and behind the last one, any second will do.
            assert first - begin > 9, "the first point lies at its step's begin"
            for t0, t1 in ((begin + 4 * step, begin + 9 * step - 1), (first, last), (first - 7, begin + 3 * step - 1), (begin + 5 * step, last + 11), (0, 2 ** 40),
                           (first - 9, first - 1), (0, first - 1), (begin, begin)):
                doc = json.loads(zonal(t0, t1))
                inside = [r for r in rows if t0 <= r[2] <= t1]
                assert sum(doc["points"]) == len(inside), (t0, t1)
                assert [sum(z["points"]) for z in doc["counts"]] == [sum(k <= r[0] <= k + 1 for r in inside) for k in range(3)], (t0, t1)
            doc = json.loads(zonal(begin, begin + 12 * step - 1, 3 * step))
            assert doc["points"] == [sum(begin + 3 * k * step <= r[2] < begin + 3 * (k + 1) * step for r in rows) for k in range(4)]
            for t0, t1, every in ((begin + 4 * step + 1, begin + 9 * step - 1, 0), (begin + 4 * step, begin + 9 * step, 0), (begin + 4 * step, begin + 9 * step - 2, 0),
                                  (first - 7, begin + 9 * step - 1, step)):
                assert zonal(t0, t1, every, 422) == f"422 {words}\n", (t0, t1, every)
                r = run("zones", data, "areas", "--t0", t0, "--t1", t1, *(["--every", every] if every else []), ok=False)
                assert r.returncode == 1 and words in r.stderr, r.stderr

        # The same of two files that begin and end anywhere: bins of one, three and a hundred steps, from before the first point to behind the last one.
        half = begin + 20 * step
        parts = [build(td, f"part{k}", part, "--grid", f"0:{step}", "--seconds") for k, part in enumerate(([r for r in rows if r[2] < half], [r for r in rows if r[2] >= half]))]
        run("manifest", "add", td / "parts.gpsm", *parts)
        run("zones", td / "parts.gpsm", areas)
        with Served(td / "parts.gpsm") as server:
            for steps in (1, 3, 100):
                for t0, t1 in ((begin, last), (begin - 7 * step, last + 5 * step + 3), (begin + 18 * step, begin + 24 * step - 1), (begin + 20 * step, half + 6 * step - 1)):
                    doc = json.loads(server.get(f"/api/datasets/parts/zonal?zones=areas&t0={t0}&t1={t1}&every={steps * step}")[1])
                    assert doc["start"] == t0 and doc["every"] == steps * step, doc
                    bins = [[r for r in rows if t0 <= r[2] <= t1 and (r[2] - t0) // (steps * step) == k] for k in range(doc["bins"])]
                    assert sum(map(len, bins)) == sum(t0 <= r[2] <= t1 for r in rows), (steps, t0, t1)
                    assert doc["points"] == [len(b) for b in bins], (steps, t0, t1)
                    assert [z["points"] for z in doc["counts"]] == [[sum(k <= r[0] <= k + 1 for r in b) for b in bins] for k in range(3)], (steps, t0, t1)


def test_damaged_seconds_give_no_answer():
    """catches: a wrong number, or no error, when the part of the file with the seconds is damaged; and questions refused that don't need it"""
    rng = random.Random(11)
    rows = rows_of(rng, 3000)
    first = min(t for *_, t in rows)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        path = build(td, "points", rows, "--time-step", 1800, "--seconds")
        good = path.read_bytes()
        name, _, at, size = struct.unpack_from("<4sIQQ", good, 408)
        assert name == b"SECS" and size == 2 * 4096, (name, size)
        for k in range(24):
            spot = at + rng.randrange(size) if k else at + 4092
            path.write_bytes(good[:spot] + bytes([good[spot] ^ 1 << rng.randrange(8)]) + good[spot + 1:])
            r = run("verify", path, ok=False)
            assert r.returncode == 1 and "seconds" in r.stderr, (spot, r.stderr)
        t0, t1 = first + 5 * 1800, first + 50 * 1800 - 1  # whole steps
        here = [r for r in rows if t0 <= r[2] <= t1]
        shape = "poly=-80,-70,85,-75,88,70,-85,75"
        inside = [r for r in here if rules.covers(rules.parse_poly(shape[5:])[1], (rules.world_x_point(r[0]), rules.world_y(r[1])))]
        assert 100 < len(inside) < len(here)
        ask, world = "/api/datasets/points", "bbox=-180,-85,180,85"
        when = f"t0={t0}&t1={t1}"
        for options in ((), ("--by-time",)):
            path = build(td, "points", rows, "--time-step", 1800, "--seconds", *options)
            good = path.read_bytes()
            at = next(off for name, _, off, _ in (struct.unpack_from("<4sIQQ", good, 408 + 24 * k) for k in range(2)) if name == b"SECS")
            for chunks in ((0, 1), (0,), (1,)):
                bad = bytearray(good)
                for chunk in chunks:
                    bad[at + 4096 * chunk + 20] ^= 4
                path.write_bytes(bad)
                with Served(path) as server:  # a window of whole steps: nobody looks at a second
                    for place, those in ((world, here), (shape, inside)):
                        assert server.json(f"{ask}/count?{place}&{when}")["count"] == len(those), place
                        assert len(server.get(f"{ask}/export.csv?{place}&{when}&limit=10000")[1].splitlines()) == 1 + len(those), place
                    assert sum(format_ref.decode_counts(server.get(f"/tiles/points/0/0/0.counts?{when}")[1])["nz_morton"].values()) == len(here)
                    server.get(f"/tiles/points/0/0/0.png?{when}&t0b={t1 + 1}&t1b={t1 + 1800}")
                    assert server.breaks_off(f"{ask}/export.csv?{world}&include_time=1&limit=65536"), chunks  # every point's second
                cut = (f"{ask}/count?{world}&t0={t0 + 1}&t1={t1}", f"{ask}/export.csv?{world}&{when}&include_time=1", f"/tiles/points/0/0/0.counts?t0={t0}&t1={t1 - 1}")
                for question in cut if len(chunks) == 2 else ():
                    with Served(path) as server:
                        assert server.breaks_off(question), question


def test_a_few_seconds_of_a_long_step_can_be_listed():
    """catches: an export of a moment refused as too much to look at, because its long time step has hundreds of thousands of other points"""
    rng, step, n = random.Random(17), 65_536, 300_000  # more than an export may look at (262,144)
    begin = START - START % step
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        rows = [(rng.uniform(10, 10.3), rng.uniform(50, 50.2), begin + rng.randrange(1000, step - 1000)) for _ in range(n)]
        t0, t1 = begin + 30_000, begin + 30_001
        want = collections.Counter((rules.world_x_point(lon), rules.world_y(lat), t) for lon, lat, t in rows if t0 <= t <= t1)
        assert 3 <= want.total() <= 40
        one = build(td, "one", rows, "--grid", f"0:{step}", "--seconds")
        half = build(td, "half", rows[::2], "--grid", f"0:{step}", "--seconds"), build(td, "later", [(a, b, t + step) for a, b, t in rows[1::2]], "--grid", f"0:{step}", "--seconds")
        run("manifest", "add", td / "many.gpsm", *half)
        with Served(one, td / "many.gpsm") as server:
            for name, points in (("one", rows), ("many", rows[::2])):
                here = sorted((rules.morton_code(rules.world_x_point(lon), rules.world_y(lat)), t) for lon, lat, t in points if t0 <= t <= t1)
                for place in ("bbox=9,49,11,51", "bbox=10,50,10.3,50.2", "poly=9,49,11,49,11.1,51,8.9,51", "poly=9.9,49.9,10.4,49.9,10.4,50.3,9.9,50.3"):
                    for limit in (1, 65536):
                        body = server.get(f"/api/datasets/{name}/export.csv?{place}&t0={t0}&t1={t1}&include_time=1&limit={limit}")[1].decode()
                        times = [calendar.timegm(time.strptime(line.split(",")[2], "%Y-%m-%dT%H:%M:%SZ")) for line in body.splitlines()[1:]]
                        assert times == [t for _, t in here][:limit], (name, place, limit)


def test_build_refuses_seconds_that_it_cannot_keep():
    """catches: a file that was to keep the seconds made without them, or a step so long that its seconds don't fit"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        rows = [(1.0, 2.0, START), (3.0, 4.0, START + 200_000)]
        r = build(td, "long", rows, "--time-step", 65_537, "--seconds", ok=False)
        assert r.returncode == 2 and r.stderr == "gpstiles build: --seconds wants a time step of at most 65536 s\n", (r.returncode, r.stderr)
        assert not (td / "long.gpt2").exists()
        r = run("build", "--format", "v1", "--seconds", "-o", td / "old.gpt", td / "long.pts", ok=False)
        assert r.returncode == 2 and "--seconds requires v2 .gpt2 format" in r.stderr, (r.returncode, r.stderr)
        raw = td / "plain.bin"
        raw.write_bytes(struct.pack("<dd", 1.0, 2.0))
        run("import", "--raw", 16, "-o", td / "plain.pts", raw)
        r = run("build", "--seconds", "-o", td / "plain.gpt2", td / "plain.pts", ok=False)
        assert r.returncode != 0 and "requires timed .pts input" in r.stderr and not (td / "plain.gpt2").exists(), (r.returncode, r.stderr)
        # Before any work: neither input is there.
        r = run("build", "--seconds", "--grid", "0:65537", "-o", td / "none.gpt2", td / "none.pts", ok=False)
        assert r.returncode == 2 and "at most 65536 s" in r.stderr, (r.returncode, r.stderr)


def test_seconds_of_more_than_a_century():
    """catches: data of 90 to 136 years refused with --seconds, though a time step of 65,536 seconds is enough for them; longer ones made without a word"""
    year = 31_556_952
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        for years, step in ((89, 43_200), (91, 65_536), (136, 65_536), (137, None)):
            rows = [(1 + k / 10, 1 + k / 20, -2_208_988_800 + k * years * year // 1000) for k in range(1001)]  # since 1900
            if step is None:
                r = build(td, "long", rows, "--seconds", ok=False)
                assert r.returncode == 2 and "--seconds wants a time step of at most 65536 s" in r.stderr and not (td / "long.gpt2").exists(), r.stderr
                continue
            path = build(td, f"y{years}", rows, "--seconds")
            said = dict(line.split("=", 1) for line in run("info", path).stdout.splitlines() if "=" in line)
            assert (int(said["time_min"]), int(said["time_max"]), int(said["time_step"])) == (rows[0][2], rows[-1][2], step), (years, said)
            run("verify", path)
            for t0, t1 in ((-(2 ** 63), 2 ** 63 - 1), (-(2 ** 63), rows[500][2] - 1), (rows[500][2], 2 ** 63 - 1), (rows[3][2] + 1, rows[900][2])):
                n = int(run("count", path, "--bbox", "0,0,102,52", "--t0", t0, "--t1", t1).stdout.split()[-1].split("=")[-1])
                assert n == sum(t0 <= t <= t1 for *_, t in rows), (years, t0, t1)


def test_the_page_shows_data_with_seconds():
    """catches: a timeline with a step too many or too few when the first and the last point lie in the middle of one; a window without the points after its last step's first second; zones that can't be counted because the page asks for a part of a step"""
    import test_zones_page as page
    if not page.browser.available():
        return "SKIPPED: no Google Chrome"
    rng, step, steps = random.Random(13), 1800, 40
    begin = START - START % step
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        rows = [(rng.uniform(10, 10.3), rng.uniform(50, 50.2), rng.randrange(begin + 1000, begin + steps * step - 100)) for _ in range(900)]
        rows[:2] = [(10.06, 50.1, begin + 1000), (10.21, 50.1, begin + steps * step - 100)]  # from the middle of a step to nearly the end of one
        squares = [test_zones.feature([[[(10 + k / 10, 49.9), (10.1 + k / 10, 49.9), (10.1 + k / 10, 50.3), (10 + k / 10, 50.3)]]], id=str(k), name=f"zone {k}") for k in range(3)]
        areas, _ = test_zones.zones_file(td, "areas", squares, "--id", "id", "--name", "name")
        data = build(td, "points", rows, "--grid", f"0:{step}", "--seconds")
        run("zones", data, areas)
        with Served(data) as server, page.browser.Browser(1000, 700) as chrome:
            chrome.open(f"http://127.0.0.1:{server.port}/#points/11/50.1/10.15?zones=areas")
            chrome.wait(page.SETTLED)
            chrome.wait("document.getElementById('in-view').textContent === '900'")
            assert chrome.js("[document.getElementById('time-to').max, state.time.maxBucket]") == [str(steps - 1), steps - 1]
            for first, last in ((0, 5), (7, 7), (30, steps - 1)):
                page.painting.time_window(chrome, first, last)
                chrome.wait(page.SETTLED)
                t0, t1 = begin + first * step, begin + (last + 1) * step - 1
                inside = [r for r in rows if t0 <= r[2] <= t1]
                assert len(inside) > len([r for r in inside if r[2] <= t1 - step + 1]), "a window that shows nothing"
                chrome.wait(f"document.getElementById('in-view').textContent === '{len(inside)}'")
                said = chrome.js("['time-from-label', 'time-to-label'].map((id) => document.getElementById(id).textContent)")
                assert said == [time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(t)) for t in (t0, t1)], said
                chrome.wait(f"location.hash.includes('t0={t0}&t1={t1}')")
                table = server.get(chrome.js("document.getElementById('zones-csv').getAttribute('href')"))[1].decode().splitlines()[1:]
                assert [int(line.rsplit(",", 1)[1]) for line in table] == [sum(int((r[0] - 10) * 10) == k for r in inside) for k in range(3)], table
            assert not chrome.problems(), chrome.problems()


STEP, STEPS, BEGIN = 1800, 40, START - START % 1800  # the data of the page's tests with links: 40 steps of half an hour


def whole(first, last):
    return BEGIN + first * STEP, BEGIN + (last + 1) * STEP - 1


class Links:
    """The page, opened through links, as one sees it who knows the rows: {name of the data: rows}."""

    def __init__(self, chrome, server, rows):
        self.chrome, self.rows = chrome, rows
        self.name = next(iter(rows))
        chrome.open(f"http://127.0.0.1:{server.port}/#{self.name}/11/50.1/10.15")
        chrome.wait(f"document.getElementById('in-view').textContent === '{len(rows[self.name]):,}'")

    def link(self, name, query):
        self.name = name
        self.chrome.js(f"location.hash = '#{name}/11/50.1/10.15?{query}'; 0")

    def press(self, what):
        self.chrome.js(f"document.querySelector({what!r}).click()")

    def number(self, t0, t1):
        return sum(t0 <= r[2] <= t1 for r in self.rows[self.name])

    def shows(self, t0, t1, written=True, before=None):
        """The points of this window (before: compared with this one), and says so beside the time line and in its address"""
        chrome, utc = self.chrome, lambda t: time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(t))
        chrome.wait(f"document.getElementById('time-from-label').textContent === '{utc(t0)}' && document.getElementById('time-to-label').textContent === '{utc(t1)}'")
        chrome.wait("!scrub.pending && !scrub.run && !state.behind && upToDate()")
        chrome.wait(f"document.getElementById('in-view').textContent.replaceAll(',', '') === '{self.number(t0, t1)}'")
        if before:
            assert chrome.js("[compareWindowA().t0, compareWindowA().t1]") == list(before), before
            chrome.wait(f"location.hash.includes('t0={before[0]}&t1={before[1]}&t0b={t0}&t1b={t1}')")
            assert chrome.js("Object.values(heatTiles()).reduce((sum, {el}) => sum + el.parts[1].points, 0)") == self.number(*before), before
        elif written:
            chrome.wait(f"location.hash.includes('t0={t0}&t1={t1}')")
        else:
            chrome.wait("!location.hash.includes('t0=')")
        assert chrome.js("document.getElementById('error').style.display || 'none'") == "none", chrome.js("document.getElementById('error').textContent")


def test_a_link_to_the_page_keeps_its_window():
    """catches: a link's window rounded to whole steps, or turned into all time if it is shorter than a step; two windows in one step taken for the same; a rounded window that comes back when another one was chosen; zones that can't be counted because the link cuts a step"""
    import test_zones_page as page
    if not page.browser.available():
        return "SKIPPED: no Google Chrome"
    rng, step, steps, begin = random.Random(14), STEP, STEPS, BEGIN
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        rows = [(rng.uniform(10, 10.3), rng.uniform(50, 50.2), rng.randrange(begin + 1000, begin + steps * step - 100)) for _ in range(9000)]
        rows[:2] = [(10.06, 50.1, begin + 1000), (10.21, 50.1, begin + steps * step - 100)]
        areas, _ = test_zones.zones_file(td, "areas", [test_zones.feature([[[(9.9, 49.9), (10.15, 49.9), (10.15, 50.3), (9.9, 50.3)]]], id="1", name="west")], "--id", "id", "--name", "name")
        exact = build(td, "exact", rows, "--grid", f"0:{step}", "--seconds")
        steps_only = build(td, "steps", rows, "--grid", f"0:{step}")
        run("zones", exact, areas)
        with Served(exact, steps_only) as server, page.browser.Browser(1000, 700) as chrome:
            links = Links(chrome, server, {"exact": rows, "steps": rows})
            link, press, shows, number = links.link, links.press, links.shows, links.number
            in_a_step = (begin + 7 * step + 197, begin + 7 * step + 283)
            several = (begin + 3 * step + 17, begin + 9 * step + 1)
            nearly_all = (begin + 1001, begin + steps * step - 101)
            assert 0 < number(*in_a_step) < number(*whole(7, 7)) and number(*nearly_all) == len(rows) - sum(r[2] in (begin + 1000, begin + steps * step - 100) for r in rows)
            for window in (in_a_step, several, nearly_all, (begin + step, begin + 2 * step), (begin - 9000, begin - 8000), (begin + 90 * step, begin + 91 * step + 5)):
                link("exact", "t0=%d&t1=%d" % window)
                shows(*window)
            link("exact", "t0=%d&t1=%d" % (begin - 77, begin + 100 * step))  # all of it
            shows(*whole(0, steps - 1), written=False)
            link("exact", "t0=%d&t1=%d" % whole(5, 6))  # whole steps, as the page itself writes them
            shows(*whole(5, 6))
            assert chrome.js("state.time.linked") is None
            # Another window is one of whole steps, and the link's doesn't come back.
            link("exact", "t0=%d&t1=%d" % in_a_step)
            shows(*in_a_step)
            press("#time-next")
            shows(*whole(8, 8))
            press("#time-prev")
            shows(*whole(7, 7))
            link("exact", "t0=%d&t1=%d" % nearly_all)
            shows(*nearly_all)
            press("#time-reset")
            shows(*whole(0, steps - 1), written=False)
            # Two windows, the second time in one and the same step
            for a, b in (((begin + 2 * step + 5, begin + 4 * step + 6), several), ((begin + 7 * step, begin + 7 * step + 99), in_a_step)):
                link("exact", "t0=%d&t1=%d&t0b=%d&t1b=%d" % (a + b))
                shows(*b, before=a)
                press("#cmp-swap")
                shows(*a, before=b)
            press("#cmp-prev")
            shows(*whole(7, 7), before=whole(6, 6))
            press("#time-compare")
            # Zones are counted by whole steps, whether the link names them or they are chosen later.
            link("exact", "t0=%d&t1=%d&zones=areas" % in_a_step)
            shows(*whole(7, 7))
            chrome.wait(page.SETTLED)
            link("exact", "t0=%d&t1=%d" % several)
            shows(*several)
            chrome.wait("!zonesComing && !!document.querySelector('#zones option[value=areas]')")
            chrome.js("(() => { const list = document.getElementById('zones'); list.value = 'areas'; list.dispatchEvent(new Event('input', {bubbles: true})); })()")
            chrome.wait(page.SETTLED)
            shows(*whole(3, 9))
            # Without the seconds a point counts at the start of its step. A window in which none starts shows the step around it.
            for window, steps_shown in ((several, (4, 9)), (in_a_step, (7, 7)), ((begin - 9000, begin - 8000), (0, 0)), ((begin + 90 * step, begin + 91 * step), (steps - 1, steps - 1))):
                link("steps", "t0=%d&t1=%d" % window)
                shows(*whole(*steps_shown))
            assert not chrome.problems(), chrome.problems()


def test_a_links_window_holds_for_all_that_the_page_does():
    """catches: a link's window rounded because it names zones that never come, in the count of a box or its CSV, as the baseline of a comparison, or when new data arrive; frames that don't last whole steps when it is played; a window that comes back when the sliders are moved away and back;
    a comparison of two parts of one time step that isn't made; a color scale for whole steps under a window of seconds"""
    import test_zones_page as page
    if not page.browser.available():
        return "SKIPPED: no Google Chrome"
    rng = random.Random(15)

    def some(n, first, last):  # a third of them in one place: there is something for the color scale to tell
        return [(10.12, 50.11, t) if i % 3 == 0 else (rng.uniform(10, 10.3), rng.uniform(50, 50.2), t) for i, t in enumerate(rng.randrange(BEGIN + first * STEP, BEGIN + last * STEP) for _ in range(n))]

    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        days = [some(3000, 0, 20), some(3000, 20, STEPS), some(500, STEPS, STEPS + 5), some(500, STEPS + 5, STEPS + 9)]
        rows = days[0] + days[1]
        rows[0] = (10.06, 50.1, BEGIN + 3 * STEP + 17)  # on the first second of the window `several`
        exact = build(td, "exact", rows, "--grid", f"0:{STEP}", "--seconds")
        parts = [build(td, f"part{k}", part, "--grid", f"0:{STEP}", "--seconds") for k, part in enumerate([rows[:3000], *days[1:]])]
        instant = [(rng.uniform(10, 10.3), rng.uniform(50, 50.2), BEGIN + rng.randrange(100, 1700)) for _ in range(800)]
        one = build(td, "instant", instant, "--grid", f"0:{STEP}", "--seconds")
        run("manifest", "add", td / "days.gpsm", *parts[:2])
        with Served(exact, one, td / "days.gpsm") as server, page.browser.Browser(1000, 700) as chrome:
            chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""window.frames = [];
                window.addEventListener("gpstiles:frame", (e) => { if (e.detail.fetched) frames.push([e.detail.t0, e.detail.t1]); });""")
            links = Links(chrome, server, {"exact": rows, "days": rows, "instant": instant})
            link, press, shows, number = links.link, links.press, links.shows, links.number
            in_a_step, several = (BEGIN + 7 * STEP + 197, BEGIN + 7 * STEP + 583), (BEGIN + 3 * STEP + 17, BEGIN + 9 * STEP + 1)
            assert 0 < number(*in_a_step) < number(*whole(7, 7)) and 0 < number(*several) < number(*whole(3, 9))
            # Zones that aren't there round nothing.
            link("exact", "t0=%d&t1=%d&zones=gone" % in_a_step)
            shows(*in_a_step)
            chrome.wait("!zonesComing && !zones")
            shows(*in_a_step)
            # A box, its CSV, and what it is compared with
            link("exact", "t0=%d&t1=%d" % several)
            shows(*several)
            chrome.click("#box-tool")
            chrome.drag((350, 250), (650, 500))
            chrome.wait("!document.getElementById('export').hidden")
            chrome.js("document.getElementById('export-time').click()")
            href = chrome.js("document.getElementById('export').getAttribute('href')")
            west, south, east, north = map(float, chrome.js(f"new URLSearchParams({href!r}.split('?')[1]).get('bbox')").split(","))
            x0, x1, y0, y1 = rules.world_x_point(west), rules.world_x_point(east), rules.world_y(north), rules.world_y(south)
            inside = lambda t0, t1: sorted(p[2] for p in known(rows) if x0 <= p[0] <= x1 and y0 <= p[1] <= y1 and t0 <= p[2] <= t1)
            assert len(inside(*several)) != len(inside(*whole(3, 9))), "a box that shows nothing"
            assert chrome.js("document.getElementById('box-count').textContent") == f"{len(inside(*several)):,} points"
            table = [line.split(",")[2] for line in server.get(href)[1].decode().splitlines()[1:]]
            assert sorted(calendar.timegm(time.strptime(t, "%Y-%m-%dT%H:%M:%SZ")) for t in table) == inside(*several), len(table)
            press("#box-pin-a")
            chrome.wait(f"document.getElementById('ab-body').textContent.includes('{len(inside(*several)):,} pts')")
            # It is played by whole steps, from the link's first one on.
            chrome.js("frames.length = 0; 0")
            press("#time-play")
            chrome.wait("frames.length >= 4")
            press("#time-play")
            frames = chrome.js("frames")
            assert all((t0 - BEGIN) % STEP == 0 and t1 - t0 == 7 * STEP - 1 for t0, t1 in frames), frames
            assert chrome.js("state.time.linked") is None
            # The sliders moved away and back, in one go and after they were let go
            for events in (("input", "input"), ("input", "input", "change"), ("change", "change")):
                link("exact", "t0=%d&t1=%d" % in_a_step)
                shows(*in_a_step)
                chrome.js("""(() => { const to = document.getElementById('time-to'); %s.forEach((event, i) => {
                    to.value = i ? 7 : 8; to.dispatchEvent(new Event(event, {bubbles: true})); }); })()""" % json.dumps(events))
                shows(*whole(7, 7))
            # Compared: with the step before the link's; and the link's window as the baseline of itself
            link("exact", "t0=%d&t1=%d" % in_a_step)
            shows(*in_a_step)
            press("#time-compare")
            shows(*whole(7, 7), before=whole(6, 6))
            press("#time-compare")
            shows(*whole(7, 7))
            link("exact", "t0=%d&t1=%d&t0b=%d&t1b=%d" % (*whole(2, 3), *in_a_step))
            shows(*in_a_step, before=whole(2, 3))
            press("#cmp-pin-a")
            shows(*in_a_step, before=in_a_step)
            # Its colors are for as much of the time as it lasts.
            most = chrome.js("state.current.max_pixel[11]")
            top = lambda seconds: max(1, round(most * seconds / (STEPS * STEP)))
            assert top(several[1] + 1 - several[0]) != top(7 * STEP) and most > 1500, most
            for (t0, t1), query, lasts in ((several, "&contrast=1", several[1] + 1 - several[0]),
                                           ((BEGIN - 9000, BEGIN + 5 * STEP + 700), "&contrast=1", 5 * STEP + 701),  # there are no points before BEGIN
                                           (in_a_step, "&t0b=%d&t1b=%d" % several, several[1] + 1 - several[0])):
                link("exact", f"t0={t0}&t1={t1}{query}")
                shows(*(several if "t0b" in query else (t0, t1)), before=(t0, t1) if "t0b" in query else None)
                assert chrome.js("committedTop()") == top(lasts), (query, chrome.js("committedTop()"), top(lasts))
            # Two parts of data that lie in one time step
            halves = (BEGIN + 100, BEGIN + 799), (BEGIN + 800, BEGIN + 1699)
            link("instant", "t0=%d&t1=%d&t0b=%d&t1b=%d" % (*halves[0], *halves[1]))
            shows(*halves[1], before=halves[0])
            press("#time-compare")
            shows(*halves[1])
            assert not chrome.problems(), chrome.problems()
            # New data come while a link's window is shown, and while two are compared.
            for part, query, shown in ((parts[2], "t0=%d&t1=%d" % several, {}), (parts[3], "t0=%d&t1=%d&t0b=%d&t1b=%d" % (*in_a_step, *several), {"before": in_a_step})):
                link("days", query)
                shows(*several, **shown)
                run("manifest", "add", td / "days.gpsm", part)
                links.rows["days"] = links.rows["days"] + days[parts.index(part)]
                chrome.js("map.setZoom(12, {animate: false}); 0")  # the next question tells the page
                chrome.wait(f"document.getElementById('points').textContent === '{len(links.rows['days']):,}'")
                chrome.js("map.setZoom(11, {animate: false}); 0")
                shows(*several, **shown)

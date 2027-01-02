"""End-to-end tests of step 51: a file's points once more name by name, each name's in the order of their times (gpstiles build --tracks CATEGORY). The right rows are put in order here,
from the texts in the CSV file that the points came from."""

import csv
import io
import itertools
import math
import pathlib
import random
import struct
import subprocess
import sys
import tempfile
from urllib.parse import quote

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_poly as http  # noqa: E402
import test_values as values  # noqa: E402  (its ships, and questions about them)
from test_values import FI_BIN, DAY, START, STEP, Fleet, InShares, Served, rules, run, some_conditions, some_place, some_window  # noqa: E402

FILES = {"tracks": ("--tracks", "kind"), "both": ("--tracks", "kind", "--by-time")}


def in_tracks(ships):
    """Name by name, first the ships without one; then by time, by place, and at last by their values, as files have them."""
    known = lambda v: (v is not None, v or 0)  # noqa: E731
    return sorted(ships, key=lambda s: ((s.kind or "").encode(), s.time, rules.morton_code(s.x, s.y), known(s.speed), known(s.depth)))


def one_in_each(ships, every, begin):
    """Of each name the first one in each span of time."""
    out, last = [], None
    for s in ships:
        span = (s.kind, (s.time - begin) // every)
        if span != last:
            out.append(s)
        last = span
    return out


def lines_of(ships, times, with_values):
    return [[s.x, s.y, *([http.fmt_utc(s.time)] if times else []), *(("" if v is None else str(v) for v in s[5:]) if with_values else ())] for s in ships]


def lines_in(text, times, with_values):
    head, *rows = csv.reader(io.StringIO(text))
    assert head == ["lon", "lat", *["time_utc"] * times, *["speed", "kind", "depth"] * with_values], head
    return [[rules.world_x_point(float(r[0])), rules.world_y(float(r[1])), *r[2:]] for r in rows]


def ask_tracks(server, path, ships, rng, asks):
    """Rows of tracks by HTTP, and now and then the same ones from the command line. ships: in the order of tracks."""
    shorter = 0
    for i in range(asks):
        place, inside = some_place(rng, ships)
        window = some_window(rng, ships)
        where, meets = some_conditions(rng, ships) if i % 3 else ("", lambda s: True)
        every, limit = rng.choice((0, 0, 1, 60, 3600, 7000, DAY)), rng.choice((0, 65536, 1000000, rng.randint(1, 400)))
        times, with_values = rng.choice(((1, 1), (1, 1), (0, 1), (1, 0), (0, 0)))
        there = set(map(id, inside))
        meant = [s for s in ships if id(s) in there and (window is None or window[0] <= s.time <= window[1]) and meets(s)]
        rows = one_in_each(meant, every, window[0] if window else 0) if every else meant
        most = limit or 1_000_000  # what an export has without a limit
        query = "&".join(filter(None, ("order=track", place, window and "t0=%d&t1=%d" % window, where and "where=" + quote(where, safe=""), every and f"every={every}", limit and f"limit={limit}",
                                       f"include_time={times}&include_values={with_values}")))
        headers, body = server.get(f"/api/datasets/{path.stem}/export.csv?{query}")
        headers = {k.lower(): v for k, v in headers.items()}
        assert (headers["x-total-points"], headers["x-rows"]) == (str(len(meant)), str(min(most, len(rows)))), (path.stem, i, query, headers)
        assert lines_in(body.decode(), times, with_values) == lines_of(rows[:most], times, with_values), (path.stem, i, query)
        shorter += 0 < len(rows) < len(meant)
        if i % 5 == 0:
            spoken = [*(["--" + place.split("=")[0], place.split("=")[1]] if place else []), *(["--t0", window[0], "--t1", window[1]] if window else []), *(["--where", where] if where else []),
                      *(["--every", every] if every else []), *(["--limit", limit] if limit else [])]
            assert lines_in(run("export", path, "--by-track", *spoken).stdout, 1, 1) == lines_of(rows[:limit or None], 1, 1), (path.stem, i, spoken)
    assert shorter > asks // 10


def test_tracks_are_in_order():
    """catches: a point of another ship in a track, one too early or missing, or beside another one's place, second or values; more than one row for a span of time, or one that isn't the first; a head that says another number of rows"""
    rng, fleet = random.Random(510), Fleet(510, 3000)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        pts = fleet.points(td, "all")
        for name, options in FILES.items():
            run("build", "--time-step", STEP, *options, "-o", td / f"{name}.gpt2", pts)
        # Three days in three segments; not all of them have ships of each name, so its number differs from segment to segment.
        days = []
        for day in range(3):
            rows = [r for r in fleet.rows if START + day * DAY <= r[2] < START + (day + 1) * DAY and r[4] not in (values.NAMES[day], values.NAMES[day + 3])]
            days += rows
            run("build", "--grid", f"{START}:{STEP}", *FILES[("tracks", "both", "tracks")[day]], "-o", td / f"d{day}.gpt2", fleet.points(td, f"d{day}", rows))
        run("manifest", "add", td / "days.gpsm", *(td / f"d{day}.gpt2" for day in range(3)))
        ships, segments = in_tracks(fleet.ships()), Fleet(510, 0)
        segments.rows = days
        with Served(*(td / f"{name}.gpt2" for name in FILES), td / "days.gpsm") as server:
            for name in FILES:
                ask_tracks(server, td / f"{name}.gpt2", ships, rng, 40)
            ask_tracks(server, td / "days.gpsm", in_tracks(segments.ships()), rng, 40)
            for name, options in {**FILES, "days": ()}.items():
                for i in range(40):  # tracks are also a way to other answers
                    values.ask_values(server, name, segments.ships() if name == "days" else fleet.ships(), rng, i)
                said = server.json(f"/api/datasets/{name}")
                others = next(d for d in server.json("/api/datasets")["datasets"] if d["id"] == name), server.json(f"/api/datasets/{name}/tilejson.json")["gpstiles"]
                assert [d["tracks"] for d in others] == ["kind"] * 2, others
                assert said["tracks"] == "kind" and said["storage"]["tracks_bytes"] > 1000, said
                assert "tracks_by=kind\n" in run("info", td / (name + (".gpsm" if name == "days" else ".gpt2"))).stdout
        # Without --by-track the command gives the rows that the server gives, byte for byte.
        with Served(td / "both.gpt2") as server:
            place = "bbox=-170,-80,170,80"
            assert run("export", td / "both.gpt2", "--bbox", place[5:]).stdout.encode() == server.get(f"/api/datasets/both/export.csv?{place}&include_time=1&include_values=1&limit=100000")[1]


def test_wrong_questions_about_tracks():
    """catches: tracks of points that have none, a parameter that is overlooked in silence, or a refusal that doesn't say what is wrong"""
    fleet = Fleet(511, 500)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        pts = fleet.points(td, "all")
        run("build", "--time-step", STEP, "--tracks", "kind", "-o", td / "tracks.gpt2", pts)
        run("build", "--time-step", STEP, "--seconds", "-o", td / "ships.gpt2", pts)
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "-o", td / "p.pts", td / "all.csv")
        run("build", "--time-step", STEP, "-o", td / "plain.gpt2", td / "p.pts")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "-o", td / "u.pts", td / "all.csv")
        run("build", "--format", "v1", "-o", td / "old.gpt", td / "u.pts")
        no_tracks = "order: the points have no tracks: build the file with --tracks CATEGORY\n"
        with Served(*(td / name for name in ("tracks.gpt2", "ships.gpt2", "plain.gpt2", "old.gpt"))) as server:
            for path, status, words in (
                ("tracks/export.csv?order=time", 400, "order must be track\n"),
                ("tracks/export.csv?order=", 400, "order must be track\n"),
                ("tracks/export.csv?order=track&order=track", 400, "order must be track\n"),
                ("tracks/export.csv?bbox=1,2,3,4&every=60", 400, "every needs order=track\n"),
                ("tracks/export.csv?order=track&every=0", 400, "every must be a whole number of seconds\n"),
                ("tracks/export.csv?order=track&every=1.5", 400, "every must be a whole number of seconds\n"),
                ("tracks/export.csv?include_time=1", 400, "bbox"),
                ("tracks/export.csv?order=track&bbox=1,2,3", 400, "bbox"),
                ("tracks/export.csv?order=track&poly=0,0,5,5,5,0,0,5", 400, "two sides of the polygon cross"),
                ("tracks/export.csv?order=track&where=kind:Submarine", 400, "where: no point has the name 'Submarine'"),
                ("tracks/export.csv?order=track&snapshot=0123456789abcdef", 409, "the dataset's version is now"),
                ("tracks/export.csv?order=track&limit=0", 400, "limit"),
                ("ships/export.csv?order=track", 400, no_tracks),
                ("plain/export.csv?order=track", 400, "the points of this dataset have no values\n"),
                ("old/export.csv?order=track", 400, "the points of this dataset have no values\n"),
            ):
                body = server.get(f"/api/datasets/{path}", status)[1].decode()
                assert body.startswith(f"{status} {words}"), (path, body)
            assert "tracks" not in server.json("/api/datasets/ships") and "tracks_bytes" not in server.json("/api/datasets/ships")["storage"]
        for options, code, words in (((td / "ships.gpt2", "--by-track"), 2, no_tracks), ((td / "tracks.gpt2", "--every", 60), 2, "--every needs --by-track\n"), ((td / "tracks.gpt2", "--bbox", "1,2,3,4", "--poly", "0,0,5,0,5,5"), 2, "cannot combine --bbox with --poly"),
                                     ((td / "tracks.gpt2", "--by-track", "--where", "kind:Submarine"), 2, "no point has the name"), ((td / "none.gpt2",), 1, "none.gpt2"), ((td / "old.gpt", "--t0", 0, "--t1", 5), 2, "has no time index")):
            r = run("export", *options, ok=False)
            assert r.returncode == code and words in r.stderr and r.stdout == "", (options, r.returncode, r.stdout[:100], r.stderr)
        # Points without times or values can be exported all the same.
        assert run("export", td / "old.gpt").stdout.count("\n") == len(fleet.rows) + 1 and run("export", td / "old.gpt").stdout.startswith("lon,lat\n")


def test_limits_of_names_and_rows():
    """catches: an answer with a hundred thousand names that nobody has asked for; so many ships in so many hours that a server runs out of memory; a limit that is one too low, or that holds for one's
    own command, too; a list of tracks that keeps a server busy for a minute before its first row, or that breaks off although it was found to be little work"""
    ships, n = 65537, 140000
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        (td / "many.csv").write_text("lon,lat,time,ship\n" + "".join(f"{i % 997 / 100 - 5},{i % 499 / 50 - 5},{START + i},s{i % ships}\n" for i in range(n)))
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--category", "ship=ship:70000", "-o", td / "many.pts", td / "many.csv")
        run("build", "--time-step", STEP, "--tracks", "ship", "-o", td / "many.gpt2", td / "many.pts")
        run("build", "--time-step", STEP, "--seconds", "-o", td / "plain.gpt2", td / "many.pts")
        circle = ",".join(f"{12 * math.cos(math.tau * k / 64):.6f},{12 * math.sin(math.tau * k / 64):.6f}" for k in range(64))
        window = lambda seconds: f"t0={START}&t1={START + seconds - 1}"
        # The program of the fault tests has lower limits (PAIRS_MOST and MEASURE_MOST in the Makefile), but that of the groups is the same.
        with InShares(td / "many.gpt2", td / "plain.gpt2") as server:
            ask = "/api/datasets/many/"
            assert server.get(ask + "values?by=ship", 422)[1] == b"422 by: more than 65536 names: pass limit=1000 for the 1000 with the most points\n"
            assert len(server.json(ask + f"values?by=ship&{window(65536)}")["groups"]) == 65536
            some = server.json(ask + "values?by=ship&limit=10")
            assert (some["different"], some["groups_in_all"], [g["points"] for g in some["groups"]]) == (ships, ships, [3] * 10), some
            # 60,000 pairs of a second and a ship, or of a day and a ship; then one more. Who goes ship by ship needs no list of them, so it is the file without tracks that has the limit.
            # Second by second the other one is asked ship by ship, so it has an answer for one more, too. For days it may go either way.
            for every, more, name in itertools.product((1, 86400), (0, 1), ("plain", "many")):
                path = f"/api/datasets/{name}/values?of=ship&every={every}&{window(60000 + more)}"
                if more and name == "plain":
                    assert server.get(path, 422)[1].startswith(b"422 that is too much work for one question"), path
                elif not more or every == 1:
                    assert sum(g["different"] for g in server.json(path)["groups"]) == 60000 + more, path
            # A polygon has all its rows by track: they are never in memory together. But the price of looking for them is known before the first one.
            for corners, rows in (("-20,-20,20,-20,20,20,-20,20", n), (circle, None)):
                headers, body = server.get(ask + f"export.csv?order=track&poly={corners}", 200 if rows else 422)
                assert body.count(b"\n") == rows + 1 if rows else body == b"422 that is too much work for one question: ask for fewer names\n", (rows, body[:100])
            assert server.get(ask + f"export.csv?order=track&poly={circle}&where=ship:s7")[1].count(b"\n") == 4
        # Each frame of 64 points has a 0 and a 511 in v, so it has to be compared with each of these numbers, and has none of them. In w it has only one number, or two that follow
        # each other: so that is little work, which shows only when it has been done.
        n, odd = 800000, ",".join(map(str, range(101, 501, 2)))
        (td / "odd.csv").write_text("lon,lat,time,ship,v,w\n" + "".join(f"{i % 997 / 100 - 5},1,{START + i // 8},s{i % 16},{i // 16 % 2 * 511},{i // 1024 % 512}\n" for i in range(n)))
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--category", "ship=ship", "--value", "v=v:0:0..511", "--value", "w=w:0:0..511", "-o", td / "odd.pts", td / "odd.csv")
        run("build", "--time-step", STEP, "--tracks", "ship", "-o", td / "odd.gpt2", td / "odd.pts")
        with InShares(td / "odd.gpt2") as server:
            for numbers, refused in ((odd, True), ("1..510", False), ("0", False)):
                headers, body = server.get(f"/api/datasets/odd/export.csv?order=track&limit=1&where=v:{numbers}", 422 if refused else 200)
                assert (body == b"422 that is too much work for one question: ask for fewer names\n") == refused and body.count(b"\n") == 1 + (numbers == "0"), (numbers, body[:100])
            assert sum(i // 1024 % 512 in range(101, 501, 2) for i in range(n)) == 291072 == server.get(f"/api/datasets/odd/export.csv?order=track&where=w:{odd}")[1].count(b"\n") - 1
        for options, lines in ((("--by", "ship"), ships), (("--of", "ship", "--every", 1, "--t0", START, "--t1", START + 65535), 65536)):
            r = subprocess.run([FI_BIN, "count", "--csv", *map(str, options), td / "many.gpt2"], capture_output=True, text=True, timeout=120)
            assert r.returncode == 0 and r.stdout.count("\n") == lines + 1, (options, r.returncode, r.stdout[:200], r.stderr)


def section(path, name):
    """Where a section of a file begins, and its size; (0, 0) if it isn't there."""
    data = path.read_bytes()
    return next((struct.unpack_from("<QQ", data, at + 8) for at in range(408, 504, 24) if data[at : at + 4] == name), (0, 0))


def test_all_segments_must_have_the_tracks():
    """catches: a dataset said to have tracks because some of its segments have them, or tracks by the names of a segment's category where others go by another one; the bytes of one segment for those of all"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        parts = {"a": "ship", "b": "kind", "c": "", "d": "ship"}
        for day, (name, by) in enumerate(parts.items()):
            rows = [(-50 + i % 7, 20 + i % 11 / 2, START + day * DAY + i * 60, f"n{i % (5 + day)}", "abc"[i % 3]) for i in range(900)]
            (td / f"{name}.csv").write_text("lon,lat,time,ship,kind\n" + "".join(",".join(map(str, r)) + "\n" for r in rows))
            run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--category", "ship=ship", "--category", "kind=kind", "-o", td / f"{name}.pts", td / f"{name}.csv")
            run("build", "--grid", f"{START}:{STEP}", *(("--tracks", by) if by else ("--seconds",)), "-o", td / f"{name}.gpt2", td / f"{name}.pts")
        sets = {"ad": "ship", "ab": None, "ba": None, "cd": None, "ac": None, "b": "kind", "abcd": None}
        for name in sets:
            run("manifest", "add", td / f"{name}.gpsm", *(td / f"{part}.gpt2" for part in name))
        with Served(*(td / f"{name}.gpsm" for name in sets)) as server:
            for name, by in sets.items():
                said, told = server.json(f"/api/datasets/{name}"), run("info", td / f"{name}.gpsm").stdout.splitlines()
                size = sum(section(td / f"{part}.gpt2", b"TRAK")[1] for part in name)
                assert said.get("tracks") == by and said["storage"].get("tracks_bytes", 0) == size and [x for x in told if x.startswith("tracks_by=")] == ([f"tracks_by={by}"] if by else []), (name, said, told)
                assert (f"tracks_bytes={size}" in told) == (size > 0), (name, told)
                body = server.get(f"/api/datasets/{name}/export.csv?order=track&include_values=1&limit=1000000", 200 if by else 400)[1].decode()
                if by:
                    names = [r[2 + (by == "kind")] for r in csv.reader(io.StringIO(body))][1:]
                    assert len(names) == 900 * len(name) and names == sorted(names), name
                else:
                    assert body.startswith("400 order: the points have no tracks"), (name, body)


def test_damaged_tracks():
    """catches: rows from damaged tracks, or an answer that looks complete although damage was met on the way; a log that doesn't name it"""
    fleet = Fleet(512, 30000)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        run("build", "--time-step", STEP, "--tracks", "kind", "-o", td / "right.gpt2", fleet.points(td, "all"))
        right = (td / "right.gpt2").read_bytes()
        begin, size = section(td / "right.gpt2", b"TRAK")
        rows = run("export", td / "right.gpt2", "--by-track").stdout
        refused, broken = 0, 0
        for i, at in enumerate((16 + 100, 16 + 4096 + 100, *(16 + 4096 + 5 * 4096 + (size - 16 - 6 * 4096) * k // 100 for k in (5, 40, 55, 70, 90)))):
            wrong = bytearray(right)
            wrong[begin + at] ^= 4
            (td / "wrong.gpt2").write_bytes(wrong)
            with InShares(td / "wrong.gpt2") as server:
                status, _, body = http.http_req(server.port, "/api/datasets/wrong/export.csv?order=track&limit=1000000&include_time=1&include_values=1") if i < 3 else (0, {}, b"")
                if status == 500:
                    assert body == b"500 corrupt dataset\n"
                    refused += 1
                else:
                    server.breaks_off("/api/datasets/wrong/export.csv?order=track&limit=1000000&include_time=1&include_values=1")
                    broken += 1
                server.logged("route=export")
                if i == 6:  # the last name's first row lies far from the damage; but nothing more comes from a file that is known to be damaged
                    assert server.get("/api/datasets/wrong/export.csv?order=track&limit=1", 500)[1] == b"500 corrupt dataset\n"
            assert "CRC-32 mismatch" in server.log and "route=export" in server.log, (at, server.log)
            r = run("export", td / "wrong.gpt2", "--by-track", ok=False)
            assert r.returncode == 1 and "CRC-32 mismatch" in r.stderr and rows.startswith(r.stdout) and len(r.stdout) < len(rows), (at, r.returncode, r.stderr)
            r = run("verify", td / "wrong.gpt2", ok=False)
            assert r.returncode == 1 and "corrupt (tracks)" in r.stderr + r.stdout, (at, r.stdout, r.stderr)
        assert refused and broken, (refused, broken)
    # Files whose checksums are all right: in one, a point's track has it a cell further east than the box reaches; in the other, two names have the same point.
    golden = pathlib.Path(__file__).resolve().parents[1] / "golden/format"
    box = "bbox=-74,40,-73.84000001,41"
    with tempfile.TemporaryDirectory() as td:
        for name, wrong in ("moved", "another_place"), ("twice", "second_page_begins_early"):
            (pathlib.Path(td) / f"{name}.gpt2").symlink_to(golden / f"gpt2_tracks_{wrong}.gpt2")
        with InShares(pathlib.Path(td) / "moved.gpt2", pathlib.Path(td) / "twice.gpt2") as server:
            assert server.get(f"/api/datasets/moved/export.csv?order=track&{box}", 500)[1] == b"500 corrupt dataset\n"
            assert server.get("/api/datasets/twice/export.csv?order=track&every=86400", 500)[1] == b"500 corrupt dataset\n"
            server.logged("dataset=twice")
    assert "other points than counted" in server.log and "the tracks' names can't begin so" in server.log, server.log

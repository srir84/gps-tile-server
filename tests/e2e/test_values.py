"""End-to-end tests of step 50: files that keep numbers and names of each point (gpstiles import --value, --category). The right answers are worked out here with
decimals, from the texts in the CSV file that the points came from."""

import collections
import csv
import io
import json
import math
import os
import pathlib
import random
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from decimal import ROUND_HALF_UP, Decimal, InvalidOperation
from urllib.parse import quote, quote_plus

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tests" / "e2e"), str(ROOT / "tests" / "oracle"), str(ROOT / "tools")]
import format_ref  # noqa: E402
import test_poly as http  # noqa: E402  (its server helpers)
import test_seconds  # noqa: E402  (its points, and files on a server)
import test_snapshot_basemap as slowly  # noqa: E402  (a server with options, and with slow reads)
import test_v23  # noqa: E402  (the colors of a comparison)
import test_zones as zoning  # noqa: E402
import tile_rules  # noqa: E402
from test_zones import FI_BIN, run  # noqa: E402

rules, Served = http.poly_rules, test_seconds.Served
START, DAY, STEP = test_seconds.START, test_seconds.DAY, 600
NAMES = ["Cargo", "Tanker", "a, b", "Tug; 50% off", "Fähre", "x:y", "0..5", "any", 'say "hi"', " ", "Ro+Ro"]
COLUMNS = {"speed": (1, Decimal(0), Decimal("102.2")), "depth": (0, Decimal(-500), Decimal(500))}  # decimals, lowest, largest
OPTIONS = ("--value", "speed=SOG:1:0..102.2", "--category", "kind=type", "--value", "depth=depth:0:-500..500")
Ship = collections.namedtuple("Ship", "x y time lon lat speed kind depth")


def number(text, column):
    """What becomes of a field, and what import says about it: rounded to the column's decimals, half a unit away from zero."""
    decimals, lowest, largest = COLUMNS[column]
    if not text:
        return None, "none"
    try:
        exact = Decimal(text)
    except InvalidOperation:
        return None, "unreadable"
    if not exact.is_finite():
        return None, "unreadable"
    if abs(exact) > 10000:
        return None, "outside"
    value = exact.quantize(Decimal(1).scaleb(-decimals), ROUND_HALF_UP) + 0
    if not lowest <= value <= largest:
        return None, "outside"
    return value, "rounded" if value != exact else ""


def field(rng, column):
    if rng.random() < 0.15:
        return rng.choice(("", "", "", "n/a", "-", "1e", "0x10", "nan"))
    if column == "speed":
        v = rng.choice((0, rng.uniform(0, 5), rng.uniform(0, 102.2)))
        return rng.choice((f"{v:.1f}", f"{v:.1f}", f"{v:.3f}", f"{v:.2e}", f"+{v:.1f}", "102.24", "102.25", "0.15", "8.95", "-0.04", "-0.05", "0.05", "102.3", "1e99", "5."))
    v = rng.choice((rng.randint(-500, 500), rng.randint(-3, 3)))
    return rng.choice((str(v), str(v), f"{v}.5", f"{v}.49", "500.4", "500.5", "-500.5", "9" * 40))


class Fleet:
    """Rows of a CSV file: a longitude, a latitude, a second, and the texts of the three columns."""

    def __init__(self, seed, count, days=3):
        rng = random.Random(seed)
        self.rows = [(lon, lat, t, field(rng, "speed"), rng.choice(NAMES + ["", "Cargo", "Cargo"]), field(rng, "depth"))
                     for lon, lat, t in test_seconds.rows_of(rng, count, START, START + days * DAY)]

    def write(self, path, rows=None):
        with open(path, "w", encoding="utf-8", newline="") as f:
            out = csv.writer(f, lineterminator="\n")
            out.writerow(["depth", "lat", "type", "time", "lon", "SOG"])
            out.writerows((depth, repr(lat), kind, t, repr(lon), speed) for lon, lat, t, speed, kind, depth in (self.rows if rows is None else rows))
        return path

    def points(self, folder, name, rows=None):
        pts = folder / f"{name}.pts"
        self.said = run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *OPTIONS, "-o", pts, self.write(folder / f"{name}.csv", rows)).stdout
        return pts

    def ships(self, step=1, origin=0):
        """The rows as a file knows them (see test_seconds.known)."""
        places = test_seconds.known([r[:3] for r in self.rows], step, origin)
        return [Ship(*place, number(r[3], "speed")[0], r[4] or None, number(r[5], "depth")[0]) for place, r in zip(places, self.rows)]


# ---- Questions ----

def some_place(rng, ships):
    """A question's place as text, and the ships in it."""
    a, b = rng.choice(ships), rng.choice(ships)
    way = rng.randrange(4)
    if way == 0:
        return "", ships
    if way == 1:
        west, south, east, north = (f"{v:.6f}" for v in (min(a.lon, b.lon) - 0.01, min(a.lat, b.lat) - 0.01, max(a.lon, b.lon) + 0.01, max(a.lat, b.lat) + 0.01))
        x0, x1, y0, y1 = rules.world_x_point(float(west)), rules.world_x_point(float(east)), rules.world_y(float(north)), rules.world_y(float(south))
        return f"bbox={west},{south},{east},{north}", [s for s in ships if x0 <= s.x <= x1 and y0 <= s.y <= y1]
    wide, tall = rng.choice((0.3, 4, 60)), rng.choice((0.3, 5, 30))
    text = ",".join(f"{min(179.9, max(-179.9, a.lon + wide * u)):.6f},{min(85, max(-85, a.lat + tall * v)):.6f}" for u, v in ((-1, -0.9), (0.8, -1), (1, 0.7), (-0.6, 1)))
    shape, corners = rules.parse_poly(text)
    if shape != "ok":
        return "", ships
    return f"poly={text}", [s for s in ships if rules.covers(corners, (s.x, s.y))]


def some_window(rng, ships):
    if rng.random() < 0.3:
        return None
    a = rng.choice(ships).time + rng.randrange(-1, 2)
    b = rng.choice((a, a + rng.randrange(1, 4000), a + DAY, rng.choice(ships).time + rng.randrange(-1, 2)))
    return min(a, b), max(a, b)


def of_numbers(rng, ships, column):
    decimals, lowest, largest = COLUMNS[column]
    kind = rng.randrange(6)
    if kind < 2:
        return ("any", lambda v: v is not None) if kind else ("", lambda v: v is None)
    known = [v for v in (getattr(s, column) for s in ships) if v is not None]
    ranges = []
    for _ in range(rng.randint(1, 3)):
        a, b = sorted((rng.choice(known), rng.choice(known)))
        beside = Decimal(rng.choice((0, 0, 1, -1))) / 10 ** (decimals + 1)  # a limit between two numbers that the column can have
        ranges.append(rng.choice(((a, a), (a + beside, b + abs(beside)), (a + beside, None), (None, b + beside))))
    text = ",".join(str(a) if a is not None and a == b else f"{'' if a is None else a}..{'' if b is None else b}" for a, b in ranges)
    return text, lambda v: v is not None and any((a is None or a <= v) and (b is None or v <= b) for a, b in ranges)


def some_conditions(rng, ships):
    """A text for `where`, and whether a ship meets it."""
    texts, tests = [], []
    for column in rng.sample(("speed", "kind", "depth"), rng.choice((1, 1, 2, 3))):
        if column != "kind":
            text, test = of_numbers(rng, ships, column)
        elif rng.random() < 0.3:
            text, test = rng.choice((("any", lambda v: v is not None), ("", lambda v: v is None)))
        else:
            names = rng.sample(NAMES, rng.randint(1, 4))
            text = ",".join(name if name in ("Cargo", "Tanker", "0..5", "Fähre") and rng.random() < 0.5 else "%61ny" if name == "any" else quote(name, safe=rng.choice(("", " "))) for name in names)
            test = lambda v, names=names: v in names  # noqa: E731
        texts.append(f"{column}:{text}")
        tests.append((column, test))
    return ";".join(texts), lambda s: all(test(getattr(s, column)) for column, test in tests)


def words_of(of):
    return ["points", *([] if not of else ["with_value", "different"] if of == "kind" else ["with_value", "sum", "avg", "least", "most"])]


def told(ships, of):
    """The numbers behind words_of(), as the texts that stand in a CSV answer."""
    said = [str(len(ships))]
    if of == "kind":
        names = [s.kind for s in ships if s.kind is not None]
        said += [str(len(names)), str(len(set(names)))]
    elif of:
        values, decimals = [v for v in (getattr(s, of) for s in ships) if v is not None], COLUMNS[of][0]
        total = sum(values, Decimal(0))
        said += [str(len(values)), f"{total:.{decimals}f}"]
        said += [f"{(total / len(values)).quantize(Decimal(1).scaleb(-decimals - 6), ROUND_HALF_UP) + 0:f}", *(f"{v:.{decimals}f}" for v in (min(values), max(values)))] if values else ["", "", ""]
    return said


def groups_of(ships, by, every, window, all_ships):
    """[(what a group is called, its ships)] in the order of the answer."""
    if by:
        names = sorted({s.kind for s in ships if s.kind is not None}, key=str.encode)
        return [(name, [s for s in ships if s.kind == name]) for name in names] + ([(None, nameless)] if (nameless := [s for s in ships if s.kind is None]) else [])
    if every:
        times = [s.time for s in all_ships]
        begin = window[0] if window else min(times) // every * every
        last = min(window[1], max(times)) if window else max(times)
        spans = collections.defaultdict(list)
        for s in ships:
            spans[(s.time - begin) // every].append(s)
        return [(begin + i * every, spans[i]) for i in range(max(0, last - begin) // every + 1)]
    return [("", ships)]


def ask_values(server, name, ships, rng, i):
    """One question to /values. Returns it as arguments of the command line, and the server's answer."""
    place, inside = some_place(rng, ships)
    window = some_window(rng, ships)
    where, meets = some_conditions(rng, ships) if i % 3 else ("", lambda s: True)
    of, by, every, limit = rng.choice(("speed", "speed", "depth", "kind", "")), "", 0, 0
    if i % 4 == 1:
        by, limit = "kind", rng.choice((0, 0, 1, rng.randint(2, len(NAMES) + 2)))
    if i % 4 == 2:
        every = rng.choice((1800, 3600, 7000, DAY, 7 * DAY))
    chosen = [s for s in inside if (window is None or window[0] <= s.time <= window[1]) and meets(s)]
    as_csv = i % 2 == 0
    query = "&".join(filter(None, (place, window and "t0=%d&t1=%d" % window, where and "where=" + quote(where, safe=""), of and f"of={of}", by and f"by={by}", limit and f"limit={limit}", every and f"every={every}", as_csv and "format=csv")))
    what = (name, i, query)
    headers, body = server.get(f"/api/datasets/{name}/values?{query}")
    text = body.decode()
    groups = groups_of(chosen, by, every, window, ships)
    in_all = {"different": sum(name is not None for name, _ in groups), "groups_in_all": len(groups)} if limit else {}
    if limit:  # the names with the most points, or with `of` the most that have a value; if several have as many, in the names' order. The points without a name come last, in addition
        most = lambda g: -sum(not of or getattr(s, of) is not None for s in g[1])  # noqa: E731
        groups = sorted((g for g in groups if g[0] is not None), key=most)[:limit] + [g for g in groups if g[0] is None]
    words = words_of(of)
    key = "name" if by else "start" if every else None
    if as_csv:
        want = [([key] if key else []) + words]
        want += [([] if key is None else ["" if g is None else http.fmt_utc(g) if every else g]) + told(group, of) for g, group in groups]
        assert list(csv.reader(io.StringIO(text))) == want, what
        assert "text/csv" in {k.lower(): v for k, v in headers.items()}["content-type"], headers
    else:
        said = json.loads(text, parse_float=Decimal)
        rows = said.pop("groups") if key else [{w: said.pop(w) for w in words}]
        assert said == {"id": name, **({"of": of} if of else {}), **({"by": by} if by else {}), **({"every": every} if every else {}), **in_all}, (what, said)
        want = [{**({key: g} if key else {}), **{w: Decimal(v) if v else None for w, v in zip(words, told(group, of))}} for g, group in groups]
        assert rows == want, (what, rows[:3], want[:3])
    spoken = [*(["--" + place.split("=")[0], place.split("=")[1]] if place else []), *(["--t0", window[0], "--t1", window[1]] if window else []), *(["--where", where] if where else []),
              *(["--of", of] if of else []), *(["--by", by] if by else []), *(["--limit", limit] if limit else []), *(["--every", every] if every else []), *(["--csv"] if as_csv else [])]
    return spoken, text, of or by or every or as_csv


def compare(server, name, ships, rng, asks):
    """Counts, rows and tiles of points that meet conditions."""
    for i in range(asks):
        where, meets = some_conditions(rng, ships)
        window = some_window(rng, ships)
        chosen = [s for s in ships if (window is None or window[0] <= s.time <= window[1]) and meets(s)]
        query = ("t0=%d&t1=%d&" % window if window else "") + "where=" + (quote, quote_plus)[i % 2](where, safe=":;,.")  # a space is %20 or +
        what = (name, i, query)
        if i % 3 == 2:
            of = rng.choice(("speed", "depth", "kind", ""))
            zoom, (x, y, *_) = rng.randrange(6), rng.choice(ships)
            pixel, tile = 24 - zoom, f"/tiles/{name}/{zoom}/{x >> 32 - zoom}/{y >> 32 - zoom}"

            def on_tile(some):
                pixels = collections.defaultdict(list)
                for s in some:
                    if s.x >> 32 - zoom == x >> 32 - zoom and s.y >> 32 - zoom == y >> 32 - zoom:
                        pixels[rules.morton_code(s.x >> pixel & 255, s.y >> pixel & 255)].append(s)
                return pixels

            here = on_tile(chosen)
            many = lambda pixels: [[len(pixels.get(rules.morton_code(px, py), ())) for px in range(256)] for py in range(256)]
            want = [[tile_rules.color(n, 20) for n in row] for row in many(here)]
            assert tile_rules.decode_png(server.get(f"{tile}.png?{query}&max=20")[1]) == (256, 256, want), what
            if window:  # and what is different in another window, of the points that meet the conditions
                other = some_window(rng, ships) or (window[0] + 1, window[1] + DAY)
                there = on_tile(s for s in ships if other[0] <= s.time <= other[1] and meets(s))
                want = [[test_v23.expected_diff_rgba(a, b, 20) for a, b in zip(*rows)] for rows in zip(many(here), many(there))]
                assert tile_rules.decode_png(server.get(f"{tile}.png?{query}&t0b={other[0]}&t1b={other[1]}&max=20")[1]) == (256, 256, want), (what, other)
            if of:
                here = {cell: group for cell, group in ((cell, [s for s in group if getattr(s, of) is not None]) for cell, group in here.items()) if group}
            got = format_ref.decode_counts(server.get(f"{tile}.counts?{query}" + (f"&of={of}" if of else ""))[1])
            assert got["nz_morton"] == {cell: len(group) for cell, group in here.items()}, what
            if of:
                sums = {cell: (n * got["base"] + got["sums_morton"][cell]) / Decimal(10 ** got["decimals"]) for cell, n in got["nz_morton"].items()}
                assert of != "kind" or (got["base"], got["decimals"]) == (0, 0), what
                assert sums == {cell: len({s.kind for s in group}) if of == "kind" else sum(getattr(s, of) for s in group) for cell, group in here.items()}, (what, of)
            continue
        place, inside = some_place(rng, ships)
        place = place or "bbox=-180,-85,180,85"
        want = [s for s in chosen if s in set(inside)] if len(inside) < len(ships) else chosen
        assert server.json(f"/api/datasets/{name}/count?{place}&{query}")["count"] == len(want), (what, place, len(want))
        times, values = rng.choice(((1, 1), (1, 1), (0, 1), (1, 0), (0, 0)))
        body = server.get(f"/api/datasets/{name}/export.csv?{place}&{query}&include_time={times}&include_values={values}&limit=65536")[1].decode()
        head, *lines = csv.reader(io.StringIO(body))
        assert head == ["lon", "lat"] + ["time_utc"] * times + ["speed", "kind", "depth"] * values, head
        rows = [(rules.morton_code(rules.world_x_point(float(r[0])), rules.world_y(float(r[1]))), *r[2:]) for r in lines]
        assert [r[: 1 + times] for r in rows] == sorted(r[: 1 + times] for r in rows), (what, "their order")
        assert sorted(rows) == sorted((rules.morton_code(s.x, s.y), *([http.fmt_utc(s.time)] * times), *(("" if v is None else str(v) for v in s[5:]) if values else ())) for s in want), (what, place)


FILES = {"steps": (), "times": ("--by-time",), "exact": ("--seconds",), "both": ("--seconds", "--by-time")}


def test_answers_about_values():
    """catches: a sum, an average, the least or the largest value that isn't exactly what the rows of the CSV file add up to; a point without a value taken for a zero, a group left out or in the wrong place"""
    rng, fleet = random.Random(50), Fleet(50, 3000)
    first = min(r[2] for r in fleet.rows)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        pts = fleet.points(td, "all")
        for name, options in FILES.items():
            run("build", "--time-step", STEP, *options, "-o", td / f"{name}.gpt2", pts)
        with Served(*(td / f"{name}.gpt2" for name in FILES)) as server:
            for name, options in FILES.items():
                ships = fleet.ships() if "--seconds" in options else fleet.ships(STEP, first)
                for i in range(60):
                    spoken, text, more = ask_values(server, name, ships, rng, i)
                    if i % 6 == 0 and more:  # the command line gives the same bytes
                        assert run("count", td / f"{name}.gpt2", *spoken).stdout == text, (name, spoken)
                for said in (next(d for d in server.json("/api/datasets")["datasets"] if d["id"] == name), server.json(f"/api/datasets/{name}"), server.json(f"/api/datasets/{name}/tilejson.json")["gpstiles"]):
                    assert said["columns"] == [{"name": "speed", "decimals": 1, "from": 0.0, "to": 102.2}, {"name": "kind", "names": len(NAMES)}, {"name": "depth", "decimals": 0, "from": -500, "to": 500}], said


def test_conditions_choose_points():
    """catches: a condition on values that lets a wrong point into a count, a list, a picture or a tile's sums, or keeps a right one out; a value beside the wrong point in an export"""
    rng, fleet = random.Random(51), Fleet(51, 2500)
    first = min(r[2] for r in fleet.rows)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        pts = fleet.points(td, "all")
        for name, options in FILES.items():
            run("build", "--time-step", STEP, *options, "-o", td / f"{name}.gpt2", pts)
        with Served(*(td / f"{name}.gpt2" for name in FILES)) as server:
            for name, options in FILES.items():
                compare(server, name, fleet.ships() if "--seconds" in options else fleet.ships(STEP, first), rng, 24)


def test_values_survive_merges_and_segments():
    """catches: a merge or a manifest that gives a point another one's value, counts names by the numbers they have in one file, or joins files whose columns differ"""
    rng, fleet = random.Random(52), Fleet(52, 2400)
    grid = ("--grid", f"{START}:{STEP}")
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        # Two parts of all times without one name each, so that a name's number differs from file to file.
        parts = [[r for i, r in enumerate(fleet.rows) if (i % 2 if r[4] not in ("Cargo", "Fähre") else r[4] == "Cargo") == k] for k in range(2)]
        whole, days = fleet.points(td, "all"), []
        for k, rows in enumerate(parts):
            run("build", *grid, "--seconds", "-o", td / f"part{k}.gpt2", fleet.points(td, f"part{k}", rows))
        run("build", *grid, "--seconds", "--by-time", "-o", td / "whole.gpt2", whole)
        run("merge", *grid, "--by-time", "-o", td / "merged.gpt2", td / "part0.gpt2", td / "part1.gpt2")
        assert (td / "merged.gpt2").read_bytes() == (td / "whole.gpt2").read_bytes()
        for day in range(3):
            rows = [r for r in fleet.rows if START + day * DAY <= r[2] < START + (day + 1) * DAY and (r[4] != "Tanker" or day == 1)]
            days += rows
            run("build", *grid, *(("--by-time",) if day == 1 else ()), "-o", td / f"d{day}.gpt2", fleet.points(td, f"d{day}", rows))
        run("manifest", "add", td / "days.gpsm", *(td / f"d{day}.gpt2" for day in range(3)))
        fleet.rows = days
        for step in ("three segments", "with a rollup", "one segment"):
            if step == "with a rollup":
                run("merge", "--rollup", td / "days.gpsm")
            if step == "one segment":
                run("merge", "--compact", td / "days.gpsm")
            run("verify", td / "days.gpsm")
            said = [line for line in run("info", td / "days.gpsm").stdout.splitlines() if line.startswith("column=")]
            assert [line.split()[0] for line in said] == ["column=speed", "column=kind", "column=depth"], said
            with Served(td / "days.gpsm") as server:
                ships = fleet.ships(STEP, START)
                compare(server, "days", ships, rng, 12)
                for i in range(20):
                    spoken, text, more = ask_values(server, "days", ships, rng, i)
                    if i == 4 and more:
                        assert run("count", td / "days.gpsm", *spoken).stdout == text, (step, spoken)
        # Other columns, or none, don't fit.
        rows = [r for r in fleet.rows if r[2] < START + DAY]
        late = [(lon, lat, t + 9 * DAY, *more) for lon, lat, t, *more in rows]
        pts, plain, other = fleet.points(td, "late", late), td / "plain.pts", td / "other.pts"
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "-o", plain, td / "late.csv")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *OPTIONS[:-1], "depth=depth:0:-500..501", "-o", other, td / "late.csv")
        before = (td / "days.gpsm").read_bytes()
        for name, points, words in (("plain", plain, "have points with values and others don't"), ("other", other, "columns")):
            run("build", *grid, "-o", td / f"{name}.gpt2", points)
            for command in (("merge", *grid, "-o", td / "no.gpt2", td / "d0.gpt2", td / f"{name}.gpt2"), ("manifest", "add", td / "days.gpsm", td / f"{name}.gpt2")):
                r = run(*command, ok=False)
                assert r.returncode == 1 and words in r.stderr, (command, r.returncode, r.stderr)
            r = run("build", *grid, "-o", td / "no.gpt2", pts, points, ok=False)
            assert r.returncode == 1 and words in r.stderr, (name, r.returncode, r.stderr)
        assert (td / "days.gpsm").read_bytes() == before and not (td / "no.gpt2").exists()


def test_sums_as_large_as_a_file_can_have():
    """catches: a large sum, or its average, that loses its last digits; a file, a merged one or several together whose numbers could add up to more than 64 bits hold"""
    rng, many = random.Random(60), 70
    far = (2 ** 63 - 1) // many
    columns = {"high": (0, far - 1022, far), "low": (9, -far, 1022 - far)}  # decimals, the least and the largest one, in units of the last decimal
    kinds, text = ("a", "b", "most", "least"), lambda units, decimals: f"{Decimal(units).scaleb(-decimals):f}"
    rows = [(-70 + i / 9, 40 + i / 11, START + 600 * (i % 40) + (0 if i < 40 else 65536), *(rng.choice((low, high, rng.randint(low, high))) for _, low, high in columns.values()), rng.choice(kinds))
            for i in range(many + 1)]
    rows = [(*r[:3], *(v if r[5] in "ab" else high if r[5] == "most" else low for v, (_, low, high) in zip(r[3:5], columns.values())), r[5]) for r in rows]

    def made(td, name, some, of=tuple(columns), ok=True, options=("--grid", f"{START}:2")):
        with open(td / f"{name}.csv", "w", encoding="utf-8") as f:
            f.write("lon,lat,time,high,low,kind\n" + "".join(f"{lon!r},{lat!r},{t},{high},{text(low, 9)},{kind}\n" for lon, lat, t, high, low, kind in some))
        told = [v for c in of for v in ("--value", f"{c}={c}:{columns[c][0]}:{text(columns[c][1], columns[c][0])}..{text(columns[c][2], columns[c][0])}")]
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *told, "--category", "kind=kind", "-o", td / f"{name}.pts", td / f"{name}.csv")
        return run("build", *options, "-o", td / f"{name}.gpt2", td / f"{name}.pts", ok=ok)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        made(td, "whole", rows[:many], options=("--time-step", "60", "--by-time", "--seconds"))
        made(td, "early", rows[:40])
        made(td, "late", rows[40:many])
        run("merge", "--grid", f"{START}:2", "-o", td / "merged.gpt2", td / "early.gpt2", td / "late.gpt2")
        run("manifest", "add", td / "days.gpsm", td / "early.gpt2", td / "late.gpt2")
        with Served(td / "whole.gpt2", td / "merged.gpt2", td / "days.gpsm") as server:
            for name in ("whole", "merged", "days"):
                for column, (decimals, *_) in columns.items():
                    at = 3 + list(columns).index(column)
                    first, last = (f(r[2] for r in rows[:many]) for f in (min, max))
                    begin = first // 9000 * 9000
                    for query, key, groups in (("", None, [("", rows[:many])]), ("&by=kind", "name", [(k, [r for r in rows[:many] if r[5] == k]) for k in sorted(kinds)]),
                                               ("&every=9000", "start", [(t, [r for r in rows[:many] if t <= r[2] < t + 9000]) for t in range(begin, last + 1, 9000)])):
                        want = []
                        for group, mine in groups:
                            units, k = [r[at] for r in mine], len(mine)
                            mean = (2 * abs(sum(units)) * 10 ** 6 + k) // (2 * k) if k else 0
                            want.append([group, str(k), str(k), text(sum(units), decimals)] + ([text(mean if sum(units) >= 0 else -mean, decimals + 6), text(min(units), decimals), text(max(units), decimals)] if k else [""] * 3))
                        path = f"/api/datasets/{name}/values?of={column}{query}"
                        said = list(csv.reader(io.StringIO(server.get(path + "&format=csv")[1].decode())))[1:]
                        assert said == [[http.fmt_utc(r[0]) if key == "start" else r[0], *r[1:]] if key else r[1:] for r in want], (name, column, query, said[:2], want[:2])
                        body = json.loads(server.get(path)[1], parse_float=Decimal)
                        said = [[g.get(key, ""), *(g[w] for w in ("points", "with_value", "sum", "avg", "least", "most"))] for g in body.get("groups", [body])]
                        assert said == [[r[0], *(Decimal(v) if v else None for v in r[1:])] for r in want], (name, column, query, said[:2], want[:2])
                    tile = format_ref.decode_counts(server.get(f"/tiles/{name}/0/0/0.counts?of={column}")[1])
                    assert sum(n * tile["base"] + tile["sums_morton"][cell] for cell, n in tile["nz_morton"].items()) == sum(r[at] for r in rows[:many]), (name, column)
        assert max(sum(r[3] for r in rows[:many]), -sum(r[4] for r in rows[:many])) > 2 ** 63 - 2 ** 17
        # One point more is one too many.
        words = "the values of so many points could add up to more than 64 bits hold"
        for column in columns:
            r = made(td, f"more_{column}", rows, of=(column,), ok=False)
            assert r.returncode == 1 and words + ": give the columns a smaller range" in r.stderr and not (td / f"more_{column}.gpt2").exists(), (r.returncode, r.stderr)
        made(td, "later", rows[40:])
        before = (td / "days.gpsm").read_bytes()
        run("manifest", "add", td / "two.gpsm", td / "early.gpt2")
        two = (td / "two.gpsm").read_bytes()
        for command in (("merge", "--grid", f"{START}:2", "-o", td / "no.gpt2", td / "early.gpt2", td / "later.gpt2"), ("manifest", "add", td / "two.gpsm", td / "later.gpt2")):
            r = run(*command, ok=False)
            assert r.returncode == 1 and words in r.stderr, (command[0], r.returncode, r.stderr)
        assert not (td / "no.gpt2").exists() and (td / "two.gpsm").read_bytes() == two and (td / "days.gpsm").read_bytes() == before


class InShares(Served):
    """The program of the fault tests cuts nearly every question about values into shares for several threads (SHARE_NS in the Makefile); the ordinary one does so only with
    millions of points. (That these threads are there is checked in tests/fault/fault_values.c.) `.log` is what it has written, once it has ended."""

    def __enter__(self):
        self.err = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen([FI_BIN, "serve", "--port", "0", *map(str, self.files)], stdout=subprocess.PIPE, stderr=self.err, text=True)
        self.port = int(re.search(r"127\.0\.0\.1:(\d+)/", self.process.stdout.readline()).group(1))
        return self

    def logged(self, words):
        """Waits until its log says this: a thread of its own writes it, and what isn't written when the program is told to stop never will be."""
        end = time.monotonic() + 30
        while words.encode() not in os.pread(self.err.fileno(), 1 << 20, 0) and time.monotonic() < end:
            time.sleep(0.01)

    def __exit__(self, *_):
        http.stop_server(self.process)
        self.err.seek(0)
        self.log = self.err.read()
        self.err.close()


def test_questions_in_shares():
    """catches: an answer that several threads work out together and that isn't the one that a single thread gives, when many questions come at once; damage that one of these threads finds and the server's log doesn't name"""
    rng, fleet = random.Random(55), Fleet(55, 60000)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        run("build", "--time-step", STEP, "--seconds", "--by-time", "-o", td / "both.gpt2", fleet.points(td, "all"))
        for day in range(3):
            pts = fleet.points(td, f"day{day}", [r for r in fleet.rows if START + day * DAY <= r[2] < START + (day + 1) * DAY])
            run("build", "--grid", f"{START}:{STEP}", "-o", td / f"day{day}.gpt2", pts)
        run("manifest", "add", td / "days.gpsm", *(td / f"day{day}.gpt2" for day in range(3)))
        files, paths, few = [td / "both.gpt2", td / "days.gpsm"], [], rng.sample(fleet.ships(), 300)
        for i in range(300):
            name, window, where = files[i % 2].stem, some_window(rng, few), some_conditions(rng, few)[0]
            query = [window and "t0=%d&t1=%d" % window, i % 3 and "where=" + quote(where, safe=""), i % 7 and "of=" + rng.choice(("speed", "depth"))]
            if i % 5 == 4:
                zoom, ship = rng.randrange(5), rng.choice(few)
                paths.append(f"/tiles/{name}/{zoom}/{ship.x >> 32 - zoom}/{ship.y >> 32 - zoom}.counts?" + "&".join(filter(None, query)))
            else:
                query += [some_place(rng, few)[0], ("", "by=kind", f"every={rng.choice((1800, 7000, DAY))}")[i % 4 % 3]]
                paths.append(f"/api/datasets/{name}/values?" + "&".join(filter(None, query)))
        with Served(*files) as alone, InShares(*files) as shares, ThreadPoolExecutor(20) as pool:  # a server works on 4 of them, and 16 may wait
            for path, want, got in zip(paths, pool.map(alone.get, paths), pool.map(shares.get, paths)):
                assert got[1] == want[1], (path, want[1][:300], got[1][:300])
        # One byte is wrong, each time in another block of the values in the order of their places.
        right = (td / "both.gpt2").read_bytes()
        begin, size = next(struct.unpack_from("<QQ", right, at + 8) for at in range(408, 504, 24) if right[at : at + 4] == b"VALS")
        for i in range(6):
            wrong = bytearray(right)
            wrong[begin + size * (20 + 4 * i) // 100] ^= 16
            (td / "wrong.gpt2").write_bytes(wrong)
            with InShares(td / "wrong.gpt2") as server:
                server.get("/api/datasets/wrong/values?of=speed&by=kind&where=depth:-400..400", 500)
                server.logged("route=values")
            assert re.search(r'route=values dataset=wrong .*detail="gpt2: a block of values: CRC-32 mismatch', server.log), (i, server.log)


def test_import_says_what_it_left_out():
    """catches: a field that import drops, rounds or can't read without a word; a name too many cut off in silence; a file left behind by an import that failed"""
    fleet = Fleet(53, 1500)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        fleet.points(td, "all")
        lines = [line for line in fleet.said.splitlines() if line.startswith("column=")]
        for line, (column, at) in zip(lines, (("speed", 3), ("kind", 4), ("depth", 5))):
            found = collections.Counter("" if column == "kind" and r[at] else "none" if column == "kind" else number(r[at], column)[1] for r in fleet.rows)
            said = dict(word.split("=") for word in line.split())
            want = {"column": column, "none": found["none"], "unreadable": found["unreadable"]}
            want |= {"names": len(NAMES)} if column == "kind" else {"outside": found["outside"], "rounded": found["rounded"]}
            assert said == {k: str(v) for k, v in want.items()}, (line, found)
        assert len(lines) == 3, fleet.said
        out, source = td / "no.pts", td / "all.csv"
        places = ("--lon-col", "lon", "--lat-col", "lat", "--time-col", "time")
        for options, code, words in (
            ((*places, "--category", f"kind=type:{len(NAMES) - 1}"), 1, "names"),
            ((*places, "--strict", "--value", "speed=SOG:1:0..102.2"), 1, ""),
            ((*places, "--value", "speed=SOG:1:0..102.2", "--value", "speed=depth"), 2, "speed"),
            ((*places, "--value", "Speed=SOG"), 2, "Speed"),
            ((*places, "--value", "speed=SOG:10"), 2, "speed"),
            ((*places, "--value", "speed=SOG:1:5..1"), 2, "speed"),
            ((*places, "--value", "speed=SOG:1:0...5"), 2, "want a range LOW..HIGH"),
            ((*places, "--value", "speed"), 2, "speed"),
            ((*places, "--category", "kind=type:1048576"), 2, "kind"),
            ((*places, "--value", "a=SOG", "--value", "b=SOG", "--value", "c=SOG"), 2, "take 96 bits, and there is room for 64"),
            ((*places, "--value", "speed=Speed"), 2, "not found in header"),
            (("--lon-col", "lon", "--lat-col", "lat", "--value", "speed=SOG"), 2, "time"),
        ):
            r = run("import", *options, "-o", out, source, ok=False)
            assert r.returncode == code and words in r.stderr and r.stderr, (options, r.returncode, r.stderr)
            assert not out.exists() and not [p for p in td.iterdir() if "tmp" in p.name], (options, list(td.iterdir()))


def as_double(text, column):
    """What a program that has read the field itself would send."""
    return {"none": float("nan"), "unreadable": float("inf")}[number(text, column)[1]] if number(text, column)[1] in ("none", "unreadable") else float(text)


def import_records(folder, out, records, names, *options, late=True):
    """Pipes the records, and writes the list of names only when all of them have gone."""
    listed = folder / "names.txt"
    listed.write_text("no names yet\n")
    job = subprocess.Popen([http.BIN, "import", *options, "--names", listed, "-o", out, "/dev/stdin"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        job.stdin.write(records)
        job.stdin.flush()
        listed.write_bytes(names)
        said, why = job.communicate(timeout=60)
    except BrokenPipeError:  # it was refused before it read anything
        said, why = b"", job.stderr.read()
        job.wait(60)
    return job.returncode, said.decode(), why.decode()


def test_raw_records_give_what_their_text_gives():
    """catches: a value taken from the field beside it; a double that becomes the neighbor of its text's number; the names of one category given to the other, or read before
    they are all there; a list with too few names, or one twice, that nobody complains about"""
    rng, fleet = random.Random(59), Fleet(59, 4000)
    numbers, records = {}, bytearray()
    for lon, lat, t, speed, kind, depth in fleet.rows:
        if kind:
            numbers.setdefault(kind, len(numbers) + 1)
        records += struct.pack("<ddqdddd", lon, lat, t, as_double(depth, "depth"), rng.uniform(-1e300, 1e300), numbers.get(kind, 0), as_double(speed, "speed"))
    names = "\n".join(numbers).encode()
    options = ("--raw", "56", "--value", "speed=7:1:0..102.2", "--category", "kind=6", "--value", "depth=4:0:-500..500")
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        want, got = fleet.points(td, "text"), td / "raw.pts"
        for text in (names + b"\n\n", names + b"\n", names, names.replace(b"\n", b"\r\n") + b"\r\n\r\n"):
            code, said, why = import_records(td, got, records, text, *options)
            assert (code, why) == (0, "") and said == fleet.said, (code, said, why, fleet.said)
            assert got.read_bytes() == want.read_bytes()
            got.unlink()
        last = list(numbers)[-1]
        twice = ("--raw", "56", "--category", "kind=6", "--category", "more=6")
        for some, text, code, words in (
            (options, "\n".join(list(numbers)[:-1]).encode(), 1, f"column kind has {len(numbers) - 1} names, and a record the number {len(numbers)}"),
            (options, names + b"\n" + last.encode(), 1, "column kind has this name already"),
            (options, names + b"\n\none more", 1, "there is no --category for this name"),
            (options, names + b"\n\t", 1, "want a name of 1 to 200 bytes"),
            (options, names + b"\n\xff", 1, "want a name of 1 to 200 bytes"),
            (twice, names, 1, "column more has 0 names, and a record the number"),
            (("--raw", "56", "--category", f"kind=6:{len(numbers) - 1}"), names, 1, f"more than {len(numbers) - 1} names"),
            (("--raw", "56", "--value", "speed=7"), names, 2, "--names"),
            (("--raw", "52", *options[2:]), names, 2, "--raw"),
            (("--raw", "520", *options[2:]), names, 2, "--raw"),
            (("--raw", "48", *options[2:]), names, 2, "speed"),
            (("--raw", "56", "--category", "kind=3"), names, 2, "kind"),
            (("--raw", "56", "--category", "kind=type"), names, 2, "kind"),
            (("--raw", "56", "--category", "kind=6", "--value", "far=7:9:0..4.2", "--value", "near=7:0:0..5"), names, 0, ""),
            (("--raw", "56", "--category", "kind=6", "--value", "far=7:9:2251800..2251801"), names, 2, "a double can't tell such large numbers with 9 decimals apart"),
        ):
            got_code, said, why = import_records(td, got, records, text, *some)
            assert got_code == code and words in why and bool(why) == bool(code), (some, text[-40:], got_code, why)
            assert got.exists() == (code == 0) and not [p for p in td.iterdir() if "tmp" in p.name], (some, list(td.iterdir()))
            got.unlink(missing_ok=True)
        (td / "records.bin").write_bytes(records)
        for some, words in (((*options, "-o", got, td / "records.bin"), "--names"), ((*options, "--names", td / "none.txt", "-o", got, td / "records.bin"), "none.txt"),
                            (("--lon-col", "lon", "--lat-col", "lat", "--names", td / "names.txt", "-o", got, td / "text.csv"), "--names")):
            r = run("import", *some, ok=False)
            assert r.returncode != 0 and words in r.stderr and not got.exists(), (some, r.returncode, r.stderr)
        listed, link = td / "names.txt", td / "link.txt"
        listed.write_bytes(names)
        link.symlink_to(listed)
        for out in (listed, link, td / "x" / ".." / "names.txt"):  # an import that writes over the list it reads
            (td / "x").mkdir(exist_ok=True)
            r = run("import", *options, "--names", listed, "-o", out, td / "records.bin", ok=False)
            assert r.returncode == 2 and "it is also an input file" in r.stderr and listed.read_bytes() == names and link.is_symlink(), (out, r.returncode, r.stderr)
            assert not [p for p in td.iterdir() if "tmp" in p.name], list(td.iterdir())


def test_a_file_is_what_its_length_says():
    """catches: points without times refused, or read as something else, because their first bytes happen to be the head of a file with values"""
    rng = random.Random(62)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        data = Fleet(62, 40).points(td, "ships").read_bytes()[:60] + rng.randbytes(8 * 5000 - 60)
        (td / "codes.pts").write_bytes(data)
        run("build", "-o", td / "codes.gpt2", td / "codes.pts")
        assert format_ref.decode_gpt2((td / "codes.gpt2").read_bytes())["codes"] == sorted(struct.unpack("<5000Q", data))
        r = subprocess.run([http.BIN, "build", "-o", td / "x.gpt2", "/dev/stdin"], input=data, capture_output=True, timeout=60)  # nobody knows how long a pipe is
        assert r.returncode == 1 and b"must come from a file, not from a pipe" in r.stderr and not (td / "x.gpt2").exists(), r


def test_failing_commands_leave_nothing_behind():
    """catches: after a read, a write or an allocation that failed: an answer that isn't the right one, half a file under its final name, the good one before it gone, a temporary file that stays, or a
    healthy file that is called corrupt"""
    rng, fleet = random.Random(56), Fleet(56, 3000)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        parts = [fleet.points(td, f"part{k}", fleet.rows[k::2]) for k in range(2)]
        files = [pts.with_suffix(".gpt2") for pts in parts]
        for pts, out in zip(parts, files):
            run("build", "--grid", f"{START}:{STEP}", "--seconds", "--by-time", "-o", out, pts)
        (td / "records.bin").write_bytes(b"".join(struct.pack("<ddqdd", lon, lat, t, i % 90, i % 3 + 1) for i, (lon, lat, t, *_) in enumerate(fleet.rows)))
        (td / "names.txt").write_text("Cargo\nTanker\nTug\n")
        commands = [
            ("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", *OPTIONS, "-o", "OUT", td / "part0.csv"),
            ("import", "--raw", "40", "--value", "speed=4:1:0..102.2", "--category", "kind=5", "--names", td / "names.txt", "-o", "OUT", td / "records.bin"),
            ("build", "--time-step", STEP, "--seconds", "--by-time", "-o", "OUT", *parts),
            ("merge", "--by-time", "-o", "OUT", *files),
            ("count", files[0], "--where", "kind:Cargo,Tanker;speed:0.5..", "--of", "depth", "--by", "kind"),
            ("count", files[0], "--bbox", "-170,-80,170,80", "--of", "speed", "--every", STEP),
            *(("count", files[0], "--bbox", "-170,-80,170,80", "--t0", START + STEP // 3, "--t1", START + 9 * STEP // 2, *of) for of in ((), ("--of", "speed"))),  # these read the index of times
            ("verify", files[0]),
        ]

        def ask(i, fault, old=None):
            """Runs command i in a folder of its own, with a file there already or not: (exit code, what it printed, its words on stderr, the folder afterwards)"""
            with tempfile.TemporaryDirectory(dir=td) as folder:
                out = pathlib.Path(folder) / "out"
                if old is not None:
                    out.write_bytes(old)
                r = subprocess.run([FI_BIN, *(str(out if a == "OUT" else a) for a in commands[i])], capture_output=True, text=True, timeout=120,
                                   env=dict(os.environ, GPSTILES_FAULT=fault, GPSTILES_FORCE_1THREAD="1"))  # in one thread the n-th call is the same one each time
                return r.returncode, r.stdout, r.stderr, {f.name: f.read_bytes() for f in pathlib.Path(folder).iterdir()}

        jobs, right = [], []
        for i, command in enumerate(commands):
            code, said, words, made = ask(i, "count")
            calls = {name: int(n) for name, n in re.findall(r"\b([a-z_]+)=([0-9]+)", words[words.index("FI_COUNTS"):])}
            assert code == 0 and list(made) == (["out"] if "OUT" in command else []) and calls["alloc"] and calls["pread"], (command, code, words)
            right.append((said, made))
            for name, action, why in (("alloc", "enomem", "memory"), ("pread", "eio", "Input/output error|read error"), ("write", "enospc", "No space left on device"), ("fsync_file", "eio", "Input/output error"),
                                      ("rename", "eio", "Input/output error"), ("tmpfile", "enospc", "No space left on device")):
                some = {1, 2, 3, calls[name] // 2, calls[name] - 1, calls[name], *(rng.randint(1, max(1, calls[name])) for _ in range(6))}
                if name == "pread" and calls[name] <= 100:  # a question reads some pieces of the file only once
                    some = range(1, calls[name] + 1)
                jobs += [(i, f"{name}:{n}:{action}", why, b"the good one before" if rng.random() < 0.5 else None) for n in sorted(some) if 0 < n <= calls[name]]
        failed, spared = collections.Counter(), collections.Counter()
        with ThreadPoolExecutor(8) as pool:
            for (i, fault, why, old), (code, said, words, made) in zip(jobs, pool.map(lambda job: ask(job[0], job[1], job[3]), jobs)):
                about = (commands[i], fault, old, code, said[:300], words)
                if code == 0:  # it could do without: for instance without some of its looks at what each way to the answer would cost
                    before = {} if old is None else {"out": old}
                    assert (said, made) == (right[i][0], right[i][1] or before) and words == "" and (fault.startswith("alloc") or commands[i][0] == "count"), about
                    spared[i] += fault.startswith("pread")
                    continue
                failed[i, fault.partition(":")[0]] += 1
                assert code == 1 and re.search(why, words) and words.count("\n") == 1 and not re.search("corrupt|broken|damaged|mismatch", words), about
                assert made == ({} if old is None else {"out": old}), (about, {k: len(v) for k, v in made.items()})
        for i, command in enumerate(commands):
            assert failed[i, "alloc"] and failed[i, "pread"] > 3 * spared[i] and (failed[i, "write"] and failed[i, "rename"] or "OUT" not in command), (command, failed, spared)


PAIRS, EAST, NORTH = 33500, 0x9A000001, 0x52000000


def lon(x):
    return (x + 0.5) / 2**32 * 360 - 180


def lat(y):
    return math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (y + 0.5) / 2**32))))


def pairs_of_neighbors(folder, *options, name="pairs", seconds=range(PAIRS)):
    """A pair of neighbors each second, each one a row further south. If a polygon's border goes down between the two, its points lie in as many pieces of the file as there are pairs."""
    records = bytearray()
    for i in seconds:
        for x in (EAST - 1, EAST):
            assert rules.world_x_point(lon(x)) == x and rules.world_y(lat(NORTH + i)) == NORTH + i
            records += struct.pack("<ddqd", lon(x), lat(NORTH + i), START + i, i % 100)
    (folder / f"{name}.bin").write_bytes(records)
    run("import", "--raw", 32, "--value", "speed=4:1:0..102.2", "-o", folder / f"{name}.pts", folder / f"{name}.bin")
    run("build", *(() if "--grid" in options else ("--time-step", 1)), *options, "-o", folder / f"{name}.gpt2", folder / f"{name}.pts")
    return folder / f"{name}.gpt2"


def between(west, east):
    """A polygon around all pairs, or if its right side goes down between the neighbors, around half of the points"""
    a, b, c, d = (f"{v:.17g}" for v in (lon(west), lat(NORTH + PAIRS + 100), lon(east), lat(NORTH - 100)))
    return f"{a},{b},{c},{b},{c},{d},{a},{d}"


def test_exports_of_a_polygon_have_one_limit():
    """catches: a polygon that is allowed more rows just because their values are wanted, too; rows that never come because the polygon turns out to be too much work when the answer has begun"""
    both, half, export = "poly=" + between(EAST - 500, EAST + 500), "poly=" + between(EAST - 500, EAST - 1), "/api/datasets/pairs/export.csv?"
    when = f"&t0={START + 100}&t1={START + 109}"
    with tempfile.TemporaryDirectory() as td, Served(pairs_of_neighbors(pathlib.Path(td), "--by-time")) as server:
        for more in ("", "&include_values=1", "&where=speed:0..", "&where=speed:0..99&include_values=1&include_time=1"):
            for limit in ("", "&limit=65537"):
                assert server.get(export + both + more + limit, 422)[1] == b"422 polygon export exceeded budget; pass a smaller limit\n", (more, limit)
            headers, body = server.get(export + both + more + "&limit=65536")
            headers = {k.lower(): v for k, v in headers.items()}
            assert (headers["x-total-points"], headers["x-rows"], body.count(b"\n")) == (str(2 * PAIRS), "65536", 65537), (more, headers)
            for window in ("", when):
                words = server.get(export + half + more + window, 422)[1]
                assert words.startswith(b"422 ") and (not more or b"smaller area\n" in words or b"interval limit" in words), (more, window, words)
        assert server.get(export + both + "&where=speed:5&limit=1000000")[1].count(b"\n") == 1 + 2 * PAIRS // 100
        # In the order of time the same polygon is little work.
        got = server.json(f"/api/datasets/pairs/values?{half}{when}&of=speed&where=speed:0..")
        assert (got["points"], got["least"], got["most"], got["sum"]) == (10, 0, 9, 45), got


def test_too_much_work_is_refused():
    """catches: a question that keeps a server busy for minutes, or that gets an answer from a part of the points; a small question that is refused because of how its points are found; limits for one's own command"""
    box, poly = f"{lon(EAST - 500):.17g},-85,{lon(EAST - 1):.17g},85", between(EAST - 500, EAST - 1)
    much = "422 that is too much work for one question: ask for a smaller area"
    some, most = (f"&t0={START}&t1={START + n - 1}" for n in (100, PAIRS - 1))
    with tempfile.TemporaryDirectory() as td:
        file, plain = pairs_of_neighbors(pathlib.Path(td), "--by-time"), pathlib.Path(td) / "plain"
        plain.mkdir()
        # The program of the fault tests has lower limits (INTERVALS_MOST and MEASURE_MOST in the Makefile).
        for server, options in ((InShares(file), ()), (InShares(pairs_of_neighbors(plain)), ("plain",))):
            with server:
                for path, status, told in (
                    (f"values?bbox={box}&of=speed", 422, much + "\n"),
                    (f"values?bbox={box}&every=3600", 422, much + " or a shorter time, or build the file with --by-time\n"),
                    (f"count?bbox={box}&where=speed:0..", 422, much + "\n"),
                    (f"count?bbox={box}", 200, PAIRS),
                    (f"values?bbox={box}&of=speed" + some, 422 if options else 200, much + " or a shorter time, or build the file with --by-time\n" if options else 100),
                    (f"values?poly={poly}&of=speed" + most, 422, much + " or a shorter time, or build the file with --by-time\n"),
                    (f"values?poly={poly}&of=speed" + some, 422 if options else 200, much + " or a shorter time, or build the file with --by-time\n" if options else 100),
                ):
                    body = server.get("/api/datasets/pairs/" + path, status)[1].decode()
                    got = body if status != 200 else json.loads(body).get("points", json.loads(body).get("count"))
                    assert got == told, (options, path[:80], got, told)
        for place in (("--bbox", box), ("--poly", poly)):
            r = subprocess.run([FI_BIN, "count", file, *place, "--of", "speed", "--t0", str(START), "--t1", str(START + PAIRS - 2)], capture_output=True, text=True, timeout=120)
            assert r.returncode == 0 and re.search(rf"\b{PAIRS - 1:,}|\b{PAIRS - 1}\b", r.stdout), (place[0], r.stdout, r.stderr)


def all_at_once(port, paths):
    """The answers to requests that come in the same moment: [(status, head, body)]"""
    asked = [socket.create_connection(("127.0.0.1", port), timeout=120) for _ in paths]
    for s, path in zip(asked, paths):
        s.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n".encode())
    answers = []
    for s in asked:
        with s, s.makefile("rb") as f:
            head, _, body = f.read().partition(b"\r\n\r\n")
        answers.append((int(head.split()[1]), head, body))
    return answers


def test_tiles_of_chosen_points_leave_workers_for_others():
    """catches: the tiles of a map with conditions that keep every worker busy, so that nobody else gets an answer; or some of them refused because a map asks for so many at once; so many that wait
    that there is no connection left for anybody else, or metrics that count them among the quick questions"""
    def numbers(server, name, label):  # of the quick answers, and of those that count
        text = server.get("/metrics")[2].decode()
        return tuple(int(re.search(rf'gpstiles_{name}{{{label}="{which}"}} (\d+)', text)[1]) for which in ("api", "count"))

    def busy(server):
        return numbers(server, "workers_busy", "pool")
    with tempfile.TemporaryDirectory() as td:
        file = pairs_of_neighbors(pathlib.Path(td))
        with slowly.Server(file, extra=("--cache-mib", 0, "--workers", 8), fault="pread:1:slow:sticky", files=192) as server, ThreadPoolExecutor(30) as pool:
            ends = [f".png?where=speed:{i}.." if i % 2 else f".counts?of=speed&t0={START}&t1={START + 20000 + i}" for i in range(30)]
            asked = [pool.submit(server.get, "/tiles/pairs/0/0/0" + end) for end in ends]
            end, seen = time.monotonic() + 30, set()
            while (0, 6) not in seen and time.monotonic() < end and not all(a.done() for a in asked):
                seen.add(busy(server))
            assert server.get("/tiles/pairs/0/0/0.png")[0] == 200
            while not all(a.done() for a in asked):
                seen.add(busy(server))
            assert max(seen) == (0, 6) and [a.result()[0] for a in asked] == [200] * 30, (seen, [a.result()[0] for a in asked])
            points = [int(a.result()[1]["x-points"]) for a in asked]
            assert points == [2 * sum(k % 100 >= i for k in range(PAIRS)) if i % 2 else 2 * (20001 + i) for i in range(30)], points
            # With so few files there are 128 connections, and so many questions may be there: 6 tiles are drawn and 90 wait. What is more than that is told so at once. Others still find a
            # connection and a worker.
            many, waiting = pool.submit(all_at_once, server.port, [f"/tiles/pairs/0/0/0.png?where=speed:{i % 90}.." for i in range(110)]), set()
            while not many.done():
                waiting.add(numbers(server, "queue_depth", "queue"))
                assert server.get("/tiles/pairs/0/0/0.png")[0] == 200
            said = collections.Counter((status, b"" if status == 200 else body, b"\r\nRetry-After: 1\r\n" in head) for status, head, body in many.result())
            refused = said.pop((503, b"503 too many questions at once\n", True), 0)
            assert 0 < refused <= 14 and said == {(200, b"", False): 110 - refused}, (refused, said)
            assert max(waiting)[1] > 0 and all(quick == 0 and tiles <= 90 for quick, tiles in waiting), waiting


def damage_the_last_value(path):
    """A wrong bit in the last block of the last column"""
    whole = bytearray(path.read_bytes())
    begin, size = next(struct.unpack_from("<QQ", whole, at + 8) for at in range(408, 504, 24) if whole[at : at + 4] == b"VALS")
    whole[begin + size - 9] ^= 1
    path.write_bytes(whole)


def test_an_export_ends_when_its_file_turns_out_to_be_damaged():
    """catches: rows that are sent on and on although the file is known to be damaged by now, so that the client has to throw them all away; or an end as if they were all right"""
    rng, n, record = random.Random(62), 250_000, struct.Struct("<ddqdd")
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        (td / "ships.bin").write_bytes(b"".join(record.pack(rng.uniform(-170, 170), rng.uniform(-80, 80), START + i % DAY, i % 100, i % 1000 - 500) for i in range(n)))
        run("import", "--raw", record.size, "--value", "speed=4:1:0..102.2", "--value", "depth=5:0:-500..500", "-o", td / "ships.pts", td / "ships.bin")
        run("build", "--time-step", STEP, "-o", td / "ships.gpt2", td / "ships.pts")
        damage_the_last_value(td / "ships.gpt2")
        with slowly.Server(td / "ships.gpt2") as server, socket.socket() as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
            s.connect(("127.0.0.1", server.port))
            s.sendall(b"GET /api/datasets/ships/export.csv?bbox=-180,-85,180,85&where=speed:0..&include_time=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
            got = bytearray(s.recv(16384))
            assert got.startswith(b"HTTP/1.1 200 OK") and b"\r\nX-Rows: %d\r\n" % n in got, got[:600]
            question = server.get("/api/datasets/ships/values?where=depth:-400..400")[::2]  # the rows on their way are chosen by other values, which are right
            assert question == (500, b"500 corrupt dataset\n"), question
            while chunk := s.recv(1 << 20):
                got += chunk
            # About 50 bytes for each row, and at most 4 MB of them may already have been on their way.
            assert not got.endswith(b"\r\n0\r\n\r\n") and got.count(b"Z\n") < n / 2, (len(got), got.count(b"Z\n"), bytes(got[-80:]))
            assert server.get("/healthz")[0] == 503


def test_nobody_works_for_an_answer_that_is_thrown_away():
    """catches: long questions about a file that is known to be damaged, worked out to the end and then thrown away"""
    fleet = Fleet(58, 3000)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        run("build", "--time-step", STEP, "-o", td / "ships.gpt2", fleet.points(td, "all"))
        half = zoning.feature([[[(-179, -84), (1, -84), (1, 84), (-179, 84)]]], nr=1, title="half of the world")
        run("zones", td / "ships.gpt2", zoning.zones_file(td, "areas", [half], "--id", "nr", "--name", "title")[0])
        damage_the_last_value(td / "ships.gpt2")
        first = min(r[2] for r in fleet.rows)
        of_a_day = f"/api/datasets/ships/zonal?zones=areas&t0={first + 10 * STEP}&t1={first + 154 * STEP - 1}"

        def reads(server):
            return int(re.search(r"\ngpstiles_chunk_reads_total (\d+)", server.get("/metrics")[2].decode())[1])
        with slowly.Server(td / "ships.gpt2", extra=("--cache-mib", 0)) as server:
            values, box, table = "/api/datasets/ships/values?of=depth&by=kind", "bbox=-180,-85,180,85", td / "ships.gpt2.areas.gpzt"
            assert server.get(of_a_day)[0] == 200
            wrong = bytearray(table.read_bytes())
            wrong[-400:] = bytes(400)  # its last rows. The reads below are those of the data: but whoever asks the table says something else
            table.write_bytes(wrong)
            status, _, words = server.get(of_a_day)
            assert status == 500 and b"corrupt dataset" not in words, (status, words)
            before = reads(server)
            assert server.get(values)[::2] == (500, b"500 corrupt dataset\n") and reads(server) > before
            for path in (values, of_a_day, "/api/datasets/ships/values?every=86400", f"/api/datasets/ships/count?{box}&where=speed:1..", f"/api/datasets/ships/export.csv?{box}&where=speed:1..",
                         "/tiles/ships/0/0/0.png?where=speed:1..", "/tiles/ships/0/0/0.counts?of=speed"):
                before = reads(server)
                assert server.get(path)[::2] == (500, b"500 corrupt dataset\n") and reads(server) == before, (path, before, reads(server))


def test_answers_with_conditions_are_kept_like_others():
    """catches: an answer about some points taken for one about others, or kept for good though the data can change; a browser that gets it all again although nothing has changed"""
    fleet = Fleet(61, 600)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        run("build", "--time-step", STEP, "-o", td / "ships.gpt2", fleet.points(td, "all"))
        with Served(td / "ships.gpt2") as server:
            def ask(path, **more):
                status, headers, body = http.http_req(server.port, path, headers=more)[:3]
                return status, {k.lower(): v for k, v in dict(headers).items()}, body
            version = server.json("/api/datasets")["datasets"][0]["v"]
            data, tags = "/api/datasets/ships", set()
            for path, pinned in ((data + "/values?of=speed", "&snapshot="), (data + "/values?of=depth", "&snapshot="), (data + "/values?of=speed&where=kind:Cargo", "&snapshot="),
                                 (data + "/values?of=speed&by=kind", "&snapshot="), (data + "/values?of=speed&by=kind&format=csv", "&snapshot="), ("/tiles/ships/0/0/0.counts?of=speed", "&v="),
                                 ("/tiles/ships/0/0/0.counts?of=depth", "&v="), ("/tiles/ships/0/0/0.counts?of=speed&where=kind:Cargo", "&v="), ("/tiles/ships/0/0/0.counts?where=kind:Cargo", "&v="),
                                 ("/tiles/ships/0/0/0.counts?where=speed:0..", "&v="), ("/tiles/ships/0/0/0.png?where=kind:Cargo", "&v="), ("/tiles/ships/0/0/0.png?where=kind:Tanker", "&v=")):
                loose, kept = ask(path), ask(path + pinned + version)
                tag = loose[1]["etag"]
                assert loose[0] == kept[0] == 200 and loose[2] == kept[2] and tag == kept[1]["etag"] and tag not in tags, (path, loose[1], kept[1])
                assert loose[1]["x-snapshot"] == kept[1]["x-snapshot"] == version and "no-cache" in loose[1]["cache-control"] and "immutable" in kept[1]["cache-control"], (path, loose[1], kept[1])
                for address, whole in ((path, loose), (path + pinned + version, kept)):
                    again = ask(address, **{"If-None-Match": tag})
                    assert again[0] == 304 and again[2] == b"" and again[1]["etag"] == tag and again[1]["x-snapshot"] == version, (address, again)
                    assert again[1]["cache-control"] == whole[1]["cache-control"], (address, again[1], whole[1])
                    assert ask(address, **{"If-None-Match": '"0000000000000000-0000000000000000"'})[::2] == (200, loose[2]), address
                tags.add(tag)


def test_wrong_questions_about_values():
    """catches: a question that the data can't answer answered all the same, or refused with a wrong status or without saying what is wrong with it"""
    fleet = Fleet(54, 400)
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        pts = fleet.points(td, "all")
        run("build", "--time-step", STEP, "-o", td / "ships.gpt2", pts)
        run("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "-o", td / "p.pts", td / "all.csv")
        run("build", "--time-step", STEP, "-o", td / "plain.gpt2", td / "p.pts")
        run("import", "--lon-col", "lon", "--lat-col", "lat", "-o", td / "u.pts", td / "all.csv")
        run("build", "--format", "v1", "-o", td / "old.gpt", td / "u.pts")
        with Served(td / "ships.gpt2", td / "plain.gpt2", td / "old.gpt") as server:
            for path, status, words in (
                ("ships/values?of=color", 400, "of: the points have no column 'color'"),
                ("ships/values?by=speed", 400, "by: the points have no column of names 'speed'"),
                ("ships/values?by=kind&every=3600", 400, "ask for one of them"),
                ("ships/values?by=color&every=3600&snapshot=0123456789abcdef", 400, "ask for one of them"),
                ("ships/values?every=0", 400, "every must be a whole number of seconds"),
                ("ships/values?every=1", 400, "more than 65536 spans of time"),
                ("ships/values?every=68719476737", 400, "every: more than 68719476736 seconds"),
                ("ships/values?of=Speed!", 400, "of: the points have no column 'Speed!'"),
                ("ships/values?of=" + "a" * 33, 400, "of and by must each be one column's name"),
                ("ships/values?where=", 400, "where wants COLUMN:VALUE"),
                ("ships/values?where=speed", 400, "where"),
                ("ships/values?where=color:red", 400, "the points have no column 'color'"),
                ("ships/values?where=kind:Submarine", 400, "no point has the name 'Submarine'"),
                ("ships/values?where=kind:" + "%C3%A9" * 40, 400, f"no point has the name '{'é' * 30}'\n"),
                ("ships/values?of=%0Aspeed%1B", 400, "no column '?speed?'"),
                ("ships/values?where=depth:9e9..5e9", 400, "'9e9..5e9' is no number"),
                ("ships/values?where=speed:fast", 400, "'fast' is no number"),
                ("ships/values?where=speed:5..1", 400, "'5..1' is no number"),
                ("ships/values?where=speed:1;speed:2", 400, "speed is there twice"),
                ("ships/values?where=speed:1&where=speed:2", 400, "where is given more than once"),
                ("ships/values?where=" + "a" * 1001, 400, "where is too long"),
                ("ships/values?where=kind:%25zz", 400, "can't be a name"),
                ("ships/values?bins=64", 400, "unknown parameter: values takes bbox or poly, of, by, limit or every, "),
                *((f"ships/values?{q}", 400, "limit must be a whole number from 1 to 65536: so many of the names of by=\n") for q in ("limit=5", "by=kind&limit=0", "by=kind&limit=65537", "by=kind&limit=5&limit=6", "every=3600&limit=5")),
                ("ships/values?format=xml", 400, "format must be json or csv"),
                ("ships/values?bbox=1,2,3", 400, ""),
                ("ships/values?t0=5", 400, ""),
                ("ships/values?t0=5&t1=4", 400, ""),
                ("ships/values?snapshot=0123456789abcdef", 409, "the dataset's version is now"),
                ("ships/histogram?bins=64&bbox=1,2,3,4&where=speed:1", 400, "unknown parameter"),
                ("plain/values?of=speed", 400, "the points of this dataset have no values"),
                ("plain/count?bbox=-180,-85,180,85&where=speed:1", 400, "the points of this dataset have no values"),
                ("plain/export.csv?bbox=-180,-85,180,85&include_values=1", 400, "the points of this dataset have no values"),
                ("old/values", 400, "the points of this dataset have no values"),
            ):
                body = server.get(f"/api/datasets/{path}", status)[1].decode()
                assert words in body and body.startswith(f"{status} ") and body.endswith("\n"), (path, body)
            for path, words in (("0/0/0.counts?of=color", "of: the points have no column 'color'"), ("0/0/0.png?of=speed", "unknown parameter"), ("0/0/0.png?where=kind:Submarine", "no point has the name")):
                assert words in server.get(f"/tiles/ships/{path}", 400)[1].decode(), path
            # A condition has 1,000 bytes at most, counted once its %XX are read. A plus stands for a space, as in every form on the web.
            long = "speed:" + "1..2," * 198 + "1..2"
            assert len(long) == 1000
            count = lambda where, status=200: server.get("/api/datasets/ships/count?bbox=-180,-85,180,85&where=" + where, status)[1]  # noqa: E731
            some = sum(s.speed is not None and 1 <= s.speed <= 2 for s in fleet.ships())
            assert some > 5 and json.loads(count(long))["count"] == json.loads(count("%73peed%3A" + long[6:]))["count"] == some
            assert count(long[:-1] + "02", 400) == count("%73peed%3A" + long[6:-1] + "02", 400) == b"400 where is too long (1000 bytes at most)\n"
            for where, name in (("+", " "), ("%20", " "), ("Ro%2BRo", "Ro+Ro")):
                assert json.loads(count("kind:" + where))["count"] == sum(s.kind == name for s in fleet.ships()) > 5, where
            assert count("kind:Ro+Ro", 400) == b"400 where: no point has the name 'Ro Ro'\n"
            # What can be answered without values is.
            assert server.json("/api/datasets/plain/values")["points"] == len(fleet.rows)
            assert sum(g["points"] for g in server.json("/api/datasets/plain/values?every=86400")["groups"]) == len(fleet.rows)
            assert "columns" not in next(d for d in server.json("/api/datasets")["datasets"] if d["id"] == "plain")
            # The same question gets the same bytes and an unchanging answer only for the version it names.
            version = next(d for d in server.json("/api/datasets")["datasets"] if d["id"] == "ships")["v"]
            pinned, loose = (server.get("/api/datasets/ships/values?of=speed" + end) for end in (f"&snapshot={version}", ""))
            assert pinned[1] == loose[1] and "immutable" in str(pinned[0]) and "immutable" not in str(loose[0]) and "no-cache" in str(loose[0]), (pinned[0], loose[0])
            tag = {k.lower(): v for k, v in loose[0].items()}["etag"]
            assert http.http_req(server.port, "/api/datasets/ships/values?of=speed", headers={"If-None-Match": tag})[0] == 304
        # What is wrong is told in one line, whatever the names of files and columns have in them.
        whole = bytearray((td / "ships.gpt2").read_bytes())
        begin, size = next(struct.unpack_from("<QQ", whole, at + 8) for at in range(408, 504, 24) if whole[at : at + 4] == b"VALS")
        whole[begin + size - 9] ^= 1
        # Of several mistakes the first one is told: in the question itself, in the version's form, damage, another version, the polygon, and at last columns and names.
        (td / "bad.gpt2").write_bytes(whole)
        box, crossing, three, other = "bbox=1,2,3,4", "poly=0,0,5,5,5,0,0,5", "poly=0,0,5,0,5,5", "0123456789abcdef"
        with Served(td / "ships.gpt2", td / "bad.gpt2") as server:
            server.get("/api/datasets/bad/values?of=depth&by=kind", 500)
            for what in ("count?", "histogram?bins=64&"):  # and also where nobody asks for values
                assert server.get(f"/api/datasets/bad/{what}{box}&snapshot={other}", 500)[1] == b"500 corrupt dataset\n", what
            for place, version, name, status, words in (("bbox=1,2,3", "a" * 33, "bad", 400, "bbox must be four numbers"), (box, "a" * 33, "bad", 400, "snapshot must be a version"), (box, other, "bad", 500, "corrupt dataset\n"),
                                                        (crossing, "", "bad", 500, "corrupt dataset\n"), (crossing, other, "ships", 409, "the dataset's version is now "), (crossing, "", "ships", 400, "two sides of the polygon cross"),
                                                        (three, "", "ships", 400, "no column "), (box, other, "ships", 409, "the dataset's version is now "), (box, "", "ships", 400, "no column ")):
                for what, wrong in (("count", "where=color:1"), ("values", "where=color:1"), ("values", "of=color"), ("values", "by=color"), ("export.csv", "where=color:1")):
                    said = server.get(f"/api/datasets/{name}/{what}?{wrong}&{place}" + (f"&snapshot={version}" if version else ""), status)[1].decode()
                    assert said.startswith(f"{status} {words}") or (words == "no column " and re.match(r"400 (where|of|by): the points have no column (of \w+ )?'color'\n", said)), (name, what, wrong, place, version, said)
        strange = td / "a\x1b[31mb\nc.gpt2"
        strange.write_bytes(whole)
        for options, code, words in ((("--of", "depth", "--by", "kind"), 1, "a?[31mb?c.gpt2: broken .gpt"), (("--of", "a\nb\x07"), 2, "'a?b?'"), (("--where", "kind:\x1b"), 2, "'?'")):
            r = run("count", strange, *options, ok=False)
            assert r.returncode == code and words in r.stderr and r.stderr.endswith("\n") and r.stderr[:-1].isprintable(), (options, r.returncode, r.stderr)
        for options, code, words in (
            (("--of", "color"), 2, "of: the points have no column 'color'"),
            (("--of", "kind", "--limit", 5), 2, "--limit needs --by"),
            (("--by", "speed"), 2, "no column of names"),
            (("--where", "kind:Submarine"), 2, "no point has the name"),
            (("--by", "kind", "--every", 3600), 2, "one of them"),
        ):
            r = run("count", td / "ships.gpt2", *options, ok=False)
            assert r.returncode == code and words in r.stderr, (options, r.returncode, r.stderr)

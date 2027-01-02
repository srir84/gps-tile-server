"""values_duckdb.py PROGRAM WORK KIND DATA[,DATA...] QUESTIONS [RAW...]: what the points' values add up to, for step-50.sh and step-51.sh. DuckDB reads the raw files
(earthquakes of the USGS, or NOAA's ship positions). Then it and gpstiles are asked the same random questions: a box or a polygon, a time and conditions on
none to all of the columns; over all points, for each name or for each span of time; the pixels of map tiles; and the points themselves. Where the points have
tracks, also how many different names there are, the names with the most points, and the tracks. No code is shared.

With the word `plan` for QUESTIONS only those are asked that the plan for step 51 set itself, and how long each takes is told (the_plan() below).

KIND says which columns there are (KINDS below). DATA are files that gpstiles made of the same raw files. WORK/KIND.duckdb is made if it isn't there (with
0 QUESTIONS that is all), and
WORK/KIND.txt is what `gpstiles import` said: how many values are missing, unreadable, outside of the range and rounded has to be right, too.
gpstiles answers through HTTP, and also in Python and through DuckDB's extension if GPSTILES_LIB and GPSTILES_EXTENSION say where those are."""
import collections, concurrent.futures, csv, datetime, http.client, io, json, math, os, pathlib, random, re, subprocess, sys, tempfile, threading, time
from decimal import Decimal
from fractions import Fraction
from types import SimpleNamespace
from urllib.parse import urlencode

import duckdb

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "python/src")]
import format_ref  # noqa: E402  its reader of .counts shares no code with gpstiles, either

WORLD, DAY, MOST_LAT = 2**32, 86400, "85.05112877980659"
# For a machine on which somebody works: VALIDATE_JOBS=6 lets DuckDB have four threads and 18 GB, unpacks two raw files beside them, and asks six questions at a
# time. Without it DuckDB takes all processors and four fifths of the memory.
JOBS = int(os.environ.get("VALIDATE_JOBS") or 0)
LIMITS = {"threads": max(1, JOBS - JOBS // 3), "memory_limit": f"{3 * JOBS}GB"} if JOBS else {}
# A column of numbers: its field in the raw file, decimals, the range; a column of names: its field. `raw` = lon, lat and time of the raw file. `tracks`: whose points
# they are, a column with more than 255 names.
KINDS = {
    "quakes": {"raw": ("longitude", "latitude", "time"),
               "columns": {"mag": ("mag", 2, "-2", "10"), "depth": ("depth", 1, "-10", "800"), "net": ("net",), "scale": ("magType",)}},
    "ships": {"raw": ("LON", "LAT", "BaseDateTime"),
              "columns": {"speed": ("SOG", 1, "0", "102.2"), "length": ("Length", 0, "1", "500"), "type": ("VesselType",), "status": ("Status",)}},
    "fleet": {"raw": ("LON", "LAT", "BaseDateTime"), "tracks": "ship",
              "columns": {"ship": ("MMSI",), "speed": ("SOG", 1, "0", "102.2"), "type": ("VesselType",), "status": ("Status",)}},
}


# ---- DuckDB reads the raw files

def read_raw(path, kind, files):
    """The tables `points` (x and y in world units, t, and the columns) and `lacking` (how many values each column of the raw rows lacks, and why)"""
    (lon, lat, at), columns = KINDS[kind]["raw"], KINDS[kind]["columns"]
    value, lacks = {}, {}
    for name, (field, *number) in columns.items():
        value[name], lacks[name] = f"nullif({field}, '')", f"sum(({field} = '')::INT)"
        if number:
            d, low, high = number
            exact, rounded = f"try_cast({field} AS DECIMAL(38,18))", f"try_cast({field} AS DECIMAL(18,{d}))"
            fits = f"{rounded} BETWEEN {low} AND {high}"
            value[name] = f"CASE WHEN {fits} THEN {rounded}::DECIMAL(9,{d}) END"
            lacks[name] += f", sum(({field} != '' AND {exact} IS NULL)::INT), sum((NOT {fits})::INT), sum(({fits} AND {exact} != {rounded})::INT)"
    # Not strict, because NOAA writes names such as RAY "CHIEF" TONEY without quotes around them, and one row has a field too many
    rows = f"""SELECT * REPLACE ({', '.join(f"coalesce({c[0]}, '') AS {c[0]}" for c in columns.values())}), try_cast({lon} AS DOUBLE) AS lon_, try_cast({lat} AS DOUBLE) AS lat_,
        floor(epoch(try_cast(replace({at}, 'Z', '') AS TIMESTAMP)))::BIGINT AS t_ FROM read_csv(?, delim = ',', quote = '"', escape = '"', header = true, all_varchar = true, null_padding = true, strict_mode = false)
        WHERE lon_ BETWEEN -180 AND 180 AND lat_ BETWEEN -{MOST_LAT} AND {MOST_LAT} AND NOT (lon_ = 0 AND lat_ = 0) AND t_ IS NOT NULL"""
    made = f"""SELECT CASE WHEN lon_ = 180 THEN 0 ELSE least(floor((lon_ + 180) / 360 * {WORLD}), {WORLD - 1}) END::UINTEGER AS x,
        greatest(0, least(floor((1 - asinh(tan(lat_ * (pi() / 180))) / pi()) / 2 * {WORLD}), {WORLD - 1}))::UINTEGER AS y, t_ AS t, {', '.join(f'{v} AS {n}' for n, v in value.items())}"""
    lacking, lock = {name: [0, 0, 0, 0] for name in columns}, threading.Lock()
    con = duckdb.connect(str(path), config=LIMITS)
    con.execute("CREATE TABLE points (x UINTEGER, y UINTEGER, t BIGINT, " + ", ".join(f"{n} DECIMAL(9,{c[1]})" if len(c) > 1 else f"{n} VARCHAR" for n, c in columns.items()) + ")")

    def one(file):
        with tempfile.TemporaryDirectory(dir=path.parent) as folder:
            if file.endswith(".zip"):
                with open(f"{folder}/raw.csv", "wb") as out:
                    subprocess.run(["unzip", "-p", file], stdout=out, check=True)
                file = f"{folder}/raw.csv"
            c = con.cursor()
            c.execute(f"CREATE TEMP TABLE r AS {rows}", [file])
            told = [c.execute(f"SELECT {v} FROM r").fetchone() for v in lacks.values()]
            with lock:
                for name, said in zip(columns, told):
                    lacking[name] = [a + int(b or 0) for a, b in zip(lacking[name], said + (0,) * 3)]
                c.execute(f"INSERT INTO points {made} FROM r")
            c.execute("DROP TABLE r")

    with concurrent.futures.ThreadPoolExecutor(max(1, JOBS // 3) if JOBS else 4) as pool:
        list(pool.map(one, files))
    con.execute("CREATE TABLE lacking (name VARCHAR, none BIGINT, unreadable BIGINT, outside BIGINT, rounded BIGINT)")
    con.executemany("INSERT INTO lacking VALUES (?, ?, ?, ?, ?)", [(n, *v) for n, v in lacking.items()])
    con.close()


# ---- Random questions

def to_world(lon, lat):
    """The world unit of a place, as FORMAT.md §1 defines it"""
    return (0 if lon == 180 else min(math.floor((lon + 180) / 360 * WORLD), WORLD - 1),
            min(max(math.floor((1 - math.asinh(math.tan(lat * (math.pi / 180))) / math.pi) / 2 * WORLD), 0), WORLD - 1))


def utc(t):
    return (datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=t)).isoformat() + "Z"


class Asker:
    """Random questions, each with DuckDB's answer. Nine in ten of the conditions are met by a point that lies in the place and in the window."""

    def __init__(self, con, kind, seed, step):
        self.con, self.columns, self.rng, self.step, self.whose = con, KINDS[kind]["columns"], random.Random(seed), step, KINDS[kind].get("tracks")
        self.first, self.last = con.execute("SELECT min(t), max(t) FROM points").fetchone()
        self.known = f"({self.first} + (t - {self.first}) // {step} * {step})"  # a point's time as the file knows it: that of its step's beginning
        self.some = con.execute("SELECT * FROM points USING SAMPLE reservoir(20000 ROWS) REPEATABLE (7)").fetchall()
        self.numbers = [n for n, c in self.columns.items() if len(c) > 1]
        self.names = {n: [r[0] for r in con.execute(f"SELECT DISTINCT {n} FROM points WHERE {n} IS NOT NULL ORDER BY 1").fetchall()] for n in self.columns if n not in self.numbers}

    def ask(self, sql):
        return self.con.execute(sql).fetchall()

    def box(self):
        """(west, south, east, north), and which points lie in it"""
        rng, (x, y) = self.rng, self.point[:2]
        lon, lat = (x + 0.5) / WORLD * 360 - 180, math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (y + 0.5) / WORLD))))
        wide, high = 10 ** rng.uniform(-3, 1.9), 10 ** rng.uniform(-3, 1.7)
        box = [lon - wide * rng.random(), lat - high * rng.random(), lon + wide * rng.random(), lat + high * rng.random()]
        if rng.random() < 0.1:  # many points have such round coordinates themselves
            box = [math.floor(box[0]), math.floor(box[1]), math.ceil(box[2]), math.ceil(box[3])]
        box = [round(float(v), 9) for v in (max(box[0], -180), max(box[1], -85), min(box[2], 180), min(box[3], 85))]
        (x0, y1), (x1, y0) = to_world(box[0], box[1]), to_world(box[2], box[3])
        return box, f"x BETWEEN {x0} AND {WORLD - 1 if box[2] == 180 else x1} AND y BETWEEN {y0} AND {y1}"

    def polygon(self):
        """[(lon, lat), ...] around the point, and which points lie in it or on its border: with whole numbers alone, as FORMAT.md's units are"""
        rng, (x, y) = self.rng, self.point[:2]
        lon, lat = (x + 0.5) / WORLD * 360 - 180, math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (y + 0.5) / WORLD))))
        size, n = 10 ** rng.uniform(-2, 1.3), rng.choice((3, 4, 5, 8, 16))
        lon, lat = max(-150, min(150, lon)) + size * rng.uniform(-0.5, 0.5), max(-60, min(60, lat)) + size * rng.uniform(-0.5, 0.5)
        ring = [((j + rng.uniform(0.25, 0.75)) / n * 2 * math.pi, size * rng.uniform(0.3, 1)) for j in range(n)]
        ring = [(round(lon + r * math.cos(a), 9), round(lat + r * math.sin(a), 9)) for a, r in ring]
        corners = [to_world(*c) for c in ring]
        crosses, on = [], []
        for (ax, ay), (bx, by) in zip(corners, corners[1:] + corners[:1]):
            side = f"({bx - ax} * (y::BIGINT - {ay}) - (x::BIGINT - {ax}) * ({by - ay}))"
            crosses.append(f"(({ay} > y) != ({by} > y) AND ({side} > 0) = ({by > ay}))::INT")
            on.append(f"({side} = 0 AND x BETWEEN {min(ax, bx)} AND {max(ax, bx)} AND y BETWEEN {min(ay, by)} AND {max(ay, by)})")
        xs, ys = zip(*corners)
        return ring, (f"CASE WHEN x BETWEEN {min(xs)} AND {max(xs)} AND y BETWEEN {min(ys)} AND {max(ys)} "
                      f"THEN ({' + '.join(crosses)}) % 2 = 1 OR {' OR '.join(on)} ELSE false END")

    def window(self):
        """(t0, t1): any seconds, or whole steps if the file knows only those"""
        long = int(10 ** self.rng.uniform(math.log10(max(self.step, 600)), math.log10(self.last - self.first)))
        t0 = max(self.point[2] - self.rng.randrange(long + 1), self.first)
        t1, first, step = t0 + long, self.first, self.step
        return (t0, t1) if step == 1 else (first + (t0 - first) // step * step, first + (t1 - first) // step * step + step - 1)

    def condition(self, name):
        """What stands behind the column's name in `where`, and the same in SQL"""
        rng, k = self.rng, 3 + list(self.columns).index(name)
        mine = self.point[k] if rng.random() < 0.9 else rng.choice(self.some)[k]
        if mine is None:
            return "", f"{name} IS NULL"
        if rng.random() < 0.1:
            return "any", f"{name} IS NOT NULL"
        texts, tests = [], []
        for i in range(rng.choice((1, 1, 1, 2, 3))):
            if name in self.names:
                v = mine if i == 0 else rng.choice(self.names[name])
                texts.append("%61ny" if v == "any" else re.sub("[%,;]", lambda m: f"%{ord(m[0]):02X}", v))
                tests.append(f"{name} = '" + v.replace("'", "''") + "'")
                continue
            low, high = sorted(v if v is not None else mine for v in (mine if i == 0 else rng.choice(self.some)[k], rng.choice(self.some)[k]))
            if rng.random() < 0.3:  # more decimals than the column has
                low, high = low - Decimal("0.0305"), high + Decimal("0.0499")
            said = rng.choice([(f"{low}..{high}", f"{name} BETWEEN {low} AND {high}")] * 3 + [(f"{low}..", f"{name} >= {low}"), (f"..{high}", f"{name} <= {high}"), (f"{mine}", f"{name} = {mine}")])
            texts.append(said[0]), tests.append(said[1])
        if rng.random() < 0.1:
            texts.append(""), tests.append(f"{name} IS NULL")
        return ",".join(texts), "(" + " OR ".join(tests) + ")"

    def begin(self, most_places=0.88, often=None):
        """A question without its answer, and which points it is about. `often`: a column that most questions have a condition for"""
        rng, q, tests = self.rng, SimpleNamespace(bbox=None, poly=None, t0=None, t1=None, where=None, of=None, by=None, every=None, limit=None), ["true"]
        self.point = rng.choice(self.some)
        if rng.random() < most_places:
            if rng.random() < 0.2:
                q.poly, sql = self.polygon()
            else:
                q.bbox, sql = self.box()
            tests.append(sql)
        if rng.random() < 0.7:
            q.t0, q.t1 = self.window()
            tests.append(f"t BETWEEN {q.t0} AND {q.t1}")
        chosen = rng.sample(list(self.columns), rng.choice((0, 1, 1, 2, 2, 3, 4)))
        if often and often not in chosen and rng.random() < 0.7:
            chosen.append(often)
        if chosen:
            said = [(name, *self.condition(name)) for name in chosen]
            q.where = ";".join(f"{name}:{text}" for name, text, _ in said)
            tests += [sql for *_, sql in said]
        return q, " AND ".join(tests)

    def values(self):
        """q.rows: [(group, points, with_value, sum, average, least, most)], the average as a Fraction, None where there is none; or, of a column of names,
        [(group, points, with_value, how many different ones)]; q.csv: how to ask for them; q.limit: only for so many names, those with the most points"""
        rng, (q, sql) = self.rng, self.begin()
        q.of = rng.choice([*self.numbers, *self.numbers, *([self.whose, self.whose, *self.names] if self.whose else []), None])
        q.names = q.of in self.names
        said = "count(*)" + (", count({0}), count(DISTINCT {0}), 0, 0" if q.names else ", count({0}), sum({0}), min({0}), max({0})" if q.of else ", 0, NULL, NULL, NULL").format(q.of)
        how = rng.choice(("by", "by", "every", "every", "all", "all"))
        if how == "by":
            q.by = rng.choice(list(self.names))
            rows = self.ask(f"SELECT {q.by}, {said} FROM points WHERE {sql} GROUP BY 1 ORDER BY 1 NULLS LAST")
            if self.whose and rng.random() < 0.6:
                q.limit = rng.choice((1, 5, 10, 100, 1000))
        elif how == "every":
            end = self.first + (self.last - self.first) // self.step * self.step  # the last point's time, as the file knows it
            end = min(q.t1, end) if q.t0 is not None else end
            q.every = max(int((end - (self.first if q.t0 is None else q.t0)) / rng.randint(1, 400)), 1)
            begin = q.t0 if q.t0 is not None else self.first // q.every * q.every  # // rounds down, also before 1970
            known = {r[0]: r[1:] for r in self.ask(f"SELECT ({self.known} - {begin}) // {q.every}, {said} FROM points WHERE {sql} GROUP BY 1")}
            rows = [(begin + i * q.every, *known.get(i, (0, 0, 0 if q.names else None, None, None))) for i in range(max(end - begin, 0) // q.every + 1)]
        else:
            rows = [(None, *r) for r in self.ask(f"SELECT {said} FROM points WHERE {sql}")]
        q.rows = [r[:4] if q.names else (*r[:3], (r[3] if r[2] else Decimal(0)), Fraction(r[3]) / r[2] if r[2] else None, *r[4:]) for r in rows]
        q.csv = rng.random() < 0.5
        return q

    def tile(self):
        """q.cells: {(column, row): (points, sum or how many different names)}; with `of` only points that have a value there count"""
        q, sql = self.begin(0)
        q.zoom = self.rng.randint(0, 24)
        q.x, q.y = (v >> 32 - q.zoom for v in self.point[:2])
        q.of = self.rng.choice([*self.numbers, *self.numbers, *([self.whose] * 2 if self.whose else []), None])
        q.names = q.of in self.names
        shift = 24 - q.zoom
        sums = f"count(DISTINCT {q.of})" if q.names else f"coalesce(sum({q.of}), 0)" if q.of else "0"
        rows = self.ask(f"""SELECT (x >> {shift}) - {q.x * 256}, (y >> {shift}) - {q.y * 256}, count(*), {sums} FROM points
            WHERE x >> {shift + 8} = {q.x} AND y >> {shift + 8} = {q.y} AND {sql} {f'AND {q.of} IS NOT NULL' if q.of else ''} GROUP BY 1, 2""")
        q.cells = {(px, py): (n, s) for px, py, n, s in rows}
        return q

    def points(self, limit):
        """q.points: the points themselves, (x, y, time, values as text...); None if there are more than `limit`"""
        q, sql = self.begin(1)
        q.total = self.ask(f"SELECT count(*) FROM points WHERE {sql}")[0][0]
        q.points = collections.Counter(self.ask(f"SELECT x, y, {self.known}, {', '.join(f'{n}::VARCHAR' for n in self.columns)} FROM points WHERE {sql}")) if q.total <= limit else None
        return q

    def tracks(self, limit):
        """q.rows: the points name by name, those without one first, and each one's in the order of time; where a second has several, by place and then by their values.
        With q.every only the first one of each name in so many seconds. None if there are more than `limit`"""
        rng, (q, sql) = self.rng, self.begin(0.8, self.whose)
        q.every = rng.choice((None, None, 1, 60, 600, 3600, 86400, rng.randint(2, 100000)))
        q.total = self.ask(f"SELECT count(*) FROM points WHERE {sql}")[0][0]
        q.rows = self.ask(self.in_tracks(sql, q.every, q.t0 or 0)) if q.total <= limit else None
        return q

    def in_tracks(self, sql, every=None, begin=0):
        """The points in the order that FORMAT.md gives them in tracks. What stands for a value grows with it, and a point without one comes first"""
        code = ""
        for v in "xy":  # their bits in turns, x's first
            code += f", {v}::UBIGINT AS {v}32" + "".join(f", ({v}{2 * s} | ({v}{2 * s} << {s})) & {(2**64 - 1) // (2**s + 1)}::UBIGINT AS {v}{s}" for s in (16, 8, 4, 2, 1))
        order = f"t, x1 + y1 + y1, {', '.join(f'{n} NULLS FIRST' for n in self.columns if n != self.whose)}"
        first = f"QUALIFY row_number() OVER (PARTITION BY {self.whose}, (t - {begin}) // {every} ORDER BY {order}) = 1" if every else ""
        return f"SELECT x, y, t, {', '.join(f'{n}::VARCHAR' for n in self.columns)} FROM (SELECT *{code} FROM points WHERE {sql}) {first} ORDER BY {self.whose} NULLS FIRST, {order}"


# ---- gpstiles' answers

def query(q, **more):
    said = {"bbox": q.bbox and ",".join(f"{v:.9f}" for v in q.bbox), "poly": q.poly and ",".join(f"{v:.9f}" for c in q.poly for v in c), "t0": q.t0, "t1": q.t1, "where": q.where, "of": q.of, "by": q.by, "every": q.every, "limit": q.limit, **more}
    return urlencode({k: v for k, v in said.items() if v is not None})


class Http:
    """What the server says, over eight connections"""
    name, harder = "HTTP", 0

    def __init__(self, program, files):
        self.log = tempfile.TemporaryFile()
        self.process = subprocess.Popen([program, "serve", "--port", "0", "--timeout", "30", *files], stdout=subprocess.PIPE, stderr=self.log, text=True)
        self.port, self.mine = int(re.search(r":(\d+)/", self.process.stdout.readline())[1]), threading.local()

    def get(self, path, patience=60):
        for attempt in (0, 1):
            if getattr(self.mine, "line", None) is None:
                self.mine.line = http.client.HTTPConnection("127.0.0.1", self.port, timeout=120)
            try:
                self.mine.line.request("GET", path)
                answer = self.mine.line.getresponse()
                body = answer.read()
                break
            except (http.client.HTTPException, OSError):  # the server closes a line after 100 requests, or two idle seconds
                self.mine.line.close()
                self.mine.line = None
                if attempt:
                    raise
        if answer.status == 503 and answer.headers["Retry-After"] and patience:  # too many at once: it says when to come again
            time.sleep(int(answer.headers["Retry-After"]))
            return self.get(path, patience - 1)
        if answer.status == 422:
            raise TooMuch
        assert answer.status == 200, (path, answer.status, body[:300])
        return answer.headers, body

    def values(self, file, q):
        told = []
        number = lambda v: None if v in ("", None) else Decimal(v)  # noqa: E731
        if q.csv:
            rows = list(csv.reader(io.StringIO(self.get(f"/api/datasets/{file}/values?{query(q, format='csv')}")[1].decode())))
            width = 0 if q.by is None and q.every is None else 1
            assert rows[0] == (["name"] if q.by else ["start"] if q.every else []) + ["points"] + (["with_value", "different"] if q.names else ["with_value", "sum", "avg", "least", "most"] if q.of else []), rows[0]
            for r in rows[1:]:
                told.append((None if width == 0 or r[0] == "" else r[0], *map(number, r[width:])))
        else:
            body = json.loads(self.get(f"/api/datasets/{file}/values?{query(q)}")[1], parse_float=Decimal)
            for g in body.get("groups", [body]):
                told.append((g.get("name") if q.by else utc(g["start"]) if q.every else None, *(g[k] for k in ("points", "with_value", "different", "sum", "avg", "least", "most") if k in g)))
            if q.limit and (body["different"], body["groups_in_all"]) != (sum(r[0] is not None for r in q.rows), len(q.rows)):
                return False
        want = [(utc(r[0]) if q.every else r[0], r[1], *(r[2:] if q.of else ())) for r in q.rows]
        if q.limit:  # those with the most points, or with `of` the most that have a value; where several have as many, in the names' order. Nobody's points come last, in addition
            want = sorted((r for r in want if r[0] is not None), key=lambda r: -r[2 if q.of else 1])[:q.limit] + [r for r in want if r[0] is None]
        return len(told) == len(want) and all(self.same(a, b) for a, b in zip(told, want))

    @staticmethod
    def same(a, b):
        """The average is told with six decimals more than the column has, rounded half away from zero"""
        if len(a) != len(b) or a[:4] != b[:4] or a[5:] != b[5:]:
            return False
        if len(a) < 5 or b[4] is None:
            return len(a) < 5 or a[4] is None
        unit = Fraction(1, 10 ** -a[4].as_tuple().exponent)
        return -a[4].as_tuple().exponent in (6, 7, 8) and (Fraction(a[4]) - b[4] == unit / 2 * (1 if b[4] > 0 else -1) or abs(Fraction(a[4]) - b[4]) < unit / 2)

    def tile(self, file, q):
        body = self.get(f"/tiles/{file}/{q.zoom}/{q.x}/{q.y}.counts?{query(q)}")[1]
        got = format_ref.decode_counts(body)
        cells, base, unit = {}, got["base"] if q.of else 0, Decimal(1).scaleb(-got["decimals"]) if q.of else 1
        for m, n in got["nz_morton"].items():
            at = sum((m >> 2 * i & 1) << i for i in range(8)), sum((m >> 2 * i + 1 & 1) << i for i in range(8))
            cells[at] = n, (n * base + got["sums_morton"][m]) * unit if q.of else 0
        return cells == q.cells and (not q.names or got["base"] == got["decimals"] == 0)

    def rows(self, file, q, **how):
        headers, body = self.get(f"/api/datasets/{file}/export.csv?{query(q, limit=100000, include_time=1, include_values=1, **how)}")
        rows = []
        for lon, lat, at, *values in list(csv.reader(io.StringIO(body.decode())))[1:]:
            seconds = datetime.datetime.fromisoformat(at.replace("Z", "+00:00")) - datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc)
            rows.append((*to_world(float(lon), float(lat)), seconds // datetime.timedelta(seconds=1), *(v or None for v in values)))
        return int(headers["X-Total-Points"]) == q.total and int(headers["X-Rows"]) == len(rows), rows

    def points(self, file, q):
        ok, rows = self.rows(file, q)
        return ok and collections.Counter(rows) == q.points

    def tracks(self, file, q):
        ok, rows = self.rows(file, q, order="track")
        return ok and rows == q.rows

    def close(self):
        self.process.terminate()
        self.process.wait(20)


class TooMuch(Exception):
    pass


class Python:
    """The library, in Python"""
    name = "Python"

    def __init__(self, paths):
        import gpstiles
        self.files, self.refused, self.harder = {pathlib.Path(p).name.split(".")[0]: gpstiles.open(p) for p in paths}, gpstiles.LimitError, 0

    def ask(self, question):
        """What question(effort) gives. The server says 422 to what needs too much work; the library does more if it is asked to"""
        for effort in (0, 1000):
            try:
                return question(effort)
            except self.refused:
                if effort:
                    raise TooMuch from None
                self.harder += 1

    def values(self, file, q):
        import numpy as np
        m = self.ask(lambda effort: self.files[file].measure(q.bbox, poly=q.poly, of=q.of, by=q.by, every=q.every, t0=q.t0, t1=q.t1, where=q.where, effort=effort))
        if m.group is None:
            m = m._replace(group=[None], **{k: None if v is None else [v] for k, v in m._asdict().items() if k != "group"})
        groups = list(np.asarray(m.group).astype(np.int64)) if q.every else list(m.group)
        want = q.rows
        near = lambda v: math.nan if v is None else float(v)  # noqa: E731  the double nearest to it
        ok = groups == [r[0] for r in want] and list(m.points) == [r[1] for r in want]
        if q.names:
            return ok and list(m.with_value) == [r[2] for r in want] and list(m.different) == [r[3] for r in want]
        if q.of:
            ok = ok and list(m.with_value) == [r[2] for r in want] and np.asarray(m.sum).tolist() == [self.sum(q, r[3]) for r in want]
            ok = ok and {type(s) for s in np.asarray(m.sum).tolist()} <= {type(self.sum(q, 0))}
            ok = ok and all(np.array_equal(np.array(got, float), [near(r[k]) for r in want], equal_nan=True) for got, k in ((m.avg, 4), (m.least, 5), (m.most, 6)))
        return ok

    @staticmethod
    def sum(q, exact):
        """What a sum is told as: whole numbers exactly, others as the double nearest to them"""
        return int(exact) if KINDS[KIND]["columns"][q.of][1] == 0 else float(exact)

    def tile(self, file, q):
        got = self.ask(lambda effort: self.files[file].tile(q.zoom, q.x, q.y, t0=q.t0, t1=q.t1, where=q.where, of=q.of, effort=effort))
        n, sums = (got.with_value, got.different if q.names else got.sum) if q.of else (got, None)
        want = {k: (n, 0 if q.of is None else s if q.names else self.sum(q, s)) for k, (n, s) in q.cells.items()}
        return {(int(c), int(r)): (int(n[r, c]), sums[r, c].item() if q.of else 0) for r, c in zip(*n.nonzero())} == want

    def tracks(self, file, q):
        import numpy as np
        columns = KINDS[KIND]["columns"]
        got = self.ask(lambda effort: self.files[file].tracks(q.bbox, poly=q.poly, t0=q.t0, t1=q.t1, every=q.every, where=q.where, columns=["x", "y", "time", *columns], effort=effort).to_numpy())
        ok = all(np.array_equal(got[c].astype(np.int64), np.array([r[k] for r in q.rows], np.int64)) for k, c in enumerate(("x", "y", "time")))
        for k, (name, (_, *number)) in enumerate(columns.items(), 3):
            want = [r[k] for r in q.rows]
            ok = ok and (np.array_equal(got[name], np.array([math.nan if v is None else float(v) for v in want], float), equal_nan=True) if number else list(got[name]) == want)
        return ok


class Extension:
    """DuckDB with gpstiles' extension"""
    name = "DuckDB's extension"

    def __init__(self, paths, extension):
        self.con = duckdb.connect(config={"allow_unsigned_extensions": "true", **LIMITS})
        self.con.execute(f"LOAD '{extension}'")
        self.paths, self.harder = {pathlib.Path(p).name.split(".")[0]: p for p in paths}, 0

    def ask(self, what, file, q, *more, columns="*"):
        text = lambda v: v and "'" + v.replace("'", "''") + "'"  # noqa: E731
        time = lambda t: t if t is None else f"TIMESTAMP '{utc(t)[:-1]}'"  # noqa: E731
        named = {"bbox": q.bbox, "poly": q.poly and [list(c) for c in q.poly], "t0": time(q.t0), "t1": time(q.t1), "every": q.every, "filter": text(q.where), "of": text(q.of), "by": text(q.by), "by_track": what == "gpstiles_scan" and hasattr(q, "rows") or None}
        said = [text(self.paths[file]), *map(str, more), *(f"{k} := {v}" for k, v in named.items() if v is not None)]
        for effort in ("", ", effort := 1000"):
            try:
                return self.con.execute(f"SELECT {columns} FROM {what}({', '.join(said)}{effort})").fetchall()
            except duckdb.Error as e:
                if "more work than allowed" not in str(e):
                    raise
                if effort:
                    raise TooMuch from None
                self.harder += 1

    def values(self, file, q):
        told = self.ask("gpstiles_measure", file, q)
        want = []
        for g, n, k, *more in q.rows:
            group = () if q.by is None and q.every is None else (g,) if q.by else (datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=g),)
            if q.of and not q.names:
                s, avg, low, high = more
                more = (s if k else None, None if avg is None else float(avg), low, high)
            want.append((*group, n, *((k, *more) if q.of else ())))
        return [tuple(v.replace(tzinfo=None) if isinstance(v, datetime.datetime) else v for v in r) for r in told] == want

    def tile(self, file, q):
        told = self.ask("gpstiles_tile", file, q, q.zoom, q.x, q.y)
        return {(r[0], r[1]): (r[2], r[3] if q.of else 0) for r in told} == q.cells

    def rows(self, file, q):
        return self.ask("gpstiles_scan", file, q, columns=f"x, y, epoch(time)::BIGINT, {', '.join(f'{n}::VARCHAR' for n in KINDS[KIND]['columns'])}")

    def points(self, file, q):
        return collections.Counter(self.rows(file, q)) == q.points

    def tracks(self, file, q):
        return self.rows(file, q) == q.rows


def main():
    global KIND
    program, work, KIND, paths, planned = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3], sys.argv[4].split(","), sys.argv[5] == "plan"
    n = 0 if planned else int(sys.argv[5])
    raw, path, began = sys.argv[6:], work / f"{KIND}.duckdb", time.monotonic()
    if not path.exists():
        read_raw(path, KIND, raw)
        print(f"  DuckDB {duckdb.__version__} read {len(raw)} raw files in {time.monotonic() - began:.0f} s", flush=True)
    con = duckdb.connect(str(path), read_only=True, config={"allow_unsigned_extensions": "true", **LIMITS})
    said = (work / f"{KIND}.txt").read_text()
    for name, none, unreadable, outside, rounded in con.execute("SELECT * FROM lacking").fetchall():
        want = {"column": name, "none": none, "unreadable": unreadable}
        if len(KINDS[KIND]["columns"][name]) > 1:
            want |= {"outside": outside, "rounded": rounded}
        elif "files=" not in said:  # the names of several imports can't be added up
            want["names"] = con.execute(f"SELECT count(DISTINCT {name}) FROM points").fetchone()[0]
        assert " ".join(f"{k}={v}" for k, v in want.items()) in said.splitlines(), (want, said)
    assert f" imported={con.execute('SELECT count(*) FROM points').fetchone()[0]} " in said, said
    if n == 0 and not planned:
        return
    ways = [Http(program, paths)] + ([Python(paths)] if os.environ.get("GPSTILES_LIB") else []) + ([Extension(paths, e)] if (e := os.environ.get("GPSTILES_EXTENSION")) else [])
    try:
        steps = {}
        for d in json.loads(ways[0].get("/api/datasets")[1])["datasets"]:
            steps[d["id"]] = 1 if "grid" in d["time"] else d["time"]["step"]
        for p in paths:
            file = pathlib.Path(p).name.split(".")[0]
            if planned:
                the_plan(con, ways[0], file)
                continue
            check(con, ways, file, steps, n, f"gpstiles step 50, {file}")
            if KIND == "fleet":
                every_track(con, p, file, steps)
    finally:
        ways[0].close()


def check(con, ways, file, steps, n, seed):
    asker, began = Asker(con, KIND, seed, steps[file]), time.monotonic()
    asked = [("values", asker.values()) for _ in range(n)] + [("tile", asker.tile()) for _ in range(n // 10)] + [("points", asker.points(100000)) for _ in range(n // 20)]
    asked += [("tracks", asker.tracks(100000)) for _ in range(n // 5)] if asker.whose else []
    seconds, wrong, few, said = time.monotonic() - began, 0, True, []
    for way in ways:
        counts, began, way.harder = collections.Counter(), time.monotonic(), 0

        def one(question):
            what, q = question
            if not hasattr(way, what) or what == "points" and q.points is None or what == "tracks" and q.rows is None:
                return what, "left out", q
            try:
                return what, "right" if getattr(way, what)(file, q) else "WRONG", q
            except TooMuch:
                return what, "refused", q

        with concurrent.futures.ThreadPoolExecutor(min(8, JOBS or 8) if way.name == "HTTP" else 1) as pool:
            for what, verdict, q in pool.map(one, asked):
                counts[what, verdict] += 1
                if verdict == "WRONG" and (wrong := wrong + 1) <= 5:
                    print(f"  WRONG: {way.name}, {what}", {k: v for k, v in vars(q).items() if k not in ("rows", "cells", "points")}, flush=True)
        said.append(f"{way.name} {time.monotonic() - began:.0f} s" + "".join(f", {counts[k, 'refused']} {k} refused" for k in ("values", "tile", "points", "tracks") if counts[k, "refused"])
                    + (f", {way.harder} asked again with a higher effort" if way.harder else ""))
        few = few and 10 * sum(k for (_, verdict), k in counts.items() if verdict == "refused") <= len(asked)
    met = sum(any(r[1] for r in q.rows) for what, q in asked if what == "values"), sum(bool(q.cells) for what, q in asked if what == "tile")
    lists, tracks = [q for what, q in asked if what == "points" and q.points is not None], [q for what, q in asked if what == "tracks" and q.rows is not None]
    how_many = [q for what, q in asked if what == "values" and q.names]
    names = f", {len(how_many)} about how many different names there are, with {sum(1 for q in how_many for r in q.rows if r[3])} numbers" if asker.whose else ""
    lines = f", {len(tracks)} times tracks with {sum(len(q.rows) for q in tracks)} rows for {sum(q.total for q in tracks)} points" if asker.whose else ""
    print(f"  {file}: {n} questions about values ({met[0]} not empty{names}), {n // 10} tiles ({met[1]}), {len(lists)} lists with {sum(q.total for q in lists)} points{lines}: "
          f"{wrong or 'none'} wrong. DuckDB {seconds:.0f} s; {'; '.join(said)}", flush=True)
    if wrong or not few:  # more than a tenth refused isn't much of a comparison
        sys.exit(1)


def every_track(con, path, file, steps):
    """All points in the order of their tracks, in one go: DuckDB puts the raw rows in order, and gpstiles' extension lists the file's."""
    n = con.execute("SELECT count(*) FROM points").fetchone()[0]
    if not os.environ.get("GPSTILES_EXTENSION") or n > 2e7:
        return
    con.execute(f"LOAD '{os.environ['GPSTILES_EXTENSION']}'")
    columns = list(KINDS[KIND]["columns"])
    names, texts = ", ".join(["x", "y", "t", *columns]), ", ".join(f"{c}::VARCHAR" for c in columns)
    there = Asker(con, KIND, 0, steps[file]).in_tracks("true")
    mine = f"SELECT x, y, epoch(time)::BIGINT, {texts} FROM gpstiles_scan('{path}', by_track := true)"
    rows, other = con.execute(f"""SELECT count(*), sum((a IS DISTINCT FROM b)::INT) FROM (SELECT row_number() OVER () AS n, r AS a FROM ({there}) r({names}))
        FULL JOIN (SELECT row_number() OVER () AS n, r AS b FROM ({mine}) r({names})) USING (n)""").fetchone()
    assert (rows, other) == (n, 0), (rows, other, n)
    print(f"  {file}: all {con.execute('SELECT count(DISTINCT ship) FROM points').fetchone()[0]} ships' tracks, one after the other: the same {n} points in the same order", flush=True)


def the_plan(con, http, file):
    """The questions that the plan for this step set itself, on a map of the Gulf of Mexico and the port of Houston, asked over HTTP: right, and each in less than 20 ms
    (GPSTILES_TIMES=0: only told)"""
    gulf, port, late, said = (-98, 24, -82, 31), (-95.3, 29.2, -94.6, 29.8), [], []
    api = f"/api/datasets/{file}"

    def box(w, s, e, n):
        (x0, y1), (x1, y0) = to_world(w, s), to_world(e, n)
        return f"x BETWEEN {x0} AND {x1} AND y BETWEEN {y0} AND {y1}"

    def ask(words, paths, read, want):
        """Each question five times. The middle of the times, and that of them for several questions"""
        took, got = [], []
        for path in paths:
            some = []
            for _ in range(5):
                begin = time.perf_counter()
                body = http.get(f"{api}/{path}")[1].decode()
                some.append(time.perf_counter() - begin)
            took.append(sorted(some)[2])
            got.append(read(body))
        assert got == want, (words, paths[:3], got[:3], want[:3])
        half = 1000 * sorted(took)[len(took) // 2]
        said.append(f"{words} {half:.1f} ms")
        if half > 20:
            late.append(said[-1])

    fetch = lambda sql: con.execute(f"SELECT {sql}").fetchall()  # noqa: E731
    kinds, at = "try_cast(type AS INT) BETWEEN 80 AND 89", ",".join(map(str, gulf))  # tankers
    tanker = "where=type:" + ",".join(r[0] for r in fetch(f"DISTINCT type FROM points WHERE {kinds} ORDER BY 1"))
    n = fetch(f"count(DISTINCT ship) FROM points WHERE {box(*gulf)} AND {kinds}")[0][0]
    ask(f"{n} different tankers in the Gulf", [f"values?bbox={at}&of=ship&{tanker}"], lambda b: json.loads(b)["different"], [n])
    k, total = fetch(f"count(speed), sum(speed) FROM points WHERE {box(*gulf)} AND {kinds} AND speed >= 0.5")[0]
    ask(f"their average speed under way, {total / k:.2f} knots", [f"values?bbox={at}&of=speed&{tanker};speed:0.5.."],
        lambda b: [json.loads(b, parse_float=Decimal)[w] for w in ("with_value", "sum")], [[k, total]])
    first = fetch("min(t) FROM points")[0][0] // DAY * DAY + 12 * 3600
    t0, t1, there = first + 197, first + 283, ",".join(map(str, port))
    n = fetch(f"count(*) FROM points WHERE {box(*port)} AND t BETWEEN {t0} AND {t1}")[0][0]
    ask(f"{n} positions in the port of Houston from 12:03:17 to 12:04:43", [f"count?bbox={there}&t0={t0}&t1={t1}"], lambda b: json.loads(b)["count"], [n])
    top = fetch(f"ship, count(*) FROM points WHERE {box(*port)} AND ship IS NOT NULL GROUP BY 1 ORDER BY 2 DESC, 1 LIMIT 10")
    ask(f"the ten ships with the most of them there at any time ({top[0][0]}: {top[0][1]})", [f"values?bbox={there}&by=ship&limit=10"],
        lambda b: [(g["name"], g["points"]) for g in json.loads(b)["groups"] if g["name"] is not None], [top])
    ships = fetch("ship, count(*) AS n FROM points WHERE ship IS NOT NULL GROUP BY 1 HAVING n >= 100 ORDER BY hash(ship) LIMIT 25")
    many = sorted(n for _, n in ships)
    for every in (None, 600):
        want = []
        for ship, _ in ships:
            span = f"QUALIFY row_number() OVER (PARTITION BY t // {every} ORDER BY t) = 1" if every else ""
            want.append([r[0] for r in fetch(f"t FROM points WHERE ship = '{ship}' {span} ORDER BY t")])
        epoch = lambda s: int(datetime.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp())  # noqa: E731
        ask(f"the track of a ship with {many[12]} points (half of 25 ships have less, the longest {many[-1]})" if not every else "the same with a point in ten minutes",
            [f"export.csv?order=track&where=ship:{ship}&include_time=1&limit=1000000" + (f"&every={every}" if every else "") for ship, _ in ships],
            lambda b: [epoch(line.rsplit(",", 1)[1]) for line in b.splitlines()[1:]], want)
    print(f"  {file}: {'; '.join(said)}. DuckDB says the same from the raw rows", flush=True)
    if late and os.environ.get("GPSTILES_TIMES") != "0":
        sys.exit(f"right, but slower than 20 ms: {'; '.join(late)}")


if __name__ == "__main__":
    main()

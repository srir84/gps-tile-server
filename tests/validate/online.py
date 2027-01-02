"""For step-45.sh: a web server that sends files (tests/wasm/range_server.py), the browser reader without a browser (tests/wasm/ask.mjs)
that reads from it, gpstiles' own server to compare with, and random questions about the places and times that a dataset has."""
import atexit, collections, concurrent.futures, http.client, json, math, os, pathlib, random, re, struct, subprocess, threading, urllib.parse, zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORLD = "-180,-85.05112877980659,180,85.05112877980659"


def own_version(program, path):
    """"{v}" in a question is the version (v) that the program that is asked gives this dataset: gpstiles' own and the reader's differ, since how they
    draw is part of it."""
    if "{v}" not in path:
        return path
    name = path.split("/")[3]
    if name not in program.versions:
        program.versions.update({d["id"]: d.get("v", "") for d in program.json("/api/datasets")["datasets"]})
    return path.replace("{v}", program.versions[name])


class Program:
    """A program that answers each line of its input with a line of JSON."""

    def __init__(self, *command, **variables):
        self.process = subprocess.Popen([str(c) for c in command], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                        env={**os.environ, **variables})
        atexit.register(self.process.kill)  # if a check fails, nobody closes it

    def ask(self, line):
        print(line, file=self.process.stdin, flush=True)
        late = threading.Timer(60, self.process.kill)  # it waits for something that never comes
        late.start()
        said = self.process.stdout.readline()
        late.cancel()
        assert said, f"{self.process.args[:2]} ended, or said nothing for a minute, at: {line[:300]}"
        return json.loads(said)

    def close(self):
        self.process.stdin.close()
        self.process.wait(20)


class Web(Program):
    def __init__(self, folder, *options):
        super().__init__("python3", "-I", "-B", ROOT / "tests/wasm/range_server.py", folder, *options)
        self.port = int(self.process.stdout.readline())

    def url(self, name):
        return f"http://127.0.0.1:{self.port}/{name}"

    def tell(self, **command):
        """-> {"asked": what was asked since the last time, "faults": how many of which}"""
        return self.ask(json.dumps(command))


class Reader(Program):
    def __init__(self, *names, visits="", **limits):
        """limits: other ones than usual, in MB. KEEP: for pieces in memory. MOST: for those and the ones on their way. STORE: for those
        in a store like a browser's, which then loses or spoils some of them. BUDGET: for what one question may fetch. WHOLE: for all
        files of a dataset on a server that sends no parts. SILENCE: milliseconds until a request is given up; the server of the tests
        goes silent now and then, and nobody wants to wait for long. LOOK: the same for the store.
        visits: a file that keeps the store for the next reader; see ask.mjs"""
        super().__init__("node", ROOT / "tests/wasm/ask.mjs", *names, GPSTILES_STORE=str(visits),
                         GPSTILES_LIMITS=json.dumps({f"REMOTE_{k}": v for k, v in {"SILENCE": 500, "LOOK": 200, **limits}.items()}))
        self.versions = {}

    def open(self, url):
        return self.ask("+" + url)

    def close_dataset(self, name):
        return self.ask("-" + name)

    def get(self, path):
        return self.ask(own_version(self, path))

    def json(self, path):
        return json.loads(self.ask(path)["body"])

    def view(self, paths):
        """Asks for all of them at once, as a map does."""
        return self.ask(" ".join(own_version(self, path) for path in paths)) if len(paths) > 1 else [self.get(paths[0])]


class Native:
    def __init__(self, binary, *files):
        self.process = subprocess.Popen([str(binary), "serve", "--port", "0", *map(str, files)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        atexit.register(self.process.kill)
        self.port = int(self.process.stdout.readline().split("127.0.0.1:")[1].split("/")[0])
        self.c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=120)
        self.versions = {}

    def get(self, path):
        path = own_version(self, path)
        for again in (False, True):
            try:
                self.c.request("GET", path)
                r = self.c.getresponse()
                return r.status, r.headers, r.read()
            except (http.client.RemoteDisconnected, ConnectionError):  # it closes connections that wait for two seconds
                self.c.close()
                if again:
                    raise

    def json(self, path):
        status, _, body = self.get(path)
        assert status == 200, (path, status, body[:200])
        return json.loads(body)

    def close(self):
        self.c.close()
        self.process.terminate()
        self.process.wait(20)


def plain(body):
    """What an answer says, without the way it was compressed: two versions of zlib may write the same in other bytes. And without the version of a
    dataset, see own_version()."""
    if body.startswith(b"409 "):
        return re.sub(rb"(?<=the dataset's version is now )\w+", b"", body)
    if body[:8] == b"\x89PNG\r\n\x1a\n":
        at, parts, pixels = 8, [], b""
        while at < len(body):
            n, kind = struct.unpack_from(">I4s", body, at)
            if kind == b"IDAT":
                pixels += body[at + 8:at + 8 + n]
            else:
                parts.append((kind, body[at + 8:at + 8 + n]))
            at += 12 + n
        return parts, zlib.decompress(pixels)
    if body[:8] == b"GPSCNT1\0":
        size, base, crc = struct.unpack_from("<IqI", body, 64)
        assert (size, crc) == (len(body) - 80, zlib.crc32(body[:76])) and (base == 0 or body[13] & 2), body[:80]  # (2: with sums of a column's numbers)
        return body[8:64], base, zlib.decompress(body[80:]) if body[11] == 1 else body[80:]
    return body


def same_rows(a, b):
    """Two CSVs with the same rows in the same order. A coordinate's ninth decimal, a tenth of a millimeter, is as the platform's math
    library rounds: the browser reader's, macOS's and Linux's differ in one row of some 20,000."""
    a, b = a.split(b"\n"), b.split(b"\n")
    return len(a) == len(b) and all(x == y or close(x.split(b","), y.split(b",")) for x, y in zip(a, b))


def close(x, y):
    return len(x) == len(y) and x[2:] == y[2:] and all(abs(float(p) - float(q)) < 1.5e-9 for p, q in zip(x[:2], y[:2]))


def same(native, reader):
    """Whether both gave the same answer, the HTTP headers that count points among it."""
    status, headers, body = native
    if status != reader["status"]:
        return False
    if any(headers.get(k) != reader["headers"].get(k) for k in ("X-Total-Points", "X-Rows", "X-Points", "X-Points-A", "X-Points-B")):
        return False
    if ("immutable" in headers.get("Cache-Control", "")) != ("immutable" in reader["headers"].get("Cache-Control", "")):  # it may be kept for ever
        return False
    got = reader["body"].encode("latin-1")
    return same_rows(body, got) if body.startswith(b"lon,lat") else plain(body) == plain(got)


def points(native):
    """How many points an answer is about; for hotspots, how many places."""
    _, headers, body = native
    for k in ("X-Points", "X-Total-Points"):
        if headers.get(k):
            return int(headers[k])
    said = json.loads(body) if body[:1] == b"{" else {}
    return said.get("count") or sum(said.get("counts", ())) or len(said.get("hotspots", ()))


class Questions:
    """Random questions about one dataset, most of them about places and times that have points."""

    def __init__(self, native, name, seed, area=WORLD):
        self.rng, self.name, self.places = random.Random(seed), name, []
        info = next(d for d in native.json("/api/datasets")["datasets"] if d["id"] == name)
        self.first, self.last, self.step = (info["time"]["min"], info["time"]["max"], info["time"]["step"]) if info.get("time") else (None, None, None)
        boxes = [area]
        for depth in range(3):  # the busiest places of the world, then those of each of them, ...
            found = []
            for b in boxes:
                for h in native.json(f"/api/datasets/{name}/hotspots?bbox={b}&k=8")["hotspots"]:
                    found.append(h["bbox"])
            boxes = [",".join(f"{v:.9f}" for v in b) for b in self.rng.sample(found, min(len(found), 24))]
            self.places += [((b[0] + b[2]) / 2, (b[1] + b[3]) / 2) for b in found]

    def place(self):
        lon, lat = self.rng.choice(self.places)
        off = 10 ** self.rng.uniform(-5, 0)
        return lon + self.rng.uniform(-off, off), max(-85, min(85, lat + self.rng.uniform(-off, off)))

    def window(self, longest=None):
        """t0 and t1: from a minute to all of the time, at any second."""
        whole = longest or self.last - self.first
        length = int(10 ** self.rng.uniform(math.log10(60), math.log10(max(61, whole))))
        t = self.rng.randrange(self.first - length // 2, self.last)
        return t, t + length

    def box(self, smallest=-4, largest=0.7):
        lon, lat = self.place()
        w, h = (10 ** self.rng.uniform(smallest, largest) for _ in "wh")
        return f"{max(-180, lon - w):.7f},{max(-85, lat - h):.7f},{min(180, lon + w):.7f},{min(85, lat + h):.7f}"

    def view(self):
        """As the page asks about its view, or about the pixel under the mouse: whole pixels, from the first unit's middle to the last's."""
        rng, z = self.rng, self.rng.randrange(20)
        size, across = 2.0 ** (24 - z), 256 * 2 ** z
        lon, lat = self.place()
        x, y = int((lon + 180) / 360 % 1 * across), int((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * across)
        w, h = (1, 1) if rng.random() < 0.2 else (rng.randint(300, 1600), rng.randint(300, 1000))
        x0, y0 = max(0, x - rng.randrange(w)), max(0, y - rng.randrange(h))
        x1, y1 = min(across, x0 + w), min(across, y0 + h)
        lat_of = lambda v: math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * v / 2.0 ** 32))))
        west, east = ((v / 2.0 ** 32) * 360 - 180 for v in (x0 * size + 0.5, x1 * size - 0.5))
        return f"{west:.9f},{lat_of(y1 * size - 0.5):.9f},{east:.9f},{lat_of(y0 * size + 0.5):.9f}"

    def polygon(self):
        lon, lat = self.place()
        size, corners = 10 ** self.rng.uniform(-3.5, -0.3), self.rng.choice([3, 4, 5, 8, 24, 64])
        ring = [(lon + size * r * math.cos(a), max(-85, min(85, lat + 0.77 * size * r * math.sin(a)))) for j in range(corners)
                for a, r in [((j + self.rng.uniform(0.26, 0.74)) / corners * 2 * math.pi, self.rng.uniform(0.3, 1))]]
        return ",".join(f"{v:.7f}" for c in ring for v in c)

    def tile(self, z=None):
        z = self.rng.randrange(19) if z is None else z
        lon, lat = self.place()
        x = int(((lon + 180) / 360 % 1) * 2**z)
        y = int((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * 2**z)
        return z, x, min(2**z - 1, max(0, y))

    def one(self):
        rng, api = self.rng, f"/api/datasets/{self.name}"
        timed = self.first is not None and rng.random() < 0.75
        times = "&t0={}&t1={}".format(*self.window()) if timed else ""
        kind = rng.choice(["tile"] * 4 + ["count"] * 3 + ["histogram", "hotspots", "export", "poly", "poly"])
        if kind == "tile":
            z, x, y = self.tile()
            if timed and rng.random() < 0.2:
                return f"/tiles/{self.name}/{z}/{x}/{y}.png?{times[1:]}&t0b={{}}&t1b={{}}".format(*self.window())
            return f"/tiles/{self.name}/{z}/{x}/{y}.{rng.choice(['png', 'counts'])}?{times[1:]}".rstrip("?")
        if kind == "count":
            return f"{api}/count?bbox={self.box() if rng.random() < 0.6 else self.view()}{times}"
        if kind == "histogram" and self.first is not None:
            box = self.box(largest=0) if rng.random() < 0.8 else "-179.999999958,-85.051128776,179.999999958,85.051128776"
            return f"{api}/histogram?bbox={box}&bins={rng.choice([64, 128, 256])}"
        if kind == "hotspots":
            return f"{api}/hotspots?bbox={self.box() if rng.random() < 0.5 else self.view()}&k={rng.choice([1, 5, 8])}{times}"
        if kind == "export":
            return f"{api}/export.csv?bbox={self.box(largest=-1)}&limit={rng.choice([1, 20, 500])}{times}{'&include_time=1' if timed else ''}"
        what = rng.choice(["count", "count", "export.csv"] + (["histogram"] if self.first is not None else []))
        tail = {"count": times, "export.csv": f"&limit=200{times}", "histogram": "&bins=64"}[what]
        return f"{api}/{what}?poly={self.polygon()}{tail}"


class Values(Questions):
    """Random questions about the points' values: sums, averages and how many different names there are, of all points, by name or by time; map tiles, counts and lists of the
    points that meet conditions."""

    def __init__(self, native, name, seed, area=WORLD):
        super().__init__(native, name, seed, area)
        api = f"/api/datasets/{name}"
        self.columns = {c["name"]: c for c in next(d for d in native.json("/api/datasets")["datasets"] if d["id"] == name)["columns"]}
        self.names = {k: [g["name"] for g in native.json(f"{api}/values?by={k}")["groups"] if g["name"] is not None] for k, c in self.columns.items() if "names" in c}
        self.numbers = {k: (g["least"], g["most"]) for k in self.columns if k not in self.names for g in [native.json(f"{api}/values?of={k}")]}

    def condition(self, column):
        rng = self.rng
        if rng.random() < 0.1:
            return rng.choice(["", "any"])
        if column in self.names:
            return ",".join(re.sub("[%,;]", lambda m: f"%{ord(m[0]):02X}", n) for n in rng.sample(self.names[column], min(rng.choice([1, 1, 2, 5]), len(self.names[column]))))
        (least, most), d = self.numbers[column], self.columns[column]["decimals"]
        low, high = sorted(least + (most - least) * rng.random() ** 2 for _ in "ab")
        return rng.choice([f"{low:.{d}f}..{high:.{d}f}", f"{low:.{d}f}..", f"..{high:.{d}f}", f"{low:.{d}f}"])

    def one(self):
        rng, api = self.rng, f"/api/datasets/{self.name}"
        ask = {}
        if some := rng.sample(list(self.columns), rng.choice([0, 1, 1, 2, 3])):
            ask["where"] = ";".join(f"{c}:{self.condition(c)}" for c in some)
        if self.first is not None and rng.random() < 0.6:
            ask["t0"], ask["t1"] = self.window()
        number = rng.choice([*self.numbers, *self.numbers, *self.names, None])  # or how many different names there are
        kind = rng.choice(["values"] * 5 + ["tile"] * 4 + ["count", "list"])
        if kind == "tile":
            z, x, y = self.tile()
            if number and rng.random() < 0.7:
                ask["of"] = number
            return f"/tiles/{self.name}/{z}/{x}/{y}.{'counts' if 'of' in ask or rng.random() < 0.5 else 'png'}?{urllib.parse.urlencode(ask)}".rstrip("?")
        place = rng.choice(["box", "box", "view", "poly"] + ["world"] * (kind == "values"))
        if place != "world":
            ask["poly" if place == "poly" else "bbox"] = self.polygon() if place == "poly" else self.view() if place == "view" else self.box(largest=-1 if kind == "list" else 0.7)
        if kind == "list":
            return f"{api}/export.csv?{urllib.parse.urlencode({**ask, 'limit': rng.choice([1, 20, 500]), 'include_values': 1, **({'include_time': 1} if rng.random() < 0.5 else {})})}"
        if kind == "values":
            if number:
                ask["of"] = number
            how = rng.random()
            if how < 0.35 and self.names:
                ask["by"] = rng.choice(list(self.names))
                if rng.random() < 0.5:
                    ask["limit"] = rng.choice([1, 10, 1000])
            elif how < 0.7 and self.first is not None:
                ask["every"] = max(1, ((ask["t1"] - ask["t0"]) if "t0" in ask else self.last - self.first) // rng.randint(1, 300))
                if rng.random() < 0.7:  # whole time steps: a file that doesn't know the seconds refuses others
                    ask["every"] = -(-ask["every"] // self.step) * self.step
            if rng.random() < 0.3:
                ask["format"] = "csv"
        return f"{api}/{kind}?{urllib.parse.urlencode(ask)}"


def like_the_server(program, site, files, seed):
    """600 random questions about the values of each of these files, {id: path in the folder `site`}, to the browser reader and to `program`. The answers must be the same, though
    the web server gives a wrong one in ten times. How many there were, by kind."""
    def ask(job):
        name, seed, tight = job
        here, web, c = Native(program, site / files[name]), Web(site), collections.Counter()
        q, reader = Values(here, name, seed), Reader(**({"KEEP": 1, "MOST": 6, "STORE": 3} if tight else {}))
        web.tell(faults=0.1, seed=seed)
        for i in range(0, 200, 10):
            if i % 40 == 0:
                if i > 0:
                    reader.close_dataset(name)
                said = reader.open(web.url(files[name]))
                assert not said["errors"], said
            paths = [q.one() for _ in range(10)]
            for path, got in zip(paths, reader.view(paths) if tight else [reader.get(p) for p in paths]):
                want = here.get(path)
                if got["status"] in (500, 502, 503, 504) and want[0] == 200:  # one part was refused three or five times in a row: the page says so, and it can be asked again
                    c["refused at first"] += 1
                    got = reader.get(path)
                assert same(want, got), (name, path, want[0], want[2][:200], got["status"], got["body"][:200])
                c["same"] += 1
                c["values"] += want[0] == 200 and ("/values?" in path or "of=" in path or "where=" in path)
                c["different"] += want[0] == 200 and any(f"of={k}" in path for k in q.names)
        c["wrong answers of the server"] = sum(v for k, v in web.tell()["faults"].items() if k != "store")
        for p in (reader, here, web):
            p.close()
        return c

    with concurrent.futures.ThreadPoolExecutor(9) as pool:
        return sum(pool.map(ask, ((name, seed + 7 * k, k % 2 == 1) for k in range(3) for name in files)), collections.Counter())


class Zonal:
    """Random questions about a dataset's zones, most of them about times that have points."""

    def __init__(self, native, name, seed):
        self.rng, self.name, self.sets = random.Random(seed), name, []
        self.time = next(d for d in native.json("/api/datasets")["datasets"] if d["id"] == name).get("time")
        for z in native.json(f"/api/datasets/{name}/zonal")["zones"]:
            self.sets.append((z["name"], z["zv"], [c["id"] for c in native.json(f"/api/datasets/{name}/zonal?zones={z['name']}")["counts"]]))

    def one(self):
        rng, t = self.rng, self.time
        name, zv, ids = rng.choice(self.sets)
        q = f"/api/datasets/{self.name}/zonal"
        if rng.random() < 0.03:
            return q
        q += f"?zones={name}"
        if t and rng.random() < 0.75:
            length = int((t["max"] - t["min"]) * 10 ** rng.uniform(-4, 0.1))
            a = rng.randrange(t["min"] - length // 2, t["max"])
            if "grid" in t and rng.random() < 0.8:  # it knows the points' seconds: then a table refuses windows that cut a time step
                a -= (a - t["grid"]) % t["step"]
                length += -(length + 1) % t["step"]
            q += f"&t0={a}&t1={a + length}"
            if rng.random() < 0.6:
                q += f"&every={max(1, -(-(length + 1) // t['step'] // rng.randrange(1, 300))) * t['step']}"
        if rng.random() < 0.2:
            q += "&zone=" + urllib.parse.quote(rng.choice(ids))
        if rng.random() < 0.4:
            q += "&format=" + rng.choice(["json", "csv", "gpzone"])
        # The versions of the data and of the zones, or older ones
        for name, right, share in (("snapshot", "{v}", 0.5), ("zv", zv, 0.4)):
            chance = rng.random()
            if chance < share:
                q += f"&{name}={right if chance > 0.05 else '0123456789abcdef' * 2}"
        return q

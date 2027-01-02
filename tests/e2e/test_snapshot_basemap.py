"""?snapshot= on /count, /histogram and /export.csv, and `serve --basemap URL|none [--basemap-credit TEXT]`
(step 42): pinned answers against a Python loop over the points, every refusal, a .gpsm changed by another
process while clients ask with snapshots, the options' refusals, the CSP header, /api/datasets, and the map
page in headless Chrome with a small tile server of our own."""
import http.client
import http.server
import importlib.util
import json
import math
import os
import pathlib
import random
import re
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

E2E = pathlib.Path(__file__).resolve().parent
BIN = os.environ.get("GPSTILES_BIN", str(E2E.parents[1] / "build" / "gpstiles"))
FI_BIN = os.environ.get("GPSTILES_FI_BIN") or str(pathlib.Path(BIN).parent / "tests" / "gpstiles-fi")  # it can make reads slow
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
ANCHOR, STEP = 1700000000, 60
BBOX = (-74.0, 40.6, -73.8, 40.9)  # cuts the points' area (lon -74.04 .. -73.92) on its west side
OLD_CSP = ("default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data: blob: "
           "https://tile.openstreetmap.org; connect-src 'self'; base-uri 'none'; form-action 'none'; "
           "frame-ancestors 'none'")


def run(*args):
    r = subprocess.run([BIN, *map(str, args)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, (args, r.stdout, r.stderr)
    return r.stdout


def points(seed, n, day):
    rng = random.Random(seed)
    base = ANCHOR + (day * 1200 + 50) * STEP
    return [(-74.04 + rng.random() * 0.12, 40.69 + rng.random() * 0.12, base + i * STEP + i % 53) for i in range(n)]


def build(folder, name, pts, grid=False, ext="gpt2"):
    raw, pts_file, out = folder / f"{name}.bin", folder / f"{name}.pts", folder / f"{name}.{ext}"
    timed = ext == "gpt2"  # a .gpt has no times, and so no version
    raw.write_bytes(b"".join(struct.pack("<ddq", *p) if timed else struct.pack("<dd", *p[:2]) for p in pts))
    run("import", "--raw", "24" if timed else "16", "--strict", "-o", pts_file, raw)
    run("build", *(["--grid", f"{ANCHOR}:{STEP}", "--slot", "0"] if grid else ["--time-step", "60"] if timed else []),
        "-o", out, pts_file)
    return out


def in_box(pts):
    """The points inside BBOX, by a plain loop (no point is near an edge, so rounding can't matter)."""
    w, s, e, n = BBOX
    assert all(min(abs(lon - w), abs(lon - e), abs(lat - s), abs(lat - n)) > 1e-5 for lon, lat, _ in pts)
    return sum(w <= lon <= e and s <= lat <= n for lon, lat, _ in pts)


class Server:
    def __init__(self, *datasets, extra=(), fault="", files="", env=(), command="serve"):
        """`files`: the process may have so many open; "-S N": but it may ask for more"""
        self.log = tempfile.TemporaryFile()
        limit = ("/bin/sh", "-c", 'ulimit ${0% *} -n ${0#* } && exec "$@"', f" {files}" if isinstance(files, int) else files) if files else ()
        self.proc = subprocess.Popen([*limit, FI_BIN if fault else BIN, command, "--port", "0", *map(str, extra), *map(str, datasets)],
                                     stdout=subprocess.PIPE, stderr=self.log, text=True, env={**os.environ, "GPSTILES_FAULT": fault, **dict(env)})
        line = self.proc.stdout.readline()
        m = re.search(r"http://127\.0\.0\.1:(\d+)/", line)
        if not m:
            self.__exit__()
            raise RuntimeError(f"server did not start: {line!r}")
        self.port = int(m.group(1))

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.proc.kill()
        self.proc.wait()
        self.proc.stdout.close()
        self.log.close()

    def get(self, path, method="GET"):
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", method=method)
        try:
            with OPENER.open(req, timeout=20) as r:
                return r.status, {k.lower(): v for k, v in r.headers.items()}, r.read()
        except urllib.error.HTTPError as e:
            return e.code, {k.lower(): v for k, v in e.headers.items()}, e.read()

    def json(self, path):
        status, _, body = self.get(path)
        assert status == 200, (path, status, body)
        return json.loads(body)

    def version(self, ds):
        return next(d for d in self.json("/api/datasets")["datasets"] if d["id"] == ds).get("v")


def q(ds, what, snap=None, extra=""):
    box = ",".join(map(str, BBOX))
    tail = {"count": "", "histogram": "&bins=64", "export.csv": "&include_time=1"}[what]
    return f"/api/datasets/{ds}/{what}?bbox={box}{tail}{extra}" + (f"&snapshot={snap}" if snap is not None else "")


def answer(server, ds, what, snap):
    """(status, the number of points it reports, body) of one pinned request."""
    status, headers, body = server.get(q(ds, what, snap))
    if status != 200:
        return status, None, body
    if what == "count":
        return status, json.loads(body)["count"], body
    if what == "histogram":
        return status, json.loads(body)["total"], body
    rows = body.decode().splitlines()[1:]
    assert int(headers["x-rows"]) == len(rows), headers
    return status, int(headers["x-total-points"]), body


def test_snapshot_of_the_current_version_answers_as_without_it():
    """catches: ?snapshot= rejected as an unknown parameter, or changing the answer (a filter, a different
    view) on .gpt2 and .gpsm, for /count, /histogram and /export.csv"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        a, b = points(1, 70, 0), points(2, 50, 1)
        single = build(tmp, "single", a + b)
        segs = [build(tmp, "s0", a, grid=True), build(tmp, "s1", b, grid=True)]
        man = tmp / "store" / "multi.gpsm"
        man.parent.mkdir()
        run("manifest", "add", man, *segs)
        want = in_box(a + b)
        assert 0 < want < len(a + b)
        with Server(single, man) as server:
            for ds in ("single", "multi"):
                v = server.version(ds)
                assert re.fullmatch(r"[0-9a-f]{32}", v), v
                for what in ("count", "histogram", "export.csv"):
                    s0, n0, plain = answer(server, ds, what, None)
                    s1, n1, pinned = answer(server, ds, what, v)
                    assert s0 == s1 == 200 and n0 == n1 == want and plain == pinned, (ds, what, s1, n1, want)
                st, _, body = server.get(q(ds, "count", v).replace("bbox=-74.0,40.6,-73.8,40.9",
                                                                     "poly=-74.0,40.6,-73.8,40.6,-73.8,40.9,-74.0,40.9"))
                assert st == 200 and json.loads(body)["count"] == want, (st, body)


def test_every_snapshot_refusal_with_its_status_and_text():
    """catches: a wrong or missing status or text for a bad, repeated, badly escaped or foreign snapshot, a
    snapshot accepted on a .gpt without versions, 409 without no-store or not counted in /metrics, snapshot
    checked before the other parameters or after a polygon's shape, or points read before a 409"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pts = points(3, 60, 0)
        v2, v1 = build(tmp, "two", pts), build(tmp, "one", pts, ext="gpt")
        with Server(v2, v1, extra=["--cache-mib", "0"]) as server:
            v = server.version("two")
            assert server.version("one") is None
            other = "0" * 32 if v != "0" * 32 else "1" * 32
            bad = "snapshot must be a version (v) from /api/datasets"
            for what in ("count", "histogram", "export.csv"):
                cases = [("a" * 33, bad), ("", bad), ("abc.def", bad), ("%2F", bad), ("%zz", "snapshot has a bad %-escape"),
                         (f"{v}&snapshot={v}", "snapshot is given more than once")]
                for snap, text in cases:
                    st, h, body = server.get(q("two", what, snap))
                    assert (st, body) == (400, f"400 {text}\n".encode()), (what, snap, st, body)
                st, _, body = server.get(q("one", what, "abc").replace("&include_time=1", ""))
                text = b"dataset has no time index" if what == "histogram" else b"dataset has no version (v)"
                assert (st, body) == (400, b"400 " + text + b"\n"), (what, st, body)
                for method in ("GET", "HEAD"):
                    st, h, body = server.get(q("two", what, other), method)
                    want = f"409 the dataset's version is now {v}\n".encode() if method == "GET" else b""
                    assert (st, body) == (409, want) and h["cache-control"] == "no-store", (what, method, st, h, body)
            # The other parameters are checked first.
            box = ",".join(map(str, BBOX))
            for path, text in [("/api/datasets/two/count?snapshot=!", "bbox=west,south,east,north is required"),
                               (f"/api/datasets/two/count?bbox={box}&t0=5&snapshot=!", "t0 and t1 must both be set"),
                               (f"/api/datasets/two/histogram?bbox={box}&bins=7&snapshot=!", "bins must be 64, 128, or 256"),
                               (f"/api/datasets/two/export.csv?bbox={box}&limit=0&snapshot=!",
                                "limit must be a whole number from 1 to 1000000"),
                               (f"/api/datasets/two/count?bbox=1,2,3&snapshot={other}", None)]:
                st, _, body = server.get(path)
                assert st == 400 and (text is None or body == f"400 {text}\n".encode()), (path, st, body)
            # A polygon's shape is judged last, also when its text is far too long.
            long, limit = "poly exceeds 3199 decoded bytes", "poly must list 3 to 64 lon,lat vertices"
            for what in ("count", "histogram", "export.csv"):
                for poly, *shape in [("1" * 3200, 422, long), ("1" * 5000, 422, long), ("1,1,2,2", 400, None)]:
                    for snap, status, text in [("", *shape), (f"&snapshot={v}", *shape),
                                               (f"&snapshot={other}", 409, f"the dataset's version is now {v}"),
                                               ("&snapshot=%zz", 400, "snapshot has a bad %-escape")]:
                        url = f"/api/datasets/two/{what}?poly={poly}{'&bins=64' if what == 'histogram' else ''}{snap}"
                        st, h, body = server.get(url)
                        assert st == status and (text is None or body == f"{st} {text}\n".encode()), (what, poly[:9], snap, st, body)
                        assert h["cache-control"] == "no-store", (what, poly[:9], snap, h)
                assert server.get(f"/api/datasets/two/{what}?poly={'&bins=64' if what == 'histogram' else ''}&snapshot={other}")[::2] == (
                    400, f"400 {limit}\n".encode())  # no text at all is a missing parameter
            for what, text in [("count", "count takes bbox or poly and optional t0, t1, where, snapshot"),
                               ("histogram", "histogram takes bbox or poly, bins and optional snapshot"),
                               ("export.csv", "export takes bbox or poly, optional limit, order, every, t0, t1, where, include_time, include_values, snapshot")]:
                st, _, body = server.get(f"/api/datasets/two/{what}?bbox={box}&snap=1")
                assert (st, body) == (400, f"400 unknown parameter: {text}\n".encode()), (what, st, body)

            def reads():
                text = server.get("/metrics")[2].decode()
                return int(re.search(r"^gpstiles_chunk_reads_total (\d+)$", text, re.M).group(1)), text
            before, _ = reads()
            for what in ("count", "histogram", "export.csv"):
                assert server.get(q("two", what, other))[0] == 409
            after, text = reads()
            assert after == before, (before, after)  # a 409 reads no point
            assert answer(server, "two", "count", v)[1] == in_box(pts) and reads()[0] > after  # the counter works
            for route in ("count", "histogram", "export"):
                assert f'gpstiles_http_requests_total{{route="{route}",code="409"}} 6\n' in text, (route, text)


def test_snapshots_while_another_process_adds_and_drops_segments():
    """catches: the snapshot compared with another view than the one that answers (the reactor's current one,
    or the one before a reload), so a pinned request gets another version's answer, or a 409 naming a
    version that never existed"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        seg_pts = {"s0": points(10, 40, 0), "s1": points(11, 70, 1), "s2": points(12, 110, 2)}
        segs = {k: build(tmp, k, p, grid=True) for k, p in seg_pts.items()}
        store = tmp / "store"
        store.mkdir()
        man = store / "live.gpsm"
        run("manifest", "add", man, segs["s0"])
        files = {"s0": next(store.glob("live.s0.*.gpt2")).name}
        with Server(man) as server:
            truth = {}  # version -> the segments it is made of, as the mutator committed them
            lock = threading.Lock()

            def record(state):
                st, _, body = server.get("/api/datasets/live")  # waits for the reload of this commit
                assert st == 200, (st, body)
                v = json.loads(body)["v"]
                with lock:
                    assert truth.setdefault(v, state) == state, (v, truth[v], state)

            record(frozenset({"s0"}))
            v_first = next(iter(truth))
            stop, seen, errors = threading.Event(), [], []

            def client(tid):
                rng, last = random.Random(tid), v_first
                try:
                    while not stop.is_set():
                        snap = v_first if rng.random() < 0.2 else last if rng.random() < 0.5 else server.version("live")
                        what = ("count", "histogram", "export.csv")[rng.randrange(3)]
                        st, n, body = answer(server, "live", what, snap)
                        if st == 409:
                            m = re.fullmatch(rb"409 the dataset's version is now ([0-9a-f]{32})\n", body)
                            assert m and m.group(1).decode() != snap, body
                            last = m.group(1).decode()
                            seen.append((snap, what, 409, last))
                        else:
                            assert st == 200, (st, body)
                            seen.append((snap, what, 200, n))
                except Exception as exc:  # reported by the main thread
                    errors.append(repr(exc))

            threads = [threading.Thread(target=client, args=(t,), daemon=True) for t in range(4)]
            for t in threads:
                t.start()
            state = {"s0"}
            try:
                deadline = time.monotonic() + 6
                rng = random.Random(42)
                while time.monotonic() < deadline and not errors:
                    out_ = sorted({"s0", "s1", "s2"} - state)
                    if out_ and (len(state) == 1 or rng.random() < 0.5):
                        k = rng.choice(out_)
                        before = set(store.glob("live.s0.*.gpt2"))
                        run("manifest", "add", man, segs[k])
                        new = set(store.glob("live.s0.*.gpt2")) - before
                        files[k] = new.pop().name if new else files[k]
                        state.add(k)
                    else:
                        k = rng.choice(sorted(state))
                        run("manifest", "drop", man, "--file", files[k])
                        state.discard(k)
                    record(frozenset(state))
                    time.sleep(0.03)
            finally:
                stop.set()
                for t in threads:
                    t.join(30)
            assert not errors, errors[:3]
            assert len(truth) >= 10, truth
            ok = [s for s in seen if s[2] == 200]
            conflicts = [s for s in seen if s[2] == 409]
            assert len(ok) > 50 and len(conflicts) > 10, (len(ok), len(conflicts))
            for snap, what, _, n in ok:
                assert snap in truth, (snap, what)
                want = in_box([p for k in truth[snap] for p in seg_pts[k]])
                assert n == want, (what, snap, sorted(truth[snap]), n, want)
            for snap, what, _, now in conflicts:
                assert now in truth and snap in truth, (snap, now)


def test_a_damaged_header_is_told_before_another_version():
    """catches: an export (or a count) that names an old version answered with 409, though the file's header was changed
    behind the server's back and nobody can say any more which version it is"""
    with tempfile.TemporaryDirectory() as tmp:
        for what in ("count", "histogram", "export.csv"):
            path = build(pathlib.Path(tmp), "d-" + what[:5], points(4, 60, 0))
            with Server(path) as server:
                v = server.version(path.stem)
                assert server.get(q(path.stem, what, v))[0] == 200
                before = path.stat()
                with open(path, "r+b") as f:
                    f.seek(8)
                    f.write(b"\xff\xff")
                os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))  # only the ctime shows it
                st, _, body = server.get(q(path.stem, what, "0" * 32))
                assert (st, body) == (500, b"500 corrupt dataset\n"), (what, st, body)


def test_a_waiting_request_is_answered_from_the_version_it_came_with():
    """catches: a request that waited for a worker while a day of data was added answered from the new data although
    it names the old version, or refused although the version it names was the current one when it came"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        old, new = points(20, 40, 0), points(21, 70, 1)
        segs = [build(tmp, f"q{i}", pts, grid=True) for i, pts in enumerate((old, new))]
        big = build(tmp, "big", [(lon, lat, ANCHOR + i % 1000) for i, (lon, lat, _) in enumerate(points(22, 100_000, 0))])
        (tmp / "store").mkdir()
        man = tmp / "store" / "live.gpsm"
        run("manifest", "add", man, segs[0])
        with Server(man, big) as server:
            def metric(line):
                end = time.monotonic() + 20
                while line not in server.get("/metrics")[2].decode():
                    assert time.monotonic() < end, line
                    time.sleep(0.02)
            v1, slow, got = server.version("live"), [], []
            try:
                for _ in range(4):  # four slow readers keep all four export workers busy
                    sock = socket.create_connection(("127.0.0.1", server.port), timeout=20)
                    slow.append(sock)
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    sock.sendall(f"GET {q('big', 'export.csv')} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n".encode())
                    head = sock.recv(64)
                    assert head.startswith(b"HTTP/1.1 200 OK"), head
                metric('gpstiles_workers_busy{pool="export"} 4')
                waiting = threading.Thread(target=lambda: got.append(answer(server, "live", "export.csv", v1)))
                waiting.start()
                metric('gpstiles_queue_depth{queue="export"} 1')
                run("manifest", "add", man, segs[1])
                v2 = server.version("live")
                assert v2 != v1 and not got
            finally:
                for sock in slow:
                    sock.close()
            waiting.join(30)
            assert got[0][:2] == (200, in_box(old)), got
            assert answer(server, "live", "export.csv", v2)[:2] == (200, in_box(old + new))
            assert answer(server, "live", "export.csv", v1)[::2] == (409, f"409 the dataset's version is now {v2}\n".encode())


def serve_fails(*args):
    """(exit code, stdout, stderr lines) of `gpstiles serve` with these arguments and a dataset that is never
    opened (option errors come first)."""
    r = subprocess.run([BIN, "serve", "--port", "0", *[a if isinstance(a, bytes) else str(a) for a in args],
                        "/nonexistent/x.gpt2"], capture_output=True, timeout=30)
    return r.returncode, r.stdout, r.stderr.decode(errors="replace").split("\n")[:-1]


def test_every_answer_names_the_version_it_is_of():
    """catches: an answer without X-Snapshot, or with the name of the version before or after it, so that a page puts numbers of two versions together: on every route, as a whole answer, for HEAD, as a 304, and in the moment in which data is added (step 46)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        old, new = points(30, 60, 0), points(31, 80, 1)
        segs = [build(tmp, f"n{i}", pts, grid=True) for i, pts in enumerate((old, new))]
        (tmp / "store").mkdir()
        man = tmp / "store" / "live.gpsm"
        run("manifest", "add", man, segs[0])
        box, time_of = "bbox=" + ",".join(map(str, BBOX)), f"t0={ANCHOR}&t1={ANCHOR + 1000 * STEP}"

        def routes(ds, v):
            tile, times = f"/tiles/{ds}/8/75/96", [] if v is None else [f"?{time_of}&v={v}", f"?{time_of}&v=0"]
            for query in ["", "?v=0", *([f"?v={v}"] if v else []), *times]:
                yield from (f"{tile}.png{query}", f"{tile}.counts{query}")
            yield from (f"/api/datasets/{ds}/{what}" for what in (f"count?{box}", f"hotspots?{box}&k=3"))
            if v:
                yield f"{tile}.png?{time_of}&t0b={ANCHOR}&t1b={ANCHOR + 50 * STEP}"
                yield from (f"/api/datasets/{ds}/{what}" for what in (f"count?{box}&{time_of}&snapshot={v}", f"histogram?{box}&bins=64"))

        def ask(server, path, method="GET", **headers):
            req = urllib.request.Request(f"http://127.0.0.1:{server.port}{path}", method=method, headers=headers)
            try:
                with OPENER.open(req, timeout=20) as r:
                    return r.status, r.headers
            except urllib.error.HTTPError as e:
                return e.code, e.headers

        def check(server, ds, asked, v):
            """Every route, asked with the version `asked`, answers with `v`. -> how many of the answers were a 304"""
            short = 0
            for path in routes(ds, asked):
                status, headers = ask(server, path)
                if status == 409:
                    assert asked != v and f"snapshot={asked}" in path, path
                    continue
                assert (status, headers["X-Snapshot"]) == (200, v), (path, status, headers["X-Snapshot"], v)
                assert ask(server, path, "HEAD")[1]["X-Snapshot"] == v, path
                status, any_one = ask(server, path, **{"If-None-Match": "*"})
                assert (status, any_one["X-Snapshot"]) == (304, v), (path, status, any_one["X-Snapshot"], v)
                if headers["ETag"]:
                    status, again = ask(server, path, **{"If-None-Match": headers["ETag"]})
                    assert (status, again["X-Snapshot"]) == (304, v), (path, status, again["X-Snapshot"], v)
                    short += 1
                final = "immutable" in (headers["Cache-Control"] or "")
                assert final == (v is not None and f"v={v}" in path and "/tiles/" in path), (path, headers["Cache-Control"])
            return short
        busy, few = tmp / "store" / "busy.gpsm", [build(tmp, f"few{i}", points(33 + i, 50, 40 + i), grid=True) for i in range(4)]
        run("manifest", "add", busy, build(tmp, "many", points(32, 40_000, 0), grid=True))
        with Server(man, build(tmp, "single", old), build(tmp, "plain", old, ext="gpt"), busy) as server:
            v1 = server.version("live")
            assert server.version("plain") is None and re.fullmatch("[0-9a-f]{32}", v1)
            for ds in ("live", "single", "plain"):
                assert check(server, ds, server.version(ds), server.version(ds)) >= 4, ds
            adding, seen, end = threading.Thread(target=run, args=("manifest", "add", man, segs[1])), set(), time.monotonic() + 20
            while len(seen) < 2 and time.monotonic() < end:
                for kind in ("png", "counts"):
                    _, headers = ask(server, f"/tiles/live/0/0/0.{kind}?v={v1}")
                    seen.add((headers["X-Snapshot"], headers["X-Points"]))
                if adding.ident is None:
                    adding.start()  # the version before has been asked by now
            adding.join()
            v2 = server.version("live")
            assert v1 != v2 and seen == {(v1, "60"), (v2, "140")}, seen
            check(server, "live", v1, v2)
            check(server, "live", v2, v2)
            # Twelve clients ask all the time, so that some answers are half ready when data are added: they are named after what is in them.
            want, seen, end = {(server.version("busy"), "40000")}, [set() for _ in range(12)], time.monotonic() + 20

            def ask_on(mine):
                line = http.client.HTTPConnection("127.0.0.1", server.port, timeout=20)
                while time.monotonic() < end and not any(points == "40200" for _, points in mine):
                    line.request("GET", f"/tiles/busy/9/150/192.counts?{time_of}")
                    reply = line.getresponse()
                    reply.read()
                    mine.add((reply.headers["X-Snapshot"], reply.headers["X-Points"]))
                line.close()
            time_of = f"t0={ANCHOR}&t1={ANCHOR + 60_000 * STEP}"
            clients = [threading.Thread(target=ask_on, args=(mine,)) for mine in seen]
            for client in clients:
                client.start()
            for i, file in enumerate(few):  # the next data come when somebody has seen the ones before
                while not any(points == str(40_000 + 50 * i) for _, points in set().union(*seen)) and time.monotonic() < end:
                    time.sleep(0.01)
                before = server.version("busy")
                run("manifest", "add", busy, file)
                while server.version("busy") == before and time.monotonic() < end:
                    time.sleep(0.01)
                want.add((server.version("busy"), str(40_050 + 50 * i)))
            for client in clients:
                client.join()
            assert len(want) == 5 and set().union(*seen) == want, (set().union(*seen), want)
        # What is under way when data are added is named after what is in it. Each read takes a millisecond here and nothing is kept, so that
        # comparing two times takes more than three times as long as opening the new version, which lies ready beside it.
        ready = pathlib.Path(shutil.copytree(busy.parent, tmp / "ready"))
        run("manifest", "add", ready / busy.name, build(tmp, "few4", points(37, 50, 44), grid=True))
        with Server(busy, extra=("--cache-mib", 0), fault="pread:1:slow:sticky") as server:
            before, line, half = server.version("busy"), http.client.HTTPConnection("127.0.0.1", server.port, timeout=60), ANCHOR + 20_000 * STEP
            line.request("GET", f"/api/datasets/busy/hotspots?{box}&t0={ANCHOR}&t1={half}&t0b={half + STEP}&t1b={half + 20_000 * STEP}&k=8")
            end = time.monotonic() + 20
            while b'gpstiles_workers_busy{pool="count"} 1' not in server.get("/metrics")[2] and time.monotonic() < end:
                time.sleep(0.005)
            for file in sorted(ready.iterdir(), key=lambda file: file.name == busy.name):  # the manifest comes last
                os.replace(file, busy.parent / file.name)
            while server.version("busy") == before and time.monotonic() < end:
                time.sleep(0.005)
            assert server.version("busy") != before and not select.select([line.sock], [], [], 0)[0], "the answer came first"
            reply = line.getresponse()
            assert (reply.status, reply.headers["X-Snapshot"]) == (200, before), (reply.status, reply.headers["X-Snapshot"], before)
            line.close()


def test_wrong_basemap_values_exit_2_with_one_line():
    """catches: a base map URL that could break the CSP header, the JSON or Leaflet (other schemes, no
    {z}/{x}/{y}, {s}, quotes, ;, too long), or a credit that isn't short UTF-8 text without controls,
    accepted; or a refusal that is not exit 2 with one line"""
    good = "https://tiles.example.com:8443/a/{z}/{x}/{y}.png"
    urls = ["ftp://h/{z}/{x}/{y}", "https://h/{z}/{x}.png", "https://h/{z}/{x}/{y}/{z}", "https://{s}.h/{z}/{x}/{y}",
            "https://h/{s}/{z}/{x}/{y}", "https://h", "https:///{z}/{x}/{y}", "https://h/t#{z}/{x}/{y}", "https://h/{z}/{x}/{y}#a", "https://h:99999/{z}/{x}/{y}",
            "https://h_x/{z}/{x}/{y}", "https://h/{z}/{x}/{y}?a b", "https://h/{z}/{x}/{y}\"", "https://h/{z}/{x}/{y}'",
            "https://h/{z}/{x}/{y}<", "https://h/{z}/{x}/{y}>", "https://h/{z}/{x}/{y};", "https://h/{z}/{x}/{y},",
            "https://h/{z}/{x}/{y}\\", "https://h/{z}/{x}/{y}\x7f", "https://h/{z}/{x}/{y}é", "https://h/{z}/{x}/{y}{q}",
            "https://h/" + "a" * 495 + "/{z}/{x}/{y}", "none ", "None", ""]
    assert len("https://h/" + "a" * 495 + "/{z}/{x}/{y}") == 517
    for url in urls:
        code, out, err = serve_fails("--basemap", url)
        assert code == 2 and out == b"" and len(err) == 1 and "bad --basemap" in err[0], (url, code, err)
    code, _, err = serve_fails("--basemap", "https://h/{s}/{z}/{x}/{y}")
    assert "{s}" in err[0], err
    credits = [b"", b"a" * 201, "é".encode() * 100 + b"a", b"a\x01", b"a\x7f", b"\x1b[31m", b"a\xc2\x85", b"\xff",
               b"\xc0\xaf", b"\xe0\x80\xaf", b"\xed\xa0\x80", b"\xf4\x90\x80\x80", b"\xe2\x82", b"\x80"]
    for credit in credits:
        code, out, err = serve_fails("--basemap", good, "--basemap-credit", credit)
        assert code == 2 and out == b"" and len(err) == 1 and "bad --basemap-credit" in err[0], (credit, code, err)
    for args in (["--basemap-credit", "x"], ["--basemap", "none", "--basemap-credit", "x"], ["--basemap"]):
        code, out, err = serve_fails(*args)
        assert code == 2 and len(err) == 1, (args, code, err)
    # The limits themselves are allowed: the server starts (and fails on the missing file, exit 1).
    longest = "https://h/" + "a" * 490 + "/{z}/{x}/{y}"
    assert len(longest) == 512
    for args in (["--basemap", longest], ["--basemap", good, "--basemap-credit", "é".encode() * 100],
                 ["--basemap", "none"], ["--basemap", "http://10.0.0.1/{y}/{x}/{z}"]):
        code, _, err = serve_fails(*args)
        assert code == 1 and "bad" not in " ".join(err), (args, code, err)


def test_basemap_in_the_csp_and_api_datasets():
    """catches: the default CSP or /api/datasets changed, OpenStreetMap still allowed with another base map or
    with none, the origin cut wrong, the credit not escaped in JSON, or a wrong default credit"""
    with tempfile.TemporaryDirectory() as tmp:
        path = build(pathlib.Path(tmp), "d", points(5, 20, 0))
        with Server(path) as server:
            st, h, _ = server.get("/")
            assert h["content-security-policy"] == OLD_CSP, h
            assert "basemap" not in server.json("/api/datasets")
        url = "http://127.0.0.1:9/t/{z}/{x}/{y}.png?k=1&x=%41"
        credit = 'Tiles \\ "Q" <b>&amp;</b> ✓'
        for extra, origin, member in [
                (["--basemap", url, "--basemap-credit", credit], " http://127.0.0.1:9", {"url": url, "credit": credit}),
                (["--basemap", "https://maps.example.com:8443/{z}/{x}/{y}"], " https://maps.example.com:8443",
                 {"url": "https://maps.example.com:8443/{z}/{x}/{y}", "credit": "maps.example.com"}),
                (["--basemap", "none", "--allow-frame-origin", "https://a.example"], "", None)]:
            with Server(path, extra=extra) as server:
                st, h, _ = server.get("/")
                fa = "'self' https://a.example" if "--allow-frame-origin" in extra else "'none'"
                want = OLD_CSP.replace(" https://tile.openstreetmap.org", origin)
                want = want[:want.rindex("frame-ancestors ") + len("frame-ancestors ")] + fa
                assert st == 200 and h["content-security-policy"] == want, (extra, h)
                doc = server.json("/api/datasets")
                assert "basemap" in doc and doc["basemap"] == member, (extra, doc)
                assert [d["id"] for d in doc["datasets"]] == ["d"]


class TileServer:
    """A tile server from the standard library that answers a 1 × 1 PNG and records every path asked."""
    PNG = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010806000000"
                        "1f15c4890000000d49444154789c6360000002000105fa12e5ce0000000049454e44ae426082")

    def __init__(self):
        paths = self.paths = []

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                paths.append(self.path)
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length", str(len(TileServer.PNG)))
                self.end_headers()
                self.wfile.write(TileServer.PNG)

            def log_message(self, *args):
                pass

        class Httpd(http.server.ThreadingHTTPServer):
            request_queue_size = 128  # Chrome asks for 30 tiles at once; of more than 5 waiting ones, some would be lost

        self.httpd = Httpd(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def browser_module():
    spec = importlib.util.spec_from_file_location("browser", E2E / "browser.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def net_browser(browser):
    class NetBrowser(browser.Browser):
        """Also keeps every request the page sends and every answer, in order (DevTools Network events)."""

        def __init__(self, *args, **kwargs):
            self.net = []
            super().__init__(*args, **kwargs)
            self.call("Network.enable")

        def _read(self, deadline):
            message = super()._read(deadline)
            if message.get("method") in ("Network.requestWillBeSent", "Network.loadingFinished"):
                self.net.append(message)
            return message

        def requests(self):
            self.js("0")
            return [m["params"]["request"]["url"] for m in self.net if m["method"] == "Network.requestWillBeSent"]

        def first_tile_after_datasets(self, prefix):
            """1 if the first request starting with prefix comes after the answer to /api/datasets."""
            self.js("0")
            ids, done = {}, None
            for i, m in enumerate(self.net):
                p = m["params"]
                if m["method"] == "Network.requestWillBeSent":
                    ids[p["requestId"]] = p["request"]["url"]
                    if p["request"]["url"].startswith(prefix):
                        return done is not None
                elif ids.get(p["requestId"], "").endswith("/api/datasets") and done is None:
                    done = i
            return None

    return NetBrowser


def tiles_for(bounds, z):
    """The z/x/y of every Web Mercator tile that the lat/lon bounds touch (the slippy-map formulas)."""
    (south, west), (north, east) = bounds
    n = 2 ** z

    def tx(lon):
        return math.floor((lon + 180) / 360 * n)

    def ty(lat):
        r = math.radians(lat)
        return math.floor((1 - math.log(math.tan(r) + 1 / math.cos(r)) / math.pi) / 2 * n)
    eps = 1e-9
    return {f"{z}/{x % n}/{y}" for x in range(tx(west + eps), tx(east - eps) + 1)
            for y in range(max(ty(north - eps), 0), min(ty(south + eps), n - 1) + 1)}


def test_the_page_uses_the_named_base_map_and_no_other_host():
    """catches: the page asking OpenStreetMap (or anything else) while another base map or none is set, a
    base tile asked before /api/datasets has answered, wrong z/x/y in the tile URL, the credit inserted as
    HTML, or the Base and Light switches left on screen with none"""
    browser = browser_module()
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    NetBrowser = net_browser(browser)
    with tempfile.TemporaryDirectory() as tmp:
        path = build(pathlib.Path(tmp), "d", points(6, 200, 0))
        tiles = TileServer()
        try:
            url = f"http://127.0.0.1:{tiles.port}/base/{{z}}/{{x}}/{{y}}.png"
            with Server(path, extra=["--basemap", url, "--basemap-credit", "<b>Tiles</b> & co"]) as server, \
                    NetBrowser() as page:
                page.open(f"http://127.0.0.1:{server.port}/")
                page.wait("document.querySelectorAll('.base-dark img.leaflet-tile-loaded').length > 0")

                def shown():
                    z, bounds = page.js("[map.getZoom(), (b => [[b.getSouth(), b.getWest()], [b.getNorth(), b.getEast()]])(map.getBounds())]")
                    return tiles_for(bounds, min(z, 19))

                def asked():
                    return {p[len("/base/"):-len(".png")] for p in list(tiles.paths)}
                deadline = time.monotonic() + 30
                while asked() != shown() and time.monotonic() < deadline:
                    time.sleep(0.1)
                time.sleep(1)  # nothing else may come
                assert all(p.startswith("/base/") and p.endswith(".png") for p in tiles.paths), tiles.paths
                assert asked() == shown(), (sorted(asked()), sorted(shown()))
                hosts = {urllib.parse.urlsplit(u).netloc for u in page.requests() if u.startswith("http")}
                assert hosts == {f"127.0.0.1:{server.port}", f"127.0.0.1:{tiles.port}"}, hosts
                assert page.first_tile_after_datasets(f"http://127.0.0.1:{tiles.port}/") is True
                credit = page.js("document.querySelector('.leaflet-control-attribution').textContent")
                assert "<b>Tiles</b> & co" in credit, credit
                assert page.js("document.querySelector('.leaflet-control-attribution b')") is None
                assert not page.problems(), page.problems()
            n_before = len(tiles.paths)
            with Server(path, extra=["--basemap", "none"]) as server, NetBrowser() as page:
                page.open(f"http://127.0.0.1:{server.port}/")
                page.wait("document.querySelectorAll('#map .heat-tile canvas').length > 0")
                time.sleep(1)
                hosts = {urllib.parse.urlsplit(u).netloc for u in page.requests() if u.startswith("http")}
                assert hosts == {f"127.0.0.1:{server.port}"}, hosts
                assert page.js("document.querySelectorAll('.base-dark').length") == 0
                for box in ("show-base", "light-base"):
                    assert page.js(f"getComputedStyle(document.getElementById('{box}').parentElement).display") == "none"
                assert page.js("getComputedStyle(document.getElementById('show-heat').parentElement).display") != "none"
                assert not page.problems(), page.problems()
            assert len(tiles.paths) == n_before
            with Server(path) as server, NetBrowser() as page:  # as before: OpenStreetMap, once the page knows
                page.open(f"http://127.0.0.1:{server.port}/")
                page.wait("document.querySelectorAll('#map .base-dark').length > 0")
                page.wait("document.querySelectorAll('#map .heat-tile canvas').length > 0")
                assert page.first_tile_after_datasets("https://tile.openstreetmap.org/") is True
                hosts = {urllib.parse.urlsplit(u).netloc for u in page.requests() if u.startswith("http")}
                assert hosts == {f"127.0.0.1:{server.port}", "tile.openstreetmap.org"}, hosts
                assert "OpenStreetMap" in page.js("document.querySelector('.leaflet-control-attribution').innerHTML")
        finally:
            tiles.close()

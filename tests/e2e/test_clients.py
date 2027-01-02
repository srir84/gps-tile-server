"""Step 52 end-to-end tests (TESTING.md section 9): many clients at the same moment. Everybody gets an answer, and who asks for little doesn't wait for those who ask for much."""
import collections
import http.server
import json
import os
import pathlib
import re
import resource
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

from test_fast_server import recv_http_response
from test_snapshot_basemap import Server
from test_values import EAST, NORTH, PAIRS, START, lat, lon, pairs_of_neighbors
from test_zones import feature, run, zones_file

SLOW = {"extra": ("--cache-mib", 0, "--workers", 8), "fault": "pread:1:slow:sticky"}  # each read takes a millisecond, and nothing is kept; 6 of 8 workers may count, 4 of them for long
ALL = "bbox=-10,-80,60,80"


class Client:
    """One connection that stays open, and can be asked many things, one after the other."""

    def __init__(self, server):
        self.line, self.rest = socket.create_connection(("127.0.0.1", server.port), timeout=120), b""

    def ask(self, path):
        self.line.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())

    def answer(self):
        status, head, body, self.rest = recv_http_response(self.line, self.rest)
        return status, head, body

    def get(self, path):
        self.ask(path)
        return self.answer()

    def will_leave_rudely(self):
        """leave() then throws away what comes, and the other side is told so at once (RST)."""
        self.line.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))

    def leave(self):
        self.line.close()


def many(server, n):
    """So many connections. macOS lets 128 wait until they are accepted and turns away the others: so it stops now and then until nobody waits."""
    clients = []
    for i in range(n):
        if i > 0 and i % 64 == 0:
            assert server.get("/healthz")[0] == 200
        clients.append(Client(server))
    return clients


AT_LEAST = [2 * sum(k % 100 >= v for k in range(PAIRS)) for v in range(100)]  # so many points have this speed or more


def quick(i):
    """A question that needs a few reads, and its answer"""
    return f"/api/datasets/pairs/count?{ALL}&where=speed:{i % 100}..", json.dumps({"id": "pairs", "count": AT_LEAST[i % 100]}, separators=(",", ":"))


# Two that need a single read
AT_ONCE = ((f"/api/datasets/pairs/count?{ALL}", f'"count":{2 * PAIRS}}}'), ("/api/datasets/pairs/values?of=speed", f'"sum":{2 * sum(k % 100 for k in range(PAIRS))}.0,'))

LONG_TILE = f"/tiles/pairs/0/0/0.counts?t0={START}&t1={START + 20000}", "40002"  # it takes long, but those who count leave places for a map


def long(i, seconds=20000):
    """Questions that go through thousands of seconds: a count, a sum and a tile, by turns. And what the answers must contain"""
    window, fit = f"t0={START}&t1={START + seconds + i}", [k % 100 for k in range(seconds + 1 + i)]
    if i % 3 == 0:
        return f"/api/datasets/pairs/count?{ALL}&{window}&where=speed:3..", f'"count":{2 * sum(v >= 3 for v in fit)}}}'
    if i % 3 == 1:
        return f"/api/datasets/pairs/values?of=speed&{window}", f'"points":{2 * len(fit)},"with_value":{2 * len(fit)},"sum":{2 * sum(fit)}.0,'
    return f"/tiles/pairs/0/0/0.counts?of=speed&{window}", f"{2 * len(fit)}"


def long_together(i):
    """A question that is a quick one for each of the 16 files of a manifest"""
    every, sums = 90 + i, collections.Counter()
    for k in range(16000):
        sums[(START + k) // every * every] += 2 * (k % 100)
    return f"/api/datasets/parts/values?of=speed&every={every}", lambda body: [(g["start"], g["sum"]) for g in json.loads(body)["groups"]] == sorted(sums.items())


def is_right(got, want):
    status, head, body = got
    return status == 200 and (want(body) if callable(want) else head["x-points"] == want if "x-points" in head else want in body.decode())


def those_who_count(server, pool="count"):
    """(answered at the moment, waiting); or those who want a tile, and count nothing ("api")"""
    text = server.get("/metrics")[2].decode()
    return tuple(int(re.search(rf'gpstiles_{what}="{pool}"}} (\d+)', text)[1]) for what in (r'workers_busy{pool', r'queue_depth{queue'))


def wait_until(what, seconds=60):
    end = time.monotonic() + seconds
    while not what():
        assert time.monotonic() < end, "it never came to that"
        time.sleep(0.002)


def four_go_on(server, least):
    """Waits until each long question has been looked at, and four of them go on. Then so many wait at least."""
    wait_until(lambda: (now := those_who_count(server))[0] == 4 or sum(now) == 0)
    busy, waiting = those_who_count(server)
    assert busy == 4 and waiting >= least, (busy, waiting)


def test_two_hundred_clients_at_once_get_their_answers():
    """catches: a question that is refused because others ask in the same moment (from the 21st client on, until step 52), a client that gets another one's answer, or one that is forgotten while it waits"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), **SLOW) as server:
        clients = many(server, 200)
        for i, client in enumerate(clients):
            client.ask(quick(i)[0])
        wait_until(lambda: those_who_count(server)[1] > 100)  # so that they really ask at once
        for turn in range(2):
            wrong = []
            for i, client in enumerate(clients):
                got = client.answer()
                wrong += [] if is_right(got, quick(i + turn)[1]) else [(i, got[0], got[2][:80])]
                if turn == 0:  # and the next question at once: a connection on which nobody asks for two seconds is closed
                    client.ask(quick(i + 1)[0])
            assert not wrong, (turn, len(wrong), wrong[:3])
        for client in clients:
            client.leave()


def test_who_asks_for_little_does_not_wait_for_those_who_ask_for_much():
    """catches: long questions that take all workers that count, so that everybody waits until they are done (step 52), in any of the ways to ask; a long question that is never answered because it
    was put back; or one that is taken for a quick one because each file of a manifest is asked only for a little"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        (td / "parts").mkdir()
        for i in range(16):
            run("manifest", "add", td / "parts" / "parts.gpsm", pairs_of_neighbors(td, "--grid", f"{START}:1", name=f"part{i}", seconds=range(i * 1000, (i + 1) * 1000)))
        with Server(pairs_of_neighbors(td), td / "parts" / "parts.gpsm", **SLOW) as server:
            for much in (long, long_together):
                asked = [much(i) for i in range(60)]
                clients, one = [Client(server) for _ in asked], Client(server)
                for client, (path, _) in zip(clients, asked):
                    client.ask(path)
                four_go_on(server, 12)
                for path, want in (*AT_ONCE * 3, LONG_TILE):
                    assert is_right(one.get(path), want), (much, path)
                busy, waiting = those_who_count(server)
                assert waiting >= 6 and busy == 4, (much, busy, waiting)  # the quick ones didn't wait for these
                wrong = [(path, got[0], got[2][:80]) for client, (path, want) in zip(clients, asked) if not is_right(got := client.answer(), want)]
                assert not wrong, (much, len(wrong), wrong[:3])
                assert those_who_count(server) == (0, 0)
                for client in (*clients, one):
                    client.leave()


def test_who_is_put_back_still_gets_the_right_answer():
    """catches: a kind of question that is never asked whether it takes long, so that others wait for it; or one that is broken off and then gets an error, half of an answer, or another one's (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        file = pairs_of_neighbors(td)
        halves = [feature([[[(w, -84), (e, -84), (e, 84), (w, 84)]]], nr=i, title=f"half {i}") for i, (w, e) in enumerate(((-60, lon(EAST - 0.5)), (lon(EAST - 0.5), 120)))]
        run("zones", file, zones_file(td, "halves", halves, "--id", "nr", "--name", "title")[0])
        # The east side goes down between the first 8,000 pairs: so they lie in as many pieces.
        west, south, east, north = f"{lon(EAST - 500):.17g}", f"{lat(NORTH + 8000):.17g}", f"{lon(EAST - 0.5):.17g}", "80"
        box, poly, data = f"bbox={west},{south},{east},{north}", f"poly={west},{south},{east},{south},{east},{north},{west},{north}", "/api/datasets/pairs"

        def window(i, name="", first=0):
            return f"t0{name}={START + first + i}&t1{name}={START + first + 9000 + 70 * i}"
        tiles = [path for i in range(6) for path in (f"/tiles/pairs/0/0/0.png?{window(i)}", f"/tiles/pairs/8/154/82.png?{window(i)}", f"/tiles/pairs/0/0/0.counts?{window(i)}",
                                                     f"/tiles/pairs/0/0/0.png?{window(i)}&{window(i, 'b', 12000)}")]
        counts = [path for i in range(4) for path in (f"{data}/count?{box}&{window(i)}", f"{data}/count?{poly}&{window(i)}", f"{data}/histogram?{box}&bins={64 << i % 3}", f"{data}/histogram?{poly}&bins={64 << i % 3}",
                                                      f"{data}/hotspots?{window(i)}&k={i + 1}", f"{data}/hotspots?{window(i)}&{window(i, 'b', 12000)}", f"{data}/zonal?zones=halves&every={900 + i}",
                                                      f"{data}/values?of=speed&every={60 + i}&{box}")]
        # Of three workers two draw long tiles at most, and one counts for long; and 5 ms are long here. So nearly all of them are broken off once.
        kinds = [(tiles[k::4], "api", 2) for k in range(4)] + [(counts[k::8], "count", 1) for k in range(8)]
        with Server(file) as plain, Server(file, extra=("--cache-mib", 0, "--workers", 3), fault=SLOW["fault"], env={"GPSTILES_LONG_MS": "5"}) as server:
            def reads():
                return int(re.search(r"\ngpstiles_chunk_reads_total (\d+)", server.get("/metrics")[2].decode())[1])
            for asked in (tiles, [path for two in zip(tiles[:12], counts) for path in two], counts):
                right, begin = [plain.get(path) for path in asked], reads()
                assert {r[0] for r in right} == {200} and len({r[2] for r in right}) > 8, [(path, r[0], len(r[2])) for path, r in zip(asked, right)]
                for path, want in zip(asked, right):
                    assert server.get(path)[::2] == want[::2], path
                alone = reads() - begin
                clients = [Client(server) for _ in asked]
                for client, path in zip(clients, asked):
                    client.ask(path)
                for client, path, want in zip(clients, asked, right):
                    status, head, body = client.answer()
                    assert (status, head.get("etag"), body) == (200, want[1].get("etag"), want[2]), (path, status, body[:80])
                    client.leave()
                together = reads() - begin - alone
                assert together > alone + len(asked) // 2, (alone, together, asked[:4])  # what was read before they were broken off is read again
            for asked, pool, places in kinds:  # each of them leaves a worker for others while it waits
                clients = [Client(server) for _ in range(12)]
                for i, client in enumerate(clients):
                    client.ask(asked[i % len(asked)])
                wait_until(lambda: (now := those_who_count(server, pool))[0] == places and now[1] > 0 or sum(now) == 0)
                assert those_who_count(server, pool)[1] > 0, asked[0]
                assert [client.answer()[0] for client in clients] == 12 * [200], asked[0]
                for client in clients:
                    client.leave()


def test_who_is_put_back_does_not_wait_twice_as_long():
    """catches: a long question that has nearly waited for as long as it may when somebody looks at it, and then waits for its place for as long again (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        with Server(pairs_of_neighbors(pathlib.Path(td)), extra=("--cache-mib", 0, "--workers", 3, "--timeout", 1), fault=SLOW["fault"], env={"GPSTILES_LONG_MS": "50"}) as server:
            asked, began = [long(i) for i in range(100)], time.monotonic()  # one after the other is looked at for 50 ms, which takes five seconds
            clients = [Client(server) for _ in asked]
            for client, (path, _) in zip(clients, asked):
                client.ask(path)
            got = [client.answer() for client in clients]
            took, late = time.monotonic() - began, sum(status == 503 and body == b"503 server busy\n" for status, _, body in got)
            assert late >= 20 and all(one[0] == 503 or is_right(one, want) for one, (_, want) in zip(got, asked)), (late, collections.Counter(one[0] for one in got))
            assert 6 <= took < 8, took
            for client in clients:
                client.leave()


def test_who_is_put_back_keeps_its_time():
    """catches: a long question that is refused when it is put back, or soon after, although it may still wait for its place (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        with Server(pairs_of_neighbors(pathlib.Path(td)), extra=("--cache-mib", 0, "--workers", 3, "--timeout", 1), fault=SLOW["fault"], env={"GPSTILES_LONG_MS": "5"}) as server:
            one, each = Client(server), 9.0
            for i in (0, 3, 6):  # the quickest of three: something else may have been in the way
                began = time.monotonic()
                assert is_right(one.get(long(i)[0]), long(i)[1])
                each = min(each, time.monotonic() - began)
            one.leave()
            asked = [long(3 * i) for i in range(max(4, int(2.5 / each)))]  # counts, for which there is one place: one after the other they take more than two seconds, and each may wait for six
            clients, began = [Client(server) for _ in asked], time.monotonic()
            for client, (path, _) in zip(clients, asked):
                client.ask(path)
            wrong = [(i, got[0], got[2][:60]) for i, (client, (_, want)) in enumerate(zip(clients, asked)) if not is_right(got := client.answer(), want)]
            took = time.monotonic() - began
            assert not wrong and took > 1.5, (each, len(asked), took, len(wrong), wrong[:3])
            for client in clients:
                client.leave()


def test_two_milliseconds_are_long():
    """catches: a limit that is right in all other tests, which set one of their own, but not in the program itself: then a few long questions hold up everybody else again (step 52)"""
    path, seen = "/api/datasets/pairs/values?of=speed&every=600", []
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        file = pairs_of_neighbors(td)
        run("import", "--raw", 32, "--value", "speed=4:1:0..102.2", "-o", td / "pairs.pts", *30 * [td / "pairs.bin"])  # each point thirty times: some milliseconds of work, although all is in the cache
        run("build", "--time-step", 1, "-o", file, td / "pairs.pts")
        with Server(file, extra=("--workers", 3)) as server:
            want = server.get(path)
            assert sum(g["points"] for g in json.loads(want[2])["groups"]) == 60 * PAIRS
            clients = [Client(server) for _ in range(30)]
            for _ in range(10):  # once is enough, if nothing else keeps this program from looking
                for client in clients:
                    client.ask(path)
                wait_until(lambda: seen.append(those_who_count(server)) or seen[-1][1] == 0 or seen[-1][0] == 1)
                for client in clients:
                    assert client.answer()[::2] == want[::2]
                if seen[-1][0] == 1 and seen[-1][1] > 0:  # one has the only place for a long count, and all others wait, although a second thread may count
                    break
            else:
                raise AssertionError(seen[-20:])
            for client in clients:
                client.leave()


def test_those_who_count_leave_connections_for_everybody_else():
    """catches: long counts that come one after the other and take all connections, as each of them was tried at once and then put back, and nobody looked how many wait already (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), files=192, env={"GPSTILES_LONG_MS": "5"}, **SLOW) as server:
        clients, asked = [], [long(i, 33000) for i in range(126)]
        for path, _ in asked:  # there are 128 connections, and at most 96 of them are for those who count
            clients.append(Client(server))
            clients[-1].ask(path)
            time.sleep(0.005)
        now, began = those_who_count(server), time.monotonic()
        assert server.get("/healthz")[0] == 200 and time.monotonic() - began < 1
        got = [client.answer() for client in clients]
        refused = [(status, head["retry-after"], body) for status, head, body in got if status != 200]
        assert 60 < sum(now) <= 96 and refused and set(refused) == {(503, "1", b"503 too many questions at once\n")}, (now, len(refused), set(refused))
        assert all(one[0] == 503 or is_right(one, want) for one, (_, want) in zip(got, asked))
        for client in clients:
            client.leave()


class Slow(Client):
    """Takes only a little at once, asks for this, and is back when the answer has begun to come. `near`: the client is on the same computer, where Linux takes up to 2.5 MB of an answer at once, and keeps it"""

    def __init__(self, server, path, near=False):
        self.line, self.rest = socket.socket(), b""
        self.line.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        if sys.platform == "linux" and not near:
            self.line.setsockopt(socket.IPPROTO_TCP, socket.TCP_MAXSEG, 536)
        self.line.settimeout(60)
        self.line.connect(("127.0.0.1", server.port))
        self.ask(path)
        self.line.recv(1, socket.MSG_PEEK)
        self.began = time.monotonic()

    def read(self, size):
        while len(self.rest) < size:
            part = self.line.recv(65536)
            if not part:
                raise EOFError(f"the server hung up after {len(self.rest)} bytes")
            self.rest += part

    def wait(self, seconds):
        """Until its answer has been coming for so long"""
        time.sleep(max(0.0, self.began + seconds - time.monotonic()))

    def was_refused(self):
        """There was no room for its answer."""
        if self.line.recv(12, socket.MSG_PEEK) != b"HTTP/1.1 503":
            return False
        status, head, body = self.answer()
        self.leave()
        assert (head.get("retry-after"), body) == ("1", b"503 too many unread answers\n"), (head, body)
        return True

    def has(self, want):
        """True: the right answer; False: another one; None: it was broken off"""
        try:
            return self.answer()[::2] == want[::2]
        except (EOFError, ConnectionResetError):
            return None
        finally:
            self.leave()


# Here at most eight megabytes may wait for their clients: two of these of three megabytes, a group for each second, and one of a megabyte. The two systems hold some of each: macOS 0.7 MB if nobody
# reads it, and up to 1.15 MB once its client has read some of it quickly. An answer doesn't wait any more when they hold all that is left, so here always more than that is left.
LARGE, SMALL = (f"/api/datasets/pairs/values?of=speed&every={every}" for every in (1, 3))
FILLED = {"extra": ("--workers", 8, "--timeout"), "fault": "pread:1000000:slow"}


def filled(server):
    large, small = server.get(LARGE), server.get(SMALL)
    assert 3 << 20 < len(large[2]) < 4 << 20 < 4 * len(small[2]) < 5 << 20 and len(json.loads(large[2])["groups"]) == PAIRS, (len(large[2]), len(small[2]))
    return large, small


def given_up(server):
    """What the log says of answers that were given up"""
    server.log.seek(0)
    return [line for line in server.log.read().decode().splitlines() if "answer_given_up" in line]


def test_answers_that_nobody_reads_do_not_fill_the_memory():
    """catches: large answers that are kept for all clients that don't read them, until there is no memory left; a new one that is never sent again because of them; or somebody who asked for little and loses the answer to those
    who asked for much and don't read it; or a large answer that is given up for a smaller one when it has only just begun (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        file = pairs_of_neighbors(pathlib.Path(td))
        with Server(file, extra=(*FILLED["extra"], 100), fault=FILLED["fault"]) as server:
            large, small = filled(server)
            three = [Slow(server, path) for path in (LARGE, LARGE, SMALL)]
            assert [Slow(server, path).was_refused() for path in (LARGE, SMALL)] == [True, True]  # the three have hardly begun, and each has ten minutes
            assert [client.has(want) for client, want in zip(three, (large, large, small))] == [True, True, True]
        with Server(file, extra=(*FILLED["extra"], 2), fault=FILLED["fault"]) as server:  # 12 seconds for each
            large, small = filled(server)
            little, two = Slow(server, SMALL), [Slow(server, LARGE, near=True) for _ in range(2)]
            time.sleep(6)  # nobody has read anything, and has got less than half: so all are behind, although Linux took three quarters of the large ones
            new, told = [], []
            for path in (LARGE, SMALL):  # for each of them one large answer has to go, and only one
                new.append(Slow(server, path))
                wait_until(lambda: len(given_up(server)) >= len(new))
                time.sleep(0.1)
                told.append(given_up(server))
            got = [client.has(want) for client, want in ((little, small), *((client, large) for client in two), *zip(new, (large, small)))]
            assert got == [True, None, None, True, True] and [len(lines) for lines in told] == [1, 2], (got, told)
            assert all(" status=200 route=values dataset=pairs " in line for line in told[1]), told


def test_who_reads_steadily_keeps_the_answer():
    """catches: an answer that is broken off although its client reads it fast enough, because it's the largest or the oldest one (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), extra=(*FILLED["extra"], 2), fault=FILLED["fault"]) as server:  # 12 seconds for each
        large, small = filled(server)
        steady, others = Slow(server, LARGE), [Slow(server, SMALL) for _ in range(4)]
        for turn in range(4):  # always a tenth more than of its time has passed
            steady.read(len(large[2]) * (10 * turn + 25) // 100)
            steady.wait(1.35 * (turn + 1))
        new = Slow(server, SMALL)
        got = [client.has(want) for client, want in ((steady, large), (new, small), *((client, small) for client in others))]
        assert got == [True, True, None, True, True, True], got


def test_nobody_loses_an_answer_for_nothing():
    """catches: an answer that is given up although there isn't room for the new one even so (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), extra=(*FILLED["extra"], 2), fault=FILLED["fault"]) as server:  # 12 seconds for each
        large, _ = filled(server)
        slow, larger, smaller = (f"{LARGE}&t0={START}&t1={START + int(share * PAIRS)}" for share in (0.48, 0.52, 0.45))
        want = [large, large, server.get(slow), server.get(smaller)]
        clients = [Slow(server, path) for path in (LARGE, LARGE, slow)]
        for client in clients[:2]:
            client.read(len(large[2]) // 2)
        clients[0].wait(5)  # only the third one is behind now, and would have to hurry more than a new one; but the two others take too much room
        assert Slow(server, larger).was_refused() and given_up(server) == []
        clients.append(Slow(server, smaller))  # for this one its room is enough
        assert [client.has(its) for client, its in zip(clients, want)] == [True, True, None, True] and len(given_up(server)) == 1


def until_there_are_no_files_left(server):
    """As many clients as the server has files for; each of them has asked once. macOS turns the next one away, and on Linux it goes on waiting, and then leaves."""
    clients = []
    while True:
        client = Client(server)
        client.line.settimeout(0.3 if len(clients) > 80 else 10)
        try:
            client.ask("/healthz")
            assert client.answer()[0] == 200
        except (TimeoutError, EOFError, ConnectionResetError, BrokenPipeError):
            client.leave()
            assert 80 < len(clients) < 100, len(clients)
            return clients
        client.line.settimeout(10)
        clients.append(client)


def test_without_files_for_more_connections_those_who_count_leave_some():
    """catches: questions that count and take all connections for which there are files, because three quarters of those that are allowed are more than that (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), files=100, **SLOW) as server:
        clients = until_there_are_no_files_left(server)
        for i, client in enumerate(clients):
            client.ask(long(3 * i)[0])
        late = Client(server)
        late.line.settimeout(1)
        assert late.get("/healthz")[0] == 200
        got = [client.answer() for client in clients]
        refused = sum(one[0] == 503 for one in got)
        assert 0 < refused <= len(clients) // 4 and all(one[0] == 503 or is_right(one, long(3 * i)[1]) for i, one in enumerate(got)), (len(clients), refused)
        for client in (late, *clients):
            client.leave()


def test_without_files_for_more_connections_somebody_makes_room():
    """catches: a server that finds no file for one more connection and then asks nobody to make room, although all others go on asking; or one that tries again all the time: macOS turns somebody away each time; or one that
    never tries again (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), files=100) as server:  # 128 connections are allowed, but there aren't files for so many
        clients = until_there_are_no_files_left(server)
        most, one = len(clients), clients.pop()
        assert f"\ngpstiles_connections_limit {most}\n" in one.get("/metrics")[2].decode(), most
        one.leave()
        late, stay, served, away = [Client(server) for _ in range(6)], clients, 0, 0
        for client in late:
            client.ask("/healthz")
        time.sleep(0.5)  # nobody asks for anything, so nobody can make room
        began = time.monotonic()

        def stays(client):
            try:
                if client.get("/healthz")[1]["connection"] == "keep-alive":
                    return True
            except (EOFError, ConnectionError):  # nobody asked on it for two seconds
                pass
            client.leave()
        while late:
            stay = [client for client in stay if stays(client)]
            for client in late[:]:
                client.line.settimeout(0.01)
                try:
                    served += client.answer()[0] == 200
                except TimeoutError:
                    continue
                except (EOFError, ConnectionResetError, BrokenPipeError):  # macOS: the system has turned it away because there was no file
                    away += 1
                client.leave()
                late.remove(client)
            assert time.monotonic() - began < 6 and len(stay) > 40, (away, served, len(stay))
        assert served + away == 6 and away <= 2, (away, served)
        for client in stay:
            client.leave()
        wait_until(lambda: "\ngpstiles_connections_limit 128\n" in server.get("/metrics")[2].decode(), seconds=10)  # perhaps there are files again


def test_whoever_is_there_is_answered_although_a_newcomer_cannot_be_let_in():
    """catches: questions that are refused for two seconds because there was no file for a second connection, and three quarters of one connection are none; or a server that lets nobody in for two seconds because somebody was gone
    before it was let in, which Linux tells with many errors (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        file, (path, want) = pairs_of_neighbors(pathlib.Path(td)), quick(3)
        for error in ("emfile", "ehostunreach"):
            with Server(file, fault=f"accept:3:{error}") as server:  # the second look at the door finds nobody
                first = Client(server)
                assert first.get("/healthz")[0] == 200
                second, began = Client(server), time.monotonic()
                if error == "emfile":  # it still waits
                    second.ask("/healthz")
                    time.sleep(0.2)
                else:
                    assert second.line.recv(1) == b""
                    second.leave()
                    second = Client(server)
                    assert second.get("/healthz")[0] == 200 and time.monotonic() - began < 1
                got = first.get(path)
                assert is_right(got, want) and got[1]["connection"] == ("close" if error == "emfile" else "keep-alive"), (error, got)
                first.leave()
                assert error != "emfile" or second.answer()[0] == 200
                second.leave()


def test_who_leaves_gives_its_place_back():
    """catches: a place for long questions that is lost when its client leaves while it waits, or while it is answered: after the fourth one no long question is ever answered again (step 52)"""
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td)), **SLOW) as server:
        for turn in range(3):
            clients = [Client(server) for _ in range(24)]
            for i, client in enumerate(clients):
                client.will_leave_rudely()
                client.ask(long(i)[0])
            four_go_on(server, 4)
            for i, client in enumerate(clients):
                if (i + turn) % 2 == 0:  # (when its side is shut, nobody looks at the connection before it is its turn)
                    client.line.shutdown(socket.SHUT_WR)
            time.sleep(0.02)
            for client in clients:
                client.leave()
            wait_until(lambda: those_who_count(server) == (0, 0))
        asked = [long(i) for i in range(20)]
        clients = [Client(server) for _ in asked]
        for client, (path, _) in zip(clients, asked):
            client.ask(path)
        four_go_on(server, 4)
        for client, (path, want) in zip(clients, asked):
            assert is_right(client.answer(), want), path
            client.leave()


def test_there_are_as_many_connections_as_the_system_allows():
    """catches: a server that takes more connections than it may have files, and then can't open what it needs; one that doesn't answer on the last of them; a place that isn't given back; a client
    that is refused instead of waiting until another one leaves; or those that are forgotten when another one leaves or comes (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        file = pairs_of_neighbors(pathlib.Path(td))
        run("manifest", "add", pathlib.Path(td) / "parts.gpsm", *(pairs_of_neighbors(pathlib.Path(td), "--grid", f"{START}:1", name=f"part{i}", seconds=range(i * 10, i * 10 + 10)) for i in range(3)))
        # Of a manifest there may be two versions at once, each with 65 files and its own; and each of the 6 workers of 8 that may count has a file open for the zones of each part, of which there may be 64.
        with Server(pathlib.Path(td) / "parts.gpsm", files=900, extra=("--workers", 8)) as server:
            assert f"\ngpstiles_connections_limit {900 - 64 - 2 - 2 * 66 - 6 * 64}\n" in server.get("/metrics")[2].decode()
        for files, room in ((300, 300 - 64 - 2 - 6), (192, 128)):  # 64 files for itself, 2 for the dataset and its folder, 6 for zones; but 128 connections in any case
            with Server(file, files=files, extra=("--workers", 8)) as server:
                assert f"\ngpstiles_connections_limit {room}\n" in server.get("/metrics")[2].decode(), (files, room)
                clients = many(server, room)
                for _ in range(2):
                    for i, client in enumerate(clients):  # (at most three quarters of them may count)
                        client.ask("/healthz" if i % 2 else quick(i)[0])
                    for i, client in enumerate(clients):
                        assert is_right(client.answer(), "ok" if i % 2 else quick(i)[1]), (files, i)
                clients.append(Client(server))
                clients[room].ask("/healthz")
                clients[room].line.settimeout(0.3)
                try:
                    raise AssertionError((files, clients[room].answer()))
                except TimeoutError:
                    pass
                clients[room].line.settimeout(60)
                clients[3].leave()
                assert clients[room].answer()[0] == 200
                others = clients[:3] + clients[4:]  # one has left, another has its place, and all of them are still answered
                for i, client in enumerate(others):
                    client.line.settimeout(60)
                    client.ask("/healthz" if i % 2 else quick(i)[0])
                for i, client in enumerate(others):
                    assert is_right(client.answer(), "ok" if i % 2 else quick(i)[1]), (files, i)
                for client in others:
                    client.leave()


def test_the_server_asks_for_as_many_files_as_it_needs():
    """catches: 191 connections instead of 1024 on a Mac, where a shell's programs may have 256 files open until they ask for more; that only `serve` asks, and not `demo`; or a server that loses somebody when really all connections are taken (step 52)"""
    before = resource.getrlimit(resource.RLIMIT_NOFILE)
    assert before[1] == resource.RLIM_INFINITY or before[1] >= 2048, before
    with tempfile.TemporaryDirectory() as td:
        try:
            with Server(extra=("--count", 1000, "-o", pathlib.Path(td) / "demo.gpt2"), files="-S 256", command="demo") as server:
                assert "\ngpstiles_connections_limit 1024\n" in server.get("/metrics")[2].decode()
            with Server(pairs_of_neighbors(pathlib.Path(td)), files="-S 256") as server:
                assert "\ngpstiles_connections_limit 1024\n" in server.get("/metrics")[2].decode()
                resource.setrlimit(resource.RLIMIT_NOFILE, (max(before[0], 2048), before[1]))  # for this side's connections
                clients = many(server, 1024)
                for i, client in enumerate(clients):
                    client.ask("/healthz" if i % 2 else quick(i)[0])
                for i, client in enumerate(clients):
                    assert is_right(client.answer(), "ok" if i % 2 else quick(i)[1]), i
                clients.append(Client(server))
                clients[-1].ask("/healthz")
                for client in clients[:8]:
                    client.leave()
                assert clients[-1].answer()[0] == 200
                for client in clients[8:]:
                    client.leave()
        finally:
            resource.setrlimit(resource.RLIMIT_NOFILE, before)


def test_a_manifest_is_replaced_although_few_files_may_be_open():
    """catches: a manifest that is never opened again after it was replaced, as all files that the process may have open are kept for connections: the old numbers are told for ever, and nobody hears of it; or as the
    files of those that were replaced before still count (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        td = pathlib.Path(td)
        parts = [pairs_of_neighbors(td, "--grid", f"{START}:1", name=f"part{i}", seconds=range(i * 10, i * 10 + 10)) for i in range(14)]
        for files in (1024, 326):  # the fewest with which it starts
            man = td / f"m{files}.gpsm"
            run("manifest", "add", man, *parts[:2])
            with Server(man, files=files) as server:
                def points():
                    return server.json(f"/api/datasets/m{files}/count?{ALL}")["count"]
                assert points() == 40
                run("manifest", "add", man, parts[2])
                wait_until(lambda: points() == 60, seconds=20)
                run("manifest", "drop", man, "--before", START + 10)
                wait_until(lambda: points() == 40, seconds=20)
                for i, part in enumerate(parts[3:] if files == 326 else []):  # all versions so far have had more files than are kept for two
                    run("manifest", "add", man, part)
                    wait_until(lambda: points() == 60 + 20 * i, seconds=20)


def processor_seconds(process):
    """What it has used so far."""
    if os.path.exists("/proc/self/stat"):
        return sum(map(int, pathlib.Path(f"/proc/{process.pid}/stat").read_text().rpartition(")")[2].split()[11:13])) / os.sysconf("SC_CLK_TCK")
    minutes, _, seconds = subprocess.run(["ps", "-o", "time=", "-p", str(process.pid)], capture_output=True, text=True).stdout.strip().rpartition(":")
    return 60 * sum(60 ** i * int(part) for i, part in enumerate(reversed(minutes.split(":")))) + float(seconds)


def one_comes_late(server):
    """All 128 places are taken when one more client comes. After a while 40 of the others ask again, and then 40 others."""
    clients = many(server, 128)
    for client in clients:
        client.ask("/healthz")
    began = time.monotonic()
    assert all(client.answer()[1]["connection"] == "keep-alive" for client in clients)
    late = Client(server)
    late.ask("/healthz")
    late.line.settimeout(0.6)
    used = processor_seconds(server.proc)
    try:
        early = late.answer()
    except TimeoutError:
        early = None
    used = processor_seconds(server.proc) - used
    late.line.settimeout(20)
    for client in clients[:40]:
        client.ask("/healthz")
    gone = [client for client in clients[:40] if client.answer()[1]["connection"] == "close"]
    for client in gone:
        client.leave()
    try:
        served, took = late.answer()[0], time.monotonic() - began
    except TimeoutError:  # after two seconds all places are free in any case
        raise AssertionError((len(gone), "left, and who waited for a place never got one"))
    later = [client.get("/healthz")[1]["connection"] for client in clients[40:80]] if took < 1.9 else None
    for client in clients + [late]:
        client.leave()
    return {"early": early, "served": served, "gone": len(gone), "later": later, "used": used, "took": took}


def test_who_finds_no_place_gets_one_soon_although_all_others_go_on_asking():
    """catches: who finds no place waiting until somebody else has asked a hundred questions; all the others losing their places for one who waits, or still losing them when nobody waits any more; a server that uses a whole processor to look whether somebody waits (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        file, got = pairs_of_neighbors(pathlib.Path(td)), {"took": 99}
        for _ in range(8):  # a connection on which nobody asks for two seconds is closed: then it was too slow
            with Server(file, files=192) as server:
                try:
                    got = one_comes_late(server)
                except TimeoutError:
                    raise
                except (EOFError, OSError) as error:
                    got = {"took": 99, "error": repr(error)}
            if got["took"] < 1.9:
                break
        assert got["took"] < 1.9 and got["early"] is None and got["served"] == 200 and 1 <= got["gone"] <= 5 and got["later"] == 40 * ["keep-alive"] and got["used"] < 0.3, got


def test_a_container_gets_one_worker_more_than_it_may_use():
    """catches: as many workers as the machine has processors where a container may only use a few (its threads use up its share of a tenth of a second and then all stand still); half a processor, "max", more than there are, or a file with nonsense taken for a number of processors; --workers overruled (step 52)"""
    there = os.cpu_count()
    with tempfile.TemporaryDirectory() as td:
        file, limit = pairs_of_neighbors(pathlib.Path(td)), pathlib.Path(td) / "cpu.max"
        for text, may in (("100000 100000\n", 1), ("50000 100000\n", 1), ("299999 100000\n", 2), (f"{there}00000 100000\n", there), ("18446744073709551615 1\n", there), ("max 100000\n", there),
                          ("0 100000\n", there), ("100000 0\n", there), ("100000\n", there), ("many 100000\n", there), ("", there), (None, there)):
            limit.unlink(missing_ok=True) if text is None else limit.write_text(text)
            for extra in ((), ("--workers", 5)):
                with Server(file, extra=extra, fault=SLOW["fault"], env={"GPSTILES_CPU_MAX": str(limit)}) as server:
                    workers = 5 if extra else may + 1 if may < there else min(max(there * 5 // 4, 8), 64)
                    assert f"\ngpstiles_workers {workers}\n" in server.get("/metrics")[2].decode(), (text, extra, workers)


def test_the_help_tells_what_the_metrics_mean():
    """catches: a number in /metrics that `gpstiles help metrics` doesn't explain, so that it has no HELP line either; or one that is explained, and that there isn't (step 52)"""
    told = [line for line in run("help", "metrics").stdout.splitlines() if line.startswith("gpstiles_")]
    with tempfile.TemporaryDirectory() as td, Server(pairs_of_neighbors(pathlib.Path(td))) as server:
        text = server.get("/metrics")[2].decode().splitlines()
    assert [line.removeprefix("# HELP ") for line in text if line.startswith("# HELP ")] == told and len(told) >= 22, told
    assert [line.split()[2] for line in text if line.startswith("# TYPE ")] == [line.split()[0] for line in told]


def test_the_number_of_workers_can_be_chosen():
    """catches: --workers that is taken and then ignored, or that lets so many count that nobody is left for the tiles; a number that makes no sense taken for one (step 52)"""
    with tempfile.TemporaryDirectory() as td:
        file = pairs_of_neighbors(pathlib.Path(td))
        with Server(file, extra=("--cache-mib", 0, "--workers", 2), fault=SLOW["fault"]) as server:  # of two, one counts, and the other one draws: also what takes long
            clients = [Client(server) for _ in range(4)]
            for i, client in enumerate(clients):
                client.ask(long(3 * i)[0])
            wait_until(lambda: those_who_count(server) == (1, 3))
            assert is_right(server.get(LONG_TILE[0]), LONG_TILE[1]) and those_who_count(server)[1] >= 2
            assert all(is_right(client.answer(), long(3 * i)[1]) for i, client in enumerate(clients))
            for client in clients:
                client.leave()
        for workers, counting in ((2, 1), (3, 2), (12, 9)):
            with Server(file, extra=("--cache-mib", 0, "--workers", workers), fault="pread:1:slow:sticky") as server:
                assert f"\ngpstiles_workers {workers}\n" in server.get("/metrics")[2].decode(), workers
                clients, seen = [Client(server) for _ in range(40)], set()
                for i, client in enumerate(clients):
                    client.ask(quick(i)[0])
                wait_until(lambda: seen.add(those_who_count(server)) or seen and min(seen, key=lambda two: two[1])[1] == 0)
                assert max(busy for busy, _ in seen) == counting, (workers, seen)
                assert all(is_right(client.answer(), quick(i)[1]) for i, client in enumerate(clients)), workers
                for client in clients:
                    client.leave()
        for bad in ("0", "1", "65", "-2", "many", ""):
            r = subprocess.run([os.environ["GPSTILES_BIN"], "serve", "--port", "0", "--workers", bad, file], capture_output=True, text=True, timeout=30)
            assert (r.returncode, r.stdout) == (2, "") and "--workers" in r.stderr and "from 2 to 64" in r.stderr, (bad, r)


class Parrot(http.server.BaseHTTPRequestHandler):
    """Says what it is asked to say, in each way that HTTP knows."""
    protocol_version, turns_away = "HTTP/1.1", 5

    def do_GET(self):
        if self.path == "/later" and Parrot.turns_away:  # as macOS does when too many wait to be accepted
            Parrot.turns_away -= 1
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            os.close(self.connection.detach())
            self.close_connection = True
            return
        body = self.rfile.read(int(self.headers["Content-Length"])) if self.command == "POST" else (self.headers["X-Key"] or "").encode() if self.path == "/key" else bytes(range(256)) * 300 if self.path == "/all" else self.path[1:].encode()
        self.close_connection = self.path in ("/end", "/nothing")
        if self.path == "/nothing":
            return
        self.send_response(503 if self.path == "/busy" else 200)
        self.send_header(*(("Transfer-Encoding", "chunked") if self.path == "/parts" else ("Content-Length", str(len(body)))))
        self.send_header("Connection", "close" if self.close_connection else "keep-alive")
        self.end_headers()
        for part in [body] if self.path != "/parts" else [b"%x\r\n%s\r\n" % (len(body[i:i + 3]), body[i:i + 3]) for i in range(0, len(body) + 3, 3)]:
            self.wfile.write(part)
            self.wfile.flush()

    do_POST = do_GET

    def log_message(self, *_):
        pass


def test_the_measuring_clients_find_every_wrong_answer():
    """catches: bench/clients.c calling an answer right that has one wrong bit, is longer than it should be, or never came; a refusal taken for an answer, so that whoever refuses much is
    fast; numbers about fewer answers than there were; clients that wait for ever and are not told of; one that the system turned away taken for a lost answer (step 52)"""
    with tempfile.TemporaryDirectory() as td, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Parrot) as parrot:
        tool, questions = pathlib.Path(td) / "clients", pathlib.Path(td) / "questions"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-o", tool, pathlib.Path(__file__).resolve().parents[2] / "bench/clients.c", "-lz"], check=True)
        parrot.handle_error = lambda *_: None  # clients that leave are no news
        threading.Thread(target=parrot.serve_forever, daemon=True).start()
        every = zlib.crc32(bytes(range(256)) * 300)
        for bad, lines in ((None, ("=one\tGET\t/one", "tw\tGET\t/two", "\tGET\t/three", "=parts\tGET\t/parts", "=end\tGET\t/end", f"#{every:08x}\tGET\t/all", "=SELECT 1\tPOST\t/\tSELECT 1")),
                           (None, ("\tHEADER\tX-Key: secret", "=secret\tGET\t/key")), (None, ("=later\tGET\t/later",)), ("wrong", (f"#{every ^ 1:08x}\tGET\t/all",)), ("wrong", ("=on\tGET\t/one",)), ("wrong", ("=ones\tGET\t/one",)),
                           ("wrong", ("three\tGET\t/two",)), ("refused", ("busy\tGET\t/busy",)), ("failed", ("nothing\tGET\t/nothing",))):
            questions.write_text("".join(line + "\n" for line in lines))
            r = subprocess.run([tool, "127.0.0.1", str(parrot.server_port), "3", "0.2", questions, "0.3"], capture_output=True, text=True, timeout=60)
            said = json.loads(r.stdout)
            assert r.returncode == (bad is not None) == (said["bad_in_warm_up"] > 0) and all((said[what] > 0) == (what == bad) for what in ("wrong", "refused", "failed")), (lines, r)
            assert said["with_warm_up"] > said["answers"] > 0 if bad is None else said["with_warm_up"] == said["answers"] == 0, (lines, said)
            assert said["never_served"] == (0 if bad is None else 3) and said["reset_later"] == said["turned_away"] == (5 if "/later" in lines[0] else 0), (lines, said)
        for lines in (("one",), ("one\tPUT\t/one",), ("one\tPOST\t/one",), ("one\tGET\t/one\tbody",), ()):
            questions.write_text("".join(line + "\n" for line in lines))
            assert subprocess.run([tool, "127.0.0.1", str(parrot.server_port), "1", "0.1", questions], capture_output=True, timeout=60).returncode == 2, lines
        parrot.shutdown()

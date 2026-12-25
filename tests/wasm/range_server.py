#!/usr/bin/env python3
"""range_server.py: a web server for the tests of step 45. It sends files and parts of files (HTTP Range) as object storage does,
over a line of a given delay and speed, and breaks now and then in the ways that real ones do.

range_server.py FOLDER [--rtt MS] [--mbit N] [--connections N]: prints its port, then reads commands from its input, one JSON object
a line, and answers each with one line of JSON: "asked" since the last command: [path, first byte, last byte, status] of each answer
(0 and -1 if it isn't a file's; status 0: none was sent), the "times" from a question to the end of its answer, in milliseconds, and the
"most" questions that were there at the same time.
  {"faults": 0.1, "seed": 1}   every tenth answer is a wrong one (see FAULTS), {"kinds": ["cut"]}: in these ways only
  {"files": {"/a.gpt2": "/some/where/b.gpt2"}}   sends another file at that address from now on; a list of files: one with each answer, and the last one
                               from then on
  {"line": [40, 50]}           40 ms from question to answer, 50 Mbit/s for all together
  {"late": {"/a.gpt2": 300}}   the answers about this file come so many milliseconds later than others
  {"crowd": 100}               until so many questions are there at the same time, it answers only when no new one has come for a second: then all
                               that it has. So their number doesn't depend on how fast the computer is
  {"parts": false}             sends whole files, whatever is asked for, like the simplest web servers
  {"shy": true}                doesn't say which part of a file it sends: a page can't see that of another server, unless that allows it
  {"others": false}            doesn't let pages of other servers read its files
  {"login": true}              only who comes with the cookie that a page here gives gets anything else
  {"missing": 403}             what it says of a file that isn't there, as object storage does if it doesn't tell which files it has
"""
import collections, contextlib, json, mimetypes, os, pathlib, random, re, socket, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

FAULTS = ("503", "429", "412", "416", "500", "closed", "cut", "less", "whole", "wrong byte", "wrong bytes", "empty", "silent", "more", "elsewhere",
          "mute", "drip", "moved", "login page")
PIECE = 16384
mimetypes.add_type("application/wasm", ".wasm")  # Python 3.9 on macOS doesn't know it


class Line:
    """All answers share one line: each piece waits until those before it are through."""

    def __init__(self):
        self.lock, self.free, self.rtt, self.speed = threading.Lock(), 0.0, 0.0, 0.0

    def wait(self, nbytes):
        if not self.speed:
            return
        with self.lock:
            now = time.monotonic()
            self.free = max(self.free, now) + nbytes / self.speed
            until = self.free
        if until - now > 0.002:
            time.sleep(until - now)


class Server(ThreadingHTTPServer):
    daemon_threads, request_queue_size = True, 256

    def __init__(self, folder):
        super().__init__(("127.0.0.1", 0), Handler)
        self.folder, self.line, self.other, self.late = pathlib.Path(folder), Line(), {}, {}
        self.faults, self.kinds, self.rng, self.lock = 0.0, FAULTS, random.Random(1), threading.Lock()
        self.log, self.times, self.start, self.made = [], [], time.monotonic(), collections.Counter()
        self.here = self.most = self.crowd = self.wave = 0
        self.newest = 0.0
        self.turn, self.parts, self.shy, self.others, self.login, self.missing = None, True, False, True, False, 404

    def handle_error(self, request, client_address):
        pass  # a reader that doesn't need the rest of an answer hangs up


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.do_GET()

    def do_OPTIONS(self):
        """A browser asks first whether a page of another server may send this header."""
        self.send(self.path, 204, {"Access-Control-Allow-Headers": "Range"} if self.server.others else {}, b"")

    def do_GET(self):
        s, path = self.server, self.path.split("?")[0]
        self.moved = path.startswith("/moved/")
        path = path[6 * self.moved:]
        with s.lock:
            s.here += 1
            s.most = max(s.most, s.here)
            s.newest, wave = time.monotonic(), s.wave
        self.waits = True
        try:
            while s.crowd and s.wave == wave:
                with s.lock:
                    if s.here >= s.crowd:
                        s.crowd = 0
                    elif s.wave == wave and time.monotonic() - s.newest > 1:
                        s.newest, s.wave = time.monotonic(), wave + 1
                time.sleep(0.002)
            with s.turn or contextlib.nullcontext():
                self.answer(s, path)
        finally:
            self.answered()

    def answered(self):
        """Counted before the last bytes are on their way: whoever has them can ask the next question at once."""
        if self.waits:
            self.waits = False
            with self.server.lock:
                self.server.here -= 1

    def answer(self, s, path):
        self.began = time.monotonic()
        time.sleep(s.line.rtt + s.late.get(path, 0) / 1000)
        with s.lock:
            other = s.other.get(path, s.folder / path.lstrip("/"))
            name = pathlib.Path(other if not isinstance(other, list) else other.pop(0) if len(other) > 1 else other[0])
        wanted = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", "") if s.parts else "")
        with s.lock:
            fault = s.rng.choice(s.kinds) if s.rng.random() < s.faults else ""
            place = s.rng.random()
            s.made[fault] += 1
        if s.login and not path.endswith(".html") and "guest=yes" not in self.headers.get("Cookie", ""):
            return self.send(path, 401, {}, b"who are you?\n")
        if ".." in path or not name.is_file():
            return self.send(path, s.missing, {}, b"not here\n")
        size, changed = name.stat().st_size, name.stat().st_mtime
        same = {"ETag": f'"{int(changed * 1e6):x}-{size:x}"', "Last-Modified": self.date_time_string(int(changed)), "Accept-Ranges": "bytes" if s.parts else "none",
                "Cache-Control": "max-age=60", "Content-Type": mimetypes.guess_type(name.name)[0] or "application/octet-stream"}
        if same["ETag"] in self.headers.get("If-None-Match", ""):
            return self.send(path, 304, same, b"")
        first, last = (int(wanted[1]), min(int(wanted[2]), size - 1)) if wanted else (0, size - 1)
        if fault.isdigit() or first > last:
            return self.send(path, int(fault or 416), {"Content-Range": f"bytes */{size}"}, b"no\n")
        if fault == "closed":
            self.close_connection = True
            return self.connection.shutdown(socket.SHUT_RDWR)
        if fault == "mute":  # it has heard the question, but says nothing
            with s.lock:
                s.log.append([path, first, last, 0])
            return self.until_the_reader_hangs_up()
        if fault == "moved" and not self.moved:
            return self.send(path, 302, {"Location": "/moved" + path}, b"")
        if fault == "login page":
            return self.send(path, 200, {"Content-Type": "text/html"}, b"<!doctype html><title>Who are you?</title>\n")
        status = 206 if wanted else 200
        if fault == "whole":
            status, first, last = 200, 0, size - 1
        if fault == "less" and last > first and self.command == "GET":
            last = first + int((last - first) * place)
        if status == 206 and fault in ("more", "elsewhere"):  # some bytes beyond the end, or as many of another place
            by = 1 + int(5000 * place)
            first, last = (first if fault == "more" else min(first + by, size - 1)), min(last + by, size - 1)
        head = {"Content-Range": f"bytes {first}-{last}/{size}"} if status == 206 and not s.shy else {}
        if s.login and path.endswith(".html"):
            head["Set-Cookie"] = "guest=yes; Path=/; SameSite=Strict"
        self.send(path, status, {**head, **same}, (name, first, last + 1), fault, place)
        with s.lock:
            s.times.append([round(1000 * (t - s.start), 1) for t in (self.began, time.monotonic())])

    def until_the_reader_hangs_up(self):
        self.close_connection = True
        self.connection.settimeout(60)
        self.connection.recv(1)

    def send(self, path, status, headers, body, fault="", place=0.0):
        s = self.server
        with s.lock:
            s.log.append([path, *((0, -1) if isinstance(body, bytes) else (body[1], body[2] - 1)), status])
        length = len(body) if isinstance(body, bytes) else body[2] - body[1]
        self.send_response(status)
        for k, v in {**headers, "Content-Length": 0 if fault == "empty" else length, **({"Access-Control-Allow-Origin": "*"} if s.others else {})}.items():
            self.send_header(k, str(v))
        self.end_headers()
        if self.command == "HEAD" or fault == "empty":
            return
        if isinstance(body, bytes):
            self.answered()
            return self.wfile.write(body)
        name, at, end = body
        if fault == "drip":  # as if it came soon, but it never will
            self.close_connection = True
            with open(name, "rb") as f:
                f.seek(at)
                for byte in f.read(min(1200, end - at)):
                    self.wfile.write(bytes([byte]))
                    time.sleep(0.05)
            return
        wrong = at + int((end - at) * place) if fault.startswith("wrong") else -1
        stop = at + max(1, int((end - at) * place)) if fault in ("cut", "silent") else end
        with open(name, "rb", buffering=0) as f:
            while at < stop:
                data = os.pread(f.fileno(), min(PIECE, stop - at), at)
                if not data:
                    break
                if at <= wrong < at + len(data):
                    data = bytearray(data)
                    i = wrong - at
                    data[i:i + (64 if fault == "wrong bytes" else 1)] = bytes(b ^ 0x5A for b in data[i:i + (64 if fault == "wrong bytes" else 1)])
                s.line.wait(len(data))
                at += len(data)
                if at >= end:
                    self.answered()
                self.wfile.write(data)
        if fault == "silent":
            self.until_the_reader_hangs_up()
        if fault == "cut":
            time.sleep(0.03)  # a browser forgets what nobody has read when a connection breaks
            self.close_connection = True
            self.connection.shutdown(socket.SHUT_RDWR)


def main():
    args = sys.argv[1:]
    options = {args[i]: float(args[i + 1]) for i in range(1, len(args), 2)}
    server = Server(args[0])
    server.line.rtt, server.line.speed = options.get("--rtt", 0) / 1000, options.get("--mbit", 0) * 1e6 / 8
    if options.get("--connections"):  # browsers open no more than 6 to a server that speaks HTTP/1.1
        server.turn = threading.BoundedSemaphore(int(options["--connections"]))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    print(server.server_address[1], flush=True)
    for line in sys.stdin:
        command = json.loads(line)
        with server.lock:
            server.faults = command.get("faults", server.faults)
            if "seed" in command:
                server.rng = random.Random(command["seed"])
            server.other.update(command.get("files", {}))
            for name in ("late", "parts", "shy", "others", "login", "kinds", "missing", "crowd"):
                setattr(server, name, command.get(name, getattr(server, name)))
            if "line" in command:
                server.line.rtt, server.line.speed = command["line"][0] / 1000, command["line"][1] * 1e6 / 8
            said, server.log, times, server.times = server.log, [], server.times, []
            made = {k: v for k, v in server.made.items() if k}
            most, server.most = server.most, server.here
        print(json.dumps({"asked": said, "faults": made, "times": times, "most": most}), flush=True)


if __name__ == "__main__":
    main()

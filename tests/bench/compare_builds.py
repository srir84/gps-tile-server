#!/usr/bin/env python3
"""compare_builds.py OLD NEW FILE.gpt2...: do two builds of gpstiles give the same answers, and is the new one as fast?
Both serve the same files at the same time and get each query in turn (old new, new old, ...) on warm caches. Prints the
median times. Exits 1 if an answer differs, if one query got more than 25% slower (and more than 0.1 ms), or if all of
them together (geometric mean) got more than 5% slower. Queries for files that aren't given are left out. A header that
came later (LATER) may be missing in the old one's answers, and only there. A .counts tile is compared unpacked: how
small it gets isn't part of the format (FORMAT.md 5.1)."""
import http.client
import math
import re
import statistics
import subprocess
import sys
import time
import zlib

LA = "-118.4,33.6,-118.1,33.55,-117.9,33.75,-118.05,33.95,-118.3,33.9,-118.45,33.75"
NYC = "-74.02,40.70,-73.97,40.71,-73.93,40.78,-73.95,40.81,-74.00,40.76"
AIS_DAY, NYC_DAY, TD_HOUR = "t0=1675209600&t1=1675295999", "t0=1262304000&t1=1262390399", "t0=1202000000&t1=1202003600"
QUERIES = [  # name, dataset, path after it ("/tiles/ID" or "/api/datasets/ID")
    ("tile, whole world", "ais-2023-timed", "/tiles/{}/4/4/6.png"),
    ("tile, one hour", "tdrive-timed", "/tiles/{}/12/3371/1552.png?" + TD_HOUR),
    ("tile, one day", "nyc-taxi-timed", "/tiles/{}/11/603/769.png?" + NYC_DAY),
    ("counts tile", "ais-2023-timed", "/tiles/{}/6/16/25.counts"),
    ("count, box and day", "ais-2023-timed", "/api/datasets/{}/count?bbox=-118.5,33.5,-117.9,34.0&" + AIS_DAY),
    ("count, polygon", "ais-2023-timed", "/api/datasets/{}/count?poly=" + LA),
    ("count, polygon and day", "ais-2023-timed", "/api/datasets/{}/count?poly=" + LA + "&" + AIS_DAY),
    ("count, polygon and week", "nyc-taxi-timed", "/api/datasets/{}/count?poly=" + NYC + "&t0=1262304000&t1=1262908799"),
    ("histogram, polygon", "nyc-taxi-timed", "/api/datasets/{}/histogram?poly=" + NYC + "&bins=64"),
    ("histogram, box", "ais-2023-timed", "/api/datasets/{}/histogram?bbox=-118.5,33.5,-117.9,34.0&bins=256"),
    ("hotspots", "tdrive-timed", "/api/datasets/{}/hotspots?bbox=116.2,39.8,116.6,40.05&k=5"),
    ("export, 20,000 rows", "tdrive-timed", "/api/datasets/{}/export.csv?bbox=116.2,39.8,116.6,40.05&limit=20000"),
]


LATER = {"x-snapshot"}  # the version of the data that an answer is of: step 46


def unpacked(body):
    """A .counts tile without what depends on how it was compressed: body_len at 64 and the header's CRC-32 at 76."""
    if body[:8] != b"GPSCNT1\0":
        return body
    return body[:64] + body[68:76] + (zlib.decompress(body[80:]) if body[11] == 1 else body[80:])


def without_later(old, new):
    """The new answer without the headers of LATER that the old one doesn't have."""
    had = {name for name, _ in old[1]}
    return new[0], [(name, value) for name, value in new[1] if name in had or name not in LATER], new[2]


class Server:
    def __init__(self, binary, files):
        self.process = subprocess.Popen([binary, "serve", "--port", "0", "--cache-mib", "512", *files],
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        for line in self.process.stdout:
            port = re.search(r"http://127\.0\.0\.1:(\d+)", line)
            if port:
                self.connection = http.client.HTTPConnection("127.0.0.1", int(port[1]), timeout=120)
                return
        raise SystemExit(f"compare_builds: {binary} didn't start")

    def get(self, path):
        start = time.perf_counter()
        self.connection.request("GET", path)
        response = self.connection.getresponse()
        body = response.read()
        ms = (time.perf_counter() - start) * 1000
        said = sorted((k.lower(), v) for k, v in response.getheaders() if k.lower().startswith(("x-", "content-type")))
        return ms, (response.status, said, re.sub(rb'"(query_ms|elapsed_ms|cache[^"]*)":[^,}]*', b"", unpacked(body)))


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    files = sys.argv[3:]
    ids = {re.sub(r".*/|\.[^.]*$", "", f) for f in files}
    servers, wrong, ratios = [], [], []
    try:
        for binary in sys.argv[1:3]:
            servers.append(Server(binary, files))
        print(f"{'query':26s} {'old ms':>8s} {'new ms':>8s}  change")
        for name, dataset, path in QUERIES:
            if dataset not in ids:
                continue
            path = path.format(dataset)
            (first_ms, answer), (_, other) = [s.get(path) for s in servers]
            answers = (answer, other)
            times, odd = [[], []], other if without_later(answer, other) != answer else None
            for i in range(16 if first_ms > 40 else 120):
                for k in ((0, 1), (1, 0))[i % 2]:
                    ms, got = servers[k].get(path)
                    times[k].append(ms)
                    odd = got if got != answers[k] else odd
            if answer[0] != 200 or odd is not None:
                wrong.append(f"{name}: the answers differ (HTTP {answer[0]} and {(odd or answer)[0]})")
            old, new = (statistics.median(t) for t in times)
            ratios.append(new / old)
            print(f"{name:26s} {old:8.3f} {new:8.3f}  {100 * (new / old - 1):+5.1f}%")
            if new > 1.25 * old and new - old > 0.1:
                wrong.append(f"{name}: {old:.3f} -> {new:.3f} ms")
    finally:
        for s in servers:
            s.process.terminate()
    if not ratios:
        raise SystemExit("compare_builds: no query for these files")
    mean = math.exp(statistics.fmean(math.log(r) for r in ratios))
    if mean > 1.05:
        wrong.append(f"all queries together: {100 * (mean - 1):+.1f}%")
    for w in wrong:
        print("FAIL", w)
    print(f"{len(ratios)} queries, the same answers, {100 * (mean - 1):+.1f}% time on average" if not wrong else "not as good")
    sys.exit(bool(wrong))


if __name__ == "__main__":
    main()

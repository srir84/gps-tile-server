"""Many clients at the same time: each has a connection of its own and asks its next question as soon as it has an answer. bench/clients.c compares every answer.
`own` compares gpstiles programs on this machine: counts for more and more clients, then quick counts beside questions that take long. `race` asks gpstiles and ClickHouse step 47's
600 boxes; each runs in a container with the same limit of processors and memory, and ClickHouse with one thread for a question, with as many as there are processors, and with one
while only some of the questions are answered at a time and the others wait. `table` prints the results, and `short` the README's table. The counts of the 600 boxes come from the raw points. All other answers are compared with those that the same program gives when nobody else asks."""
import argparse
import http.client
import json
import math
import os
import pathlib
import platform
import random
import re
import secrets
import subprocess
import sys
import tempfile
import time
import urllib.parse
import zlib

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import engines
import step47
from config import atomic_write_text, docker_cap_flags

BIG = ("histogram", "hotspots", "polygon", "box", "tile", "values")
FIRST_DAY = 1672531200  # of the ships' positions: 2023-01-01
MACHINE = {"system": f"{platform.system()} {platform.machine()}", "processors": os.cpu_count()}


def boxes(m, name, classes):
    """Step 47's frozen questions, as lines for clients.c."""
    return [f"\"count\":{q['expected_count']}}}\tGET\t/api/datasets/{name}/count?bbox={q['west']},{q['south']},{q['east']},{q['north']}&t0={q['gpstiles_t0']}&t1={q['gpstiles_t1']}"
            for q in m["queries"] if q["class"] in classes]


def quick(name):
    """200 boxes as large as a harbor."""
    r = random.Random(3)
    for _ in range(200):
        w, s = r.uniform(-95, -85), r.uniform(28, 30)
        yield f"/api/datasets/{name}/count?bbox={w:.4f},{s:.4f},{w + .1:.4f},{s + .1:.4f}"


def tiles(name):
    """Beijing's taxis as a map's tiles, which don't count as questions that count points."""
    for z, x, y in ((z, x, y) for z, x0, y0 in ((11, 1685, 775), (12, 3371, 1550), (13, 6743, 3102)) for x in range(x0, x0 + 3) for y in range(y0, y0 + 3)):
        yield f"/tiles/{name}/{z}/{x}/{y}.counts"


def heavy(kind, name):
    """50 questions of one kind, about weeks and whole seas."""
    r = random.Random(4)
    for _ in range(50):
        w, s = r.uniform(-98, -80), r.uniform(24, 32)
        ring = ",".join(f"{w + 6 + (5 + r.random()) * math.cos(math.pi * k / 12):.4f},{s + 4 + (3 + r.random()) * math.sin(math.pi * k / 12):.4f}" for k in range(24))
        t0 = FIRST_DAY + r.randrange(60 * 86400)
        box, window = f"bbox={w:.4f},{s:.4f},{w + 12:.4f},{s + 8:.4f}", f"t0={t0}&t1={t0 + r.randrange(20, 80) * 86400 + r.randrange(3600)}"
        yield {"histogram": f"/api/datasets/{name}/histogram?poly={ring}&bins=256", "hotspots": f"/api/datasets/{name}/hotspots?{box}&{window}",
               "polygon": f"/api/datasets/{name}/count?poly={ring}&{window}", "box": f"/api/datasets/{name}/count?{box}&{window}",
               "tile": f"/tiles/{name}/5/{r.randrange(6, 10)}/{r.randrange(11, 14)}.png?{window}", "values": f"/api/datasets/{name}/values?{box}&of=ship&by=type"}[kind]


class Server:
    """A gpstiles program of this machine with one file."""

    def __init__(self, program, file):
        self.process = subprocess.Popen([program, "serve", "--port", "0", file], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.port = int(re.search(r":(\d+)/", self.process.stdout.readline())[1])

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.kill()
        self.process.wait()

    def alone(self, paths):
        """Each answer's checksum while nobody else asks, as lines for clients.c."""
        line = http.client.HTTPConnection("127.0.0.1", self.port, timeout=60)
        for path in paths:
            line.request("GET", path)
            answer = line.getresponse()
            body = answer.read()
            if answer.status != 200:
                raise RuntimeError(f"HTTP {answer.status} for {path}: {body[:200]}")
            yield f"#{zlib.crc32(body):08x}\tGET\t{path}"


def parsed(run):
    """What clients.c says, also if answers were wrong or refused: then that is the result."""
    if run.returncode not in (0, 1) or not run.stdout:
        raise RuntimeError(f"clients ended with {run.returncode}: {run.stderr[-600:]}")
    if run.stderr:
        print(run.stderr[-600:], file=sys.stderr)
    return json.loads(run.stdout)


def each_once(ask, questions):
    """Each question is asked before anything is measured: all clients take theirs from one list, so the first answers are to all of them. `ask` does so for some seconds."""
    seconds = 1.0
    while (said := ask(seconds))["with_warm_up"] < questions + 8:
        if said["with_warm_up"] == 0 or seconds > 60:
            raise RuntimeError(f"hardly any answer is right: {said}")
        seconds *= 2


class Clients:
    def __init__(self, folder):
        self.tool, self.folder = folder / "clients", folder
        subprocess.run(["cc", "-std=c11", "-O2", "-o", self.tool, HERE / "clients.c", "-lz"], check=True)

    def begin(self, port, count, seconds, lines, warm):
        file = self.folder / f"{secrets.token_hex(4)}.txt"
        file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return subprocess.Popen([self.tool, "127.0.0.1", str(port), str(count), str(seconds), file, str(warm)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def end(self, run):
        out, err = run.communicate()
        return parsed(subprocess.CompletedProcess(run.args, run.returncode, out, err))

    def ask(self, port, count, seconds, lines, warm=0.5):
        return self.end(self.begin(port, count, seconds, lines, warm))


def own(args):
    runs, m = [], step47.frozen("tdrive", "step47")
    programs = dict(program.split("=", 1) if "=" in program else (program, program) for program in args.program)
    with tempfile.TemporaryDirectory(prefix="gpstiles-step52.") as folder:
        clients = Clients(pathlib.Path(folder))
        for program, path in programs.items() if args.small else []:
            with Server(path, args.small) as server:
                name = args.small.name.removesuffix(".gpt2")
                lines = list(server.alone(tiles(name))) if args.tiles else boxes(m, name, m["classes"])
                each_once(lambda seconds: clients.ask(server.port, 8, seconds, lines, 0), len(lines))
                for count in args.clients:
                    runs.append(dict(part="ladder", program=program, **clients.ask(server.port, count, args.seconds, lines)))
                    print(runs[-1], file=sys.stderr, flush=True)
        for kind in args.kinds if args.large else []:
            file = args.values if kind == "values" else args.large
            if file is None:
                continue
            name = file.name.removesuffix(".gpt2")
            for program, path in programs.items():
                with Server(path, file) as server:
                    few, much = list(server.alone(quick(name))), list(server.alone(heavy(kind, name)))
                    one, alone = clients.ask(server.port, 1, args.seconds, much), clients.ask(server.port, args.few, args.seconds, few)
                    others = clients.begin(server.port, args.many, args.seconds + 1, much, 0.5)
                    time.sleep(1)
                    beside = clients.ask(server.port, args.few, args.seconds, few, 0)
                    runs.append(dict(part="beside", program=program, kind=kind, one=one, alone=alone, beside=beside, heavy=clients.end(others)))
                print(runs[-1], file=sys.stderr, flush=True)
    atomic_write_text(args.out, json.dumps(dict(mode="own", machine=MACHINE, runs=runs), indent=1) + "\n")
    return 0


def processor_ms(server):
    """What all processes of a container have taken so far."""
    text = engines.run_cmd(["docker", "exec", server, "cat", "/sys/fs/cgroup/cpu.stat"], timeout=30).stdout.decode()
    return int(re.search(r"usage_usec (\d+)", text)[1]) / 1000


def into(container, path, data, then=""):
    engines.run_cmd(["docker", "exec", "-i", container, "sh", "-c", f"cat > {path}{then}"], input_bytes=data.encode(), timeout=120)


def ladder(args, client, server, address, port, lines, row):
    """Every number of clients, then a few with small boxes beside many with large ones."""
    def run(count, file, seconds, warm="1"):
        return ["docker", "exec", client, "/tmp/clients", address, str(port), str(count), str(seconds), file, warm]

    into(client, "/tmp/clients.c", (HERE / "clients.c").read_text(), " && gcc -std=c11 -O2 -o /tmp/clients /tmp/clients.c -lz")
    for part, its in lines.items():
        into(client, f"/tmp/{part}.txt", "\n".join(its) + "\n")
    runs = []
    each_once(lambda seconds: parsed(subprocess.run(run(8, "/tmp/all.txt", seconds, "0"), capture_output=True, text=True, timeout=seconds + 120)), len(lines["all"]))
    for count in args.clients:
        before = processor_ms(server)
        got = parsed(subprocess.run(run(count, "/tmp/all.txt", args.seconds), capture_output=True, text=True, timeout=args.seconds + 120))
        runs.append(dict(row, part="ladder", processor_ms=round((processor_ms(server) - before) / max(1, got["with_warm_up"]), 4), **got))
        print(runs[-1], file=sys.stderr, flush=True)
    alone = parsed(subprocess.run(run(args.few, "/tmp/few.txt", args.seconds), capture_output=True, text=True, timeout=args.seconds + 120))
    others = subprocess.Popen(run(args.many, "/tmp/much.txt", args.seconds + 1), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(1)
    beside = parsed(subprocess.run(run(args.few, "/tmp/few.txt", args.seconds, "0"), capture_output=True, text=True, timeout=args.seconds + 120))
    out, err = others.communicate(timeout=args.seconds + 120)
    runs.append(dict(row, part="beside", kind="boxes of a day", alone=alone, beside=beside, heavy=parsed(subprocess.CompletedProcess([], others.returncode, out, err))))
    print(runs[-1], file=sys.stderr, flush=True)
    return runs


PARTS = {"all": None, "few": ("local_1h",), "much": ("wide_1d",)}


def race_gpstiles(args, m, file):
    images, _ = engines.ensure_images({"gpstiles_v2"})
    image, rid = images["gpstiles_v2"], engines.new_run_id()
    net, vol, name = (f"gpst-s52-{rid}-{what}" for what in ("net", "data", "own"))
    try:
        engines.create_internal_network(net, rid)
        engines.create_volume(vol, rid)
        engines._copy_into_volume(vol, {file: "ds.gpt2"}, rid, image)
        client = engines.start_client_container(net, rid, image)
        engines.run_cmd(["docker", "run", "--pull=never", "-d", "--name", name, *engines.bench_labels(rid), *docker_cap_flags("4g", cpus=args.cpus, network=net, harden=True, pids_limit=4096),
                         "--mount", f"type=volume,source={vol},target=/vol,readonly", image, "serve", "--host", "0.0.0.0", "--port", "8080", *(["--workers", str(args.workers)] if args.workers else []), "/vol/ds.gpt2"], timeout=60)
        engines._wait_http_in_net(client, name, 8080)
        lines = {part: boxes(m, "ds", classes or m["classes"]) for part, classes in PARTS.items()}
        # Its address, as the server answers only to addresses and to names that it was told.
        address = engines.run_cmd(["docker", "inspect", "-f", "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", name], timeout=30).stdout.decode().strip()
        said = engines.run_cmd(["docker", "exec", client, "python3", "-I", "-c", f"import urllib.request; print(urllib.request.urlopen('http://{address}:8080/metrics').read().decode())"], timeout=30).stdout.decode()
        return ladder(args, client, name, address, 8080, lines, dict(engine="gpstiles", dataset=args.dataset, file=file.name, bytes=file.stat().st_size, cpus=args.cpus,
                                                                         workers=int(re.search(r"^gpstiles_workers (\d+)$", said, re.M)[1])))
    finally:
        engines.cleanup_run_resources(rid)


def race_clickhouse(args, m, plan):
    step47.CPUS = args.cpus
    rid = engines.new_run_id()
    prefix = f"gpst-s52-{rid}-"
    env = dict(id=rid, prefix=prefix, net=prefix + "net", vol=prefix + "data", password=secrets.token_hex(16))
    row = dict(plan, ingest_timeout_sec=3600)
    paths = sorted((step47.ROOT / "data/build").glob(step47.POINTS[args.dataset]))
    try:
        step47.setup(env, row)
        step47.sql(env, plan["ddl"])
        step47.load(env, paths, row, step47.insert_sql(plan, 0), "t")
        step47.storage(env, row, m["raw_valid_count"])
        step47.stop(env, remove=True)
        step47.start(env, row, False)
        step47.loaded(env, row)
        headers = ["\tHEADER\tX-ClickHouse-User: bench", f"\tHEADER\tX-ClickHouse-Key: {env['password']}"]
        runs, several = [], [dict(max_threads=n) for n in args.threads or sorted({1, max(1, int(args.cpus))})]
        if args.at_once != 0:
            # As many questions at a time as there are processors (one more, or one less, was slower); the others wait for their turn.
            at_once = args.at_once or max(1, int(args.cpus))
            step47.sql(env, "CREATE RESOURCE query (QUERY)")
            step47.sql(env, f"CREATE WORKLOAD all SETTINGS max_concurrent_queries = {at_once}")
            several.append(dict(max_threads=1, workload="all"))
        for more in several:
            settings = dict(plan["settings"], **more)
            path = "/?" + urllib.parse.urlencode(settings)
            lines = {part: headers + [f"={q['expected_count']}\tPOST\t{path}\t{step47.question(m, q, plan['order'])}" for q in m["queries"] if q["class"] in (classes or m["classes"])]
                     for part, classes in PARTS.items()}
            runs += ladder(args, env["client"], env["server"], env["server"], 8123, lines, dict(engine="clickhouse", variant=plan["variant"], version=row["engine_version"], dataset=args.dataset, bytes=row["disk_bytes"],
                                                                                                settings=settings, cpus=args.cpus, **(dict(at_once=at_once) if "workload" in more else {})))
        return runs
    finally:
        step47.cleanup(env)


def race(args):
    m, runs = step47.frozen(args.dataset, "step47"), []
    jobs = [lambda file=file: race_gpstiles(args, m, file) for file in args.file or []]
    for name in args.variant or []:
        plan = step47.variant(name, m)
        jobs.append(lambda plan=plan: race_clickhouse(args, m, plan))
    for job in jobs:
        runs += job()
        atomic_write_text(args.out, json.dumps(dict(mode="race", machine=MACHINE, seconds=args.seconds, runs=runs), indent=1) + "\n")
    return 0


def name_of(run):
    if "program" in run:
        return run["program"]
    if run["engine"] == "gpstiles":
        what = f"gpstiles {run['file']}, {run['workers']} workers"
    else:
        threads = run["settings"]["max_threads"]
        what = f"ClickHouse {run['variant']}, {'one thread' if threads == 1 else f'{threads} threads'} a question" + (f", {run['at_once']} at a time" if "at_once" in run else "")
    return f"{run['dataset']}, {run['cpus']:g} processors: {what}"


def beside_the_numbers(*results):
    """What else clients.c has counted, in words."""
    def all_of(*names):
        return sum(r[name] for r in results for name in names)
    words = ((all_of("refused"), f"of {all_of('refused', 'answers'):,} refused"), (all_of("wrong", "failed"), "wrong or lost"), (all_of("bad_in_warm_up"), "wrong, refused or lost before the clock started"),
             (all_of("never_served"), "clients without any answer"), (all_of("turned_away"), "connections turned away by the system"))
    return "".join(f" · {n:,} {what}" for n, what in words if n)


def table(documents):
    runs = [run for doc in documents for run in doc["runs"]]
    names, lines = list(dict.fromkeys(name_of(r) for r in runs)), []
    steps = [r for r in runs if r["part"] == "ladder"]
    if len({(name_of(r), r["clients"]) for r in steps}) < len(steps):
        raise ValueError("two runs have the same name and number of clients: put them into tables of their own")
    if steps:
        lines += ["| Clients | " + " | ".join(names) + " |", "|---:|" + "---:|" * len(names)]
        for count in sorted({r["clients"] for r in steps}):
            its = {name_of(r): r for r in steps if r["clients"] == count}
            cells = [f"{r['per_second']:,.0f}/s · {r['p50_ms']:.2f} / {r['p95_ms']:.2f} ms" + beside_the_numbers(r) if (r := its.get(name)) else "—" for name in names]
            lines.append(f"| {count} | " + " | ".join(cells) + " |")
        busy = max(r["client_busy"] for r in steps)
        lines += ["", f"Right answers a second, and the time that half and 95 of 100 of them took at most. Each client asks again as soon as it has its answer, for {', '.join(sorted({format(r['seconds'], 'g') for r in steps}))} seconds. "
                  f"The longest wait: {max(max(r['most_ms'], r['still_waiting_ms']) for r in steps):,.0f} ms. All clients together used at most {busy:.2f} of the one processor that they can use"
                  + (": so part of the time is theirs." if busy > 0.7 else "."), ""]
    pairs = [r for r in runs if r["part"] == "beside"]
    if pairs:
        lines += ["| Beside them | | Quick ones alone | Quick ones beside them | Long ones |", "|---|---|---:|---:|---:|"]
        for r in pairs:
            cells = [f"{x['p50_ms']:.2f} / {x['p95_ms']:.2f} / {x['p99_ms']:.2f} ms" for x in (r["alone"], r["beside"])]
            lines.append(f"| {r['heavy']['clients']} × {r['kind']} | {name_of(r)} | {' | '.join(cells)} | {r['heavy']['per_second']:,.0f}/s · {r['heavy']['p50_ms']:.1f} ms" + beside_the_numbers(*(r[k] for k in ("one", "alone", "beside", "heavy") if k in r)) + " |")
    return "\n".join(lines)


def short(documents):
    """The README's table: 8, 64 and 200 clients, and of ClickHouse's runs the one with the most answers a second for each. A later file's runs take the places of an earlier one's."""
    def cell(r):
        return f"{r['per_second']:,.0f} · {r['p50_ms']:,.3g} / {r['p95_ms']:,.3g} ms" if r["p95_ms"] < 1000 else f"{r['per_second']:,.0f} · {r['p50_ms']:,.0f} / {r['p95_ms']:,.0f} ms"

    runs = {}
    for r in (r for doc in documents for r in doc["runs"] if r["part"] == "ladder"):
        who = "ClickHouse" if r["engine"] == "clickhouse" else "`gpstiles --by-time`" if "by-time" in r["file"] else "`gpstiles`"
        its = runs.setdefault(r["dataset"], {}).setdefault(who, {})
        if who != "ClickHouse" or r["clients"] not in its or r["per_second"] > its[r["clients"]]["per_second"]:
            its[r["clients"]] = r
    lines = ["| | 8 clients | 64 clients | 200 clients |", "|---|---:|---:|---:|"]
    for dataset, name in (("nyc", "New York's taxis"), ("ais", "Ships")):
        for who in ("ClickHouse", "`gpstiles`", "`gpstiles --by-time`"):
            if who in runs.get(dataset, {}):
                lines.append(f"| {name}: {who} | " + " | ".join(cell(runs[dataset][who][n]) for n in (8, 64, 200)) + " |")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("own")
    p.add_argument("--program", action="append", required=True, metavar="[NAME=]PATH", help="a gpstiles program, repeat to compare")
    p.add_argument("--small", type=pathlib.Path, help="T-Drive's points with times (tdrive-timed.gpt2), for more and more clients")
    p.add_argument("--tiles", action="store_true", help="more and more clients ask for map tiles instead of counts")
    p.add_argument("--large", type=pathlib.Path, help="the ships' positions of five months (ais-2023-timed.gpt2), for questions that take long")
    p.add_argument("--values", type=pathlib.Path, help="ships with their numbers and types, built with --tracks ship, for the kind `values`")
    p.add_argument("--kinds", nargs="+", choices=BIG, default=BIG)
    p = sub.add_parser("race")
    p.add_argument("--dataset", choices=step47.POINTS, required=True)
    p.add_argument("--file", type=pathlib.Path, action="append", help="a .gpt2 of the dataset for gpstiles")
    p.add_argument("--variant", action="append", help="a table for ClickHouse, named as in step47.py")
    p.add_argument("--threads", type=int, nargs="+", help="ClickHouse's max_threads for a question, one run for each (default: 1, and as many as there are processors)")
    p.add_argument("--at-once", type=int, help="one more run in which ClickHouse answers only so many questions at a time, and the others wait (default: as many as there are processors; 0: no such run)")
    p.add_argument("--workers", type=int, help="gpstiles serve's --workers (default: its own choice)")
    p.add_argument("--cpus", type=float, default=8, help="processors for a server (default 8)")
    for p in sub.choices.values():
        p.add_argument("--clients", type=int, nargs="+", default=[1, 8, 32, 64, 200])
        p.add_argument("--few", type=int, default=4, help="clients with quick questions (default 4)")
        p.add_argument("--many", type=int, default=16, help="clients beside them (default 16)")
        p.add_argument("--seconds", type=float, default=4.0, help="how long each is measured (default 4)")
        p.add_argument("--out", type=pathlib.Path, required=True)
    for name in ("table", "short"):
        sub.add_parser(name).add_argument("files", type=pathlib.Path, nargs="+")
    args = parser.parse_args()
    if args.cmd in ("table", "short"):
        print((table if args.cmd == "table" else short)([json.loads(p.read_text(encoding="utf-8")) for p in args.files]))
        return 0
    return own(args) if args.cmd == "own" else race(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(str(error))

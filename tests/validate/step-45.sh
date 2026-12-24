#!/bin/bash
# step-45.sh: validates Step 45 (maps straight from object storage): the folder that tools/site.py makes, and the browser reader that
# reads it from a web server. The server here is tests/wasm/range_server.py. It can be slow, and break in 19 ways.
#   - each sidecar is what docs/FORMAT.md says, in the eyes of the independent reader
#   - 2,000 random questions while every tenth answer of the server is a wrong one: the same answers as from gpstiles' own server. Half
#     of them are asked ten at once, of a reader that has little room, and a browser's store that loses, spoils or refuses pieces
#   - other data on the server from one moment to the next, with old files gone; lasting damage; no sidecar; a server that sends only
#     whole files, or breaks in the same way every time: the right answer or an error, never another answer; a question that would
#     fetch too much is refused
#   - over a line of 40 ms and 50 Mbit/s: a first view, whole pages, and a hundred counts of places in time
#   - Chrome: the first and the second visit, a question that nobody waits for any more, wrong addresses, two tabs, a map behind a
#     login, data on another server than the page, a line so slow that each answer takes longer than the page waits for a silent reader,
#     names that are taken: by a file that the browser keeps, by a folder called "tiles", by another page of the site
# Needs node, and emcc or Docker for `make wasm`. Without Chrome that part is SKIPPED. The data are 2 million made-up flights, and the
# taxis of T-Drive in 7 days with a rollup (data/build/tdrive-timed.pts; without it, made-up points).
# STEP45_SITE=FOLDER/NAME.gpsm: the speed of these data, with their sidecar beside them, too. (All ships of five months in 22 weeks, say.)
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step45.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

command -v node > /dev/null || { echo "  SKIPPED (no node)"; exit 0; }
make --no-print-directory -s build/gpstiles build/demo-gen || fail "make failed"
if command -v emcc > /dev/null || docker info > /dev/null 2>&1; then
    made=no
    for pause in 0 5; do # Docker that has just woken up refuses the first time
        sleep $pause
        make --no-print-directory -s wasm > "$work/log" 2>&1 && made=yes && break
    done
    [ $made = yes ] || fail "make wasm failed: $(tail -5 "$work/log")"
elif [ ! -f wasm/dist/worker.js ]; then
    echo "  SKIPPED (neither emcc nor Docker for make wasm)"
    exit 0
fi
bytes=$(wc -c < wasm/dist/gpstiles.wasm | tr -d ' ')
[ "$bytes" -le 409600 ] || fail "gpstiles.wasm has $bytes bytes, more than 409,600"
if [ -f data/build/tdrive-timed.pts ]; then
    cc -std=c11 -O2 -o "$work/split" tests/bench/split_pts.c -lz || fail "can't build the splitter"
fi

python3 -B - "$work" "$ROOT" "${STEP45_SITE:-}" "$bytes" <<'PY' || fail "see above"
import collections, concurrent.futures, json, math, os, pathlib, random, re, shutil, statistics, struct, subprocess, sys, time

work, root, more, wasm_bytes = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3], int(sys.argv[4])
sys.path[:0] = [str(root / d) for d in ("tests/validate", "tests/e2e", "tools")]
os.environ["GPSTILES_BIN"] = str(root / "build/gpstiles")
sys.path.append(str(root / "tests/wasm"))
import browser, format_ref, online, range_server

BIN, SITE = root / "build/gpstiles", work / "site"
RTT, MBIT = 40, 50


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"FAIL {' '.join(map(str, args))}: {r.stdout[-500:]}{r.stderr[-1500:]}")
    return r.stdout


def ok(text):
    print(f"  ok  {text}", flush=True)


# ---- The data, and the folder ----
def flights(name, seed):
    (work / f"{name}.csv").write_bytes(subprocess.run([root / "build/demo-gen", "--seed", str(seed)], capture_output=True, check=True).stdout)
    run(BIN, "import", "--lon-col", 1, "--lat-col", 2, "--time-col", 3, "-o", work / f"{name}.pts", work / f"{name}.csv")
    run(BIN, "build", "--time-step", 60, "-o", work / f"{name}.gpt2", work / f"{name}.pts")
    (work / f"{name}.csv").unlink()


def taxis():
    points = root / "data/build/tdrive-timed.pts"
    if not points.exists():
        print("  (without data/build/tdrive-timed.pts: made-up points in days.gpsm)")
        import test_remote
        return test_remote.make_data(work)
    from points import DAY, FIRST
    run(work / "split", points, work / "day", *(FIRST + i * DAY for i in range(8)))
    parts = [work / f"day{i:02d}.gpt2" for i in range(7)]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda p: run(BIN, "build", "--grid", f"{FIRST}:10", "-o", p, p.with_suffix(".pts")), parts))
    run(BIN, "manifest", "add", work / "days.gpsm", *parts)
    run(BIN, "merge", "--rollup", work / "days.gpsm")


with concurrent.futures.ThreadPoolExecutor(3) as pool:
    for job in [pool.submit(flights, "flights", 1), pool.submit(flights, "newer", 2), pool.submit(taxis)]:
        job.result()
run(sys.executable, "-I", "-B", root / "tools/site.py", SITE, work / "flights.gpt2", work / "days.gpsm", "--gpstiles", BIN)
run(sys.executable, "-I", "-B", root / "tools/site.py", "--index-only", work / "newer.gpt2", "--gpstiles", BIN)
DATA = {"flights": "data/flights.gpt2", "days": "data/days/days.gpsm"}
sizes = []
for name, path in DATA.items():
    side = (SITE / f"{path}.gpri").read_bytes()
    says = format_ref.decode_sidecar(side)
    sizes.append(f"{name}: {says['count']:,} points, {says['data_bytes'] / 1e6:.1f} MB, sidecar {len(side) / 1e6:.2f} MB")
ok(f"tools/site.py: {'; '.join(sizes)}; both as docs/FORMAT.md says. gpstiles.wasm: {wasm_bytes:,} bytes")
native = {name: online.Native(BIN, SITE / path) for name, path in DATA.items()}


# ---- The same answers, from a server that breaks ----
def ask(job):
    name, seed, n, tight = job
    here, web = online.Native(BIN, SITE / DATA[name]), online.Web(SITE)
    q, reader, c = online.Questions(here, name, seed), online.Reader(**({"KEEP": 1, "MOST": 6, "STORE": 3} if tight else {})), collections.Counter()
    web.tell(faults=0.1, seed=seed)
    for i in range(0, n, 10):
        if i % 20 == 0:  # start again with nothing: what was fetched stays, and the taxis' files are small
            if i > 0:
                reader.close_dataset(name)
            said = reader.open(web.url(DATA[name]))
            if said["errors"]:
                raise SystemExit(f"FAIL {DATA[name]} doesn't open: {said}")
        paths = [q.one() for _ in range(10)]
        answers = reader.view(paths) if tight else [reader.get(p) for p in paths]
        for path, got in zip(paths, answers):
            want = here.get(path)
            c["with points"] += online.points(want) > 0
            c["refused by both"] += want[0] == got["status"] != 200
            if got["status"] in (500, 502, 503, 504) and want[0] == 200:  # one part was refused three or five times in a row: once in a few runs. The page says so
                c[f"said: {got['body'].strip()[:160]}"] += 1
                got = reader.get(path)
            if not online.same(want, got):
                raise SystemExit(f"FAIL {name} {path}: {want[0]} {want[2][:200]} here, {got['status']} {got['body'][:200]} from the web server")
            c["same"] += 1
        if tight:  # once nobody asks any more
            end = reader.get("^60/api/datasets")
            assert end["kept"] <= 3 << 20 and end["memory"] <= 1 << 20 and end["open"] == 0, (paths, end["kept"], end["memory"], end["open"])
    faults = web.tell()["faults"]
    if tight:
        c.update({f"{k} pieces in the store": v for k, v in end["store"].items()})
    for p in (reader, here, web):
        p.close()
    return c, faults


# ---- What changes, is damaged, or isn't there ----
def answers(web, path, name, files, n, seed, before=0, then=None, **limits):
    """Asks n questions, and compares with what gpstiles' own server says of each of `files`. -> how often which was right, or none answered"""
    rights = [online.Native(BIN, f) for f in files]
    q, reader, c = online.Questions(rights[0], name, seed), online.Reader(web.url(path), **limits), collections.Counter()
    for i in range(n):
        if i == before and then:
            then()
        path = q.one()
        got = reader.get(path)
        fits = [k for k, r in enumerate(rights) if online.same(r.get(path), got)]
        if fits:
            c["both" if len(fits) > 1 else fits[0]] += 1
            assert fits != [0] or not c[1], f"{path}: an answer of the old data after one of the new"
        elif got["status"] in (500, 502, 503):
            c["error"] += 1
        elif limits and got["status"] == 422 and "the answer lies in more than" in got["body"]:
            c["too much"] += 1
        else:
            raise SystemExit(f"FAIL {path}: {got['status']} {got['body'][:300]}, which nobody else says")
    for p in (reader, *rights):
        p.close()
    return c


other, address = work / "other", "/data/flights.gpt2"
other.mkdir()
(work / "bare").mkdir()
shutil.copyfile(work / "newer.gpt2", other / "flights.gpt2")
shutil.copyfile(work / "flights.gpt2", work / "bare/flights.gpt2")
os.link(work / "bare/flights.gpt2", work / "bare/100%.gpt2")
OLD, NEW = SITE / DATA["flights"], other / "flights.gpt2"
(work / "many").mkdir()  # datasets with the same points
for i, end in ((i, end) for i in range(42) for end in ("", ".gpri")):
    os.link(f"{OLD}{end}", work / f"many/n{i}.gpt2{end}")


def renamed(got, i):
    """An answer names its dataset."""
    return {**got, "body": got["body"].replace(f'"n{i % 12}"', '"flights"')}


def replaced(seed):
    web = online.Web(SITE)
    c = answers(web, DATA["flights"], "flights", [OLD, NEW], 120, seed, 20,
                lambda: web.tell(files={address: str(work / "newer.gpt2"), address + ".gpri": str(work / "newer.gpt2.gpri")}))
    web.close()
    assert c[0] >= 5 and c[1] >= 50 and not c["error"], c
    return f"new data and sidecar while a page is open: {c[0] + c['both']} answers of the old, {c[1]} of the new, {c['error']} errors"


def replaced_in_part(seed):
    web = online.Web(SITE)  # and there is room for one question only: not for one that waits for the new data to be opened
    c = answers(web, DATA["flights"], "flights", [OLD, NEW], 120, seed, 20, lambda: web.tell(files={address: str(work / "newer.gpt2")}), MOST=0)
    web.close()
    assert c[0] >= 5 and c[1] >= 50 and not c["error"], c
    return f"new data beside the old sidecar: {c[0] + c['both']} of the old, {c[1]} of the new, {c['error']} errors"


def replaced_files(seed):
    """A dataset of several files: one is dropped, the rollup is another one, and nobody keeps the old ones."""
    folder, later = (SITE / DATA["days"]).parent, work / "later"
    shutil.copytree(folder, later)
    first = (later / "days.gpsm").read_bytes()[512 + 64:512 + 128].split(b"\0")[0].decode()
    run(BIN, "manifest", "drop", later / "days.gpsm", "--file", first)
    run(BIN, "merge", "--rollup", later / "days.gpsm")
    run(BIN, "manifest", "gc", later / "days.gpsm")
    run(sys.executable, "-I", "-B", root / "tools/site.py", "--index-only", later / "days.gpsm", "--gpstiles", BIN)
    names = {f.name for f in folder.iterdir()} | {f.name for f in later.iterdir()}
    gone = [n for n in names if not (later / n).exists()]
    assert len(gone) == 2, gone
    web = online.Web(SITE)
    c = answers(web, DATA["days"], "days", [SITE / DATA["days"], later / "days.gpsm"], 120, seed, 20,
                lambda: web.tell(files={f"/data/days/{n}": str(later / n) for n in names}))
    web.close()
    assert c[0] + c["both"] >= 10 and c[1] >= 20 and not c["error"], c  # most answers are the same without the first of the days
    return f"a dataset of {len(names) - 3} files, {len(gone)} of which are gone: {c[0] + c['both']} of the old, {c[1]} of the new, {c['error']} errors"


def damaged(seed):
    data, rng = bytearray(OLD.read_bytes()), random.Random(seed)
    for _ in range(60):
        data[rng.randrange(len(data))] ^= 1 << rng.randrange(8)
    (work / f"damaged{seed}.gpt2").write_bytes(data)
    web = online.Web(SITE)
    web.tell(files={address: str(work / f"damaged{seed}.gpt2")})
    c = answers(web, DATA["flights"], "flights", [OLD], 75, seed)
    web.close()
    assert c[0] >= 10 and c["error"] >= 10, c
    return f"60 wrong bits in the data: {c[0]} right answers, {c['error']} errors"


def little(seed):
    web, fetched = online.Web(SITE), {}
    c = answers(web, DATA["flights"], "flights", [OLD], 200, seed, BUDGET=1)
    assert c[0] >= 150 and c["too much"] >= 2 and c["error"] == 0, c
    # The first rows of an export are near its start: it fetches only so far, however much there is. And times are read only as far as
    # somebody needs them: to the end if they are shown, else to where it is clear whether they are in the window.
    for name, path in DATA.items():
        here = online.Native(BIN, SITE / path)
        time = here.json("/api/datasets")["datasets"][0]["time"]
        third = (time["max"] - time["min"]) // 3
        for window in ("", f"&t0={time['min'] + third}&t1={time['min'] + 2 * third}"):
            for n in (1, 10, 300):
                ask, sizes = f"/api/datasets/{name}/export.csv?bbox={online.WORLD}&limit={n}{window}", []
                for tail, budget in (("", 1), ("&include_time=1", 64)):
                    reader = online.Reader(web.url(path), BUDGET=budget)
                    want, got = here.get(ask + tail), reader.get(ask + tail)
                    assert online.same(want, got) and want[2].count(b"\n") == n + 1, (ask + tail, got["status"], got["body"][:200])
                    sizes.append(got["bytes"])
                    reader.close()
                assert sizes[0] < sizes[1], (ask, sizes)
                fetched[name, bool(window), n] = sizes
        here.close()
    web.close()
    rows = [f"{fetched['days', w, 300][0] / 1e3:.0f} kB for 300 of days{t}, with their times {fetched['days', w, 300][1] / 1e6:.1f} MB" for w, t in ((False, ""), (True, " in a third of the time"))]
    return (f"a reader that may fetch 1 MB for a question, not 64: {c[0]} right answers, {c['too much']} questions refused, but not the first rows of everything "
            f"({'; '.join(rows)})")


def visits(seed):
    """What a browser has kept is used the next time, unless it has gone bad. And in the last two visits the host sends no parts any more."""
    here, web, kept, fetched = online.Native(BIN, OLD), online.Web(SITE), work / f"kept{seed}", []
    q = online.Questions(here, "flights", seed)
    paths, more = [q.one() for _ in range(60)], [q.one() for _ in range(20)]
    for spoil, parts, ask, at_once in (("", True, paths, 1), ("", True, paths, 1), ("spoiled:", True, paths, 1), ("spoiled:", False, paths, 20), ("", False, paths + more, 1)):
        if at_once > 1:
            before = kept.read_bytes()
        web.tell(parts=True)
        reader = online.Reader(web.url(DATA["flights"]), visits=f"{spoil}{kept}", STORE=64)
        assert reader.get("/api/datasets")["status"] == 200
        web.tell(parts=parts)
        for i in range(0, len(ask), at_once):
            for path, got in zip(ask[i:], reader.view(ask[i:i + at_once])):
                assert online.same(here.get(path), got), (spoil, parts, path, got["status"], got["body"][:200])
        fetched.append(got["bytes"] / 1e6)
        assert got["store"]["wrong" if spoil else "right"] >= (0, 20, 20, 5, 0)[len(fetched) - 1], (len(fetched), got["store"])
        assert parts or got["kept"] < 1e5 + OLD.stat().st_size, got["kept"]  # the whole file, and no older pieces of it
        reader.close()
        if at_once > 1:
            kept.write_bytes(before)
    size = OLD.stat().st_size / 1e6
    assert fetched[1] < 0.2 and fetched[0] / 5 < fetched[2] and all(size < n < 1.2 * size for n in fetched[3:]), fetched  # one time all of it is enough
    # Another server may say that it has the same file, and have another one.
    web.tell(parts=True)
    other_web, alone = online.Web(SITE), []
    for server, kept_there in ((other_web, kept), (other_web, kept), (web, kept)):
        reader = online.Reader(server.url(DATA["flights"]), visits=str(kept_there), STORE=64)
        for path in paths:
            got = reader.get(path)
            assert online.same(here.get(path), got), (path, got["status"], got["body"][:200])
        alone.append(got["bytes"] / 1e6)
        reader.close()
    assert alone[0] > fetched[0] / 5 and max(alone[1:]) < 0.2, (fetched, alone)
    other_web.close()
    for p in (here, web):
        p.close()
    return (f"60 questions on a first visit fetch {fetched[0]:.1f} MB, on the next one {fetched[1]:.2f} MB, if all that was kept has gone bad {fetched[2]:.1f} MB, "
            f"and if the host sends only whole files by then {fetched[4]:.1f} MB, or {fetched[3]:.1f} MB with both; the same file on another server is fetched again ({alone[0]:.1f} MB)")


def again(seed):
    """What was read and checked for a question is at hand when it is asked again, whether the file lies on a server or on the disk."""
    here, web, total = online.Native(BIN, OLD), online.Web(SITE), collections.Counter()
    q = online.Questions(here, "flights", seed)
    paths = [q.one() for _ in range(80)]
    for where in (OLD, web.url(DATA["flights"])):
        reader = online.Reader(where)
        for path in paths:
            for turn in ("first", "again"):
                got = reader.get(path)
                assert online.same(here.get(path), got), (path, got["status"], got["body"][:200])
                said = re.search(r'reads;desc="(\d+)", hits;desc="(\d+)"', got["headers"].get("Server-Timing", "")) or [0, 0, 0]
                total.update({f"{turn} read": int(said[1]), f"{turn} hits": int(said[2])})
            assert total["again read"] == 0, (where, path, total)
        used, most, hits, misses = [int(re.search(rf"^gpstiles_cache_{k} (\d+)$", reader.get("/metrics")["body"], re.M)[1])
                                    for k in ("used_bytes", "capacity_bytes", "hits_total", "misses_total")]
        assert 0 < used <= most == 64 << 20 and hits > misses > 0, (used, most, hits, misses)
        reader.close()
    assert total["first read"] > 100 and total["again hits"] > 1000, total
    here.close()
    web.close()
    return f"80 questions about a file on the disk and on a server read {total['first read']} times, and not once when they are asked again"


def same_name(seed):
    """While its answers are on their way, a dataset is closed, and another one gets its name. With an odd seed the first one is damaged, and slow: a
    question waits for it to be opened again, and mustn't find the other one then."""
    rights, both, damaged = [online.Native(BIN, f) for f in (OLD, NEW)], ["site/" + DATA["flights"], "other/flights.gpt2"], seed % 2 == 1
    web, files = online.Web(work, "--rtt", 40, "--mbit", 50), [(OLD, work / "wrong0"), (NEW, work / "wrong1")]
    for f, wrong in files if damaged else ():  # a wrong byte in each kilobyte of its points and tiles
        data = bytearray(f.read_bytes())
        for at in range(600, struct.unpack_from("<Q", data, 312)[0], 1000):
            data[at] ^= 1
        wrong.write_bytes(data)
    q, reader, c, i, pause = online.Questions(rights[0], "flights", seed), online.Reader(web.url(both[0]), KEEP=0), collections.Counter(), 0, 150.0
    while i < 12 or min(c["closed"], c["answered"]) < 20 and i < 200:
        a, b, ms = i % 2, 1 - i % 2, round(pause * (i % 5))
        paths = [q.one() for _ in range(6)]
        if damaged:
            web.tell(files={"/" + both[k]: str(files[k][k == a]) for k in (a, b)}, late={"/" + both[a]: 300})
        *got, _, opened = reader.view([*paths, f"^{ms}-flights", f"^{ms + 10}+{web.url(both[b])}"])
        assert [d["id"] for d in opened["datasets"]] == ["flights"], opened
        for path, g in zip(paths, got):
            closed = g["status"] == 404 and "this dataset was closed" in g["body"]
            assert closed or online.same(rights[a].get(path), g) or damaged and g["status"] == 500 and "changed or damaged" in g["body"], (path, g["status"], g["body"][:200])
            c["closed" if closed else "answered"] += 1
            c["damaged"] += g["status"] == 500
        i, pause = i + 1, pause * (1.3 if c["answered"] < c["closed"] else 1 / 1.3)  # both happen often, however fast the computer is
    for p in (reader, web, *rights):
        p.close()
    assert min(c["closed"], c["answered"]) >= 20 and damaged == (c["damaged"] >= 10), c
    return (f"a {'damaged ' * damaged}dataset closed while it is asked, and another one opened under its name: {c['closed']} questions are told so, {c['answered']} "
            f"get {'an answer, none of them that of the other' if damaged else 'the right answer'}")


def nobody_waits(seed):
    """There is room for one question at a time, and most are given up before it is their turn."""
    here, web = online.Native(BIN, OLD), online.Web(SITE, "--rtt", 40, "--mbit", 20)
    q, reader, c = online.Questions(here, "flights", seed), online.Reader(web.url(DATA["flights"]), KEEP=0, MOST=0), collections.Counter()
    for _ in range(8):
        paths = [q.one() for _ in range(10)]
        for path, g in zip(paths, reader.view([f"~{60 * i}{p}" if i % 3 else p for i, p in enumerate(paths)])):
            c[g["status"]] += 1
            assert g["status"] == 499 or online.same(here.get(path), g), (path, g["status"], g["body"][:200])
    last = reader.get(q.one())
    assert last["open"] == 0 and last["status"] == 200 and c[499] >= 15 and c[200] >= 30, (last["open"], last["status"], c)
    for p in (reader, here, web):
        p.close()
    return f"room for one question only, and nobody waits for {c[499]} of 80 any more: the others are answered"


def silence(seed):
    """Requests that get no answer at all, while there is a lot of traffic; and requests that have to wait for a free connection.
    Each is given up after two seconds without a sign: a slow computer may stand still for half a second."""
    here, web = online.Native(BIN, OLD), online.Web(SITE, "--rtt", 40, "--mbit", 4)
    q, reader = online.Questions(here, "flights", seed), online.Reader(web.url(DATA["flights"]), SILENCE=2000)
    paths = [f"/tiles/flights/{z}/{x}/{y}.png?t0={{}}&t1={{}}".format(*q.window()) for z in (3, 5, 7, 9) for _ in range(6) for _, x, y in [q.tile(z)]]
    paths.insert(0, "/api/datasets/flights/count?bbox=-180,-85,180,85&t0={}&t1={}".format(*q.window()))
    assert reader.get("/api/datasets")["status"] == 200
    web.tell()
    web.tell(faults=1.0, kinds=["mute"])
    with concurrent.futures.ThreadPoolExecutor(1) as pool:
        view, log, start, resent = pool.submit(reader.view, [paths[0], *(f"^300{p}" for p in paths[1:])]), [], time.monotonic(), None
        while not log and not view.done():
            time.sleep(0.05)
            log = web.tell()["asked"]
        time.sleep(0.05)
        log += web.tell(faults=0.0)["asked"]
        lost = [a[:3] for a in log if a[3] == 0]
        while not view.done():
            time.sleep(0.02)
            new = web.tell()["asked"]
            resent = resent or (time.monotonic() - start if any(a[:3] in lost for a in new) else None)
            log += new
        got = view.result()
    log += web.tell()["asked"]
    assert all(online.same(here.get(p), g) for p, g in zip(paths, got)), [(g["status"], g["body"][:100]) for g in got]
    mute, sent = ([tuple(a[:3]) for a in log if (a[3] == 0) == silent] for silent in (True, False))
    assert len(mute) >= 1 and set(mute) <= set(sent) and len(set(sent)) == len(sent), (mute, sent)
    first, last = got[0]["ms"] / 1e3, max(g["ms"] for g in got) / 1e3
    assert resent < last / 2, (resent, first, last)
    reader.close()
    web.close()
    web = online.Web(SITE, "--rtt", 40, "--mbit", 4, "--connections", 1)
    reader = online.Reader(web.url(DATA["flights"]), SILENCE=2000, KEEP=0)
    web.tell()
    got = reader.view(paths)
    assert all(online.same(here.get(p), g) for p, g in zip(paths, got)), [(g["status"], g["body"][:100]) for g in got]
    places = [tuple(a[:3]) for a in web.tell()["asked"]]
    waited = max(g["ms"] for g in got) / 1e3
    assert len(set(places)) == len(places) >= 4 and waited > 4, (len(places), waited)
    for p in (reader, here, web):
        p.close()
    return (f"{len(mute)} requests without an answer are sent again after {resent:.1f} s, while others get theirs, and no others: the question that needs them takes {first:.1f} s, "
            f"all together {last:.1f} s; {len(places)} requests one after the other, for {waited:.1f} s, are all waited for")


def at_once(seed):
    """What happens at the same time, in orders that went wrong once."""
    here, web, reader = online.Native(BIN, OLD), online.Web(work / "many"), online.Reader(SILENCE=600)
    q = online.Questions(here, "flights", seed)
    timed = lambda path: path + ("&" if "?" in path else "?") + "t0={}&t1={}".format(*q.window())
    # A dataset gets no answer while others are opened, one after the other, for twelve seconds: it is asked for again all the same.
    web.tell(faults=1.0, kinds=["mute"])
    with concurrent.futures.ThreadPoolExecutor(1) as pool:
        view = pool.submit(reader.view, [f"^{300 * i}+{web.url(f'n{i}.gpt2')}" for i in range(41)])
        while not web.tell()["asked"]:
            time.sleep(0.01)
        time.sleep(0.05)
        web.tell(faults=0.0)
        got = view.result()
    assert not any(g["errors"] for g in got) and got[0]["ms"] < 12000, [(g["errors"], g["ms"]) for g in got]
    first = got[0]["ms"] / 1e3
    # Two open the same address: both hear what comes of it.
    got = reader.view([f"+{web.url(name)}" for name in ("none.gpt2", "none.gpt2", "n41.gpt2", "n41.gpt2")])
    assert [len(g["errors"]) for g in got] == [1, 1, 0, 0] and all([d["id"] for d in g["datasets"]].count("n41") == 1 for g in got[2:]), got
    # Somebody gives up a question that is older than a thousand others.
    web.tell(line=[400, 0])
    got = reader.view([f"~300{timed('/api/datasets/n1/count?bbox=-180,-85,180,85')}", *["/api/datasets/n2/tilejson.json"] * 1100])
    assert got[0]["status"] == 499 and all(g["status"] == 200 for g in got[1:]), (got[0]["status"], got[0]["ms"])
    reader.close()
    # Many questions about twelve datasets: a browser refuses thousands of requests at once.
    web.tell(line=[0, 0])
    reader, paths = online.Reader(*(web.url(f"n{i}.gpt2") for i in range(12)), KEEP=0, REQUESTS=5000, SILENCE=20000), [q.one() for _ in range(240)]
    assert reader.get("/api/datasets")["status"] == 200  # all are open
    web.tell(line=[50, 0], crowd=100)
    got = [renamed(g, i) for i, g in enumerate(reader.view([p.replace("/flights/", f"/n{i % 12}/") for i, p in enumerate(paths)]))]
    assert all(online.same(here.get(p), g) for p, g in zip(paths, got)), [g["body"][:100] for g in got if g["status"] != 200]
    said = web.tell()
    many, most = len(said["asked"]), said["most"]
    assert many > 300 and most == 100, (many, most)
    reader.close()
    web.close()
    # A server that sends no parts any more sends the whole file to one question. That one is given up, but another one waits for the file, too.
    web = online.Web(SITE, "--rtt", 20, "--mbit", 50)  # it takes more than two seconds
    reader = online.Reader(web.url(DATA["flights"]), SILENCE=20000)
    paths = [timed("/api/datasets/flights/count?bbox=-180,-85,180,85"), timed("/tiles/flights/3/4/3.png")]
    assert reader.get("/api/datasets")["status"] == 200
    web.tell(parts=False)
    with concurrent.futures.ThreadPoolExecutor(1) as pool:
        view = pool.submit(reader.view, [f"~1200{paths[0]}", f"^100{paths[1]}"])
        while not web.tell()["asked"]:
            time.sleep(0.01)
        time.sleep(0.5)  # until both questions know that the file comes as a whole
        web.tell()
        got = view.result()
    asked = web.tell()["asked"]
    assert got[0]["status"] == 499 and online.same(here.get(paths[1]), got[1]) and got[1]["ms"] > 1500 and not asked, (got[0]["status"], got[1]["status"], got[1]["ms"], asked)
    for p in (reader, here, web):
        p.close()
    return (f"an opening without an answer, while forty others come one after the other, is tried again: it takes {first:.1f} s; 240 questions about twelve datasets at once: "
            f"{many} requests, {most} of them at the same time; a file that comes as a whole stays of use for the others when the question that it was fetched for is given up")


def crowd(seed):
    here, web, fetched = online.Native(BIN, SITE / DATA["days"]), online.Web(SITE), []
    q = online.Questions(here, "days", seed)
    paths = [q.one() for _ in range(100)]
    rights = [here.get(p) for p in paths]
    for together in (1, 10):
        reader = online.Reader(web.url(DATA["days"]), KEEP=0)
        web.tell()
        got = [a for i in range(0, len(paths), together) for a in reader.view(paths[i:i + together])]
        assert all(map(online.same, rights, got)), [(p, g["status"], g["body"][:200]) for p, r, g in zip(paths, rights, got) if not online.same(r, g)]
        fetched.append(sum(y - x + 1 for _, x, y, _ in web.tell()["asked"]) / 1e6)
        reader.close()
    assert fetched[1] < 1.3 * fetched[0], fetched  # or they throw away what the others wait for
    here.close()
    web.close()
    # Questions about twelve datasets, all at once, and not all have room: the oldest goes on, the others wait.
    here, web = online.Native(BIN, OLD), online.Web(work / "many")
    q, memory = online.Questions(here, "flights", seed), []
    whole = [f"/tiles/flights/{z}/{x}/{y}.counts?t0={{}}&t1={{}}".format(*q.window()) for _ in range(7) for z in (1, 4, 7, 9, 11) for _, x, y in [q.tile(z)]]
    for most in (256, 4, 1):  # no limit; one that some questions fit into together; one that is too small for some of them alone
        reader = online.Reader(*(web.url(f"n{i}.gpt2") for i in range(12)), KEEP=0, MOST=most)
        got = reader.view([p.replace("/flights/", f"/n{i % 12}/") for i, p in enumerate(whole)])
        assert all(online.same(here.get(p), g) for p, g in zip(whole, got)), [(p, g["status"], g["body"][:200]) for p, g in zip(whole, got) if g["status"] != 200][:3]
        memory.append(max(g["most"] for g in got) / 1e6)
        reader.close()
    for p in (here, web):
        p.close()
    assert memory[2] < memory[0] / 2.2 and memory[1] < 7.5 < 0.8 * memory[0], memory  # the oldest question may go beyond it
    return (f"100 questions to a reader that keeps nothing: {fetched[0]:.0f} MB one after the other, {fetched[1]:.0f} MB ten at once; "
            f"{len(whole)} about twelve datasets at once: {memory[0]:.1f} MB in memory, {memory[1]:.1f} MB if it may have 4, {memory[2]:.1f} MB if it may have 1")


def bare(seed):
    with open(work / "bare/large.gpt2", "wb") as f:
        f.write(OLD.read_bytes())
        f.truncate(70_000_000)
    web, reader, refusals = online.Web(work / "bare"), online.Reader(), {}
    web.tell(missing=403)  # as hosts do that don't tell which files they have
    c = answers(web, "flights.gpt2", "flights", [OLD], 100, seed)
    said = reader.open(web.url("100%.gpt2#tiles"))
    assert [d["id"] for d in said["datasets"]] == ["100"] and not said["errors"], said
    reader.close_dataset("100")
    web.tell(parts=False)
    c += answers(web, "flights.gpt2", "flights", [OLD], 100, seed + 1)
    assert c[0] == 200, c
    sent = [path for path, _, _, status in web.tell()["asked"] if status == 200]
    assert sent == ["/flights.gpt2"], sent  # once is enough
    with_index = online.Web(SITE)
    with_index.tell(parts=False)
    c += answers(with_index, DATA["days"], "days", [SITE / DATA["days"]], 60, seed + 3, WHOLE=200)
    assert c[0] == 260, c
    # The same, if each file may be sent as a whole, but not all of them together: it is said after three tries, and none of them loads much.
    sizes = [f.stat().st_size for f in (SITE / DATA["days"]).parent.glob("*.gpt2")]
    mb = (max(sizes) >> 20) + 1
    assert sum(sizes) > mb << 20, sizes
    few = online.Reader(with_index.url(DATA["days"]), WHOLE=mb)
    with_index.tell()
    said = few.get("/tiles/days/2/3/1.png")
    tries = [path for path, *_ in with_index.tell()["asked"] if path.endswith(".gpt2")]
    assert said["status"] == 502 and "can't send parts" in said["body"] and len(tries) == 3 and said["bytes"] < 2 << 20, (said, tries)
    refusals["whole files only, too large together"] = said["body"].strip().split(": ", 1)[1]
    few.close()
    # The data and their sidecar come side by side, and nobody knows yet how large the other one is.
    both = OLD.stat().st_size + pathlib.Path(f"{OLD}.gpri").stat().st_size
    for room, right in ((both + 1000, True), (both - 1000, False)):
        few = online.Reader(WHOLE=room / (1 << 20))
        said = few.open(with_index.url(DATA["flights"]))
        assert right != bool(said["errors"]) and (right or "can't send parts" in said["errors"][0]), (room, said)
        few.close()
    with_index.close()
    for what, name in (("whole files only", "large.gpt2"), ("a file that isn't there, or that it doesn't show", "none.gpt2")):
        said = reader.open(web.url(name))
        assert said["datasets"] == [] and len(said["errors"]) == 1 and said["ms"] < 2000, (what, said)
        refusals[what] = said["errors"][0].split(": ", 1)[1]
    web.tell(parts=True, shy=True, faults=0.1, seed=seed)
    c += answers(web, "flights.gpt2", "flights", [OLD], 100, seed + 2)
    assert c[0] >= 359, c
    # Each answer is shorter than what was asked for, and nobody says how long the file is.
    web.tell(faults=1.0, kinds=["less"])
    c += answers(web, "flights.gpt2", "flights", [OLD], 20, seed + 4)
    assert c[0] >= 379, c
    reader.close()
    web.close()
    # No answer comes to its end, and nobody says that there is more: of a .gpsm, too, what came is a beginning.
    web = online.Web(work)
    web.tell(shy=True, faults=1.0, kinds=["cut"], seed=seed)
    c += answers(web, "days.gpsm", "days", [work / "days.gpsm"], 5, seed + 5)
    assert c[0] >= 384, c
    web.close()

    def often(seed):
        web, reader = online.Web(work / "bare"), online.Reader()
        web.tell(shy=True, faults=0.3, seed=seed)
        opened = 0
        for _ in range(12):
            opened += not reader.open(web.url("flights.gpt2"))["errors"]
            reader.close_dataset("flights")
        reader.close()
        web.close()
        return opened

    with concurrent.futures.ThreadPoolExecutor(5) as pool:
        opened = sum(pool.map(often, range(seed, seed + 5)))
    assert opened >= 57, opened
    return (f"without a sidecar, from a server that sends only whole files, and from one that breaks and doesn't tell sizes with parts: {c[0]} of 385 answers "
            f"are the same, the others errors; opened {opened} times of 60 while 3 of 10 answers are wrong ones. What can't be opened is refused within 2 seconds: {json.dumps(refusals)}")


def alone(kind):
    """A server that breaks in one way, but always."""
    web, reader, here = online.Web(SITE), online.Reader(SILENCE=300), online.Native(BIN, OLD)
    web.tell(faults=1.0, seed=3, kinds=[kind])
    said = reader.open(web.url(DATA["flights"]))
    path = "/tiles/flights/2/1/1.png"
    works = not said["errors"] and online.same(here.get(path), reader.get(path))
    assert said["ms"] < 15000 and (works or said["errors"]), (kind, said)
    for p in (reader, web, here):
        p.close()
    return kind, "" if works else said["errors"][0].split('": ')[-1]


def always(_):
    with concurrent.futures.ThreadPoolExecutor(len(range_server.FAULTS)) as pool:
        said = dict(pool.map(alone, range_server.FAULTS))
    works = [k for k, why in said.items() if not why]
    assert set(works) == {"cut", "less", "whole", "moved"}, said
    reasons = {"503": "answered 503", "412": "changed on the server", "closed": "can't be reached", "empty": "sent nothing", "silent": "only crumbs", "drip": "only crumbs",
               "mute": "doesn't answer", "more": "sent more than", "elsewhere": "sent another part than", "wrong byte": "changed or damaged on the server", "login page": "isn't a .gpt2 file"}
    assert all(reason in said[k] for k, reason in reasons.items()), said
    return f"a server that breaks in the same way every time: with {', '.join(works)} the map works, the others are named: {json.dumps({k: why for k, why in said.items() if why})}"


jobs = [(name, 450 + k, 250, k % 2 == 1) for k in range(4) for name in DATA]
total, faults = collections.Counter(), collections.Counter()
with concurrent.futures.ThreadPoolExecutor(16) as pool:
    changes = [pool.submit(f, seed) for f, seed in ((replaced, 7), (replaced_in_part, 8), (replaced_files, 14), (damaged, 9), (damaged, 10), (little, 12), (crowd, 13), (visits, 15), (at_once, 19),
                                                    (same_name, 16), (same_name, 17), (nobody_waits, 17), (silence, 18), (again, 19), (always, 0), (bare, 11))]
    for c, f in pool.map(ask, jobs):
        total += c
        faults.update(f)
    changes = [c.result() for c in changes]
asked = sum(n for _, _, n, _ in jobs)
errors = {k[6:]: n for k, n in total.items() if k.startswith("said: ")}
assert total["same"] == asked and sum(errors.values()) <= 4, total
assert total["with points"] > asked * 0.4 and total["refused by both"] < asked * 0.05 and len(faults) == 19 and min(faults.values()) >= 20, (total, faults)
assert min(total[f"{what} pieces in the store"] for what in ("right", "wrong", "gone", "unreadable", "silent", "full")) >= 15, total
assert total["put again pieces in the store"] == total["full pieces in the store"], total
ok(f"{asked:,} random questions, {total['with points']:,} of them about places with points: {total['same']:,} answers are the same as from gpstiles' own server, "
   f"{f'{sum(errors.values())} of them on a second try, after ' + json.dumps(errors) if errors else 'each on the first try'}; meanwhile the web server broke {sum(faults.values()):,} times, in {len(faults)} ways, and the browser's store lost "
   f"{total['gone pieces in the store']:,} pieces, spoiled {total['wrong pieces in the store']:,}, couldn't read {total['unreadable pieces in the store']:,}, "
   f"didn't answer for {total['silent pieces in the store']:,} and had no room for {total['full pieces in the store']:,}, while {total['right pieces in the store']:,} were right")
ok("never a wrong answer. " + "; ".join(changes[:-2]))
ok(changes[-2])
ok(changes[-1])


# ---- Speed ----
def tiles_of(name, lon, lat, z, times="", width=1440, height=900):
    """What the page asks for when it shows a place: its tiles, the count and the hotspots of the view, and the timeline."""
    world, size, across = 2.0 ** 32, 2.0 ** (24 - z), 256 * 2 ** z
    lat_of = lambda y: math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * y / world))))
    cx, cy = int((lon + 180) / 360 * across), int((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * across)
    x0, y0 = max(0, cx - width // 2), max(0, cy - height // 2)
    x1, y1 = min(across, x0 + width), min(across, y0 + height)
    box = ",".join(f"{v:.9f}" for v in ((x0 * size + .5) / world * 360 - 180, lat_of(y1 * size - .5), (x1 * size - .5) / world * 360 - 180, lat_of(y0 * size + .5)))
    tiles = [f"/tiles/{name}/{z}/{x}/{y}.png{'?' + times if times else ''}" for x in range(x0 // 256, (x1 - 1) // 256 + 1) for y in range(y0 // 256, (y1 - 1) // 256 + 1)]
    api, also = f"/api/datasets/{name}", f"&{times}" if times else ""
    return tiles + [f"{api}/count?bbox={box}{also}", f"{api}/hotspots?k=5&bbox={box}{also}",
                    f"{api}/histogram?bins=128&bbox=-179.999999958,-85.051128776,179.999999958,85.051128776"]


def speed(folder, path, places, limit):
    name = pathlib.Path(path).stem
    here, web = online.Native(BIN, folder / path), online.Web(folder, "--rtt", RTT, "--mbit", MBIT)
    reader = online.Reader()

    def cold(paths):
        """-> milliseconds, MB and requests for these questions at once, by a page that has just opened the data"""
        reader.close_dataset(name)
        assert not reader.open(web.url(path))["errors"]
        opened = web.tell()["asked"]
        assert sorted(a[0] for a in opened) == [f"/{path}", f"/{path}.gpri"], opened  # its start, and that of the sidecar: no more
        t = time.perf_counter()
        got = reader.view(paths)
        ms = (time.perf_counter() - t) * 1e3
        for p, g in zip(paths, got):
            if not online.same(here.get(p), g):
                raise SystemExit(f"FAIL {p}: {g['status']} {g['body'][:200]}")
        asked, mb = web.tell()["asked"], lambda a: sum(y - x + 1 for _, x, y, _ in a) / 1e6
        return ms, mb(asked), len(asked), mb(opened), len(opened)

    ms, mb, gets, opened_mb, opened_gets = cold([p for p in tiles_of(name, *places["the first view"]) if p.startswith("/tiles/")])
    assert mb + opened_mb <= 1.049, (mb, opened_mb)
    print(f"      {name}: opened with {opened_gets} requests ({opened_mb:.2f} MB); the first view's tiles: {ms:.0f} ms, {mb:.2f} MB in {gets} requests")
    info = here.json("/api/datasets")["datasets"][0]["time"]
    middle = (info["min"] + info["max"]) // 2 // 86400 * 86400
    for what, place in places.items():
        for when, times in (("all time", ""), limit["window"](middle)):
            ms, mb, gets, *_ = cold(tiles_of(name, *place, times))
            print(f"      {name}, {what}, {when}: the whole page in {ms:.0f} ms, {mb:.2f} MB in {gets} requests")
    # An export looks at no more points than it has to, and reads their times only as far as the window needs them.
    west, south, east, north = here.json(f"/api/datasets/{name}/hotspots?bbox={online.WORLD}&k=1")["hotspots"][0]["bbox"]
    for what, box, tail, most in (("1,000 rows of 10 minutes in the busiest place", f"{west},{south},{east},{north}", f"limit=1000&t0={middle}&t1={middle + 599}", 2),
                                  ("the first 20 rows", online.WORLD, "limit=20", 12))[: 2 if name == "days" else 1]:
        ms, mb, gets, *_ = cold([f"/api/datasets/{name}/export.csv?bbox={box}&include_time=1&{tail}"])
        print(f"      {name}, export, {what}, with their times: {ms:.0f} ms, {mb:.2f} MB in {gets} requests")
        assert name != "days" or mb < most, f"{what}: {mb:.2f} MB"
    q, spent = online.Questions(here, name, 5), []
    for _ in range(100):
        lon, lat = q.rng.choice(q.places)
        w = 10 ** q.rng.uniform(-1.7, 0)
        spent.append(cold([f"/api/datasets/{name}/count?bbox={lon - w / 2:.6f},{lat - w * 0.38:.6f},{lon + w / 2:.6f},{lat + w * 0.38:.6f}&t0={{}}&t1={{}}".format(*q.window(limit["longest"]))]))
    ms = sorted(s[0] for s in spent)
    for p in (reader, here, web):
        p.close()
    assert ms[94] <= 1000, f"{name}: the 95th of 100 counts took {ms[94]:.0f} ms"
    return (f"{name}: 100 counts of a place in a window of time, each by a page that has just opened the data: median {statistics.median(ms):.0f} ms, "
            f"95% within {ms[94]:.0f} ms; {statistics.median(s[1] for s in spent):.2f} MB each (median)")


taxi = {"the first view": (116.4, 39.9, 2), "Beijing": (116.4, 39.9, 10), "its center": (116.4, 39.9, 13)}
print(f"      over a line of {RTT} ms and {MBIT} Mbit/s:")
ok(speed(SITE, DATA["days"], taxi, {"longest": 3 * 86400, "window": lambda t: ("1 day", f"t0={t}&t1={t + 86399}")}))
if more:
    ships = {"the first view": (-95, 35, 2), "the United States": (-95, 38, 4), "New York": (-74.05, 40.65, 8), "its harbor": (-74.05, 40.65, 11)}
    ok(speed(pathlib.Path(more).parent, pathlib.Path(more).name, ships, {"longest": 30 * 86400, "window": lambda t: ("7 days", f"t0={t}&t1={t + 7 * 86400 - 1}")}))


# ---- Chrome ----
if not browser.available():
    print(f"  SKIPPED (Chrome): there is no {browser.CHROME}")
    raise SystemExit(0)
IN = "document.getElementById('map-frame').contentWindow"
READY = f"""(() => {{ const f = document.getElementById("map-frame");
  if (!f || !f.src || !f.contentDocument || new URL(f.src).search !== f.contentWindow.location.search) return false; // no map, or still the one before
  const all = [...f.contentDocument.querySelectorAll("#map .heat-tile")];
  return all.length > 8 && all.every((t) => t.look) && all.length; }})()"""
web = online.Web(work, "--rtt", RTT, "--mbit", MBIT)


def data_of(asked):
    parts = [a for a in asked if ".gp" in a[0]]
    return sum(y - x + 1 for _, x, y, s in parts if s == 206) / 1e6, len(parts)


def changed(folder, *changes):
    """In a copy of the page: (a script, what it says, what it says here)."""
    for name, usual, here in changes:
        text = (folder / name).read_text()
        assert text.count(usual) == 1, name
        (folder / name).unlink()  # it may be a link
        (folder / name).write_text(text.replace(usual, here))


def problems(b):
    # 499: a page that goes tells its worker that nobody waits any more, and is sometimes still there for the answer
    return [e for e in b.log if "openstreetmap" not in e.get("url", "") and "a status of 499" not in e.get("text", "")] + b.errors


with browser.Browser(1440, 900) as b:
    visits = []
    for _ in range(2):
        web.tell()
        t = time.monotonic()
        b.call("Page.navigate", url=web.url("site/index.html"))
        tiles = b.wait(READY, 30)
        visits.append((1e3 * (time.monotonic() - t), *data_of(web.tell()["asked"])))
        b.wait(f"/[1-9]/.test({IN}.document.getElementById('in-view').textContent) && document.getElementById('traffic').textContent !== ''", 20)
        time.sleep(1)
        rest = data_of(web.tell()["asked"])
        visits[-1] += rest
    assert not problems(b), problems(b)
    (ms1, mb1, n1, *_), (ms2, mb2, n2, *_) = visits
    assert mb1 > 0.2 and mb2 <= mb1 / 4 and ms2 < ms1, visits
    # What the service worker hands to the page still says of which version it is: tiles and counts, also of a time.
    told = b.js(f"""(async () => {{ const w = {IN}, ds = (await (await w.fetch("/api/datasets")).json()).datasets[0], out = [];
        const tile = `/tiles/${{ds.id}}/${{w.document.querySelector("#map .heat-tile").dataset.tile}}`, time = `t0=${{ds.time.min}}&t1=${{ds.time.max}}`;
        const box = `/api/datasets/${{ds.id}}`, at = `bbox=${{ds.bounds.join()}}&${{time}}`;
        for (const path of [`${{tile}}.counts?v=${{ds.v}}`, `${{tile}}.counts?${{time}}&v=${{ds.v}}`, `${{tile}}.png?v=${{ds.v}}`, `${{box}}/count?${{at}}`, `${{box}}/histogram?bbox=${{ds.bounds.join()}}&bins=64`, `${{box}}/hotspots?${{at}}`]) {{
            const r = await w.fetch(path);
            out.push([path.replace(/^.*[/.]|[?].*$/g, ""), r.status, r.headers.get("X-Snapshot") === ds.v && ds.v.length === 32]);
        }}
        return out; }})()""")
    assert len(told) == 6 and all(answer[1:] == [200, True] for answer in told), told
    ok(f"Chrome, first visit: all tiles are there after {ms1:.0f} ms, with {mb1:.2f} MB of data in {n1} requests; second visit: {ms2:.0f} ms, {mb2:.2f} MB")

    # The pages say which scripts may run, as gpstiles' own server does in a header.
    for window in ("window", IN):
        assert b.js(f"(() => {{ const s = {window}.document.createElement('script'); s.textContent = 'window.foreign = 1';"
                    f" {window}.document.body.append(s); return {window}.foreign || 0; }})()") == 0
    assert ["Content Security Policy" in e["text"] for e in problems(b)] == [True] * 2, problems(b)
    b.log.clear()

    # Somebody moves on before the answer is there.
    one = "/api/datasets/flights/count?bbox=-170.123456,-60.123456,170.654321,70.654321&t0={}&t1={}"
    t = native["flights"].json("/api/datasets")["datasets"][0]["time"]
    third = (t["max"] - t["min"]) // 3
    one = one.format(t["min"] + third + 17, t["max"] - third - 29)
    web.tell(line=[RTT, 2])  # slow enough to be in the middle of it
    b.js(f"(() => {{ const w = {IN}; w.ctl = new w.AbortController(); w.got = ''; w.fetch('{one}', {{ signal: w.ctl.signal }})"
         ".then((r) => r.text()).then((t) => { w.got = t; }, (e) => { w.got = e.name; }); })()")
    begun, t0 = 0, time.monotonic()
    while not begun and time.monotonic() - t0 < 10:
        time.sleep(0.02)
        begun = data_of(web.tell()["asked"])[1]
    b.js(IN + ".ctl.abort()")
    time.sleep(0.6)
    web.tell()
    time.sleep(1.5)
    later = data_of(web.tell()["asked"])[1]
    assert begun > 0 and later == 0 and b.js(IN + ".got") == "AbortError", (begun, later, b.js(IN + ".got"))
    web.tell(line=[RTT, MBIT])
    want = native["flights"].json("/api/datasets/flights/count?bbox=-10,40,10,55")
    got = json.loads(b.js(f"{IN}.fetch('/api/datasets/flights/count?bbox=-10,40,10,55').then((r) => r.text())"))
    assert got["count"] == want["count"] > 0, (got, want)
    ok(f"a question that nobody waits for any more: {begun} requests before, none after; the next one is answered")

with browser.Browser(1200, 800) as b:
    shutil.copytree(root / "wasm/dist", work / "empty")
    said = {}
    for what, name in (("no such file", "nothing.gpt2"), ("not our data", "flights.pts")):
        b.call("Page.navigate", url=web.url("empty/index.html?url=") + web.url(name))
        b.wait("document.getElementById('status').classList.contains('err')", 20)
        said[what] = b.js("document.getElementById('status').textContent")
        assert name in said[what] and name in b.js("location.search"), said
    b.log.clear()  # Chrome itself reports the 404
    b.call("Page.navigate", url="about:blank")
    b.call("Page.navigate", url=web.url("empty/index.html"))
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    b.js("document.getElementById('url').value = %s; document.getElementById('url-form').requestSubmit(); 1" % json.dumps(web.url("site/" + DATA["days"])))
    b.wait(READY, 30)
    assert "url=" in b.js("location.search") and not problems(b), (b.js("location.href"), problems(b))
    # A second tab with other data: each keeps its own.
    first = b.session
    west, south, east, north = native["flights"].json(f"/api/datasets/flights/hotspots?bbox={online.WORLD}&k=1")["hotspots"][0]["bbox"]
    busiest = f"#flights/6/{(south + north) / 2:.4f}/{(west + east) / 2:.4f}"
    target = b.call("Target.createTarget", session=False, url=web.url("empty/index.html?url=") + web.url("site/" + DATA["flights"]) + busiest)["targetId"]
    b.session = b.call("Target.attachToTarget", session=False, targetId=target, flatten=True)["sessionId"]
    b.wait(READY, 30)
    names = f"{IN}.fetch('/api/datasets').then((r) => r.json()).then((d) => d.datasets.map((x) => x.id).join())"
    second_has = b.js(names)
    # Somebody draws a box there and clicks "Export CSV". The page lies in a folder, and the other tab has other data.
    b.save_downloads_in(work / "downloads")
    b.js(f"{IN}.document.getElementById('box-tool').click()")
    middle = b.js("(() => { const r = document.getElementById('map-frame').getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()")
    b.drag([v - 40 for v in middle], [v + 30 for v in middle])
    b.wait(f"!{IN}.document.getElementById('export').hidden", 20)
    link = b.js(f"{IN}.document.getElementById('export').getAttribute('href')")
    b.js(f"{IN}.document.getElementById('export').click()")
    saved = b.wait_for_download(work / "downloads/flights-export.csv", 20)
    assert online.same_rows(native["flights"].get(link)[2], saved) and len(saved) > 1000, link
    assert b.js(f"{IN}.document.getElementById('box-copy').hidden") and b.js(READY), "the map is gone"
    b.session = first
    assert (b.js(names), second_has) == ("days", "flights"), (b.js(names), second_has)
    ok(f"wrong addresses are named on the page ({json.dumps(said)}); an address typed in opens the data; two tabs with different data don't disturb each other; "
       f"a click on the export of a box saves the {len(saved.splitlines()) - 1:,} rows that gpstiles' own server gives")

far = online.Web(work, "--rtt", RTT, "--mbit", MBIT)  # another port: for a browser, another server
with browser.Browser(1200, 800) as b:
    web.tell(login=True)
    b.call("Page.navigate", url=web.url("site/index.html"))
    b.wait(READY, 30)
    asked = web.tell(login=False)["asked"]
    assert data_of(asked)[1] > 0 and all(s != 401 for *_, s in asked) and not problems(b), (asked, problems(b))
    # The page is here, the data are there. The page can't see all that the other server says.
    seen = []
    for name in (DATA["days"], "../bare/flights.gpt2"):
        far.tell()
        b.call("Page.navigate", url="about:blank")
        b.call("Page.navigate", url=web.url("empty/index.html?url=") + far.url("site/" + name).replace("site/../", ""))
        b.wait(READY, 30)
        seen.append(data_of(far.tell()["asked"]))
        assert seen[-1][1] > 0 and not problems(b), (seen, problems(b))
    far.tell(others=False)
    b.call("Page.navigate", url="about:blank")
    b.call("Page.navigate", url=web.url("empty/index.html?url=") + far.url("site/" + DATA["flights"]))
    b.wait("document.getElementById('status').classList.contains('err')", 20)
    said = b.js("document.getElementById('status').textContent")
    assert "CORS" in said, said
    ok(f"a map behind a login works; so do data on another server, with a sidecar ({seen[0][0]:.2f} MB for a view) and without ({seen[1][0]:.2f} MB); "
       f"if that server doesn't allow it, the page says: {json.dumps(said)}")
    # An answer may take long, as long as the reader still reads. The page of this folder waits 1.2 seconds for a sign of that, not 30.
    changed(shutil.copytree(root / "wasm/dist", work / "slow"), ("sw.js", "}, 30000);", "}, 1200);"), ("worker.js", "busy: true }), 5000)", "busy: true }), 400)"))
    b.log.clear()  # Chrome's own words about CORS
    b.call("Page.navigate", url=web.url("slow/index.html"))
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    web.tell(line=[RTT, 1.5])
    t = time.monotonic()
    b.js("document.getElementById('url').value = %s; document.getElementById('url-form').requestSubmit(); 1" % json.dumps(web.url("newer.gpt2")))
    b.wait(READY, 60)
    took = time.monotonic() - t
    mb, _ = data_of(web.tell(line=[RTT, MBIT])["asked"])
    assert took > 3 and not problems(b), (took, mb, problems(b))
    ok(f"a line of 1.5 Mbit/s: the first view's {mb:.2f} MB take {took:.1f} s, longer than the page waits for a silent reader")
far.close()

# Names that something else has already.
other_native = online.Native(BIN, work / "newer.gpt2")
view = "/api/datasets/{}/count?bbox=-10,40,10,55"
right = {"old": native["flights"].json(view.format("flights"))["count"], "newer": other_native.json(view.format("newer"))["count"]}
assert right["old"] != right["newer"]
(work / "tiles/a/b/c").mkdir(parents=True)
shutil.copyfile(SITE / DATA["flights"], work / "tiles/a/b/c/flights.gpt2")
(work / "api/datasets").mkdir(parents=True)
(work / "api/datasets/mine").write_text("the site's own answer")
(work / "empty/own.html").write_text("<!doctype html><title>another page</title>")
with browser.Browser(1200, 800) as b:
    count = lambda name: json.loads(b.js(f"{IN}.fetch('{view.format(name)}').then((r) => r.text())"))["count"]
    b.call("Page.navigate", url=web.url("empty/index.html"))
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    # The browser keeps a file with the same name as the one on the server, and other data.
    b.js(f"fetch('{web.url('newer.gpt2')}').then((r) => r.blob()).then((d) => window.__gpstilesWasm.openFiles([new File([d], 'flights.gpt2')], true)).then(() => 1)")
    b.wait(READY, 30)
    assert count("flights") == right["newer"]
    b.call("Page.navigate", url="about:blank")
    b.call("Page.navigate", url=web.url("empty/index.html?url=/tiles/a/b/c/flights.gpt2"))
    b.wait(READY, 30)
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    both = b.js(names)
    assert both == "flights,flights-2" and (count("flights"), count("flights-2")) == (right["old"], right["newer"]), (both, count("flights"), right)
    # The page that shows the map stays open, and another page of the same folder asks its own server.
    first = b.session
    target = b.call("Target.createTarget", session=False, url=web.url("empty/own.html?tab=users"))["targetId"]
    b.session = b.call("Target.attachToTarget", session=False, targetId=target, flatten=True)["sessionId"]
    b.wait("document.title === 'another page' && navigator.serviceWorker.controller !== null", 20)
    assert b.js("fetch('/api/datasets/mine').then((r) => r.text())") == "the site's own answer"
    b.session = first
    # Closed, it is gone from the browser; the other one with this name isn't.
    b.js("window.__gpstilesWasm.removeDataset('flights-2').then(() => 1)")
    assert b.js("navigator.storage.getDirectory().then((d) => d.getDirectoryHandle('gpstiles-opfs')).then(async (d) => { const n = []; for await (const k of d.keys()) n.push(k); return n.sort().join(); })") == "_datasets.json"
    b.wait(READY, 30)
    assert b.js(names) == "flights" and count("flights") == right["old"] and not problems(b), problems(b)
    # A file that is being copied into the browser, for two seconds, has its name already when another one of that name comes.
    open_it = "const fh = await dir.getFileHandle(opfsName, { create: true });"
    changed(shutil.copytree(root / "wasm/dist", work / "unhurried"), ("worker.js", open_it, "await new Promise((go) => setTimeout(go, 2000)); " + open_it))
    b.call("Page.navigate", url=web.url("unhurried/index.html"))
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    b.js(f"fetch('{web.url('newer.gpt2')}').then((r) => r.blob()).then((d) => {{ const w = window.__gpstilesWasm, a = w.openFiles([new File([d], 'newer.gpt2')], true);"
         f" return new Promise((go) => setTimeout(go, 700)).then(() => Promise.all([a, w.openUrls(['{web.url('newer.gpt2')}'])])); }}).then(() => 1)")
    b.wait(READY, 30)
    assert sorted(b.js(names).split(",")) == ["newer", "newer-2"] and count("newer") == count("newer-2") == right["newer"], b.js(names)
    for name in ("newer", "newer-2"):
        b.js(f"window.__gpstilesWasm.removeDataset('{name}').then(() => 1)")
    for folder in ("tiles/a/b", "api/datasets"):  # the reader's own paths begin like that
        shutil.copytree(SITE, work / folder, dirs_exist_ok=True, copy_function=os.link)
        b.call("Page.navigate", url=web.url(f"{folder}/index.html"))
        b.wait(READY, 30)
        assert b.js(names) == "flights,days" and count("flights") == right["old"] and not problems(b), (folder, problems(b))
    # The data are open before the service worker is there.
    changed(shutil.copytree(SITE, work / "tardy", copy_function=os.link),
            ("sw.js", "ev.waitUntil(self.skipWaiting());", "ev.waitUntil(new Promise((go) => setTimeout(go, 1500)).then(() => self.skipWaiting()));"))
    b.call("Page.navigate", url=web.url("tardy/index.html"))
    chips = "[...document.querySelectorAll('.chip > span')].map((c) => c.textContent).join()"
    b.wait(f"{chips} === 'flights,days'", 20)
    assert not b.js("Boolean(window.__gpstilesWasm)")
    b.wait("window.__gpstilesWasm && window.__gpstilesWasm.ready", 20)
    b.wait(READY, 20)
    assert b.js(chips) == b.js(names) == "flights,days" and not problems(b), (b.js(chips), problems(b))
    ok("a file that the browser keeps, one on the server with the same name in a folder called tiles, another page of the site with an /api/ of its own, sites in the "
       "folders tiles/a/b and api/datasets, a file that is still being copied and one with its name, a service worker that comes after the data: each gets its own data")

# What takes its time, and what fails.
west, south, east, north = other_native.json(f"/api/datasets/newer/hotspots?bbox={online.WORLD}&k=1")["hotspots"][0]["bbox"]
other_native.close()
linked = f"#newer/5/{(south + north) / 2:.4f}/{(west + east) / 2:.4f}"
late = online.Web(work, "--rtt", 3800)  # with its sidecar a file opens in one trip, and the page waits 3 s before it shows what is there
with browser.Browser(1200, 800) as b:
    says = "document.getElementById('bar-status').textContent"
    click = lambda selector: b.call("Runtime.evaluate", expression=f"{IN}.document.querySelector('{selector}').click()", userGesture=True)
    t = time.monotonic()
    web.tell()
    query = f"?url={late.url('newer.gpt2')}&url={web.url('newer.gpt2')}"  # two files with one name: the first of them gets it, whenever it comes
    b.call("Page.navigate", url=web.url("site/index.html") + query + linked)
    b.wait(f"{says}.startsWith('Still opening')", 20)
    b.wait(READY, 20)
    soon, before = time.monotonic() - t, (b.js(chips), b.js(names), b.js(f"{IN}.location.hash").split("/")[0], b.js(says))
    b.js("window.mapLoads = 0; new MutationObserver((all) => { window.mapLoads += all.length; }).observe(document.getElementById('map-frame'), "
         "{ attributes: true, attributeFilter: ['src'] }); 1")
    b.wait(f"{chips} === 'flights,days,newer-2,newer' && {IN}.location.hash.startsWith('#newer/5/')", 40)
    b.wait(READY, 40)
    then = time.monotonic() - t
    assert before == ("flights,days,newer-2", "flights,days,newer-2", "#flights", 'Still opening "newer.gpt2"…'), before
    assert soon < then - 1 and b.js("location.hash").startswith("#newer/5/") and b.js(says) == "" and not problems(b), (soon, then, b.js("location.href"), problems(b))
    assert b.js("location.search") == query and sum(a[0] == "/site/map.html" for a in web.tell()["asked"]) == 2, b.js("location.href")
    assert b.js("window.mapLoads") == 1, b.js("window.mapLoads")  # both messages about the late one ask for a new map, but it is loaded once
    # The times of the points in a box aren't here yet, and the server that has them breaks.
    late.tell(line=[20, 0])
    click("#box-tool")
    middle = b.js("(() => { const r = document.getElementById('map-frame').getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()")
    b.drag([v - 90 for v in middle], [v + 90 for v in middle])
    b.wait(f"!{IN}.document.getElementById('export').hidden", 20)
    b.wait(f"{IN}.document.getElementById('time-scope').textContent === 'BOX + ALL'", 20)  # its histogram is there
    late.tell(faults=1.0, kinds=["503"])
    click("#export-time")
    b.wait(f"{IN}.document.getElementById('export').getAttribute('href').endsWith('&include_time=1')")
    click("#export")
    b.wait(f"{says}.includes('the server answered 503')", 30)
    failed = b.js(says)
    late.tell(faults=0.0)
    assert b.js(READY) and b.js(chips) == "flights,days,newer-2,newer", "the map is gone"
    assert ["export.csv" in e["url"] for e in problems(b)] == [True], problems(b)  # Chrome itself reports the 503
    b.log.clear()
    click('a[href="metrics"]')
    for _ in range(100):
        opened = [t["targetId"] for t in b.call("Target.getTargets", session=False)["targetInfos"] if "gpstiles-answer" in t["url"]]
        if opened:
            break
        time.sleep(0.1)
    assert len(opened) == 1 and not problems(b), (opened, problems(b))
    b.session = b.call("Target.attachToTarget", session=False, targetId=opened[0], flatten=True)["sessionId"]
    b.wait("document.body.textContent.includes('gpstiles_')", 10)
    ok(f"a page whose own data are there and whose address names others on a slow server shows its own after {soon:.1f} s and the others after {then:.1f} s; an export that "
       f"fails leaves the map as it is, and the page says: {json.dumps(failed)}; the link to the metrics opens them")
# The site's own list of data doesn't come: the page says so, also in Safari, which calls that an AbortError.
with browser.Browser(600, 400) as b:
    b.call("Page.addScriptToEvaluateOnNewDocument", source="""{ const real = window.fetch;
        window.fetch = (path, options) => !String(path).endsWith("site.json") ? real(path, options)
            : new Promise((done, failed) => options.signal.addEventListener("abort", () => failed(new DOMException("Fetch is aborted", "AbortError"))));
        AbortSignal.timeout = () => { const stop = new AbortController(); setTimeout(() => stop.abort(), 500); return stop.signal; }; }""")
    b.call("Page.navigate", url=web.url("site/index.html"))
    b.wait("document.getElementById('bar-status').textContent === \"This page's list of data (site.json) doesn't come: load the page again\"", 20)
    ok("a page whose list of data doesn't come says so")
late.close()
web.close()
for n in native.values():
    n.close()
PY
echo "step 45: PASSED"

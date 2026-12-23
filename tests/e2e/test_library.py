"""libgpstiles (step 43) from outside: the shared library against the HTTP server on the same files, what it exports and
imports, and the two programs in tests/lib/ that were written from its header alone."""
import datetime
import json
import math
import os
import pathlib
import random
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tests" / "e2e"), str(ROOT / "tools")]
import format_ref  # noqa: E402
import gpslib  # noqa: E402
import test_poly as http  # noqa: E402  (its server helpers)

SANITIZED = os.environ.get("GPSTILES_SANITIZER") == "1"
NO_CTYPES = "SKIPPED: a sanitizer's library can't be loaded into Python; tests/unit/test_lib.c and tests/lib/ run under it"

# Four parts of 16,000 minutes, a segment each: the end of the grid's first slot, and three in the second. One file has room for all.
ANCHOR = 1_700_000_000
PART = 16000 * 60
FIRST = ANCHOR + 65536 * 60 - PART


def make_dataset(work, rng):
    """The same 40,000 points as one file, in four segments, and with a rollup too."""
    points = []
    for i in range(40000):
        c = rng.choice(((10.0, 50.0, 4.0), (10.2, 50.1, 0.05), (-70.0, -30.0, 9.0), (179.9, 10.0, 0.3)))
        lon, lat = max(-180.0, min(180.0, rng.gauss(c[0], c[2]))), max(-85.0, min(85.0, rng.gauss(c[1], c[2] / 2)))
        points.append((lon, lat, FIRST + rng.randrange(4) * PART + int(rng.random() ** 3 * (PART - 1))))
        if rng.random() < 0.05:
            points.append(points[-1])

    def build(name, rows, *options):
        raw, pts, out = work / f"{name}.bin", work / f"{name}.pts", work / f"{name}.gpt2"
        raw.write_bytes(b"".join(struct.pack("<ddq", *r) for r in rows))
        for args in (["import", "--raw", "24", "-o", pts, raw], ["build", *options, "-o", out, pts]):
            subprocess.run([gpslib.BIN, *map(str, args)], check=True, stdout=subprocess.DEVNULL)
        return out

    segments = [build(f"slot{k}", [p for p in points if (p[2] - FIRST) // PART == k], "--grid", f"{ANCHOR}:60") for k in range(4)]
    files = {"one": build("one", [(x, y, t - (t - ANCHOR) % 60) for x, y, t in points], "--time-step", "60")}
    for name in ("many", "rolled"):
        files[name] = work / f"{name}.gpsm"
        subprocess.run([gpslib.BIN, "manifest", "add", files[name], *segments], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([gpslib.BIN, "merge", "--rollup", files["rolled"]], check=True, stdout=subprocess.DEVNULL)
    return files


def questions(rng, n):
    """Boxes, stars and nothing at all, with and without a time window: as text for a URL and for the library."""
    for i in range(n):
        lon, lat, size = rng.choice(((10.0, 50.0), (10.2, 50.1), (-70.0, -30.0), (179.5, 10.0))) + (10 ** rng.uniform(-3, 1.2),)
        lon, lat = rng.gauss(lon, 0.3), rng.gauss(lat, 0.3)
        text, w = [], {}
        if i % 3 == 0:
            box = [round(v, 6) for v in (max(lon - size, -180), max(lat - size / 2, -85), min(lon + size, 180), min(lat + size, 85))]
            text, w = ["bbox=" + ",".join(map(repr, box))], {"bbox": box}
        elif i % 3 == 1:
            corners = rng.randint(3, 9)
            star = [(round(max(-180, min(180, lon + size * r * math.cos(a))), 6), round(max(-85, min(85, lat + size * r * math.sin(a))), 6))
                    for r, a in ((rng.uniform(0.3, 1), 2 * math.pi * k / corners) for k in range(corners))]
            text, w = ["poly=" + ",".join(f"{x!r},{y!r}" for x, y in star)], {"poly": star}
        if rng.random() < 0.6:
            t0, t1 = sorted(FIRST + rng.randrange(-1000, 4 * PART + 1000) for _ in range(2))
            text += [f"t0={t0}", f"t1={t1}"]
            w.update(t0=t0, t1=t1)
        yield text, w


def program(name, *args):
    """Runs one of the two programs of tests/lib/ on the files of make_data.py. Returns what it printed."""
    with tempfile.TemporaryDirectory() as td:
        subprocess.run([sys.executable, "-I", "-B", str(ROOT / "tests" / "lib" / "make_data.py"), td, gpslib.BIN], check=True, stdout=subprocess.DEVNULL)
        r = subprocess.run([str(pathlib.Path(gpslib.BIN).resolve().parent / "tests" / name), *map(str, args), td], capture_output=True, text=True)
    assert r.returncode == 0, (name, r.returncode, r.stdout[-2000:], r.stderr[-4000:])
    return r.stdout


def test_the_header_is_true():
    """catches: an answer, an error code or a rule that isn't as include/gpstiles.h says; the program was written from it alone"""
    said = re.search(r"library contract  (\d+) passed  0 failed", program("contract"))
    assert said and int(said[1]) > 100000, said


def test_unloading_leaves_nothing_behind():
    """catches: a file, a pthread key or memory left behind by dlclose(), or a crash in a thread that lives longer than the library"""
    if SANITIZED and sys.platform == "darwin" and "ASAN_OPTIONS" in os.environ:
        return "SKIPPED: ASan on macOS doesn't notice that a library is unloaded, and crashes when it comes back"
    assert program("unload", gpslib.PATH).count(" rounds ") == 2


def grid(tile):
    """A decoded .counts tile as 65,536 numbers, row by row."""
    cells = [0] * 65536
    for z_order, n in tile["nz_morton"].items():
        x = sum((z_order >> (2 * b) & 1) << b for b in range(8))
        y = sum((z_order >> (2 * b + 1) & 1) << b for b in range(8))
        cells[y * 256 + x] = n
    return cells


def test_the_library_answers_like_the_server():
    """catches: the library and the server giving different counts, histograms, tiles or rows for the same question, or refusing
    different ones"""
    if SANITIZED:
        return NO_CTYPES
    rng = random.Random(43)
    asked = refused = 0
    with tempfile.TemporaryDirectory() as td:
        files = make_dataset(pathlib.Path(td), rng)
        proc, port = http.start_server(files.values())
        try:
            def get(name, what, text):
                status, _, body = http.http_req(port, f"/api/datasets/{name}/{what}?{'&'.join(text)}")
                return status, body

            for name, path in files.items():
                with gpslib.Dataset(path) as ds:
                    ds.verify()
                    info = ds.info()
                    assert subprocess.run([gpslib.BIN, "verify", str(path)], capture_output=True, text=True).stdout.count(info.fingerprint.decode()) == 1
                    for text, w in questions(rng, 90):
                        whole = "bbox" not in w and "poly" not in w
                        place = ["bbox=-180,-85.05112877980659,180,85.05112877980659"] if whole else []
                        w = gpslib.where(**w)
                        status, body = get(name, "count", place + text)
                        try:
                            n = ds.count(w)
                        except gpslib.Refused as e:
                            assert (status, e.code) in ((400, -1), (422, -6)), (name, text, status, e, body)
                            refused += 1
                            continue
                        assert status == 200 and json.loads(body)["count"] == n, (name, text, n, body)
                        asked += 1

                        shares = [0.0, 0.07, 0.25, 0.5, 0.55, 0.9, 1.0]
                        rows = ds.rows(w, time=True, handles=rng.randint(1, 3), capacity=rng.choice((100, 5000)))
                        times = sorted(r[2] for r in rows)
                        want = [times[max(1, math.ceil(Fraction(str(q)) * n)) - 1] for q in shares] if n else None
                        assert len(rows) == n and ds.quantiles(shares, w) == want, (name, text)
                        if not whole and n:
                            status, body = get(name, "export.csv", text + ["limit=65536", "include_time=1"])
                            assert status == 200, (name, text, body)
                            mine = (f"{x:.9f},{y:.9f},{datetime.datetime.fromtimestamp(t, datetime.timezone.utc):%Y-%m-%dT%H:%M:%SZ}" for x, y, t in rows)
                            assert sorted(body.decode().splitlines()[1:]) == sorted(mine), (name, text)
                        if w.use & gpslib.TIME == 0:
                            status, body = get(name, "histogram", place + text + ["bins=64"])
                            h = json.loads(body)
                            edges = [h["t_epoch"] + k * h["bin_seconds"] for k in range(65)]
                            assert status == 200 and ds.histogram(edges, w) == h["counts"], (name, text, h)
                    for _ in range(12):
                        z = rng.choice((0, 1, 4, 9))
                        lon, lat = rng.choice(((10.2, 50.1), (-70.0, -30.0), (179.9, 10.0)))
                        x = int((lon + 180) / 360 * 2 ** z)
                        y = int((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * 2 ** z)
                        text, w = ("?t0=1700000000&t1=1705000000", gpslib.where(t0=1700000000, t1=1705000000)) if rng.random() < 0.5 else ("", None)
                        status, _, body = http.http_req(port, f"/tiles/{name}/{z}/{x}/{y}.counts{text}")
                        assert status == 200 and grid(format_ref.decode_counts(body)) == ds.tile(z, x, y, w), (name, z, x, y, text)
        finally:
            http.stop_server(proc)
    assert asked > 200 and refused < 30, (asked, refused)


def test_a_program_finds_the_installed_library():
    """catches: a program that was built as the README says but doesn't start, because Linux doesn't find the library; a header that a
    C++ compiler refuses; the command in examples/library/count.c out of date"""
    if SANITIZED:
        return "SKIPPED: a sanitizer's library needs programs that are built with the sanitizer"
    build = pathlib.Path(gpslib.BIN).resolve().parent
    with tempfile.TemporaryDirectory() as td:
        work, usr = pathlib.Path(td), pathlib.Path(td) / "a&b c"
        env = {k: v for k, v in os.environ.items() if k not in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "LD_RUN_PATH")}

        def run(*args):
            r = subprocess.run(list(map(str, args)), capture_output=True, text=True, env=env, cwd=ROOT)
            assert r.returncode == 0, (args, r.stdout[-2000:], r.stderr[-2000:])
            return r.stdout

        run("bash", "tools/install-lib.sh", build, usr)
        pc = dict(re.findall(r"^(\w+)[=:] *(.*)$", (usr / "lib/pkgconfig/gpstiles.pc").read_text(encoding="utf-8"), re.M))
        assert shlex.split(pc["prefix"].replace("&", "\\&")) == [str(usr)] and re.fullmatch(r"\d+\.\d+\.\d+", pc["Version"]), pc
        flags = shlex.split((pc["Cflags"] + " " + pc["Libs"]).replace("${prefix}", pc["prefix"]))
        if shutil.which("pkg-config"):
            env["PKG_CONFIG_PATH"] = str(usr / "lib/pkgconfig")
            assert shlex.split(run("pkg-config", "--cflags", "--libs", "gpstiles")) == flags
        shared, static = work / "shared", work / "static"
        run("cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-o", shared, "examples/library/count.c", *flags)
        comment = (ROOT / "examples/library/count.c").read_text(encoding="utf-8")
        command = re.search(r"^ \*   (cc .*)$", comment, re.M)[1].split()
        run(*(str(static) if a == "count" else a.replace("build/lib", str(build / "lib")) for a in command))
        path = make_dataset(work, random.Random(7))["many"]
        with gpslib.Dataset(path) as ds:
            info, inside = ds.info(), ds.count(gpslib.where(bbox=(-10, 35, 30, 60)))
        for example in (shared, static):
            said = run(example, path, -10, 35, 30, 60).splitlines()
            assert said[0].endswith(f": {info.points} points") and said[1] == f"in the box: {inside}" and inside > 10000 and len(said) == 8, said
        (work / "a.cpp").write_text("#include <gpstiles.h>\nint main() { return gpstiles_abi_version() == GPSTILES_ABI_VERSION ? 0 : 1; }\n")
        run("c++", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-o", work / "cpp", work / "a.cpp", *flags)
        run(work / "cpp")
        # For a package: the same files elsewhere, which still say where they will be.
        run("bash", "tools/install-lib.sh", build, "/usr", work / "package")
        packed = (work / "package/usr/lib/pkgconfig/gpstiles.pc").read_text(encoding="utf-8")
        assert "prefix=/usr\n" in packed and "rpath" not in packed, packed
        # The version of a release, of a candidate for one, and of a build in between.
        (work / "built/gen").mkdir(parents=True)
        (work / "built/lib").symlink_to(build / "lib")
        for text, version in (("v3.1.0", "3.1.0"), ("3.1.0rc2", "3.1.0rc2"), ("v3.1.0-4-gabcdef0", "0.0.0"), ("test", "0.0.0")):
            (work / "built/gen/version.h").write_text(f'#define GPSTILES_VERSION "{text}"\n')
            run("bash", "tools/install-lib.sh", work / "built", "/usr", work / "package")
            packed = (work / "package/usr/lib/pkgconfig/gpstiles.pc").read_text(encoding="utf-8")
            assert f"\nVersion: {version}\n" in packed, (text, packed)
        r = subprocess.run(["bash", "tools/install-lib.sh", str(build), "relative"], capture_output=True, text=True, cwd=ROOT)
        assert r.returncode == 2 and "must begin with /" in r.stderr, r
    return None


def test_the_library_is_a_guest():
    """catches: internal functions visible to the program that loads the library, a function of the header missing, or the library
    starting threads, installing handlers, printing or ending the program"""
    header = re.sub(r"/\*.*?\*/", "", (ROOT / "include" / "gpstiles.h").read_text(encoding="utf-8"), flags=re.S)
    want = set(re.findall(r"GPSTILES_API[^;(]*?\b(gpstiles_\w+)\(", header))
    assert len(want) == 18, want
    folder = gpslib.PATH.parent
    mac = sys.platform == "darwin"
    listing = {"shared": ["nm", "-gU", gpslib.PATH] if mac else ["nm", "-D", "--defined-only", gpslib.PATH],
               "static": ["nm", "-gU", folder / "libgpstiles.a"] if mac else ["nm", "-g", "--defined-only", folder / "libgpstiles.a"]}
    for kind, command in listing.items():
        out = subprocess.run(list(map(str, command)), capture_output=True, text=True, check=True).stdout
        names = {line.split()[-1].removeprefix("_") if mac else line.split()[-1] for line in out.splitlines() if len(line.split()) == 3}
        if SANITIZED:
            names = {n for n in names if "asan" not in n and "ubsan" not in n and "tsan" not in n}
        assert names == want, (kind, sorted(names ^ want))
    if SANITIZED:
        return None
    out = subprocess.run(list(map(str, ["nm", "-u", gpslib.PATH] if mac else ["nm", "-D", "--undefined-only", gpslib.PATH])), capture_output=True, text=True, check=True).stdout
    used = {re.sub(r"@.*", "", line.split()[-1]).removeprefix("_" if mac else "") for line in out.splitlines() if line.strip()}
    # Also by the names that a hardened glibc or an older signal() has for them.
    never = {"pthread_create", "signal", "__sysv_signal", "sigaction", "pthread_sigmask", "sigprocmask", "raise", "kill", "atexit",
             "__cxa_atexit", "pthread_atfork", "exit", "_exit", "_Exit", "quick_exit", "abort", "__assert_fail", "__assert_rtn", "printf", "puts",
             "putchar", "putc", "fprintf", "fputs", "fputc", "fwrite", "vprintf", "vfprintf", "dprintf", "perror", "stdout", "stderr", "__stdoutp",
             "__stderrp", "syslog", "write", "system", "fork", "setlocale", "setenv", "getenv", "dlopen", "tmpfile", "unlink", "unlinkat",
             "rename", "renameat", "ftruncate"}
    assert "pread" in used or "pread64" in used, used
    found = {name for name in used if name in never or re.sub(r"^__(\w+)_chk$", r"\1", name) in never}
    assert not found, sorted(found)
    return None

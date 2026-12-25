#!/usr/bin/env python3
"""Makes a folder that shows .gpt2 and .gpsm datasets from any web server or object storage (step 45):

    python3 tools/site.py site/ ais.gpsm taxis.gpt2

It holds the page with the browser reader (`make wasm`), the data, and next to each dataset its sidecar (.gpri, docs/FORMAT.md 7), which
says where in the data the answer to a question lies. The page reads only those places, with HTTP Range requests; no program of
ours runs on the server. Tables of zones (gpstiles zones) that lie beside the data come along, and the sidecar lists them.
--index-only writes just the sidecars, next to the data. --serve 8000 shows the folder on this computer."""
import argparse
import array
import contextlib
import functools
import glob
import http.client
import http.server
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.parse
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[1]
HEADER_BYTES = 512
WM_HEADER_BYTES = 192
ROOT_GOAL = 96 << 10  # the page fetches the first 128 KiB of a sidecar at once: the root, and the first pages of the pyramid's index
ROOT_LISTS = 32 << 10  # but with many files there may be this much about their pages, whatever else has to be there
ROOT_MOST = 4 << 20  # the format's limit
ZONES_MOST = 64  # sets of zones; also the format's limit
ENTRIES = (204, 128, 640)  # in a page of about 4 KiB: blocks of the directory, tiles of the pyramid, chunks of the time index


class SiteError(Exception):
    pass


def read_at(f, off, size):
    f.seek(off)
    data = f.read(size)
    if len(data) != size:
        raise SiteError(f"{f.name}: ends too early")
    return data


class Table:
    """One of a file's tables, cut into pages: `per_page` entries each, the last one filled up with zeros."""

    def __init__(self, per_page, pages=(), starts=()):
        self.per_page, self.pages, self.starts, self.off = per_page if pages else 0, pages, starts, 0

    def record(self):
        return struct.pack("<IIQ", self.per_page, len(self.pages), self.off if self.pages else 0)

    def root(self):
        return b"".join(struct.pack("<IQ", zlib.crc32(p), s) for p, s in zip(self.pages, self.starts))


class File:
    """What a sidecar needs of a .gpt2: its headers and its index, all of it checked against the file's CRC-32s."""

    def __init__(self, path, fingerprint):
        self.fingerprint = fingerprint
        with open(path, "rb") as f:
            self.head = read_at(f, 0, HEADER_BYTES)
            magic, version, _, crc, flags, self.count = struct.unpack_from("<8sIIIIQ", self.head)
            if magic != b"GPSTILE2" or version != 2 or zlib.crc32(self.head[:16] + bytes(4) + self.head[20:]) != crc:
                raise SiteError(f"{path}: not a .gpt2 file (a .gpt has to be built again: gpstiles build -o X.gpt2 X.pts)")
            blocks, tiles = struct.unpack_from("<QQ", self.head, 280)
            dir_off, tiles_off, self.size, dir_crc, tiles_crc, wm_off = struct.unpack_from("<QQQIIQ", self.head, 312)
            wm_crc, self.levels = struct.unpack_from("<II", self.head, 372)
            directory, self.tiles = read_at(f, dir_off, 20 * blocks + 8), read_at(f, tiles_off, 32 * tiles)
            self.keys, self.offs = directory[: 8 * blocks], directory[8 * blocks : 16 * blocks + 8]
            self.crcs = directory[16 * blocks + 8 :]
            self.time_head = self.chunk_crcs = self.chunk_ones = b""
            if flags & 1:
                self.time_head = read_at(f, wm_off, WM_HEADER_BYTES)
                lines = self.count // 448 + 1
                self.chunks = (lines + 63) // 64
                at, n = wm_off + WM_HEADER_BYTES + self.levels * lines * 64, self.levels * self.chunks
                self.chunk_crcs, self.chunk_ones = read_at(f, at, 4 * n), read_at(f, at + 4 * n, 2 * n)
            whole = zlib.crc32(self.time_head + self.chunk_crcs + self.chunk_ones)
            if zlib.crc32(directory) != dir_crc or zlib.crc32(self.tiles) != tiles_crc or (flags & 1 and whole != wm_crc):
                raise SiteError(f"{path}: its index is damaged")
            if os.fstat(f.fileno()).st_size != self.size:
                raise SiteError(f"{path}: has another size than its header says")

    def tables(self, entries):
        """The directory, the pyramid's index and the time index, as pages (see remote_set.h)."""
        def key(data, i):
            return struct.unpack_from("<Q", data, 8 * i)[0]

        k, pages, starts = entries[0], [], []
        for a in range(0, len(self.keys) // 8, k):
            pages.append(self.keys[8 * a : 8 * (a + k)].ljust(8 * k, b"\0") + self.offs[8 * a : 8 * (a + k + 1)].ljust(8 * k + 8, b"\0")
                         + self.crcs[4 * a : 4 * (a + k)].ljust(4 * k, b"\0"))
            starts.append(key(self.keys, a))
        directory = Table(k, pages, starts)

        k = entries[1]
        cuts = range(0, len(self.tiles) // 32, k)
        tiles = Table(k, [self.tiles[32 * a : 32 * (a + k)].ljust(32 * k, b"\0") for a in cuts], [key(self.tiles, 4 * a) for a in cuts])

        k, pages, starts = entries[2], [], []
        ones = array.array("H", self.chunk_ones)
        if sys.byteorder != "little":
            ones.byteswap()
        for first in range(0, self.levels * self.chunks if self.time_head else 0, self.chunks if self.time_head else 1):
            before = 0
            for a in range(first, first + self.chunks, k):
                b = min(a + k, first + self.chunks)
                pages.append(self.chunk_crcs[4 * a : 4 * b].ljust(4 * k, b"\0") + self.chunk_ones[2 * a : 2 * b].ljust(2 * k, b"\0"))
                starts.append(before)
                before += sum(ones[a:b])
        return directory, tiles, Table(k, pages, starts)


def sidecar(files, fingerprint, count, size, manifest=b"", histograms=b"", entries=None, zones=b""):
    """The sidecar's bytes. files: in the manifest's order, a rollup last. entries: how many of them make a page."""
    shift, fixed = 0, HEADER_BYTES + len(manifest) + 8 + sum(64 + HEADER_BYTES + len(f.time_head) for f in files) + len(histograms) + len(zones)
    while True:
        tables = [f.tables(entries or [e << shift for e in ENTRIES]) for f in files]
        at = fixed + 12 * sum(len(t.pages) for ts in tables for t in ts)
        if entries or at <= max(ROOT_GOAL, fixed + ROOT_LISTS) or shift == 6:
            break
        shift += 1  # larger pages: each table has at least one, which is filled up
    if at > ROOT_MOST:
        raise SiteError("more points or files than one sidecar can have")
    pages = []
    # Whole views first: the pyramids' indexes (a rollup's before all others), then the directories, then the time indexes.
    for kind in (1, 0, 2):
        for ts in tables[::-1]:
            ts[kind].off = at
            pages += ts[kind].pages
            at += sum(map(len, ts[kind].pages))
    root = struct.pack("<II", len(files), 0)
    root += b"".join(struct.pack("<QQ", *f.fingerprint) + b"".join(t.record() for t in ts) for f, ts in zip(files, tables))
    root += b"".join(f.head + f.time_head for f in files) + b"".join(t.root() for ts in tables for t in ts)
    body, off = b"".join(pages), HEADER_BYTES
    sections = [(b"MANI", manifest), (b"ROOT", root), (b"HIST", histograms), *([(b"ZSET", zones)] if zones else []), (b"PAGE", body)]
    head = struct.pack("<8sI4sQQQQQII", b"GPSSIDE1", 1, b"GPRI", *fingerprint, count, size, at, len(sections), 0)
    for name, section in sections:
        head += struct.pack("<4sIQQ", name, zlib.crc32(section), off, len(section))
        off += len(section)
    assert off == at
    head = head.ljust(HEADER_BYTES - 4, b"\0")
    return head + struct.pack("<I", zlib.crc32(head)) + b"".join(section for _, section in sections)


def verified_fingerprint(program, path):
    """Everything in the file is checked first: the page takes for granted what its reader can't check piece by piece."""
    r = subprocess.run([program, "verify", os.path.abspath(path)], capture_output=True, text=True, check=False)
    found = re.search(r" fp=([0-9a-f]{16})([0-9a-f]{16}) .*checksums=verified", r.stdout)
    if r.returncode != 0 or not found:
        raise SiteError((r.stderr or r.stdout).strip() or f"{program} verify {path} failed")
    return int(found[1], 16), int(found[2], 16)


def histograms_of(program, path):
    """All points over time in 64, 128 and 256 bins, as our server counts them: the page's timeline. In a file on a server that would
    be a lot to read."""
    with tempfile.TemporaryDirectory() as t, tempfile.TemporaryFile("w+") as says:
        served = os.path.abspath(path)
        if path.suffix == ".gpt2":  # any name will do here, but our server only takes those that can be a dataset's id
            os.symlink(served, f"{t}/data.gpt2")
            served = f"{t}/data.gpt2"
        with subprocess.Popen([program, "serve", "--port", "0", served], stdout=subprocess.PIPE, stderr=says, text=True) as server:
            try:
                port = re.search(r"127\.0\.0\.1:(\d+)", server.stdout.readline())
                if not port:
                    server.wait()
                    says.seek(0)
                    raise SiteError(f"{path}: {says.read().strip() or 'gpstiles serve failed'}")
                c = http.client.HTTPConnection("127.0.0.1", int(port[1]), timeout=600)

                def get(what):
                    c.request("GET", "/api/datasets" + what)
                    r = c.getresponse()
                    body = r.read()
                    if r.status != 200:
                        raise SiteError(f"{path}: {body.decode().strip()}")
                    return json.loads(body)

                info = get("")["datasets"][0]
                if not info.get("time"):
                    return b""
                world = f"/{info['id']}/histogram?bbox=-180,-85.051128779,180,85.051128779&bins="
                return b"".join(struct.pack(f"<{n}Q", *get(f"{world}{n}")["counts"]) for n in (64, 128, 256))
            finally:
                server.terminate()


def files_of(manifest):
    """[(name, fingerprint)] of a .gpsm's segments and its rollup, which comes last; how many segments it has, and points."""
    flags, segments, points = struct.unpack_from("<I8xI20xQ", manifest, 20)
    out = []
    for at in range(512, 512 + 128 * (segments + (flags & 1)), 128):
        out.append((manifest[at + 64 : at + 128].split(b"\0")[0].decode("ascii"), struct.unpack_from("<QQ", manifest, at + 48)))
    return out, segments, points


def tables_beside(files):
    """{name of a set of zones: its tables, one for each file with points}. A set that lacks one is of no use, and left out."""
    found, out = {}, {}
    for f in files:
        for table in f.parent.glob(glob.escape(f.name) + ".*.gpzt"):
            name = table.name[len(f.name) + 1 : -5]
            if re.fullmatch("[a-z0-9_-]{1,32}", name):
                found.setdefault(name, {})[f] = table
    for name, tables in sorted(found.items()):
        lacking = [f.name for f in files if f not in tables]
        if lacking:
            print(f"zones {name} are left out: {len(lacking)} of {len(files)} files have no table, like {lacking[0]} (gpstiles zones makes them)")
        else:
            out[name] = [tables[f] for f in files]
    return out


def zones_record(program, name, tables):
    """What the sidecar says about a set of zones. Its tables are checked first: each has to say what counting the points again gives."""
    zones = set()
    for table in tables:
        r = subprocess.run([program, "verify", os.path.abspath(table)], capture_output=True, text=True, check=False)
        found = re.search(r" zones=(\d+) .* zv=([0-9a-f]{16})([0-9a-f]{16}) checksums=verified", r.stdout)
        if r.returncode != 0 or not found:
            raise SiteError((r.stderr or r.stdout).strip() or f"{program} verify {table} failed")
        with open(table, "rb") as f:
            size = struct.unpack("<Q", read_at(f, 80, 8))[0]
        zones.add(struct.pack("<32sQQII8x", name.encode(), int(found[2], 16), int(found[3], 16), int(found[1]), size))
    if len(zones) > 1:
        raise SiteError(f"{tables[0]}: the other files' tables of this name are of other zones (gpstiles zones makes them again)")
    return zones.pop()


def state_of(paths):
    """What changes when somebody replaces one of the files, or writes into it."""
    return [(s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns) for s in map(os.stat, paths)]


class Dataset:
    """A .gpt2 or .gpsm, its sidecar, and all files that belong to it: itself first, tables of zones last."""

    def __init__(self, program, path):
        self.path, self.files, self.state = path, [path], state_of([path])
        with open(path, "rb") as f:
            magic = f.read(8)
        if magic == b"GPSTILE\0":
            raise SiteError(f"{path}: is of the older format, which can't be read in parts (gpstiles build -o X.gpt2 X.pts)")
        manifest, names, segments, points = b"", [], 0, 0
        if path.suffix == ".gpsm":
            manifest = path.read_bytes()
            try:
                names, segments, points = files_of(manifest)
            except (struct.error, UnicodeDecodeError):
                raise SiteError(f"{path}: not a .gpsm file") from None
            self.files += [path.parent / name for name, _ in names]
            self.state += state_of(self.files[1:])
        fingerprint, histograms = verified_fingerprint(program, path), histograms_of(program, path)
        if manifest:
            parts = [File(p, fp) for p, (_, fp) in zip(self.files[1:], names)]
        else:
            parts = [File(path, fingerprint)]
            points = parts[0].count
        self.zones = tables_beside(self.files[1 : 1 + segments] or [path])
        if len(self.zones) > ZONES_MOST:
            raise SiteError(f"{path}: has more than {ZONES_MOST} sets of zones")
        tables = [t for ts in self.zones.values() for t in ts]
        self.files, self.state = self.files + tables, self.state + state_of(tables)
        zones = b"".join(zones_record(program, name, ts) for name, ts in self.zones.items())
        self.sidecar = sidecar(parts, fingerprint, points, sum(f.size for f in parts), manifest, histograms, zones=zones)
        self.rights = functools.reduce(lambda a, b: a & b, (os.stat(f).st_mode for f in self.files)) & 0o666  # who may read all of it
        self.check()

    def check(self):
        if state_of(self.files) != self.state:
            raise SiteError(f"{self.path}: changed meanwhile; run this again")


@contextlib.contextmanager
def ready(path, data, rights=0o644):
    """Writes a file under another name first. It gets its own at the end, if nothing went wrong meanwhile."""
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.chmod(tmp, rights)
        yield
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def write(path, data):
    with ready(path, data):
        pass


def make_folder(path):
    """One that a web server can read, whatever the umask is."""
    for p in [*reversed(path.parents), path]:
        if not p.exists():
            p.mkdir()
            p.chmod(0o755)


def place(source, target):
    """The data's files never change, so another name for the same file is enough where the disk can do that."""
    if target.exists() and target.samefile(source):
        return
    with tempfile.TemporaryDirectory(dir=target.parent, prefix=f".{target.name}.") as t:
        tmp = pathlib.Path(t) / target.name
        try:
            os.link(os.path.realpath(source), tmp)
        except OSError:
            shutil.copyfile(source, tmp)
        os.replace(tmp, target)


class Part:
    """The next `left` bytes of an open file, as a file."""

    def __init__(self, f, left):
        self.f, self.left, self.close = f, left, f.close

    def read(self, size):
        data = self.f.read(min(size, self.left))
        self.left -= len(data)
        return data


class Handler(http.server.SimpleHTTPRequestHandler):
    """Python's own server for a folder, and parts of files (it can't send those itself)."""

    protocol_version = "HTTP/1.1"

    def send_head(self):
        path = self.translate_path(self.path)
        asked = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if not asked or not os.path.isfile(path):
            return super().send_head()
        size, first = os.path.getsize(path), int(asked[1])
        last = min(int(asked[2] or size), size - 1)
        if first > last:
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{size}")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return None
        f = open(path, "rb")  # pylint: disable=consider-using-with
        f.seek(first)
        self.send_response(206)
        self.send_header("Content-Type", self.guess_type(path))
        self.send_header("Content-Range", f"bytes {first}-{last}/{size}")
        self.send_header("Content-Length", str(last - first + 1))
        self.end_headers()
        return Part(f, last - first + 1)

    def log_message(self, *args):
        pass


def serve(folder, port):
    """Until Ctrl-C."""
    with http.server.ThreadingHTTPServer(("127.0.0.1", port), functools.partial(Handler, directory=folder)) as server:
        print(f"http://127.0.0.1:{server.server_port}/ shows it on this computer (Ctrl-C ends that)", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            print()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder", nargs="?", type=pathlib.Path, help="the folder to make; upload all of it")
    ap.add_argument("data", nargs="*", type=pathlib.Path, help=".gpt2 or .gpsm files")
    ap.add_argument("--index-only", action="store_true", help="write only DATA.gpri next to each file of DATA, and no folder")
    ap.add_argument("--serve", type=int, metavar="PORT", help="then show the folder on this computer; without DATA, show it as it is")
    ap.add_argument("--page", type=pathlib.Path, default=ROOT / "wasm/dist", help="the browser reader (default: %(default)s)")
    ap.add_argument("--gpstiles", default=None, help="the gpstiles program (default: build/gpstiles, else the one in PATH)")
    a = ap.parse_intermixed_args(argv)  # Python 3.12.3's parse_args() takes no file names after an option
    if a.serve is not None and not a.index_only and a.folder and not a.data and (a.folder / "site.json").exists():
        serve(a.folder, a.serve)
        return 0
    data = ([a.folder] if a.index_only and a.folder else []) + a.data
    if not data:
        ap.error("no data given")
    built = ROOT / "build/gpstiles"
    program = shutil.which(a.gpstiles) if a.gpstiles else str(built) if built.exists() else shutil.which("gpstiles")
    if not program:
        raise SiteError("the gpstiles program isn't there: run make, or say where it is with --gpstiles")
    names = [re.sub(r"[^a-z0-9_-]+", "-", p.stem.lower()).strip("-")[:26] or "dataset" for p in data]
    if len(set(names)) != len(names) and not a.index_only:
        raise SiteError("two of the files would have the same name in the page: " + ", ".join(sorted(n for n in names if names.count(n) > 1)))
    for p in data:
        if p.suffix not in (".gpt2", ".gpsm"):
            raise SiteError(f"{p}: a .gpt2 or .gpsm file is needed (gpstiles build -o X.gpt2 X.pts)")
    page = []
    if not a.index_only:
        if not (a.page / "gpstiles.wasm").exists():
            raise SiteError(f"{a.page}/gpstiles.wasm isn't there: run make wasm, or say where the page is with --page")
        page = [f.relative_to(a.page) for f in sorted(a.page.rglob("*")) if f.is_file() and f != a.page / "site.json"]
        taken = [] if (a.folder / "site.json").exists() else [f for f in page if (a.folder / f).exists()]
        if taken:
            raise SiteError(f"{a.folder}: has a file {taken[0]} already, but wasn't made by this program; name a new folder")

    datasets, listed, shown = [Dataset(program, p) for p in data], [], set()
    for name, d in zip(names, datasets):
        to = d.path.parent
        if not a.index_only:
            to = a.folder / "data" / name if d.path.suffix == ".gpsm" else a.folder / "data"
            make_folder(to)
            listed.append({"url": urllib.parse.quote((to / d.path.name).relative_to(a.folder).as_posix())})
            shown |= {to / f.name for f in d.files} | {to / f"{d.path.name}.gpri"}
        with ready(to / f"{d.path.name}.gpri", d.sidecar, d.rights):
            if not a.index_only:
                for f in d.files[::-1]:  # the .gpsm last: it names the others
                    place(f, to / f.name)
            d.check()
        zones = f", with zones: {', '.join(d.zones)}" if d.zones else ""
        print(f"{to / d.path.name}: {sum(f.stat().st_size for f in d.files):,} bytes, its sidecar {len(d.sidecar):,}{zones}")
        private = [f.name for f in d.files if (to / f.name).stat().st_mode & 0o044 != 0o044]
        if private:
            print(f"  only you may read {', '.join(private)}: a web server on this computer may not be able to")
    if not a.index_only:
        for f in page:
            make_folder((a.folder / f).parent)
            write(a.folder / f, (a.page / f).read_bytes())
        write(a.folder / "site.json", (json.dumps({"datasets": listed}, indent=1) + "\n").encode())
        old = [f for f in sorted((a.folder / "data").rglob("*")) if f.is_file() and f not in shown]
        if old:
            print(f"{a.folder}: upload it, but these files of earlier runs only if visitors may still read them "
                  f"({sum(f.stat().st_size for f in old):,} bytes): {', '.join(f.relative_to(a.folder).as_posix() for f in old)}")
        else:
            print(f"{a.folder}: upload it to any web server that can send parts of a file. If it replaces an older one: the .gpri files last")
        if a.serve is not None:
            serve(a.folder, a.serve)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (SiteError, OSError) as e:
        sys.exit(f"site.py: {e}")

"""check-wheel.py WHEEL PROGRAM LIBRARY VERSION: the wheel is one for this machine's system and holds what it should and nothing
else: the package's Python files as they are here, exactly these two files of a release, the licences, and a true list of it all.
The program and the library say this VERSION, and unless that is `test`, so does the wheel (wheels.yml)."""
import base64
import csv
import ctypes
import hashlib
import io
import pathlib
import platform
import re
import stat
import subprocess
import sys
import zipfile

PYTHON = pathlib.Path(__file__).resolve().parents[1] / "python"
PLATFORMS = {("Darwin", "arm64"): "macosx_13_0_arm64", ("Linux", "x86_64"): "manylinux_2_28_x86_64", ("Linux", "aarch64"): "manylinux_2_28_aarch64"}


def need(ok, why):
    if not ok:
        sys.exit(f"check-wheel: {why}")


def field(files, name, pattern):
    """The only match of a pattern in one of the wheel's text files."""
    found = re.findall(pattern, files[name].decode(), flags=re.M)
    need(len(found) == 1, f"{name} has {len(found)} lines like {pattern}")
    return found[0]


def main():
    need(len(sys.argv) == 5, __doc__)
    wheel, version = pathlib.Path(sys.argv[1]), sys.argv[4]
    released = [pathlib.Path(p).resolve() for p in sys.argv[2:4]]
    tag = "py3-none-" + PLATFORMS.get((platform.system(), platform.machine()), "?")
    name = re.fullmatch(r"gpstiles-([^-]+)-(.+)\.whl", wheel.name)
    need(name and name[2] == tag, f"{wheel.name} isn't named gpstiles-VERSION-{tag}.whl")
    with zipfile.ZipFile(wheel) as z:
        members = z.infolist()
        files = {m.filename: z.read(m) for m in members}
    need(len(files) == len(members), "it holds two files with one name")

    info = f"gpstiles-{name[1]}.dist-info/"
    want = {"gpstiles/" + p.name: p.read_bytes() for p in (PYTHON / "src" / "gpstiles").glob("*.py")}
    want.update(("gpstiles/_bin/" + p.name, p.read_bytes()) for p in released)
    want.update((info + "licenses/" + n, (PYTHON / n).read_bytes()) for n in ("LICENSE", "LEAFLET-LICENSE"))
    made = {info + n for n in ("METADATA", "WHEEL", "RECORD", "entry_points.txt")}
    need(set(files) == set(want) | made, f"missing: {sorted((set(want) | made) - set(files))}, too much: {sorted(set(files) - set(want) - made)}")
    for n, data in want.items():
        need(files[n] == data, f"{n} isn't the one here")
    for m in members:
        need("/_bin/" not in m.filename or (m.external_attr >> 16) & stat.S_IXUSR, f"{m.filename} isn't executable")
    need(b"MIT License" in files[info + "licenses/LICENSE"], "LICENSE isn't the MIT licence")
    need(b"BSD 2-Clause License" in files[info + "licenses/LEAFLET-LICENSE"], "LEAFLET-LICENSE isn't Leaflet's")

    rows = {row[0]: row[1:] for row in csv.reader(io.StringIO(files[info + "RECORD"].decode()))}
    need(set(rows) == set(files), "RECORD lists other files")
    for n, data in files.items():
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).decode().rstrip("=")
        need(rows[n] == (["", ""] if n == info + "RECORD" else [f"sha256={digest}", str(len(data))]), f"RECORD is wrong about {n}")

    need(field(files, info + "WHEEL", r"^Tag: (.*)$") == tag, f"WHEEL has another tag than {tag}")
    need(field(files, info + "WHEEL", r"^Root-Is-Purelib: (.*)$") == "false", "WHEEL calls it pure Python")
    says = {"its name": name[1], "METADATA": field(files, info + "METADATA", r"^Version: (.*)$"),
            "_version.py": field(files, "gpstiles/_version.py", r'^__version__ = "(.*)"$')}
    need(set(says.values()) == {name[1] if version == "test" else version}, f"the versions differ: {says}, wanted {version}")
    library = ctypes.CDLL(str(released[1]))
    library.gpstiles_version.restype = ctypes.c_char_p
    program = subprocess.run([released[0], "--version"], capture_output=True, text=True, check=True).stdout.strip()
    need(program == f"gpstiles {version}", f"the program says {program!r}")
    need(library.gpstiles_version().decode() == version, f"the library says {library.gpstiles_version()!r}")
    for p in released:
        print(f"{wheel.name}: {p.name} {p.stat().st_size} B sha256={hashlib.sha256(p.read_bytes()).hexdigest()[:16]}")


main()

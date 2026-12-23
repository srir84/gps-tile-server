"""What decides whether a file may go into a wheel (python/hatch_build.py), and whether a finished wheel is right
(tools/check-wheel.py). wheels.yml and tests/validate/step-34.sh build real ones; here they are put together by hand."""
import base64
import hashlib
import importlib.util
import os
import pathlib
import platform
import struct
import subprocess
import sys
import tempfile
import types
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "e2e"))
import gpslib  # noqa: E402

SANITIZED = os.environ.get("GPSTILES_SANITIZER") == "1"
MAC = platform.system() == "Darwin"
PLAT = "macosx_13_0_arm64" if MAC else f"manylinux_2_28_{platform.machine()}"


def hatch_build():
    """python/hatch_build.py, without hatchling: only its base class is needed."""
    for name in ("hatchling", "hatchling.builders", "hatchling.builders.hooks", "hatchling.builders.hooks.plugin"):
        sys.modules.setdefault(name, types.ModuleType(name))
    interface = types.ModuleType("hatchling.builders.hooks.plugin.interface")
    interface.BuildHookInterface = object
    sys.modules.setdefault(interface.__name__, interface)
    spec = importlib.util.spec_from_file_location("hatch_build", ROOT / "python" / "hatch_build.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def elf(machine=183, starts=True, soname=False):
    """The beginning of a Linux program or library: what is looked at before any tool is asked."""
    header = b"\x7fELF\x02\x01".ljust(16, b"\0") + struct.pack("<2HI3QI6H", 3, machine, 1, 0, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    return header + struct.pack("<I", 1).ljust(56, b"\0") + struct.pack("<I", 3 if starts else 2).ljust(56, b"\0") + b"\0libgpstiles.so.1\0" * soname


def mach_o(oldest=13 << 16, kind=2, cpu=0x0100000C, says=True):
    header = struct.pack("<8I", 0xFEEDFACF, cpu, 0, kind, 2, 48, 0, 0)
    return header + struct.pack("<2I4I", 0x1B, 24, 0, 0, 0, 0) + struct.pack("<6I", 0x32 if says else 0x33, 24, 1, oldest, oldest, 0)


def test_only_files_for_the_platform_go_into_a_wheel():
    """catches: a wheel with the program where the library should be, with a build for another machine, for a newer macOS or glibc
    than its name promises, or with one that isn't a release"""
    check = hatch_build()._verify_binary_matches_plat
    with tempfile.TemporaryDirectory() as tmp:
        def said(data, plat, library=False):
            path = pathlib.Path(tmp) / "file"
            path.write_bytes(data)
            try:
                check(path, plat, library)
            except RuntimeError as error:
                return str(error)
            return "fine"

        mac, arm, intel = "macosx_13_0_arm64", "manylinux_2_28_aarch64", "manylinux_2_28_x86_64"
        assert said(mach_o(), mac) == said(mach_o(kind=6), mac, True) == said(mach_o(oldest=12 << 16 | 3 << 8), mac) == "fine"
        for data, plat, library, why in (
                (b"", mac, False, "0 bytes"), (b"x" * 524289, mac, False, "524289 bytes"), (mach_o()[:40], mac, False, "cut short"),
                (mach_o(kind=6), mac, False, "isn't a program"), (mach_o(), mac, True, "isn't a library"), (mach_o(cpu=0x01000007), mac, False, "arm64"),
                (mach_o(oldest=14 << 16 | 2 << 8), mac, False, "needs macOS 14.2"), (mach_o(oldest=13 << 16 | 1), mac, True, "isn't a library"),
                (mach_o(oldest=13 << 16 | 256, kind=6), mac, True, "needs macOS 13.1"), (mach_o(says=False), mac, False, "doesn't say"),
                (elf(), mac, False, "Mach-O"), (mach_o(), arm, False, "ELF"), (elf(), intel, False, "another machine"), (elf(62), arm, False, "another machine"),
                (elf(), arm, True, "isn't the library"), (elf(starts=False), arm, True, "isn't the library"), (elf(starts=False, soname=True), arm, False, "isn't a program"),
                (elf(soname=True), arm, True, "isn't the library"), (elf()[:100], arm, False, "cut short")):
            assert why in said(data, plat, library), (why, said(data, plat, library))
        for library in (False, True):  # a real one, or the reason why this machine's builds are none
            path = gpslib.PATH if library else pathlib.Path(gpslib.BIN)
            answer = said(path.read_bytes(), PLAT, library)
            if answer != "fine":
                assert ("needs macOS" in answer or "bytes, not 1 to" in answer) if MAC else any(w in answer for w in ("requires", "bytes, not 1 to", "readelf", "GLIBC_")), answer


def wheel(path, files, **change):
    """A wheel of these files (name: bytes), with a true RECORD, and then changed: name=bytes, or None to leave it out."""
    info = next(n for n in files if n.endswith("/WHEEL"))[:-5]
    record = "".join(f"{n},sha256={base64.urlsafe_b64encode(hashlib.sha256(d).digest()).decode().rstrip('=')},{len(d)}\n" for n, d in files.items())
    files = {**files, info + "RECORD": (record + info + "RECORD,,\n").encode(), **change.get("then", {})}
    with zipfile.ZipFile(path, "w") as z:
        for name, data in files.items():
            if data is not None:
                member = zipfile.ZipInfo(name)
                member.external_attr = (0o755 if "/_bin/" in name and not change.get("plain") else 0o644) << 16
                z.writestr(member, data)
    return path


def test_a_wrong_wheel_is_noticed():
    """catches: a published wheel that lacks a file of the package or holds one too many, that has another program than the
    release, another version in one of its places, a wrong list, or a tag for other machines"""
    if SANITIZED:
        return "SKIPPED: a sanitizer's library can't be loaded into Python"
    program, library = pathlib.Path(gpslib.BIN).resolve(), gpslib.PATH.resolve()
    version = subprocess.run([program, "--version"], capture_output=True, text=True, check=True).stdout.split()[1]
    package = ROOT / "python" / "src" / "gpstiles"
    says = next(line.split('"')[1] for line in (package / "_version.py").read_text().splitlines() if line.startswith("__version__"))
    info = f"gpstiles-{says}.dist-info/"
    files = {"gpstiles/" + p.name: p.read_bytes() for p in package.glob("*.py")}
    files.update({"gpstiles/_bin/" + p.name: p.read_bytes() for p in (program, library)})
    files.update({info + "licenses/" + n: (ROOT / "python" / n).read_bytes() for n in ("LICENSE", "LEAFLET-LICENSE")})
    files.update({info + "METADATA": f"Metadata-Version: 2.4\nName: gpstiles\nVersion: {says}\n".encode(), info + "entry_points.txt": b"x",
                  info + "WHEEL": f"Wheel-Version: 1.0\nRoot-Is-Purelib: false\nTag: py3-none-{PLAT}\n".encode()})
    with tempfile.TemporaryDirectory() as tmp:
        good = f"gpstiles-{says}-py3-none-{PLAT}.whl"

        def said(path, wanted="test"):
            r = subprocess.run([sys.executable, "-I", "-B", ROOT / "tools" / "check-wheel.py", path, program, library, wanted], capture_output=True, text=True)
            return "fine" if r.returncode == 0 else r.stderr

        # The program here says a commit, not `test`: everything else is right if only that is complained about.
        path = wheel(pathlib.Path(tmp) / good, files)
        assert "the program says" in said(path), said(path)
        assert "the versions differ" in said(path, version), said(path, version)
        for new, why in (
                ({"then": {"gpstiles/_lib.py": None}}, "missing: ['gpstiles/_lib.py']"), ({"then": {"gpstiles/_bin/other": b"x"}}, "too much: ['gpstiles/_bin/other']"),
                ({"then": {"gpstiles/_server.py": b"x"}}, "_server.py isn't the one here"), ({"then": {"gpstiles/_bin/gpstiles": b"x"}}, "gpstiles isn't the one here"),
                ({"then": {info + "METADATA": b"Version: 9"}}, "RECORD is wrong about"), ({"plain": True}, "isn't executable"),
                ({"then": {info + "RECORD": b"gpstiles/_lib.py,,\n"}}, "RECORD lists other files")):
            assert why in said(wheel(path, files, **new)), (why, said(path))
        for name, old, new, why in ((info + "WHEEL", b"py3-none-", b"py2-none-", "another tag"), (info + "WHEEL", b"false", b"true", "pure Python"),
                                    (info + "WHEEL", b"Tag:", b"Tag: x\nTag:", "2 lines"), (info + "METADATA", says.encode(), b"9.9", "the versions differ")):
            assert old in files[name] and why in said(wheel(path, {**files, name: files[name].replace(old, new)})), (why, said(path))
        for name in (good.replace(says, says + "-1"), good.replace(PLAT, "any"), good.replace(PLAT, "manylinux_2_28_x86_64" if MAC else "macosx_13_0_arm64")):
            assert "isn't named" in said(wheel(pathlib.Path(tmp) / name, files)), name

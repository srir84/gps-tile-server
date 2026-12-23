"""Hatchling build hook: puts the released program and library (tools/release.sh) into a platform-tagged wheel."""
from __future__ import annotations

import os
import pathlib
import platform
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from typing import Any

from hatchling.builders.hooks.plugin.interface import BuildHookInterface

MAX_STRIPPED_BYTES = 524_288
VALID_PLATS = {
    "macosx_13_0_arm64",
    "manylinux_2_28_x86_64",
    "manylinux_2_28_aarch64",
}


def _default_plat() -> str:
    sys_name = platform.system()
    mach = platform.machine().lower()
    if sys_name == "Darwin" and mach in ("arm64", "aarch64"):
        return "macosx_13_0_arm64"
    if sys_name == "Linux" and mach in ("x86_64", "amd64"):
        return "manylinux_2_28_x86_64"
    if sys_name == "Linux" and mach in ("aarch64", "arm64"):
        return "manylinux_2_28_aarch64"
    raise RuntimeError(
        f"Unsupported platform ({sys_name}/{mach}); set GPSTILES_PLAT to one of {sorted(VALID_PLATS)}"
    )


def _mach_o_problem(data: bytes, library: bool) -> str | None:
    """Why this isn't a program (or a library) for macOS 13 on Apple silicon, or None."""
    magic, cputype, _, filetype, commands = struct.unpack_from("<5I", data)
    if (magic, cputype) != (0xFEEDFACF, 0x0100000C):  # MH_MAGIC_64, CPU_TYPE_ARM64
        return "it isn't a 64-bit Mach-O file for arm64"
    if filetype != (6 if library else 2):  # MH_DYLIB, MH_EXECUTE
        return f"it isn't a {'library' if library else 'program'} (Mach-O type {filetype})"
    at = 32
    for _ in range(commands):
        command, length = struct.unpack_from("<2I", data, at)
        if command == 0x32:  # LC_BUILD_VERSION: platform, then the oldest system, as 16.8.8 bits
            (oldest,) = struct.unpack_from("<I", data, at + 12)
            return None if oldest <= 13 << 16 else f"it needs macOS {oldest >> 16}.{oldest >> 8 & 255}"
        at += length
    return "it doesn't say which macOS it needs"


def _elf_problem(path: pathlib.Path, data: bytes, plat: str, library: bool) -> str | None:
    """Why this isn't a program (or a library) for this Linux machine and glibc 2.28, or None."""
    if data[:6] != b"\x7fELF\x02\x01":
        return "it isn't a 64-bit little-endian ELF file"
    (machine,) = struct.unpack_from("<H", data, 18)
    if machine != (62 if plat.endswith("x86_64") else 183):  # EM_X86_64, EM_AARCH64
        return f"it is for another machine (ELF e_machine {machine})"
    (headers,), (size, count) = struct.unpack_from("<Q", data, 32), struct.unpack_from("<2H", data, 54)
    starts = any(struct.unpack_from("<I", data, headers + i * size)[0] == 3 for i in range(count))  # PT_INTERP: what starts a program
    if starts == library or (b"\0libgpstiles.so.1\0" in data) != library:
        return f"it isn't {'the library' if library else 'a program'}"
    floor = pathlib.Path(__file__).resolve().parents[1] / "tools" / "glibc_floor.py"
    said = subprocess.run([sys.executable, "-I", "-B", floor, "2.28", "wheel", path], capture_output=True, text=True)
    return None if said.returncode == 0 else said.stderr.strip() + " (build it in the manylinux_2_28 container)"


def _verify_binary_matches_plat(path: pathlib.Path, plat: str, library: bool = False) -> None:
    """RuntimeError unless the file is a released program (or library) for this platform's machine and its oldest system."""
    data = path.read_bytes()
    if not 0 < len(data) <= MAX_STRIPPED_BYTES:
        raise RuntimeError(f"{path} has {len(data)} bytes, not 1 to {MAX_STRIPPED_BYTES}: it isn't a stripped release from tools/release.sh")
    try:
        problem = _mach_o_problem(data, library) if plat.startswith("macosx") else _elf_problem(path, data, plat, library)
    except struct.error:
        problem = "it is cut short"
    if problem:
        raise RuntimeError(f"{path} can't go into a {plat} wheel: {problem}")


class CustomBuildHook(BuildHookInterface):
    """Sets py3-none-<plat> wheel tag and force-includes the verified gpstiles program and library."""

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self._stage_dir: str | None = None

    def _released_file(self, variable: str, what: str) -> pathlib.Path:
        value = os.environ.get(variable)
        if not value:
            raise RuntimeError(f"{variable} must point to {what} (built via tools/release.sh).")
        # A relative path counts from the caller's folder, or else from the repo's.
        places = [pathlib.Path(value).resolve(), (pathlib.Path(self.root).resolve().parent / value).resolve()]
        for path in places:
            if path.is_file():
                return path
        raise RuntimeError(f"{variable}: no file at {places[0]}")

    def initialize(self, version: str, build_data: dict[str, Any]) -> None:
        if self.target_name != "wheel":
            raise RuntimeError(
                "gpstiles is only packed as wheels that hold its program and library; build with `python -m build --wheel`."
            )
        if version == "editable":  # `pip install -e python`: _binary.py and _lib.py find what `make all lib` has built
            return
        bin_src = self._released_file("GPSTILES_BIN", "a stripped release binary")
        lib_src = self._released_file("GPSTILES_LIB", "the library of the same release")

        plat = os.environ.get("GPSTILES_PLAT") or _default_plat()
        if plat not in VALID_PLATS:
            raise RuntimeError(f"Unsupported GPSTILES_PLAT={plat!r}; expected one of {sorted(VALID_PLATS)}")

        _verify_binary_matches_plat(bin_src, plat)
        _verify_binary_matches_plat(lib_src, plat, library=True)

        build_data["pure_python"] = False
        build_data["tag"] = f"py3-none-{plat}"
        # Stage 0755 copies so wheel extraction always preserves the executable bit cleanly.
        self._stage_dir = tempfile.mkdtemp(prefix="gpstiles-whl-")
        for source, name in ((bin_src, "gpstiles"), (lib_src, "libgpstiles.1.dylib" if plat.startswith("macosx") else "libgpstiles.so.1")):
            staged = pathlib.Path(self._stage_dir) / name
            shutil.copy2(source, staged)
            os.chmod(staged, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP | stat.S_IROTH | stat.S_IXOTH)
            build_data.setdefault("force_include", {})[str(staged)] = f"gpstiles/_bin/{name}"

    def finalize(self, version: str, build_data: dict[str, Any], artifact_path: str) -> None:
        if self._stage_dir:
            shutil.rmtree(self._stage_dir, ignore_errors=True)
            self._stage_dir = None

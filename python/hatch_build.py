"""Hatchling build hook: bundles the pre-built stripped gpstiles binary into a platform-tagged wheel."""
from __future__ import annotations

import os
import pathlib
import platform
import shutil
import stat
import struct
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


def _verify_binary_matches_plat(bin_path: pathlib.Path, plat: str) -> None:
    size = bin_path.stat().st_size
    if size == 0 or size > MAX_STRIPPED_BYTES:
        raise RuntimeError(
            f"gpstiles binary {bin_path} size {size} B exceeds {MAX_STRIPPED_BYTES} B stripped release ceiling "
            "(build a stripped release binary with tools/release.sh, not an unstripped debug/sanitizer build)"
        )
    with bin_path.open("rb") as fh:
        head = fh.read(24)
    if len(head) < 20:
        raise RuntimeError(f"gpstiles binary {bin_path} is truncated ({len(head)} B)")

    if plat == "macosx_13_0_arm64":
        # 64-bit little-endian Mach-O (MH_MAGIC_64 = 0xFEEDFACF, CPU_TYPE_ARM64 = 0x0100000C).
        magic, cputype = struct.unpack_from("<II", head, 0)
        if magic != 0xFEEDFACF or cputype != 0x0100000C:
            raise RuntimeError(
                f"gpstiles binary {bin_path} is not a Mach-O arm64 executable (magic={magic:#x}, cpu={cputype:#x})"
            )
    else:
        # 64-bit little-endian ELF (e_machine: EM_X86_64 = 62, EM_AARCH64 = 183).
        if head[:5] != b"\x7fELF\x02" or head[5] != 1:
            raise RuntimeError(f"gpstiles binary {bin_path} is not a 64-bit little-endian ELF executable")
        (e_machine,) = struct.unpack_from("<H", head, 18)
        want_mach = 62 if plat == "manylinux_2_28_x86_64" else 183
        if e_machine != want_mach:
            raise RuntimeError(
                f"gpstiles binary {bin_path} ELF e_machine={e_machine} does not match {plat} (want {want_mach})"
            )


class CustomBuildHook(BuildHookInterface):
    """Sets py3-none-<plat> wheel tag and force-includes the verified executable gpstiles binary."""

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self._stage_dir: str | None = None

    def initialize(self, version: str, build_data: dict[str, Any]) -> None:
        if self.target_name != "wheel":
            raise RuntimeError(
                "gpstiles ships prebuilt platform wheels only (sdist is not supported in v2.4.0); "
                "build with `python -m build --wheel`."
            )
        bin_env = os.environ.get("GPSTILES_BIN")
        if not bin_env:
            raise RuntimeError(
                "GPSTILES_BIN must point to a stripped release binary (built via tools/release.sh)."
            )
        bin_src = pathlib.Path(bin_env)
        if not bin_src.is_absolute():
            # Resolve relative to caller's cwd or repo root cleanly if possible.
            cand_cwd = bin_src.resolve()
            cand_repo = (pathlib.Path(self.root).resolve().parent / bin_src).resolve()
            bin_src = cand_cwd if cand_cwd.is_file() else cand_repo
        else:
            bin_src = bin_src.resolve()

        if not bin_src.is_file():
            raise RuntimeError(f"gpstiles binary not found at {bin_src}")

        plat = os.environ.get("GPSTILES_PLAT") or _default_plat()
        if plat not in VALID_PLATS:
            raise RuntimeError(f"Unsupported GPSTILES_PLAT={plat!r}; expected one of {sorted(VALID_PLATS)}")

        _verify_binary_matches_plat(bin_src, plat)

        # Stage a 0755 copy so wheel extraction always preserves the executable bit cleanly.
        self._stage_dir = tempfile.mkdtemp(prefix="gpstiles-whl-")
        staged = pathlib.Path(self._stage_dir) / "gpstiles"
        shutil.copy2(bin_src, staged)
        os.chmod(staged, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP | stat.S_IROTH | stat.S_IXOTH)

        build_data["pure_python"] = False
        build_data["tag"] = f"py3-none-{plat}"
        build_data.setdefault("force_include", {})[str(staged)] = "gpstiles/_bin/gpstiles"

    def finalize(self, version: str, build_data: dict[str, Any], artifact_path: str) -> None:
        if self._stage_dir:
            shutil.rmtree(self._stage_dir, ignore_errors=True)
            self._stage_dir = None

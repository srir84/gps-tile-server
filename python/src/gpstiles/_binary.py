"""Locates and invokes the bundled stripped gpstiles binary and parses CLI summaries."""
from __future__ import annotations

from dataclasses import dataclass, field
import os
import pathlib
import re
import subprocess
from typing import Sequence


class GpstilesError(RuntimeError):
    """Raised when the underlying gpstiles binary fails or a stream/protocol check fails."""

    def __init__(
        self,
        message: str,
        *,
        returncode: int | None = None,
        stderr: str = "",
        stdout: str = "",
        cmd: Sequence[str] | None = None,
    ) -> None:
        super().__init__(message)
        self.returncode = returncode
        self.stderr = stderr
        self.stdout = stdout
        self.cmd = tuple(cmd) if cmd is not None else ()


@dataclass(frozen=True)
class ImportStats:
    """Exact row accounting printed by `gpstiles import`."""

    rows: int
    imported: int
    skipped_zero: int
    skipped_out_of_range: int
    skipped_malformed: int
    # For each column of values, how many of the imported points have none, or one that was "unreadable", "outside" of the range or "rounded"
    columns: dict[str, dict[str, int]] = field(default_factory=dict, hash=False)


_STATS_RE = re.compile(
    r"rows=(\d+)\s+imported=(\d+)\s+skipped_zero=(\d+)\s+"
    r"skipped_out_of_range=(\d+)\s+skipped_malformed=(\d+)"
)


def built_here(name: str) -> pathlib.Path | None:
    """What `make all lib` has built, if this package lies in the repo's own folder (`pip install -e python`)."""
    above = pathlib.Path(__file__).resolve().parents
    if len(above) < 4:
        return None
    path = above[3] / "build" / name
    return path if (above[3] / "include" / "gpstiles.h").is_file() and path.is_file() else None


def find_binary() -> pathlib.Path:
    """The path of the gpstiles program: `GPSTILES_BIN`, the one inside this package, or the one built in the repo around it."""
    override = os.environ.get("GPSTILES_BIN")
    if override:
        p = pathlib.Path(override).resolve()
        if not p.is_file():
            raise GpstilesError(f"GPSTILES_BIN does not exist: {p}")
        if not os.access(p, os.X_OK):
            raise GpstilesError(f"GPSTILES_BIN is not executable: {p}")
        return p

    bundled = pathlib.Path(__file__).resolve().parent / "_bin" / "gpstiles"
    if bundled.is_file():
        if not os.access(bundled, os.X_OK):
            raise GpstilesError(f"bundled gpstiles binary is not executable: {bundled}")
        return bundled
    built = built_here("gpstiles")
    if built is not None:
        return built

    raise GpstilesError(
        "gpstiles binary not found inside package (_bin/gpstiles). "
        "Install a platform wheel or set GPSTILES_BIN=/path/to/gpstiles."
    )


def run_cli(args: Sequence[str], *, check: bool = True) -> subprocess.CompletedProcess[str]:
    """Run the gpstiles CLI with text output and raise GpstilesError on non-zero exit."""
    cmd = [str(find_binary()), *args]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if check and res.returncode != 0:
        detail = (res.stderr or res.stdout).strip() or f"exit code {res.returncode}"
        raise GpstilesError(
            f"gpstiles {' '.join(args[:2])} failed ({res.returncode}): {detail}",
            returncode=res.returncode,
            stderr=res.stderr,
            stdout=res.stdout,
            cmd=cmd,
        )
    return res


def binary_version() -> str:
    """Return the version string reported by `gpstiles --version` (without the leading 'gpstiles ')."""
    out = run_cli(["--version"]).stdout.strip()
    return out.split(" ", 1)[1] if out.startswith("gpstiles ") else out


def parse_import_stats(stdout: str) -> ImportStats:
    """Parse the stdout summary line produced by `gpstiles import`."""
    m = _STATS_RE.search(stdout)
    if m is None:
        raise GpstilesError(f"unexpected gpstiles import output: {stdout!r}", stdout=stdout)
    return ImportStats(
        rows=int(m.group(1)),
        imported=int(m.group(2)),
        skipped_zero=int(m.group(3)),
        skipped_out_of_range=int(m.group(4)),
        skipped_malformed=int(m.group(5)),
        columns={
            name: {what: int(n) for what, n in re.findall(r"(\w+)=(\d+)", rest)}
            for name, rest in re.findall(r"^column=(\w+) (.*)$", stdout, re.MULTILINE)
        },
    )

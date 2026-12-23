"""Append DuckDB's unsigned C extension metadata to a freshly linked native library."""
import platform
import sys
from pathlib import Path


def footer(version):
    system = {"Darwin": "osx", "Linux": "linux"}[platform.system()]
    cpu = {"arm64": "arm64", "aarch64": "arm64", "x86_64": "amd64"}[platform.machine()]
    fields = ("4", f"{system}_{cpu}", "v1.2.0", version, "C_STRUCT", "", "", "")
    # Custom section, LEB128 lengths 531 (name and payload) and 512 (payload).
    header = b"\x00\x93\x04\x10duckdb_signature\x80\x04"
    return header + b"".join(s.encode("ascii")[:32].ljust(32, b"\0") for s in reversed(fields)) + bytes(256)


if __name__ == "__main__":
    with Path(sys.argv[1]).open("ab") as file:
        file.write(footer(sys.argv[2]))

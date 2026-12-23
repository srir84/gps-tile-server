"""The browser reader's C sources (step 36), looked at by the normal compiler. `make wasm` needs Emscripten or Docker, so
`make check` doesn't build it; GitHub does, and tries it in a browser."""
import os
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[2]


def test_the_browser_reader_compiles():
    """catches: something that only the program sees, used in code that the browser reader has too: `make check` was green and
    `make wasm` failed (MANIFEST_RETRY, step 43)"""
    says = {k: v.split() for k, v in re.findall(r"^(WARN|WASM_SRC) *:= *(.*)$", (ROOT / "Makefile").read_text(encoding="utf-8"), re.M)}
    assert "-Werror" in says["WARN"] and "src/manifest.c" in says["WASM_SRC"] and "wasm/gpsw.c" in says["WASM_SRC"], says
    version_h = pathlib.Path(os.environ["GPSTILES_BIN"]).resolve().parent / "gen"
    r = subprocess.run(["cc", *says["WARN"], "-fsyntax-only", "-DGPSTILES_WASM", "-D_POSIX_C_SOURCE=200809L", "-D_FILE_OFFSET_BITS=64", "-Isrc",
                        f"-I{version_h}", *says["WASM_SRC"]], cwd=ROOT, capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, r.stderr[-3000:]

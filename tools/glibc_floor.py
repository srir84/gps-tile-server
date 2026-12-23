"""glibc_floor.py MAX VERSION FILE...: the newest glibc that Linux programs and libraries need, printed as GLIBC_2.x. Fails if it
is newer than MAX, or if they need something else that only a newer glibc has (tools/release.sh, tools/release-lib.sh,
python/hatch_build.py)."""
import os
import re
import subprocess
import sys


def tool(*command):
    out = subprocess.run(command, env={**os.environ, "LC_ALL": "C"}, stdout=subprocess.PIPE, text=True)
    if out.returncode != 0:
        sys.exit(f"{' '.join(command)} failed")
    return out.stdout


def main():
    if len(sys.argv) < 4:
        sys.exit("usage: glibc_floor.py MAX VERSION FILE...")
    text, version, files = sys.argv[1], sys.argv[2], sys.argv[3:]
    most = tuple(int(x) for x in text.split("."))
    cap = (2, 28) if version != "test" else (2, 39)
    if most > cap:
        sys.exit(f"RELEASE_MAX_GLIBC={text} exceeds allowed ceiling {cap[0]}.{cap[1]} for {version}")
    newest = (0,)
    for file in files:
        versions, dynamic = tool("readelf", "-V", file), tool("readelf", "-d", file)
        found = [tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_([0-9]+(?:\.[0-9]+)+)", tool("objdump", "-T", file) + versions)]
        if not found:
            sys.exit(f"no GLIBC_ symbol versions found in {file}")
        need = ".".join(map(str, max(found)))
        if max(found) > most:
            sys.exit(f"{file} requires GLIBC_{need} (> {text} floor)")
        if "GLIBC_PRIVATE" in versions:
            sys.exit(f"{file} requires GLIBC_PRIVATE: functions that every glibc may change")
        abi = re.findall(r"GLIBC_ABI_[A-Za-z0-9_]+", versions) or re.findall(r"\((?:RELR|RELRSZ|RELRENT)\)", dynamic)
        if most < (2, 36) and abi:
            sys.exit(f"{file} requires post-2.35 glibc ABI/RELR ({', '.join(abi)}) incompatible with <= {text}")
        newest = max(newest, max(found))
    print("GLIBC_" + ".".join(map(str, newest)))


main()

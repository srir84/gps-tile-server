#!/bin/bash
# size-gate.sh: enforces the stripped gpstiles binary ceiling (<= 512 KiB), an optional cap on growth over a baseline, and
# a minimum of room: bytes of code and constants that can still be added, wherever they go, before the file passes the
# ceiling. That is less than the free bytes, because parts of the file start on a new page (64 KiB on Linux AArch64, 16 KiB
# on macOS, 4 KiB on x86-64). On Linux a pointer in a constant table takes 32 of these bytes: 8, and 24 to relocate it.
# On macOS the first writable static that starts non-zero costs a whole page on top, so "plan" refuses one.
# Usage: tools/size-gate.sh --candidate PATH [--baseline PATH] [--max-bytes 524288] [--max-delta N]
#                           [--min-gap N|plan] [--min-arm64-gap N (AArch64 only)] [--label NAME] [--summary-file PATH]
# "plan" is the room the steps still to come need on that platform: ROOM_PLAN below, from docs/SIZE-LEDGER.md. Each step
# lowers it by what it was allowed to add.
set -eu

candidate=""
baseline=""
max_bytes=524288
max_delta=""
min_arm64_gap=""
min_gap=""
label=""
summary_file="${GITHUB_STEP_SUMMARY:-}"

die() {
    echo "size-gate: $*" >&2
    exit 1
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --candidate)      [ "$#" -ge 2 ] || die "missing value for --candidate"; candidate=$2; shift 2 ;;
        --baseline)       [ "$#" -ge 2 ] || die "missing value for --baseline"; baseline=$2; shift 2 ;;
        --max-bytes)      [ "$#" -ge 2 ] || die "missing value for --max-bytes"; max_bytes=$2; shift 2 ;;
        --max-delta)      [ "$#" -ge 2 ] || die "missing value for --max-delta"; max_delta=$2; shift 2 ;;
        --min-arm64-gap)  [ "$#" -ge 2 ] || die "missing value for --min-arm64-gap"; min_arm64_gap=$2; shift 2 ;;
        --min-gap)        [ "$#" -ge 2 ] || die "missing value for --min-gap"; min_gap=$2; shift 2 ;;
        --label)          [ "$#" -ge 2 ] || die "missing value for --label"; label=$2; shift 2 ;;
        --summary-file)   [ "$#" -ge 2 ] || die "missing value for --summary-file"; summary_file=$2; shift 2 ;;
        -h|--help)
            sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *) die "unknown argument: $1" ;;
    esac
done

[ -n "$candidate" ] || die "--candidate PATH is required"
[ -f "$candidate" ] || die "candidate not found: $candidate"
if [ -n "$baseline" ] && [ ! -f "$baseline" ]; then
    die "baseline not found: $baseline"
fi
if [ -n "$max_delta" ] && [ -z "$baseline" ]; then
    die "--max-delta requires --baseline"
fi

case "$max_bytes" in
    ''|*[!0-9]*) die "bad --max-bytes '$max_bytes'" ;;
esac
[ "$max_bytes" -gt 0 ] || die "--max-bytes must be > 0"
if [ -n "$max_delta" ]; then
    case "$max_delta" in
        -[0-9]*|[0-9]*) ;;
        *) die "bad --max-delta '$max_delta'" ;;
    esac
    case "${max_delta#-}" in
        ''|*[!0-9]*) die "bad --max-delta '$max_delta'" ;;
    esac
fi
if [ -n "$min_arm64_gap" ]; then
    case "$min_arm64_gap" in
        ''|*[!0-9]*) die "bad --min-arm64-gap '$min_arm64_gap'" ;;
    esac
fi
case "$min_gap" in
    plan) ;;
    *[!0-9]*) die "bad --min-gap '$min_gap'" ;;
esac

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-sizegate.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

PY=${PYTHON:-python3}
"$PY" -I -B - "$work" "$candidate" "$baseline" "$max_bytes" "$max_delta" "$min_arm64_gap" "$label" "$summary_file" "$min_gap" <<'PY'
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile

work = pathlib.Path(sys.argv[1])
cand_in = pathlib.Path(sys.argv[2])
base_in = pathlib.Path(sys.argv[3]) if sys.argv[3] else None
max_bytes = int(sys.argv[4])
max_delta = int(sys.argv[5]) if sys.argv[5] != "" else None
min_arm64_gap = int(sys.argv[6]) if sys.argv[6] != "" else None
label = sys.argv[7] or cand_in.name
summary_path = pathlib.Path(sys.argv[8]) if sys.argv[8] else None
ROOM_PLAN = {"macOS": 0, "AArch64": 0, "X86-64": 0}
min_gap = sys.argv[9] or None  # a number of bytes, or "plan"


def resolve_binary(src: pathlib.Path, tag: str) -> pathlib.Path:
    if src.name.endswith((".tar.gz", ".tgz")):
        out = work / f"{tag}_gpstiles"
        with tarfile.open(src, "r:gz") as tf:
            matches = [m for m in tf.getmembers() if m.isfile() and pathlib.PurePosixPath(m.name).name == "gpstiles"]
            if len(matches) != 1:
                raise SystemExit(f"size-gate: expected 1 gpstiles binary in {src}, found {len(matches)}")
            m = matches[0]
            if ".." in pathlib.PurePosixPath(m.name).parts:
                raise SystemExit(f"size-gate: unsafe member path {m.name} in {src}")
            with tf.extractfile(m) as fh:
                out.write_bytes(fh.read())
        return out
    return src


def room(headroom: int, spare: list, page: int) -> int:
    """Bytes that can be added without passing the ceiling, wherever they go. `spare` holds the unused bytes at each place
    where the next part of the file starts on a new page. Adding to one part can leave up to a page minus one unused there."""
    if headroom < 0:
        return headroom
    return max(min([*spare, headroom]), headroom - sum(page - 1 - s for s in spare))


def inspect_elf(bin_path: pathlib.Path, size_bytes: int, ceiling: int):
    if bin_path.read_bytes()[:4] != b"\x7fELF":
        return None
    if shutil.which("readelf") is None:
        return {"is_elf": True, "uninspected": "missing readelf", "machine": "unknown", "loads": []}
    c_env = {**os.environ, "LC_ALL": "C"}
    hdr = subprocess.check_output(["readelf", "-h", str(bin_path)], text=True, env=c_env)
    m_mach = re.search(r"Machine:\s*(.+)", hdr)
    machine = m_mach.group(1).strip() if m_mach else "unknown"
    ph = subprocess.check_output(["readelf", "-lW", str(bin_path)], text=True, env=c_env)
    loads, relro = [], None
    for ln in ph.splitlines():
        s = ln.strip()
        if s.startswith("GNU_RELRO "):
            relro = [int(x, 16) for x in s.split()[1:6]]  # offset, vaddr, paddr, bytes in the file, bytes in memory
        if not s.startswith("LOAD "):
            continue
        parts = s.split()
        # Type Offset VirtAddr PhysAddr FileSiz MemSiz Flg... Align
        if len(parts) < 8:
            continue
        off = int(parts[1], 16)
        vaddr = int(parts[2], 16)
        filesz = int(parts[4], 16)
        memsz = int(parts[5], 16)
        align = int(parts[-1], 16)
        flg = " ".join(parts[6:-1])
        loads.append({"off": off, "vaddr": vaddr, "filesz": filesz, "memsz": memsz, "flg": flg, "align": align})

    info = {"is_elf": True, "machine": machine, "loads": loads}
    if machine == "unknown" or not loads:
        info["uninspected"] = "could not parse its ELF headers"
        return info
    page = info["min_align"] = min(seg["align"] for seg in loads)
    spare = []
    # tools/release.sh pads in memory: in the file each part starts right after the one before it, wherever that is in a page. In an
    # ordinary file the code begins and ends on a page. So if it doesn't, no part is padded up to one, also if it starts there by chance.
    packed_code = any(
        ("E" in cur["flg"]) != ("E" in nxt["flg"]) and "W" not in nxt["flg"] and nxt["off"] % page != 0
        for cur, nxt in zip(loads, loads[1:])
    )
    for cur, nxt in zip(loads, loads[1:]):
        gap = nxt["off"] - (cur["off"] + cur["filesz"])
        # An ordinary file leaves no gap by chance at most before its read-only-after-start data, which then isn't padded in memory.
        by_chance = nxt["off"] % page == 0 or (relro is not None and relro[0] == nxt["off"] and relro[4] <= relro[3])
        if gap >= 128 or (by_chance and not packed_code):
            spare.append(gap % page)
    info["packed"] = not spare
    # Whatever grows can also move each later section to its next aligned address.
    sections = subprocess.check_output(["readelf", "-SW", str(bin_path)], text=True, env=c_env)
    shift = sum(max(0, int(ln.split()[-1]) - 1) for ln in sections.splitlines() if re.match(r"\s*\[ *\d+\]", ln))
    info["ceiling_gap"] = room(ceiling - size_bytes - shift, spare, page)
    # The rules the kernel loads by, for every page size that Linux uses on this processor.
    pages = (4096, 16384, 65536) if "AArch64" in machine else (page,)
    for page in pages:
        ends = 0
        for seg in loads:
            if (seg["off"] - seg["vaddr"]) % page or seg["vaddr"] // page * page < ends:
                info["unloadable"] = f"LOAD at {hex(seg['vaddr'])} can't be mapped with {page // 1024} KiB pages"
            ends = (seg["vaddr"] + seg["memsz"] + page - 1) // page * page
    if relro is None:
        info["unprotected"] = "the data that is read-only after start isn't protected: there is no GNU_RELRO"
    elif (relro[1] + relro[4]) % pages[-1]:
        info["unprotected"] = f"the read-only-after-start data doesn't end on a {pages[-1] // 1024} KiB page: some kernels would leave it writable"
    return info


def inspect_macho(bin_path: pathlib.Path, size_bytes: int, ceiling: int):
    """The same for a 64-bit Mach-O program, read from its load commands (no otool needed)."""
    data = bin_path.read_bytes()
    if data[:4] != b"\xcf\xfa\xed\xfe":
        return None
    ncmds, cmd_bytes = struct.unpack_from("<II", data, 16)
    page, at, spare, data_file_bytes = 16384, 32, {}, 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, at)
        if cmd == 0x19:  # LC_SEGMENT_64, followed by its sections (80 bytes each)
            name = data[at + 8 : at + 24].rstrip(b"\0").decode()
            fileoff, filesize = struct.unpack_from("<QQ", data, at + 40)
            if name == "__DATA":
                data_file_bytes = filesize
            if filesize > 0 and name != "__LINKEDIT":  # that one isn't rounded to a page
                end = 32 + cmd_bytes + 32 if fileoff == 0 else 0  # the linker keeps 32 bytes free after the commands
                for k in range(struct.unpack_from("<I", data, at + 64)[0]):
                    sect = at + 72 + 80 * k
                    align = 1 << struct.unpack_from("<I", data, sect + 52)[0]
                    if data[sect + 64] in (1, 12, 18):  # filled with zeros at start: not in the file
                        continue
                    end = -(-end // align) * align + struct.unpack_from("<Q", data, sect + 40)[0]
                    end += align - 1  # what goes before it can move it by this much more than its own size
                spare[name] = max(0, filesize - end)
        at += size
    # Every added page of the file also adds to __LINKEDIT: 32 bytes of signature per 4 KiB, and a byte or two per function.
    headroom = ceiling - size_bytes
    return {
        "text_spare": spare["__TEXT"],
        "ceiling_gap": headroom if headroom < 0 else room(headroom, list(spare.values()), page) * 64 // 65,
        "data_file_bytes": data_file_bytes,
    }


def section_summary(bin_path: pathlib.Path) -> str:
    if shutil.which("size") is None:
        return ""
    c_env = {**os.environ, "LC_ALL": "C"}
    magic = bin_path.read_bytes()[:4]
    if magic == b"\x7fELF":
        r = subprocess.run(["size", "-A", str(bin_path)], capture_output=True, text=True, env=c_env)
        if r.returncode != 0:
            return ""
        keep = []
        for ln in r.stdout.splitlines():
            p = ln.split()
            if p and p[0] in (".text", ".rodata", ".eh_frame", ".data.rel.ro", ".data", ".bss", "Total"):
                keep.append(f"{p[0]}={p[1]}")
        return " ".join(keep)
    if sys.platform == "darwin" and magic in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xca\xfe\xba\xbe"):
        r = subprocess.run(["size", "-m", str(bin_path)], capture_output=True, text=True, env=c_env)
        if r.returncode != 0:
            return ""
        keep = []
        for ln in r.stdout.splitlines():
            m = re.match(r"Segment (__TEXT|__DATA_CONST|__DATA|__LINKEDIT):\s+(\d+)", ln.strip())
            if m:
                keep.append(f"{m.group(1)}={m.group(2)}")
        return " ".join(keep)
    return ""


cand_bin = resolve_binary(cand_in, "cand")
cand_bytes = cand_bin.stat().st_size
if cand_bytes <= 0:
    raise SystemExit(f"size-gate: empty candidate binary {cand_in}")

base_bytes = None
delta = None
if base_in is not None:
    base_bin = resolve_binary(base_in, "base")
    base_bytes = base_bin.stat().st_size
    delta = cand_bytes - base_bytes

headroom = max_bytes - cand_bytes
elf = inspect_elf(cand_bin, cand_bytes, max_bytes)
macho = inspect_macho(cand_bin, cand_bytes, max_bytes)
secs = section_summary(cand_bin)

errors = []
warnings = []

if cand_bytes > max_bytes:
    errors.append(f"stripped size {cand_bytes:,} B exceeds {max_bytes:,} B ceiling by +{cand_bytes - max_bytes:,} B")

if max_delta is not None and delta is not None and delta > max_delta:
    errors.append(f"delta {delta:+,} B (baseline {base_bytes:,} B -> {cand_bytes:,} B) exceeds +{max_delta:,} B cap")

gap, gap_str = None, "n/a"
if elf and elf.get("uninspected"):
    reason = elf["uninspected"]
    if min_arm64_gap is not None or min_gap is not None:
        errors.append(f"ELF binary cannot be inspected ({reason}) while a minimum of room is required")
    else:
        warnings.append(f"ELF binary not inspected ({reason})")
elif elf:
    gap = elf["ceiling_gap"]
    loads = f"{len(elf['loads'])} LOAD segments"
    gap_str = f"{loads}, no padding in the file" if elf["packed"] else f"{loads} on {elf['min_align'] // 1024} KiB pages"
    errors += [elf[k] for k in ("unloadable", "unprotected") if k in elf]
    if "AArch64" in elf["machine"]:
        if elf["min_align"] < 65536:
            errors.append(f"AArch64 ELF LOAD alignment {hex(elf['min_align'])} < 0x10000")
        if min_arm64_gap is not None and gap < min_arm64_gap:
            errors.append(f"AArch64 room of {gap:,} B < required {min_arm64_gap:,} B")
elif macho:
    gap = macho["ceiling_gap"]
    gap_str = f"16 KiB pages, {macho['text_spare']:,} B free in the last code page"
    if macho["data_file_bytes"] > 0:  # one non-zero static costs a whole page (step 40)
        (errors if min_gap == "plan" else warnings).append(
            f"__DATA takes {macho['data_file_bytes']:,} B of the file: some writable static starts non-zero (or is _Thread_local)")
if gap is not None:
    gap_str = f"ceiling_gap={gap:,} B ({gap_str})"
    if min_gap == "plan":
        platform = "macOS" if macho else next((k for k in ROOM_PLAN if k in elf["machine"]), None)
        min_gap = ROOM_PLAN.get(platform)
        if min_gap is None:
            errors.append(f"no planned room for {elf['machine']}")
    if min_gap is not None and gap < int(min_gap):
        errors.append(f"room of {gap:,} B < required {int(min_gap):,} B")
    elif gap < 8192:
        warnings.append(f"room of {gap:,} B is less than 8,192 B")
elif min_gap is not None and not elf:
    errors.append("--min-gap needs an ELF or 64-bit Mach-O program")

status = "FAIL" if errors else "PASS"
delta_s = f"{delta:+,} B" if delta is not None else "n/a"
print(
    f"size-gate [{status}] {label}: stripped={cand_bytes:,} B / {max_bytes:,} B "
    f"(headroom={headroom:+,} B, delta={delta_s}, {gap_str})"
)
if secs:
    print(f"size-gate sections: {secs}")
for w in warnings:
    print(f"size-gate WARNING: {w}", file=sys.stderr)
for e in errors:
    print(f"size-gate ERROR: {e}", file=sys.stderr)

if summary_path is not None:
    lines = [
        f"### Binary Size Gate — `{label}` ({status})",
        "",
        "| Metric | Value |",
        "|---|---:|",
        f"| Stripped binary | `{cand_bytes:,} B` (`{cand_bytes / 1024:.1f} KiB`) |",
        f"| Ceiling | `{max_bytes:,} B` (`{max_bytes / 1024:.0f} KiB`) |",
        f"| Headroom | `{headroom:+,} B` |",
    ]
    if base_bytes is not None:
        lines.append(f"| Baseline → Delta | `{base_bytes:,} B` → `{delta:+,} B` |")
    if gap is not None:
        lines.append(f"| Room | `{gap_str}` |")
    if secs:
        lines.append(f"| Sections | `{secs}` |")
    lines.append("")
    summary_path.parent.mkdir(parents=True, exist_ok=True)
    with summary_path.open("a", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")

sys.exit(1 if errors else 0)
PY

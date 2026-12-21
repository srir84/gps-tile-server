#!/bin/bash
# size-gate.sh: enforces the stripped gpstiles binary ceiling (<= 512 KiB), optional baseline delta cap,
# and Linux AArch64 64 KiB ELF LOAD alignment cliff check across release tarballs or binaries.
# Usage: tools/size-gate.sh --candidate PATH [--baseline PATH] [--max-bytes 524288] [--max-delta N]
#                           [--min-arm64-gap N] [--label NAME] [--summary-file PATH]
set -eu

candidate=""
baseline=""
max_bytes=524288
max_delta=""
min_arm64_gap=""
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
        --label)          [ "$#" -ge 2 ] || die "missing value for --label"; label=$2; shift 2 ;;
        --summary-file)   [ "$#" -ge 2 ] || die "missing value for --summary-file"; summary_file=$2; shift 2 ;;
        -h|--help)
            sed -n '2,5p' "$0" | sed 's/^# \{0,1\}//'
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

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-sizegate.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

PY=${PYTHON:-python3}
"$PY" -I -B - "$work" "$candidate" "$baseline" "$max_bytes" "$max_delta" "$min_arm64_gap" "$label" "$summary_file" <<'PY'
import os
import pathlib
import re
import shutil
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
    loads = []
    for ln in ph.splitlines():
        s = ln.strip()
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
    if machine == "unknown":
        info["uninspected"] = "could not parse ELF Machine header"
    elif "AArch64" in machine and loads:
        min_align = min(seg["align"] for seg in loads)
        info["min_align"] = min_align
        headroom = ceiling - size_bytes
        if len(loads) == 1:
            next_step_gap = max(0, headroom)
            ceiling_gap = headroom
        else:
            step_gaps = [nxt["off"] - (cur["off"] + cur["filesz"]) for cur, nxt in zip(loads, loads[1:])]
            next_step_gap = min(step_gaps)
            if headroom < 0:
                ceiling_gap = headroom
            else:
                extra_steps = headroom // 65536
                # For 2-LOAD layouts, one boundary exists; for N>2 LOADs (e.g. 4-LOAD separate-code),
                # simultaneous growth across N-1 boundaries can trigger N-1 64 KiB jumps at once.
                boundaries = len(loads) - 1
                safe_extra = extra_steps // boundaries
                # Clamp to total file headroom so tail/.data growth is never overstated.
                ceiling_gap = min(next_step_gap + safe_extra * 65536, headroom)
        info["next_step_gap"] = next_step_gap
        info["ceiling_gap"] = ceiling_gap
    return info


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
secs = section_summary(cand_bin)

errors = []
warnings = []

if cand_bytes > max_bytes:
    errors.append(f"stripped size {cand_bytes:,} B exceeds {max_bytes:,} B ceiling by +{cand_bytes - max_bytes:,} B")

if max_delta is not None and delta is not None and delta > max_delta:
    errors.append(f"delta {delta:+,} B (baseline {base_bytes:,} B -> {cand_bytes:,} B) exceeds +{max_delta:,} B cap")

arm64_str = "n/a"
if elf and elf.get("uninspected"):
    reason = elf["uninspected"]
    if min_arm64_gap is not None:
        errors.append(f"ELF binary cannot be inspected ({reason}) while --min-arm64-gap is required")
    else:
        warnings.append(f"ELF binary not inspected ({reason})")
elif elf and "AArch64" in elf.get("machine", ""):
    if elf.get("min_align", 0) < 65536:
        errors.append(f"AArch64 ELF LOAD alignment {hex(elf.get('min_align', 0))} < 0x10000")
    if len(elf.get("loads", [])) > 2:
        warnings.append(f"AArch64 ELF has {len(elf['loads'])} LOAD segments (expected 2; simultaneous segment growth divides 64 KiB steps)")
    cgap = elf.get("ceiling_gap", 0)
    ngap = elf.get("next_step_gap", 0)
    arm64_str = f"ceiling_gap={cgap:,} B (next_64k_step_gap={ngap:,} B, loads={len(elf['loads'])})"
    if min_arm64_gap is not None and cgap < min_arm64_gap:
        errors.append(f"AArch64 ceiling gap {cgap:,} B < required {min_arm64_gap:,} B before 64 KiB cliff")
    elif cgap < 8192:
        warnings.append(f"AArch64 ceiling gap {cgap:,} B < 8,192 B warning threshold")

status = "FAIL" if errors else "PASS"
delta_s = f"{delta:+,} B" if delta is not None else "n/a"
print(
    f"size-gate [{status}] {label}: stripped={cand_bytes:,} B / {max_bytes:,} B "
    f"(headroom={headroom:+,} B, delta={delta_s}, arm64={arm64_str})"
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
    if arm64_str != "n/a":
        lines.append(f"| ARM64 64 KiB cliff | `{arm64_str}` |")
    if secs:
        lines.append(f"| Sections | `{secs}` |")
    lines.append("")
    summary_path.parent.mkdir(parents=True, exist_ok=True)
    with summary_path.open("a", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")

sys.exit(1 if errors else 0)
PY

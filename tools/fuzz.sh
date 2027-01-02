#!/bin/bash
# tools/fuzz.sh: build, smoke-test, soak (>= 24.0 real measured CPU-hours), and coverage-preserving
# merge-minimize the 9 Clang libFuzzer targets with CRC-repairing custom mutators (DESIGN §12.9, TESTING §9).
# Usage:
#   bash tools/fuzz.sh build [extra_cflags...]
#   bash tools/fuzz.sh smoke [seconds_per_target]
#   bash tools/fuzz.sh soak [target_cpu_hours] [at_once]  # default 24.0 real measured CPU-hours (>= 86,400 CPU-s); at_once:
#                                                   # no more than so many of the 15 workers at a time, to leave processors for others
#   bash tools/fuzz.sh soak-wall <wall_seconds> [at_once]  # short fixed-wall dry-run check
#   bash tools/fuzz.sh merge <work_corpus_dir> <dest_corpus_dir>
#   bash tools/fuzz.sh evidence                     # the hash that a soak's evidence is bound to
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

pick_fuzz_cc() {
    if [ -n "${FUZZ_CC:-}" ]; then
        echo "$FUZZ_CC"
        return 0
    fi
    if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
        echo /opt/homebrew/opt/llvm/bin/clang
        return 0
    fi
    if [ -x /usr/local/opt/llvm/bin/clang ]; then
        echo /usr/local/opt/llvm/bin/clang
        return 0
    fi
    if command -v clang >/dev/null 2>&1; then
        echo clang
        return 0
    fi
    return 1
}

compute_source_sha256() {
    LC_ALL=C sh -c 'cat src/*.c src/*.h 2>/dev/null' | (sha256sum 2>/dev/null || shasum -a 256) | awk '{print $1}'
}

# Evidence hash covers production C sources, the browser reader's, ALL fuzz targets/mutators/oracles, fuzz.sh build
# flags, and embedded www/ assets so any change to either target or fuzzer invalidates stale soak evidence!
compute_evidence_sha256() {
    python3 -I -B - <<'PY'
import glob, hashlib
files = sorted(set(
    glob.glob("src/*.c") + glob.glob("src/*.h") +
    glob.glob("tests/fuzz/*.c") + glob.glob("tests/fuzz/*.h") +
    glob.glob("wasm/*.c") + glob.glob("wasm/*.h") + ["tests/wasm/remote_host.h"] +
    ["tools/fuzz.sh", "www/index.html", "www/app.css", "www/app.js", "www/unpack.js"]
))
h = hashlib.sha256()
for p in files:
    h.update(p.encode("utf-8") + b"\0")
    with open(p, "rb") as f:
        h.update(f.read())
    h.update(b"\0")
print(h.hexdigest())
PY
}

FUZZ_CC="$(pick_fuzz_cc)" || { echo "fuzz.sh: no Clang with libFuzzer found" >&2; exit 2; }
OUT_DIR="${FUZZ_OUT_DIR:-build/fuzz}"
ALL_TARGETS=(for64 gpt2 wm http import counts manifest zones sidecar)
WASM_SRC="$(sed -n 's/^WASM_SRC *:= *//p' Makefile)" # the sidecar's target reads files with the browser reader

build_targets_into() {
    local dest="$1"
    local target_list="$2"
    shift 2 || true
    local extra_flags="${*:-}"
    mkdir -p "$dest/obj/src" "$dest/obj/fuzz" "$dest/gen"

    local rhash
    rhash="$(compute_source_sha256)"
    printf '#define GPSTILES_VERSION "1.1.0-fuzz"\n#define GPSTILES_RENDER_SRC_HASH "%s"\n' "$rhash" > "$dest/gen/version.h"
    PYTHON="${PYTHON:-python3}" sh tools/embed.sh www/index.html www/app.css www/app.js www/unpack.js www/leaflet/leaflet.css www/leaflet/leaflet.js > "$dest/gen/www.c"

    local flags="-std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O1 -g -fno-omit-frame-pointer -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -D_FILE_OFFSET_BITS=64 -DGPSTILES_LIBFUZZER -pthread -Isrc -Itests -Itests/fuzz -I$dest/gen $extra_flags"

    local lib_objs=()
    for src in src/*.c; do
        [ "$src" = "src/main.c" ] && continue
        local base
        base="$(basename "$src" .c)"
        local obj="$dest/obj/src/${base}.o"
        "$FUZZ_CC" $flags -c -o "$obj" "$src"
        lib_objs+=("$obj")
    done
    "$FUZZ_CC" $flags -c -o "$dest/obj/www.o" "$dest/gen/www.c"
    lib_objs+=("$dest/obj/www.o")

    local wasm_objs=() as_wasm="-DGPSTILES_WASM -D_POSIX_C_SOURCE=200809L"
    if [[ " $target_list " == *" sidecar "* ]]; then
        mkdir -p "$dest/obj/wasm"
        for src in $WASM_SRC; do
            local obj="$dest/obj/wasm/$(basename "$src" .c).o"
            "$FUZZ_CC" $flags $as_wasm -c -o "$obj" "$src"
            wasm_objs+=("$obj")
        done
    fi

    local count=0
    for t in $target_list; do
        local fsrc="tests/fuzz/fuzz_${t}.c"
        local fbin="$dest/fuzz_${t}" objs=("${lib_objs[@]}") more=""
        if [ "$t" = sidecar ]; then
            objs=("${wasm_objs[@]}")
            more="$as_wasm"
        fi
        "$FUZZ_CC" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O1 -g -fno-omit-frame-pointer \
            -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -D_FILE_OFFSET_BITS=64 -DGPSTILES_LIBFUZZER \
            -pthread -Isrc -Itests -Itests/fuzz -I"$dest/gen" $extra_flags $more \
            -o "$fbin" "$fsrc" "${objs[@]}" -lm -lz
        count=$((count + 1))
    done
    echo "fuzz.sh: built ${count} libFuzzer target(s) in $dest using $FUZZ_CC ($extra_flags)"
}

run_smoke() {
    local secs="${1:-10}"
    build_targets_into "$OUT_DIR" "${ALL_TARGETS[*]}"
    local work="$OUT_DIR/smoke_corpus"
    rm -rf "$work"
    cp -R tests/fuzz/corpus "$work"
    local lsan="0"
    if [ "$(uname -s)" != "Darwin" ]; then
        lsan="1"
    fi
    for t in "${ALL_TARGETS[@]}"; do
        echo "=== fuzz smoke: $t (${secs}s, detect_leaks=${lsan}) ==="
        local log="$OUT_DIR/smoke_${t}.log"
        local max_len=65536
        [ "$t" = "http" ] && max_len=16384
        [ "$t" = "import" ] && max_len=16384
        ASAN_OPTIONS="detect_leaks=${lsan}:halt_on_error=1" \
        UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
        "$OUT_DIR/fuzz_${t}" "$work/$t" \
            -max_total_time="$secs" \
            -max_len="$max_len" \
            -timeout=10 \
            -rss_limit_mb=2048 \
            -artifact_prefix="$OUT_DIR/crash_${t}_" \
            -print_final_stats=1 >"$log" 2>&1 || {
                echo "FUZZ SMOKE FAILED on $t:" >&2
                tail -n 60 "$log" >&2
                exit 1
            }
        grep -E 'stat::number_of_executed_units|stat::average_exec_per_sec|stat::peak_rss_mb|DONE' "$log" | tail -n 5
    done
    echo "fuzz.sh: all ${#ALL_TARGETS[@]} libFuzzer smoke runs passed (0 crashes/hangs/mismatches)"
}

run_soak_impl() {
    local mode="$1"      # "cpu_hours" or "wall_sec"
    local val="$2"
    local at_once="${3:-15}"
    case "$at_once" in *[!0-9]* | 0*) echo "fuzz.sh: at_once is a whole number from 1 on, not '$at_once'" >&2; exit 2 ;; esac
    build_targets_into "$OUT_DIR" "${ALL_TARGETS[*]}"
    build_targets_into "${OUT_DIR}_small" "gpt2" "-DGPT2_SINGLE_PASS_MAX_BYTES=256 -DWM_SINGLE_PASS_MAX_META=256 -DGPT2_STAGE_SIZE=256 -DWM_OPEN_STAGE_SIZE=256 -DWM_TELL_MOST=2"

    local rhash ehash git_head
    rhash="$(compute_source_sha256)"
    ehash="$(compute_evidence_sha256)"
    git_head="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"

    local work="$OUT_DIR/soak_corpus"
    local logs="$OUT_DIR/soak_logs"
    if [ -d "$logs" ] && [ -f "$logs/soak_summary.json" ]; then
        local stamp
        stamp="$(date -u +%Y%m%dT%H%M%SZ)"
        mv "$logs" "${logs}.prev.${stamp}"
    fi
    rm -rf "$work" "$logs"
    mkdir -p "$work" "$logs"
    cp -R tests/fuzz/corpus/* "$work/"

    # Launch 15 independent libFuzzer workers (up to 1 per core: ~98% CPU efficiency on Apple Silicon with 14 or more), or no
    # more than at_once at a time, and run rounds until measured process CPU-time (ru_utime + ru_stime via os.wait4) meets target!
    python3 -I -B - "$OUT_DIR" "${OUT_DIR}_small" "$work" "$logs" "$mode" "$val" "$rhash" "$ehash" "$git_head" "$at_once" <<'PY'
import glob, json, math, os, re, signal, subprocess, sys, time, zlib

out_dir, small_dir, work_dir, log_dir, mode, val_s, rhash, ehash, git_head, at_once = sys.argv[1:11]
val, at_once = float(val_s), int(at_once)

plan = [
    ("gpt2",       out_dir,   2, 65536),
    ("gpt2_small", small_dir, 2, 65536),
    ("wm",         out_dir,   2, 65536),
    ("for64",      out_dir,   1, 65536),
    ("http",       out_dir,   1, 16384),
    ("import",     out_dir,   1, 16384),
    ("counts",     out_dir,   1, 65536),
    ("manifest",   out_dir,   1, 65536),
    ("zones",      out_dir,   2, 65536),
    ("sidecar",    out_dir,   2, 65536),
]
total_workers = sum(w for _, _, w, _ in plan)
at_once = min(at_once, total_workers)

env = os.environ.copy()
lsan = "0" if sys.platform == "darwin" else "1"
env["ASAN_OPTIONS"] = f"detect_leaks={lsan}:halt_on_error=1"
env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"

target_cpu_sec = val * 3600.0 if mode == "cpu_hours" else 0.0
stats = {}
failures = []
starved = 0
SLOW_CPU_SEC = 5.0


def finding(prefix, fbin, rc):
    """Whether a worker that has ended has found something: by its exit code and by what it has saved. libFuzzer measures with the
    clock, so on a busy machine any input can take 10 seconds. What it calls late or slow is run again, alone, and only the
    processor's time counts."""
    global starved
    saved = glob.glob(prefix + "*")
    late = [p for p in saved if p[len(prefix):].startswith(("timeout-", "slow-unit-"))]
    for p in late:
        again = subprocess.Popen([fbin, "-runs=1", "-timeout=600", p], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        _, status, used = os.wait4(again.pid, 0)
        again.returncode = os.waitstatus_to_exitcode(status)
        cpu = used.ru_utime + used.ru_stime
        if again.returncode != 0 or cpu > SLOW_CPU_SEC:
            return True
        os.rename(p, os.path.join(log_dir, "starved_" + os.path.basename(p)))
        starved += 1
        print(f"  not slow: {os.path.basename(p)} takes {cpu:.2f} s of the processor's time, with the start", flush=True)
    return len(late) < len(saved) or rc not in (0, 70) or (rc == 70 and not late)  # 70: a timeout


t_start = time.monotonic()
round_idx = 0
worker_sec = 0.0  # how long the workers of the completed rounds ran, added up

while True:
    if mode == "wall_sec":
        wall_secs = max(1, int(round(val)))
    else:
        done_cpu = sum(v["cpu_sec"] for v in stats.values())
        rem_cpu = target_cpu_sec - done_cpu
        if rem_cpu <= 0.0:
            break
        # Estimate how much of a processor a worker gets from completed rounds (or 0.92 initially).
        share = (done_cpu / max(1.0, worker_sec)) if done_cpu > 30.0 else 0.92
        wall_secs = max(15, int(math.ceil((rem_cpu / max(1.0, share * total_workers)) * 1.04)))
        if round_idx == 0 and wall_secs > 10800:
            wall_secs = 10800
    round_idx += 1

    print(
        f"fuzz soak round {round_idx}: {total_workers} workers, {at_once} at a time, for {wall_secs}s wall each "
        f"(mode={mode} val={val_s}, src={rhash[:12]})",
        flush=True,
    )

    procs, remaining = {}, set()
    waiting = [(label, bdir, wi, max_len) for label, bdir, n_workers, max_len in plan for wi in range(n_workers)]
    stopped = False
    while waiting or remaining:
        while waiting and len(remaining) < at_once:
            label, bdir, wi, max_len = waiting.pop(0)
            target = "gpt2" if label == "gpt2_small" else label
            fbin = os.path.join(bdir, f"fuzz_{target}")
            wdir = os.path.join(work_dir, f"{label}_w{wi}")
            os.makedirs(wdir, exist_ok=True)
            seed_dir = os.path.join(work_dir, target)
            log_path = os.path.join(log_dir, f"{label}_w{wi}_r{round_idx}.log")
            art_pfx = os.path.join(log_dir, f"crash_{label}_w{wi}_r{round_idx}_")
            lf = open(log_path, "wb")
            seed = 1000 + (zlib.crc32(f"{label}:{wi}:{round_idx}".encode()) % 900000)
            cmd = [
                fbin, wdir, seed_dir,
                f"-max_total_time={wall_secs}",
                f"-max_len={max_len}",
                "-timeout=10",
                "-rss_limit_mb=2048",
                f"-seed={seed}",
                f"-artifact_prefix={art_pfx}",
                "-print_final_stats=1",
            ]
            p = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT, env=env)
            procs[p.pid] = (p, lf, label, wi, log_path, art_pfx, fbin, time.monotonic())
            remaining.add(p.pid)
        pid, status, rusage = os.wait4(-1, 0)
        if pid not in procs:
            continue
        remaining.discard(pid)
        p, lf, label, wi, log_path, art_pfx, fbin, began = procs[pid]
        worker_sec += time.monotonic() - began
        lf.close()
        rc = p.returncode = os.waitstatus_to_exitcode(status)
        cpu_s = rusage.ru_utime + rusage.ru_stime
        txt = open(log_path, "r", errors="replace").read()
        m_exec = re.search(r"stat::number_of_executed_units:\s*(\d+)", txt)
        m_cov = re.findall(r"cov:\s*(\d+)\s+ft:\s*(\d+)", txt)
        execs = int(m_exec.group(1)) if m_exec else 0
        cov = int(m_cov[-1][0]) if m_cov else 0
        ft = int(m_cov[-1][1]) if m_cov else 0
        st = stats.setdefault(label, {"workers": 0, "cpu_sec": 0.0, "execs": 0, "max_cov": 0, "max_ft": 0})
        st["workers"] = max(st["workers"], wi + 1)
        st["cpu_sec"] += cpu_s
        st["execs"] += execs
        st["max_cov"] = max(st["max_cov"], cov)
        st["max_ft"] = max(st["max_ft"], ft)
        if stopped and rc in (72, -signal.SIGTERM) and not glob.glob(art_pfx + "*"):
            print(f"STOPPED worker {label}_w{wi}_r{round_idx} cpu={cpu_s:.1f}s execs={execs:,}", flush=True)
        elif finding(art_pfx, fbin, rc):
            failures.append((label, wi, round_idx, rc, log_path))
            print(f"FAIL worker {label}_w{wi}_r{round_idx} rc={rc} cpu={cpu_s:.1f}s log={log_path}", flush=True)
            for opid in remaining if not stopped else ():
                os.kill(opid, signal.SIGTERM)  # Popen.terminate() could collect one that has ended, and wait4() would miss it
            stopped = True
            waiting.clear()
        else:
            print(f"DONE worker {label}_w{wi}_r{round_idx} cpu={cpu_s:.1f}s execs={execs:,} cov={cov} ft={ft}", flush=True)

    if failures or mode == "wall_sec":
        break

wall_elapsed = time.monotonic() - t_start
total_cpu_sec = sum(v["cpu_sec"] for v in stats.values())
total_execs = sum(v["execs"] for v in stats.values())
summary = {
    "source_sha256": rhash,
    "evidence_sha256": ehash,
    "git_head": git_head,
    "mode": mode,
    "rounds": round_idx,
    "at_once": at_once,
    "wall_sec": round(wall_elapsed, 2),
    "total_cpu_sec": round(total_cpu_sec, 2),
    "total_cpu_hours": round(total_cpu_sec / 3600.0, 3),
    "total_execs": total_execs,
    "failures": len(failures),
    "starved": starved,
    "targets": stats,
}
with open(os.path.join(log_dir, "soak_summary.json"), "w") as sf:
    json.dump(summary, sf, indent=2)
print(json.dumps(summary, indent=2), flush=True)
if failures:
    for label, wi, ri, rc, lp in failures:
        print(f"=== FAILURE TAIL {label}_w{wi}_r{ri} (rc={rc}) ===", file=sys.stderr)
        print("".join(open(lp, errors="replace").readlines()[-40:]), file=sys.stderr)
    sys.exit(1)
if mode == "cpu_hours" and total_cpu_sec < target_cpu_sec:
    print(f"ERROR: soak measured {total_cpu_sec:.1f} CPU-s < required {target_cpu_sec:.1f} CPU-s", file=sys.stderr)
    sys.exit(1)
PY
}

run_merge() {
    local work="$1"
    local dest="$2"
    local need_build=0
    for t in "${ALL_TARGETS[@]}"; do
        [ -x "$OUT_DIR/fuzz_${t}" ] || need_build=1
    done
    [ "$need_build" -eq 0 ] || build_targets_into "$OUT_DIR" "${ALL_TARGETS[*]}"

    local has_small=0
    for d in "$work"/gpt2_small_w*; do
        [ -d "$d" ] && has_small=1 && break
    done
    if [ "$has_small" -eq 1 ] && [ ! -x "${OUT_DIR}_small/fuzz_gpt2" ]; then
        build_targets_into "${OUT_DIR}_small" "gpt2" "-DGPT2_SINGLE_PASS_MAX_BYTES=256 -DWM_SINGLE_PASS_MAX_META=256 -DGPT2_STAGE_SIZE=256 -DWM_OPEN_STAGE_SIZE=256 -DWM_TELL_MOST=2"
    fi

    for t in "${ALL_TARGETS[@]}"; do
        local tmp_m="$OUT_DIR/merge_${t}"
        local mlog="$OUT_DIR/merge_${t}.log"
        rm -rf "$tmp_m"
        mkdir -p "$tmp_m"
        local dirs=("$dest/$t")
        for d in "$work/${t}"_w*; do
            [ -d "$d" ] && dirs+=("$d")
        done
        local max_len=65536
        [ "$t" = "http" ] && max_len=16384
        [ "$t" = "import" ] && max_len=16384
        if ! ASAN_OPTIONS="detect_leaks=0" "$OUT_DIR/fuzz_${t}" -merge=1 -max_len="$max_len" "$tmp_m" "${dirs[@]}" >"$mlog" 2>&1; then
            echo "MERGE FAILED on $t:" >&2
            tail -n 40 "$mlog" >&2
            exit 1
        fi

        # Also preserve gpt2_small streaming pre-validation coverage via build/fuzz_small/fuzz_gpt2!
        local tmp_ms=""
        if [ "$t" = "gpt2" ] && [ "$has_small" -eq 1 ]; then
            tmp_ms="$OUT_DIR/merge_gpt2_small"
            rm -rf "$tmp_ms"
            mkdir -p "$tmp_ms"
            local sdirs=("$dest/gpt2")
            for d in "$work"/gpt2_small_w*; do
                [ -d "$d" ] && sdirs+=("$d")
            done
            if ! ASAN_OPTIONS="detect_leaks=0" "${OUT_DIR}_small/fuzz_gpt2" -merge=1 -max_len="$max_len" "$tmp_ms" "${sdirs[@]}" >"${mlog}.small" 2>&1; then
                echo "MERGE FAILED on gpt2_small:" >&2
                tail -n 40 "${mlog}.small" >&2
                exit 1
            fi
        fi

        # Preserve pinned seed_* and keep libFuzzer's coverage-minimized files up to max_len (<= 64 KiB)
        # across primary + gpt2_small merges without dropping unique coverage tiers.
        python3 -I -B - "$tmp_m" "$tmp_ms" "$dest/$t" "$max_len" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1])
src_small = pathlib.Path(sys.argv[2]) if sys.argv[2] else None
dst = pathlib.Path(sys.argv[3])
max_len = int(sys.argv[4])
dst.mkdir(parents=True, exist_ok=True)
existing = {p.read_bytes() for p in dst.glob("seed_*") if p.is_file()}
for p in list(dst.glob("min_*")):
    p.unlink()

def load_cands(d):
    if d is None or not d.is_dir():
        return []
    return [p for p in sorted(d.iterdir(), key=lambda x: x.name) if p.is_file() and p.stat().st_size <= max_len]

prim = load_cands(src)
smal = load_cands(src_small)

def stratify(files):
    tiny   = sorted((p for p in files if p.stat().st_size <= 512), key=lambda x: (x.stat().st_size, x.name))
    medium = sorted((p for p in files if 512 < p.stat().st_size <= 8192), key=lambda x: (x.stat().st_size, x.name))
    rich   = sorted((p for p in files if p.stat().st_size > 8192), key=lambda x: (x.stat().st_size, x.name))
    out = []
    for idx in range(max(len(tiny), len(medium), len(rich), 0)):
        if idx < len(tiny):
            out.append(tiny[idx])
        if idx < len(medium):
            out.append(medium[idx])
        if idx < len(rich):
            out.append(rich[idx])
    return out

ordered = []
p_ord = stratify(prim)
s_ord = stratify(smal)
for idx in range(max(len(p_ord), len(s_ord), 0)):
    if idx < len(p_ord):
        ordered.append(p_ord[idx])
    if idx < len(s_ord):
        ordered.append(s_ord[idx])

added = 0
for p in ordered:
    b = p.read_bytes()
    if b in existing:
        continue
    existing.add(b)
    (dst / f"min_{added:02d}_{p.name[:12]}.bin").write_bytes(b)
    added += 1
    if added >= 64:
        break
files = list(dst.iterdir())
print(f"merged {dst.name}: {len(files)} files ({sum(x.stat().st_size for x in files)/1024:.1f} KiB)")
PY
        # Report retained coverage on the final checked-in directory (both default and small-stage gpt2).
        ASAN_OPTIONS="detect_leaks=0" "$OUT_DIR/fuzz_${t}" -runs=0 "$dest/$t" 2>&1 | grep -E 'DONE' | tail -n 1 || true
        if [ "$t" = "gpt2" ] && [ "$has_small" -eq 1 ]; then
            echo -n "gpt2_small retained: "
            ASAN_OPTIONS="detect_leaks=0" "${OUT_DIR}_small/fuzz_gpt2" -runs=0 "$dest/$t" 2>&1 | grep -E 'DONE' | tail -n 1 || true
        fi
        rm -rf "$tmp_m" ${tmp_ms:+"$tmp_ms"}
    done
}

cmd="${1:-help}"
shift || true
case "$cmd" in
    build)
        build_targets_into "$OUT_DIR" "${ALL_TARGETS[*]}" "$@"
        ;;
    smoke)
        run_smoke "${1:-10}"
        ;;
    soak)
        run_soak_impl "cpu_hours" "${1:-24.0}" "${2:-15}"
        ;;
    soak-wall)
        run_soak_impl "wall_sec" "${1:-10}" "${2:-15}"
        ;;
    evidence)
        compute_evidence_sha256
        ;;
    merge)
        run_merge "${1:?work_corpus_dir}" "${2:-tests/fuzz/corpus}"
        ;;
    *)
        echo "usage: bash tools/fuzz.sh <build|smoke|soak|soak-wall|merge|evidence> [args...]" >&2
        exit 2
        ;;
esac

#!/bin/bash
# tests/validate/step-29.sh: automated Step 29 validation gate (DESIGN §12.9, TESTING §9).
# Verifies: stripped binary <= 512 KiB & zlib-only & 0 leaked fault/fuzz symbols (with positive control),
# Step 12 render.c cross-build, `gpstiles verify` O(1) RSS (<= 8 MiB on macOS & Linux) + 100% exhaustive
# single-bit flips, 5-target fuzz corpus replay, non-vacuous Nth-fault injection, 1,000-run genuinely
# interrupted-build crash harness (full Cartesian product across v1/v2u/v2t/v2m/v2p pyramid + RLIMIT_FSIZE
# + 300 genuinely interrupted async SIGKILL/SIGTERM + macOS RAM-disk ENOSPC fresh & replace), profile-gated
# FOR-64/CRC benchmark, and >= 24.0 real measured CPU-hours libFuzzer soak bound to current source SHA-256.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

SKIPS=()
add_skip() {
    echo "SKIPPED: $1"
    SKIPS+=("$1")
}

echo "=== step-29: build, stripped size <= 512 KiB, zlib-only deps & zero fault/fuzz symbol leak ==="
make --no-print-directory build/gpstiles build/tests/unit build/tests/fuzz_replay build/tests/fault_unit build/tests/gpstiles-fi

TMPDIR_S29="$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-s29.XXXXXX")"
trap 'rm -rf "$TMPDIR_S29"' EXIT

cp build/gpstiles "$TMPDIR_S29/gpstiles.strip"
strip "$TMPDIR_S29/gpstiles.strip"
if [ "$(uname -s)" = "Darwin" ]; then
    SZ="$(stat -f '%z' "$TMPDIR_S29/gpstiles.strip")"
    DEPS="$(otool -L "$TMPDIR_S29/gpstiles.strip" | tail -n +2 | awk '{print $1}')"
    while IFS= read -r d; do
        case "$d" in
            /usr/lib/libSystem.B.dylib|/usr/lib/libz.1.dylib) ;;
            *) echo "FAIL: unexpected dynamic dependency: $d" >&2; exit 1 ;;
        esac
    done <<< "$DEPS"
else
    SZ="$(stat -c '%s' "$TMPDIR_S29/gpstiles.strip")"
    DEPS="$(ldd "$TMPDIR_S29/gpstiles.strip" | awk '{print $1}')"
    while IFS= read -r d; do
        case "$d" in
            linux-vdso.so.*|libm.so.*|libz.so.*|libc.so.*|libpthread.so.*|/lib/*|/lib64/*) ;;
            *) echo "FAIL: unexpected dynamic dependency: $d" >&2; exit 1 ;;
        esac
    done <<< "$DEPS"
fi
[ "$SZ" -le 524288 ] || { echo "FAIL: stripped binary $SZ B > 524,288 B" >&2; exit 1; }

# Match both ELF (`fi_arm`) and Mach-O (`_fi_arm`) fault/fuzz symbols cleanly (not static inline
# sys_* helpers which can appear as local symbols at -O0), with a positive control on gpstiles-fi!
LEAK_RE='(^|[^[:alnum:]_])_?(fi_arm|fi_step|fi_init_from_env|LLVMFuzzerTestOneInput|LLVMFuzzerCustomMutator)([^[:alnum:]_]|$)'
NM_FI="$(nm build/tests/gpstiles-fi)"
if ! printf '%s\n' "$NM_FI" | grep -E "$LEAK_RE" >/dev/null; then
    echo "FAIL: positive control failed — symbol leak regex did not match build/tests/gpstiles-fi" >&2
    exit 1
fi
NM_PROD="$(nm build/gpstiles)"
if printf '%s\n' "$NM_PROD" | grep -E "$LEAK_RE" >/dev/null; then
    echo "FAIL: fault/fuzz symbol leaked into production build/gpstiles" >&2
    printf '%s\n' "$NM_PROD" | grep -E "$LEAK_RE" >&2
    exit 1
fi
echo "  ok  stripped binary size: $SZ B (<= 524,288 B), exact zlib-only deps, 0 fault/fuzz symbols (positive control verified)"

echo "=== step-29: Step 12 src/render.c cross-build compatibility ==="
CROSS_DIR="$TMPDIR_S29/cross"
mkdir -p "$CROSS_DIR"
tar -C "$ROOT" --exclude=data --exclude=.git --exclude=build --exclude=.review -cf - . | tar -C "$CROSS_DIR" -xf -
STEP12_REV="$(git log --format=%H -n 1 --grep='^step 12: ' --extended-regexp)"
[ -n "$STEP12_REV" ] || { echo "FAIL: cannot find step 12 commit in git history" >&2; exit 1; }
git show "${STEP12_REV}:src/render.c" > "$CROSS_DIR/src/render.c"
env -u MAKEFLAGS -u MFLAGS make -C "$CROSS_DIR" -s all B="$CROSS_DIR/build" > /dev/null 2>&1 || {
    echo "FAIL: Step 12 src/render.c cross-build failed" >&2
    exit 1
}
echo "  ok  working tree links cleanly against Step 12's src/render.c (${STEP12_REV:0:7})"

echo "=== step-29: exhaustive 100% single-bit-flip verify + real T-Drive O(1)-RAM verify (<= 8 MiB) ==="
GPSTILES_VERIFY_EXHAUSTIVE=1 build/tests/unit
if [ -f data/build/tdrive-timed.gpt2 ] && [ -f data/build/tdrive.gpt ]; then
    # Measure true child max RSS via a tiny C posix_spawn+wait4 helper (avoids Python fork() RSS
    # inheritance inflating ru_maxrss to ~10 MiB on Linux!).
    cat > "$TMPDIR_S29/rss_run.c" <<'EOF'
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include <spawn.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
extern char **environ;
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    pid_t pid = 0;
    if (posix_spawn(&pid, argv[1], NULL, NULL, argv + 1, environ) != 0) return 2;
    int st = 0;
    struct rusage ru;
    if (wait4(pid, &st, 0, &ru) < 0) return 2;
#ifdef __APPLE__
    unsigned long long rss = (unsigned long long)ru.ru_maxrss;
#else
    unsigned long long rss = (unsigned long long)ru.ru_maxrss * 1024ull;
#endif
    fprintf(stderr, "RSS_BYTES=%llu\n", rss);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
EOF
    "${CC:-cc}" -std=c11 -O2 -o "$TMPDIR_S29/rss_run" "$TMPDIR_S29/rss_run.c"
    V_LINE="$("$TMPDIR_S29/rss_run" build/gpstiles verify data/build/tdrive-timed.gpt2 2>"$TMPDIR_S29/rss.err")"
    RSS_B="$(sed -n 's/^RSS_BYTES=//p' "$TMPDIR_S29/rss.err")"
    [ -n "$RSS_B" ] && [ "$RSS_B" -gt 0 ] && [ "$RSS_B" -le 8388608 ] || {
        echo "FAIL: verify max RSS ${RSS_B:-unknown} B > 8 MiB" >&2
        exit 1
    }
    echo "  ok  T-Drive 10.1M timed .gpt2: $V_LINE (max RSS=${RSS_B} B <= 8 MiB)"
    V1_LINE="$(build/gpstiles verify data/build/tdrive.gpt)"
    echo "  ok  T-Drive 10.1M v1 .gpt: $V1_LINE"
else
    add_skip "real T-Drive 10.1M verify RSS gate (missing data/build/tdrive-timed.gpt2 or tdrive.gpt)"
fi

echo "=== step-29: 5-target fuzz corpus replay + SQLite-style Nth-fault sweep ==="
build/tests/fuzz_replay tests/fuzz/corpus
build/tests/fault_unit

echo "=== step-29: 1,000-run interrupted-build crash harness ==="
CRASH_LOG="$TMPDIR_S29/crash.log"
python3 -I -B - "$TMPDIR_S29" <<'PY' | tee "$CRASH_LOG"
import hashlib, os, pathlib, random, re, resource, shutil, signal, subprocess, sys, time

tmp = pathlib.Path(sys.argv[1]) / "crash1000"
tmp.mkdir(parents=True, exist_ok=True)
prod = os.path.abspath("build/gpstiles")
fi = os.path.abspath("build/tests/gpstiles-fi")

def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

def make_csv(p, n, lon_base):
    with open(p, "w") as f:
        for i in range(n):
            lon = lon_base + ((i * 7919) % 10000) * 1e-5
            lat = 39.7 + ((i * 6271) % 10000) * 1e-5
            ts = 1700000000 + (i % 120) * 60
            f.write(f"{lon:.6f},{lat:.6f},{ts}\n")

def make_fixture(tag, n, fmt, timed, lon_base, extra=None):
    c = tmp / f"{tag}.csv"
    pts = tmp / f"{tag}.pts"
    ext = ".gpt" if fmt == "v1" else ".gpt2"
    out = tmp / f"{tag}{ext}"
    make_csv(c, n, lon_base)
    cmd = [prod, "import", "--lon-col", "1", "--lat-col", "2"]
    if timed:
        cmd += ["--time-col", "3"]
    cmd += ["-o", str(pts), str(c)]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    bcmd = [prod, "build", "--format", fmt] + (extra or []) + ["-o", str(out), str(pts)]
    subprocess.run(bcmd, check=True, stdout=subprocess.DEVNULL)
    return pts, out, sha256(out)

# Same-count distinct OLD vs NEW pairs across v1, v2u, v2t, v2m (multi-run), AND v2p (140K clustered pyramid!)
_, old_v1, old_v1_sha = make_fixture("old_v1", 800, "v1", False, 115.0)
new_v1_pts, new_v1, new_v1_sha = make_fixture("new_v1", 800, "v1", False, 116.5)
_, old_v2u, old_v2u_sha = make_fixture("old_v2u", 800, "v2", False, 115.0)
new_v2u_pts, new_v2u, new_v2u_sha = make_fixture("new_v2u", 800, "v2", False, 116.5)
_, old_v2t, old_v2t_sha = make_fixture("old_v2t", 800, "v2", True, 115.0)
new_v2t_pts, new_v2t, new_v2t_sha = make_fixture("new_v2t", 800, "v2", True, 116.5)
_, old_v2m, old_v2m_sha = make_fixture("old_v2m", 90000, "v2", True, 115.0, ["--mem", "1M"])
new_v2m_pts, new_v2m, new_v2m_sha = make_fixture("new_v2m", 90000, "v2", True, 116.5, ["--mem", "1M"])
_, old_v2p, old_v2p_sha = make_fixture("old_v2p", 140000, "v2", True, 115.0, ["--mem", "2M"])
new_v2p_pts, new_v2p, new_v2p_sha = make_fixture("new_v2p", 140000, "v2", True, 116.5, ["--mem", "2M"])

# Anti-vacuity: prove v2p genuinely builds a non-empty dense-tile pyramid!
rv_p = subprocess.run([prod, "verify", str(new_v2p)], capture_output=True, text=True, check=True)
mp = re.search(r"pyramid_tiles=(\d+)", rv_p.stdout)
assert mp and int(mp.group(1)) > 0, f"v2p fixture did not build a pyramid: {rv_p.stdout}"
pyr_tiles = int(mp.group(1))

modes = [
    ("v1",  new_v1_pts,  old_v1,  old_v1_sha,  new_v1,  new_v1_sha,  ["build", "--format", "v1"]),
    ("v2u", new_v2u_pts, old_v2u, old_v2u_sha, new_v2u, new_v2u_sha, ["build", "--format", "v2"]),
    ("v2t", new_v2t_pts, old_v2t, old_v2t_sha, new_v2t, new_v2t_sha, ["build", "--format", "v2"]),
    ("v2m", new_v2m_pts, old_v2m, old_v2m_sha, new_v2m, new_v2m_sha, ["build", "--format", "v2", "--mem", "1M"]),
    ("v2p", new_v2p_pts, old_v2p, old_v2p_sha, new_v2p, new_v2p_sha, ["build", "--format", "v2", "--mem", "2M"]),
]

write_counts = {}
for mname, pts, _, _, _, new_sha, bargs in modes:
    cd = tmp / f"cnt_{mname}"
    cd.mkdir()
    env = os.environ.copy()
    env["GPSTILES_FAULT"] = "count"
    env["GPSTILES_FORCE_1THREAD"] = "1"
    r = subprocess.run([fi, *bargs, "-o", str(cd / "out.dat"), str(pts)], capture_output=True, text=True, env=env, check=True)
    assert sha256(cd / "out.dat") == new_sha
    nw = int(re.search(r"(?<!f)write=(\d+)", r.stderr).group(1))
    assert nw >= 2, (mname, r.stderr)
    write_counts[mname] = nw

rng = random.Random(20261218)
total_interrupted = 0
sigkill_deaths = 0
pre_rename_kills = 0
post_rename_kills = 0
clean_failures = 0
dir_einval_compat = 0
rlimit_efbigs = 0
ramdisk_enospcs = 0
verify_cache = set()

def check_survivor(target, expected_sha):
    got = sha256(target)
    assert got == expected_sha, f"sha mismatch: {got} != {expected_sha}"
    if got not in verify_cache:
        rv = subprocess.run([prod, "verify", str(target)], capture_output=True, text=True)
        assert rv.returncode == 0, rv.stderr
        verify_cache.add(got)

# Phase A: Full Cartesian product across 5 modes x 2 (fresh/replace) x 12 GENUINELY FAULTED/INTERRUPTED
# kinds = 120 unique configurations x 5 randomized write-offset cycles = 600 genuinely failed/killed runs!
# (Includes final pre-publication flush `w_final_flush`, first fwrite short write, write kills, fsync
# kills, rename kills, and dir_eio/erofs; 50 fsync_dir:EINVAL compat checks run separately below!)
fault_kinds = [
    "w_enospc_rand", "w_final_flush", "w_short_1", "w_short_rand",
    "w_kill_before", "fsync_eio", "fsync_kill_before", "fsync_kill_after",
    "ren_eio", "ren_kill_before", "ren_kill_after", "dir_eio",
]
combos = [(m, rep, fk) for m in modes for rep in (False, True) for fk in fault_kinds]
assert len(combos) == 120
wdir = tmp / "run_slot"
for cycle in range(5):
    for m, replace, fk in combos:
        mname, pts, old_p, old_sha, new_p, new_sha, bargs = m
        nw = write_counts[mname]
        if fk == "w_enospc_rand":
            n = rng.randint(1, nw)
            spec, expect = f"write:{n}:enospc", "pre_clean"
        elif fk == "w_final_flush":
            spec, expect = f"write:{nw}:enospc", "pre_clean"
        elif fk == "w_short_1":
            spec, expect = "write:1:short", "pre_clean"
        elif fk == "w_short_rand":
            n = rng.randint(1, nw)
            spec, expect = f"write:{n}:short", "pre_clean"
        elif fk == "w_kill_before":
            n = rng.randint(1, nw)
            spec, expect = f"write:{n}:kill_before", "kill_pre"
        elif fk == "fsync_eio":
            spec, expect = "fsync_file:1:eio", "pre_clean"
        elif fk == "fsync_kill_before":
            spec, expect = "fsync_file:1:kill_before", "kill_pre"
        elif fk == "fsync_kill_after":
            spec, expect = "fsync_file:1:kill_after", "kill_pre"
        elif fk == "ren_eio":
            spec, expect = "rename:1:eio", "pre_clean"
        elif fk == "ren_kill_before":
            spec, expect = "rename:1:kill_before", "kill_pre"
        elif fk == "ren_kill_after":
            spec, expect = "rename:1:kill_after", "kill_post"
        else:
            act = "eio" if (cycle % 2 == 0) else "erofs"
            spec, expect = f"fsync_dir:1:{act}", "dir_err"

        if wdir.exists():
            shutil.rmtree(wdir)
        wdir.mkdir()
        target = wdir / "target.dat"
        if replace:
            shutil.copyfile(old_p, target)
        env = os.environ.copy()
        env["GPSTILES_FAULT"] = spec
        env["GPSTILES_FORCE_1THREAD"] = "1"
        r = subprocess.run([fi, *bargs, "-o", str(target), str(pts)], capture_output=True, text=True, env=env, timeout=60)
        leftovers = [p.name for p in wdir.iterdir() if p.name != "target.dat"]
        total_interrupted += 1

        if expect == "pre_clean":
            assert r.returncode == 1, (cycle, mname, replace, spec, r.returncode, r.stderr)
            assert leftovers == [], leftovers
            clean_failures += 1
            if replace:
                check_survivor(target, old_sha)
            else:
                assert not target.exists()
        elif expect == "kill_pre":
            assert r.returncode == -signal.SIGKILL, (cycle, mname, replace, spec, r.returncode)
            sigkill_deaths += 1
            pre_rename_kills += 1
            if replace:
                check_survivor(target, old_sha)
            else:
                assert not target.exists()
        elif expect == "kill_post":
            assert r.returncode == -signal.SIGKILL, (cycle, mname, replace, spec, r.returncode)
            sigkill_deaths += 1
            post_rename_kills += 1
            check_survivor(target, new_sha)
        else:
            assert r.returncode == 1 and "written, but directory sync failed" in r.stderr, (mname, spec, r.returncode, r.stderr)
            assert leftovers == [], leftovers
            clean_failures += 1
            check_survivor(target, new_sha)

# Separate compatibility check (NOT counted in the 1,000 interrupted runs): 5 modes x 2 (fresh/replace)
# fsync_dir:EINVAL (filesystems that don't support syncing directories must publish cleanly with exit 0).
for m in modes:
    mname, pts, old_p, old_sha, new_p, new_sha, bargs = m
    for replace in (False, True):
        if wdir.exists():
            shutil.rmtree(wdir)
        wdir.mkdir()
        target = wdir / "target.dat"
        if replace:
            shutil.copyfile(old_p, target)
        env = os.environ.copy()
        env["GPSTILES_FAULT"] = "fsync_dir:1:einval"
        env["GPSTILES_FORCE_1THREAD"] = "1"
        r = subprocess.run([fi, *bargs, "-o", str(target), str(pts)], capture_output=True, text=True, env=env, timeout=60)
        leftovers = [p.name for p in wdir.iterdir() if p.name != "target.dat"]
        assert r.returncode == 0 and leftovers == [], (mname, replace, r.returncode, r.stderr, leftovers)
        check_survivor(target, new_sha)
        dir_einval_compat += 1

# Phase B: 100 production RLIMIT_FSIZE byte-exact EFBIG runs across ALL 5 modes (incl. v2p pyramid!)
for i in range(100):
    mname, pts, old_p, old_sha, new_p, new_sha, bargs = modes[i % len(modes)]
    replace = (i // len(modes)) % 2 == 1
    if wdir.exists():
        shutil.rmtree(wdir)
    wdir.mkdir()
    target = wdir / "target.dat"
    if replace:
        shutil.copyfile(old_p, target)
    cap = max(512, int(new_p.stat().st_size * (0.1 + 0.75 * rng.random())))
    def limit_fn(c=cap):
        resource.setrlimit(resource.RLIMIT_FSIZE, (c, c))
    r = subprocess.run([prod, *bargs, "-o", str(target), str(pts)], capture_output=True, text=True, preexec_fn=limit_fn, timeout=60)
    leftovers = [p.name for p in wdir.iterdir() if p.name != "target.dat"]
    assert r.returncode == 1 and leftovers == [], (i, mname, cap, r.returncode, leftovers)
    assert "file too large" in r.stderr.lower(), (i, mname, r.stderr)
    if replace:
        check_survivor(target, old_sha)
    else:
        assert not target.exists()
    rlimit_efbigs += 1
    total_interrupted += 1

# Phase C: 300 GENUINELY INTERRUPTED real asynchronous SIGKILL / SIGTERM runs against unmodified production
# build/gpstiles (on the 140K multi-run pyramid timed workload!). Any build that finishes before the signal
# arrives is verified to have published new_v2p_sha with zero leftovers, and does NOT count toward the 300!
t_samples = []
for _ in range(3):
    if wdir.exists():
        shutil.rmtree(wdir)
    wdir.mkdir()
    t0 = time.monotonic()
    subprocess.run([prod, "build", "--format", "v2", "--mem", "2M", "-o", str(wdir / "cal.gpt2"), str(new_v2p_pts)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    t_samples.append(time.monotonic() - t0)
t_med = sorted(t_samples)[1]

async_interrupted = 0
async_sigkills = 0
async_sigterms = 0
async_early_done = 0
async_pre_rename_tmp_seen = 0
attempts = 0
while async_interrupted < 300:
    attempts += 1
    assert attempts <= 900, f"could not reach 300 interrupted async builds in 900 attempts (got {async_interrupted})"
    replace = (attempts % 2) == 1
    sig = signal.SIGTERM if (async_interrupted % 15 == 0 and async_sigterms < 20) else signal.SIGKILL
    if wdir.exists():
        shutil.rmtree(wdir)
    wdir.mkdir()
    target = wdir / "target.gpt2"
    if replace:
        shutil.copyfile(old_v2p, target)
    p = subprocess.Popen([prod, "build", "--format", "v2", "--mem", "2M", "-o", str(target), str(new_v2p_pts)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    delay = rng.uniform(0.0, t_med * 0.92)
    time.sleep(delay)
    try:
        p.send_signal(sig)
    except ProcessLookupError:
        pass
    rc = p.wait(timeout=60)
    leftovers = [x.name for x in wdir.iterdir() if x.name != "target.gpt2"]
    if rc == 0:
        # Finished cleanly before signal: MUST hold new_v2p_sha with zero leftovers!
        assert target.exists() and leftovers == [], (attempts, leftovers)
        check_survivor(target, new_v2p_sha)
        async_early_done += 1
        continue
    assert rc == -sig, f"unexpected exit code {rc} when sending {sig} on attempt {attempts}"
    async_interrupted += 1
    total_interrupted += 1
    if sig == signal.SIGKILL:
        sigkill_deaths += 1
        async_sigkills += 1
        if leftovers:
            async_pre_rename_tmp_seen += 1
    else:
        async_sigterms += 1
        assert leftovers == [], f"SIGTERM left temp files: {leftovers}"
    if target.exists():
        got = sha256(target)
        assert got in (old_v2p_sha, new_v2p_sha), f"CORRUPT target after async kill {attempts}: sha={got}"
        check_survivor(target, got)
    else:
        assert not replace, f"existing target vanished on attempt {attempts}"

# Real macOS RAM-disk ENOSPC test (fresh AND replace existing file + zero leftover temp files!)
if sys.platform == "darwin" and shutil.which("hdiutil"):
    dev = None
    mnt = tmp / "ramdisk_mnt"
    mnt.mkdir()
    try:
        # 512 KiB RAM disk (1024 x 512B sectors) — smaller than 140K build (~2 MiB)!
        dev = subprocess.check_output(["hdiutil", "attach", "-nomount", "ram://1024"], text=True).strip()
        subprocess.run(["newfs_hfs", "-v", "gpst_enospc", dev], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["mount", "-t", "hfs", dev, str(mnt)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # 4 trials: 2 with default tmp (ENOSPC on scratch/output) + 2 with --tmp outside RAM disk
        # (guaranteed ENOSPC directly on output file!), across both fresh and replace targets!
        ext_tmp = tmp / "ramdisk_ext_tmp"
        ext_tmp.mkdir(exist_ok=True)
        for trial in range(4):
            t_out = mnt / f"enospc_{trial}.gpt2"
            replace = (trial % 2) == 1
            use_ext_tmp = trial >= 2
            if replace:
                shutil.copyfile(old_v2t, t_out)
            bcmd = [prod, "build", "--format", "v2", "--mem", "2M"]
            if use_ext_tmp:
                bcmd += ["--tmp", str(ext_tmp)]
            bcmd += ["-o", str(t_out), str(new_v2p_pts)]
            r = subprocess.run(bcmd, capture_output=True, text=True, timeout=60)
            assert r.returncode == 1, (trial, r.returncode, r.stderr)
            assert "no space left on device" in r.stderr.lower(), (trial, r.stderr)
            tmps = [x.name for x in mnt.iterdir() if ".tmp-" in x.name]
            assert tmps == [], f"ENOSPC left temp files on RAM disk: {tmps}"
            if replace:
                check_survivor(t_out, old_v2t_sha)
                t_out.unlink()
            else:
                assert not t_out.exists(), "partial output left on full RAM disk"
            ramdisk_enospcs += 1
    finally:
        subprocess.run(["umount", str(mnt)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["umount", "-f", str(mnt)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if dev:
            subprocess.run(["diskutil", "eject", "force", dev], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run(["hdiutil", "detach", "-force", dev], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
else:
    print("RAMDISK_SKIPPED")

assert total_interrupted == 1000, total_interrupted
assert async_interrupted == 300 and async_sigkills >= 250 and async_pre_rename_tmp_seen >= 1, (
    async_interrupted, async_sigkills, async_pre_rename_tmp_seen
)
assert pre_rename_kills >= 1 and post_rename_kills >= 1, (pre_rename_kills, post_rename_kills)
print(
    f"  ok  1,000/1,000 genuinely interrupted/failed builds clean (+{dir_einval_compat} dir_einval compat; "
    f"pyramid_tiles={pyr_tiles}, 120/120 Cartesian combos, clean_err={clean_failures}, rlimit_efbig={rlimit_efbigs}, "
    f"sigkill={sigkill_deaths} [det_pre={pre_rename_kills}, det_post={post_rename_kills}, async_kill={async_sigkills}, "
    f"async_term={async_sigterms}, mid_tmp_seen={async_pre_rename_tmp_seen}, early_ok={async_early_done}, "
    f"T_med={t_med*1e3:.1f}ms], ramdisk_enospc={ramdisk_enospcs})"
)
PY
if grep -q '^RAMDISK_SKIPPED$' "$CRASH_LOG"; then
    add_skip "macOS hdiutil RAM-disk ENOSPC test (Darwin-only)"
fi

echo "=== step-29: profile-gated FOR-64 / CRC-32 micro-kernel check ==="
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc \
    -o "$TMPDIR_S29/bench_kernels" tests/bench/bench_kernels.c \
    src/for64.c src/verify.c src/geo.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/import.c -lm -lz
if [ -f data/build/tdrive-timed.gpt2 ]; then
    BK_OUT="$("$TMPDIR_S29/bench_kernels" data/build/tdrive-timed.gpt2)"
    printf '%s\n' "$BK_OUT"
    printf '%s\n' "$BK_OUT" | grep -q 'PROFILE_GATE:.*decision=keep_clean_c11' || {
        echo "FAIL: kernel profile gate exceeded 10% threshold (review optimization needed)" >&2
        exit 1
    }
else
    "$TMPDIR_S29/bench_kernels"
    add_skip "real T-Drive 10.1M kernel profile gate (missing data/build/tdrive-timed.gpt2)"
fi

echo "=== step-29: >= 24.0 real CPU-hour libFuzzer soak evidence (bound to current src+fuzz+www SHA-256) ==="
CUR_RHASH="$(LC_ALL=C sh -c 'cat src/*.c src/*.h 2>/dev/null' | (sha256sum 2>/dev/null || shasum -a 256) | awk '{print $1}')"
CUR_EHASH="$(python3 -I -B - <<'PY'
import glob, hashlib
files = sorted(set(
    glob.glob("src/*.c") + glob.glob("src/*.h") +
    glob.glob("tests/fuzz/*.c") + glob.glob("tests/fuzz/*.h") +
    ["tools/fuzz.sh", "www/index.html", "www/app.css", "www/app.js"]
))
h = hashlib.sha256()
for p in files:
    h.update(p.encode("utf-8") + b"\0")
    with open(p, "rb") as f:
        h.update(f.read())
    h.update(b"\0")
print(h.hexdigest())
PY
)"
if [ ! -f build/fuzz/soak_logs/soak_summary.json ]; then
    echo "FAIL: missing build/fuzz/soak_logs/soak_summary.json (run 'bash tools/fuzz.sh soak 24.0')" >&2
    exit 1
fi
python3 -I -B - "$CUR_RHASH" "$CUR_EHASH" <<'PY'
import glob, json, sys
cur_rhash, cur_ehash = sys.argv[1], sys.argv[2]
s = json.load(open("build/fuzz/soak_logs/soak_summary.json"))
assert s.get("source_sha256") == cur_rhash, f"stale source_sha256: {s.get('source_sha256')} != {cur_rhash}"
assert s.get("evidence_sha256") == cur_ehash, f"stale evidence_sha256: {s.get('evidence_sha256')} != {cur_ehash}"
assert s["failures"] == 0, s
assert s["total_cpu_sec"] >= 86400.0 and s["total_cpu_hours"] >= 24.0, s
crashes = glob.glob("build/fuzz/soak_logs/crash_*")
assert not crashes, f"crash artifacts present in soak_logs: {crashes}"
for req in ("gpt2", "gpt2_small", "wm", "for64", "http", "import"):
    assert req in s["targets"] and s["targets"][req]["execs"] > 0, (req, s)
print(
    f"  ok  libFuzzer soak verified on exact frozen evidence {cur_ehash[:12]} (src {cur_rhash[:12]}): "
    f"{s['total_cpu_hours']:.3f} CPU-hours ({s['total_cpu_sec']:.1f} CPU-s >= 86,400), "
    f"{s['total_execs']:,} execs, 6/6 target groups, 0 crashes/hangs/mismatches"
)
PY

if [ "${#SKIPS[@]}" -gt 0 ]; then
    echo "STEP 29 VALIDATION INCOMPLETE (SKIPPED: ${#SKIPS[@]} check(s))"
    exit 0
fi
echo "STEP 29 VALIDATION PASSED"

"""Step 29 end-to-end tests: `gpstiles verify` CLI, interrupted-build publish boundaries + SIGKILL,
and fault-seam discipline (DESIGN §12.9, TESTING §9)."""
import hashlib
import os
import pathlib
import re
import resource
import signal
import struct
import subprocess
import tempfile
import time

BIN = os.environ["GPSTILES_BIN"]
FI_BIN = os.environ.get("GPSTILES_FI_BIN", "")
IS_SAN = os.environ.get("GPSTILES_SANITIZER") == "1"
ROOT = pathlib.Path(__file__).resolve().parents[2]


def run(cmd, env=None, timeout=30, preexec_fn=None):
    return subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=timeout, preexec_fn=preexec_fn)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def make_csv(path, n, lon_base=116.1, lat_base=39.7, t0=1700000000, step=60):
    with open(path, "w", encoding="utf-8") as f:
        for i in range(n):
            if i < (n * 9) // 10:
                lon = lon_base + ((i * 7919) % 10000) * 1e-5
                lat = lat_base + ((i * 6271) % 10000) * 1e-5
            else:
                lon = -74.0 + ((i * 104729) % 10000) * 1e-5
                lat = 40.7 + ((i * 8191) % 10000) * 1e-5
            ts = t0 + (i % 120) * step
            f.write(f"{lon:.6f},{lat:.6f},{ts}\n")


def import_and_build(tmp, tag, n, fmt="v2", timed=True, lon_base=116.1, extra_build=None):
    csv_p = tmp / f"{tag}.csv"
    pts_p = tmp / f"{tag}.pts"
    ext = ".gpt" if fmt == "v1" else ".gpt2"
    out_p = tmp / f"{tag}{ext}"
    make_csv(csv_p, n, lon_base=lon_base)
    imp = [BIN, "import", "--lon-col", "1", "--lat-col", "2"]
    if timed:
        imp += ["--time-col", "3"]
    imp += ["-o", str(pts_p), str(csv_p)]
    r1 = run(imp)
    assert r1.returncode == 0, r1.stderr
    bld = [BIN, "build", "--format", fmt]
    if extra_build:
        bld += list(extra_build)
    bld += ["-o", str(out_p), str(pts_p)]
    r2 = run(bld)
    assert r2.returncode == 0, r2.stderr
    return pts_p, out_p


def test_verify_cli_v1_v2_corrupt_unfinished_fifo_and_exit_codes():
    """catches: gpstiles verify accepting corrupt/unfinished/non-regular files, hanging on FIFOs,
    printing multi-line stderr, misreporting error prefixes, or mishandling CLI usage errors (step 29)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)

        # Usage errors -> exit 2, single-line stderr
        for bad_args in [["verify"], ["verify", "--bad"], ["verify", "a.gpt", "b.gpt"]]:
            r = run([BIN, *bad_args])
            assert r.returncode == 2, (bad_args, r.returncode, r.stderr)
            assert len(r.stderr.splitlines()) == 1 and r.stdout == "", (bad_args, r.stdout, r.stderr)

        # Missing file, directory, and FIFO (must exit 1 immediately, never block!)
        r_miss = run([BIN, "verify", str(tmp / "nope.gpt2")])
        assert r_miss.returncode == 1 and "I/O error:" in r_miss.stderr and len(r_miss.stderr.splitlines()) == 1, r_miss.stderr
        r_dir = run([BIN, "verify", str(tmp)])
        assert r_dir.returncode == 1 and "I/O error:" in r_dir.stderr and "not a regular file" in r_dir.stderr, r_dir.stderr
        fifo = tmp / "pipe.gpt2"
        os.mkfifo(fifo)
        r_fifo = run([BIN, "verify", str(fifo)], timeout=5)
        assert r_fifo.returncode == 1 and "I/O error:" in r_fifo.stderr and "not a regular file" in r_fifo.stderr, r_fifo.stderr

        # Valid v1 .gpt, untimed v2 .gpt2, and timed v2 .gpt2
        _, v1_p = import_and_build(tmp, "v1", 200, fmt="v1", timed=False)
        r_v1 = run([BIN, "verify", str(v1_p)])
        assert r_v1.returncode == 0 and r_v1.stderr == "", (r_v1.returncode, r_v1.stderr)
        assert "ok format=1 points=200 " in r_v1.stdout and "checksums=none" in r_v1.stdout, r_v1.stdout

        _, v2u_p = import_and_build(tmp, "v2u", 200, fmt="v2", timed=False)
        r_v2u = run([BIN, "verify", str(v2u_p)])
        assert r_v2u.returncode == 0 and r_v2u.stderr == "", (r_v2u.returncode, r_v2u.stderr)
        assert re.search(r"^ok format=2 points=200 .* time=no fp=[0-9a-f]{32} checksums=verified$", r_v2u.stdout.strip()), r_v2u.stdout

        # Timed v2 with >= 4500 pts (hits superblocks, directory, WM, alignment padding)
        _, v2t_p = import_and_build(tmp, "v2t", 4500, fmt="v2", timed=True)
        r_v2t = run([BIN, "verify", str(v2t_p)])
        assert r_v2t.returncode == 0 and r_v2t.stderr == "", (r_v2t.returncode, r_v2t.stderr)
        assert re.search(
            r"^ok format=2 points=4500 .* time=yes wm_bits=\d+ wm_chunks=\d+ fp=[0-9a-f]{32} checksums=verified$",
            r_v2t.stdout.strip(),
        ), r_v2t.stdout

        # Representative single-bit flips across sections -> exit 1 + exact corrupt (<section>) stderr!
        raw = bytearray(v2t_p.read_bytes())
        pidx_count = struct.unpack_from("<Q", raw, 288)[0]
        dir_off = struct.unpack_from("<Q", raw, 312)[0]
        pidx_off = struct.unpack_from("<Q", raw, 320)[0]
        end_pidx = pidx_off + pidx_count * 32
        wm_off = struct.unpack_from("<Q", raw, 344)[0]
        wm_bytes = struct.unpack_from("<Q", raw, 352)[0]
        flips = [
            (0, "header"),
            (8, "header"),        # version 2 -> 0 on finalized header MUST say corrupt (header), NOT unfinished!
            (512, "superblock"),
            (dir_off, "directory"),
            (wm_off, "wm_header"),
            (wm_off + 192, "wm_chunk"),
            (wm_off + wm_bytes - 1, "wm_table"),
        ]
        if pidx_count > 0:
            flips.append((pidx_off, "pyramid_index"))
        if wm_off > end_pidx:
            flips.append((end_pidx, "padding"))
        for off, want_sec in flips:
            bad = bytearray(raw)
            bad[off] ^= 0x02 if off == 8 else 0x01
            bp = tmp / f"bad_{off}.gpt2"
            bp.write_bytes(bad)
            rb = run([BIN, "verify", str(bp)])
            assert rb.returncode == 1 and rb.stdout == "", (off, want_sec, rb.returncode, rb.stdout, rb.stderr)
            lines = rb.stderr.splitlines()
            assert len(lines) == 1, lines
            assert f"corrupt ({want_sec}):" in lines[0], (off, want_sec, lines[0])

        # Exact unfinished v2 placeholder -> exit 1 with "unfinished:" prefix
        ph = bytearray(512)
        ph[0:8] = b"GPSTILE2"
        struct.pack_into("<I", ph, 12, 512)
        struct.pack_into("<I", ph, 264, 4096)
        struct.pack_into("<I", ph, 268, 64)
        ph_p = tmp / "unfinished.gpt2"
        ph_p.write_bytes(ph)
        r_ph = run([BIN, "verify", str(ph_p)])
        assert r_ph.returncode == 1 and "unfinished:" in r_ph.stderr and len(r_ph.stderr.splitlines()) == 1, r_ph.stderr


def test_interrupted_build_boundaries_and_sigkill_atomic_publish():
    """catches: interrupted build (ENOSPC, short write, EIO, SIGKILL, EFBIG, or dir fsync EIO/EROFS/EINVAL)
    leaving half-written/corrupt targets, overwriting existing valid data pre-rename, or leaking temp files
    on clean failure (step 29)"""
    fi_bin = FI_BIN if FI_BIN and os.path.exists(FI_BIN) else str(pathlib.Path(BIN).parent / "tests/gpstiles-fi")
    assert os.path.exists(fi_bin), f"missing fault CLI binary {fi_bin}"

    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)

        # Build distinct same-count OLD and NEW golden references across v1, v2 untimed, v2 timed!
        old_u_pts, old_v1 = import_and_build(tmp, "old_v1", 600, fmt="v1", timed=False, lon_base=115.0)
        new_u_pts, new_v1 = import_and_build(tmp, "new_v1", 600, fmt="v1", timed=False, lon_base=116.5)
        old_t_pts, old_v2t = import_and_build(tmp, "old_v2t", 600, fmt="v2", timed=True, lon_base=115.0)
        new_t_pts, new_v2t = import_and_build(tmp, "new_v2t", 600, fmt="v2", timed=True, lon_base=116.5)
        _, old_v2u = import_and_build(tmp, "old_v2u", 600, fmt="v2", timed=False, lon_base=115.0)
        _, new_v2u = import_and_build(tmp, "new_v2u", 600, fmt="v2", timed=False, lon_base=116.5)
        _, old_v2m = import_and_build(tmp, "old_v2m", 70000, fmt="v2", timed=True, lon_base=115.0, extra_build=["--mem", "1M"])
        new_m_pts, new_v2m = import_and_build(tmp, "new_v2m", 70000, fmt="v2", timed=True, lon_base=116.5, extra_build=["--mem", "1M"])

        assert sha256_file(old_v1) != sha256_file(new_v1)
        assert sha256_file(old_v2t) != sha256_file(new_v2t)
        assert sha256_file(old_v2u) != sha256_file(new_v2u)
        assert sha256_file(old_v2m) != sha256_file(new_v2m)

        cases = [
            ("v1", new_u_pts, old_v1, new_v1, ["build", "--format", "v1"]),
            ("v2u", new_u_pts, old_v2u, new_v2u, ["build", "--format", "v2"]),
            ("v2t_inram", new_t_pts, old_v2t, new_v2t, ["build", "--format", "v2"]),
            ("v2t_multirun", new_m_pts, old_v2m, new_v2m, ["build", "--format", "v2", "--mem", "1M"]),
        ]

        # Deterministic boundary matrix across all 4 build modes x {fresh, replace}!
        for name, pts_p, old_p, new_p, bargs in cases:
            old_sha = sha256_file(old_p)
            new_sha = sha256_file(new_p)
            # First dry-run count to learn exact write call count
            cnt_dir = tmp / f"cnt_{name}"
            cnt_dir.mkdir()
            env_cnt = os.environ.copy()
            env_cnt["GPSTILES_FAULT"] = "count"
            env_cnt["GPSTILES_FORCE_1THREAD"] = "1"
            r_cnt = run([fi_bin, *bargs, "-o", str(cnt_dir / "out.dat"), str(pts_p)], env=env_cnt)
            assert r_cnt.returncode == 0, (name, r_cnt.stderr)
            assert sha256_file(cnt_dir / "out.dat") == new_sha
            m = re.search(r"(?<!f)write=(\d+)", r_cnt.stderr)
            mf = re.search(r"fwrite=(\d+)", r_cnt.stderr)
            assert m and mf, r_cnt.stderr
            n_writes = int(m.group(1))
            n_fwrite = int(mf.group(1))
            assert n_writes >= 2 and n_fwrite >= 1, (name, n_writes, n_fwrite)

            faults = [
                (f"write:{max(1, n_writes // 2)}:enospc", "pre_clean"),
                ("write:1:short", "pre_clean"),              # guaranteed first sys_fwrite short write!
                (f"write:{n_writes}:enospc", "pre_clean"),   # guaranteed final pre-publication fflush!
                ("fsync_file:1:eio", "pre_clean"),
                ("fsync_file:1:kill_before", "kill_pre"),
                ("fsync_file:1:kill_after", "kill_pre"),
                ("rename:1:eio", "pre_clean"),
                ("rename:1:kill_before", "kill_pre"),
                ("rename:1:kill_after", "kill_post"),
                ("fsync_dir:1:eio", "dir_sync_err"),
                ("fsync_dir:1:erofs", "dir_sync_err"),
                ("fsync_dir:1:einval", "dir_sync_ok"),
            ]

            for replace in (False, True):
                for spec, kind in faults:
                    wdir = tmp / f"w_{name}_{int(replace)}_{spec.replace(':', '_')}"
                    wdir.mkdir()
                    target = wdir / "target.dat"
                    if replace:
                        target.write_bytes(old_p.read_bytes())
                        os.chmod(target, 0o600)
                    env = os.environ.copy()
                    env["GPSTILES_FAULT"] = spec
                    env["GPSTILES_FORCE_1THREAD"] = "1"
                    r = run([fi_bin, *bargs, "-o", str(target), str(pts_p)], env=env)
                    leftovers = [p.name for p in wdir.iterdir() if p.name != "target.dat"]

                    if kind == "pre_clean":
                        assert r.returncode == 1, (name, replace, spec, r.returncode, r.stderr)
                        assert leftovers == [], f"clean failure leaked temp files: {leftovers}"
                        if replace:
                            assert target.exists() and sha256_file(target) == old_sha
                            assert (os.stat(target).st_mode & 0o777) == 0o600
                        else:
                            assert not target.exists()
                    elif kind == "kill_pre":
                        assert r.returncode == -signal.SIGKILL, (name, replace, spec, r.returncode)
                        if replace:
                            assert target.exists() and sha256_file(target) == old_sha
                        else:
                            assert not target.exists()
                    elif kind == "kill_post":
                        assert r.returncode == -signal.SIGKILL, (name, replace, spec, r.returncode)
                        assert target.exists() and sha256_file(target) == new_sha
                        rv = run([BIN, "verify", str(target)])
                        assert rv.returncode == 0, rv.stderr
                    elif kind == "dir_sync_err":
                        assert r.returncode == 1, (name, replace, spec, r.returncode, r.stderr)
                        assert "written, but directory sync failed" in r.stderr, r.stderr
                        assert target.exists() and sha256_file(target) == new_sha
                        assert leftovers == [], leftovers
                        rv = run([BIN, "verify", str(target)])
                        assert rv.returncode == 0, rv.stderr
                    elif kind == "dir_sync_ok":
                        assert r.returncode == 0, (name, replace, spec, r.returncode, r.stderr)
                        assert target.exists() and sha256_file(target) == new_sha
                        assert leftovers == [], leftovers

        # Preflight pread resilience on timed .pts (EINTR/short MUST succeed; EIO MUST report I/O error,
        # NOT misleading BUILD_BAD_TIME!), plus timed cmd_import fault cleanup & invalid env fail-closed!
        for pread_spec, want_rc in [("pread:1:eintr", 0), ("pread:1:short", 0), ("pread:1:eio", 1)]:
            pdir = tmp / f"preflight_{pread_spec.replace(':', '_')}"
            pdir.mkdir()
            env_p = os.environ.copy()
            env_p["GPSTILES_FAULT"] = pread_spec
            env_p["GPSTILES_FORCE_1THREAD"] = "1"
            rp = run([fi_bin, "build", "--format", "v2", "-o", str(pdir / "out.gpt2"), str(new_t_pts)], env=env_p)
            assert rp.returncode == want_rc, (pread_spec, rp.returncode, rp.stderr)
            if want_rc == 0:
                assert sha256_file(pdir / "out.gpt2") == sha256_file(new_v2t)
            else:
                assert "corrupt" not in rp.stderr.lower() and "timed" not in rp.stderr.lower(), rp.stderr
                assert not (pdir / "out.gpt2").exists()

        # Timed cmd_import atomic cleanup on write ENOSPC and fsync EIO (header backpatch path!)
        imp_csv = tmp / "imp_fault.csv"
        make_csv(imp_csv, 200)
        for imp_spec in ("write:1:enospc", "fsync_file:1:eio"):
            idir = tmp / f"imp_{imp_spec.replace(':', '_')}"
            idir.mkdir()
            env_i = os.environ.copy()
            env_i["GPSTILES_FAULT"] = imp_spec
            ri = run([fi_bin, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3",
                      "-o", str(idir / "out.pts"), str(imp_csv)], env=env_i)
            assert ri.returncode == 1, (imp_spec, ri.returncode, ri.stderr)
            assert list(idir.iterdir()) == [], f"import fault leaked files: {list(idir.iterdir())}"

        # Premature record-aligned EOF on regular untimed .pts MUST fail cleanly (never publish an
        # empty/partial dataset over an existing valid destination — real bug caught in Step 29 R2)!
        for rep in (False, True):
            edir = tmp / f"untimed_eof_{int(rep)}"
            edir.mkdir()
            target = edir / "target.gpt2"
            old_u_sha = sha256_file(old_v2u)
            if rep:
                target.write_bytes(old_v2u.read_bytes())
            env_e = os.environ.copy()
            env_e["GPSTILES_FAULT"] = "pread:2:eof"
            env_e["GPSTILES_FORCE_1THREAD"] = "1"
            reof = run([fi_bin, "build", "--format", "v2", "-o", str(target), str(new_u_pts)], env=env_e)
            assert reof.returncode == 1, (rep, reof.returncode, reof.stderr)
            leftovers = [p.name for p in edir.iterdir() if p.name != "target.gpt2"]
            assert leftovers == [], leftovers
            if rep:
                assert target.exists() and sha256_file(target) == old_u_sha
            else:
                assert not target.exists()

        # Malformed GPSTILES_FAULT spec (incl. sticky EINTR) MUST fail closed (exit 2)!
        for bad_spec in ("write:abc:enospc", "write:0:enospc", "rename:1:einval", "nope:1:eio", "pread:1:eintr:sticky"):
            env_b = os.environ.copy()
            env_b["GPSTILES_FAULT"] = bad_spec
            rb = run([fi_bin, "verify", str(new_v2t)], env=env_b)
            assert rb.returncode == 2 and "invalid GPSTILES_FAULT" in rb.stderr, (bad_spec, rb.returncode, rb.stderr)

        # Production binary RLIMIT_FSIZE byte-exact EFBIG (skipped under sanitizer runtime)
        if not IS_SAN:
            rdir = tmp / "rlimit"
            rdir.mkdir()
            target = rdir / "out.gpt2"
            target.write_bytes(old_v2t.read_bytes())
            old_sha = sha256_file(old_v2t)
            cap_bytes = max(1024, new_v2t.stat().st_size // 2)

            def set_fsize():
                resource.setrlimit(resource.RLIMIT_FSIZE, (cap_bytes, cap_bytes))

            r_efbig = run([BIN, "build", "--format", "v2", "-o", str(target), str(new_t_pts)], preexec_fn=set_fsize)
            assert r_efbig.returncode == 1, (r_efbig.returncode, r_efbig.stderr)
            assert sha256_file(target) == old_sha
            assert [p.name for p in rdir.iterdir()] == ["out.gpt2"]

        # Production binary calibrated real SIGKILL & SIGTERM (anti-vacuity: MUST kill >= 2 runs!)
        # Use 300k points outside sanitizers (~35ms on Apple Silicon) so build outlasts OS sleep jitter.
        big_n = 40000 if IS_SAN else 300000
        _, big_old = import_and_build(tmp, "big_old", 40000, fmt="v2", timed=True, lon_base=115.0)
        big_pts, big_new = import_and_build(tmp, "big_new", big_n, fmt="v2", timed=True, lon_base=116.5)
        big_old_sha = sha256_file(big_old)
        big_new_sha = sha256_file(big_new)
        t0 = time.monotonic()
        r_cal = run([BIN, "build", "--format", "v2", "-o", str(tmp / "cal.gpt2"), str(big_pts)])
        assert r_cal.returncode == 0
        t_med = max(0.004, time.monotonic() - t0)
        killed = 0
        delay_scale = 1.0
        for trial in range(16):
            kdir = tmp / f"kill_{trial}"
            kdir.mkdir()
            target = kdir / "out.gpt2"
            target.write_bytes(big_old.read_bytes())
            sig = signal.SIGTERM if trial % 4 == 0 else signal.SIGKILL
            p = subprocess.Popen([BIN, "build", "--format", "v2", "-o", str(target), str(big_pts)],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(t_med * delay_scale * (0.08 + 0.10 * (trial % 6)))
            try:
                p.send_signal(sig)
            except ProcessLookupError:
                pass
            rc = p.wait(timeout=15)
            got_sha = sha256_file(target)
            if rc == 0:
                assert got_sha == big_new_sha, (trial, got_sha)
                delay_scale = max(0.05, delay_scale * 0.5)
            else:
                assert rc == -sig, (trial, sig, rc)
                assert got_sha in (big_old_sha, big_new_sha), (trial, got_sha)
                killed += 1
            rv = run([BIN, "verify", str(target)])
            assert rv.returncode == 0, rv.stderr
            if sig == signal.SIGTERM and rc != 0:
                assert [x.name for x in kdir.iterdir()] == ["out.gpt2"], list(kdir.iterdir())
            if killed >= 4 and trial >= 5:
                break
        assert killed >= 2, f"async kill test was vacuous (killed={killed}, t_med={t_med:.4f}s)"


def test_no_raw_libc_alloc_or_io_calls_in_fault_covered_modules():
    """catches: future edits adding raw malloc/pread/fwrite/fsync/renameat calls in fault-covered
    src/*.c modules that silently bypass SQLite-style Nth-fault injection (step 29)"""
    covered = [
        "src/ahead.c", "src/area.c", "src/build.c", "src/cache.c", "src/gpt2.c", "src/import.c",
        "src/main.c", "src/radix.c", "src/render.c", "src/threadctx.c", "src/tilefile.c",
        "src/verify.c", "src/wm.c",
    ]
    funcs = {
        "malloc", "calloc", "realloc", "strdup", "posix_memalign",
        "pread", "fread", "fwrite", "fflush", "fclose", "ferror",
        "fsync", "fseeko", "ftruncate", "renameat", "tmpfile", "fdopen", "pthread_create",
    }
    tok_re = re.compile(
        r'/\*[\s\S]*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[A-Za-z_][A-Za-z0-9_]*|[^A-Za-z_/"\']+|.'
    )
    bad = []
    for rel in covered:
        src = (ROOT / rel).read_text(encoding="utf-8")
        tokens = tok_re.findall(src)
        for i, tok in enumerate(tokens):
            if tok not in funcs:
                continue
            prev = ""
            for j in range(i - 1, -1, -1):
                if not tokens[j].isspace():
                    prev = tokens[j]
                    break
            nxt = ""
            for j in range(i + 1, len(tokens)):
                if not tokens[j].isspace():
                    nxt = tokens[j]
                    break
            if nxt.startswith("(") and not prev.endswith(".") and not prev.endswith("->"):
                bad.append(f"{rel}:{tok}")
    assert not bad, f"raw libc calls bypassing src/sys.h found: {bad}"

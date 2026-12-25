"""End-to-end CLI and HTTP tests for Step 38 opt-in disjoint epoch segments, .gpsm manifests,
live dsview hot-reload, compaction merge, per-segment mutation detection, K=64 inline 304 latency,
and RLIMIT_NOFILE startup refusal."""

import collections
import concurrent.futures
import http.client
import json
import os
import pathlib
import random
import re
import resource
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tests" / "e2e"), str(ROOT / "tests" / "oracle")]
import box_rules  # noqa: E402
import browser  # noqa: E402
import format_ref  # noqa: E402  (the independent reader of docs/FORMAT.md)
BIN = os.environ.get("GPSTILES_BIN", str(ROOT / "build" / "gpstiles"))
FI_BIN = os.environ.get("GPSTILES_FI_BIN") or str(pathlib.Path(BIN).parent / "tests" / "gpstiles-fi")
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def run_cli(args, check=True, preexec_fn=None):
    return subprocess.run(
        [BIN] + [str(a) for a in args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=check,
        preexec_fn=preexec_fn,
    )


def build_epoch_seg(work, name, pts, grid=None, slot=None, time_step=60):
    raw_p = work / f"{name}.bin"
    pts_p = work / f"{name}.pts"
    out_p = work / f"{name}.gpt2"
    buf = bytearray()
    for lon, lat, ts in pts:
        buf += struct.pack("<ddq", lon, lat, ts)
    raw_p.write_bytes(buf)
    run_cli(["import", "--raw", "24", "--strict", "-o", pts_p, raw_p])
    cmd = ["build"]
    if grid is not None:
        cmd += ["--grid", grid]
        if slot is not None:
            cmd += ["--slot", str(slot)]
    else:
        cmd += ["--time-step", str(time_step)]
    cmd += ["-o", out_p, pts_p]
    run_cli(cmd)
    return out_p


def start_server(files, extra_args=None):
    cmd = [BIN, "serve", "--host", "127.0.0.1", "--port", "0"] + (extra_args or []) + [str(f) for f in files]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = proc.stdout.readline()
    m = re.search(r"http://127\.0\.0\.1:(\d+)/", line)
    if not m:
        err = proc.stderr.read()
        proc.kill()
        proc.wait()
        raise RuntimeError(f"server failed to start: stdout={line!r} stderr={err!r}")
    return proc, int(m.group(1))


def stop_server(proc):
    proc.terminate()
    try:
        _, err = proc.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate()
    return err


def http_req(port, path, method="GET", headers=None):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers=headers or {})
    try:
        with OPENER.open(req, timeout=15) as resp:
            return resp.status, {k.lower(): v for k, v in resp.headers.items()}, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, {k.lower(): v for k, v in e.headers.items()}, e.read()


def make_day_points(rng, day_base, step, n, lon0=-74.04, lat0=40.69):
    pts = []
    for i in range(n):
        if i < 6:
            # Shared coordinate across days exercises global (code, ts_sec) export tie-break
            lon, lat = -73.98, 40.75
        else:
            lon = lon0 + rng.random() * 0.12
            lat = lat0 + rng.random() * 0.12
        ts = day_base + (i % 600) * step + (i % 53)
        pts.append((lon, lat, ts))
    return pts


def test_cli_manifest_and_merge_workflow():
    """catches: CLI argument parsing, grid/slot enforcement, manifest add/drop/gc orphan rules, merge --compact & merge -o .gpt2, and transparent info/verify/count/render on .gpsm manifests (step 38)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-mancli-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3801)
        anchor, step = 1700000000, 60
        slot1_ep = anchor + 65536 * step

        s0 = build_epoch_seg(work, "d0", make_day_points(rng, anchor + 100 * step, step, 120),
                             grid=f"{anchor}:{step}", slot=0)
        s1 = build_epoch_seg(work, "d1", make_day_points(rng, anchor + 1500 * step, step, 140),
                             grid=f"{anchor}:{step}", slot=0)
        s2 = build_epoch_seg(work, "d2", make_day_points(rng, anchor + 3000 * step, step, 160),
                             grid=f"{anchor}:{step}", slot=0)
        s3 = build_epoch_seg(work, "d3", make_day_points(rng, slot1_ep + 200 * step, step, 100),
                             grid=f"{anchor}:{step}", slot=1)
        # Pre-1970 negative slot build must succeed cleanly
        neg_ep = -65536 * step
        s_neg = build_epoch_seg(work, "neg", make_day_points(rng, neg_ep + 120 * step, step, 40),
                                grid=f"0:{step}", slot=-1)
        assert "ok" in run_cli(["verify", s_neg]).stdout.lower()

        # Cross-slot input without matching slot MUST be rejected
        raw_cross = work / "cross.bin"
        pts_cross = work / "cross.pts"
        raw_cross.write_bytes(
            struct.pack("<ddq", -73.98, 40.75, anchor + 60) +
            struct.pack("<ddq", -73.98, 40.75, slot1_ep + 60)
        )
        run_cli(["import", "--raw", "24", "--strict", "-o", pts_cross, raw_cross])
        bad_build = run_cli(["build", "--grid", f"{anchor}:{step}", "-o", work / "bad.gpt2", pts_cross], check=False)
        assert bad_build.returncode != 0, "cross-slot build unexpectedly succeeded"

        mdir = work / "store"
        mdir.mkdir()
        man = mdir / "fleet.gpsm"
        # Place an unrelated .gpt2 file AND a user .tmp- file in store/ to prove manifest gc NEVER deletes unowned files!
        unrel = mdir / "unrelated-keep.gpt2"
        user_tmp = mdir / "fleet.tmp-2026-notes.txt"
        shutil.copy2(s0, unrel)
        user_tmp.write_text("user notes\n", encoding="utf-8")

        r_add = run_cli(["manifest", "add", man, s0, s1, s2, s3])
        assert "generation=1" in r_add.stdout and "segments=4" in r_add.stdout

        # Verify `info` prints epoch-slot metadata ONLY on `--grid` .gpt2 files, NOT on ordinary timed .gpt2!
        info_s0 = run_cli(["info", s0]).stdout
        assert f"grid_anchor={anchor}" in info_s0 and "slot_index=0" in info_s0 and "t_data_min=" in info_s0, info_s0
        s_plain = build_epoch_seg(work, "plain", make_day_points(rng, anchor + 100 * step, step, 30), time_step=step)
        info_plain = run_cli(["info", s_plain]).stdout
        assert "grid_anchor=" not in info_plain and "slot_index=" not in info_plain, info_plain

        # Transparent info, verify, count, render on .gpsm
        info_out = run_cli(["info", man]).stdout
        assert "520" in info_out and "segments" in info_out.lower()
        ver_out = run_cli(["verify", man]).stdout
        assert "segments=4" in ver_out and "points=520" in ver_out
        cnt_out = run_cli(["count", man, "0", "0", "0"]).stdout.strip()
        assert cnt_out == "points=520", f"unexpected count output: {cnt_out!r}"
        png_out = work / "tile0.png"
        run_cli(["render", man, "0", "0", "0", "-o", png_out])
        assert png_out.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"

        # Output-clobber refusal: render -o and merge -o MUST refuse overwriting an input manifest or segment!
        bad_ren = run_cli(["render", man, "0", "0", "0", "-o", man], check=False)
        assert bad_ren.returncode != 0, "render -o man unexpectedly overwrote input manifest"
        assert "segments=4" in run_cli(["verify", man]).stdout
        first_seg = sorted(mdir.glob("fleet.s*.gpt2"))[0]
        bad_ren_seg = run_cli(["render", man, "0", "0", "0", "-o", first_seg], check=False)
        assert bad_ren_seg.returncode != 0, "render -o seg unexpectedly overwrote input segment"
        bad_mrg_seg = run_cli(["merge", "-o", first_seg, man], check=False)
        assert bad_mrg_seg.returncode != 0, "merge -o seg unexpectedly overwrote input segment"

        # Merge --compact: 3 same-slot (slot 0) segments compact into 1, slot 1 stays 1 -> 2 total segments!
        r_cmp = run_cli(["merge", "--compact", man])
        assert "segments=2" in r_cmp.stdout and "points=520" in r_cmp.stdout
        ver_cmp = run_cli(["verify", man]).stdout
        assert "segments=2" in ver_cmp and "points=520" in ver_cmp

        # GC dry-run then real GC removes 3 superseded slot-0 segments, keeps 2 active + unrelated-keep.gpt2!
        r_dry = run_cli(["manifest", "gc", man, "--dry-run"]).stdout
        assert "removed=3" in r_dry and "dry_run=1" in r_dry, r_dry
        assert len(list(mdir.glob("fleet.s*.gpt2"))) == 5, "gc --dry-run unexpectedly deleted files"
        run_cli(["manifest", "gc", man])
        assert unrel.exists(), "manifest gc deleted an unrelated .gpt2 file!"
        assert user_tmp.exists(), "manifest gc deleted a user fleet.tmp-* file!"
        active_segs = sorted(p.name for p in mdir.glob("fleet.s*.gpt2"))
        assert len(active_segs) == 2, f"expected 2 owned segments after gc, got {active_segs}"

        # Private 0600 permissions MUST NOT widen to 0644 on merge --compact!
        priv_dir = work / "priv_store"
        priv_dir.mkdir()
        priv_man = priv_dir / "priv.gpsm"
        os.chmod(s0, 0o600)
        os.chmod(s1, 0o600)
        run_cli(["manifest", "add", priv_man, s0, s1])
        os.chmod(priv_man, 0o600)
        run_cli(["merge", "--compact", priv_man])
        priv_segs = sorted(priv_dir.glob("priv.s*.gpt2"))
        # New compacted segment MUST remain 0600 (no group/other bits)!
        for ps in priv_segs:
            assert (os.stat(ps).st_mode & 0o077) == 0, f"compacted segment widened mode: {oct(os.stat(ps).st_mode)}"
        os.chmod(s0, 0o644)
        os.chmod(s1, 0o644)

        # Damaged orphan healing: corrupt an unreferenced segment payload on disk, then re-add good copy -> MUST replace rotten file!
        heal_dir = work / "heal_store"
        heal_dir.mkdir()
        heal_man = heal_dir / "heal.gpsm"
        run_cli(["manifest", "add", heal_man, s0, s1])
        s0_in_heal = sorted(heal_dir.glob("heal.s0.*.gpt2"))[0]
        # Drop s0 (without gc) so s0_in_heal stays as an unreferenced file at canonical cname, then rot its payload!
        run_cli(["manifest", "drop", heal_man, "--file", s0_in_heal.name])
        with open(s0_in_heal, "r+b") as hf:
            hf.seek(512 + 8)
            b = hf.read(1)
            hf.seek(512 + 8)
            hf.write(bytes([b[0] ^ 0xFF]))
        # Re-add good s0 -> MUST detect rotten on-disk orphan and atomically replace it with verified copy!
        run_cli(["manifest", "add", heal_man, s0])
        assert "segments=2" in run_cli(["verify", heal_man]).stdout

        # Cross-manifest GC safety: create peer archive.gpsm referencing the same slot-0 segment basename,
        # drop slot-0 from fleet.gpsm, then run gc on fleet.gpsm -> peer's segment MUST remain untouched!
        archive_man = mdir / "archive.gpsm"
        slot0_seg = [p for p in mdir.glob("fleet.s0.*.gpt2")][0]
        # Copy fleet.gpsm (which references slot0_seg) as archive.gpsm in the same dir
        shutil.copy2(man, archive_man)

        # Drop oldest slot-0 segment from fleet.gpsm -> 1 segment left (slot 1, 100 pts)
        run_cli(["manifest", "drop", man, "--before", str(slot1_ep)])
        ver_drop = run_cli(["verify", man]).stdout
        assert "segments=1" in ver_drop and "points=100" in ver_drop
        run_cli(["manifest", "gc", man])
        assert slot0_seg.exists(), "manifest gc deleted a segment still referenced by peer archive.gpsm!"
        assert "segments=2" in run_cli(["verify", archive_man]).stdout
        archive_man.unlink()

        # Refusing to drop last remaining segment (K >= 1 invariant)
        bad_drop = run_cli(["manifest", "drop", man, "--before", str(slot1_ep + 99999999)], check=False)
        assert bad_drop.returncode != 0, "dropping all segments unexpectedly succeeded"

        # Merge -o single .gpt2 from same-slot segments with explicit --tmp DIR
        m_single = mdir / "slot0.gpsm"
        run_cli(["manifest", "add", m_single, s0, s1])
        merged_gpt2 = work / "merged.gpt2"
        tmp_dir = work / "mrg_tmp"
        tmp_dir.mkdir()
        run_cli(["merge", "-o", merged_gpt2, "--tmp", tmp_dir, "--grid", f"{anchor}:{step}", m_single])
        ver_mrg = run_cli(["verify", merged_gpt2]).stdout
        assert "points=260" in ver_mrg
        assert list(tmp_dir.iterdir()) == [], f"leaked temp files in --tmp dir: {list(tmp_dir.iterdir())}"

        # Lossy-step merge refusal: merging slot-0 + slot-1 segments (span > 65,536 * 60s) without --grid MUST fail!
        bad_lossy = run_cli(["merge", "-o", work / "lossy.gpt2", s0, s3], check=False)
        assert bad_lossy.returncode != 0, "lossy default timed merge unexpectedly widened time_step silently"
        # Explicit --grid with coarser step allows intentional coarser re-quantization cleanly!
        run_cli(["merge", "-o", work / "coarse.gpt2", "--grid", f"{anchor}:3600", s0, s3])
        assert "points=220" in run_cli(["verify", work / "coarse.gpt2"]).stdout


def test_notes_are_true_after_every_commit():
    """catches: a commit whose statistics or notes aren't those of its points, counted one by one by the independent Python reader; a manifest of step 38, which has no notes, refused or left without them; damaged notes used; or files left behind when one of several new segments is damaged (step 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-notes-") as td:
        work = pathlib.Path(td)
        rng = random.Random(4101)
        anchor, step = 1700000000, 60
        segs = []
        for k in range(6):
            pts = make_day_points(rng, anchor + (k * 1000 + 100) * step, step, 500)
            pts = [(-73.99 + (i % 80) * 0.001, 40.71, t) if i % 3 == 0 else (lon, lat, t) for i, (lon, lat, t) in enumerate(pts)]
            segs.append(build_epoch_seg(work, f"d{k}", pts, grid=f"{anchor}:{step}"))
        store = work / "store"
        store.mkdir()
        man = store / "fleet.gpsm"

        def check(points, segments):
            data = man.read_bytes()
            have = format_ref.decode_manifest(data)
            assert (have["count"], have["seg_count"], have["has_notes"]) == (points, segments, 1), have
            codes = sorted(c for e in have["entries"] for c in format_ref.decode_gpt2((store / e["filename"]).read_bytes())["codes"])
            head = struct.unpack_from("<4I4I25Q", data, 64)
            format_ref.check_stats_exact(codes, head[:4], head[4:8], head[8:], False)
            format_ref.check_notes(have["notes"], codes)
            assert "checksums=verified" in run_cli(["verify", man]).stdout

        run_cli(["manifest", "add", man, segs[0], segs[1], segs[4]])
        check(1500, 3)
        run_cli(["manifest", "add", man, segs[2]])  # between the others
        check(2000, 4)
        run_cli(["merge", "--rollup", man])
        check(2000, 4)
        run_cli(["manifest", "drop", man, "--before", str(anchor + 1050 * step)])
        check(1500, 3)
        run_cli(["merge", "--compact", man])
        check(1500, 1)

        # As step 38 wrote it: it is still read, and the next commit gives it notes.
        data = bytearray(man.read_bytes()[: -format_ref.NOTES_SIZE])
        struct.pack_into("<I", data, 20, 0)
        data[16:20] = data[320:324] = bytes(4)
        struct.pack_into("<I", data, 16, format_ref.u32_crc(bytes(data)[:512]))
        man.write_bytes(data)
        assert format_ref.decode_manifest(bytes(data))["has_notes"] == 0
        assert "points=1500" in run_cli(["verify", man]).stdout
        run_cli(["manifest", "add", man, segs[5]])
        check(2000, 2)

        # One of several new segments is damaged: nothing is committed, and nothing left behind.
        def folder():
            return sorted(f.name for f in store.iterdir()), man.read_bytes()

        before = folder()
        later = [build_epoch_seg(work, f"l{k}", make_day_points(rng, anchor + (k * 1000 + 100) * step, step, 50), grid=f"{anchor}:{step}")
                 for k in (7, 8)]
        bad = work / "bad.gpt2"
        data = bytearray(segs[0].read_bytes())
        data[520] ^= 1
        bad.write_bytes(data)
        r = run_cli(["manifest", "add", man, later[0], bad, later[1]], check=False)
        assert r.returncode == 1 and "bad.gpt2" in r.stderr and "CRC-32" in r.stderr, r
        assert folder() == before, "a refused commit changed the folder"

        # A wrong bit in the notes, and a wrong number with right checksums.
        data = bytearray(man.read_bytes())
        data[-1] ^= 1
        man.write_bytes(data)
        r = run_cli(["verify", man], check=False)
        assert r.returncode == 1 and "notes CRC-32" in r.stderr, r
        data[-1] ^= 1
        have = format_ref.decode_manifest(bytes(data))
        codes = collections.Counter(c for e in have["entries"] for c in format_ref.decode_gpt2((store / e["filename"]).read_bytes())["codes"])
        noted = have["notes"]["zooms"][24]["pixels"]  # at the finest zoom a pixel is a code, and no finer pixel contradicts it
        densest = max(n for code, n in codes.items() if code not in noted)
        assert densest > 1, "the data must have more than 64 places with several points"
        struct.pack_into("<Q", data, len(data) - format_ref.NOTES_SIZE + format_ref.NOTES_ZOOM_SIZE * 24, densest - 1)
        struct.pack_into("<I", data, 320, format_ref.u32_crc(bytes(data)[-format_ref.NOTES_SIZE :]))
        data[16:20] = bytes(4)
        struct.pack_into("<I", data, 16, format_ref.u32_crc(bytes(data)[:512]))
        man.write_bytes(data)
        assert run_cli(["info", man]).returncode == 0
        r = run_cli(["verify", man], check=False)
        assert r.returncode == 1 and "notes" in r.stderr and "wrong" in r.stderr, r


def test_the_reference_reader_takes_a_large_file_with_repeated_places():
    """catches: tools/format_ref.py stopping with a Python error at a file of more than 100,000 points with times, of
    which it doesn't read each time, when two of them are at one place"""
    with tempfile.TemporaryDirectory() as td:
        rng = random.Random(41)
        places = [(rng.uniform(-10, 10), rng.uniform(-10, 10)) for _ in range(50100)]
        path = build_epoch_seg(pathlib.Path(td), "large", [(x, y, 1700000000 + rng.randrange(5000)) for x, y in places for _ in range(2)])
        run_cli(["verify", path])
        got = format_ref.decode_gpt2(path.read_bytes())
        assert got["count"] == len(got["codes"]) == 100200 and not got["times_read"] and got["wm"]["buckets"] is None, got["count"]


def test_no_command_overwrites_a_file_of_a_manifest():
    """catches: import, build, demo, render or merge replacing a manifest, or a segment that one needs, with their own output; or a lock file left in a folder that has no manifest (step 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-overwrite-") as td:
        work = pathlib.Path(td)
        rng = random.Random(4103)
        day = make_day_points(rng, 1700000000, 60, 300)
        a = build_epoch_seg(work, "a", day, grid="1700000000:60")
        store, elsewhere = work / "store", work / "elsewhere"
        store.mkdir()
        elsewhere.mkdir()
        man = store / "fleet.gpsm"
        run_cli(["manifest", "add", man, a])
        segment, = store.glob("fleet.s*.gpt2")
        other = store / "FLEET.GPSM"  # the same file where names don't tell capitals apart, as on most Macs
        before = {p.name: p.read_bytes() for p in store.iterdir()}
        csv = work / "points.csv"
        csv.write_text("1.5,2.5\n", encoding="utf-8")
        commands = {
            "import": ["import", "--lon-col", "1", "--lat-col", "2", "-o", None, csv],
            "build": ["build", "--format", "v2", "-o", None, work / "a.pts"],
            "demo": ["demo", "--no-serve", "--count", "1000", "-o", None],
            "render": ["render", man, "0", "0", "0", "-o", None],
            "render a file": ["render", a, "0", "0", "0", "-o", None],
            "merge": ["merge", "-o", None, a],
        }
        for name, command in commands.items():
            for target in [man, segment] + ([other] if other.exists() else []):
                r = run_cli([target if part is None else part for part in command], check=False)
                assert r.returncode in (1, 2) and re.search("refusing to|is also the input file|use --compact to write", r.stderr), (name, r)
                assert {p.name: p.read_bytes() for p in store.iterdir()} == before, (name, target.name)
            run_cli([elsewhere / "out.gpt2" if part is None else part for part in command])
            assert [p.name for p in elsewhere.iterdir()] == ["out.gpt2"], (name, list(elsewhere.iterdir()))
        assert "ok" in run_cli(["verify", man]).stdout


def test_stopped_commands_leave_no_files():
    """catches: copies of every added file left in the folder by Ctrl-C, a closed terminal or `kill` while `manifest add` or `merge` works; or a commit cut in half: new files with their final names and the old manifest (step 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-stopped-") as td:
        work = pathlib.Path(td)
        rng = random.Random(4104)
        days = [build_epoch_seg(work, f"d{k}", make_day_points(rng, 1700000000 + k * 86400, 60, 60000), grid="1700000000:60")
                for k in range(3)]
        store = work / "store"
        store.mkdir()
        man = store / "fleet.gpsm"
        run_cli(["manifest", "add", man] + days)

        def folder():
            return {p.name: p.read_bytes() for p in store.iterdir()}

        def put_back():
            for p in store.iterdir():
                p.unlink()
            for name, data in before.items():
                (store / name).write_bytes(data)

        before = folder()
        commands = {
            "add": ["manifest", "add", store / "first.gpsm"] + [d for d in days for _ in range(8)],  # a day twice is refused at the end
            "compact": ["merge", "--compact", man],
            "rollup": ["merge", "--rollup", man],
            "merge": ["merge", "-o", store / "one.gpt2"] + days,
        }
        for name, command in commands.items():
            run_cli(command, check=name != "add")
            done = folder()
            assert (done == before) == (name == "add"), (name, sorted(done))
            put_back()
            stopped, wait = 0, 0.02
            for i, sig in enumerate((signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT) * 25):
                if i >= 12 and stopped >= 3:
                    break
                proc = subprocess.Popen([BIN] + [str(c) for c in command], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                while proc.poll() is None and not any(".mtmp-" in n for n in os.listdir(store)):
                    pass
                time.sleep(rng.random() * wait)
                proc.send_signal(sig)
                rc = proc.wait(timeout=30)
                left = folder()
                # Either nothing happened or everything did (the last steps are held together, then the signal arrives).
                assert left in (before, done), (name, sig, rc, sorted(set(left) ^ set(before)))
                if rc == -sig and left == before:
                    stopped += 1
                else:
                    wait *= 0.8  # too late: on this machine the command takes less time
                put_back()
            assert stopped >= 3, (name, stopped)

        # And exactly while the new files get their names: after each rename of a commit in turn.
        first = {"add": ["manifest", "add", store / "first.gpsm"] + days, "compact": commands["compact"], "rollup": commands["rollup"]}
        for name, command in first.items():
            run_cli(command)
            done = folder()
            put_back()
            renames = len(set(done) - set(before)) + (name != "add")
            for n in range(1, renames + 1):
                r = subprocess.run([FI_BIN] + [str(c) for c in command], capture_output=True, text=True,
                                   env=dict(os.environ, GPSTILES_FAULT=f"rename:{n}:term_after"))
                left = folder()
                assert r.returncode == -signal.SIGTERM and left == done, (name, n, renames, r, sorted(set(left) ^ set(done)))
                put_back()


def test_cli_merge_rollup():
    """catches: merge --rollup writing a file other people can read, writing it again for nothing, leaving it out of info, verify or gc, a manifest opened without it or with another in its place, output written over it, or options it can't obey accepted (step 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-rollup-") as td:
        work = pathlib.Path(td)
        rng = random.Random(4101)
        anchor, step = 1700000000, 60
        segs = [build_epoch_seg(work, f"d{k}", make_day_points(rng, anchor + (100 + 1500 * k) * step, step, 100 + 20 * k),
                                grid=f"{anchor}:{step}", slot=0) for k in range(4)]
        for seg in segs:
            os.chmod(seg, 0o600)
        man = work / "store" / "fleet.gpsm"
        man.parent.mkdir()

        def lines(*args):
            return dict(ln.split("=", 1) for ln in run_cli(["info", man, *args]).stdout.splitlines() if "=" in ln)

        def rollup_files():
            return sorted(man.parent.glob("fleet.rollup.*.gpt2"))

        run_cli(["manifest", "add", man, segs[0]])
        out = run_cli(["merge", "--rollup", man]).stdout
        assert "generation=1 " in out and "rollup" not in out.split(" ", 1)[1] and not rollup_files(), out
        run_cli(["manifest", "add", man, segs[1], segs[2]])
        os.chmod(man, 0o600)
        before = lines()
        assert "rollup_segments" not in before
        tmp = work / "tmp"
        tmp.mkdir()
        out = run_cli(["merge", "--rollup", "--tmp", tmp, "--mem", "8M", man]).stdout
        assert "generation=3 " in out and out.rstrip().endswith(" rollup_segments=3") and not list(tmp.iterdir()), out
        rollup, = rollup_files()
        assert rollup.stat().st_mode & 0o077 == 0, "rollup of private segments readable by others"
        after = lines()
        assert (after.pop("rollup_segments"), after.pop("rollup_points"), after.pop("rollup_bytes")) == (
            "3", "360", str(rollup.stat().st_size))
        assert {k for k in after if after[k] != before.get(k)} <= {"generation", "fingerprint"}, (before, after)
        assert run_cli(["verify", man]).stdout.rstrip().endswith(" rollup_segments=3")
        assert "time_index" not in run_cli(["info", rollup]).stdout and "points=360" in run_cli(["verify", rollup]).stdout

        # Nothing to do: the same generation, the same file
        stamp = man.stat().st_mtime_ns, man.read_bytes(), rollup.stat().st_mtime_ns
        assert "generation=3 " in run_cli(["merge", "--rollup", man]).stdout
        assert (man.stat().st_mtime_ns, man.read_bytes(), rollup.stat().st_mtime_ns) == stamp

        # What it refuses
        for args, why in ((["--rollup", "--compact", man], "no --compact"), (["--rollup", "-o", work / "x.gpsm", man], "-o"),
                          (["--rollup", "--grid", f"{anchor}:{step}", man], "--grid"), (["--rollup", man, man], "want one"),
                          (["--rollup", segs[0]], ".gpsm"), (["--rollup"], "usage")):
            r = run_cli(["merge", *args], check=False)
            assert r.returncode != 0 and why in r.stderr, (args, r)
        for args in (["render", man, "0", "0", "0", "-o", rollup], ["merge", "-o", rollup, man]):
            assert run_cli(args, check=False).returncode != 0, args
        r = run_cli(["manifest", "add", man, rollup], check=False)
        assert r.returncode != 0, "a rollup was added as a segment"
        assert (man.read_bytes(), rollup.stat().st_mtime_ns) == stamp[1:]

        # A manifest names its rollup, so it opens only with that one in place
        aside = work / "aside.gpt2"
        rollup.rename(aside)
        r = run_cli(["count", man, "0", "0", "0"], check=False)
        assert r.returncode != 0 and rollup.name in r.stderr, r
        shutil.copy2(segs[0], rollup)
        assert run_cli(["count", man, "0", "0", "0"], check=False).returncode != 0
        os.replace(aside, rollup)
        assert run_cli(["count", man, "0", "0", "0"]).stdout.strip() == "points=360"

        # Adding keeps it, gc keeps the one in use, dropping its points or its name removes it
        assert run_cli(["manifest", "add", man, segs[3]]).stdout.rstrip().endswith(" rollup_segments=3")
        assert run_cli(["merge", "--rollup", man]).stdout.rstrip().endswith(" rollup_segments=4")
        assert len(rollup_files()) == 2
        assert "removed=1 " in run_cli(["manifest", "gc", man]).stdout + " " and rollup_files() != [rollup]
        out = run_cli(["manifest", "drop", man, "--before", str(anchor + 1500 * step)]).stdout
        assert "segments=3 " in out and out.rstrip().endswith(" rollup=removed"), out
        run_cli(["merge", "--rollup", man])
        name = [p.name for p in rollup_files() if p.name.encode() in man.read_bytes()]
        assert len(name) == 1
        out = run_cli(["manifest", "drop", man, "--file", name[0]]).stdout
        assert "dropped=1 " in out and "segments=3 " in out and "points=420" in out and out.rstrip().endswith(" rollup=removed"), out
        assert "rollup" not in run_cli(["verify", man]).stdout.split(" ", 1)[1]


def test_http_three_way_parity_and_multislot():
    """catches: HTTP response divergence between monolith .gpt2, multi-segment .gpsm, merge --compact .gpsm, and .gpsm with a rollup of all or some segments, across tiles (.png/diff/.counts), /count, /histogram, /hotspots, /export.csv, ?poly=, /api/datasets, /tilejson.json, and cross-slot queries (steps 38, 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-manpar-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3802)
        anchor, step = 1700000000, 60
        d0 = make_day_points(rng, anchor + 100 * step, step, 250)
        d1 = make_day_points(rng, anchor + 2000 * step, step, 250)
        d2 = make_day_points(rng, anchor + 4000 * step, step, 250)
        all_pts = d0 + d1 + d2

        mono = build_epoch_seg(work, "mono", all_pts, grid=f"{anchor}:{step}", slot=0)
        s0 = build_epoch_seg(work, "s0", d0, grid=f"{anchor}:{step}", slot=0)
        s1 = build_epoch_seg(work, "s1", d1, grid=f"{anchor}:{step}", slot=0)
        s2 = build_epoch_seg(work, "s2", d2, grid=f"{anchor}:{step}", slot=0)

        d_multi = work / "m_multi"
        d_cmp = work / "m_cmp"
        d_mslot = work / "m_mslot"
        for d in (d_multi, d_cmp, d_mslot):
            d.mkdir()
        multi = d_multi / "multi.gpsm"
        comp = d_cmp / "compact.gpsm"
        run_cli(["manifest", "add", multi, s0, s1, s2])
        run_cli(["merge", "--compact", "-o", comp, multi])
        rolled = work / "m_rolled" / "rolled.gpsm"
        partly = work / "m_partly" / "partly.gpsm"
        for m, before, after in ((rolled, [s0, s1, s2], []), (partly, [s0, s1], [s2])):
            m.parent.mkdir()
            run_cli(["manifest", "add", m] + before)
            run_cli(["merge", "--rollup", m])
            for seg in after:
                run_cli(["manifest", "add", m, seg])

        # Also a 2-slot manifest (slot 0 + slot 1) to exercise cross-slot HTTP queries!
        slot1_ep = anchor + 65536 * step
        d_s1 = make_day_points(rng, slot1_ep + 300 * step, step, 150)
        s_slot1 = build_epoch_seg(work, "s_slot1", d_s1, grid=f"{anchor}:{step}", slot=1)
        mslot = d_mslot / "mslot.gpsm"
        run_cli(["manifest", "add", mslot, s0, s_slot1])

        same = ("mono", "multi", "compact", "rolled", "partly")
        proc, port = start_server([mono, multi, comp, rolled, partly, mslot])
        try:
            st, _, body = http_req(port, "/api/datasets")
            assert st == 200
            ds_map = {d["id"]: d for d in json.loads(body)["datasets"]}
            assert set(ds_map.keys()) == {*same, "mslot"}
            for key in ("points", "bounds", "time"):
                assert all(ds_map[i][key] == ds_map["mono"][key] for i in same), (key, ds_map)
            for m, covered in ((rolled, 3), (partly, 2)):
                storage = ds_map[m.stem]["storage"]
                rollup_file, = m.parent.glob("*.rollup.*.gpt2")
                assert (storage["segments"], storage["rollup_segments"], storage["rollup_bytes"]) == (
                    3, covered, rollup_file.stat().st_size), storage
            assert "rollup_segments" not in ds_map["multi"]["storage"]
            assert "segments" not in ds_map["mono"]["storage"]
            assert ds_map["multi"]["storage"]["segments"] == 3
            assert ds_map["compact"]["storage"]["segments"] == 1
            assert ds_map["mslot"]["storage"]["segments"] == 2
            assert ds_map["mslot"]["points"] == 400

            t_a = anchor + 1500 * step
            t_b = anchor + 4300 * step
            t_a2 = anchor + 200 * step
            t_b2 = anchor + 2200 * step
            bbox = "-74.03,40.70,-73.92,40.80"
            poly = "-74.03,40.70,-73.93,40.71,-73.92,40.79,-74.02,40.78"

            # Tile PNG (untimed, timed, diff, ?max=) and .counts (untimed, timed) — byte-exact across all of them!
            tile_paths = [
                "/tiles/{id}/0/0/0.png",
                f"/tiles/{{id}}/0/0/0.png?t0={t_a}&t1={t_b}",
                f"/tiles/{{id}}/0/0/0.png?t0={t_a}&t1={t_b}&t0b={t_a2}&t1b={t_b2}",
                "/tiles/{id}/0/0/0.png?max=25",
                "/tiles/{id}/10/301/385.png",
                "/tiles/{id}/0/0/0.counts",
                f"/tiles/{{id}}/0/0/0.counts?t0={t_a}&t1={t_b}",
            ]
            for tmpl in tile_paths:
                res = [http_req(port, tmpl.format(id=dsid)) for dsid in same]
                for s, _, _ in res:
                    assert s == 200, (tmpl, s)
                assert len({r[2] for r in res}) == 1, f"byte mismatch on {tmpl}"
                assert len({r[1].get("x-points") for r in res}) == 1

            # Analytics endpoints (/count, /histogram, /hotspots, /export.csv) — box & ?poly=
            api_paths = [
                f"/api/datasets/{{id}}/count?bbox={bbox}",
                f"/api/datasets/{{id}}/count?bbox={bbox}&t0={t_a}&t1={t_b}",
                f"/api/datasets/{{id}}/count?poly={poly}",
                f"/api/datasets/{{id}}/count?poly={poly}&t0={t_a}&t1={t_b}",
                f"/api/datasets/{{id}}/histogram?bbox={bbox}&bins=64",
                f"/api/datasets/{{id}}/histogram?bbox={bbox}&bins=128",
                f"/api/datasets/{{id}}/histogram?bbox={bbox}&bins=256",
                f"/api/datasets/{{id}}/histogram?poly={poly}&bins=128",
                f"/api/datasets/{{id}}/hotspots?bbox={bbox}&k=4",
                f"/api/datasets/{{id}}/hotspots?bbox={bbox}&t0={t_a}&t1={t_b}&k=4",
                f"/api/datasets/{{id}}/hotspots?bbox={bbox}&t0={t_a}&t1={t_b}&t0b={t_a2}&t1b={t_b2}&k=4",
                f"/api/datasets/{{id}}/export.csv?bbox={bbox}&t0={t_a}&t1={t_b}&include_time=1&limit=500",
                f"/api/datasets/{{id}}/export.csv?poly={poly}&t0={t_a}&t1={t_b}&include_time=1&limit=500",
            ]
            for tmpl in api_paths:
                res = [http_req(port, tmpl.format(id=dsid)) for dsid in same]
                for s, _, _ in res:
                    assert s == 200, (tmpl, s)
                if "export.csv" in tmpl:
                    assert len({r[2] for r in res}) == 1, f"CSV mismatch on {tmpl}"
                else:
                    docs = [json.loads(r[2]) for r in res]
                    for doc in docs:
                        doc.pop("id", None)
                        doc.pop("dataset", None)
                    assert all(doc == docs[0] for doc in docs), f"JSON mismatch on {tmpl}: {docs}"

            # Cross-slot manifest queries (span slot 0 + slot 1!) verified against independent Python oracle!
            s_mc, _, b_mc = http_req(port, f"/api/datasets/mslot/count?bbox=-74.1,40.6,-73.8,40.9&t0={anchor}&t1={slot1_ep + 1000 * step}")
            assert s_mc == 200 and json.loads(b_mc)["count"] == 400
            s_mh, _, b_mh = http_req(port, "/api/datasets/mslot/histogram?bbox=-74.1,40.6,-73.8,40.9&bins=128")
            assert s_mh == 200
            mh_doc = json.loads(b_mh)
            assert sum(mh_doc["counts"]) == 400 and len(mh_doc["counts"]) == 128
            # Independent brute-force Python oracle: the shortest power-of-two bins, on the grid, that cover the data in 128
            buckets = [(ts - anchor) // step for _, _, ts in d0 + d_s1]
            width = 1
            while max(buckets) // width - min(buckets) // width + 1 > 128:
                width *= 2
            first = min(buckets) // width
            exp_hist = [0] * 128
            for b in buckets:
                exp_hist[b // width - first] += 1
            assert mh_doc["counts"] == exp_hist, f"cross-slot histogram mismatch vs Python oracle"
            assert (mh_doc["bin_buckets"], mh_doc["bin_seconds"], mh_doc["t_step"]) == (width, width * step, step)
            assert mh_doc["t_epoch"] == anchor + first * width * step and exp_hist[0] > 0
            assert mh_doc["active_bins"] == max(buckets) // width - first + 1 and mh_doc["t_max"] == anchor + max(buckets) * step

            # Independent cross-slot polygon export count & monotonic ordering check
            s_mp, _, b_mp = http_req(port, f"/api/datasets/mslot/count?poly={poly}")
            assert s_mp == 200
            poly_want = json.loads(b_mp)["count"]
            s_me, _, b_me = http_req(port, f"/api/datasets/mslot/export.csv?poly={poly}&include_time=1&limit=500")
            assert s_me == 200 and b_me.startswith(b"lon,lat,time_utc\n")
            csv_lines = [ln for ln in b_me.decode("utf-8").splitlines()[1:] if ln]
            assert len(csv_lines) == poly_want, f"cross-slot poly CSV rows {len(csv_lines)} != count {poly_want}"
            # Verify rows are globally sorted by (morton_code, time_utc) — identical coords must have nondecreasing timestamps!
            prev_coord_ts = {}
            for ln in csv_lines:
                lo_s, la_s, ts_s = ln.split(",")
                key = (lo_s, la_s)
                if key in prev_coord_ts:
                    assert ts_s >= prev_coord_ts[key], f"unsorted cross-slot poly export for {key}: {ts_s} < {prev_coord_ts[key]}"
                prev_coord_ts[key] = ts_s
        finally:
            stop_server(proc)


def test_live_hot_reload_50_commits_storm():
    """catches: data races, UAF on dsview_release, broken CONN_RELOAD_WAIT parking, stale ETag/304 across manifest generations, or corrupt manifest replacement poisoning live readers during 50 consecutive atomic commits, rollups among them (steps 38, 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-storm-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3803)
        anchor, step = 1700000000, 60
        is_san = os.environ.get("GPSTILES_SANITIZER") == "1"
        pts_per_seg = 40 if is_san else 60
        n_workers = 4 if is_san else 6

        # Pre-build 42 disjoint epoch segments so 50 commits (adds, drops, compacts) execute linearly!
        segs = []
        for k in range(42):
            base = anchor + (k * 1200 + 50) * step
            segs.append(build_epoch_seg(work, f"seg{k}", make_day_points(rng, base, step, pts_per_seg),
                                        grid=f"{anchor}:{step}", slot=0))

        store = work / "live_dir"
        store.mkdir()
        man = store / "live.gpsm"
        run_cli(["manifest", "add", man, segs[0]])

        proc, port = start_server([man])
        # Capture pre-storm ETag at generation 1 to verify post-storm If-None-Match invalidation!
        st_pre, rh_pre, _ = http_req(port, "/tiles/live/0/0/0.png")
        assert st_pre == 200 and "etag" in rh_pre
        pre_storm_etag = rh_pre["etag"]
        stop_ev = threading.Event()
        errors = []
        ok_reqs = [0]
        ok_lock = threading.Lock()
        poly = "-74.03,40.70,-73.93,40.71,-73.92,40.79,-74.02,40.78"

        def client_worker(tid):
            last_etag = None
            idx = tid
            while not stop_ev.is_set():
                try:
                    kind = idx % 7
                    idx += 1
                    if kind == 0:
                        hdrs = {"If-None-Match": last_etag} if last_etag else {}
                        st, rh, _ = http_req(port, "/tiles/live/0/0/0.png", headers=hdrs)
                        if st not in (200, 304):
                            errors.append(f"t{tid} tile.png status={st}")
                            return
                        if st == 200 and "etag" in rh:
                            last_etag = rh["etag"]
                    elif kind == 1:
                        st, _, _ = http_req(port, "/tiles/live/0/0/0.counts")
                        if st != 200:
                            errors.append(f"t{tid} tile.counts status={st}")
                            return
                    elif kind == 2:
                        st, _, body = http_req(port, "/api/datasets")
                        if st != 200 or "live" not in body.decode("utf-8"):
                            errors.append(f"t{tid} /api/datasets status={st}")
                            return
                    elif kind == 3:
                        st, _, body = http_req(port, "/api/datasets/live/count?bbox=-74.1,40.6,-73.8,40.9")
                        if st != 200 or json.loads(body)["count"] <= 0:
                            errors.append(f"t{tid} /count status={st}")
                            return
                    elif kind == 4:
                        st, _, body = http_req(port, "/api/datasets/live/histogram?bbox=-74.1,40.6,-73.8,40.9&bins=64")
                        if st != 200 or sum(json.loads(body)["counts"]) <= 0:
                            errors.append(f"t{tid} /histogram status={st}")
                            return
                    elif kind == 5:
                        st, _, body = http_req(port, f"/api/datasets/live/count?poly={poly}")
                        if st != 200 or "count" not in json.loads(body):
                            errors.append(f"t{tid} /count?poly status={st}")
                            return
                    else:
                        st, rh, body = http_req(port, "/api/datasets/live/export.csv?bbox=-74.1,40.6,-73.8,40.9&include_time=1&limit=30")
                        if st != 200 or not body.startswith(b"lon,lat,time_utc\n"):
                            errors.append(f"t{tid} /export.csv status={st}")
                            return
                        lines = [ln for ln in body.decode("utf-8").splitlines()[1:] if ln]
                        xrows = int(rh.get("x-rows", "-1"))
                        if xrows != len(lines) or xrows <= 0 or xrows > 30:
                            errors.append(f"t{tid} /export.csv x-rows={xrows} lines={len(lines)}")
                            return
                        prev_ts = {}
                        for ln in lines:
                            parts = ln.split(",")
                            if len(parts) != 3:
                                errors.append(f"t{tid} /export.csv bad row {ln!r}")
                                return
                            ck = (parts[0], parts[1])
                            if ck in prev_ts and parts[2] < prev_ts[ck]:
                                errors.append(f"t{tid} /export.csv unsorted ts {parts[2]} < {prev_ts[ck]}")
                                return
                            prev_ts[ck] = parts[2]
                    with ok_lock:
                        ok_reqs[0] += 1
                except Exception as exc:
                    errors.append(f"t{tid} exc={exc!r}")
                    return

        threads = [threading.Thread(target=client_worker, args=(i,), daemon=True) for i in range(n_workers)]
        for t in threads:
            t.start()
        try:
            # Perform 50 consecutive atomic manifest commits while 4..6 clients hammer live HTTP endpoints!
            commits = 0
            next_seg = 1
            rollups = rolled_adds = 0
            active_segs = [(0, 0, pts_per_seg)]  # (first_k, last_k, n_pts)
            while commits < 50:
                assert not errors, f"worker errors at commit {commits}: {errors[:3]}"
                # Mid-storm (at commit 25): atomically rename a corrupt garbage file over live.gpsm!
                # Readers MUST keep serving 200/304 cleanly from prior pinned dsview without failing!
                if commits == 25:
                    saved_man = man.read_bytes()
                    corrupt_tmp = store / "live.gpsm.badtmp"
                    corrupt_tmp.write_bytes(b"NOT_A_VALID_GPSM_MANIFEST" * 30)
                    os.replace(corrupt_tmp, man)
                    time.sleep(0.15)
                    assert not errors, f"corrupt atomic rename poisoned live readers: {errors[:3]}"
                    # Verify /healthz stays 200 while old valid view is pinned!
                    hst, _, _ = http_req(port, "/healthz")
                    assert hst == 200, f"healthz failed during corrupt manifest rename: {hst}"
                    # Restore valid manifest atomically before continuing commits
                    restore_tmp = store / "live.gpsm.resttmp"
                    restore_tmp.write_bytes(saved_man)
                    os.replace(restore_tmp, man)

                if len(active_segs) >= 3 and (commits % 4 == 3):
                    # Drop oldest segment (strictly before active_segs[1]'s start!)
                    cutoff = anchor + (active_segs[1][0] * 1200 + 50) * step
                    run_cli(["manifest", "drop", man, "--before", str(cutoff)])
                    active_segs.pop(0)
                    commits += 1
                elif len(active_segs) >= 3 and (commits % 9 == 5):
                    # Compact all current same-slot segments into 1!
                    run_cli(["merge", "--compact", man])
                    total_p = sum(x[2] for x in active_segs)
                    active_segs = [(active_segs[0][0], active_segs[-1][1], total_p)]
                    commits += 1
                elif len(active_segs) >= 2 and commits % 4 == 1:
                    assert f" rollup_segments={len(active_segs)}" in run_cli(["merge", "--rollup", man]).stdout
                    rollups += 1
                    commits += 1
                else:
                    assert next_seg < len(segs), f"ran out of prebuilt segments at commit {commits}"
                    rolled_adds += "rollup_segments=" in run_cli(["manifest", "add", man, segs[next_seg]]).stdout
                    active_segs.append((next_seg, next_seg, pts_per_seg))
                    next_seg += 1
                    commits += 1
                time.sleep(0.01)

            assert rollups >= 5 and rolled_adds >= 5, (rollups, rolled_adds)
            # Give reactor reload worker time to settle final generation & verify final exact point count!
            expected_pts = sum(x[2] for x in active_segs)
            settled = False
            for _ in range(80):
                st, _, body = http_req(port, "/api/datasets/live")
                if st == 200:
                    doc = json.loads(body)
                    if doc["points"] == expected_pts and doc["storage"]["generation"] >= 51:
                        settled = True
                        break
                time.sleep(0.025)
            assert settled, f"server did not settle to expected_pts={expected_pts}, last={body!r}"
            # Pre-storm generation-1 ETag MUST return 200 with a fresh ETag (never a stale 304!), and fresh ETag returns 304!
            st_inm, rh_inm, _ = http_req(port, "/tiles/live/0/0/0.png", headers={"If-None-Match": pre_storm_etag})
            assert st_inm == 200, f"pre-storm ETag returned stale {st_inm} after 50 commits!"
            new_etag = rh_inm.get("etag")
            assert new_etag and new_etag != pre_storm_etag, f"ETag did not advance across commits: {new_etag}"
            st_304, _, _ = http_req(port, "/tiles/live/0/0/0.png", headers={"If-None-Match": new_etag})
            assert st_304 == 304, f"fresh post-storm ETag returned {st_304} instead of 304"
            st_c, _, body_c = http_req(port, "/api/datasets/live/count?bbox=-74.1,40.6,-73.8,40.9")
            assert st_c == 200 and json.loads(body_c)["count"] == expected_pts
            st_h, _, _ = http_req(port, "/healthz")
            assert st_h == 200
        finally:
            stop_ev.set()
            for t in threads:
                t.join(timeout=5)
            stop_server(proc)
        assert not errors, f"hot-reload storm errors: {errors[:5]}"
        assert ok_reqs[0] >= 50, f"too few concurrent requests served ({ok_reqs[0]})"


def test_per_segment_mutation_matrix_and_healthz():
    """catches: missed mutation or corruption detection on manifest, seg 0, middle seg, last seg, ctime-only tamper, or superblock CRC corruption, or stale 304 returned after tamper; also verifies healthy chmod recovers inline 304; the same for a rollup (steps 38, 41)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-manmut-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3804)
        anchor, step = 1700000000, 60
        s0 = build_epoch_seg(work, "s0", make_day_points(rng, anchor + 100 * step, step, 120),
                             grid=f"{anchor}:{step}", slot=0)
        s1 = build_epoch_seg(work, "s1", make_day_points(rng, anchor + 1500 * step, step, 120),
                             grid=f"{anchor}:{step}", slot=0)
        s2 = build_epoch_seg(work, "s2", make_day_points(rng, anchor + 3000 * step, step, 120),
                             grid=f"{anchor}:{step}", slot=0)
        base_dir = work / "base"
        base_dir.mkdir()
        run_cli(["manifest", "add", base_dir / "mut.gpsm", s0, s1, s2])
        seg_names = sorted(p.name for p in base_dir.glob("mut.s*.gpt2"))
        assert len(seg_names) == 3

        rolled_dir = work / "rolled"
        shutil.copytree(base_dir, rolled_dir)
        run_cli(["merge", "--rollup", rolled_dir / "mut.gpsm"])
        rollup_name, = (p.name for p in rolled_dir.glob("mut.rollup.*.gpt2"))

        def clone_case(cname, src=base_dir):
            d = work / cname
            shutil.copytree(src, d)
            return d, d / "mut.gpsm"

        # (a) Healthy chmod on middle segment: ctime changes, header intact -> recovers inline 304 & /healthz 200!
        d_ch, m_ch = clone_case("case_chmod")
        proc, port = start_server([m_ch])
        try:
            st, rh, _ = http_req(port, "/tiles/mut/0/0/0.png")
            assert st == 200
            etag = rh["etag"]
            assert http_req(port, "/tiles/mut/0/0/0.png", headers={"If-None-Match": etag})[0] == 304
            time.sleep(0.03)
            os.chmod(d_ch / seg_names[1], 0o640)
            # First request triggers worker header verification; next returns 304 and /healthz stays 200!
            st1, _, _ = http_req(port, "/tiles/mut/0/0/0.png", headers={"If-None-Match": etag})
            assert st1 in (200, 304)
            st2, _, _ = http_req(port, "/tiles/mut/0/0/0.png", headers={"If-None-Match": etag})
            assert st2 == 304, f"expected 304 recovery after healthy chmod, got {st2}"
            assert http_req(port, "/healthz")[0] == 200
        finally:
            stop_server(proc)

        # (b..e) In-place mutation of seg 0, seg 1 (middle), seg 2 (last), manifest file, AND ctime-only tamper!
        cases = [
            ("case_seg0", seg_names[0], False),
            ("case_seg1", seg_names[1], False),
            ("case_seg2", seg_names[2], False),
            ("case_man_inplace", "mut.gpsm", False),
            ("case_ctime_tamper", seg_names[1], True),
            ("case_rollup", rollup_name, False),
            ("case_rolled_seg", seg_names[1], False),  # the tile comes from the rollup, but later answers may not
        ]
        for cname, target_name, restore_mtime in cases:
            dc, mc = clone_case(cname, rolled_dir if cname.startswith("case_roll") else base_dir)
            proc, port = start_server([mc])
            try:
                st, rh, _ = http_req(port, "/tiles/mut/0/0/0.png")
                assert st == 200
                etag = rh["etag"]
                target = dc / target_name
                orig_st = os.stat(target)
                time.sleep(0.03)
                # Flip byte 16 in place (same inode, same size!)
                with open(target, "r+b") as f:
                    f.seek(16)
                    b = f.read(1)
                    f.seek(16)
                    f.write(bytes([b[0] ^ 0xFF]))
                    f.flush()
                    os.fsync(f.fileno())
                if restore_mtime:
                    # Restore exact original mtime so ONLY ctime changed while header bytes were tampered!
                    os.utime(target, ns=(orig_st.st_atime_ns, orig_st.st_mtime_ns))
                st_bad, hdr_bad, _ = http_req(port, "/tiles/mut/0/0/0.png", headers={"If-None-Match": etag})
                assert st_bad == 500, f"{cname}: expected 500 after tamper, got {st_bad}"
                assert "no-store" in hdr_bad.get("cache-control", ""), f"{cname}: missing no-store"
                st_hz, _, _ = http_req(port, "/healthz")
                assert st_hz == 503, f"{cname}: expected /healthz 503, got {st_hz}"
            finally:
                stop_server(proc)

        # (f) Corrupt superblock payload CRC inside middle segment (header intact, open succeeds, lazy CRC fails!)
        d_crc, m_crc = clone_case("case_crc")
        seg1_path = d_crc / seg_names[1]
        with open(seg1_path, "r+b") as f:
            f.seek(512 + 16)  # Inside superblock 0 payload (header CRC remains valid!)
            b = f.read(1)
            f.seek(512 + 16)
            f.write(bytes([b[0] ^ 0x80]))
            f.flush()
        proc, port = start_server([m_crc])
        try:
            st_exp, hdr_exp, _ = http_req(port, "/api/datasets/mut/export.csv?bbox=-74.1,40.6,-73.8,40.9&limit=500")
            assert st_exp == 500, f"expected 500 on corrupt superblock CRC, got {st_exp}"
            assert "no-store" in hdr_exp.get("cache-control", "")
            assert http_req(port, "/healthz")[0] == 503
            # Latched corrupt -> tile request with If-None-Match MUST also return 500!
            st_t, _, _ = http_req(port, "/tiles/mut/0/0/0.png", headers={"If-None-Match": '"0000000000000000-0000000000000000"'})
            assert st_t == 500
        finally:
            stop_server(proc)


def test_k64_inline_304_latency_and_limit():
    """catches: K=64 manifest cap regression, K=65 acceptance, broken reactor inline 304 fast-path, or slow per-request stat overhead on K=64 inline 304 responses (step 38)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-k64-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3805)
        anchor, step = 1700000000, 60
        segs = []
        for k in range(65):
            base = anchor + (k * 800 + 20) * step
            segs.append(build_epoch_seg(work, f"k{k}", make_day_points(rng, base, step, 12),
                                        grid=f"{anchor}:{step}", slot=0))
        store = work / "k64_dir"
        store.mkdir()
        man = store / "k64.gpsm"
        # Add 64 segments in batches of 32
        run_cli(["manifest", "add", man] + segs[:32])
        run_cli(["manifest", "add", man] + segs[32:64])
        ver = run_cli(["verify", man]).stdout
        assert "segments=64" in ver and f"points={64 * 12}" in ver

        # Adding a 65th segment MUST fail cleanly!
        bad65 = run_cli(["manifest", "add", man, segs[64]], check=False)
        assert bad65.returncode != 0, "K=65 segment was unexpectedly accepted!"

        proc, port = start_server([man])
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            conn.request("GET", "/tiles/k64/0/0/0.png")
            r0 = conn.getresponse()
            _ = r0.read()
            assert r0.status == 200
            etag = r0.getheader("ETag")
            assert etag and etag.startswith('"')

            # Warmup 10 keep-alive 304s, then measure 200 sequential keep-alive inline 304 latencies!
            for _ in range(10):
                conn.request("GET", "/tiles/k64/0/0/0.png", headers={"If-None-Match": etag})
                rw = conn.getresponse()
                _ = rw.read()
                assert rw.status == 304

            times_ms = []
            for _ in range(200):
                t0 = time.perf_counter()
                conn.request("GET", "/tiles/k64/0/0/0.png", headers={"If-None-Match": etag})
                r = conn.getresponse()
                _ = r.read()
                dt_ms = (time.perf_counter() - t0) * 1000.0
                assert r.status == 304
                times_ms.append(dt_ms)
            conn.close()

            p50 = statistics.median(times_ms)
            # Python HTTP client round-trip adds ~0.04 ms on localhost; verify fast inline 304 when unsanitized.
            if os.environ.get("GPSTILES_SANITIZER") != "1":
                assert p50 <= 1.0, f"K=64 inline 304 p50 too high: {p50:.3f} ms"
        finally:
            stop_server(proc)


def test_rlimit_nofile_startup_refusal():
    """catches: silent runtime fd exhaustion instead of refusing startup with an actionable RLIMIT_NOFILE message when serving manifests under low fd limits (step 38)."""
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-nofile-") as td:
        work = pathlib.Path(td)
        rng = random.Random(3806)
        anchor, step = 1700000000, 60
        s0 = build_epoch_seg(work, "s0", make_day_points(rng, anchor + 100 * step, step, 20),
                             grid=f"{anchor}:{step}", slot=0)
        store = work / "nf"
        store.mkdir()
        man = store / "nf.gpsm"
        run_cli(["manifest", "add", man, s0])

        def lower_nofile():
            resource.setrlimit(resource.RLIMIT_NOFILE, (128, 128))

        res = run_cli(["serve", "--host", "127.0.0.1", "--port", "0", man], check=False, preexec_fn=lower_nofile)
        assert res.returncode != 0, "serve with manifest unexpectedly succeeded under RLIMIT_NOFILE=128"
        assert "RLIMIT_NOFILE" in res.stderr, f"expected RLIMIT_NOFILE error, got stderr={res.stderr!r}"


def test_the_page_draws_a_histogram_where_its_points_are():
    """catches: bars, peaks and times under the mouse placed by the histogram's first bin instead of the slider's first step, so that a segmented dataset's page names the wrong hour (step 41)"""
    if not browser.available():
        print("SKIPPED: no Chrome")
        return
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-manpage-") as td:
        work = pathlib.Path(td)
        anchor, step, first, steps = 1700000000, 60, 1003, 2000  # the first point is inside a bin: 8 steps per bin, edges at multiples of 8
        many = [1 + (i * 7) % 5 + (40 if i == 1234 else 0) for i in range(steps)]
        parts = []
        for name, part in (("a", range(0, 900)), ("b", range(900, steps))):
            points = [(-73.98, 40.75, anchor + (first + i) * step) for i in part for _ in range(many[i])]
            parts.append(build_epoch_seg(work, name, points, grid=f"{anchor}:{step}"))
        run_cli(["manifest", "add", work / "page.gpsm", *parts])
        proc, port = start_server([work / "page.gpsm"])
        try:
            with browser.Browser(1200, 800) as chrome:
                chrome.open(f"http://127.0.0.1:{port}/#page/12/40.75/-73.98")
                chrome.wait("state.hist && state.hist.total > 0 && state.peaks.length > 0")
                assert chrome.js("[state.time.min, state.time.maxBucket]") == [anchor + first * step, steps - 1]
                bins = chrome.js("state.hist.counts.slice(0, state.hist.active_bins).map((n, i) => [n, ...binSteps(state.hist, i)])")
                assert bins[0][1] == 0 and bins[-1][2] == steps - 1 and len(bins) > 200, (bins[0], bins[-1], len(bins))
                assert all(a[2] + 1 == b[1] for a, b in zip(bins, bins[1:])), "bars overlap or leave gaps"
                assert all(n == sum(many[b0:b1 + 1]) for n, b0, b1 in bins), "a bar's points aren't the ones at its place"
                peak = chrome.js("state.peaks[0]")
                assert peak["b0"] <= 1234 <= peak["b1"] and peak["t0"] == anchor + (first + peak["b0"]) * step, peak
                # The mouse at a step shows the bin that holds this step.
                for at in (0, 4, 5, 700, 1234, steps - 1):
                    chrome.js(f"""(() => {{ const w = document.getElementById("time-spark-wrap"), r = w.getBoundingClientRect();
                        w.dispatchEvent(new PointerEvent("pointermove", {{clientX: r.left + r.width * ({at} + 0.5) / {steps}, clientY: r.top + 5, bubbles: true}})); return 0; }})()""")
                    b = chrome.js("sparkHoverBin")
                    assert bins[b][1] <= at <= bins[b][2], (at, b, bins[b])
                    text = chrome.js("document.getElementById('time-meta').textContent")
                    when = time.strftime("%Y-%m-%d %H:%M", time.gmtime(anchor + (first + bins[b][1]) * step))
                    assert text.startswith(f"{bins[b][0]:,} pts") and f"· {when}" in text, (at, text, when)
                # New data arrives while the page is open. Until the page knows the new times, a histogram has more bins than the
                # slider has steps: those bins have no bar, and nothing the page draws or says is after the slider's end.
                later = [(-73.98, 40.75, anchor + (first + i) * step) for i in range(steps, 2 * steps) for _ in range(9)]
                run_cli(["manifest", "add", work / "page.gpsm", build_epoch_seg(work, "c", later, grid=f"{anchor}:{step}")])
                deadline = time.time() + 20
                while json.loads(http_req(port, "/api/datasets/page")[2])["points"] != sum(many) + len(later):
                    assert time.time() < deadline, "the server didn't take the new segment"
                    time.sleep(0.05)
                asked = json.dumps({"bbox": "-74.1,40.6,-73.8,40.9"})
                chrome.js(f"fetch('/api/datasets/page/histogram?bins=256&bbox=' + {asked}.bbox).then((r) => r.json()).then((h) => {{ window.newer = h; }}), 0")
                chrome.wait("window.newer")
                rates = chrome.js("Array.from(histRates(newer).rates)")
                spans = chrome.js("newer.counts.slice(0, newer.active_bins).map((n, i) => [n, ...binSteps(newer, i)])")
                after = [i for i, (_, b0, b1) in enumerate(spans) if b1 < b0]
                assert len(after) > 50 and all(spans[i][0] > 0 and rates[i] == 0 for i in after), "a bar after the slider's end"
                assert all(rates[i] == n / (b1 - b0 + 1) for i, (n, b0, b1) in enumerate(spans) if i not in after), "a bar's height"
                peaks = chrome.js("computePeaks(newer)")
                assert peaks and all(0 <= k["b0"] <= k["b1"] <= steps - 1 for k in peaks), peaks
                assert not chrome.problems(), chrome.problems()
        finally:
            stop_server(proc)


def test_the_page_shows_nothing_of_two_versions_at_once():
    """catches: tiles, a sum or a list of hotspots of which one part is of the data before a commit and the other of those after it: in a frame, for a tile that comes into view, or when the page hears of the new version late; or a page that asks without end when a proxy drops the header that tells them apart, or two servers disagree (steps 45 and 46)"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    with tempfile.TemporaryDirectory(prefix="gpstiles-e2e-mixed-") as td:
        work, anchor = pathlib.Path(td), 1700000000
        # On both sides of the 180 line: there a view has two boxes, and a list of hotspots needs two answers.
        def points(day, n):
            return [(side * (180 - 0.7 * (i % 23)), -20 + 0.9 * (i % 41), anchor + 86400 * day + 60 * (i % 100)) for i in range(n) for side in (-1, 1)]
        run_cli(["manifest", "add", work / "page.gpsm", build_epoch_seg(work, "a", points(0, 4000), grid=f"{anchor}:60")])
        proc, port = start_server([work / "page.gpsm"])
        try:
            with browser.Browser(1200, 800) as chrome:
                # Until the time `until`, every second answer of a frame and of a list is of another version. It says 777 points:
                # all in the first pixel, and 65,535 empty ones after it (docs/FORMAT.md §5). `asked` counts the requests.
                body = bytes([0x92, 0x0C, 0xFF, 0xFF, 0x07])
                chrome.call("Page.addScriptToEvaluateOnNewDocument", source="""(() => {
                    window.asked = { tiles: 0, hotspots: 0, datasets: 0 }; window.until = 0; window.shown = new Set(); window.frames = 0; window.late = 0; window.drop = "";
                    const real = window.fetch;
                    window.fetch = async (url, init) => {
                        url = String(url);
                        const kind = url.startsWith("/tiles/") ? "tiles" : url.includes("/hotspots") ? "hotspots" : url === "/api/datasets" ? "datasets" : "";
                        const nth = kind && ++asked[kind], other = kind && kind !== "datasets" && nth % 2 === 0 && performance.now() < until;
                        if (kind === "datasets" && late) await new Promise((done) => setTimeout(done, late));
                        const r = await real(url, init);
                        if (!other && !drop) return r;
                        const headers = new Headers(r.headers);
                        if (drop) drop.split(" ").forEach((name) => headers.delete(name)); else headers.set("X-Snapshot", "0123456789abcdef");
                        if (!other) return new Response(r.body, { status: r.status, headers });
                        if (kind === "hotspots") {
                            const body = await r.json();
                            for (const h of body.hotspots) h.count = 777;
                            return new Response(JSON.stringify(body), { headers });
                        }
                        const tile = new Uint8Array(await r.arrayBuffer()), head = new DataView(tile.buffer), body = new Uint8Array(BODY);
                        head.setUint8(11, 0);
                        for (const at of [40, 48]) head.setBigUint64(at, 777n, true);
                        for (const [at, n] of [[56, 5], [60, CRC], [64, 5]]) head.setUint32(at, n, true);
                        let c = -1;
                        for (const b of tile.subarray(0, 76)) { c ^= b; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; }
                        head.setUint32(76, ~c >>> 0, true);
                        return new Response(new Blob([tile.subarray(0, 80), body]), { headers });
                    };
                    window.addEventListener("gpstiles:frame", (e) => { if (e.detail.fetched) window.frames++; });
                    const look = () => {
                        for (const el of document.querySelectorAll("#map .heat-tile")) window.shown.add(el.dataset.points);
                        if (document.getElementById("hotspots-list")?.textContent.includes("777")) window.shown.add("a hotspot of 777");
                        window.shown.add("in view: " + document.getElementById("in-view")?.textContent);
                    };
                    new MutationObserver(look).observe(document, { subtree: true, childList: true, attributes: true, attributeFilter: ["data-points"], characterData: true });
                })()""".replace("BODY", str(list(body))).replace("CRC", str(zlib.crc32(body))))
                address = f"http://127.0.0.1:{port}/#page/4/0.00/180.00"
                settled = "state.time && collectCurrentTiles(4).length > 8 && collectCurrentTiles(4).every(({el}) => el.look) && !scrub.run && !scrub.pending && upToDate()"
                chrome.open(address)
                chrome.wait(settled + " && document.getElementById('hotspots-list').textContent.length > 20")

                def frame(to, until):
                    """Moves the slider's end. -> how many tiles were asked for until a frame was shown, and what was seen since the start"""
                    before, shown = chrome.js("asked.tiles"), chrome.js("frames")
                    chrome.js(f"""(() => {{ window.until = {until}; const b = document.getElementById("time-to"); b.value = "{to}";
                        b.dispatchEvent(new Event("change", {{ bubbles: true }})); return 0; }})()""")
                    chrome.wait(f"frames > {shown}")
                    time.sleep(0.6)
                    assert chrome.js("frames") == shown + 1
                    return chrome.js("asked.tiles") - before, set(chrome.js("[...shown]"))

                def hotspots(until):
                    """-> how many lists were asked for until one was shown, and whether one with an answer of another version was"""
                    before = chrome.js("asked.hotspots")
                    chrome.js(f"shown.clear(); document.getElementById('hotspots-list').textContent = ''; window.until = {until}; loadHotspots(); 0")
                    chrome.wait("document.getElementById('hotspots-list').textContent.length > 20")
                    time.sleep(0.6)
                    return chrome.js("asked.hotspots") - before, chrome.js("shown.has('a hotspot of 777')")

                assert hotspots(0) == (2, False)
                chrome.js("asked.hotspots = 0; asked.datasets = 0; 0")
                assert hotspots("Infinity") == (3, False)  # the second one is of another version, and asked for again
                assert chrome.js("asked.datasets") == 1
                chrome.js("shown.clear(); 0")
                once, seen = frame(80, 0)
                assert once >= 8 and "777" not in seen, (once, seen)
                again, seen = frame(60, "Infinity")
                assert once * 3 // 2 <= again <= once * 2 and "777" not in seen, f"{again} tiles asked for, {once} without the wrong half; seen: {seen}"
                # A proxy drops the header, or the browser has kept a tile from an older program: what may be kept for ever is of the version
                # in its address.
                chrome.js("until = 0; drop = 'X-Snapshot'; 0")
                assert frame(40, 0)[0] == frame(41, 0)[0] == once and frame(40, 0)[0] == 0
                # If that isn't said either, nobody knows, and nothing is shown.
                chrome.js("drop = 'X-Snapshot Cache-Control'; { const b = document.getElementById('time-to'); b.value = '42'; "
                          "b.dispatchEvent(new Event('change', { bubbles: true })); } 0")
                chrome.wait("document.getElementById('error').textContent === \"Tile error: the answers don't say of which version of the data they are\"")
                chrome.wait("state.behind.startsWith('Tiles failed')")
                chrome.js("drop = ''; 0")
                assert frame(43, 0)[0] == once

                # Now there really is another version, and the page hears of it late. Meanwhile the map is moved.
                chrome.js("document.getElementById('time-reset').click()")
                chrome.wait(settled)
                assert chrome.js("state.current.points") == 8000
                run_cli(["manifest", "add", work / "page.gpsm", build_epoch_seg(work, "b", points(1, 1000), grid=f"{anchor}:60")])
                wait_for = time.monotonic() + 20
                while json.loads(http_req(port, "/api/datasets")[2])["datasets"][0]["v"] == chrome.js("state.current.v"):
                    assert time.monotonic() < wait_for, "the server doesn't serve the new segment"
                    time.sleep(0.05)
                chrome.js("late = 1500; shown.clear(); map.panBy([0, 260], {animate: false}); 0")  # by then the server has refused a count
                chrome.wait("state.current.points === 10000", timeout=30)
                chrome.wait(settled, timeout=30)
                assert "(10,000 " in chrome.js("document.querySelector('#switch button').title"), chrome.js("document.querySelector('#switch button').title")
                box = chrome.js("(() => { const {min, max} = map.getPixelBounds(); return [min.x, min.y, max.x, max.y]; })()")

                def in_view(rows):
                    x = [box_rules.world_x(lon) >> 20 for lon, _, _ in rows]
                    y = [box_rules.world_y(lat) >> 20 for _, lat, _ in rows]
                    return sum(box[1] <= b < box[3] and (a - box[0]) % 4096 < box[2] - box[0] for a, b in zip(x, y))
                was, now = in_view(points(0, 4000)), in_view(points(0, 4000) + points(1, 1000))
                assert 0 < was < now
                chrome.wait(f"document.getElementById('in-view').textContent === '{now:,}'")
                said = {text[9:] for text in chrome.js("[...shown]") if str(text).startswith("in view: ")}
                assert said <= {"8,000", "…", f"{was:,}", f"{now:,}"}, (said, was, now)  # that of the place before; never a sum of both
                assert chrome.js("heat && Object.values(heat._tiles).every(({el}) => !el.parts || el.parts.every((part) => part.headers.get('X-Snapshot') === state.current.v))")

                # Once more new data, and only the time is moved: the first tile that comes tells of them, and it's enough to look once.
                run_cli(["manifest", "add", work / "page.gpsm", build_epoch_seg(work, "c", points(2, 700), grid=f"{anchor}:60")])
                wait_for = time.monotonic() + 20
                while json.loads(http_req(port, "/api/datasets")[2])["datasets"][0]["v"] == chrome.js("state.current.v"):
                    assert time.monotonic() < wait_for, "the server doesn't serve the new segment"
                    time.sleep(0.05)
                chrome.js("""late = 0; asked.datasets = 0; shown.clear(); { const b = document.getElementById("time-to"); b.value = "70";
                    b.dispatchEvent(new Event("change", { bubbles: true })); } 0""")
                chrome.wait("state.current.points === 11400")
                chrome.wait(settled)
                assert chrome.js("asked.datasets") == 1, chrome.js("asked.datasets")
                first_day = in_view([row for row in points(0, 4000) if row[2] <= anchor + 70 * 60])
                chrome.wait(f"document.getElementById('in-view').textContent === '{first_day:,}'")

                # Two servers behind one address that never agree: the page says so and stops asking.
                chrome.js("""late = 0; { const mixed = window.fetch; window.fetch = async (url, init) => {
                    const r = await mixed(url, init);
                    return url.startsWith("/tiles/") ? new Response(r.body, { headers: { "X-Snapshot": "fedcba9876543210" } }) : r; }; } kept.clear(); keptBytes = 0; 0""")
                chrome.js("map.setView([20, 180], 5, {animate: false}); 0")
                chrome.wait("document.getElementById('error').textContent === 'Tile error: the server gives out two versions of this data'")
                chrome.wait("!scrub.run && collectCurrentTiles(5).every(({el}) => el.classList.contains('failed') && !el.look)")
                asked = chrome.js("asked.tiles")
                time.sleep(1.2)
                assert chrome.js("asked.tiles") == asked
                # Counts for the version before are refused, and asked for again: the browser notes that, too.
                others = [entry for entry in chrome.page_log() if not ("status of 409" in entry["text"] and "snapshot=" in entry["url"])]
                assert not others and not chrome.errors and not chrome.violations(), chrome.problems()
        finally:
            stop_server(proc)

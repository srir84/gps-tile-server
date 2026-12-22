"""End-to-end CLI and HTTP tests for Step 38 opt-in disjoint epoch segments, .gpsm manifests,
live dsview hot-reload, compaction merge, per-segment mutation detection, K=64 inline 304 latency,
and RLIMIT_NOFILE startup refusal."""

import concurrent.futures
import http.client
import json
import os
import pathlib
import random
import re
import resource
import shutil
import statistics
import struct
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
BIN = os.environ.get("GPSTILES_BIN", str(ROOT / "build" / "gpstiles"))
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


def test_http_three_way_parity_and_multislot():
    """catches: HTTP response divergence between monolith .gpt2, multi-segment .gpsm, and merge --compact .gpsm across tiles (.png/diff/.counts), /count, /histogram, /hotspots, /export.csv, ?poly=, /api/datasets, /tilejson.json, and cross-slot queries (step 38)."""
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

        # Also a 2-slot manifest (slot 0 + slot 1) to exercise cross-slot HTTP queries!
        slot1_ep = anchor + 65536 * step
        d_s1 = make_day_points(rng, slot1_ep + 300 * step, step, 150)
        s_slot1 = build_epoch_seg(work, "s_slot1", d_s1, grid=f"{anchor}:{step}", slot=1)
        mslot = d_mslot / "mslot.gpsm"
        run_cli(["manifest", "add", mslot, s0, s_slot1])

        proc, port = start_server([mono, multi, comp, mslot])
        try:
            st, _, body = http_req(port, "/api/datasets")
            assert st == 200
            ds_map = {d["id"]: d for d in json.loads(body)["datasets"]}
            assert set(ds_map.keys()) == {"mono", "multi", "compact", "mslot"}
            for key in ("points", "bounds", "time"):
                assert ds_map["mono"][key] == ds_map["multi"][key] == ds_map["compact"][key], (key, ds_map)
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

            # Tile PNG (untimed, timed, diff, ?max=) and .counts (untimed, timed) — byte-exact across all 3!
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
                res = [http_req(port, tmpl.format(id=dsid)) for dsid in ("mono", "multi", "compact")]
                for s, _, _ in res:
                    assert s == 200, (tmpl, s)
                assert res[0][2] == res[1][2] == res[2][2], f"byte mismatch on {tmpl}"
                assert res[0][1].get("x-points") == res[1][1].get("x-points") == res[2][1].get("x-points")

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
                res = [http_req(port, tmpl.format(id=dsid)) for dsid in ("mono", "multi", "compact")]
                for s, _, _ in res:
                    assert s == 200, (tmpl, s)
                if "export.csv" in tmpl:
                    assert res[0][2] == res[1][2] == res[2][2], f"CSV mismatch on {tmpl}"
                else:
                    docs = [json.loads(r[2]) for r in res]
                    for doc in docs:
                        doc.pop("id", None)
                        doc.pop("dataset", None)
                    assert docs[0] == docs[1] == docs[2], f"JSON mismatch on {tmpl}: {docs}"

            # Cross-slot manifest queries (span slot 0 + slot 1!) verified against independent Python oracle!
            s_mc, _, b_mc = http_req(port, f"/api/datasets/mslot/count?bbox=-74.1,40.6,-73.8,40.9&t0={anchor}&t1={slot1_ep + 1000 * step}")
            assert s_mc == 200 and json.loads(b_mc)["count"] == 400
            s_mh, _, b_mh = http_req(port, "/api/datasets/mslot/histogram?bbox=-74.1,40.6,-73.8,40.9&bins=128")
            assert s_mh == 200
            mh_doc = json.loads(b_mh)
            assert sum(mh_doc["counts"]) == 400 and len(mh_doc["counts"]) == 128
            # Independent brute-force Python oracle for cross-slot power-of-two histogram bins
            t_ep_h = mh_doc["t_epoch"]
            t_step_h = mh_doc["t_step"]
            bin_bkts = mh_doc["bin_buckets"]
            assert t_ep_h == anchor and t_step_h == step and mh_doc["bin_seconds"] == bin_bkts * step
            exp_hist = [0] * 128
            for _, _, ts in (d0 + d_s1):
                gbkt = (ts - t_ep_h) // t_step_h
                bi = gbkt // bin_bkts
                assert 0 <= bi < mh_doc["active_bins"] <= 128
                exp_hist[bi] += 1
            assert mh_doc["counts"] == exp_hist, f"cross-slot histogram mismatch vs Python oracle"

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
    """catches: data races, UAF on dsview_release, broken CONN_RELOAD_WAIT parking, stale ETag/304 across manifest generations, or corrupt manifest replacement poisoning live readers during 50 consecutive atomic commits (step 38)."""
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
                else:
                    assert next_seg < len(segs), f"ran out of prebuilt segments at commit {commits}"
                    run_cli(["manifest", "add", man, segs[next_seg]])
                    active_segs.append((next_seg, next_seg, pts_per_seg))
                    next_seg += 1
                    commits += 1
                time.sleep(0.01)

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
    """catches: missed mutation or corruption detection on manifest, seg 0, middle seg, last seg, ctime-only tamper, or superblock CRC corruption, or stale 304 returned after tamper; also verifies healthy chmod recovers inline 304 (step 38)."""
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

        def clone_case(cname):
            d = work / cname
            shutil.copytree(base_dir, d)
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
        ]
        for cname, target_name, restore_mtime in cases:
            dc, mc = clone_case(cname)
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

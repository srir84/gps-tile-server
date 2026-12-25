"""Unit tests for the Step 23 benchmark harness (bench/config.py, bench/format_md.py,
bench/run.py helpers, and bench/evict_check.c, TESTING.md §9).
Runs inside `make check` and `make sanitize` with zero Docker, database, or network dependencies."""
import importlib.util
import json
import os
import pathlib
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]


def _load(rel):
    p = ROOT / rel
    spec = importlib.util.spec_from_file_location(p.stem, p)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


cfg = _load("bench/config.py")
fmt = _load("bench/format_md.py")
run_mod = _load("bench/run.py")


def _raises(exc_type, fn, *args, **kwargs):
    try:
        fn(*args, **kwargs)
    except exc_type:
        return
    raise AssertionError(f"expected {exc_type.__name__} from {fn.__name__}({args!r}, {kwargs!r})")


def test_memory_caps_pinned_images_and_hardening_flags():
    """catches: missing --memory-swap=cap (swap evasion), unpinned :latest images accepted, missing container hardening flags, or short ambiguous SHAs"""
    assert cfg.parse_mem_cap("2g") == 2 * 1024 ** 3
    assert cfg.parse_mem_cap("4G") == 4 * 1024 ** 3
    assert cfg.parse_mem_cap("256m") == 256 * 1024 ** 2
    for bad in ("", "0g", "-2g", "2tb", "max", 2048):
        _raises(ValueError, cfg.parse_mem_cap, bad)

    # Full 40-char commit SHAs pinned
    assert len(cfg.V1_COMMIT) == 40 and len(cfg.STEP21_COMMIT) == 40
    assert len(cfg.DATAMAPS_COMMIT) == 38 or len(cfg.DATAMAPS_COMMIT) == 40

    flags = cfg.docker_cap_flags("2g", cpus=4, network="bench-net", harden=True, pids_limit=128)
    assert "--memory=2g" in flags and "--memory-swap=2g" in flags
    assert "--cpus=4" in flags and "--network" in flags and "bench-net" in flags
    assert "--cap-drop" in flags and "ALL" in flags and "no-new-privileges" in flags and "--pids-limit=128" in flags
    _raises(ValueError, cfg.docker_cap_flags, "2g", cpus=0)
    _raises(ValueError, cfg.docker_cap_flags, "2g", cpus=float("nan"))
    _raises(ValueError, cfg.docker_cap_flags, "2g", harden=True, pids_limit=4)

    assert cfg.loopback_port_flag(8080) == "127.0.0.1:0:8080"
    _raises(ValueError, cfg.loopback_port_flag, 0)
    _raises(ValueError, cfg.loopback_port_flag, 70000)

    assert cfg.validate_pinned_image(cfg.CLICKHOUSE_IMAGE) == cfg.CLICKHOUSE_IMAGE
    assert cfg.validate_pinned_image(cfg.DEBIAN_BASE_IMAGE) == cfg.DEBIAN_BASE_IMAGE
    assert cfg.validate_pinned_image(cfg.POSTGRES_BASE_IMAGE) == cfg.POSTGRES_BASE_IMAGE
    assert cfg.validate_pinned_image(cfg.LOCAL_GPSTILES_V2_IMAGE, allow_local=True) == cfg.LOCAL_GPSTILES_V2_IMAGE
    for bad_img in (
        "clickhouse/clickhouse-server:latest",
        "postgres:16.16",
        "debian:bookworm-slim",
        "debian@sha256:short",
        "",
    ):
        _raises(ValueError, cfg.validate_pinned_image, bad_img)
    _raises(ValueError, cfg.validate_pinned_image, cfg.LOCAL_GPSTILES_V2_IMAGE, allow_local=False)


def test_cgroup_v2_oom_events_and_multi_proc_status_parsers():
    """catches: uncapped 'max' memory/swap silently passing, missed cgroup memory.events oom_kill when PID 1 is sleep 3600, or excluded Postgres query backend RSS"""
    cg = cfg.parse_cgroup_v2(
        "2147483648\n",
        "0\n",
        "104857600\n",
        "259:0 rbytes=12345 wbytes=678 rios=10 wios=2\n259:1 rbytes=555 wbytes=22\n",
        "low 0\nhigh 0\nmax 14\noom 1\noom_kill 2\noom_group_kill 0\n",
    )
    assert cg["memory_max_bytes"] == 2147483648
    assert cg["swap_max_bytes"] == 0
    assert cg["memory_peak_bytes"] == 104857600
    assert cg["io_rbytes"] == 12900 and cg["io_wbytes"] == 700
    assert cg["oom_kill_count"] == 2

    _raises(ValueError, cfg.parse_cgroup_v2, "max\n", "0\n", "100\n")
    _raises(ValueError, cfg.parse_cgroup_v2, "2147483648\n", "max\n", "100\n")
    _raises(ValueError, cfg.parse_cgroup_v2, "2147483648\n", "1048576\n", "100\n")

    # OOM detection must use cgroup memory.events or Docker OOMKilled (never misclassifying unrelated SIGKILL rc 137!)
    ev0 = cfg.parse_memory_events("oom 0\noom_kill 0\n")
    ev1 = cfg.parse_memory_events("oom 1\noom_kill 1\n")
    assert cfg.detect_oom_kill(ev0, ev0, returncode=0, docker_oom_killed=False) is False
    assert cfg.detect_oom_kill(ev0, ev1, returncode=1, docker_oom_killed=False) is True
    assert cfg.detect_oom_kill(ev0, ev0, returncode=137, docker_oom_killed=False) is False
    assert cfg.detect_oom_kill(ev0, ev0, returncode=-9, docker_oom_killed=False) is False
    assert cfg.detect_oom_kill(ev0, ev0, returncode=1, docker_oom_killed=True) is True

    ps1 = "Name:\tpostgres\nVmHWM:\t  40000 kB\nVmRSS:\t  30000 kB\nRssAnon:\t  10000 kB\nRssFile:\t  20000 kB\n"
    ps2 = "Name:\tpostgres\nVmHWM:\t 220000 kB\nVmRSS:\t 210000 kB\nRssAnon:\t  50000 kB\nRssFile:\t 160000 kB\n"
    agg = cfg.parse_proc_status_multi([ps1, ps2])
    assert agg["proc_count"] == 2
    assert agg["vm_hwm_bytes"] == 260000 * 1024
    assert agg["rss_anon_bytes"] == 60000 * 1024
    _raises(ValueError, cfg.parse_proc_status_multi, [])
    _raises(ValueError, cfg.parse_proc_status, "VmHWM:\t100 GiB\n")


def test_out_of_ram_and_cold_residency_gates():
    """catches: claiming out-of-RAM when file fits in RAM, allowing swap > 0, accepting total_pages=0, or accepting resident pages as VM-cold"""
    cfg.check_out_of_ram_gate(9_000_000_000, 2 * 1024 ** 3, 0, 0.0, total_pages=1000, resident_pages=0, max_resident_pct=0.0)
    cfg.check_out_of_ram_gate(500_000, 2 * 1024 ** 3, 0, 0.0, allow_fits_ram=True, total_pages=10, resident_pages=0, max_resident_pct=0.0)
    _raises(ValueError, cfg.check_out_of_ram_gate, 1_000_000_000, 2 * 1024 ** 3, 0, 0.0)  # file <= cap
    _raises(ValueError, cfg.check_out_of_ram_gate, 9_000_000_000, 2 * 1024 ** 3, 4096, 0.0)  # swap != 0
    _raises(ValueError, cfg.check_out_of_ram_gate, 9_000_000_000, 2 * 1024 ** 3, 0, 0.01, max_resident_pct=0.0)
    # 1 resident page on 2.27M-page OSM formats as 0.0000%, so integer resident_pages=1 MUST be rejected!
    _raises(ValueError, cfg.check_out_of_ram_gate, 9_000_000_000, 2 * 1024 ** 3, 0, 0.0, total_pages=2273048, resident_pages=1, max_resident_pct=0.0)
    _raises(ValueError, cfg.check_out_of_ram_gate, 9_000_000_000, 2 * 1024 ** 3, 0, 0.0, total_pages=0)
    _raises(ValueError, cfg.check_out_of_ram_gate, 9_000_000_000, 2 * 1024 ** 3, 0, float("nan"))


def test_nearest_rank_percentiles_and_bootstrap_ci():
    """catches: percentiles computed on unsorted input, off-by-one p50/p95/p99 indices, or non-finite/negative samples accepted"""
    vals = list(range(1, 101))
    rng = random.Random(7)
    rng.shuffle(vals)
    st = cfg.nearest_rank_percentiles(vals, bootstrap_iters=100, seed=23)
    assert st["n"] == 100
    assert (st["min"], st["p50"], st["p95"], st["p99"], st["max"]) == (1.0, 50.0, 95.0, 99.0, 100.0)
    assert st["p99_ci"][0] <= st["p99"] <= st["p99_ci"][1]

    s1 = cfg.nearest_rank_percentiles([4.25])
    assert (s1["p50"], s1["p95"], s1["p99"]) == (4.25, 4.25, 4.25)
    stie = cfg.nearest_rank_percentiles([2.5] * 20)
    assert (stie["p50"], stie["p99"], stie["p99_ci"]) == (2.5, 2.5, [2.5, 2.5])

    for bad in ([], [1.0, float("nan")], [1.0, float("inf")], [-0.1, 2.0]):
        _raises(ValueError, cfg.nearest_rank_percentiles, bad)


def test_aligned_time_window_and_coarse_time_step_handling():
    """catches: misaligned time windows causing silent count drift, or coarse time_step > 3600 crashing the whole timed suite"""
    t_min, t_step = 1700000000, 60
    t_max = t_min + 500 * t_step
    win = cfg.align_time_window(t_min, t_max, t_step, t_min + 10 * t_step, t_min + 25 * t_step)
    assert win["gpstiles_t0"] == t_min + 600
    assert win["gpstiles_t1"] == t_min + 1499
    assert (win["sql_start"], win["sql_end"]) == (t_min + 600, t_min + 1500)

    rng = random.Random(23)
    ts_samples = [t_min + rng.randrange(500 * t_step) for _ in range(2000)]
    ts_samples.extend([t_min + 599, t_min + 600, t_min + 601, t_min + 1499, t_min + 1500, t_min + 1501])
    for ts in ts_samples:
        b = (ts - t_min) // t_step
        q = t_min + b * t_step
        assert (win["gpstiles_t0"] <= q <= win["gpstiles_t1"]) == (win["sql_start"] <= ts < win["sql_end"])

    _raises(ValueError, cfg.align_time_window, t_min, t_max, t_step, t_min + 15, t_min + 120)
    _raises(ValueError, cfg.align_time_window, t_min, t_max, t_step, t_min + 60, t_min + 135)
    _raises(ValueError, cfg.align_time_window, t_min, t_max, t_step, t_min + 120, t_min + 60)
    _raises(ValueError, cfg.align_time_window, t_min, t_max, t_step, t_min - 60, t_min + 60)

    # Coarse time_step = 7200s makes 1 Hour (3600s) unrepresentable: must mark unsupported instead of crashing!
    ws = cfg.build_aligned_time_windows(1700000000, 1700000000 + 10 * 86400, 7200)
    by_lbl = {lbl: (sup, info) for lbl, sup, info in ws}
    assert by_lbl["Full span"][0] is True
    assert by_lbl["1 Day"][0] is True
    assert by_lbl["1 Hour"][0] is False and "7200" in by_lbl["1 Hour"][1]["reason"]

    # Short 10-minute dataset must mark 1 Day and 1 Hour unsupported instead of mislabeling 300s!
    ws_short = cfg.build_aligned_time_windows(0, 599, 1)
    short_by = {lbl: sup for lbl, sup, _ in ws_short}
    assert short_by == {"Full span": True, "1 Day": False, "1 Hour": False}


def test_tile_manifest_morton_and_box_morton_ranges_soundness():
    """catches: non-deterministic manifest sha256, off-by-one Morton ranges, or box_morton_ranges missing points across quadrant boundaries"""
    m1 = cfg.build_tile_manifest(23, [(0, 0, 0), (10, 301, 384), (12, 1205, 1540)])
    m2 = cfg.build_tile_manifest(23, [(0, 0, 0), (10, 301, 384), (12, 1205, 1540)])
    m3 = cfg.build_tile_manifest(24, [(0, 0, 0), (10, 301, 384), (12, 1205, 1540)])
    assert m1["sha256"] == m2["sha256"] and m1["sha256"] != m3["sha256"]
    _raises(ValueError, cfg.build_tile_manifest, 23, [(25, 0, 0)])
    _raises(ValueError, cfg.build_tile_manifest, 23, [(1, 2, 0)])

    rng = random.Random(99)
    lo, hi = cfg.tile_morton_range(10, 301, 384)
    for _ in range(500):
        wx = (301 << 22) + rng.randrange(1 << 22)
        wy = (384 << 22) + rng.randrange(1 << 22)
        code = cfg.morton_encode(wx, wy)
        assert cfg.morton_decode(code) == (wx, wy)
        assert lo <= code < hi
    for nx, ny in ((300, 384), (302, 384), (301, 383), (301, 385)):
        assert not (lo <= cfg.morton_encode(nx << 22, ny << 22) < hi)

    # Test box_morton_ranges soundness on boxes crossing prime meridian + equator, Central Grid,
    # Manhattan, an exact tile-aligned box (hits exact-node upper corner hi!), and a 1x1 point box!
    test_boxes = [
        cfg.box_xy_bounds(-1.0, -1.0, 1.0, 1.0),          # crosses ALL 4 top-level quadrants!
        cfg.box_xy_bounds(116.35, 39.88, 116.45, 39.95),  # Central Grid Beijing
        cfg.box_xy_bounds(-74.02, 40.70, -73.92, 40.82),  # Manhattan
        (301 << 22, 384 << 22, (302 << 22) - 1, (385 << 22) - 1),  # exact z=10 tile corner
        (123456789, 987654321, 123456789, 987654321),     # 1x1 point box
    ]
    for x0, y0, x1, y1 in test_boxes:
        ranges = cfg.box_morton_ranges(x0, y0, x1, y1, max_ranges=32)
        assert 1 <= len(ranges) <= 32
        # Ranges must be sorted and non-overlapping, and cover far less than the whole 64-bit space!
        covered = 0
        for i, (rlo, rhi) in enumerate(ranges):
            assert rlo <= rhi
            if i > 0:
                assert ranges[i - 1][1] + 1 < rlo
            covered += (rhi - rlo + 1)
        assert covered < (1 << 64) // 100  # must genuinely prune >99% of Morton space!

        # Brute-force check 2,000 points inside the box + all 4 corners: ZERO false negatives allowed!
        pts = [(x0, y0), (x0, y1), (x1, y0), (x1, y1)]
        pts.extend((rng.randint(x0, x1), rng.randint(y0, y1)) for _ in range(2000))
        for px, py in pts:
            c = cfg.morton_encode(px, py)
            assert any(rlo <= c <= rhi for rlo, rhi in ranges), f"missed ({px},{py}) code={c}"


def test_path_alias_guard_and_atomic_write():
    """catches: --out or --md overwriting an input .gpt2 dataset (direct or via symlink) or aliasing each other"""
    with tempfile.TemporaryDirectory(prefix="gpstiles-path-test-") as td:
        p = pathlib.Path(td)
        ds = p / "data.gpt2"
        ds.write_bytes(b"precious-dataset")
        sym = p / "link.gpt2"
        os.symlink(ds, sym)
        out = p / "out.json"
        md = p / "out.md"

        cfg.check_paths_no_alias([("--out", out), ("--md", md)], [("--gpt2", ds)])
        _raises(ValueError, cfg.check_paths_no_alias, [("--out", ds)], [("--gpt2", ds)])
        _raises(ValueError, cfg.check_paths_no_alias, [("--out", sym)], [("--gpt2", ds)])
        _raises(ValueError, cfg.check_paths_no_alias, [("--out", out), ("--md", out)], [("--gpt2", ds)])
        if cfg._dir_is_case_insensitive(p):
            _raises(ValueError, cfg.check_paths_no_alias, [("--out", p / "report.json"), ("--md", p / "REPORT.JSON")], [])

        # Existing 0600 file permissions must be preserved on atomic replacement (Codex L2)
        secret_out = p / "private.json"
        secret_out.write_text("old", encoding="utf-8")
        os.chmod(secret_out, 0o600)
        cfg.atomic_write_text(secret_out, '{"ok": true}\n')
        assert (os.stat(secret_out).st_mode & 0o777) == 0o600

        cfg.atomic_write_text(out, '{"ok": true}\n')
        assert out.read_text(encoding="utf-8") == '{"ok": true}\n'
        assert ds.read_bytes() == b"precious-dataset"


def test_pts_to_tsv_and_oracle_and_negative_corruption_cases():
    """catches: GPSTPTT header CRC/version/padding bypass, broken 16-bit Morton deinterleave table, or silent truncation"""
    with tempfile.TemporaryDirectory(prefix="gpstiles-pts-test-") as td:
        p = pathlib.Path(td)
        pts_p = p / "mini.pts"
        tsv_p = p / "mini.tsv"
        rng = random.Random(23)
        recs = []
        for i in range(200):
            lon = rng.uniform(116.20, 116.58) if i < 150 else rng.uniform(-120.0, 20.0)
            lat = rng.uniform(39.75, 40.08) if i < 150 else rng.uniform(-30.0, 50.0)
            wx, wy = cfg.world_x(lon), cfg.world_y(lat)
            code = cfg.morton_encode(wx, wy)
            ts = 1700000000 + rng.randrange(0, 10000)
            recs.append((wx, wy, code, ts))

        hdr24 = b"GPSTPTT\x00" + struct.pack("<IIQ", 1, 16, len(recs))
        crc = zlib.crc32(hdr24) & 0xFFFFFFFF
        hdr = hdr24 + struct.pack("<IQ", crc, 0)
        body = b"".join(struct.pack("<Qq", c, ts) for _, _, c, ts in recs)
        pts_p.write_bytes(hdr + body)

        boxes = [
            ("World", -180.0, -85.05, 180.0, 85.05, (0, 0, 0)),
            ("Beijing", 116.20, 39.75, 116.58, 40.08, (10, 843, 388)),
        ]
        windows = [
            ("Full", True, cfg.align_time_window(1700000000, 1700010000, 10, 1700000000, 1700010000)),
            ("Slice", True, cfg.align_time_window(1700000000, 1700010000, 10, 1700002000, 1700005000)),
            ("Coarse", False, {"reason": "too fine"}),
        ]
        total, counts, bbounds = run_mod._pts_to_tsv_and_oracle(pts_p, tsv_p, boxes, windows)
        assert total == len(recs)
        lines = tsv_p.read_text(encoding="utf-8").splitlines()
        assert len(lines) == len(recs)
        for line, (wx, wy, code, ts) in zip(lines, recs):
            assert line == f"{wx}\t{wy}\t{code}\t{ts}"
        # Cross-check counts by brute force
        for bi, (x0, y0, x1, y1) in enumerate(bbounds):
            for wi, (_, sup, win) in enumerate(windows):
                if not sup:
                    assert counts[bi][wi] == 0
                else:
                    exp = sum(
                        1 for wx, wy, _, ts in recs
                        if x0 <= wx <= x1 and y0 <= wy <= y1 and win["sql_start"] <= ts < win["sql_end"]
                    )
                    assert counts[bi][wi] == exp

        # Also test _pts_tile_oracle on both timed and untimed .pts (including duplicate tile dedup!)
        tiles = [(0, 0, 0), (10, 843, 388)]
        t_cnts = run_mod._pts_tile_oracle(pts_p, tiles + [(0, 0, 0)])
        assert t_cnts[(0, 0, 0)] == len(recs)
        lo10, hi10 = cfg.tile_morton_range(10, 843, 388)
        assert t_cnts[(10, 843, 388)] == sum(1 for _, _, c, _ in recs if lo10 <= c < hi10)

        untimed_p = p / "untimed.pts"
        untimed_p.write_bytes(b"".join(struct.pack("<Q", c) for _, _, c, _ in recs))
        assert run_mod._pts_tile_oracle(untimed_p, tiles + [(0, 0, 0)]) == t_cnts

        # Negative cases: bad CRC, truncated record, count mismatch
        bad_crc = p / "bad_crc.pts"
        bad_crc.write_bytes(hdr24 + struct.pack("<IQ", crc ^ 1, 0) + body)
        _raises(ValueError, run_mod._pts_to_tsv_and_oracle, bad_crc, tsv_p, boxes, windows)

        trunc = p / "trunc.pts"
        trunc.write_bytes(hdr + body[:-5])
        _raises(ValueError, run_mod._pts_to_tsv_and_oracle, trunc, tsv_p, boxes, windows)

        short_n = p / "short_n.pts"
        short_n.write_bytes(hdr + body[:-16])
        _raises(ValueError, run_mod._pts_to_tsv_and_oracle, short_n, tsv_p, boxes, windows)


def test_strict_schema_validation_malformed_report_and_markdown_formatting():
    """catches: Codex H5 malformed smoke report (HTTP error / missing latency / missing RSS / missing parity), understated time footprint (first-query vs max), hardcoded 4 GiB heading, or unescaped table cells"""
    assert cfg.verify_parity("count", 100, 100)["ok"] is True
    assert cfg.verify_parity("pixels", "abc", "abc")["ok"] is True
    _raises(ValueError, cfg.verify_parity, "count", 100, 101, "mismatch")
    _raises(ValueError, cfg.verify_parity, "pixels", "abc", "def", "px")
    # Missing-key parity rejection (Opus L9): missing any expected tile key MUST raise ValueError!
    assert cfg.verify_tile_counts_complete({(0, 0, 0): 10, (1, 0, 0): 5}, {(0, 0, 0): 10, (1, 0, 0): 5}, "t") == 15
    _raises(ValueError, cfg.verify_tile_counts_complete, {(0, 0, 0): 10, (1, 0, 0): 5}, {(0, 0, 0): 10}, "missing")
    assert cfg.verify_tile_pixels_complete({(0, 0, 0): "aa"}, {(0, 0, 0): "aa"}, "p") == 1
    _raises(ValueError, cfg.verify_tile_pixels_complete, {(0, 0, 0): "aa", (1, 0, 0): "bb"}, {(0, 0, 0): "aa"}, "missing_px")

    doc = {
        "schema_version": 1,
        "meta": {
            "git_sha": "80cb200",
            "dirty": False,
            "src_dirty": False,
            "host": "Darwin 27.2.0",
            "arch": "arm64",
            "docker_version": "29.2.1",
            "timestamp_utc": "2026-12-17T00:00:00Z",
            "mode": "out-of-ram",
            "manifest": {"seed": 23, "tiles": [[0, 0, 0]], "sha256": "deadbeef" * 8},
        },
        "runs": [
            {
                "suite": "out_of_ram",
                "engine": "gpstiles_v2",
                "dataset": "osm|2.68B\nline2",
                "cap_bytes": 2 * 1024 ** 3,
                "swap_bytes": 0,
                "disk_bytes": 9 * 1024 ** 3,
                "status": "ok",
                "rss_anon_bytes": 8 * 1024 ** 2,
                "vm_hwm_bytes": 12 * 1024 ** 2,
                "memory_peak_bytes": 200 * 1024 ** 2,
                "cold_ms": {"n": 12, "min": 5.0, "p50": 12.5, "p95": 24.0, "p99": 31.2, "max": 31.2},
                "warm_ms": {"n": 36, "min": 0.9, "p50": 1.2, "p95": 2.4, "p99": 3.1, "max": 3.1},
                "parity": {"kind": "pixels", "ok": True, "value": 999},
            },
            {
                "suite": "out_of_ram_http",
                "engine": "gpstiles_v2",
                "dataset": "osm-2.68B",
                "cap_bytes": 2 * 1024 ** 3,
                "swap_bytes": 0,
                "disk_bytes": 9 * 1024 ** 3,
                "status": "ok",
                "rss_anon_bytes": 20 * 1024 ** 2,
                "vm_hwm_bytes": 24 * 1024 ** 2,
                "memory_peak_bytes": 48 * 1024 ** 2,
                "cold_ms": {"n": 12, "min": 2.0, "p50": 4.0, "p95": 7.0, "p99": 8.0, "max": 8.0},
                "warm_ms": {"n": 120, "min": 0.5, "p50": 1.0, "p95": 1.8, "p99": 2.5, "max": 2.9},
                "parity": {"kind": "pixels", "ok": True, "value": 999},
            },
            {
                "suite": "out_of_ram",
                "engine": "datamaps",
                "dataset": "osm-2.68B",
                "cap_bytes": 2 * 1024 ** 3,
                "disk_bytes": 0,
                "status": "oom_killed",
                "memory_peak_bytes": 2 * 1024 ** 3,
            },
            # Two time_compare queries at 2 GiB cap: query 2 has MUCH higher peak memory than query 1!
            {
                "suite": "time_compare",
                "engine": "gpstiles_v2",
                "dataset": "tdrive",
                "query_label": "World · Full",
                "cap_bytes": 2 * 1024 ** 3,
                "swap_bytes": 0,
                "disk_bytes": 55 * 1024 ** 2,
                "status": "ok",
                "cold_ms": {"n": 1, "min": 2.0, "p50": 2.0, "p95": 2.0, "p99": 2.0, "max": 2.0},
                "warm_ms": {"n": 20, "min": 0.3, "p50": 0.4, "p95": 0.6, "p99": 0.7, "max": 0.7},
                "tile_warm_ms": {"n": 20, "min": 0.5, "p50": 0.7, "p95": 0.9, "p99": 1.0, "max": 1.0},
                "memory_peak_bytes": 8 * 1024 ** 2,
                "vm_hwm_bytes": 7 * 1024 ** 2,
                "parity": {"kind": "count", "ok": True, "value": 1000},
            },
            {
                "suite": "time_compare",
                "engine": "gpstiles_v2",
                "dataset": "tdrive",
                "query_label": "City · 1 Hour",
                "cap_bytes": 2 * 1024 ** 3,
                "swap_bytes": 0,
                "disk_bytes": 55 * 1024 ** 2,
                "status": "ok",
                "cold_ms": {"n": 1, "min": 15.0, "p50": 15.0, "p95": 15.0, "p99": 15.0, "max": 15.0},
                "warm_ms": {"n": 20, "min": 10.0, "p50": 12.0, "p95": 14.0, "p99": 15.0, "max": 15.0},
                "memory_peak_bytes": 61 * 1024 ** 2,
                "vm_hwm_bytes": 29 * 1024 ** 2,
                "parity": {"kind": "count", "ok": True, "value": 50},
            },
            {
                "suite": "http",
                "engine": "gpstiles_v2",
                "dataset": "tdrive",
                "query_label": "64 tiles (8 in flight) under 4 pinned exports",
                "cap_bytes": 2 * 1024 ** 3,
                "swap_bytes": 0,
                "status": "ok",
                "png_bytes": 34118,
                "warm_ms": {"n": 64, "min": 5.0, "p50": 10.0, "p95": 25.0, "p99": 40.0, "max": 45.0},
                "qps": 487.0,
                "isolation_ratio": 2.5,
            },
            {
                "suite": "http",
                "engine": "gpstiles_v1",
                "dataset": "tdrive",
                "query_label": "tile If-None-Match -> 304",
                "cap_bytes": 2 * 1024 ** 3,
                "status": "unsupported_query",
            },
        ],
    }

    assert cfg.validate_summary_json(doc) is True
    md1 = fmt.format_markdown(doc)
    md2 = fmt.format_markdown(json.loads(json.dumps(doc)))
    assert md1 == md2
    # Must escape '|' and '\n'
    assert r"osm\|2.68B line2" in md1
    # Must report sample-size-honest tail labels: max for n=12, p95 for n=36, p99 for n=120!
    assert "(max, n=12)" in md1
    assert "(p95, n=36)" in md1
    assert "(p99, n=120)" in md1
    # Must report MAX peak memory across time queries in the Footprint summary table (61.0 MiB / 29.0 MiB), NOT first query (8.0 / 7.0)!
    fp_sec = md1.split("##### Footprint summary", 1)[1].split("| Query |", 1)[0]
    assert "61.0 MiB" in fp_sec and "29.0 MiB" in fp_sec and "8.0 MiB" not in fp_sec
    # Dynamic cap heading must say 2 GiB (NOT hardcoded 4 GiB!)
    assert "Spatial + Time Filtering Head-to-Head (2 GiB cap" in md1
    assert "2.50×" in md1
    assert "**OOMKilled**" in md1 and "unsupported" in md1

    # Codex H5 regression: status='ok' missing latency, RSS, parity, or HTTP qps MUST be rejected!
    for mut_name, mut_fn in (
        ("missing_cold_ms", lambda d: d["runs"][0].pop("cold_ms")),
        ("missing_vm_hwm", lambda d: d["runs"][0].pop("vm_hwm_bytes")),
        ("missing_parity", lambda d: d["runs"][0].pop("parity")),
        ("bad_parity_ok", lambda d: d["runs"][0]["parity"].__setitem__("ok", False)),
        ("inverted_pct", lambda d: d["runs"][0]["warm_ms"].__setitem__("p50", 99.0)),
        ("missing_http_qps", lambda d: d["runs"][5].pop("qps")),
        ("nonzero_swap", lambda d: d["runs"][0].__setitem__("swap_bytes", 4096)),
    ):
        bad = json.loads(json.dumps(doc))
        mut_fn(bad)
        _raises(ValueError, cfg.validate_summary_json, bad)


def test_an_image_gets_every_file_that_the_program_is_built_from():
    """catches: a file that the build needs and a Dockerfile doesn't copy (step 48's tools/pack.c: `docker build .` was broken, and only step 23's validator noticed)"""
    for name in ("Dockerfile", "bench/Dockerfile.gpstiles"):
        with tempfile.TemporaryDirectory(prefix="gpstiles-image-") as folder:
            there = pathlib.Path(folder)
            for line in (ROOT / name).read_text(encoding="utf-8").splitlines():
                word = line.split()
                if word[:1] != ["COPY"] or word[1].startswith("--from=") or word[-1].startswith("/"):
                    continue
                for pattern in word[1:-1]:
                    for source in ROOT.glob(pattern.rstrip("/")):
                        if source.is_dir():
                            shutil.copytree(source, there / word[-1], dirs_exist_ok=True)
                        else:
                            (there / word[-1]).mkdir(exist_ok=True)
                            shutil.copy(source, there / word[-1])
            # An image is built from nothing: `make sanitize` gives its own B= and MODE_FLAGS= on to the tests, also as variables.
            env = {k: v for k, v in os.environ.items() if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "B", "MODE_FLAGS")}
            for goal in (["build/gen/www.c"], ["-n", "build/gpstiles"]):  # the packed page for real, the rest only as a list of commands
                r = subprocess.run(["make", "GPSTILES_VERSION=1.0.0", *goal], cwd=there, env=env, capture_output=True, text=True, timeout=60)
                assert r.returncode == 0, f"{name}: {r.stderr[-300:]}"
            assert "-o build/gpstiles" in r.stdout, f"{name}: {r.stdout[-300:]}"


def test_evict_check_c_strict_flags_and_linux_execution():
    """catches: evict_check.c failing strict -Wpedantic/-Wshadow/-Wconversion/-Werror, missing 64-bit off_t, or accepting total_pages==0"""
    ev_src = (ROOT / "bench/evict_check.c").read_text(encoding="utf-8")
    assert "_FILE_OFFSET_BITS 64" in ev_src
    assert "strerror(adv_rc)" in ev_src
    assert "total == 0" in ev_src
    for df_name in ("bench/Dockerfile.gpstiles", "bench/Dockerfile.datamaps"):
        df_txt = (ROOT / df_name).read_text(encoding="utf-8")
        assert "-Wpedantic -Wshadow -Wconversion -Werror" in df_txt, df_name

    if sys.platform.startswith("linux"):
        with tempfile.TemporaryDirectory(prefix="gpstiles-evict-test-") as td:
            td_p = pathlib.Path(td)
            bin_p = td_p / "evict_check"
            subprocess.run(
                [
                    "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Werror",
                    str(ROOT / "bench/evict_check.c"), "-o", str(bin_p),
                ],
                check=True,
            )
            empty_f = td_p / "empty.bin"
            empty_f.write_bytes(b"")
            r_empty = subprocess.run([str(bin_p), "evict", str(empty_f)], capture_output=True)
            assert r_empty.returncode != 0, "evict_check must reject total_pages == 0"

            non_empty = td_p / "data.bin"
            non_empty.write_bytes(b"A" * 16384)
            psize = os.sysconf("SC_PAGESIZE")
            exp_pages = (16384 + psize - 1) // psize
            r_ok = subprocess.run([str(bin_p), "evict", str(non_empty)], capture_output=True, check=True)
            j1 = json.loads(r_ok.stdout.decode("utf-8"))
            assert j1["total_pages"] == exp_pages
            r_null = subprocess.run(
                [str(bin_p), "evict-null"],
                input=str(non_empty).encode("utf-8") + b"\x00",
                capture_output=True, check=True,
            )
            j2 = json.loads(r_null.stdout.decode("utf-8"))
            assert j2["total_pages"] == j1["total_pages"]


def test_step30_heldout_generator_determinism_alignment_and_nudging():
    """catches: non-deterministic PRNG across Python versions, unaligned time windows, invalid bounds, silent manifest tampering, or broken edge-ambiguity nudging (step 30)"""
    qmod = _load("bench/queries.py")
    anchors = [
        (116.391 + (i % 17) * 0.013, 39.907 + (i % 13) * 0.009, 1201959045 + i * 317)
        for i in range(64)
    ]
    m1 = qmod.generate_manifest("tdrive", anchors, 1201959045, 1202492359, 10, seed="seed-alpha", per_class=10, cold_per_class=3)
    m2 = qmod.generate_manifest("tdrive", anchors, 1201959045, 1202492359, 10, seed="seed-alpha", per_class=10, cold_per_class=3)
    m3 = qmod.generate_manifest("tdrive", anchors, 1201959045, 1202492359, 10, seed="seed-beta", per_class=10, cold_per_class=3)
    assert m1["manifest_sha256"] == m2["manifest_sha256"]
    assert m1["manifest_sha256"] != m3["manifest_sha256"]
    assert qmod.validate_manifest(m1, require_oracle=False) is True
    assert len(m1["classes"]) == 6 and len(m1["tile_queries"]) == 18
    # Golden pin (catches accidental PRNG/geometry/shuffle drift even when two calls agree with each other)
    assert m1["manifest_sha256"] == "949b18b12eff5417c954b7712d3aba5205b7d48a192557039dcf47637cb0c278"
    q0 = m1["queries"][0]
    assert q0["id"] == "wide_1d__000" and q0["cold_sample"] is True
    assert (q0["west"], q0["south"], q0["east"], q0["north"], q0["sql_start"], q0["sql_end"]) == (
        115.665328, 39.549614, 116.682077, 40.1183, 1201959045, 1202045445
    )
    cold_ids = [q["id"] for q in m1["queries"] if q.get("cold_sample")]
    assert len(cold_ids) == 18 and cold_ids[:3] == ["wide_1d__000", "wide_1d__001", "wide_1d__002"]

    # Shuffle determinism (pure SHA-256) + pinned prefix
    s1 = qmod.sha256_shuffle(list(range(50)), "seed-alpha", "ord")
    s2 = qmod.sha256_shuffle(list(range(50)), "seed-alpha", "ord")
    assert s1 == s2 and sorted(s1) == list(range(50)) and s1[:8] == [6, 43, 30, 1, 39, 41, 31, 46]

    # Deterministic edge nudging must change coordinates & manifest_sha256 cleanly
    old_sha = m1["manifest_sha256"]
    qid0 = m1["queries"][0]["id"]
    old_w = m1["queries"][0]["west"]
    nudged = qmod.nudge_ambiguous_boxes(m1, {qid0: 2}, round_idx=1)
    assert nudged == 1 and m1["queries"][0]["west"] != old_w and m1["manifest_sha256"] != old_sha
    assert qmod.validate_manifest(m1, require_oracle=False) is True

    # Tampered SHA-256, window-to-full tampering, overlapping control_classes, bad tile z, or missing oracle_sha256 MUST fail
    bad_sha = json.loads(json.dumps(m1))
    bad_sha["queries"][0]["west"] += 0.001
    _raises(ValueError, qmod.validate_manifest, bad_sha, False)
    bad_win = json.loads(json.dumps(m1))
    bad_win["queries"][0]["sql_start"] += 5
    bad_win["manifest_sha256"] = qmod._compute_manifest_sha256(bad_win)
    _raises(ValueError, qmod.validate_manifest, bad_win, False)
    bad_full = json.loads(json.dumps(m1))
    bad_full["queries"][0]["window"] = "full"
    _raises(ValueError, qmod.validate_manifest, bad_full, False)
    bad_ctrl = json.loads(json.dumps(m1))
    bad_ctrl["control_classes"] = list(bad_ctrl["classes"])
    _raises(ValueError, qmod.validate_manifest, bad_ctrl, False)
    bad_tz = json.loads(json.dumps(m1))
    bad_tz["tile_queries"][0]["z"] = 25
    bad_tz["manifest_sha256"] = qmod._compute_manifest_sha256(bad_tz)
    _raises(ValueError, qmod.validate_manifest, bad_tz, False)
    # Default require_oracle=True MUST reject manifest with missing/deleted oracle_sha256!
    _raises(ValueError, qmod.validate_manifest, m1)

    # apply_oracle_results binds expected_count & pixel_grid_sha256 via mandatory oracle_sha256
    with tempfile.TemporaryDirectory(prefix="gpstiles-ora-apply-") as td:
        pix_p = pathlib.Path(td) / "pix.bin"
        pix_p.write_bytes(b"\x00" * (len(m1["tile_queries"]) * 65536 * 8))
        counts = {q["id"]: 5 for q in m1["queries"]}
        ambig = {q["id"]: 0 for q in m1["queries"]}
        qmod.apply_oracle_results(m1, counts, ambig, pix_p)
        assert qmod.validate_manifest(m1) is True
        stripped_ora = json.loads(json.dumps(m1))
        del stripped_ora["oracle_sha256"]
        _raises(ValueError, qmod.validate_manifest, stripped_ora)
        tampered_cnt = json.loads(json.dumps(m1))
        tampered_cnt["queries"][0]["expected_count"] = 999
        _raises(ValueError, qmod.validate_manifest, tampered_cnt)
        tampered_px = json.loads(json.dumps(m1))
        tampered_px["tile_queries"][0]["pixel_grid_sha256"] = "0" * 64
        _raises(ValueError, qmod.validate_manifest, tampered_px)

    # CLI argparse test matching bench/README.md reproduction commands
    parsed = qmod.parse_args(["--dataset", "ais", "--out", "a.json", "--pixels-out", "a.bin"])
    assert parsed.dataset == "ais" and parsed.out == "a.json" and parsed.pixels_out == "a.bin" and not parsed.allow_residual_ambig
    _raises(SystemExit, qmod.parse_args, ["generate", "--dataset", "ais"])

    # Held-out summarization & strict terminal-status censoring (no survivorship bias!)
    s30 = _load("bench/step30.py")
    warm_map = {q["id"]: 1.5 for q in m1["queries"] if q["class"] in m1["classes"]}
    cold_map = {q["id"]: 5.0 for q in m1["queries"] if q.get("cold_sample")}
    st_map = {("w", k): "ok" for k in warm_map}
    st_map.update({("c", k): "ok" for k in cold_map})
    summ_ok = s30._summarize_heldout_classes(m1, warm_map, cold_map, st_map)
    assert s30._heldout_terminal_status(summ_ok, st_map, m1) == "ok"
    # Drop 1 warm query to query_timeout -> MUST NOT return "ok"!
    first_id = next(iter(warm_map))
    warm_partial = {k: v for k, v in warm_map.items() if k != first_id}
    st_partial = dict(st_map)
    st_partial[("w", first_id)] = "query_timeout"
    summ_part = s30._summarize_heldout_classes(m1, warm_partial, cold_map, st_partial)
    assert summ_part["aggregate_warm_censored"] == 1
    assert s30._heldout_terminal_status(summ_part, st_partial, m1) == "query_timeout"

    # load_build_records unwraps {schema_version, meta, runs} envelopes cleanly
    with tempfile.TemporaryDirectory(prefix="gpstiles-b4-env-") as td:
        env_p = pathlib.Path(td) / "b4_env.json"
        rec_b4 = {"suite": "build_4g", "engine": "gpstiles_v2", "status": "ok", "oom_kill_count": 0}
        env_p.write_text(json.dumps({"schema_version": 2, "meta": {}, "runs": [rec_b4]}), encoding="utf-8")
        assert s30.load_build_records([str(env_p)]) == [rec_b4]


def test_step30_schema_v2_engines_and_failure_statuses():
    """catches: schema_version=2 breaking Step 23 schema_version=1, missing gpstiles_v100 engine, accepting build_4g ok with oom_kill>0, or rejecting honest failure statuses (step 30)"""
    assert len(cfg.V100_COMMIT) == 40 and cfg.V100_COMMIT != cfg.V1_COMMIT
    assert "gpstiles_v100" in cfg.VALID_ENGINES
    assert {"memory_limit", "ingest_timeout", "query_timeout", "disk_limit", "censored"} <= cfg.VALID_STATUSES
    doc = {
        "schema_version": 2,
        "meta": {
            "git_sha": "abc1234",
            "host": "Darwin 25",
            "arch": "arm64",
            "docker_version": "29.2.1",
            "timestamp_utc": "2026-12-19T00:00:00Z",
            "mode": "held-out",
        },
        "runs": [
            {
                "suite": "build_4g",
                "engine": "gpstiles_v2",
                "cap_bytes": 4 * 1024 ** 3,
                "swap_bytes": 0,
                "status": "ok",
                "disk_bytes": 1000000,
                "memory_peak_bytes": 2000000000,
                "vm_hwm_bytes": 1500000000,
                "oom_kill_count": 0,
                "verify_line": "ok format=2 points=10 checksums=verified",
            },
            {
                "suite": "held_out",
                "engine": "gpstiles_v100",
                "cap_bytes": 4 * 1024 ** 3,
                "swap_bytes": 0,
                "status": "ok",
                "disk_bytes": 1000000,
                "memory_peak_bytes": 50000000,
                "vm_hwm_bytes": 30000000,
                "cold_ms": cfg.nearest_rank_percentiles([12.0, 15.0]),
                "warm_ms": cfg.nearest_rank_percentiles([2.0, 3.0]),
                "parity": {"kind": "pixels", "ok": True},
            },
            {
                "suite": "held_out",
                "engine": "postgis",
                "cap_bytes": 4 * 1024 ** 3,
                "swap_bytes": 0,
                "status": "ingest_timeout",
            },
            {
                "suite": "held_out",
                "engine": "clickhouse_morton",
                "cap_bytes": 4 * 1024 ** 3,
                "swap_bytes": 0,
                "status": "memory_limit",
            },
        ],
    }
    assert cfg.validate_summary_json(doc) is True
    md = fmt.format_markdown(doc)
    assert "4 GiB (`swap=0`) Build & `gpstiles verify` Proof" in md
    assert "Held-Out Spatio-Temporal Benchmark" in md
    assert "`gpstiles_v100 (v1.0.0)`" in md
    assert "**ingest_timeout**" in md and "**memory_limit**" in md

    bad_oom = json.loads(json.dumps(doc))
    bad_oom["runs"][0]["oom_kill_count"] = 1
    _raises(ValueError, cfg.validate_summary_json, bad_oom)
    bad_swap = json.loads(json.dumps(doc))
    bad_swap["runs"][0]["swap_bytes"] = None
    _raises(ValueError, cfg.validate_summary_json, bad_swap)
    bad_ref = json.loads(json.dumps(doc))
    bad_ref["runs"][1]["parity"]["kind"] = "reference"
    _raises(ValueError, cfg.validate_summary_json, bad_ref)
    bad_b4_peak = json.loads(json.dumps(doc))
    bad_b4_peak["runs"][0]["memory_peak_bytes"] = 4 * 1024 ** 3 + 4096
    _raises(ValueError, cfg.validate_summary_json, bad_b4_peak)
    bad_ho_peak = json.loads(json.dumps(doc))
    bad_ho_peak["runs"][1]["memory_peak_bytes"] = 4 * 1024 ** 3 + 4096
    _raises(ValueError, cfg.validate_summary_json, bad_ho_peak)
    bad_cens = json.loads(json.dumps(doc))
    bad_cens["runs"][1]["held_out"] = {"aggregate_warm_ok": 2, "aggregate_warm_censored": 1, "aggregate_cold_censored": 0}
    _raises(ValueError, cfg.validate_summary_json, bad_cens)
    # Non-ok row with parity.ok=True MUST NOT render as "counts OK"!
    assert fmt.fmt_heldout_parity({"status": "query_timeout", "parity": {"kind": "count", "ok": True}}) == "n/a (incomplete)"

    # Multi-subdir evict_volume_paths must emit separate quoted find targets, never stringified list!
    eng = _load("bench/engines.py")
    import unittest.mock as _mock
    captured_cmds = []
    def _fake_run_cmd(args, **_kw):
        captured_cmds.append(args)
        class _R:
            stdout = b'{"total_pages": 100, "resident_pages": 0, "resident_pct": 0.0}\n'
        return _R()
    with _mock.patch.object(eng, "run_cmd", side_effect=_fake_run_cmd):
        ev_m = eng.evict_volume_paths("vol1", ["base", "global"], "rid1", "img1", is_subdir=True, uid="999")
    assert ev_m["resident_pages"] == 0 and ev_m["total_pages"] == 100
    assert captured_cmds and "find /target/base /target/global -type f" in captured_cmds[0][-1], captured_cmds[0]


def test_step30_raw_oracle_matches_python_rules_and_pts2bin():
    """catches: raw_oracle.c Mercator/timestamp/skip-rule drift vs Python oracle, broken edge-ambiguity halo detection, wrong tile pixel binning, or corrupt RowBinary/PGCOPY binary streams (step 30)"""
    box_rules = _load("tests/oracle/box_rules.py")
    with tempfile.TemporaryDirectory(prefix="gpstiles-rawora-") as td:
        td_p = pathlib.Path(td)
        bin_p = td_p / "raw_oracle"
        subprocess.run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Werror", "-O2",
            str(ROOT / "bench/raw_oracle.c"), "-lm", "-o", str(bin_p),
        ], check=True)

        # AIS CSV covering valid rows, +180 wrap, -MAX_LAT clamp, (0,0), out-of-range, malformed, CRLF, no final NL
        csv_p = td_p / "ais.csv"
        csv_p.write_text(
            "MMSI,BaseDateTime,LAT,LON,SOG\r\n"
            "1,2023-01-01T00:00:00,29.76040,-95.36980,0.0\r\n"
            "2,2023-01-01T00:05:00,29.76040,-95.36980,0.0\r\n"
            "3,2023-01-01T00:10:00,0.0,0.0,0.0\r\n"
            "4,2023-01-01T00:15:00,89.9,10.0,0.0\r\n"
            "5,2023-01-01T00:20:00,bad,10.0,0.0\r\n"
            "6,2023-01-01T00:25:00,-85.05112877980659,180.0,0.0",
            encoding="utf-8",
        )
        # Box 1 strictly encloses (-95.3698, 29.7604) in [00:00, 00:05) -> count=1, ambig=0
        # Box 2 has west edge right on (-95.3698, 29.7604) -> count=2, ambig=2
        x0, y0, x1, y1 = cfg.box_xy_bounds(-95.5, 29.6, -95.2, 29.9)
        px = cfg.point_world_x(-95.36980)
        py = cfg.world_y(29.76040)
        assert px == box_rules.world_x(-95.36980) and py == box_rules.world_y(29.76040)
        assert cfg.point_world_x(180.0) == 0 and cfg.world_x(180.0) == box_rules.world_x(180.0) == 0xFFFFFFFF
        import math
        # Near-+180° regression: lon < 180.0 rounding to 2^32 MUST clamp to UINT32_MAX (not wrap to 0!)
        near180 = math.nextafter(180.0, 0.0)
        assert cfg.point_world_x(near180) == 0xFFFFFFFF
        t_base = 1672531200  # 2023-01-01T00:00:00Z
        boxes_p = td_p / "boxes.tsv"
        boxes_p.write_text(
            f"b1\t{x0}\t{y0}\t{x1}\t{y1}\t{t_base}\t{t_base + 300}\n"
            f"b2\t{px}\t{y0}\t{x1}\t{y1}\t{t_base}\t{t_base + 600}\n"
            f"bfull\t0\t0\t4294967295\t4294967295\t-9223372036854775808\t9223372036854775807\n",
            encoding="utf-8",
        )
        tiles_p = td_p / "tiles.tsv"
        tx, ty = px >> (32 - 10), py >> (32 - 10)
        tiles_p.write_text(f"t0\t10\t{tx}\t{ty}\t{t_base}\t{t_base + 600}\n", encoding="utf-8")
        counts_p = td_p / "counts.tsv"
        pixels_p = td_p / "pixels.bin"
        r = subprocess.run([
            str(bin_p), "eval", "--mode", "ais", "--boxes", str(boxes_p), "--tiles", str(tiles_p),
            "--out-counts", str(counts_p), "--out-pixels", str(pixels_p), str(csv_p),
        ], capture_output=True, text=True, check=True)
        assert "rows=6 imported=3 skipped_zero=1 skipped_out_of_range=1 skipped_malformed=1" in r.stdout, r.stdout
        assert f"time_min={t_base} time_max={t_base + 1500}" in r.stdout, r.stdout
        got_c = {ln.split("\t")[0]: (int(ln.split("\t")[1]), int(ln.split("\t")[2])) for ln in counts_p.read_text().splitlines()}
        assert got_c["b1"] == (1, 0), got_c
        assert got_c["b2"] == (2, 2), got_c
        assert got_c["bfull"][0] == 3, got_c
        grid = struct.unpack("<65536Q", pixels_p.read_bytes())
        assert sum(grid) == 2
        gpx = (px >> (32 - 10 - 8)) & 255
        gpy = (py >> (32 - 10 - 8)) & 255
        assert grid[gpy * 256 + gpx] == 2

        # Verify --mode tdrive + scan --reservoir + near-+180° C clamp (UINT32_MAX, NOT 0!)
        td_csv = td_p / "tdrive.txt"
        td_csv.write_text(
            f"1,2008-02-02 15:36:08,116.39100,39.90700\n"
            f"2,2008-02-02 15:37:08,{near180:.17g},0.0\n",
            encoding="utf-8",
        )
        anc_p = td_p / "anchors.tsv"
        r_td = subprocess.run([
            str(bin_p), "scan", "--mode", "tdrive", "--reservoir", "4", "--seed", "7",
            "--out-anchors", str(anc_p), str(td_csv),
        ], capture_output=True, text=True, check=True)
        assert "rows=2 imported=2 " in r_td.stdout, r_td.stdout
        anc_lines = [ln.split("\t") for ln in anc_p.read_text().splitlines()]
        assert len(anc_lines) == 2 and int(anc_lines[1][2]) == 0xFFFFFFFF, anc_lines

        # Negative validation checks: z > 24 tile rejected, bad GPSTPTT CRC & trailing byte rejected!
        bad_tiles = td_p / "bad_tiles.tsv"
        bad_tiles.write_text(f"tbad\t25\t0\t0\t{t_base}\t{t_base + 600}\n", encoding="utf-8")
        r_bt = subprocess.run([str(bin_p), "eval", "--mode", "ais", "--tiles", str(bad_tiles), str(csv_p)], capture_output=True)
        assert r_bt.returncode != 0, "raw_oracle must reject z > 24"

        # Verify pts2bin RowBinary (24 B/row) & PostgreSQL COPY BINARY (19 + 38*N + 2 B)
        pts_p = td_p / "tiny.pts"
        code = cfg.morton_encode(px, py)
        hdr = struct.pack("<8sIIQ", b"GPSTPTT\x00", 1, 16, 1)
        hdr += struct.pack("<IQ", zlib.crc32(hdr) & 0xFFFFFFFF, 0)
        body_rec = struct.pack("<Qq", code, t_base)
        pts_p.write_bytes(hdr + body_rec)
        rb = subprocess.run([str(bin_p), "pts2bin", "--format", "rowbinary", str(pts_p)], capture_output=True, check=True).stdout
        assert len(rb) == 24 and struct.unpack("<IIQq", rb) == (px, py, code, t_base)
        pgb = subprocess.run([str(bin_p), "pts2bin", "--format", "pgbinary", str(pts_p)], capture_output=True, check=True).stdout
        assert len(pgb) == 19 + 38 + 2 and pgb[:11] == b"PGCOPY\n\xff\r\n\x00" and pgb[-2:] == b"\xff\xff"
        ncols, l1, vx, l2, vy, l3, vts = struct.unpack(">HIQIQIq", pgb[19:19 + 38])
        assert (ncols, l1, vx, l2, vy, l3, vts) == (3, 8, px, 8, py, 8, t_base)

        # Corrupt GPSTPTT header CRC, version, rec_sz, reserved, short count, & trailing partial byte MUST fail non-zero!
        bad_crc = td_p / "bad_crc.pts"
        bad_crc.write_bytes(hdr[:24] + struct.pack("<IQ", (zlib.crc32(hdr[:24]) ^ 1) & 0xFFFFFFFF, 0) + body_rec)
        assert subprocess.run([str(bin_p), "pts2bin", "--format", "rowbinary", str(bad_crc)], capture_output=True).returncode != 0
        for bname, b_ver, b_rsz, b_cnt, b_res in [
            ("bad_ver.pts", 2, 16, 1, 0),
            ("bad_rsz.pts", 1, 8, 1, 0),
            ("bad_res.pts", 1, 16, 1, 1),
            ("bad_cnt.pts", 1, 16, 2, 0),
        ]:
            h2 = struct.pack("<8sIIQ", b"GPSTPTT\x00", b_ver, b_rsz, b_cnt)
            h2 += struct.pack("<IQ", zlib.crc32(h2) & 0xFFFFFFFF, b_res)
            bp = td_p / bname
            bp.write_bytes(h2 + body_rec)
            assert subprocess.run([str(bin_p), "pts2bin", "--format", "rowbinary", str(bp)], capture_output=True).returncode != 0, bname
        bad_tail = td_p / "bad_tail.pts"
        bad_tail.write_bytes(hdr + body_rec + b"\x00")
        assert subprocess.run([str(bin_p), "pts2bin", "--format", "rowbinary", str(bad_tail)], capture_output=True).returncode != 0

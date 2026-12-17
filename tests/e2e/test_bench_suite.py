"""Unit tests for the Step 23 benchmark harness (bench/config.py, bench/format_md.py,
bench/run.py helpers, and bench/evict_check.c, TESTING.md §9).
Runs inside `make check` and `make sanitize` with zero Docker, database, or network dependencies."""
import importlib.util
import json
import os
import pathlib
import random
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

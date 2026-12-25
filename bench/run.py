"""run.py: reproducible CLI runner for Step 23 Dockerized 2 GiB / 4 GiB benchmarks
(modes: smoke, out-of-ram, time-compare, http). Enforces per-run UUID cleanup, path-alias
rejection, atomic JSON/Markdown output, and schema_version=1 validation."""
import argparse
import atexit
import datetime
import json
import os
import pathlib
import platform
import shlex
import signal
import struct
import sys
import tempfile
import zlib

_BENCH_DIR = str(pathlib.Path(__file__).resolve().parent)
if _BENCH_DIR not in sys.path:
    sys.path.insert(0, _BENCH_DIR)

from config import (
    SCHEMA_VERSION,
    align_time_window,
    atomic_write_text,
    box_xy_bounds,
    build_aligned_time_windows,
    build_tile_manifest,
    check_paths_no_alias,
    parse_mem_cap,
    tile_morton_range,
    validate_summary_json,
)
from engines import (
    ROOT,
    _copy_into_volume,
    _gpstiles_build_in_docker,
    _next_tmp_name,
    _oracle_box_count,
    _oracle_tile_count,
    bench_clickhouse_time_queries,
    bench_datamaps_tiles,
    bench_gpstiles_cli_tiles,
    bench_gpstiles_http_out_of_ram,
    bench_gpstiles_time_queries,
    bench_http_server_engine,
    bench_labels,
    bench_postgis_time_queries,
    cleanup_run_resources,
    compute_bench_fingerprint,
    compute_v2_src_fingerprint,
    create_volume,
    docker_version,
    ensure_images,
    generate_synthetic_timed_dataset,
    new_run_id,
    prune_orphan_resources,
    remove_volume,
    ro_file_mount,
    run_cmd,
)
from format_md import format_markdown


def git_info():
    r_sha = run_cmd(["git", "rev-parse", "HEAD"], cwd=ROOT, check=False, timeout=10)
    sha = r_sha.stdout.decode("utf-8", errors="replace").strip() if r_sha.returncode == 0 else "nogit"
    r_st = run_cmd(["git", "status", "--porcelain"], cwd=ROOT, check=False, timeout=10)
    dirty = bool(r_st.stdout.decode("utf-8", errors="replace").strip()) if r_st.returncode == 0 else True
    r_src = run_cmd(
        ["git", "status", "--porcelain", "--", "Makefile", "src", "www", "tools/embed.sh", "tools/minify.py", "tools/pack.c"],
        cwd=ROOT, check=False, timeout=10,
    )
    src_dirty = bool(r_src.stdout.decode("utf-8", errors="replace").strip()) if r_src.returncode == 0 else True
    return sha, dirty, src_dirty


def make_meta(
    mode,
    caps,
    cpus,
    image_digests=None,
    manifest=None,
    engine_versions=None,
    reproduce_cmd="",
    extra=None,
    note="",
):
    sha, dirty, src_dirty = git_info()
    meta = {
        "git_sha": sha,
        "dirty": dirty,
        "src_dirty": src_dirty,
        "src_fingerprint": compute_v2_src_fingerprint(),
        "bench_sha": compute_bench_fingerprint(),
        "host": f"{platform.system()} {platform.release()}",
        "arch": platform.machine(),
        "docker_version": docker_version(),
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "mode": mode,
        "caps": list(caps),
        "cpus": int(cpus),
        "image_digests": dict(image_digests or {}),
        "cold_cache_note": note or (
            "VM-cold: dataset/DB stored on container-local Linux ext4 Docker volume; before every cold query, "
            "DB servers stop cleanly (freeing internal buffers) and evict_check calls posix_fadvise(POSIX_FADV_DONTNEED) "
            "+ mincore() asserting total_pages > 0 and 0.0% Linux-VM resident. On macOS Docker Desktop, the macOS host "
            "may still cache the VM disk image."
        ),
    }
    if manifest is not None:
        meta["manifest"] = manifest
    if engine_versions:
        meta["engine_versions"] = dict(engine_versions)
    if reproduce_cmd:
        meta["reproduce_cmd"] = reproduce_cmd
    if extra:
        meta.update(extra)
    return meta


def _pts_to_tsv_and_oracle(timed_pts_path, tsv_out_path, boxes, windows):
    """Streams a 36-byte GPSTPTT timed .pts file in chunks (never loads all records into RAM),
    writes integer `x\\ty\\tmorton\\tts` TSV for ClickHouse & PostGIS, and computes exact brute-force
    oracle counts for every (box, aligned_window) query simultaneously."""
    counts = [[0] * len(windows) for _ in boxes]
    box_bounds = [box_xy_bounds(w, s, e, n) for (_, w, s, e, n, _) in boxes]
    win_bounds = [
        (win["sql_start"], win["sql_end"]) if supported else None
        for (_, supported, win) in windows
    ]

    # Fast bit-deinterleave table for 16-bit chunks (8-bit x + 8-bit y)
    ev = [0] * 65536
    od = [0] * 65536
    for v in range(65536):
        ex = 0
        ey = 0
        for b in range(8):
            ex |= ((v >> (2 * b)) & 1) << b
            ey |= ((v >> (2 * b + 1)) & 1) << b
        ev[v] = ex
        od[v] = ey

    total = 0
    with open(timed_pts_path, "rb") as fin, open(tsv_out_path, "w", encoding="utf-8", buffering=4 * 1024 * 1024) as fout:
        hdr = fin.read(36)
        if len(hdr) != 36 or hdr[:8] != b"GPSTPTT\x00":
            raise ValueError(f"{timed_pts_path} is not a GPSTPTT timed .pts file")
        ver, rec_sz, n_records, hdr_crc, pad = struct.unpack_from("<IIQIQ", hdr, 8)
        if ver != 1 or rec_sz != 16 or pad != 0 or (zlib.crc32(hdr[:24]) & 0xFFFFFFFF) != hdr_crc:
            raise ValueError(f"{timed_pts_path} has corrupt GPSTPTT header")
        rec_struct = struct.Struct("<Qq")
        chunk_recs = 65536
        while True:
            buf = fin.read(chunk_recs * 16)
            if not buf:
                break
            if len(buf) % 16 != 0:
                raise ValueError(f"{timed_pts_path} has truncated trailing record ({len(buf) % 16} extra bytes)")
            lines = []
            for code, ts in rec_struct.iter_unpack(buf):
                wx = (
                    ev[code & 0xFFFF]
                    | (ev[(code >> 16) & 0xFFFF] << 8)
                    | (ev[(code >> 32) & 0xFFFF] << 16)
                    | (ev[(code >> 48) & 0xFFFF] << 24)
                )
                wy = (
                    od[code & 0xFFFF]
                    | (od[(code >> 16) & 0xFFFF] << 8)
                    | (od[(code >> 32) & 0xFFFF] << 16)
                    | (od[(code >> 48) & 0xFFFF] << 24)
                )
                lines.append(f"{wx}\t{wy}\t{code}\t{ts}\n")
                for bi, (x0, y0, x1, y1) in enumerate(box_bounds):
                    if x0 <= wx <= x1 and y0 <= wy <= y1:
                        row = counts[bi]
                        for wi, wb in enumerate(win_bounds):
                            if wb is not None and wb[0] <= ts < wb[1]:
                                row[wi] += 1
                total += 1
            fout.writelines(lines)
    if total != n_records:
        raise ValueError(f"timed .pts count mismatch: header={n_records} read={total}")
    return total, counts, box_bounds


def _pts_tile_oracle(pts_path, tiles):
    """Streams an untimed (8-byte packed uint64) or timed (36-byte GPSTPTT + 16-byte) .pts file
    in O(1) RAM and computes exact brute-force point counts for every tile in `tiles`."""
    p = pathlib.Path(pts_path)
    sz = p.stat().st_size
    unique_tiles = list(dict.fromkeys(tiles))
    ranges = [(t, *tile_morton_range(*t)) for t in unique_tiles]
    counts = {t: 0 for t in unique_tiles}
    with open(p, "rb") as fin:
        head = fin.read(8)
        fin.seek(0)
        if head == b"GPSTPTT\x00" and (sz % 8 == 4):
            hdr = fin.read(36)
            if len(hdr) != 36:
                raise ValueError(f"{pts_path}: truncated GPSTPTT header")
            ver, rec_sz, n_records, hdr_crc, pad = struct.unpack_from("<IIQIQ", hdr, 8)
            if ver != 1 or rec_sz != 16 or pad != 0 or (zlib.crc32(hdr[:24]) & 0xFFFFFFFF) != hdr_crc:
                raise ValueError(f"{pts_path}: corrupt GPSTPTT header")
            st = struct.Struct("<Qq")
            total = 0
            while True:
                buf = fin.read(65536 * 16)
                if not buf:
                    break
                if len(buf) % 16 != 0:
                    raise ValueError(f"{pts_path}: truncated GPSTPTT record")
                for code, _ in st.iter_unpack(buf):
                    for t, lo, hi in ranges:
                        if lo <= code < hi:
                            counts[t] += 1
                    total += 1
            if total != n_records:
                raise ValueError(f"{pts_path}: GPSTPTT count mismatch header={n_records} read={total}")
        else:
            if sz % 8 != 0:
                raise ValueError(f"{pts_path}: untimed .pts size {sz} not a multiple of 8")
            st = struct.Struct("<Q")
            while True:
                buf = fin.read(65536 * 8)
                if not buf:
                    break
                for (code,) in st.iter_unpack(buf):
                    for t, lo, hi in ranges:
                        if lo <= code < hi:
                            counts[t] += 1
    return counts


def _gpstiles_info(gpt2_path, run_id, v2_image):
    """Reads `gpstiles info` key=value output from the immutable v2 Docker image."""
    cname = _next_tmp_name(run_id, "info")
    r = run_cmd([
        "docker", "run", "--rm", "--name", cname, *bench_labels(run_id),
        "--network", "none",
        "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit=64",
        *ro_file_mount(gpt2_path, "/in/ds.gpt2"),
        v2_image, "info", "/in/ds.gpt2",
    ], timeout=30, container_on_timeout=cname)
    info = {}
    for ln in r.stdout.decode("utf-8").splitlines():
        if "=" in ln:
            k, v = ln.split("=", 1)
            info[k.strip()] = v.strip()
    return info


def run_smoke(caps, cpus, run_id, rebuild_v2=False):
    """Runs all 5 engines (gpstiles_v2, gpstiles_v1, datamaps, clickhouse_morton/time, postgis)
    on a deterministic 60k timed synthetic dataset across every requested cap (default 2g,4g),
    verifying cgroup v2 enforcement, VM-cold eviction, exact count parity, and v2==v1 RGBA pixel parity."""
    images, digests = ensure_images(
        {"gpstiles_v2", "gpstiles_v1", "datamaps", "clickhouse_morton", "clickhouse_time", "postgis"},
        rebuild_v2=rebuild_v2,
    )
    v2_img = images["gpstiles_v2"]
    v1_img = images["gpstiles_v1"]
    runs = []
    engine_versions = {}
    with tempfile.TemporaryDirectory(prefix="gpstiles-bench-smoke-") as td:
        os.chmod(td, 0o755)
        work = pathlib.Path(td)
        ds = generate_synthetic_timed_dataset(work, n_points=60000, seed=23, time_step=60)
        gpt2_p, _ = _gpstiles_build_in_docker(v2_img, ds["csv_path"], work, "synth", run_id, timed=True, time_step=60, fmt="v2")
        gpt1_p, _ = _gpstiles_build_in_docker(v1_img, ds["csv_path"], work, "synth_v1", run_id, timed=False, fmt="v1")

        manifest = build_tile_manifest(23, [
            (0, 0, 0),
            (4, 4, 6),       # Eastern US
            (10, 301, 384),  # Manhattan
            (10, 843, 388),  # Beijing
            (10, 487, 383),  # Porto
            (12, 1205, 1540),
            (10, 10, 10),    # Empty ocean tile
        ])
        tiles = [tuple(t) for t in manifest["tiles"]]
        expected_tile_counts = {t: _oracle_tile_count(ds["points"], *t) for t in tiles}

        w_full = align_time_window(ds["base_ts"], ds["max_ts"], 60, ds["base_ts"], ds["base_ts"] + 72 * 3600)
        w_day = align_time_window(ds["base_ts"], ds["max_ts"], 60, ds["base_ts"] + 24 * 3600, ds["base_ts"] + 48 * 3600)
        w_hour = align_time_window(ds["base_ts"], ds["max_ts"], 60, ds["base_ts"] + 36 * 3600, ds["base_ts"] + 37 * 3600)
        boxes = [
            ("World", -180.0, -85.05, 180.0, 85.05, (0, 0, 0)),
            ("NYC Metro", -74.25, 40.50, -73.70, 40.95, (10, 301, 384)),
            ("Midtown", -74.02, 40.72, -73.95, 40.79, (12, 1205, 1540)),
        ]
        queries = []
        for blabel, west, south, east, north, tile in boxes:
            x0, y0, x1, y1 = box_xy_bounds(west, south, east, north)
            for wlabel, win in (("Full 72h", w_full), ("1 Day", w_day), ("1 Hour", w_hour)):
                exp = _oracle_box_count(ds["points"], x0, y0, x1, y1, win["sql_start"], win["sql_end"])
                queries.append({
                    "label": f"{blabel} · {wlabel}",
                    "supported": True,
                    "west": west, "south": south, "east": east, "north": north,
                    "x0": x0, "y0": y0, "x1": x1, "y1": y1,
                    "gpstiles_t0": win["gpstiles_t0"], "gpstiles_t1": win["gpstiles_t1"],
                    "sql_start": win["sql_start"], "sql_end": win["sql_end"],
                    "expected_count": exp,
                    "tile": tile,
                })

        vol = f"gpstiles-bench-smoke-vol-{run_id}"
        remove_volume(vol)
        create_volume(vol, run_id)
        all_pruning = {}
        try:
            _copy_into_volume(vol, {
                gpt2_p: "synth.gpt2",
                gpt1_p: "synth_v1.gpt",
                ds["dm_path"]: "synth_dm.txt",
            }, run_id, v2_img)

            for cap in caps:
                tag = f"smoke-{cap}"
                r1, ref_digests, _ = bench_gpstiles_cli_tiles(
                    "gpstiles_v1", v1_img, vol, "synth_v1.gpt", cap, cpus, tiles,
                    "synth-60k", "smoke", gpt1_p.stat().st_size, run_id, allow_fits_ram=True,
                    warm_repeats=2, expected_counts=expected_tile_counts, run_tag=tag,
                )
                r2, _, _ = bench_gpstiles_cli_tiles(
                    "gpstiles_v2", v2_img, vol, "synth.gpt2", cap, cpus, tiles,
                    "synth-60k", "smoke", gpt2_p.stat().st_size, run_id, allow_fits_ram=True,
                    warm_repeats=2, ref_pixel_digests=ref_digests, expected_counts=expected_tile_counts, run_tag=tag,
                )
                rdm = bench_datamaps_tiles(
                    vol, "synth_dm.txt", cap, cpus, tiles, "synth-60k", "smoke", run_id,
                    allow_fits_ram=True, warm_repeats=2, expected_counts=expected_tile_counts, run_tag=tag,
                )
                runs.extend([r2, r1, rdm])

                # Also exercise headline persistent serving adapter (out_of_ram_http) at EVERY cap!
                h1, href_digests, _ = bench_gpstiles_http_out_of_ram(
                    "gpstiles_v1", v1_img, vol, "synth_v1.gpt", cap, cpus, tiles,
                    "synth-60k", gpt1_p.stat().st_size, run_id, v2_img,
                    allow_fits_ram=True, warm_repeats=2, expected_counts=expected_tile_counts, run_tag=f"{tag}-v1",
                )
                h2, _, _ = bench_gpstiles_http_out_of_ram(
                    "gpstiles_v2", v2_img, vol, "synth.gpt2", cap, cpus, tiles,
                    "synth-60k", gpt2_p.stat().st_size, run_id, v2_img,
                    allow_fits_ram=True, warm_repeats=2, ref_pixel_digests=href_digests,
                    expected_counts=expected_tile_counts, run_tag=f"{tag}-v2",
                )
                runs.extend([h2, h1])

                # Exercise Spatial + Time across ALL 4 engines at EVERY requested cap!
                runs.extend(bench_gpstiles_time_queries(
                    vol, "synth.gpt2", cap, cpus, queries, "synth-60k", "time_compare",
                    gpt2_p.stat().st_size, run_id, v2_img, warm_repeats=3, run_tag=f"sm-{cap}",
                ))
                ch_runs, ch_vers, ch_pruning = bench_clickhouse_time_queries(
                    ds["tsv_path"], cap, cpus, queries, "synth-60k", "time_compare",
                    run_id, v2_img, warm_repeats=3, run_tag=f"sm-{cap}",
                )
                runs.extend(ch_runs)
                engine_versions.update(ch_vers)
                all_pruning[cap] = ch_pruning

                pg_runs, pg_vers = bench_postgis_time_queries(
                    ds["tsv_path"], cap, cpus, queries, "synth-60k", "time_compare",
                    run_id, v2_img, warm_repeats=3, run_tag=f"sm-{cap}",
                )
                runs.extend(pg_runs)
                engine_versions.update(pg_vers)

                # Exercise HTTP/1.1 + export isolation at EVERY requested cap!
                runs.extend(bench_http_server_engine(
                    "gpstiles_v2", v2_img, vol, "synth.gpt2", cap, cpus,
                    (10, 301, 384), "synth-60k", run_id, v2_img, n_reqs=50, run_tag=f"sm-{cap}-v2",
                ))
                runs.extend(bench_http_server_engine(
                    "gpstiles_v1", v1_img, vol, "synth_v1.gpt", cap, cpus,
                    (10, 301, 384), "synth-60k", run_id, v2_img, n_reqs=50, run_tag=f"sm-{cap}-v1",
                ))
        finally:
            remove_volume(vol)

    return {
        "schema_version": SCHEMA_VERSION,
        "meta": make_meta(
            "smoke", caps, cpus,
            image_digests=digests,
            manifest=manifest,
            engine_versions=engine_versions,
            reproduce_cmd=f"python3 -I -B bench/run.py --mode smoke --caps {','.join(caps)} --cpus {cpus} --out build/bench-smoke.json",
            extra={"granule_pruning": all_pruning},
        ),
        "runs": runs,
    }


def run_out_of_ram(
    gpt1_path,
    gpt2_path,
    dataset_label,
    tiles,
    caps,
    cpus,
    run_id,
    warm_repeats=3,
    http_warm_repeats=5,
    dm_txt=None,
    oracle_pts=None,
    expected_world_count=None,
    allow_fits_ram=False,
    skip_http_oor=False,
    rebuild_v2=False,
    reproduce_cmd="",
):
    """Benchmarks real out-of-RAM datasets (file_bytes > cap_bytes) across:
    1. CLI render (`suite='out_of_ram'`): gpstiles_v2, gpstiles_v1, optional datamaps
    2. Persistent HTTP server (`suite='out_of_ram_http'`): gpstiles_v2, gpstiles_v1"""
    want = {"gpstiles_v2", "gpstiles_v1"}
    if dm_txt:
        want.add("datamaps")
    images, digests = ensure_images(want, rebuild_v2=rebuild_v2)
    v2_img = images["gpstiles_v2"]
    v1_img = images["gpstiles_v1"]

    g1 = pathlib.Path(gpt1_path)
    g2 = pathlib.Path(gpt2_path)
    manifest = build_tile_manifest(23, tiles)
    norm_tiles = [tuple(t) for t in manifest["tiles"]]

    independent_counts = _pts_tile_oracle(oracle_pts, norm_tiles) if oracle_pts else None

    runs = []
    vol = f"gpstiles-bench-oor-{run_id}"
    remove_volume(vol)
    create_volume(vol, run_id)
    try:
        copy_map = {g1: "ds_v1.gpt", g2: "ds_v2.gpt2"}
        if dm_txt:
            copy_map[pathlib.Path(dm_txt)] = "ds_dm.txt"
        _copy_into_volume(vol, copy_map, run_id, v2_img)

        for cap in caps:
            tag = f"oor-{cap}"
            cap_b = parse_mem_cap(cap)
            try:
                r1, ref_digests, v1_counts = bench_gpstiles_cli_tiles(
                    "gpstiles_v1", v1_img, vol, "ds_v1.gpt", cap, cpus, norm_tiles,
                    dataset_label, "out_of_ram", g1.stat().st_size, run_id,
                    allow_fits_ram=allow_fits_ram, warm_repeats=warm_repeats,
                    expected_counts=independent_counts, expected_world_count=expected_world_count,
                    run_tag=tag,
                )
            except RuntimeError as exc:
                r1, ref_digests, v1_counts = (
                    {"suite": "out_of_ram", "engine": "gpstiles_v1", "dataset": dataset_label,
                     "cap_bytes": cap_b, "disk_bytes": g1.stat().st_size, "status": "error", "error": str(exc)},
                    None, None,
                )
            try:
                r2, _, _ = bench_gpstiles_cli_tiles(
                    "gpstiles_v2", v2_img, vol, "ds_v2.gpt2", cap, cpus, norm_tiles,
                    dataset_label, "out_of_ram", g2.stat().st_size, run_id,
                    allow_fits_ram=allow_fits_ram, warm_repeats=warm_repeats,
                    ref_pixel_digests=ref_digests if r1["status"] == "ok" else None,
                    expected_counts=independent_counts if independent_counts is not None else (v1_counts if r1["status"] == "ok" else None),
                    expected_world_count=expected_world_count,
                    run_tag=tag,
                )
            except RuntimeError as exc:
                r2 = {"suite": "out_of_ram", "engine": "gpstiles_v2", "dataset": dataset_label,
                      "cap_bytes": cap_b, "disk_bytes": g2.stat().st_size, "status": "error", "error": str(exc)}
            runs.extend([r2, r1])
            if dm_txt:
                try:
                    rdm = bench_datamaps_tiles(
                        vol, "ds_dm.txt", cap, cpus, norm_tiles, dataset_label, "out_of_ram", run_id,
                        allow_fits_ram=allow_fits_ram, warm_repeats=warm_repeats,
                        expected_counts=independent_counts if independent_counts is not None else (v1_counts if r1["status"] == "ok" else None),
                        run_tag=tag,
                    )
                except RuntimeError as exc:
                    rdm = {"suite": "out_of_ram", "engine": "datamaps", "dataset": dataset_label,
                           "cap_bytes": cap_b, "status": "error", "error": str(exc)}
                runs.append(rdm)

            if not skip_http_oor:
                try:
                    h1, href_digests, hv1_counts = bench_gpstiles_http_out_of_ram(
                        "gpstiles_v1", v1_img, vol, "ds_v1.gpt", cap, cpus, norm_tiles,
                        dataset_label, g1.stat().st_size, run_id, v2_img,
                        allow_fits_ram=allow_fits_ram, warm_repeats=http_warm_repeats,
                        expected_counts=independent_counts, expected_world_count=expected_world_count,
                        run_tag=f"{tag}-v1",
                    )
                except RuntimeError as exc:
                    h1, href_digests, hv1_counts = (
                        {"suite": "out_of_ram_http", "engine": "gpstiles_v1", "dataset": dataset_label,
                         "cap_bytes": cap_b, "disk_bytes": g1.stat().st_size, "status": "error", "error": str(exc)},
                        None, None,
                    )
                try:
                    h2, _, _ = bench_gpstiles_http_out_of_ram(
                        "gpstiles_v2", v2_img, vol, "ds_v2.gpt2", cap, cpus, norm_tiles,
                        dataset_label, g2.stat().st_size, run_id, v2_img,
                        allow_fits_ram=allow_fits_ram, warm_repeats=http_warm_repeats,
                        ref_pixel_digests=href_digests if h1["status"] == "ok" else None,
                        expected_counts=independent_counts if independent_counts is not None else (hv1_counts if h1["status"] == "ok" else None),
                        expected_world_count=expected_world_count,
                        run_tag=f"{tag}-v2",
                    )
                except RuntimeError as exc:
                    h2 = {"suite": "out_of_ram_http", "engine": "gpstiles_v2", "dataset": dataset_label,
                          "cap_bytes": cap_b, "disk_bytes": g2.stat().st_size, "status": "error", "error": str(exc)}
                runs.extend([h2, h1])
    finally:
        remove_volume(vol)

    return {
        "schema_version": SCHEMA_VERSION,
        "meta": make_meta(
            "out-of-ram", caps, cpus,
            image_digests=digests,
            manifest=manifest,
            reproduce_cmd=reproduce_cmd,
            extra={
                "warm_repeats": warm_repeats,
                "http_warm_repeats": http_warm_repeats,
                "oracle": "pts_file" if oracle_pts else ("world_total_design13" if expected_world_count else "v1_reference"),
            },
        ),
        "runs": runs,
    }


def run_http_compare(gpt1_path, gpt2_path, dataset_label, tile_zxy, caps, cpus, run_id, n_reqs=200, rebuild_v2=False, reproduce_cmd=""):
    """Benchmarks HTTP/1.1 keep-alive, indexed PNG, ETag/304, and export isolation across v2, step-21, and v1
    for EVERY requested memory cap."""
    images, digests = ensure_images({"gpstiles_v2", "gpstiles_s21", "gpstiles_v1"}, rebuild_v2=rebuild_v2)
    v2_img = images["gpstiles_v2"]
    g1, g2 = pathlib.Path(gpt1_path), pathlib.Path(gpt2_path)
    manifest = build_tile_manifest(23, [tile_zxy])
    vol = f"gpstiles-bench-http-{run_id}"
    remove_volume(vol)
    create_volume(vol, run_id)
    runs = []
    try:
        _copy_into_volume(vol, {g1: "ds_v1.gpt", g2: "ds_v2.gpt2"}, run_id, v2_img)
        for cap in caps:
            for eng, img, fn in (
                ("gpstiles_v2", v2_img, "ds_v2.gpt2"),
                ("gpstiles_s21", images["gpstiles_s21"], "ds_v2.gpt2"),
                ("gpstiles_v1", images["gpstiles_v1"], "ds_v1.gpt"),
            ):
                runs.extend(bench_http_server_engine(
                    eng, img, vol, fn, cap, cpus, tile_zxy, dataset_label,
                    run_id, v2_img, n_reqs=n_reqs, run_tag=f"{cap}-{eng}",
                ))
    finally:
        remove_volume(vol)
    return {
        "schema_version": SCHEMA_VERSION,
        "meta": make_meta(
            "http", caps, cpus,
            image_digests=digests,
            manifest=manifest,
            reproduce_cmd=reproduce_cmd,
            extra={"n_reqs": n_reqs},
        ),
        "runs": runs,
    }


def run_time_compare(timed_pts_path, gpt2_path, dataset_label, preset, caps, cpus, run_id, warm_repeats=20, rebuild_v2=False, reproduce_cmd=""):
    """Head-to-head 9-query Spatial+Time comparison across EVERY requested hard cgroup cap (default 4g, swap=0):
    gpstiles_v2 (WM) vs ClickHouse (space-first with Morton range decomposition + time-first) vs native PostGIS."""
    images, digests = ensure_images({"gpstiles_v2", "clickhouse_morton", "clickhouse_time", "postgis"}, rebuild_v2=rebuild_v2)
    v2_img = images["gpstiles_v2"]
    g2 = pathlib.Path(gpt2_path)
    info = _gpstiles_info(g2, run_id, v2_img)
    t_min = int(info["time_min"])
    t_max = int(info["time_max"])
    t_step = int(info["time_step"])
    windows = build_aligned_time_windows(t_min, t_max, t_step)

    if preset == "tdrive":
        boxes = [
            ("World", -180.0, -85.05, 180.0, 85.05, (0, 0, 0)),
            ("Beijing Ring", 116.20, 39.75, 116.58, 40.08, (10, 843, 388)),
            ("Central Grid", 116.35, 39.88, 116.45, 39.95, (12, 3372, 1552)),
        ]
    elif preset == "nyc":
        boxes = [
            ("World", -180.0, -85.05, 180.0, 85.05, (0, 0, 0)),
            ("Manhattan", -74.02, 40.70, -73.92, 40.82, (11, 602, 769)),
            ("Midtown", -73.995, 40.745, -73.965, 40.768, (14, 4824, 6157)),
        ]
    else:
        raise ValueError(f"unknown time-compare preset: {preset!r}")

    engine_versions = {}
    all_pruning = {}
    runs = []

    with tempfile.TemporaryDirectory(prefix="gpstiles-bench-time-") as td:
        tsv_p = pathlib.Path(td) / "pts.tsv"
        total, counts, box_bounds = _pts_to_tsv_and_oracle(timed_pts_path, tsv_p, boxes, windows)
        queries = []
        for bi, (blabel, west, south, east, north, tile) in enumerate(boxes):
            x0, y0, x1, y1 = box_bounds[bi]
            for wi, (wlabel, supported, win) in enumerate(windows):
                qrec = {
                    "label": f"{blabel} · {wlabel}",
                    "supported": supported,
                    "west": west, "south": south, "east": east, "north": north,
                    "x0": x0, "y0": y0, "x1": x1, "y1": y1,
                    "tile": tile,
                }
                if supported:
                    qrec.update({
                        "gpstiles_t0": win["gpstiles_t0"], "gpstiles_t1": win["gpstiles_t1"],
                        "sql_start": win["sql_start"], "sql_end": win["sql_end"],
                        "expected_count": counts[bi][wi],
                    })
                queries.append(qrec)

        vol = f"gpstiles-bench-tc-{run_id}"
        remove_volume(vol)
        create_volume(vol, run_id)
        try:
            _copy_into_volume(vol, {g2: "ds_timed.gpt2"}, run_id, v2_img)
            for cap_spec in caps:
                tag = f"tc-{cap_spec}"
                runs.extend(bench_gpstiles_time_queries(
                    vol, "ds_timed.gpt2", cap_spec, cpus, queries, f"{dataset_label} ({total:,} pts)",
                    "time_compare", g2.stat().st_size, run_id, v2_img, warm_repeats=warm_repeats, run_tag=tag,
                ))
                ch_runs, ch_vers, ch_pruning = bench_clickhouse_time_queries(
                    tsv_p, cap_spec, cpus, queries, f"{dataset_label} ({total:,} pts)",
                    "time_compare", run_id, v2_img, warm_repeats=warm_repeats, run_tag=tag,
                )
                runs.extend(ch_runs)
                engine_versions.update(ch_vers)
                all_pruning[cap_spec] = ch_pruning

                pg_runs, pg_vers = bench_postgis_time_queries(
                    tsv_p, cap_spec, cpus, queries, f"{dataset_label} ({total:,} pts)",
                    "time_compare", run_id, v2_img, warm_repeats=warm_repeats, run_tag=tag,
                )
                runs.extend(pg_runs)
                engine_versions.update(pg_vers)
        finally:
            remove_volume(vol)

    return {
        "schema_version": SCHEMA_VERSION,
        "meta": make_meta(
            "time-compare", caps, cpus,
            image_digests=digests,
            engine_versions=engine_versions,
            reproduce_cmd=reproduce_cmd,
            extra={
                "preset": preset,
                "warm_repeats": warm_repeats,
                "time_min": t_min,
                "time_max": t_max,
                "time_step": t_step,
                "granule_pruning": all_pruning,
            },
        ),
        "runs": runs,
    }


def _reproduce_cmdline(argv):
    return "python3 -I -B bench/run.py " + " ".join(shlex.quote(a) for a in argv)


def main(argv=None):
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    ap = argparse.ArgumentParser(description="Reproducible Dockerized 2 GiB / 4 GiB benchmark suite for gpstiles")
    ap.add_argument("--mode", choices=["smoke", "out-of-ram", "time-compare", "http", "build-4g", "held-out"], default="smoke")
    ap.add_argument("--caps", default=None, help="Comma-separated memory caps (default: 2g,4g; 4g for build-4g/held-out)")
    ap.add_argument("--cpus", type=int, default=4, help="Equal CPU limit per container")
    ap.add_argument("--gpt1", help="Path to v1 .gpt file (for out-of-ram / http modes)")
    ap.add_argument("--gpt2", help="Path to v2 .gpt2 file (for out-of-ram / time-compare / http / held-out modes)")
    ap.add_argument("--timed-pts", help="Path to GPSTPTT timed .pts file (for time-compare mode)")
    ap.add_argument("--pts-glob", help="Glob for timed .pts inputs (for build-4g / held-out modes)")
    ap.add_argument("--out-gpt2", help="Output .gpt2 path (for build-4g mode)")
    ap.add_argument("--time-step", type=int, help="Quantization step in seconds (for build-4g mode)")
    ap.add_argument("--mem", default="1536M", help="gpstiles build --mem budget (for build-4g mode)")
    ap.add_argument("--engine", default="gpstiles_v2", choices=["gpstiles_v2", "gpstiles_v100"], help="Engine for build-4g mode")
    ap.add_argument("--manifest", help="Frozen held-out query manifest JSON (for held-out mode)")
    ap.add_argument("--pixels", help="Companion raw-oracle pixel grid .bin (for held-out mode)")
    ap.add_argument("--engines", default="gpstiles_v2,gpstiles_v100,clickhouse_morton,clickhouse_time,postgis", help="Comma-separated engines for held-out mode")
    ap.add_argument("--cache-mibs", default="64", help="Comma-separated --cache-mib values for gpstiles_v2 in held-out mode")
    ap.add_argument("--ingest-timeout", type=int, default=3600, help="Ingest timeout in seconds (for held-out mode)")
    ap.add_argument("--warm-timeout", type=int, default=60, help="Warm query timeout in seconds (for held-out mode)")
    ap.add_argument("--cold-timeout", type=int, default=180, help="Cold query timeout in seconds (for held-out mode)")
    ap.add_argument("--ckpt-dir", help="Checkpoint directory (for held-out mode)")
    ap.add_argument("--build-json", action="append", default=[], help="Optional build_4g JSON record(s) to embed in held-out summary")
    ap.add_argument("--oracle-pts", help="Optional .pts file for independent per-tile count oracle in out-of-ram mode")
    ap.add_argument("--expected-world-count", type=int, help="Optional DESIGN §13 independent world (0/0/0) count check")
    ap.add_argument("--preset", choices=["tdrive", "nyc"], default="tdrive", help="Box preset for time-compare")
    ap.add_argument("--datamaps-txt", help="Optional lat,lon text file for datamaps comparison")
    ap.add_argument("--dataset", default="dataset", help="Dataset label in reports")
    ap.add_argument("--tiles", default="0/0/0,5/17/10,10/549/335,12/2199/1343", help="Comma-separated z/x/y tiles")
    ap.add_argument("--warm-repeats", type=int, default=3)
    ap.add_argument("--http-warm-repeats", type=int, default=5)
    ap.add_argument("--n-reqs", type=int, default=200)
    ap.add_argument("--allow-fits-ram", action="store_true")
    ap.add_argument("--skip-http-oor", action="store_true", help="Skip persistent HTTP server pass in out-of-ram mode")
    ap.add_argument("--rebuild-v2", action="store_true")
    ap.add_argument("--require-clean", action="store_true", help="Abort if git working tree is dirty")
    ap.add_argument("--prune-orphans", action="store_true", help="Remove stopped abandoned gpstiles-bench=1 Docker resources (skips live runs unless --force-prune)")
    ap.add_argument("--prune-run", help="Prune only a specific abandoned gpstiles-bench-run=<id>")
    ap.add_argument("--force-prune", action="store_true", help="Force-remove even running gpstiles-bench=1 containers during --prune-orphans")
    ap.add_argument("--out", help="Output JSON summary path")
    ap.add_argument("--md", help="Optional output Markdown report path")
    args = ap.parse_args(raw_argv)

    if args.prune_orphans or args.prune_run:
        removed = prune_orphan_resources(run_id_target=args.prune_run, force=args.force_prune)
        sys.stdout.write(json.dumps({"pruned": removed}) + "\n")
        return 0

    if not args.out:
        ap.error("--out is required unless --prune-orphans is given")

    if args.require_clean:
        _, dirty, _ = git_info()
        if dirty:
            raise SystemExit("bench: --require-clean specified but git working tree has uncommitted changes")

    # Expand --pts-glob and include ALL inputs (--pts-glob, --build-json, --ckpt-dir) in path-alias check!
    import glob as _glob
    matched_pts = sorted(_glob.glob(args.pts_glob)) if args.pts_glob else []
    input_pairs = [
        ("--gpt1", args.gpt1),
        ("--gpt2", args.gpt2),
        ("--timed-pts", args.timed_pts),
        ("--oracle-pts", args.oracle_pts),
        ("--datamaps-txt", args.datamaps_txt),
        ("--manifest", args.manifest),
        ("--pixels", args.pixels),
        ("--ckpt-dir", args.ckpt_dir),
    ]
    input_pairs.extend(("--pts-glob", p) for p in matched_pts)
    input_pairs.extend(("--build-json", bp) for bp in (args.build_json or []))
    check_paths_no_alias(
        [("--out", args.out), ("--md", args.md), ("--out-gpt2", args.out_gpt2)],
        input_pairs,
    )

    caps_raw = args.caps if args.caps is not None else ("4g" if args.mode in ("build-4g", "held-out") else "2g,4g")
    caps = [c.strip() for c in caps_raw.split(",") if c.strip()]
    if not caps:
        ap.error("--caps cannot be empty")
    if args.mode in ("build-4g", "held-out") and len(caps) != 1:
        ap.error(f"--mode {args.mode} requires exactly one --caps value (e.g. --caps 4g), got {caps!r}")
    for c in caps:
        parse_mem_cap(c)

    run_id = new_run_id()
    atexit.register(cleanup_run_resources, run_id)

    def _sig_handler(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, _sig_handler)
    signal.signal(signal.SIGHUP, _sig_handler)

    repro_cmd = _reproduce_cmdline(raw_argv)

    try:
        if args.mode == "smoke":
            doc = run_smoke(caps, args.cpus, run_id, rebuild_v2=args.rebuild_v2)
        elif args.mode == "out-of-ram":
            if not args.gpt1 or not args.gpt2:
                ap.error("--gpt1 and --gpt2 are required for --mode out-of-ram")
            tiles = [tuple(int(p) for p in t.split("/")) for t in args.tiles.split(",") if t.strip()]
            doc = run_out_of_ram(
                args.gpt1, args.gpt2, args.dataset, tiles, caps, args.cpus, run_id,
                warm_repeats=args.warm_repeats, http_warm_repeats=args.http_warm_repeats,
                dm_txt=args.datamaps_txt, oracle_pts=args.oracle_pts,
                expected_world_count=args.expected_world_count,
                allow_fits_ram=args.allow_fits_ram, skip_http_oor=args.skip_http_oor,
                rebuild_v2=args.rebuild_v2, reproduce_cmd=repro_cmd,
            )
        elif args.mode == "time-compare":
            if not args.timed_pts or not args.gpt2:
                ap.error("--timed-pts and --gpt2 are required for --mode time-compare")
            doc = run_time_compare(
                args.timed_pts, args.gpt2, args.dataset, args.preset, caps, args.cpus, run_id,
                warm_repeats=args.warm_repeats, rebuild_v2=args.rebuild_v2, reproduce_cmd=repro_cmd,
            )
        elif args.mode == "build-4g":
            import step30 as _step30
            if not args.pts_glob or not args.out_gpt2 or args.time_step is None:
                ap.error("--pts-glob, --out-gpt2, and --time-step are required for --mode build-4g")
            if not matched_pts:
                ap.error(f"no .pts files matched --pts-glob {args.pts_glob!r}")
            rec = _step30.run_build_4g(
                matched_pts, args.out_gpt2, args.time_step, args.dataset,
                mem_arg=args.mem, cap_spec=caps[0], cpus=args.cpus,
                engine=args.engine, rebuild_v2=args.rebuild_v2,
            )
            doc = {
                "schema_version": 2,
                "meta": make_meta("build-4g", [caps[0]], args.cpus, reproduce_cmd=repro_cmd),
                "runs": [rec],
            }
        elif args.mode == "held-out":
            import step30 as _step30
            if not args.manifest or not args.pixels or not args.gpt2 or not args.pts_glob or not args.ckpt_dir:
                ap.error("--manifest, --pixels, --gpt2, --pts-glob, and --ckpt-dir are required for --mode held-out")
            if not matched_pts:
                ap.error(f"no .pts files matched --pts-glob {args.pts_glob!r}")
            builds = _step30.load_build_records(args.build_json)
            engs = [e.strip() for e in args.engines.split(",") if e.strip()]
            cmibs = tuple(int(x.strip()) for x in args.cache_mibs.split(",") if x.strip())
            doc = _step30.run_heldout_suite(
                args.manifest, args.pixels, args.gpt2, matched_pts, args.out,
                engines=engs, cache_mibs=cmibs, cap_spec=caps[0], cpus=args.cpus,
                ingest_timeout=args.ingest_timeout, warm_timeout=args.warm_timeout,
                cold_timeout=args.cold_timeout, ckpt_dir=args.ckpt_dir,
                build_records=builds, rebuild_v2=args.rebuild_v2, reproduce_cmd=repro_cmd,
            )
        else:
            if not args.gpt1 or not args.gpt2:
                ap.error("--gpt1 and --gpt2 are required for --mode http")
            first_tile = tuple(int(p) for p in args.tiles.split(",")[0].split("/"))
            doc = run_http_compare(
                args.gpt1, args.gpt2, args.dataset, first_tile, caps, args.cpus, run_id,
                n_reqs=args.n_reqs, rebuild_v2=args.rebuild_v2, reproduce_cmd=repro_cmd,
            )

        validate_summary_json(doc)
        atomic_write_text(args.out, json.dumps(doc, indent=2) + "\n")
        md = format_markdown(doc)
        if args.md:
            atomic_write_text(args.md, md)
        sys.stdout.write(md)
        if args.mode == "build-4g" and doc["runs"][0].get("status") != "ok":
            return 1
        return 0
    finally:
        cleanup_run_resources(run_id)


if __name__ == "__main__":
    raise SystemExit(main())

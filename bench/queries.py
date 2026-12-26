"""queries.py: Step 30 deterministic SHA-256 counter-PRNG held-out query generator and
independent raw-data oracle orchestrator (T-Drive raw CSV, AIS 1.2B raw 151 zips via
bench/raw_oracle.c, and NYC 668M raw 24 Parquet files via DuckDB). Never trusts gpstiles
output or .pts files for ground-truth counts or pixel grids."""
import array
import concurrent.futures
import glob
import hashlib
import json
import math
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

_BENCH_DIR = str(pathlib.Path(__file__).resolve().parent)
if _BENCH_DIR not in sys.path:
    sys.path.insert(0, _BENCH_DIR)

from config import (
    MAX_LAT,
    SCHEMA_VERSION_STEP30,
    align_time_window,
    atomic_write_text,
    box_xy_bounds,
    check_paths_no_alias,
    point_world_x,
    world_y,
)

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_SEED = "gpstiles-step30-v2.0-heldout-20261219"
DEFAULT_SEED_SHA256 = hashlib.sha256(DEFAULT_SEED.encode("utf-8")).hexdigest()

DATASET_SPECS = {
    "tdrive": {
        "label": "T-Drive 10.1M",
        "time_step": 10,
        "expected_valid": 10064891,
        "scales_deg": {"wide": 0.703125, "city": 0.087890625, "local": 0.02197265625},
        "windows_sec": {"1d": 86400, "1h": 3600},
        "pixel_zooms": [8, 11, 14],
        "explore_bounds": (115.5, 39.4, 117.4, 40.6),
    },
    "nyc": {
        "label": "NYC Taxi 668M",
        "time_step": 1800,
        "expected_valid": 668475278,
        "scales_deg": {"wide": 0.3515625, "city": 0.087890625, "local": 0.010986328125},
        "windows_sec": {"1d": 86400, "1h": 3600},
        "pixel_zooms": [10, 12, 15],
        "explore_bounds": (-74.25, 40.50, -73.70, 40.95),
    },
    "ais": {
        "label": "NOAA AIS 1.2B",
        "time_step": 300,
        "expected_valid": 1216355854,
        "scales_deg": {"wide": 5.625, "city": 0.703125, "local": 0.087890625},
        "windows_sec": {"1d": 86400, "1h": 3600},
        "pixel_zooms": [6, 9, 12],
        "explore_bounds": (-179.0, 10.0, -60.0, 65.0),
    },
}


def sha256_u64(seed, *parts):
    """Cross-version, cross-arch deterministic uint64 from SHA-256 counter input."""
    key = "|".join([str(seed), *(str(p) for p in parts)]).encode("utf-8")
    return int.from_bytes(hashlib.sha256(key).digest()[:8], "big")


def sha256_f01(seed, *parts):
    """Cross-version deterministic uniform float in [0.0, 1.0)."""
    return (sha256_u64(seed, *parts) >> 11) * (1.0 / (1 << 53))


def sha256_shuffle(items, seed, tag):
    """Deterministic Fisher-Yates permutation using sha256_u64 (never random.Random)."""
    arr = list(items)
    for i in range(len(arr) - 1, 0, -1):
        j = sha256_u64(seed, tag, "shuf", i) % (i + 1)
        arr[i], arr[j] = arr[j], arr[i]
    return arr


def _clamp_box(w, s, e, n):
    """Clamps a lon/lat box strictly inside Web Mercator bounds with w < e and s < n, quantized to 1e-6 deg."""
    lo_lon, hi_lon = -179.999000, 179.999000
    lo_lat, hi_lat = -85.050000, 85.050000
    w = max(lo_lon, min(hi_lon - 0.000100, round(w, 6)))
    e = max(w + 0.000100, min(hi_lon, round(e, 6)))
    s = max(lo_lat, min(hi_lat - 0.000100, round(s, 6)))
    n = max(s + 0.000100, min(hi_lat, round(n, 6)))
    return round(w, 6), round(s, 6), round(e, 6), round(n, 6)


def _align_anchor_window(t_min, t_max, t_step, anchor_ts, dur_sec, frac):
    """Places a bucket-aligned [start, end) window of length dur_sec containing anchor_ts with jitter frac."""
    span = t_max - t_min + 1
    full_end = t_min + ((span + t_step - 1) // t_step) * t_step
    dur = (dur_sec // t_step) * t_step
    if dur <= 0 or full_end - t_min < dur:
        raise ValueError(f"window {dur_sec}s unsupported for [{t_min}, {t_max}] step {t_step}")
    # Snap anchor to its bucket start, then shift start back by frac * dur so anchor lies inside [start, end)
    ab = t_min + ((anchor_ts - t_min) // t_step) * t_step
    max_shift_buckets = max(0, (dur // t_step) - 1)
    shift_b = int(frac * (max_shift_buckets + 1))
    if shift_b > max_shift_buckets:
        shift_b = max_shift_buckets
    start = ab - shift_b * t_step
    if start < t_min:
        start = t_min
    if start + dur > full_end:
        start = full_end - dur
    return align_time_window(t_min, t_max, t_step, start, start + dur)


def _compute_manifest_sha256(manifest):
    payload = {
        "schema_version": manifest["schema_version"],
        "dataset": manifest["dataset"],
        "seed": manifest["seed"],
        "time_min": manifest["time_min"],
        "time_max": manifest["time_max"],
        "time_step": manifest["time_step"],
        "classes": manifest["classes"],
        "queries": [
            {
                "id": q["id"],
                "class": q["class"],
                "west": q["west"],
                "south": q["south"],
                "east": q["east"],
                "north": q["north"],
                "x0": q["x0"],
                "y0": q["y0"],
                "x1": q["x1"],
                "y1": q["y1"],
                "gpstiles_t0": q["gpstiles_t0"],
                "gpstiles_t1": q["gpstiles_t1"],
                "sql_start": q["sql_start"],
                "sql_end": q["sql_end"],
                "cold_sample": q["cold_sample"],
            }
            for q in manifest["queries"]
        ],
        "tile_queries": [
            {
                "id": t["id"],
                "z": t["z"],
                "x": t["x"],
                "y": t["y"],
                "gpstiles_t0": t["gpstiles_t0"],
                "gpstiles_t1": t["gpstiles_t1"],
                "sql_start": t["sql_start"],
                "sql_end": t["sql_end"],
            }
            for t in manifest["tile_queries"]
        ],
    }
    raw = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def _compute_oracle_sha256(manifest):
    """Cryptographically binds every oracle answer, query window semantics, and per-tile pixel-grid digest."""
    payload = {
        "manifest_sha256": manifest.get("manifest_sha256"),
        "raw_valid_count": manifest.get("raw_valid_count"),
        "total_edge_ambig": manifest.get("total_edge_ambig"),
        "queries": [
            {
                "id": q["id"],
                "class": q["class"],
                "window": q["window"],
                "expected_count": q.get("expected_count"),
                "edge_ambig": q.get("edge_ambig"),
            }
            for q in manifest["queries"]
        ],
        "tile_queries": [
            {
                "id": t["id"],
                "z": t["z"],
                "x": t["x"],
                "y": t["y"],
                "gpstiles_t0": t["gpstiles_t0"],
                "gpstiles_t1": t["gpstiles_t1"],
                "expected_count": t.get("expected_count"),
                "pixel_grid_sha256": t.get("pixel_grid_sha256"),
            }
            for t in manifest["tile_queries"]
        ],
    }
    raw = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def build_nyc_duckdb_points_cte(f09, f10):
    """Builds the DuckDB CTE over 2009/2010 NYC TLC Parquet files with UTC floored epoch seconds and
    asinh(tan(lat * (pi / 180.0))) Mercator math matching src/geo.c and src/import.c."""
    max_lat = 85.05112877980659
    pi = math.pi
    return f'''
WITH raw_pts AS (
    SELECT Start_Lon AS lon, Start_Lat AS lat, floor(epoch(try_cast(Trip_Pickup_DateTime AS TIMESTAMP)))::BIGINT AS ts FROM read_parquet({f09!r})
    UNION ALL
    SELECT End_Lon AS lon, End_Lat AS lat, floor(epoch(try_cast(Trip_Dropoff_DateTime AS TIMESTAMP)))::BIGINT AS ts FROM read_parquet({f09!r})
    UNION ALL
    SELECT pickup_longitude AS lon, pickup_latitude AS lat, floor(epoch(try_cast(pickup_datetime AS TIMESTAMP)))::BIGINT AS ts FROM read_parquet({f10!r})
    UNION ALL
    SELECT dropoff_longitude AS lon, dropoff_latitude AS lat, floor(epoch(try_cast(dropoff_datetime AS TIMESTAMP)))::BIGINT AS ts FROM read_parquet({f10!r})
),
valid_pts AS (
    SELECT
        CASE WHEN lon = 180.0 OR lon <= -180.0 THEN 0::UINTEGER
             ELSE LEAST(4294967295::BIGINT, GREATEST(0::BIGINT, floor(((lon + 180.0) / 360.0) * 4294967296.0)::BIGINT))::UINTEGER
        END AS wx,
        CASE WHEN lat >= {max_lat} THEN 0::UINTEGER
             WHEN lat <= -{max_lat} THEN 4294967295::UINTEGER
             ELSE LEAST(4294967295::BIGINT, GREATEST(0::BIGINT, floor((1.0 - asinh(tan(lat * ({pi} / 180.0))) / {pi}) * 0.5 * 4294967296.0)::BIGINT))::UINTEGER
        END AS wy,
        lon,
        lat,
        ts
    FROM raw_pts
    WHERE lon IS NOT NULL AND lat IS NOT NULL AND ts IS NOT NULL
      AND isfinite(lon) AND isfinite(lat)
      AND NOT (lon = 0.0 AND lat = 0.0)
      AND lon >= -180.0 AND lon <= 180.0
      AND lat >= -{max_lat} AND lat <= {max_lat}
)
'''


def _run_unzip_oracle_pipe(zip_path, oracle_argv, timeout=1800):
    """Pipes `unzip -p <zip_path>` directly into `raw_oracle` without invoking a shell (zero shell injection)
    and redirects unzip stderr to a temp file so diagnostics can never deadlock a 64 KiB pipe."""
    with tempfile.TemporaryFile() as uz_err_f:
        p_uz = subprocess.Popen(
            ["unzip", "-p", str(pathlib.Path(zip_path).resolve())],
            stdout=subprocess.PIPE, stderr=uz_err_f,
        )
        try:
            p_or = subprocess.Popen(oracle_argv, stdin=p_uz.stdout, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except BaseException:
            p_uz.kill()
            p_uz.wait()
            raise
        p_uz.stdout.close()
        try:
            or_out, or_err = p_or.communicate(timeout=timeout)
            uz_rc = p_uz.wait(timeout=60)
        except BaseException:
            p_or.kill()
            p_uz.kill()
            p_or.wait()
            p_uz.wait()
            raise
        uz_err_f.seek(0)
        uz_err = uz_err_f.read()
    if uz_rc != 0 or p_or.returncode != 0:
        raise RuntimeError(
            f"unzip/raw_oracle pipe failed on {zip_path}: unzip_rc={uz_rc} oracle_rc={p_or.returncode} "
            f"uz_err={uz_err.decode('utf-8', errors='replace')[-200:]!r} "
            f"or_err={or_err.decode('utf-8', errors='replace')[-200:]!r}"
        )
    return or_out.decode("utf-8", errors="replace")


def generate_manifest(
    dataset,
    anchors,
    time_min,
    time_max,
    time_step,
    seed=DEFAULT_SEED,
    per_class=100,
    cold_per_class=20,
    raw_valid_count=None,
):
    """Deterministically builds a frozen Step 30 held-out manifest from raw valid (lon, lat, ts) anchors.
    Uses pure SHA-256 counter PRNG; zero look-ahead and zero dependence on gpstiles outputs."""
    if dataset not in DATASET_SPECS:
        raise ValueError(f"unknown dataset: {dataset!r}")
    if not anchors:
        raise ValueError("anchors list must be non-empty")
    if cold_per_class > per_class:
        raise ValueError(f"cold_per_class ({cold_per_class}) > per_class ({per_class})")

    spec = DATASET_SPECS[dataset]
    span = time_max - time_min + 1
    full_end = time_min + ((span + time_step - 1) // time_step) * time_step
    full_win = align_time_window(time_min, time_max, time_step, time_min, full_end)

    n_anch = len(anchors)
    classes = []
    queries = []

    for sname, base_deg in spec["scales_deg"].items():
        for wname, dur_sec in spec["windows_sec"].items():
            cname = f"{sname}_{wname}"
            classes.append(cname)
            for idx in range(per_class):
                ai = sha256_u64(seed, dataset, cname, idx, "anchor") % n_anch
                alon, alat, ats = anchors[ai]
                # Non-tile-aligned random scale [0.75, 1.35], aspect [0.65, 1.55], off-center jitter [-0.40, +0.40]
                sz_mul = 0.75 + 0.60 * sha256_f01(seed, dataset, cname, idx, "sz")
                asp = 0.65 + 0.90 * sha256_f01(seed, dataset, cname, idx, "asp")
                w_deg = base_deg * sz_mul * math.sqrt(asp)
                # Adjust lat span by cos(lat) so box is roughly square in Web Mercator pixels
                cos_lat = max(0.15, math.cos(math.radians(max(-80.0, min(80.0, alat)))))
                h_deg = (base_deg * sz_mul / math.sqrt(asp)) * cos_lat
                jx = (sha256_f01(seed, dataset, cname, idx, "jx") - 0.5) * 0.80 * w_deg
                jy = (sha256_f01(seed, dataset, cname, idx, "jy") - 0.5) * 0.80 * h_deg
                cx = alon + jx
                cy = alat + jy
                west, south, east, north = _clamp_box(cx - 0.5 * w_deg, cy - 0.5 * h_deg, cx + 0.5 * w_deg, cy + 0.5 * h_deg)
                x0, y0, x1, y1 = box_xy_bounds(west, south, east, north)
                tfrac = sha256_f01(seed, dataset, cname, idx, "tfrac")
                win = _align_anchor_window(time_min, time_max, time_step, int(ats), dur_sec, tfrac)
                queries.append({
                    "id": f"{cname}__{idx:03d}",
                    "class": cname,
                    "scale": sname,
                    "window": wname,
                    "cold_sample": idx < cold_per_class,
                    "west": west,
                    "south": south,
                    "east": east,
                    "north": north,
                    "x0": x0,
                    "y0": y0,
                    "x1": x1,
                    "y1": y1,
                    "gpstiles_t0": win["gpstiles_t0"],
                    "gpstiles_t1": win["gpstiles_t1"],
                    "sql_start": win["sql_start"],
                    "sql_end": win["sql_end"],
                    "expected_count": None,
                    "edge_ambig": None,
                })

    # Named control classes (10 full-span boxes + 10 area-uniform exploration boxes)
    scale_items = list(spec["scales_deg"].items())
    for idx in range(10):
        sname, base_deg = scale_items[idx % len(scale_items)]
        ai = sha256_u64(seed, dataset, "ctrl_full", idx, "anchor") % n_anch
        alon, alat, _ = anchors[ai]
        cos_lat = max(0.15, math.cos(math.radians(max(-80.0, min(80.0, alat)))))
        w_deg = base_deg
        h_deg = base_deg * cos_lat
        west, south, east, north = _clamp_box(alon - 0.5 * w_deg, alat - 0.5 * h_deg, alon + 0.5 * w_deg, alat + 0.5 * h_deg)
        x0, y0, x1, y1 = box_xy_bounds(west, south, east, north)
        queries.append({
            "id": f"ctrl_full__{idx:03d}",
            "class": "ctrl_full",
            "scale": sname,
            "window": "full",
            "cold_sample": False,
            "west": west,
            "south": south,
            "east": east,
            "north": north,
            "x0": x0,
            "y0": y0,
            "x1": x1,
            "y1": y1,
            "gpstiles_t0": full_win["gpstiles_t0"],
            "gpstiles_t1": full_win["gpstiles_t1"],
            "sql_start": full_win["sql_start"],
            "sql_end": full_win["sql_end"],
            "expected_count": None,
            "edge_ambig": None,
        })

    eb_w, eb_s, eb_e, eb_n = spec["explore_bounds"]
    win_items = list(spec["windows_sec"].items())
    for idx in range(10):
        wname, dur_sec = win_items[idx % len(win_items)]
        cx = eb_w + (eb_e - eb_w) * sha256_f01(seed, dataset, "ctrl_explore", idx, "x")
        cy = eb_s + (eb_n - eb_s) * sha256_f01(seed, dataset, "ctrl_explore", idx, "y")
        base_deg = spec["scales_deg"]["city"]
        cos_lat = max(0.15, math.cos(math.radians(max(-80.0, min(80.0, cy)))))
        west, south, east, north = _clamp_box(cx - 0.5 * base_deg, cy - 0.5 * base_deg * cos_lat,
                                              cx + 0.5 * base_deg, cy + 0.5 * base_deg * cos_lat)
        x0, y0, x1, y1 = box_xy_bounds(west, south, east, north)
        max_b = max(0, ((full_end - time_min) - dur_sec) // time_step)
        sb = (sha256_u64(seed, dataset, "ctrl_explore", idx, "tb") % (max_b + 1)) if max_b > 0 else 0
        start = time_min + sb * time_step
        win = align_time_window(time_min, time_max, time_step, start, start + dur_sec)
        queries.append({
            "id": f"ctrl_explore__{idx:03d}",
            "class": "ctrl_explore",
            "scale": "city",
            "window": wname,
            "cold_sample": False,
            "west": west,
            "south": south,
            "east": east,
            "north": north,
            "x0": x0,
            "y0": y0,
            "x1": x1,
            "y1": y1,
            "gpstiles_t0": win["gpstiles_t0"],
            "gpstiles_t1": win["gpstiles_t1"],
            "sql_start": win["sql_start"],
            "sql_end": win["sql_end"],
            "expected_count": None,
            "edge_ambig": None,
        })

    # 18 timed pixel-oracle tiles (3 zooms x 2 windows x 3 distinct anchors)
    tile_queries = []
    for z in spec["pixel_zooms"]:
        for wname, dur_sec in spec["windows_sec"].items():
            for ti in range(3):
                ai = sha256_u64(seed, dataset, "tile", z, wname, ti, "anchor") % n_anch
                alon, alat, ats = anchors[ai]
                wx = point_world_x(alon)
                wy = world_y(alat)
                tx = 0 if z == 0 else (wx >> (32 - z))
                ty = 0 if z == 0 else (wy >> (32 - z))
                tfrac = sha256_f01(seed, dataset, "tile", z, wname, ti, "tfrac")
                win = _align_anchor_window(time_min, time_max, time_step, int(ats), dur_sec, tfrac)
                tile_queries.append({
                    "id": f"tile_z{z}_{wname}_{ti:02d}",
                    "class": f"tile_z{z}_{wname}",
                    "z": int(z),
                    "x": int(tx),
                    "y": int(ty),
                    "gpstiles_t0": win["gpstiles_t0"],
                    "gpstiles_t1": win["gpstiles_t1"],
                    "sql_start": win["sql_start"],
                    "sql_end": win["sql_end"],
                    "pixel_oracle": True,
                    "expected_count": None,
                    "pixel_grid_sha256": None,
                })

    manifest = {
        "schema_version": SCHEMA_VERSION_STEP30,
        "dataset": dataset,
        "dataset_label": spec["label"],
        "seed": seed,
        "seed_sha256": hashlib.sha256(seed.encode("utf-8")).hexdigest(),
        "sampling": (
            "sha256_counter_day_stratified_anchor_offgrid_v1"
            if dataset == "ais"
            else "sha256_counter_point_uniform_anchor_offgrid_v1"
        ),
        "time_min": int(time_min),
        "time_max": int(time_max),
        "time_step": int(time_step),
        "raw_valid_count": int(raw_valid_count) if raw_valid_count is not None else spec["expected_valid"],
        "per_class": int(per_class),
        "cold_per_class": int(cold_per_class),
        "classes": classes,
        "control_classes": ["ctrl_full", "ctrl_explore"],
        "edge_nudges": 0,
        "queries": queries,
        "tile_queries": tile_queries,
    }
    manifest["manifest_sha256"] = _compute_manifest_sha256(manifest)
    return manifest


def nudge_ambiguous_boxes(manifest, ambig_by_id, step_deg=0.000003, round_idx=1):
    """Deterministically nudges any box whose ±2 world-unit halo hit real data points."""
    nudged = 0
    for q in manifest["queries"]:
        if ambig_by_id.get(q["id"], 0) > 0:
            delta = step_deg * round_idx
            west, south, east, north = _clamp_box(
                q["west"] - delta, q["south"] - delta, q["east"] + delta, q["north"] + delta
            )
            x0, y0, x1, y1 = box_xy_bounds(west, south, east, north)
            q["west"], q["south"], q["east"], q["north"] = west, south, east, north
            q["x0"], q["y0"], q["x1"], q["y1"] = x0, y0, x1, y1
            nudged += 1
    manifest["edge_nudges"] = int(manifest.get("edge_nudges", 0)) + nudged
    manifest["manifest_sha256"] = _compute_manifest_sha256(manifest)
    return nudged


def validate_manifest(manifest, require_oracle=True):
    """Validates Step 30 manifest structure, control/measured class disjointness, tile_queries bounds,
    time alignment, manifest SHA-256, and (by default) mandatory oracle_sha256 binding."""
    if manifest.get("schema_version") != SCHEMA_VERSION_STEP30:
        raise ValueError(f"bad manifest schema_version: {manifest.get('schema_version')!r}")
    want_sha = _compute_manifest_sha256(manifest)
    if manifest.get("manifest_sha256") != want_sha:
        raise ValueError(f"manifest_sha256 mismatch: stored={manifest.get('manifest_sha256')} actual={want_sha}")
    classes = list(manifest.get("classes") or [])
    ctrl_classes = list(manifest.get("control_classes") or [])
    if not classes:
        raise ValueError("manifest classes cannot be empty")
    if ctrl_classes != ["ctrl_full", "ctrl_explore"]:
        raise ValueError(f"manifest control_classes must be ['ctrl_full', 'ctrl_explore'], got {ctrl_classes!r}")
    if not set(classes).isdisjoint(ctrl_classes):
        raise ValueError(f"control_classes overlaps measured classes: {set(classes) & set(ctrl_classes)}")
    valid_classes = set(classes) | set(ctrl_classes)
    t_min = int(manifest["time_min"])
    t_step = int(manifest["time_step"])
    per_cls = {}
    cold_cls = {}
    seen_ids = set()
    for q in manifest["queries"]:
        qid = q["id"]
        if qid in seen_ids:
            raise ValueError(f"duplicate query id: {qid}")
        seen_ids.add(qid)
        if not (q["west"] < q["east"] and q["south"] < q["north"]):
            raise ValueError(f"invalid box {qid}")
        if not (0 <= q["x0"] <= q["x1"] <= 0xFFFFFFFF and 0 <= q["y0"] <= q["y1"] <= 0xFFFFFFFF):
            raise ValueError(f"invalid world bounds {qid}")
        if (q["sql_start"] - t_min) % t_step != 0 or (q["sql_end"] - t_min) % t_step != 0:
            raise ValueError(f"unaligned window {qid}")
        if q["gpstiles_t0"] != q["sql_start"] or q["gpstiles_t1"] != q["sql_end"] - 1:
            raise ValueError(f"gpstiles vs SQL boundary mismatch {qid}")
        c = q["class"]
        if c not in valid_classes:
            raise ValueError(f"query {qid} has unknown class {c!r}")
        w = q.get("window")
        if c == "ctrl_full" and w != "full":
            raise ValueError(f"ctrl_full query {qid} must have window='full', got {w!r}")
        if c != "ctrl_full" and w == "full":
            raise ValueError(f"non-ctrl_full query {qid} ({c}) cannot have window='full'")
        if c.endswith("_1d") and w != "1d":
            raise ValueError(f"query {qid} ({c}) must have window='1d', got {w!r}")
        if c.endswith("_1h") and w != "1h":
            raise ValueError(f"query {qid} ({c}) must have window='1h', got {w!r}")
        if require_oracle and (not isinstance(q.get("expected_count"), int) or q["expected_count"] < 0):
            raise ValueError(f"query {qid} missing non-negative integer expected_count")
        per_cls[c] = per_cls.get(c, 0) + 1
        if q.get("cold_sample"):
            if c in ctrl_classes:
                raise ValueError(f"control query {qid} cannot be marked cold_sample")
            cold_cls[c] = cold_cls.get(c, 0) + 1
    for c in classes:
        if per_cls.get(c, 0) != manifest["per_class"]:
            raise ValueError(f"class {c} has {per_cls.get(c, 0)} != {manifest['per_class']}")
        if cold_cls.get(c, 0) != manifest["cold_per_class"]:
            raise ValueError(f"class {c} cold count {cold_cls.get(c, 0)} != {manifest['cold_per_class']}")
    seen_tids = set()
    for t in manifest.get("tile_queries") or []:
        tid = t["id"]
        if tid in seen_tids:
            raise ValueError(f"duplicate tile_query id: {tid}")
        seen_tids.add(tid)
        z, tx, ty = int(t["z"]), int(t["x"]), int(t["y"])
        if not (0 <= z <= 24) or not (0 <= tx < (1 << z)) or not (0 <= ty < (1 << z)):
            raise ValueError(f"invalid tile_query coordinates {tid}: z={z} x={tx} y={ty}")
        if (t["sql_start"] - t_min) % t_step != 0 or (t["sql_end"] - t_min) % t_step != 0:
            raise ValueError(f"unaligned tile_query window {tid}")
        if t["gpstiles_t0"] != t["sql_start"] or t["gpstiles_t1"] != t["sql_end"] - 1:
            raise ValueError(f"tile_query gpstiles vs SQL mismatch {tid}")
        if require_oracle:
            if not isinstance(t.get("expected_count"), int) or t["expected_count"] < 0:
                raise ValueError(f"tile_query {tid} missing expected_count")
            gsha = t.get("pixel_grid_sha256")
            if not isinstance(gsha, str) or len(gsha) != 64:
                raise ValueError(f"tile_query {tid} missing 64-hex pixel_grid_sha256")
    if require_oracle or manifest.get("oracle_sha256") is not None:
        got_ora = manifest.get("oracle_sha256")
        if not isinstance(got_ora, str) or len(got_ora) != 64:
            raise ValueError(f"missing/invalid oracle_sha256: {got_ora!r}")
        want_ora = _compute_oracle_sha256(manifest)
        if got_ora != want_ora:
            raise ValueError(f"oracle_sha256 mismatch: stored={got_ora} actual={want_ora}")
    return True


def ensure_raw_oracle_bin():
    out = ROOT / "build" / "raw_oracle"
    src = ROOT / "bench" / "raw_oracle.c"
    if not out.is_file() or out.stat().st_mtime < src.stat().st_mtime:
        out.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Werror",
            "-O2", str(src), "-lm", "-o", str(out),
        ], check=True)
    return str(out)


def _write_boxes_tiles_tsv(manifest, td):
    boxes_p = td / "boxes.tsv"
    tiles_p = td / "tiles.tsv"
    with open(boxes_p, "w", encoding="utf-8") as f:
        for q in manifest["queries"]:
            t0 = -9223372036854775808 if q["window"] == "full" else int(q["sql_start"])
            t1 = 9223372036854775807 if q["window"] == "full" else int(q["sql_end"])
            f.write(f"{q['id']}\t{q['x0']}\t{q['y0']}\t{q['x1']}\t{q['y1']}\t{t0}\t{t1}\n")
    with open(tiles_p, "w", encoding="utf-8") as f:
        for t in manifest["tile_queries"]:
            f.write(f"{t['id']}\t{t['z']}\t{t['x']}\t{t['y']}\t{int(t['sql_start'])}\t{int(t['sql_end'])}\n")
    return boxes_p, tiles_p


def _parse_raw_stats(line):
    out = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = int(v)
    return out


def sample_raw_anchors_tdrive(seed=DEFAULT_SEED, k=4096):
    bin_p = ensure_raw_oracle_bin()
    files = sorted(glob.glob(str(ROOT / "data/raw/tdrive_txt/*.txt")))
    if not files:
        raise FileNotFoundError("data/raw/tdrive_txt/*.txt not found")
    rseed = sha256_u64(seed, "tdrive", "reservoir")
    with tempfile.TemporaryDirectory(prefix="gpstiles-anc-td-") as td:
        ap = pathlib.Path(td) / "anchors.tsv"
        r = subprocess.run(
            [bin_p, "scan", "--mode", "tdrive", "--reservoir", str(k), "--seed", str(rseed), "--out-anchors", str(ap), *files],
            capture_output=True, text=True, check=True,
        )
        st = _parse_raw_stats(r.stdout)
        if st["imported"] != DATASET_SPECS["tdrive"]["expected_valid"]:
            raise RuntimeError(f"T-Drive raw valid mismatch: {st}")
        anchors = []
        for ln in ap.read_text(encoding="utf-8").splitlines():
            p = ln.split("\t")
            anchors.append((float(p[0]), float(p[1]), int(p[4])))
        return anchors, st


def sample_raw_anchors_ais(seed=DEFAULT_SEED, k=8192):
    """Samples deterministic raw anchors across all 151 AIS daily zips in parallel (8 workers)."""
    bin_p = ensure_raw_oracle_bin()
    zips = sorted(glob.glob(str(ROOT / "data/raw/ais/AIS_2023_*.zip")))
    if len(zips) != 151:
        raise FileNotFoundError(f"expected 151 AIS zips, got {len(zips)}")
    per_day = max(64, (k + len(zips) - 1) // len(zips))

    with tempfile.TemporaryDirectory(prefix="gpstiles-anc-ais-") as td:
        td_p = pathlib.Path(td)

        def one(idx_zp):
            idx, zp = idx_zp
            ap = td_p / f"a_{idx:03d}.tsv"
            dseed = sha256_u64(seed, "ais", "reservoir", idx)
            out = _run_unzip_oracle_pipe(
                zp, [bin_p, "scan", "--mode", "ais", "--reservoir", str(per_day), "--seed", str(dseed), "--out-anchors", str(ap)]
            )
            st = _parse_raw_stats(out)
            pts = []
            for ln in ap.read_text(encoding="utf-8").splitlines():
                p = ln.split("\t")
                pts.append((float(p[0]), float(p[1]), int(p[4])))
            return st, pts

        agg = {"rows": 0, "imported": 0, "skipped_zero": 0, "skipped_out_of_range": 0, "skipped_malformed": 0}
        tmin, tmax = None, None
        all_pts = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            for st, pts in ex.map(one, enumerate(zips)):
                for kk in agg:
                    agg[kk] += st[kk]
                tmin = st["time_min"] if tmin is None else min(tmin, st["time_min"])
                tmax = st["time_max"] if tmax is None else max(tmax, st["time_max"])
                all_pts.extend(pts)
        agg["time_min"] = tmin
        agg["time_max"] = tmax
        if agg["imported"] != DATASET_SPECS["ais"]["expected_valid"]:
            raise RuntimeError(f"AIS raw valid mismatch: {agg}")
        return all_pts, agg


def sample_raw_anchors_nyc_duckdb(seed=DEFAULT_SEED, k=8192):
    """Samples deterministic raw valid anchors directly from the 24 NYC Parquet files via DuckDB."""
    venv_py = ROOT / "data/tools/venv/bin/python"
    if not venv_py.is_file():
        raise FileNotFoundError(f"DuckDB venv not found: {venv_py}")
    f09 = sorted(glob.glob(str(ROOT / "data/raw/nyc-taxi/yellow_tripdata_2009-*.parquet")))
    f10 = sorted(glob.glob(str(ROOT / "data/raw/nyc-taxi/yellow_tripdata_2010-*.parquet")))
    if len(f09) != 12 or len(f10) != 12:
        raise FileNotFoundError(f"expected 12+12 NYC Parquet files, got {len(f09)}+{len(f10)}")
    pts_cte = build_nyc_duckdb_points_cte(f09, f10)
    py_script = r"""
import duckdb, json, sys
seed_int = int(sys.argv[1]) & 0x7FFFFFFF
k = int(sys.argv[2])
pts_cte = sys.stdin.read()
db = duckdb.connect()
db.sql("SET threads TO 8; SET preserve_insertion_order = false; SET TimeZone = 'UTC'; SET enable_progress_bar = false;")
st = db.sql(pts_cte + " SELECT count(*), min(ts), max(ts) FROM valid_pts").fetchall()[0]
rows = db.sql(pts_cte + f" SELECT lon, lat, ts FROM valid_pts ORDER BY hash(lon, lat, ts, {seed_int}) LIMIT {k}").fetchall()
print(json.dumps({"imported": int(st[0]), "time_min": int(st[1]), "time_max": int(st[2]), "anchors": [[float(a), float(b), int(c)] for a,b,c in rows]}))
"""
    r = subprocess.run(
        [str(venv_py), "-I", "-B", "-c", py_script, str(sha256_u64(seed, "nyc", "reservoir")), str(k)],
        input=pts_cte, cwd=ROOT, capture_output=True, text=True, check=True, timeout=600,
    )
    data = json.loads(r.stdout)
    if data["imported"] != DATASET_SPECS["nyc"]["expected_valid"]:
        raise RuntimeError(f"NYC DuckDB raw valid mismatch: {data['imported']}")
    return [tuple(a) for a in data["anchors"]], {
        "imported": data["imported"],
        "time_min": data["time_min"],
        "time_max": data["time_max"],
    }


def eval_oracle_tdrive(manifest, pixels_out_path):
    """Evaluates all held-out boxes + ±2 edge ambiguity + 18 timed tile pixel grids from raw T-Drive CSVs."""
    bin_p = ensure_raw_oracle_bin()
    files = sorted(glob.glob(str(ROOT / "data/raw/tdrive_txt/*.txt")))
    with tempfile.TemporaryDirectory(prefix="gpstiles-ora-td-") as td:
        td_p = pathlib.Path(td)
        boxes_p, tiles_p = _write_boxes_tiles_tsv(manifest, td_p)
        counts_p = td_p / "counts.tsv"
        r = subprocess.run(
            [bin_p, "eval", "--mode", "tdrive", "--boxes", str(boxes_p), "--tiles", str(tiles_p),
             "--out-counts", str(counts_p), "--out-pixels", str(pixels_out_path), *files],
            capture_output=True, text=True, check=True,
        )
        st = _parse_raw_stats(r.stdout)
        if st["imported"] != DATASET_SPECS["tdrive"]["expected_valid"]:
            raise RuntimeError(f"T-Drive oracle valid mismatch: {st}")
        counts, ambig = {}, {}
        for ln in counts_p.read_text(encoding="utf-8").splitlines():
            qid, c, a = ln.split("\t")
            counts[qid] = int(c)
            ambig[qid] = int(a)
        expected_ids = {q["id"] for q in manifest["queries"]}
        if set(counts) != expected_ids:
            raise RuntimeError(f"T-Drive oracle missing box IDs: {expected_ids - set(counts)}")
        return st, counts, ambig


def eval_oracle_ais(manifest, pixels_out_path):
    """Evaluates all held-out boxes + ±2 edge ambiguity + 18 timed tile pixel grids across all 151 raw AIS zips."""
    bin_p = ensure_raw_oracle_bin()
    zips = sorted(glob.glob(str(ROOT / "data/raw/ais/AIS_2023_*.zip")))
    if len(zips) != 151:
        raise FileNotFoundError(f"expected 151 AIS zips, got {len(zips)}")
    n_tiles = len(manifest["tile_queries"])
    expected_ids = {q["id"] for q in manifest["queries"]}
    with tempfile.TemporaryDirectory(prefix="gpstiles-ora-ais-") as td:
        td_p = pathlib.Path(td)
        boxes_p, tiles_p = _write_boxes_tiles_tsv(manifest, td_p)

        def one(idx_zp):
            idx, zp = idx_zp
            cp = td_p / f"c_{idx:03d}.tsv"
            pp = td_p / f"p_{idx:03d}.bin"
            out = _run_unzip_oracle_pipe(
                zp, [bin_p, "eval", "--mode", "ais", "--boxes", str(boxes_p), "--tiles", str(tiles_p),
                     "--out-counts", str(cp), "--out-pixels", str(pp)]
            )
            return _parse_raw_stats(out), cp, pp

        agg = {"rows": 0, "imported": 0, "skipped_zero": 0, "skipped_out_of_range": 0, "skipped_malformed": 0}
        counts = {q["id"]: 0 for q in manifest["queries"]}
        ambig = {q["id"]: 0 for q in manifest["queries"]}
        pix_sum = [array.array("Q", [0]) * 65536 for _ in range(n_tiles)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            for st, cp, pp in ex.map(one, enumerate(zips)):
                for kk in agg:
                    agg[kk] += st[kk]
                seen_day = set()
                for ln in cp.read_text(encoding="utf-8").splitlines():
                    qid, c, a = ln.split("\t")
                    seen_day.add(qid)
                    counts[qid] += int(c)
                    ambig[qid] += int(a)
                if seen_day != expected_ids:
                    raise RuntimeError(f"AIS oracle truncated counts file {cp.name}: missing {len(expected_ids - seen_day)} IDs")
                raw = pp.read_bytes()
                assert len(raw) == n_tiles * 65536 * 8
                for ti in range(n_tiles):
                    chunk = array.array("Q")
                    chunk.frombytes(raw[ti * 65536 * 8:(ti + 1) * 65536 * 8])
                    dst = pix_sum[ti]
                    for k_i in range(65536):
                        v = chunk[k_i]
                        if v:
                            dst[k_i] += v
                cp.unlink()
                pp.unlink()
        if agg["imported"] != DATASET_SPECS["ais"]["expected_valid"]:
            raise RuntimeError(f"AIS oracle valid mismatch: {agg}")
        with open(pixels_out_path, "wb") as pf:
            for ti in range(n_tiles):
                pf.write(pix_sum[ti].tobytes())
        return agg, counts, ambig


def eval_oracle_nyc_duckdb(manifest, pixels_out_path):
    """Evaluates all held-out boxes + ±2 edge ambiguity + 18 timed tile pixel grids directly over 24 raw NYC Parquet files via DuckDB."""
    venv_py = ROOT / "data/tools/venv/bin/python"
    if not venv_py.is_file():
        raise FileNotFoundError(f"DuckDB venv not found: {venv_py}")
    f09 = sorted(glob.glob(str(ROOT / "data/raw/nyc-taxi/yellow_tripdata_2009-*.parquet")))
    f10 = sorted(glob.glob(str(ROOT / "data/raw/nyc-taxi/yellow_tripdata_2010-*.parquet")))
    if len(f09) != 12 or len(f10) != 12:
        raise FileNotFoundError(f"expected 12+12 NYC Parquet files, got {len(f09)}+{len(f10)}")
    pts_cte = build_nyc_duckdb_points_cte(f09, f10)
    with tempfile.TemporaryDirectory(prefix="gpstiles-ora-nyc-") as td:
        td_p = pathlib.Path(td)
        man_p = td_p / "man.json"
        out_p = td_p / "out.json"
        cte_p = td_p / "pts_cte.sql"
        man_p.write_text(json.dumps(manifest), encoding="utf-8")
        cte_p.write_text(pts_cte, encoding="utf-8")
        py_script = r"""
import array, duckdb, json, sys

man = json.load(open(sys.argv[1]))
out_json = sys.argv[2]
pix_out = sys.argv[3]
pts_cte = open(sys.argv[4], encoding="utf-8").read()

db = duckdb.connect()
db.sql("SET threads TO 8; SET preserve_insertion_order = false; SET TimeZone = 'UTC'; SET enable_progress_bar = false;")

# 1. Exact total count verification
tot = db.sql(pts_cte + " SELECT count(*) FROM valid_pts").fetchall()[0][0]
if int(tot) != 668475278:
    raise RuntimeError(f"NYC raw count mismatch: {tot}")

# 2. Evaluate all boxes in batched SUM(CASE) passes (100 boxes per scan -> 7 fast vectorized scans, zero join blowup!)
counts = {}
ambig = {}
qs = man["queries"]
batch_sz = 100
for off in range(0, len(qs), batch_sz):
    chunk = qs[off:off + batch_sz]
    exprs = []
    for i, q in enumerate(chunk):
        x0, y0, x1, y1 = int(q["x0"]), int(q["y0"]), int(q["x1"]), int(q["y1"])
        tcond = "" if q["window"] == "full" else f" AND ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}"
        exprs.append(f"SUM(CASE WHEN wx >= {x0} AND wx <= {x1} AND wy >= {y0} AND wy <= {y1}{tcond} THEN 1 ELSE 0 END)::BIGINT AS c{i}")
        hx0 = max(0, x0 - 2)
        hx1 = min(4294967295, x1 + 2)
        hy0 = max(0, y0 - 2)
        hy1 = min(4294967295, y1 + 2)
        exprs.append(
            f"SUM(CASE WHEN wx >= {hx0} AND wx <= {hx1} AND wy >= {hy0} AND wy <= {hy1}{tcond} "
            f"AND (abs(wx::BIGINT - {x0}) <= 2 OR abs(wx::BIGINT - {x1}) <= 2 OR abs(wy::BIGINT - {y0}) <= 2 OR abs(wy::BIGINT - {y1}) <= 2) "
            f"THEN 1 ELSE 0 END)::BIGINT AS a{i}"
        )
    row = db.sql(pts_cte + " SELECT " + ", ".join(exprs) + " FROM valid_pts").fetchall()[0]
    for i, q in enumerate(chunk):
        counts[q["id"]] = int(row[2 * i] or 0)
        ambig[q["id"]] = int(row[2 * i + 1] or 0)

# 3. Evaluate all 18 timed tile pixel grids (GROUP BY px, py directly from raw Parquet)
tqs = man["tile_queries"]
with open(pix_out, "wb") as pf:
    for t in tqs:
        z, tx, ty = int(t["z"]), int(t["x"]), int(t["y"])
        s, e = int(t["sql_start"]), int(t["sql_end"])
        shift = 32 - z
        pshift = 32 - z - 8
        lo_x = tx << shift
        hi_x = lo_x + (1 << shift) - 1
        lo_y = ty << shift
        hi_y = lo_y + (1 << shift) - 1
        rows = db.sql(pts_cte + f'''
            SELECT ((wx >> {pshift}) & 255)::INTEGER AS px,
                   ((wy >> {pshift}) & 255)::INTEGER AS py,
                   count(*)::BIGINT AS cnt
            FROM valid_pts
            WHERE wx >= {lo_x} AND wx <= {hi_x} AND wy >= {lo_y} AND wy <= {hi_y}
              AND ts >= {s} AND ts < {e}
            GROUP BY 1, 2
        ''').fetchall()
        grid = array.array("Q", [0]) * 65536
        for px, py, cnt in rows:
            grid[int(py) * 256 + int(px)] = int(cnt)
        pf.write(grid.tobytes())

json.dump({"imported": int(tot), "counts": counts, "ambig": ambig}, open(out_json, "w"))
"""
        subprocess.run([str(venv_py), "-I", "-B", "-c", py_script, str(man_p), str(out_p), str(pixels_out_path), str(cte_p)],
                       cwd=ROOT, check=True, timeout=1800)
        res = json.loads(out_p.read_text(encoding="utf-8"))
        return {"imported": res["imported"]}, res["counts"], res["ambig"]


def apply_oracle_results(manifest, counts, ambig, pixels_path):
    """Attaches independent oracle counts, edge-ambiguity zeros, and pixel grid digests to manifest."""
    for q in manifest["queries"]:
        qid = q["id"]
        q["expected_count"] = int(counts[qid])
        q["edge_ambig"] = int(ambig[qid])
    raw_pix = pathlib.Path(pixels_path).read_bytes()
    n_tiles = len(manifest["tile_queries"])
    assert len(raw_pix) == n_tiles * 65536 * 8, (len(raw_pix), n_tiles)
    for ti, t in enumerate(manifest["tile_queries"]):
        chunk = raw_pix[ti * 65536 * 8:(ti + 1) * 65536 * 8]
        arr = array.array("Q")
        arr.frombytes(chunk)
        t["expected_count"] = int(sum(arr))
        t["pixel_grid_sha256"] = hashlib.sha256(chunk).hexdigest()
    # Record per-class true-count distributions & non-zero rates
    dist = {}
    for cname in [*manifest["classes"], *manifest["control_classes"]]:
        vals = sorted(q["expected_count"] for q in manifest["queries"] if q["class"] == cname)
        if not vals:
            continue
        nz = sum(1 for v in vals if v > 0)
        n = len(vals)
        dist[cname] = {
            "n": n,
            "nonzero": nz,
            "nonzero_pct": round(100.0 * nz / n, 1),
            "min": vals[0],
            "p50": vals[n // 2],
            "p95": vals[min(n - 1, math.ceil(0.95 * n) - 1)],
            "max": vals[-1],
        }
    manifest["count_distributions"] = dist
    manifest["total_edge_ambig"] = sum(int(q["edge_ambig"]) for q in manifest["queries"])
    manifest["manifest_sha256"] = _compute_manifest_sha256(manifest)
    manifest["oracle_sha256"] = _compute_oracle_sha256(manifest)
    return manifest


def build_and_verify_manifest(
    dataset,
    out_json,
    out_pixels,
    seed=DEFAULT_SEED,
    per_class=100,
    cold_per_class=20,
    max_nudge_rounds=3,
    allow_residual_ambig=False,
    time_step=None,
):
    """End-to-end: sample raw anchors -> generate frozen manifest -> run independent raw oracle ->
    nudge any ±2-unit edge-ambiguous boxes -> fail unless 0 ambiguity (or allow_residual_ambig=True) ->
    atomically write JSON + pixels.
    time_step: windows begin and end so many seconds apart (step 49 asks with 1), else at the borders of the dataset's own time steps."""
    if dataset == "tdrive":
        raw_inputs = sorted(glob.glob(str(ROOT / "data/raw/tdrive_txt/*.txt")))
        check_paths_no_alias(
            [("--out", out_json), ("--pixels-out", out_pixels)],
            [("raw", p) for p in raw_inputs],
        )
        anchors, st = sample_raw_anchors_tdrive(seed=seed)
        eval_fn = eval_oracle_tdrive
    elif dataset == "ais":
        raw_inputs = sorted(glob.glob(str(ROOT / "data/raw/ais/AIS_2023_*.zip")))
        check_paths_no_alias(
            [("--out", out_json), ("--pixels-out", out_pixels)],
            [("raw", p) for p in raw_inputs],
        )
        anchors, st = sample_raw_anchors_ais(seed=seed)
        eval_fn = eval_oracle_ais
    elif dataset == "nyc":
        raw_inputs = sorted(glob.glob(str(ROOT / "data/raw/nyc-taxi/*.parquet")))
        check_paths_no_alias(
            [("--out", out_json), ("--pixels-out", out_pixels)],
            [("raw", p) for p in raw_inputs],
        )
        anchors, st = sample_raw_anchors_nyc_duckdb(seed=seed)
        eval_fn = eval_oracle_nyc_duckdb
    else:
        raise ValueError(f"unknown dataset: {dataset!r}")

    spec = DATASET_SPECS[dataset]
    manifest = generate_manifest(
        dataset, anchors, st["time_min"], st["time_max"], time_step or spec["time_step"],
        seed=seed, per_class=per_class, cold_per_class=cold_per_class,
        raw_valid_count=st["imported"],
    )
    out_pix = pathlib.Path(out_pixels).resolve()
    out_pix.parent.mkdir(parents=True, exist_ok=True)
    fd_p, tmp_pix_name = tempfile.mkstemp(prefix=f".{out_pix.name}.", suffix=".tmp", dir=str(out_pix.parent))
    os.close(fd_p)
    tmp_pix = pathlib.Path(tmp_pix_name)
    try:
        for r_i in range(max_nudge_rounds + 1):
            _, counts, ambig = eval_fn(manifest, tmp_pix)
            tot_amb = sum(ambig.values())
            if tot_amb == 0:
                apply_oracle_results(manifest, counts, ambig, tmp_pix)
                break
            if r_i == max_nudge_rounds:
                if not allow_residual_ambig:
                    raise RuntimeError(
                        f"{dataset}: {tot_amb} points remain within ±2 world units of box edges after "
                        f"{max_nudge_rounds} nudge rounds (pass --allow-residual-ambig to accept)"
                    )
                apply_oracle_results(manifest, counts, ambig, tmp_pix)
                break
            nudge_ambiguous_boxes(manifest, ambig, round_idx=r_i + 1)

        validate_manifest(manifest, require_oracle=True)
        os.chmod(tmp_pix, 0o644)
        os.replace(tmp_pix, out_pix)
        atomic_write_text(out_json, json.dumps(manifest, indent=2) + "\n")
        return manifest
    finally:
        if tmp_pix.exists():
            tmp_pix.unlink()


def parse_args(argv=None):
    import argparse
    ap = argparse.ArgumentParser(description="Step 30 frozen held-out query generator & raw-data oracle")
    ap.add_argument("--dataset", choices=["tdrive", "nyc", "ais"], required=True)
    ap.add_argument("--seed", default=DEFAULT_SEED)
    ap.add_argument("--per-class", type=int, default=100)
    ap.add_argument("--cold-per-class", type=int, default=20)
    ap.add_argument("--max-nudge-rounds", type=int, default=3)
    ap.add_argument("--allow-residual-ambig", action="store_true",
                    help="Accept residual ±2-unit edge halo hits after max-nudge-rounds (e.g. dense urban grids)")
    ap.add_argument("--time-step", type=int, default=None,
                    help="Windows begin and end at multiples of so many seconds after the first point, 1: at any second (default: the dataset's time step)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--pixels-out", required=True)
    return ap.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    m = build_and_verify_manifest(
        args.dataset, args.out, args.pixels_out,
        seed=args.seed, per_class=args.per_class, cold_per_class=args.cold_per_class,
        max_nudge_rounds=args.max_nudge_rounds, allow_residual_ambig=args.allow_residual_ambig, time_step=args.time_step,
    )
    print(json.dumps({
        "dataset": m["dataset"],
        "manifest_sha256": m["manifest_sha256"],
        "oracle_sha256": m["oracle_sha256"],
        "queries": len(m["queries"]),
        "tile_queries": len(m["tile_queries"]),
        "edge_nudges": m["edge_nudges"],
        "total_edge_ambig": m["total_edge_ambig"],
        "count_distributions": m["count_distributions"],
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

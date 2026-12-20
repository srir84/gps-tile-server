"""config.py: pinned image digests, cgroup v2 and /proc parsers, OOM event detection,
quadtree Morton range decomposition, bucket-aligned time windows, path alias guards,
percentile/CI math, parity gates, and strict JSON schema validation for bench/."""
import hashlib
import heapq
import math
import os
import pathlib
import random
import re
import tempfile

SCHEMA_VERSION = 1
SCHEMA_VERSION_STEP30 = 2

DEBIAN_BASE_IMAGE = "debian@sha256:e67eeead736ff7bbe258ef088bff683635c561b1fcfefad0806c1df4ab49ce0e"
CLICKHOUSE_IMAGE = (
    "clickhouse/clickhouse-server@sha256:666c801aabe54c2a19be800cd569cc30f5d879fc367e11c2be16e684dbe440a9"
)
POSTGRES_BASE_IMAGE = "postgres@sha256:ce81150802644ddfac1db4da9e63be6f2a3818aa6ee98a7a28838aeea65dc37a"

DATAMAPS_COMMIT = "76e620adabbedabd6866b23b30c145b53bae751e"
V1_COMMIT = "2a15d228bddf0bd513bf3f0fbd8510080549ef55"
STEP21_COMMIT = "38beeb2e8882d28111de03c3e8495135cbac1a86"
V100_COMMIT = "28b5fc056b1c7a2d3c58fdb82ac88a5d25f654ae"
V100_TAG = "v1.0.0"
POSTGIS_PKG_VER = "3.7.0+dfsg-3.pgdg13+1"

LOCAL_GPSTILES_V2_IMAGE = "gpstiles-bench-v2:local"
LOCAL_GPSTILES_V1_IMAGE = f"gpstiles-bench-v1:{V1_COMMIT[:12]}"
LOCAL_GPSTILES_S21_IMAGE = f"gpstiles-bench-s21:{STEP21_COMMIT[:12]}"
LOCAL_GPSTILES_V100_IMAGE = f"gpstiles-bench-v100:{V100_COMMIT[:12]}"
LOCAL_DATAMAPS_IMAGE = f"gpstiles-bench-datamaps:{DATAMAPS_COMMIT[:12]}"
LOCAL_POSTGIS_IMAGE = "gpstiles-bench-postgis:pg16.16-p3.7.0"

VALID_STATUSES = {
    "ok",
    "oom_killed",
    "memory_limit",
    "ingest_timeout",
    "query_timeout",
    "disk_limit",
    "censored",
    "unsupported_query",
    "error",
}
VALID_SUITES = {"out_of_ram", "out_of_ram_http", "time_compare", "http", "smoke", "held_out", "build_4g"}
VALID_ENGINES = {
    "gpstiles_v2",
    "gpstiles_v100",
    "gpstiles_v1",
    "gpstiles_s21",
    "datamaps",
    "clickhouse_morton",
    "clickhouse_time",
    "postgis",
}

MAX_LAT = 85.05112877980659
_DIGEST_RE = re.compile(r"^[a-z0-9._/-]+@sha256:[0-9a-f]{64}$")
_LOCAL_RE = re.compile(r"^gpstiles-bench-[a-z0-9-]+:[a-z0-9._-]+$")
_CAP_RE = re.compile(r"^([1-9][0-9]*)([mMgG])$")


def parse_mem_cap(spec):
    """Parses a memory cap string like '2g', '4g', or '256m' into exact bytes."""
    if not isinstance(spec, str):
        raise ValueError(f"memory cap must be a string, got {spec!r}")
    m = _CAP_RE.match(spec.strip())
    if not m:
        raise ValueError(f"invalid memory cap {spec!r}; expected e.g. '256m', '2g', '4g'")
    qty = int(m.group(1))
    unit = m.group(2).lower()
    scale = 1024 * 1024 if unit == "m" else 1024 * 1024 * 1024
    return qty * scale


def format_mem_cap(cap_bytes):
    """Formats exact byte count back to canonical Docker --memory flag ('2g', '256m', etc.)."""
    if not isinstance(cap_bytes, int) or cap_bytes <= 0:
        raise ValueError(f"cap_bytes must be positive int, got {cap_bytes!r}")
    gib = 1024 * 1024 * 1024
    mib = 1024 * 1024
    if cap_bytes % gib == 0:
        return f"{cap_bytes // gib}g"
    if cap_bytes % mib == 0:
        return f"{cap_bytes // mib}m"
    return str(cap_bytes)


def validate_pinned_image(ref, allow_local=False):
    """Ensures an image reference is digest-pinned (never ':latest' or floating tag)."""
    if not isinstance(ref, str) or not ref.strip():
        raise ValueError("image reference cannot be empty")
    ref = ref.strip()
    if ":latest" in ref:
        raise ValueError(f"unpinned ':latest' image rejected: {ref!r}")
    if _DIGEST_RE.match(ref):
        return ref
    if allow_local and _LOCAL_RE.match(ref):
        return ref
    raise ValueError(f"image must be pinned with @sha256:<64-hex> (got {ref!r})")


def docker_cap_flags(cap_spec, cpus=4, network=None, harden=False, pids_limit=256):
    """Builds strict cgroup v2 flags with --memory == --memory-swap (swap disabled)."""
    cap_bytes = parse_mem_cap(cap_spec)
    cap_flag = format_mem_cap(cap_bytes)
    if not isinstance(cpus, (int, float)) or not math.isfinite(cpus) or cpus <= 0:
        raise ValueError(f"invalid cpus value: {cpus!r}")
    flags = [
        f"--memory={cap_flag}",
        f"--memory-swap={cap_flag}",
        f"--cpus={cpus:g}",
    ]
    if network:
        flags.extend(["--network", network])
    if harden:
        if not isinstance(pids_limit, int) or pids_limit < 16:
            raise ValueError(f"invalid pids_limit: {pids_limit!r}")
        flags.extend([
            "--cap-drop", "ALL",
            "--security-opt", "no-new-privileges",
            f"--pids-limit={pids_limit}",
        ])
    return flags


def loopback_port_flag(container_port):
    """Binds a container port exclusively to an ephemeral host 127.0.0.1 port."""
    if not isinstance(container_port, int) or not (1 <= container_port <= 65535):
        raise ValueError(f"invalid container port: {container_port!r}")
    return f"127.0.0.1:0:{container_port}"


def parse_memory_events(text):
    """Parses Linux cgroup v2 /sys/fs/cgroup/memory.events into integer event counters."""
    out = {"low": 0, "high": 0, "max": 0, "oom": 0, "oom_kill": 0, "oom_group_kill": 0}
    for line in (text or "").splitlines():
        parts = line.strip().split()
        if len(parts) == 2 and parts[0] in out:
            out[parts[0]] = int(parts[1])
    return out


def detect_oom_kill(events_before, events_after, returncode=0, docker_oom_killed=False):
    """Detects an OOM kill inside a container using cgroup v2 memory.events or Docker State.OOMKilled
    (never misclassifying an unrelated external SIGKILL/rc 137 as OOM when oom_kill delta is 0)."""
    _ = returncode
    if docker_oom_killed:
        return True
    b_kill = int((events_before or {}).get("oom_kill", 0))
    a_kill = int((events_after or {}).get("oom_kill", 0))
    b_grp = int((events_before or {}).get("oom_group_kill", 0))
    a_grp = int((events_after or {}).get("oom_group_kill", 0))
    return (a_kill > b_kill) or (a_grp > b_grp)


def parse_cgroup_v2(memory_max_txt, swap_max_txt, peak_txt, io_stat_txt="", memory_events_txt="", strict_cap=True):
    """Parses Linux cgroup v2 memory.max, memory.swap.max, memory.peak, io.stat, and memory.events."""
    m_raw = memory_max_txt.strip()
    s_raw = swap_max_txt.strip()
    p_raw = peak_txt.strip()
    if m_raw == "max":
        if strict_cap:
            raise ValueError("cgroup memory.max is 'max' (uncapped container)")
        mem_max = None
    else:
        mem_max = int(m_raw)
        if mem_max <= 0:
            raise ValueError(f"invalid cgroup memory.max: {m_raw!r}")
    if s_raw == "max":
        if strict_cap:
            raise ValueError("cgroup memory.swap.max is 'max' (swap enabled)")
        swap_max = None
    else:
        swap_max = int(s_raw)
        if strict_cap and swap_max != 0:
            raise ValueError(f"cgroup memory.swap.max must be 0, got {swap_max}")
    mem_peak = int(p_raw) if p_raw and p_raw != "max" else 0
    if mem_peak < 0:
        raise ValueError(f"negative cgroup memory.peak: {mem_peak}")

    io_rbytes = 0
    io_wbytes = 0
    for line in io_stat_txt.splitlines():
        for token in line.split():
            if token.startswith("rbytes="):
                io_rbytes += int(token.split("=", 1)[1])
            elif token.startswith("wbytes="):
                io_wbytes += int(token.split("=", 1)[1])
    ev = parse_memory_events(memory_events_txt)
    return {
        "memory_max_bytes": mem_max,
        "swap_max_bytes": swap_max,
        "memory_peak_bytes": mem_peak,
        "io_rbytes": io_rbytes,
        "io_wbytes": io_wbytes,
        "oom_kill_count": ev["oom_kill"],
        "oom_events": ev,
    }


def parse_proc_status(text):
    """Parses Linux /proc/<pid>/status VmHWM, VmRSS, RssAnon, and RssFile normalized to bytes."""
    want = {
        "VmHWM": "vm_hwm_bytes",
        "VmRSS": "vm_rss_bytes",
        "RssAnon": "rss_anon_bytes",
        "RssFile": "rss_file_bytes",
    }
    out = {v: 0 for v in want.values()}
    for line in text.splitlines():
        if ":" not in line:
            continue
        k, rest = line.split(":", 1)
        k = k.strip()
        if k not in want:
            continue
        parts = rest.strip().split()
        if not parts:
            continue
        val = int(parts[0])
        unit = parts[1].lower() if len(parts) > 1 else "b"
        if unit == "kb":
            val *= 1024
        elif unit == "mb":
            val *= 1024 * 1024
        elif unit != "b":
            raise ValueError(f"unexpected unit {unit!r} in /proc/status line {line!r}")
        out[want[k]] = val
    return out


def parse_proc_status_multi(status_texts):
    """Sums /proc/<pid>/status metrics across multiple live engine processes (e.g. Postgres pool)."""
    agg = {"vm_hwm_bytes": 0, "vm_rss_bytes": 0, "rss_anon_bytes": 0, "rss_file_bytes": 0, "proc_count": 0}
    for txt in status_texts:
        if not txt or not txt.strip():
            continue
        ps = parse_proc_status(txt)
        for k in ("vm_hwm_bytes", "vm_rss_bytes", "rss_anon_bytes", "rss_file_bytes"):
            agg[k] += ps[k]
        agg["proc_count"] += 1
    if agg["proc_count"] == 0:
        raise ValueError("no live engine process /proc/*/status snapshots captured")
    return agg


def check_out_of_ram_gate(
    file_bytes,
    cap_bytes,
    swap_bytes,
    cold_resident_pct=0.0,
    allow_fits_ram=False,
    total_pages=None,
    resident_pages=None,
    max_resident_pct=0.0,
):
    """Validates hard cgroup cap, swap=0, file-exceeds-RAM requirement, and exact cold residency."""
    if cap_bytes is None or cap_bytes <= 0:
        raise ValueError(f"invalid cap_bytes: {cap_bytes!r}")
    if swap_bytes != 0:
        raise ValueError(f"swap must be 0, got {swap_bytes}")
    if not allow_fits_ram and file_bytes <= cap_bytes:
        raise ValueError(
            f"out-of-RAM run requires file_bytes ({file_bytes}) > cap_bytes ({cap_bytes})"
        )
    if total_pages is not None and int(total_pages) <= 0:
        raise ValueError(f"cold eviction checked zero pages (total_pages={total_pages!r})")
    if resident_pages is not None:
        if int(resident_pages) < 0:
            raise ValueError(f"negative resident_pages: {resident_pages!r}")
        if max_resident_pct == 0.0 and int(resident_pages) != 0:
            raise ValueError(
                f"cold cache check failed: {resident_pages} pages still resident (require 0)"
            )
    if cold_resident_pct is not None:
        if not math.isfinite(cold_resident_pct) or cold_resident_pct < 0.0:
            raise ValueError(f"invalid cold_resident_pct: {cold_resident_pct!r}")
        if cold_resident_pct > max_resident_pct:
            raise ValueError(
                f"cold cache check failed: {cold_resident_pct:.4f}% pages still resident (> {max_resident_pct:.4f}%)"
            )


def nearest_rank_percentiles(samples, bootstrap_iters=200, seed=23):
    """Computes nearest-rank p50/p95/p99, min/max/mean, and deterministic 95% bootstrap CI on p99."""
    if not samples:
        raise ValueError("cannot compute percentiles of empty sample list")
    clean = []
    for x in samples:
        v = float(x)
        if not math.isfinite(v) or v < 0.0:
            raise ValueError(f"invalid latency sample: {x!r}")
        clean.append(v)
    clean.sort()
    n = len(clean)

    def pct(arr, q):
        idx = max(0, min(len(arr) - 1, math.ceil(q * len(arr)) - 1))
        return arr[idx]

    p50 = pct(clean, 0.50)
    p95 = pct(clean, 0.95)
    p99 = pct(clean, 0.99)
    if not (p50 <= p95 <= p99):
        raise ValueError(f"inverted percentiles: {p50}, {p95}, {p99}")

    rng = random.Random(seed)
    boots = []
    for _ in range(max(1, bootstrap_iters)):
        draw = sorted(clean[rng.randrange(n)] for _ in range(n))
        boots.append(pct(draw, 0.99))
    boots.sort()
    ci_lo = pct(boots, 0.025)
    ci_hi = pct(boots, 0.975)
    return {
        "n": n,
        "min": round(clean[0], 4),
        "p50": round(p50, 4),
        "p95": round(p95, 4),
        "p99": round(p99, 4),
        "max": round(clean[-1], 4),
        "mean": round(sum(clean) / n, 4),
        "p99_ci": [round(ci_lo, 4), round(ci_hi, 4)],
    }


def align_time_window(time_min, time_max, time_step, start_sec, end_sec):
    """Aligns a [start_sec, end_sec) window to gpstiles's bucket boundaries so gpstiles's
    quantized closed interval [t0, t1] selects the EXACT same points as SQL `ts >= start AND ts < end`."""
    if time_step <= 0:
        raise ValueError(f"time_step must be positive, got {time_step}")
    if start_sec >= end_sec:
        raise ValueError(f"empty or reversed time window: [{start_sec}, {end_sec})")
    if (start_sec - time_min) % time_step != 0:
        raise ValueError(
            f"start_sec {start_sec} is not aligned to time_min={time_min} + k*time_step({time_step})"
        )
    if (end_sec - time_min) % time_step != 0:
        raise ValueError(
            f"end_sec {end_sec} is not aligned to time_min={time_min} + k*time_step({time_step})"
        )
    if start_sec < time_min:
        raise ValueError(f"start_sec {start_sec} precedes time_min {time_min}")
    return {
        "gpstiles_t0": start_sec,
        "gpstiles_t1": end_sec - 1,
        "sql_start": start_sec,
        "sql_end": end_sec,
        "time_step": time_step,
        "covers_end": end_sec > time_max,
    }


def build_aligned_time_windows(t_min, t_max, t_step):
    """Builds standard Full-span / 1-Day / 1-Hour aligned windows. If a dataset's time_step
    is coarser than a requested window OR the dataset span is shorter than the window, marks
    that window supported=False instead of raising or mislabeling a shorter slice."""
    if t_step <= 0 or t_max < t_min:
        raise ValueError(f"invalid time metadata: min={t_min} max={t_max} step={t_step}")
    span = t_max - t_min + 1
    full_end = t_min + ((span + t_step - 1) // t_step) * t_step
    full_dur = full_end - t_min
    mid = t_min + ((span // 2) // t_step) * t_step
    out = [("Full span", True, align_time_window(t_min, t_max, t_step, t_min, full_end))]
    for label, target_sec in (("1 Day", 86400), ("1 Hour", 3600)):
        dur = (target_sec // t_step) * t_step
        if dur <= 0:
            out.append((label, False, {"reason": f"window {target_sec}s < time_step {t_step}s"}))
            continue
        if full_dur < dur:
            out.append((label, False, {"reason": f"dataset span {full_dur}s < {label} ({dur}s)"}))
            continue
        start = mid
        if start + dur > full_end:
            start = full_end - dur
        end = start + dur
        out.append((label, True, align_time_window(t_min, t_max, t_step, start, end)))
    return out


def world_x(lon):
    """Web Mercator 32-bit box-edge world x (east edge +180.0 -> 2^32 - 1, DESIGN §9.2)."""
    if lon >= 180.0:
        return 0xFFFFFFFF
    if lon <= -180.0:
        return 0
    v = int(((lon + 180.0) / 360.0) * 4294967296.0)
    return max(0, min(0xFFFFFFFF, v))


def point_world_x(lon):
    """Web Mercator 32-bit point world x (+180.0 wraps to 0; lon < 180 rounding to 2^32 clamps to UINT32_MAX, matching src/geo.c)."""
    if lon == 180.0 or lon <= -180.0:
        return 0
    v = int(math.floor(((lon + 180.0) / 360.0) * 4294967296.0))
    if v < 0:
        return 0
    if v > 0xFFFFFFFF:
        return 0xFFFFFFFF
    return v


def world_y(lat):
    """Web Mercator 32-bit world y using asinh(tan(rad)) matching src/geo.c."""
    if lat >= MAX_LAT:
        return 0
    if lat <= -MAX_LAT:
        return 0xFFFFFFFF
    rad = lat * (math.pi / 180.0)
    merc = (1.0 - math.asinh(math.tan(rad)) / math.pi) * 0.5
    v = int(merc * 4294967296.0)
    return max(0, min(0xFFFFFFFF, v))


def morton_encode(x, y):
    """Interleaves 32-bit x (even bits) and 32-bit y (odd bits) into a 64-bit Z-order code."""
    if not (0 <= x <= 0xFFFFFFFF and 0 <= y <= 0xFFFFFFFF):
        raise ValueError(f"x, y out of uint32 range: ({x}, {y})")
    code = 0
    for b in range(32):
        code |= ((x >> b) & 1) << (2 * b)
        code |= ((y >> b) & 1) << (2 * b + 1)
    return code


def morton_decode(code):
    """Inverse of morton_encode: returns (x, y) as 32-bit unsigned ints."""
    x = 0
    y = 0
    for b in range(32):
        x |= ((code >> (2 * b)) & 1) << b
        y |= ((code >> (2 * b + 1)) & 1) << b
    return x, y


def tile_morton_range(z, x, y):
    """Returns inclusive-exclusive [lo, hi) 64-bit Morton code range for tile z/x/y."""
    if not (0 <= z <= 24):
        raise ValueError(f"zoom out of range: {z}")
    side = 1 << z
    if not (0 <= x < side and 0 <= y < side):
        raise ValueError(f"tile ({x}, {y}) out of range for zoom {z}")
    shift = 32 - z
    lo = morton_encode(x << shift, y << shift)
    span = 1 << (64 - 2 * z)
    return lo, lo + span


def box_xy_bounds(west, south, east, north):
    """Returns inclusive integer [x0, y0, x1, y1] world coordinates for a lon/lat box."""
    if west > east or south > north:
        raise ValueError(f"inverted box: {(west, south, east, north)}")
    x0 = world_x(west)
    x1 = world_x(east)
    y0 = world_y(north)
    y1 = world_y(south)
    return x0, y0, x1, y1


def box_morton_ranges(x0, y0, x1, y1, max_ranges=32):
    """Decomposes an inclusive 32-bit box [x0, x1] x [y0, y1] into <= max_ranges sorted,
    merged, inclusive [lo, hi] 64-bit Morton intervals that form a provable superset of the box.
    Used so ClickHouse ORDER BY morton prunes granules across quadrant boundaries."""
    if not (0 <= x0 <= x1 <= 0xFFFFFFFF and 0 <= y0 <= y1 <= 0xFFFFFFFF):
        raise ValueError(f"invalid box bounds: {(x0, y0, x1, y1)}")
    if max_ranges < 1:
        raise ValueError(f"max_ranges must be >= 1, got {max_ranges}")

    def node_info(z, nx, ny):
        s = 32 - z
        ax0 = nx << s
        ax1 = ax0 + (1 << s) - 1
        ay0 = ny << s
        ay1 = ay0 + (1 << s) - 1
        ox0 = max(ax0, x0)
        ox1 = min(ax1, x1)
        oy0 = max(ay0, y0)
        oy1 = min(ay1, y1)
        if ox0 > ox1 or oy0 > oy1:
            return None
        node_area = (1 << s) * (1 << s)
        ov_area = (ox1 - ox0 + 1) * (oy1 - oy0 + 1)
        waste = node_area - ov_area
        return (waste, z, nx, ny)

    root = node_info(0, 0, 0)
    exact = []
    # Max-heap by waste using negative waste
    partial = []
    if root[0] == 0:
        exact.append((0, 0, 0))
    else:
        heapq.heappush(partial, (-root[0], root[1], root[2], root[3]))

    while partial:
        neg_w, z, nx, ny = partial[0]
        if z >= 32:
            break
        children = []
        for dx in (0, 1):
            for dy in (0, 1):
                ci = node_info(z + 1, (nx << 1) | dx, (ny << 1) | dy)
                if ci is not None:
                    children.append(ci)
        # Replacing 1 partial node with len(children) nodes increases total count by len(children) - 1
        if len(exact) + len(partial) - 1 + len(children) > max_ranges:
            break
        heapq.heappop(partial)
        for cw, cz, cnx, cny in children:
            if cw == 0:
                exact.append((cz, cnx, cny))
            else:
                heapq.heappush(partial, (-cw, cz, cnx, cny))

    intervals = []
    for z, nx, ny in exact:
        s = 32 - z
        lo = morton_encode(nx << s, ny << s)
        hi = lo + (1 << (2 * s)) - 1
        intervals.append((lo, hi))
    for _, z, nx, ny in partial:
        s = 32 - z
        lo = morton_encode(nx << s, ny << s)
        hi = lo + (1 << (2 * s)) - 1
        intervals.append((lo, hi))

    intervals.sort()
    merged = []
    for lo, hi in intervals:
        if merged and lo <= merged[-1][1] + 1:
            if hi > merged[-1][1]:
                merged[-1] = (merged[-1][0], hi)
        else:
            merged.append((lo, hi))
    return merged


def build_tile_manifest(seed, tiles):
    """Produces a deterministic JSON-serializable tile manifest with SHA-256 fingerprint."""
    norm = []
    for t in tiles:
        z, x, y = int(t[0]), int(t[1]), int(t[2])
        tile_morton_range(z, x, y)
        norm.append([z, x, y])
    payload = f"seed={int(seed)}\n" + "\n".join(f"{z}/{x}/{y}" for z, x, y in norm) + "\n"
    digest = hashlib.sha256(payload.encode("utf-8")).hexdigest()
    return {"seed": int(seed), "tiles": norm, "sha256": digest}


def _dir_is_case_insensitive(dir_path):
    """Probes whether the filesystem hosting dir_path is case-insensitive (e.g. default macOS APFS)."""
    d = pathlib.Path(dir_path)
    while not d.exists() and d != d.parent:
        d = d.parent
    if not d.is_dir():
        return False
    # Check an existing entry with alphabetic characters, or briefly probe with a temp file.
    for ent in d.iterdir():
        swapped = ent.name.swapcase()
        if swapped != ent.name:
            other = d / swapped
            try:
                return other.exists() and os.path.samefile(ent, other)
            except OSError:
                return False
    try:
        fd, tmp = tempfile.mkstemp(prefix=".gpstilesCaseProbe", dir=str(d))
        os.close(fd)
        try:
            sw = os.path.join(os.path.dirname(tmp), os.path.basename(tmp).swapcase())
            return os.path.exists(sw) and os.path.samefile(tmp, sw)
        finally:
            os.unlink(tmp)
    except OSError:
        return False


def _canonical_path_key(path):
    rp = os.path.realpath(path)
    norm = os.path.normcase(rp)
    if _dir_is_case_insensitive(os.path.dirname(rp)):
        return norm.lower()
    return norm


def check_paths_no_alias(output_paths, input_paths):
    """Rejects output paths that alias any input dataset or each other (direct, symlink, or
    case-insensitive filesystem collision even when destination files do not yet exist)."""
    outs = [(lbl, pathlib.Path(p)) for lbl, p in output_paths if p]
    ins = [(lbl, pathlib.Path(p)) for lbl, p in input_paths if p]
    resolved_outs = []
    for lbl, op in outs:
        ck = _canonical_path_key(op)
        for prev_lbl, prev_p, prev_ck in resolved_outs:
            same = (ck == prev_ck)
            if not same and op.exists() and prev_p.exists():
                same = os.path.samefile(op, prev_p)
            if same:
                raise ValueError(f"output {lbl} ({op}) aliases {prev_lbl} ({prev_p})")
        for in_lbl, ip in ins:
            ick = _canonical_path_key(ip)
            same = (ck == ick)
            if not same and op.exists() and ip.exists():
                same = os.path.samefile(op, ip)
            if same:
                raise ValueError(f"output {lbl} ({op}) would overwrite input {in_lbl} ({ip})")
        resolved_outs.append((lbl, op, ck))


def atomic_write_text(path, text):
    """Atomically writes UTF-8 text via temp file + fsync + os.replace in the target directory,
    preserving existing file mode or honoring the current process umask for new files."""
    p = pathlib.Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    if p.exists():
        mode = os.stat(p).st_mode & 0o777
    else:
        cur_umask = os.umask(0o022)
        os.umask(cur_umask)
        mode = 0o666 & ~cur_umask
    fd, tmp_name = tempfile.mkstemp(prefix=f".{p.name}.", suffix=".tmp", dir=str(p.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, p)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def verify_tile_counts_complete(expected_counts, got_counts, label=""):
    """Verifies EVERY expected tile key exists in got_counts and matches exactly (never skips missing keys)."""
    for tkey, exp_c in expected_counts.items():
        if tkey not in got_counts:
            raise ValueError(f"missing tile count key ({label}): {tkey}")
        verify_parity("count", exp_c, got_counts[tkey], label=f"{label} {tkey}")
    return sum(int(got_counts[k]) for k in expected_counts)


def verify_tile_pixels_complete(ref_digests, got_digests, label=""):
    """Verifies EVERY reference tile key exists in got_digests and matches decoded RGBA pixels exactly."""
    for tkey, ref_d in ref_digests.items():
        if tkey not in got_digests:
            raise ValueError(f"missing decoded tile PNG ({label}): {tkey}")
        verify_parity("pixels", ref_d, got_digests[tkey], label=f"{label} {tkey}")
    return len(ref_digests)


def verify_parity(kind, ref_val, got_val, label=""):
    """Strict correctness gate: raises ValueError if count or decoded RGBA pixels disagree."""
    if kind == "na":
        return {"kind": "na", "ok": True}
    if kind == "count":
        if int(ref_val) != int(got_val):
            raise ValueError(f"count parity mismatch ({label}): ref={ref_val} got={got_val}")
        return {"kind": "count", "ok": True, "value": int(got_val)}
    if kind == "pixels":
        if ref_val != got_val:
            raise ValueError(f"RGBA pixel parity mismatch ({label})")
        return {"kind": "pixels", "ok": True}
    raise ValueError(f"unknown parity kind: {kind!r}")


def _validate_lat_obj(lat, label):
    if not isinstance(lat, dict):
        raise ValueError(f"{label} must be an object")
    n = lat.get("n")
    if not isinstance(n, int) or n < 1:
        raise ValueError(f"{label}.n must be int >= 1, got {n!r}")
    p50, p95, p99 = lat.get("p50"), lat.get("p95"), lat.get("p99")
    for k, v in (("p50", p50), ("p95", p95), ("p99", p99)):
        if not isinstance(v, (int, float)) or not math.isfinite(v) or v < 0:
            raise ValueError(f"{label}.{k} has non-finite/negative value: {v!r}")
    if not (p50 <= p95 <= p99):
        raise ValueError(f"{label} inverted percentiles: {p50}/{p95}/{p99}")
    if "min" in lat and "max" in lat:
        lo, hi = lat["min"], lat["max"]
        if not (isinstance(lo, (int, float)) and isinstance(hi, (int, float)) and lo <= p50 and p99 <= hi):
            raise ValueError(f"{label} min/max inconsistent with percentiles: {lo}/{p50}/{p99}/{hi}")


def validate_summary_json(doc):
    """Strictly validates a benchmark summary JSON document against schema_version 1 or 2."""
    if not isinstance(doc, dict):
        raise ValueError("summary must be a JSON object")
    sv = doc.get("schema_version")
    if sv not in (SCHEMA_VERSION, SCHEMA_VERSION_STEP30):
        raise ValueError(f"unsupported schema_version: {sv!r}")
    meta = doc.get("meta")
    if not isinstance(meta, dict):
        raise ValueError("missing meta object")
    for req in ("git_sha", "host", "arch", "docker_version", "timestamp_utc", "mode"):
        if not isinstance(meta.get(req), str) or not meta[req].strip():
            raise ValueError(f"meta.{req} must be a non-empty string")
    if "dirty" in meta and not isinstance(meta["dirty"], bool):
        raise ValueError("meta.dirty must be a boolean")
    runs = doc.get("runs")
    if not isinstance(runs, list) or not runs:
        raise ValueError("runs must be a non-empty list")
    for idx, r in enumerate(runs):
        if not isinstance(r, dict):
            raise ValueError(f"runs[{idx}] must be an object")
        suite = r.get("suite")
        if suite not in VALID_SUITES:
            raise ValueError(f"runs[{idx}].suite invalid: {suite!r}")
        if r.get("engine") not in VALID_ENGINES:
            raise ValueError(f"runs[{idx}].engine invalid: {r.get('engine')!r}")
        if r.get("status") not in VALID_STATUSES:
            raise ValueError(f"runs[{idx}].status invalid: {r.get('status')!r}")
        if r.get("status") == "ok":
            cap_b = r.get("cap_bytes")
            if not isinstance(cap_b, int) or cap_b <= 0:
                raise ValueError(f"runs[{idx}].cap_bytes must be positive int")
            if sv >= SCHEMA_VERSION_STEP30:
                if r.get("swap_bytes") != 0:
                    raise ValueError(f"runs[{idx}].swap_bytes must be 0 in schema v2, got {r.get('swap_bytes')!r}")
            elif r.get("swap_bytes") not in (None, 0):
                raise ValueError(f"runs[{idx}].swap_bytes must be 0, got {r.get('swap_bytes')!r}")
            if suite in ("out_of_ram", "out_of_ram_http", "smoke", "time_compare", "held_out"):
                if r.get("cold_ms") is None or r.get("warm_ms") is None:
                    raise ValueError(f"runs[{idx}] ({suite}) status=ok missing cold_ms or warm_ms")
                _validate_lat_obj(r["cold_ms"], f"runs[{idx}].cold_ms")
                _validate_lat_obj(r["warm_ms"], f"runs[{idx}].warm_ms")
                for mkey in ("memory_peak_bytes", "vm_hwm_bytes", "disk_bytes"):
                    mv = r.get(mkey)
                    if not isinstance(mv, int) or mv <= 0:
                        raise ValueError(f"runs[{idx}].{mkey} must be positive int, got {mv!r}")
                parity = r.get("parity")
                if not isinstance(parity, dict) or parity.get("ok") is not True:
                    raise ValueError(f"runs[{idx}] ({suite}) status=ok missing passing parity evidence")
                if parity.get("kind") not in ("pixels", "count", "reference", "unverified"):
                    raise ValueError(f"runs[{idx}].parity.kind invalid: {parity.get('kind')!r}")
                if parity.get("kind") == "unverified":
                    raise ValueError(f"runs[{idx}] ({suite}) status=ok cannot have unverified parity")
                if suite == "held_out":
                    if parity.get("kind") == "reference":
                        raise ValueError(f"runs[{idx}] (held_out) parity.kind cannot be 'reference'")
                    if r.get("oom_kill_count", 0) != 0:
                        raise ValueError(f"runs[{idx}] (held_out) status=ok must have oom_kill_count == 0")
                    if r["memory_peak_bytes"] > cap_b:
                        raise ValueError(f"runs[{idx}] (held_out) memory_peak_bytes {r['memory_peak_bytes']} > cap_bytes {cap_b}")
                    ho_obj = r.get("held_out")
                    if isinstance(ho_obj, dict):
                        if ho_obj.get("aggregate_warm_censored", 0) != 0 or ho_obj.get("aggregate_cold_censored", 0) != 0:
                            raise ValueError(f"runs[{idx}] (held_out) status=ok cannot have censored queries")
                        if ho_obj.get("aggregate_warm_ok") is not None and r["warm_ms"].get("n") != ho_obj["aggregate_warm_ok"]:
                            raise ValueError(f"runs[{idx}] (held_out) warm_ms.n != aggregate_warm_ok")
                    if parity.get("count_mismatches", 0) != 0:
                        raise ValueError(f"runs[{idx}] (held_out) status=ok must have count_mismatches == 0")
                    if parity.get("kind") == "pixels" and parity.get("pixel_mismatches", 0) != 0:
                        raise ValueError(f"runs[{idx}] (held_out) status=ok must have pixel_mismatches == 0")
                    if r.get("cold_resident_pages") not in (None, 0):
                        raise ValueError(f"runs[{idx}] (held_out) cold_resident_pages must be 0")
                    if "cold_total_pages" in r and (not isinstance(r["cold_total_pages"], int) or r["cold_total_pages"] <= 0):
                        raise ValueError(f"runs[{idx}] (held_out) cold_total_pages must be > 0")
            elif suite == "build_4g":
                for mkey in ("memory_peak_bytes", "disk_bytes", "vm_hwm_bytes"):
                    mv = r.get(mkey)
                    if not isinstance(mv, int) or mv <= 0:
                        raise ValueError(f"runs[{idx}].{mkey} must be positive int, got {mv!r}")
                if r["memory_peak_bytes"] > cap_b:
                    raise ValueError(f"runs[{idx}] (build_4g) memory_peak_bytes {r['memory_peak_bytes']} > cap_bytes {cap_b}")
                if "verify_memory_peak_bytes" in r and r["verify_memory_peak_bytes"] > cap_b:
                    raise ValueError(f"runs[{idx}] (build_4g) verify_memory_peak_bytes {r['verify_memory_peak_bytes']} > cap_bytes {cap_b}")
                if r.get("oom_kill_count") != 0:
                    raise ValueError(f"runs[{idx}] (build_4g) status=ok must have oom_kill_count == 0")
                if "verify_line" in r and "checksums=verified" not in str(r["verify_line"]):
                    raise ValueError(f"runs[{idx}] (build_4g) verify_line must contain checksums=verified")
            elif suite == "http":
                if r.get("warm_ms") is None:
                    raise ValueError(f"runs[{idx}] (http) status=ok missing warm_ms")
                _validate_lat_obj(r["warm_ms"], f"runs[{idx}].warm_ms")
                qps = r.get("qps")
                if not isinstance(qps, (int, float)) or not math.isfinite(qps) or qps <= 0:
                    raise ValueError(f"runs[{idx}].qps must be positive finite number, got {qps!r}")
                png_b = r.get("png_bytes")
                if not isinstance(png_b, int) or png_b < 0:
                    raise ValueError(f"runs[{idx}].png_bytes must be non-negative int, got {png_b!r}")
        else:
            # Non-ok rows may still carry optional latency dicts if partially measured; validate if present.
            for lat_key in ("cold_ms", "warm_ms"):
                if r.get(lat_key) is not None:
                    _validate_lat_obj(r[lat_key], f"runs[{idx}].{lat_key}")
    return True

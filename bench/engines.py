"""engines.py: Docker image builders, per-run UUID lifecycle cleanup, validated bind mounts,
and sequential cgroup-v2-capped benchmark adapters for gpstiles_v2, gpstiles_v1 (2a15d228),
gpstiles_s21 (38beeb2e), datamaps (76e620ad), ClickHouse (space-first & time-first), and
native PostGIS (PostgreSQL 16.16 + pinned PostGIS 3.7.0)."""
import atexit
import hashlib
import importlib.util
import json
import os
import pathlib
import random
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

_BENCH_DIR = str(pathlib.Path(__file__).resolve().parent)
if _BENCH_DIR not in sys.path:
    sys.path.insert(0, _BENCH_DIR)

from config import (
    CLICKHOUSE_IMAGE,
    DATAMAPS_COMMIT,
    LOCAL_DATAMAPS_IMAGE,
    LOCAL_GPSTILES_S21_IMAGE,
    LOCAL_GPSTILES_V1_IMAGE,
    LOCAL_GPSTILES_V100_IMAGE,
    LOCAL_GPSTILES_V2_IMAGE,
    LOCAL_POSTGIS_IMAGE,
    POSTGIS_PKG_VER,
    STEP21_COMMIT,
    V1_COMMIT,
    V100_COMMIT,
    box_morton_ranges,
    check_out_of_ram_gate,
    detect_oom_kill,
    docker_cap_flags,
    morton_encode,
    nearest_rank_percentiles,
    parse_cgroup_v2,
    parse_mem_cap,
    parse_memory_events,
    parse_proc_status,
    parse_proc_status_multi,
    tile_morton_range,
    validate_pinned_image,
    verify_parity,
    verify_tile_counts_complete,
    verify_tile_pixels_complete,
    world_x,
    world_y,
)

ROOT = pathlib.Path(__file__).resolve().parent.parent

_TEMP_SEQ = 0


def new_run_id():
    return uuid.uuid4().hex[:12]


def _next_tmp_name(run_id, prefix="tmp"):
    global _TEMP_SEQ
    _TEMP_SEQ += 1
    return f"gpstiles-bench-{prefix}-{run_id}-{_TEMP_SEQ}"


def bench_labels(run_id):
    return ["--label", "gpstiles-bench=1", "--label", f"gpstiles-bench-run={run_id}"]


def _load_tile_rules():
    spec = importlib.util.spec_from_file_location("tile_rules", ROOT / "tests/oracle/tile_rules.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run_cmd(args, input_bytes=None, check=True, timeout=None, cwd=None, container_on_timeout=None, redact=None):
    try:
        r = subprocess.run(args, input=input_bytes, capture_output=True, timeout=timeout, cwd=cwd)
    except subprocess.TimeoutExpired:
        if container_on_timeout:
            subprocess.run(["docker", "rm", "-f", container_on_timeout], capture_output=True, timeout=20)
        raise
    if check and r.returncode != 0:
        err = r.stderr.decode("utf-8", errors="replace").strip()
        out = r.stdout.decode("utf-8", errors="replace").strip()
        msg = f"command failed ({r.returncode}): {' '.join(args[:4])}\n{err or out}"
        for sec in (redact or ()):
            if sec:
                msg = msg.replace(sec, "<REDACTED>")
        raise RuntimeError(msg)
    return r


def cleanup_run_resources(run_id):
    """Force-removes ONLY Docker containers, networks, and volumes created by this run_id."""
    if not run_id:
        return
    flt = f"label=gpstiles-bench-run={run_id}"
    r = subprocess.run(["docker", "ps", "-aq", "--filter", flt], capture_output=True, timeout=20)
    cids = [x for x in r.stdout.decode("utf-8", errors="replace").split() if x]
    if cids:
        subprocess.run(["docker", "rm", "-f", *cids], capture_output=True, timeout=30)
    r = subprocess.run(["docker", "network", "ls", "-q", "--filter", flt], capture_output=True, timeout=20)
    nids = [x for x in r.stdout.decode("utf-8", errors="replace").split() if x]
    for nid in nids:
        subprocess.run(["docker", "network", "rm", nid], capture_output=True, timeout=20)
    r = subprocess.run(["docker", "volume", "ls", "-q", "--filter", flt], capture_output=True, timeout=20)
    vids = [x for x in r.stdout.decode("utf-8", errors="replace").split() if x]
    if vids:
        subprocess.run(["docker", "volume", "rm", "-f", *vids], capture_output=True, timeout=30)


def prune_orphan_resources(run_id_target=None, force=False):
    """Explicit opt-in sweep of abandoned gpstiles-bench=1 Docker resources.
    When run_id_target is given, cleans only that run. Otherwise skips any run_id that still
    has a running container unless force=True so concurrent live runs are never disrupted."""
    if run_id_target:
        cleanup_run_resources(run_id_target)
        return {"run_id": run_id_target, "pruned": True}
    # Discover live run IDs so we never touch active concurrent runs unless forced.
    live_runs = set()
    if not force:
        r_live = subprocess.run(
            ["docker", "ps", "--filter", "label=gpstiles-bench=1", "--format", '{{.Label "gpstiles-bench-run"}}'],
            capture_output=True, timeout=20,
        )
        for ln in r_live.stdout.decode("utf-8", errors="replace").splitlines():
            if ln.strip():
                live_runs.add(ln.strip())

    all_runs = set()
    for cmd in (
        ["docker", "ps", "-a", "--filter", "label=gpstiles-bench=1", "--format", '{{.Label "gpstiles-bench-run"}}'],
        ["docker", "network", "ls", "--filter", "label=gpstiles-bench=1", "--format", '{{.Labels}}'],
        ["docker", "volume", "ls", "--filter", "label=gpstiles-bench=1", "--format", '{{.Labels}}'],
    ):
        rr = subprocess.run(cmd, capture_output=True, timeout=20)
        for ln in rr.stdout.decode("utf-8", errors="replace").splitlines():
            m = re.search(r"gpstiles-bench-run=([a-f0-9]+)", ln)
            if m:
                all_runs.add(m.group(1))
            elif re.fullmatch(r"[a-f0-9]{12}", ln.strip()):
                all_runs.add(ln.strip())

    pruned_runs = sorted(all_runs - live_runs)
    for rid in pruned_runs:
        cleanup_run_resources(rid)
    return {"pruned_runs": pruned_runs, "skipped_live_runs": sorted(live_runs)}


def ro_file_mount(host_path, container_target):
    """Validates host_path is an existing regular file and returns a safe --mount read-only spec."""
    p = pathlib.Path(host_path)
    if not p.is_file():
        raise FileNotFoundError(f"input path is not an existing regular file: {host_path}")
    real = os.path.realpath(p)
    if "," in real or "\n" in real:
        raise ValueError(f"host path contains unsupported mount character (',' or newline): {real!r}")
    return ["--mount", f"type=bind,source={real},target={container_target},readonly"]


def dir_mount(host_dir, container_target, readonly=False):
    p = pathlib.Path(host_dir)
    if not p.is_dir():
        raise FileNotFoundError(f"directory does not exist: {host_dir}")
    real = os.path.realpath(p)
    if "," in real or "\n" in real:
        raise ValueError(f"host dir contains unsupported mount character: {real!r}")
    spec = f"type=bind,source={real},target={container_target}"
    if readonly:
        spec += ",readonly"
    return ["--mount", spec]


def docker_version():
    r = run_cmd(["docker", "version", "--format", "{{.Server.Version}}"], check=False, timeout=10)
    return r.stdout.decode("utf-8", errors="replace").strip() if r.returncode == 0 else "unknown"


def _inspect_image_meta(ref):
    """Atomically reads (immutable_id, labels_dict) from ONE `docker image inspect` call so a
    concurrent retag between label checks and ID lookup cannot swap the image being executed."""
    r = run_cmd(["docker", "image", "inspect", ref], check=False, timeout=15)
    if r.returncode != 0:
        return None, {}
    arr = json.loads(r.stdout.decode("utf-8", errors="replace"))
    if not arr:
        return None, {}
    img = arr[0]
    return img.get("Id", ""), dict((img.get("Config") or {}).get("Labels") or {})


def image_digest(ref):
    iid, _ = _inspect_image_meta(ref)
    return iid or ""


def _image_exists(ref):
    iid, _ = _inspect_image_meta(ref)
    return bool(iid)


def _sha256_files(paths):
    h = hashlib.sha256()
    for p in sorted(paths, key=lambda x: str(x)):
        pp = pathlib.Path(p)
        rel = str(pp.relative_to(ROOT)) if pp.is_relative_to(ROOT) else str(pp)
        h.update(rel.encode("utf-8") + b"\x00")
        h.update(pp.read_bytes())
        h.update(b"\x00")
    return h.hexdigest()


def compute_bench_fingerprint():
    """SHA-256 over all bench harness scripts, C helpers, and Dockerfiles for provenance."""
    files = []
    for name in ("config.py", "engines.py", "format_md.py", "run.py", "queries.py", "step30.py",
                 "evict_check.c", "raw_oracle.c",
                 "Dockerfile.gpstiles", "Dockerfile.datamaps", "Dockerfile.postgis"):
        p = ROOT / "bench" / name
        if p.is_file():
            files.append(p)
    tr = ROOT / "tests/oracle/tile_rules.py"
    if tr.is_file():
        files.append(tr)
    return _sha256_files(files)[:16]


def compute_v2_src_fingerprint():
    """Computes <HEAD>+<sha256> over every source input that goes into gpstiles_v2's Docker image."""
    r = run_cmd(["git", "rev-parse", "HEAD"], cwd=ROOT, check=False, timeout=10)
    head = r.stdout.decode("utf-8", errors="replace").strip() if r.returncode == 0 else "nogit"
    files = [
        ROOT / "Makefile",
        ROOT / "tools/embed.sh",
        ROOT / "tools/minify.py",
        ROOT / "tools/pack.c",
        ROOT / "bench/evict_check.c",
        ROOT / "bench/Dockerfile.gpstiles",
    ]
    for sub in ("src", "www"):
        for f in sorted((ROOT / sub).rglob("*")):
            if f.is_file():
                files.append(f)
    return f"{head[:12]}+{_sha256_files(files)[:16]}"


def _docker_build_iid(cmd_args, timeout=300):
    with tempfile.NamedTemporaryFile(prefix="gpstiles-iid-", delete=False) as tf:
        iid_path = tf.name
    try:
        run_cmd(["docker", "build", "-q", "--iidfile", iid_path, *cmd_args], timeout=timeout)
        return pathlib.Path(iid_path).read_text(encoding="utf-8").strip()
    finally:
        try:
            os.unlink(iid_path)
        except OSError:
            pass


def ensure_images(want_engines, rebuild_v2=False):
    """Builds or verifies all requested pinned Docker images with single-inspect atomic ID resolution.
    Returns (images_map, digests_map) where every entry maps to an immutable image ID."""
    images = {}
    digests = {}

    df_gpst_sha = _sha256_files([ROOT / "bench/Dockerfile.gpstiles", ROOT / "bench/evict_check.c"])[:16]
    df_dm_sha = _sha256_files([ROOT / "bench/Dockerfile.datamaps", ROOT / "bench/evict_check.c"])[:16]
    df_pg_sha = _sha256_files([ROOT / "bench/Dockerfile.postgis"])[:16]

    # Always ensure v2 image exists (also provides evict_check helper & client container).
    src_fp = compute_v2_src_fingerprint()
    v2_id, v2_lbls = _inspect_image_meta(LOCAL_GPSTILES_V2_IMAGE)
    if rebuild_v2 or not v2_id or v2_lbls.get("gpstiles.src") != src_fp or v2_lbls.get("gpstiles.df_sha") != df_gpst_sha:
        v2_id = _docker_build_iid([
            "--build-arg", f"GPSTILES_SRC_FP={src_fp}",
            "--build-arg", f"DF_SHA={df_gpst_sha}",
            "-f", str(ROOT / "bench/Dockerfile.gpstiles"),
            "-t", LOCAL_GPSTILES_V2_IMAGE,
            str(ROOT),
        ])
    images["gpstiles_v2"] = v2_id
    digests["gpstiles_v2"] = v2_id

    for eng, commit, tag in (
        ("gpstiles_v1", V1_COMMIT, LOCAL_GPSTILES_V1_IMAGE),
        ("gpstiles_s21", STEP21_COMMIT, LOCAL_GPSTILES_S21_IMAGE),
        ("gpstiles_v100", V100_COMMIT, LOCAL_GPSTILES_V100_IMAGE),
    ):
        if eng in want_engines:
            iid, lbls = _inspect_image_meta(tag)
            if not iid or lbls.get("gpstiles.df_sha") != df_gpst_sha or lbls.get("gpstiles.src") != commit:
                with tempfile.TemporaryDirectory(prefix=f"gpstiles-{eng}-") as td:
                    td_p = pathlib.Path(td)
                    tar_p = td_p / "src.tar"
                    run_cmd(["git", "archive", "-o", str(tar_p), commit], cwd=ROOT, timeout=60)
                    run_cmd(["tar", "-xf", str(tar_p), "-C", str(td_p)], timeout=60)
                    tar_p.unlink()
                    (td_p / "bench").mkdir(exist_ok=True)
                    shutil.copy2(ROOT / "bench/Dockerfile.gpstiles", td_p / "bench/Dockerfile.gpstiles")
                    shutil.copy2(ROOT / "bench/evict_check.c", td_p / "bench/evict_check.c")
                    extra_args = (
                        ["--build-arg", "EXTRA_CFLAGS=-Wno-error=maybe-uninitialized"]
                        if eng == "gpstiles_v1"
                        else []
                    )
                    iid = _docker_build_iid([
                        *extra_args,
                        "--build-arg", f"GPSTILES_SRC_FP={commit}",
                        "--build-arg", f"DF_SHA={df_gpst_sha}",
                        "-f", str(td_p / "bench/Dockerfile.gpstiles"),
                        "-t", tag, str(td_p),
                    ])
            images[eng] = iid
            digests[eng] = iid

    if "datamaps" in want_engines:
        iid, lbls = _inspect_image_meta(LOCAL_DATAMAPS_IMAGE)
        if not iid or lbls.get("gpstiles.df_sha") != df_dm_sha or lbls.get("gpstiles.datamaps_commit") != DATAMAPS_COMMIT:
            iid = _docker_build_iid([
                "--build-arg", f"DATAMAPS_COMMIT={DATAMAPS_COMMIT}",
                "--build-arg", f"DF_SHA={df_dm_sha}",
                "-f", str(ROOT / "bench/Dockerfile.datamaps"),
                "-t", LOCAL_DATAMAPS_IMAGE, str(ROOT),
            ])
        images["datamaps"] = iid
        digests["datamaps"] = iid

    if "postgis" in want_engines:
        iid, lbls = _inspect_image_meta(LOCAL_POSTGIS_IMAGE)
        if not iid or lbls.get("gpstiles.df_sha") != df_pg_sha or lbls.get("gpstiles.postgis_pkg") != POSTGIS_PKG_VER:
            with tempfile.TemporaryDirectory(prefix="gpstiles-pg-empty-") as empty_ctx:
                iid = _docker_build_iid([
                    "--build-arg", f"POSTGIS_PKG_VER={POSTGIS_PKG_VER}",
                    "--build-arg", f"DF_SHA={df_pg_sha}",
                    "-f", str(ROOT / "bench/Dockerfile.postgis"),
                    "-t", LOCAL_POSTGIS_IMAGE, empty_ctx,
                ])
        images["postgis"] = iid
        digests["postgis"] = iid

    if "clickhouse_morton" in want_engines or "clickhouse_time" in want_engines:
        validate_pinned_image(CLICKHOUSE_IMAGE)
        iid, _ = _inspect_image_meta(CLICKHOUSE_IMAGE)
        if not iid:
            run_cmd(["docker", "pull", "-q", CLICKHOUSE_IMAGE], timeout=300)
            iid, _ = _inspect_image_meta(CLICKHOUSE_IMAGE)
        images["clickhouse_morton"] = CLICKHOUSE_IMAGE
        images["clickhouse_time"] = CLICKHOUSE_IMAGE
        digests["clickhouse_morton"] = iid
        digests["clickhouse_time"] = iid

    return images, digests


def inspect_oom(container_name):
    r = run_cmd(["docker", "inspect", "--format", "{{.State.OOMKilled}}", container_name], check=False, timeout=10)
    return r.stdout.decode("utf-8", errors="replace").strip().lower() == "true"


def read_container_memory_events(container_name):
    r = run_cmd(
        ["docker", "exec", container_name, "sh", "-c", "cat /sys/fs/cgroup/memory.events 2>/dev/null || true"],
        check=False, timeout=10,
    )
    if r.returncode != 0:
        return parse_memory_events("")
    return parse_memory_events(r.stdout.decode("utf-8", errors="replace"))


def read_container_cgroup_and_proc(container_name, pid=1):
    """Reads cgroup v2 limits, peak, io.stat, memory.events, and /proc/<pid>/status."""
    script = (
        "cat /sys/fs/cgroup/memory.max 2>/dev/null || echo max; echo '---';"
        "cat /sys/fs/cgroup/memory.swap.max 2>/dev/null || echo max; echo '---';"
        "cat /sys/fs/cgroup/memory.peak 2>/dev/null || echo 0; echo '---';"
        "cat /sys/fs/cgroup/io.stat 2>/dev/null || true; echo '---';"
        "cat /sys/fs/cgroup/memory.events 2>/dev/null || true; echo '---';"
        f"cat /proc/{int(pid)}/status 2>/dev/null || true"
    )
    r = run_cmd(["docker", "exec", container_name, "sh", "-c", script], check=False, timeout=15)
    if r.returncode != 0:
        return None, None
    parts = r.stdout.decode("utf-8", errors="replace").split("---\n")
    if len(parts) < 6:
        return None, None
    cg = parse_cgroup_v2(parts[0], parts[1], parts[2], parts[3], parts[4], strict_cap=True)
    ps = parse_proc_status(parts[5])
    return cg, ps


def read_all_matching_proc_status(container_name, comm_prefix):
    """Reads and sums /proc/*/status across all live processes whose /proc/<pid>/comm starts with
    comm_prefix using plain POSIX sh (works in minimal images like ClickHouse without python3)."""
    if not re.match(r"^[A-Za-z0-9_.-]+$", comm_prefix):
        raise ValueError(f"invalid comm_prefix: {comm_prefix!r}")
    sh = (
        "for f in /proc/[0-9]*/comm; do "
        "p=${f%/comm}; "
        "cm=$(cat \"$f\" 2>/dev/null) || continue; "
        f"case \"$cm\" in {comm_prefix}*) cat \"$p/status\" 2>/dev/null; echo '===PROC===' ;; esac; "
        "done"
    )
    r = run_cmd(["docker", "exec", container_name, "sh", "-c", sh], timeout=15)
    raw = r.stdout.decode("utf-8", errors="replace")
    texts = [blk for blk in raw.split("===PROC===\n") if blk.strip()]
    return parse_proc_status_multi(texts)


def remove_container(name):
    run_cmd(["docker", "rm", "-f", name], check=False, timeout=20)


def create_volume(name, run_id):
    run_cmd(["docker", "volume", "create", *bench_labels(run_id), name], timeout=20)


def remove_volume(name):
    run_cmd(["docker", "volume", "rm", "-f", name], check=False, timeout=20)


def create_internal_network(name, run_id):
    run_cmd(["docker", "network", "create", "--internal", *bench_labels(run_id), name], timeout=20)


def remove_network(name):
    run_cmd(["docker", "network", "rm", name], check=False, timeout=20)


def _copy_into_volume(vol_name, host_files, run_id, v2_image):
    """Copies {host_path: dest_filename} into a Linux-VM ext4 Docker volume using validated --mount binds."""
    cname = _next_tmp_name(run_id, "copy")
    args = [
        "docker", "run", "--rm", "--name", cname, *bench_labels(run_id),
        "--network", "none",
        "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit=64",
        "--mount", f"type=volume,source={vol_name},target=/vol",
    ]
    cmds = []
    for idx, (src, dst) in enumerate(host_files.items()):
        args.extend(ro_file_mount(src, f"/in/{idx}"))
        cmds.append(f"cp /in/{idx} /vol/{dst}")
    args.extend(["--entrypoint", "sh", v2_image, "-c", " && ".join(cmds) + " && sync"])
    run_cmd(args, timeout=600, container_on_timeout=cname)


def evict_volume_paths(vol_name, paths_or_subdir, run_id, v2_image, is_subdir=False, uid=None, max_resident_pct=0.0):
    """Runs evict_check inside a hardened ephemeral helper container sharing the exact ext4 Docker volume
    inodes, evicting Linux kernel page cache globally and asserting total_pages > 0 and exact integer
    resident_pages == 0 (when max_resident_pct == 0.0). Checks find exit status explicitly (no hidden pipe error)."""
    cname = _next_tmp_name(run_id, "evict")
    args = [
        "docker", "run", "--rm", "--name", cname, *bench_labels(run_id),
        "--network", "none",
        "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit=64",
        "--mount", f"type=volume,source={vol_name},target=/target,readonly",
    ]
    if uid is not None:
        args.extend(["--user", str(uid)])
    if is_subdir:
        import shlex as _shlex
        subs = [paths_or_subdir] if isinstance(paths_or_subdir, (str, pathlib.Path)) else list(paths_or_subdir)
        if not subs:
            raise ValueError("evict_volume_paths: empty subdir list")
        target_dirs = [f"/target/{str(s).strip('/')}" if str(s).strip("/") else "/target" for s in subs]
        find_targets = " ".join(_shlex.quote(d) for d in target_dirs)
        cmd = (
            f"find {find_targets} -type f -size +0c -print0 > /tmp/ev_list && "
            "/usr/local/bin/evict_check evict-null < /tmp/ev_list"
        )
        args.extend(["--entrypoint", "sh", v2_image, "-c", cmd])
    else:
        rel_paths = [f"/target/{str(p).lstrip('/')}" for p in paths_or_subdir]
        args.extend(["--entrypoint", "/usr/local/bin/evict_check", v2_image, "evict", *rel_paths])
    r = run_cmd(args, timeout=180, container_on_timeout=cname)
    ev = json.loads(r.stdout.decode("utf-8"))
    if int(ev.get("total_pages", 0)) <= 0:
        raise RuntimeError(f"evict_check inspected 0 pages on {vol_name}:{paths_or_subdir}")
    if max_resident_pct == 0.0 and int(ev.get("resident_pages", -1)) != 0:
        raise RuntimeError(
            f"VM-cold eviction failed on {vol_name}:{paths_or_subdir}: "
            f"{ev.get('resident_pages')}/{ev.get('total_pages')} pages still resident"
        )
    if float(ev["resident_pct"]) > max_resident_pct:
        raise RuntimeError(
            f"VM-cold eviction failed on {vol_name}:{paths_or_subdir}: "
            f"{ev['resident_pct']:.4f}% still resident (> {max_resident_pct:.4f}%)"
        )
    return ev


def evict_inside_container(container_name, paths, use_null_stdin=False, max_resident_pct=0.0):
    """Runs evict_check inside an already-running container (hardened) and asserts 0 resident pages."""
    if use_null_stdin:
        payload = b"\x00".join(str(p).encode("utf-8") for p in paths) + b"\x00"
        r = run_cmd(
            ["docker", "exec", "-i", container_name, "/usr/local/bin/evict_check", "evict-null"],
            input_bytes=payload, timeout=180,
        )
    else:
        r = run_cmd(
            ["docker", "exec", container_name, "/usr/local/bin/evict_check", "evict", *list(paths)],
            timeout=180,
        )
    ev = json.loads(r.stdout.decode("utf-8"))
    if int(ev.get("total_pages", 0)) <= 0:
        raise RuntimeError(f"evict_check inspected 0 pages inside {container_name}")
    if max_resident_pct == 0.0 and int(ev.get("resident_pages", -1)) != 0:
        raise RuntimeError(
            f"VM-cold eviction failed inside {container_name}: "
            f"{ev.get('resident_pages')}/{ev.get('total_pages')} pages still resident"
        )
    if float(ev["resident_pct"]) > max_resident_pct:
        raise RuntimeError(
            f"VM-cold eviction failed inside {container_name}: {ev['resident_pct']:.4f}% resident"
        )
    return ev


def start_client_container(net_name, run_id, v2_image):
    """Starts a lightweight sibling client container on the isolated --internal network so HTTP/ClickHouse
    clients run over pure Linux bridge TCP without polluting server cgroups or paying macOS proxy overhead."""
    cname = _next_tmp_name(run_id, "client")
    run_cmd([
        "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
        "--network", net_name,
        "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit=128",
        "--entrypoint", "sh", v2_image, "-c", "while :; do sleep 3600; done",
    ], timeout=60, container_on_timeout=cname)
    return cname


def _wait_http_in_net(client_cname, host, port, path="/api/datasets", headers=None, timeout_s=30.0):
    py = (
        "import http.client, json, sys, time; "
        f"host={host!r}; port={int(port)}; path={path!r}; hdrs={dict(headers or {})!r}; "
        f"deadline=time.monotonic()+{float(timeout_s)}; "
        "hdrs.setdefault('Host', '127.0.0.1')\n"
        "while time.monotonic() < deadline:\n"
        "  try:\n"
        "    c = http.client.HTTPConnection(host, port, timeout=2)\n"
        "    c.request('GET', path, headers=hdrs)\n"
        "    r = c.getresponse(); r.read(); c.close()\n"
        "    if r.status == 200: sys.exit(0)\n"
        "  except OSError:\n"
        "    pass\n"
        "  time.sleep(0.1)\n"
        "sys.exit(1)"
    )
    r = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py], check=False, timeout=int(timeout_s) + 15)
    if r.returncode != 0:
        err = r.stderr.decode("utf-8", errors="replace").strip()
        extra = f" (docker exec: {err})" if err else ""
        raise RuntimeError(f"HTTP service {host}:{port}{path} did not become ready within {timeout_s}s{extra}")


def generate_synthetic_timed_dataset(work_dir, n_points=60000, seed=23, time_step=60):
    """Generates a deterministic timed dataset and computes exact integer (x, y, code, ts)
    for independent brute-force parity checks across all 5 engines."""
    rng = random.Random(seed)
    base_ts = 1704067200  # 2024-01-01T00:00:00Z
    span_buckets = 72 * 60
    csv_path = work_dir / "synth.csv"
    dm_path = work_dir / "synth_dm.txt"
    tsv_path = work_dir / "synth_int.tsv"
    points = []
    centers = [
        (-73.985, 40.758, 0.08, 0.06),  # NYC Manhattan
        (116.391, 39.907, 0.12, 0.09),  # Beijing
        (-8.622, 41.158, 0.05, 0.04),   # Porto
    ]
    with open(csv_path, "w", encoding="utf-8") as f_csv, \
         open(dm_path, "w", encoding="utf-8") as f_dm, \
         open(tsv_path, "w", encoding="utf-8") as f_tsv:
        for i in range(n_points):
            if i % 10 < 8:
                clon, clat, sx, sy = centers[i % len(centers)]
                lon = max(-179.9, min(179.9, clon + rng.gauss(0.0, sx)))
                lat = max(-84.0, min(84.0, clat + rng.gauss(0.0, sy)))
            else:
                lon = rng.uniform(-175.0, 175.0)
                lat = rng.uniform(-60.0, 70.0)
            if i == 0:
                ts = base_ts
            elif i == 1:
                ts = base_ts + (span_buckets - 1) * time_step
            else:
                ts = base_ts + rng.randrange(span_buckets * time_step)
            lon_s = f"{lon:.6f}"
            lat_s = f"{lat:.6f}"
            lon_v = float(lon_s)
            lat_v = float(lat_s)
            wx = world_x(lon_v)
            wy = world_y(lat_v)
            code = morton_encode(wx, wy)
            f_csv.write(f"{i},{ts},{lon_s},{lat_s}\n")
            f_dm.write(f"{lat_s},{lon_s}\n")
            f_tsv.write(f"{wx}\t{wy}\t{code}\t{ts}\n")
            points.append((wx, wy, code, ts))
    return {
        "csv_path": csv_path,
        "dm_path": dm_path,
        "tsv_path": tsv_path,
        "points": points,
        "base_ts": base_ts,
        "max_ts": base_ts + (span_buckets - 1) * time_step,
        "time_step": time_step,
    }


def _oracle_tile_count(points, z, x, y, t0=None, t1=None):
    lo, hi = tile_morton_range(z, x, y)
    cnt = 0
    for _, _, code, ts in points:
        if lo <= code < hi:
            if t0 is None or (t0 <= ts < t1):
                cnt += 1
    return cnt


def _oracle_box_count(points, x0, y0, x1, y1, sql_start=None, sql_end=None):
    cnt = 0
    for wx, wy, _, ts in points:
        if x0 <= wx <= x1 and y0 <= wy <= y1:
            if sql_start is None or (sql_start <= ts < sql_end):
                cnt += 1
    return cnt


def _gpstiles_build_in_docker(image, csv_host_path, out_dir, name, run_id, timed=False, time_step=60, fmt="v2"):
    """Imports and builds a .gpt or .gpt2 file inside the gpstiles Docker image."""
    pts_name = f"{name}.pts"
    ext = "gpt2" if fmt == "v2" else "gpt"
    out_name = f"{name}.{ext}"
    imp_args = (
        f"/usr/local/bin/gpstiles import --time-col 2 --lon-col 3 --lat-col 4 -o /out/{pts_name} /in/data.csv"
        if timed else
        f"/usr/local/bin/gpstiles import --lon-col 3 --lat-col 4 -o /out/{pts_name} /in/data.csv"
    )
    if fmt == "v2":
        bld_args = (
            f"/usr/local/bin/gpstiles build --time-step {int(time_step)} -o /out/{out_name} /out/{pts_name}"
            if timed else
            f"/usr/local/bin/gpstiles build -o /out/{out_name} /out/{pts_name}"
        )
    else:
        bld_args = f"/usr/local/bin/gpstiles build -o /out/{out_name} /out/{pts_name}"
    cname = _next_tmp_name(run_id, "build")
    t0 = time.monotonic()
    run_cmd([
        "docker", "run", "--rm", "--name", cname, *bench_labels(run_id),
        "--network", "none",
        "--user", f"{os.getuid()}:{os.getgid()}",
        "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--pids-limit=128",
        "--entrypoint", "sh",
        *ro_file_mount(csv_host_path, "/in/data.csv"),
        *dir_mount(out_dir, "/out", readonly=False),
        image, "-c", f"{imp_args} && {bld_args} && rm -f /out/{pts_name}",
    ], timeout=600, container_on_timeout=cname)
    return out_dir / out_name, time.monotonic() - t0


def _decode_png_digest(tile_rules, png_bytes):
    """Decodes a 256x256 PNG to canonical RGBA bytes and returns its SHA-256 hex digest."""
    w, h, rows = tile_rules.decode_png(png_bytes)
    if w != 256 or h != 256:
        raise ValueError(f"unexpected tile PNG dimensions: {w}x{h}")
    hasher = hashlib.sha256()
    for row in rows:
        hasher.update(bytes(c for px in row for c in px))
    return hasher.hexdigest()


def bench_gpstiles_cli_tiles(
    engine,
    image,
    vol_name,
    filename,
    cap_spec,
    cpus,
    tiles,
    dataset_label,
    suite,
    file_bytes,
    run_id,
    allow_fits_ram=False,
    warm_repeats=3,
    ref_pixel_digests=None,
    expected_counts=None,
    expected_world_count=None,
    run_tag="run",
):
    """Benchmarks gpstiles CLI `render` (VM-cold via evict_check + primed warm) inside a hard cgroup v2 cap.
    Verifies decoded RGBA pixel digest and point count on EVERY tile; measures CLI child ru_maxrss."""
    cap_bytes = parse_mem_cap(cap_spec)
    cname = f"gpstiles-bench-{engine}-cli-{run_id}-{run_tag}"
    remove_container(cname)
    tile_rules = _load_tile_rules()
    try:
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=256),
            "--entrypoint", "sh",
            "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
            image, "-c", "sleep 3600",
        ], timeout=60, container_on_timeout=cname)
        cg, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg["memory_max_bytes"] != cap_bytes or cg["swap_max_bytes"] != 0:
            raise RuntimeError(f"{engine} cgroup mismatch: {cg}")

        target_path = f"/vol/{filename}"
        ev = evict_inside_container(cname, [target_path], max_resident_pct=0.0)
        cold_res_pct = float(ev["resident_pct"])
        check_out_of_ram_gate(
            file_bytes, cap_bytes, cg["swap_max_bytes"], cold_res_pct,
            allow_fits_ram=allow_fits_ram, total_pages=ev["total_pages"], max_resident_pct=0.0,
        )

        cold_samples = []
        warm_samples = []
        decoded_digests = {}
        got_counts = {}
        cli_max_rss = 0

        # 1. VM-cold pass: evict 100% before EACH tile, verify count + RGBA digest for EVERY tile.
        for z_raw, x_raw, y_raw in tiles:
            z, x, y = int(z_raw), int(x_raw), int(y_raw)
            evict_inside_container(cname, [target_path], max_resident_pct=0.0)
            ev_before = read_container_memory_events(cname)
            py_one = (
                "import json, resource, subprocess, time; "
                "t0=time.perf_counter(); "
                f"r=subprocess.run(['/usr/local/bin/gpstiles','render',{target_path!r},'{z}','{x}','{y}','-o','/tmp/t.png'],"
                "capture_output=True); "
                "dt=(time.perf_counter()-t0)*1000.0; "
                "rss=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss*1024; "
                "print(json.dumps({'rc':r.returncode,'ms':dt,'rss':rss,"
                "'out':r.stdout.decode('utf-8','replace'),'err':r.stderr.decode('utf-8','replace')}))"
            )
            r = run_cmd(["docker", "exec", cname, "python3", "-I", "-B", "-c", py_one], check=False, timeout=180, container_on_timeout=cname)
            ev_after = read_container_memory_events(cname)
            if r.returncode != 0:
                if detect_oom_kill(ev_before, ev_after, r.returncode, inspect_oom(cname)):
                    cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                    return {
                        "suite": suite, "engine": engine, "image_digest": image_digest(image),
                        "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                        "disk_bytes": file_bytes, "status": "oom_killed",
                        "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                    }, decoded_digests, got_counts
                raise RuntimeError(f"{engine} docker exec failed ({r.returncode}): {r.stderr.decode('utf-8', 'replace')}")
            res = json.loads(r.stdout.decode("utf-8"))
            if res["rc"] != 0:
                if detect_oom_kill(ev_before, ev_after, res["rc"], inspect_oom(cname)):
                    cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                    return {
                        "suite": suite, "engine": engine, "image_digest": image_digest(image),
                        "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                        "disk_bytes": file_bytes, "status": "oom_killed",
                        "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                    }, decoded_digests, got_counts
                raise RuntimeError(f"{engine} render {z}/{x}/{y} failed (rc={res['rc']}): {res['err']}")
            cold_samples.append(res["ms"])
            cli_max_rss = max(cli_max_rss, int(res["rss"]))

            pts_tok = [tok for tok in res["out"].split() if tok.startswith("points=")]
            if not pts_tok:
                raise RuntimeError(f"{engine} render {z}/{x}/{y} omitted points= token: {res['out']!r}")
            got_counts[(z, x, y)] = int(pts_tok[0].split("=", 1)[1])

            png_r = run_cmd(["docker", "exec", cname, "cat", "/tmp/t.png"], timeout=30)
            decoded_digests[(z, x, y)] = _decode_png_digest(tile_rules, png_r.stdout)

        # 2. Untimed full-workload priming pass (so warm pass 1 is not polluted by final cold eviction!).
        prime_py = (
            "import json, resource, subprocess; "
            f"tiles={[(int(a), int(b), int(c)) for a, b, c in tiles]!r}; "
            f"tp={target_path!r}\n"
            "for z, x, y in tiles:\n"
            "  r = subprocess.run(['/usr/local/bin/gpstiles','render',tp,str(z),str(x),str(y),'-o','/tmp/t.png'],capture_output=True)\n"
            "  if r.returncode != 0:\n"
            "    print(json.dumps({'rc':r.returncode,'err':r.stderr.decode('utf-8','replace')})); raise SystemExit(0)\n"
            "print(json.dumps({'rc':0,'rss':resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss*1024}))"
        )
        ev_before = read_container_memory_events(cname)
        rp = run_cmd(["docker", "exec", cname, "python3", "-I", "-B", "-c", prime_py], check=False, timeout=300)
        ev_after = read_container_memory_events(cname)
        if rp.returncode != 0 or json.loads(rp.stdout.decode())["rc"] != 0:
            rc_eff = rp.returncode if rp.returncode != 0 else json.loads(rp.stdout.decode())["rc"]
            if detect_oom_kill(ev_before, ev_after, rc_eff, inspect_oom(cname)):
                cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                return {
                    "suite": suite, "engine": engine, "image_digest": image_digest(image),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "disk_bytes": file_bytes, "status": "oom_killed",
                    "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                }, decoded_digests, got_counts
            raise RuntimeError(f"{engine} warm priming failed")
        cli_max_rss = max(cli_max_rss, int(json.loads(rp.stdout.decode())["rss"]))

        # 3. Primed warm CLI pass
        warm_py = (
            "import json, resource, subprocess, time; "
            f"tiles={[(int(a), int(b), int(c)) for a, b, c in tiles]!r}; "
            f"reps={int(warm_repeats)}; tp={target_path!r}; samples=[]\n"
            "for _ in range(reps):\n"
            "  for z, x, y in tiles:\n"
            "    t0=time.perf_counter()\n"
            "    r=subprocess.run(['/usr/local/bin/gpstiles','render',tp,str(z),str(x),str(y),'-o','/tmp/t.png'],capture_output=True)\n"
            "    dt=(time.perf_counter()-t0)*1000.0\n"
            "    if r.returncode != 0:\n"
            "      print(json.dumps({'rc':r.returncode,'err':r.stderr.decode('utf-8','replace')})); raise SystemExit(0)\n"
            "    samples.append(dt)\n"
            "print(json.dumps({'rc':0,'samples':samples,'rss':resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss*1024}))"
        )
        ev_before = read_container_memory_events(cname)
        rw = run_cmd(["docker", "exec", cname, "python3", "-I", "-B", "-c", warm_py], check=False, timeout=600)
        ev_after = read_container_memory_events(cname)
        if rw.returncode != 0:
            if detect_oom_kill(ev_before, ev_after, rw.returncode, inspect_oom(cname)):
                cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                return {
                    "suite": suite, "engine": engine, "image_digest": image_digest(image),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "disk_bytes": file_bytes, "status": "oom_killed",
                    "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                }, decoded_digests, got_counts
            raise RuntimeError(f"{engine} warm exec failed: {rw.stderr.decode('utf-8', 'replace')}")
        wres = json.loads(rw.stdout.decode("utf-8"))
        if wres["rc"] != 0:
            if detect_oom_kill(ev_before, ev_after, wres["rc"], inspect_oom(cname)):
                cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                return {
                    "suite": suite, "engine": engine, "image_digest": image_digest(image),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "disk_bytes": file_bytes, "status": "oom_killed",
                    "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                }, decoded_digests, got_counts
            raise RuntimeError(f"{engine} warm render failed (rc={wres['rc']}): {wres['err']}")
        warm_samples = wres["samples"]
        cli_max_rss = max(cli_max_rss, int(wres["rss"]))

        cg_end, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg_end is None or cli_max_rss <= 0:
            raise RuntimeError(f"{engine} failed to capture cgroup/RSS stats")

        # Strict parity: NEVER skip missing keys!
        if expected_world_count is not None and (0, 0, 0) in got_counts:
            verify_parity("count", expected_world_count, got_counts[(0, 0, 0)], label=f"{engine} world 0/0/0")

        if expected_counts is not None:
            val_sum = verify_tile_counts_complete(expected_counts, got_counts, label=engine)
            parity = {"kind": "count", "ok": True, "value": val_sum, "tiles_checked": len(expected_counts)}
        else:
            parity = {
                "kind": "reference",
                "ok": True,
                "value": sum(got_counts.values()),
                "tiles_checked": len(got_counts),
                "world_oracle_checked": expected_world_count is not None and (0, 0, 0) in got_counts,
            }

        if ref_pixel_digests is not None:
            n_px = verify_tile_pixels_complete(ref_pixel_digests, decoded_digests, label=engine)
            parity = {
                "kind": "pixels",
                "ok": True,
                "value": sum(got_counts.values()),
                "tiles_checked": n_px,
            }

        return {
            "suite": suite,
            "engine": engine,
            "transport": "cli",
            "image_digest": image_digest(image),
            "dataset": dataset_label,
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "disk_bytes": file_bytes,
            "status": "ok",
            "cold_resident_pct": cold_res_pct,
            "cold_total_pages": int(ev["total_pages"]),
            "cold_resident_pages": int(ev["resident_pages"]),
            "cold_ms": nearest_rank_percentiles(cold_samples),
            "warm_ms": nearest_rank_percentiles(warm_samples),
            "memory_peak_bytes": cg_end["memory_peak_bytes"],
            "io_rbytes": cg_end["io_rbytes"],
            "vm_hwm_bytes": cli_max_rss,
            "rss_anon_bytes": None,
            "rss_file_bytes": None,
            "rss_scope": "gpstiles render CLI child ru_maxrss",
            "parity": parity,
        }, decoded_digests, got_counts
    finally:
        remove_container(cname)


def bench_gpstiles_http_out_of_ram(
    engine,
    image,
    vol_name,
    filename,
    cap_spec,
    cpus,
    tiles,
    dataset_label,
    file_bytes,
    run_id,
    v2_image,
    allow_fits_ram=False,
    warm_repeats=5,
    ref_pixel_digests=None,
    expected_counts=None,
    expected_world_count=None,
    run_tag="run",
):
    """Benchmarks persistent `gpstiles serve` HTTP/1.1 tiles (VM-cold via helper evict_check + primed warm)
    inside its own isolated cgroup v2 container on an --internal Docker network, queried by a sibling
    client container. Directly backs persistent server latency and live process VmHWM/RssAnon claims."""
    cap_bytes = parse_mem_cap(cap_spec)
    net_name = f"gpstiles-bench-oornet-{run_id}-{run_tag}"
    cname = f"gpstiles-bench-{engine}-srv-{run_id}-{run_tag}"
    client_cname = None
    ds_id = pathlib.Path(filename).stem
    tile_rules = _load_tile_rules()
    remove_container(cname)
    remove_network(net_name)
    create_internal_network(net_name, run_id)
    try:
        client_cname = start_client_container(net_name, run_id, v2_image)
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net_name, harden=True, pids_limit=256),
            "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
            image, "serve", "--host", "0.0.0.0", "--port", "8080", f"/vol/{filename}",
        ], timeout=60, container_on_timeout=cname)
        _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=30.0)
        cg, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg["memory_max_bytes"] != cap_bytes or cg["swap_max_bytes"] != 0:
            raise RuntimeError(f"{engine} HTTP server cgroup mismatch: {cg}")

        # Always restart the server around volume eviction so both OS page cache and the userspace
        # checked-data CLOCK cache (step 25) are 100% cold before every cold sample.
        needs_stop_to_evict = True
        peak_bytes_max = 0
        vm_hwm_max = 0
        rss_anon_max = 0
        rss_file_max = 0
        io_rbytes_total = 0

        def _evict_http_dataset():
            if needs_stop_to_evict:
                run_cmd(["docker", "stop", "-t", "10", cname], timeout=30)
                ev_r = evict_volume_paths(vol_name, [filename], run_id, v2_image, max_resident_pct=0.0)
                run_cmd(["docker", "start", cname], timeout=30)
                _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=30.0)
                if filename.endswith(".gpt2"):
                    ev_r = evict_volume_paths(vol_name, [filename], run_id, v2_image, max_resident_pct=0.0)
                return ev_r
            return evict_volume_paths(vol_name, [filename], run_id, v2_image, max_resident_pct=0.0)

        ev = _evict_http_dataset()
        cold_res_pct = float(ev["resident_pct"])
        check_out_of_ram_gate(
            file_bytes, cap_bytes, cg["swap_max_bytes"], cold_res_pct,
            allow_fits_ram=allow_fits_ram, total_pages=ev["total_pages"], max_resident_pct=0.0,
        )

        # 1. VM-cold pass over persistent HTTP: evict 100% before EACH tile, verify X-Points & PNG pixels!
        cold_samples = []
        decoded_digests = {}
        got_counts = {}
        for idx, (z_raw, x_raw, y_raw) in enumerate(tiles):
            z, x, y = int(z_raw), int(x_raw), int(y_raw)
            if idx > 0:
                _evict_http_dataset()
            ev_before = read_container_memory_events(cname)
            py_get = (
                "import base64, http.client, json, time; "
                f"c=http.client.HTTPConnection({cname!r}, 8080, timeout=120); "
                f"path='/tiles/{ds_id}/{z}/{x}/{y}.png'; "
                "t0=time.perf_counter(); "
                "c.request('GET', path, headers={'Host': '127.0.0.1'}); "
                "r=c.getresponse(); body=r.read(); dt=(time.perf_counter()-t0)*1000.0; "
                "hdrs={k.lower(): v for k, v in r.getheaders()}; c.close(); "
                "print(json.dumps({'status':r.status,'ms':dt,'x_points':hdrs.get('x-points'),"
                "'ka':hdrs.get('connection','').lower()=='keep-alive','b64':base64.b64encode(body).decode()}))"
            )
            r = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py_get], check=False, timeout=180)
            ev_after = read_container_memory_events(cname)
            if r.returncode != 0:
                if detect_oom_kill(ev_before, ev_after, r.returncode, inspect_oom(cname)):
                    cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                    return {
                        "suite": "out_of_ram_http", "engine": engine, "image_digest": image_digest(image),
                        "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                        "disk_bytes": file_bytes, "status": "oom_killed",
                        "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                    }, decoded_digests, got_counts
                raise RuntimeError(f"{engine} HTTP cold tile {z}/{x}/{y} failed: {r.stderr.decode('utf-8', 'replace')}")
            import base64
            res = json.loads(r.stdout.decode("utf-8"))
            if res["status"] != 200:
                raise RuntimeError(f"{engine} HTTP tile {z}/{x}/{y} returned status {res['status']}")
            if res["x_points"] is None:
                raise RuntimeError(f"{engine} HTTP tile {z}/{x}/{y} missing X-Points header")
            cold_samples.append(res["ms"])
            got_counts[(z, x, y)] = int(res["x_points"])
            decoded_digests[(z, x, y)] = _decode_png_digest(tile_rules, base64.b64decode(res["b64"]))
            cg_i, ps_i = read_container_cgroup_and_proc(cname, pid=1)
            if cg_i:
                peak_bytes_max = max(peak_bytes_max, cg_i["memory_peak_bytes"])
                # For restarted v1, each cold tile is its own cgroup boot (sum boot totals);
                # for persistent v2, io.stat rbytes is cumulative over one lifetime (read once at end).
                if needs_stop_to_evict and idx < len(tiles) - 1:
                    io_rbytes_total += cg_i["io_rbytes"]
            if ps_i:
                vm_hwm_max = max(vm_hwm_max, ps_i["vm_hwm_bytes"])
                rss_anon_max = max(rss_anon_max, ps_i["rss_anon_bytes"])
                rss_file_max = max(rss_file_max, ps_i["rss_file_bytes"])

        # 2. Untimed priming pass + primed warm HTTP pass inside sibling client container
        py_warm = (
            "import http.client, json, time; "
            f"host={cname!r}; ds={ds_id!r}; "
            f"tiles={[(int(a), int(b), int(c)) for a, b, c in tiles]!r}; "
            f"reps={int(warm_repeats)}\n"
            "def req(conn, path):\n"
            "  t0=time.perf_counter()\n"
            "  conn.request('GET', path, headers={'Host':'127.0.0.1'})\n"
            "  r=conn.getresponse(); body=r.read(); dt=(time.perf_counter()-t0)*1000.0\n"
            "  if r.status != 200: raise RuntimeError(f'HTTP {r.status}')\n"
            "  ka = r.getheader('Connection', '').lower() == 'keep-alive'\n"
            "  return dt, ka\n"
            "c = http.client.HTTPConnection(host, 8080, timeout=120)\n"
            "_, ka = req(c, f'/tiles/{ds}/{tiles[0][0]}/{tiles[0][1]}/{tiles[0][2]}.png')\n"
            "if not ka: c.close()\n"
            "# Prime all tiles untimed\n"
            "for z, x, y in tiles:\n"
            "  if ka:\n"
            "    req(c, f'/tiles/{ds}/{z}/{x}/{y}.png')\n"
            "  else:\n"
            "    c2 = http.client.HTTPConnection(host, 8080, timeout=120)\n"
            "    req(c2, f'/tiles/{ds}/{z}/{x}/{y}.png'); c2.close()\n"
            "samples = []\n"
            "for _ in range(reps):\n"
            "  for z, x, y in tiles:\n"
            "    if ka:\n"
            "      dt, _ = req(c, f'/tiles/{ds}/{z}/{x}/{y}.png')\n"
            "    else:\n"
            "      c2 = http.client.HTTPConnection(host, 8080, timeout=120)\n"
            "      dt, _ = req(c2, f'/tiles/{ds}/{z}/{x}/{y}.png'); c2.close()\n"
            "    samples.append(dt)\n"
            "if ka: c.close()\n"
            "print(json.dumps({'samples': samples, 'ka': ka}))"
        )
        ev_before = read_container_memory_events(cname)
        rw = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py_warm], check=False, timeout=600)
        ev_after = read_container_memory_events(cname)
        if rw.returncode != 0:
            if detect_oom_kill(ev_before, ev_after, rw.returncode, inspect_oom(cname)):
                cg_now, _ = read_container_cgroup_and_proc(cname, pid=1)
                return {
                    "suite": "out_of_ram_http", "engine": engine, "image_digest": image_digest(image),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "disk_bytes": file_bytes, "status": "oom_killed",
                    "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                }, decoded_digests, got_counts
            raise RuntimeError(f"{engine} HTTP warm pass failed: {rw.stderr.decode('utf-8', 'replace')}")
        wres = json.loads(rw.stdout.decode("utf-8"))
        warm_samples = wres["samples"]

        cg_end, ps_end = read_container_cgroup_and_proc(cname, pid=1)
        if cg_end is None or ps_end is None or ps_end["vm_hwm_bytes"] <= 0:
            raise RuntimeError(f"{engine} HTTP server failed to capture live PID 1 RSS/cgroup stats")
        peak_bytes_max = max(peak_bytes_max, cg_end["memory_peak_bytes"])
        vm_hwm_max = max(vm_hwm_max, ps_end["vm_hwm_bytes"])
        rss_anon_max = max(rss_anon_max, ps_end["rss_anon_bytes"])
        rss_file_max = max(rss_file_max, ps_end["rss_file_bytes"])
        # Final boot (all tiles for v2; final cold tile + warm pass for restarted v1)
        io_rbytes_final = (io_rbytes_total + cg_end["io_rbytes"]) if needs_stop_to_evict else cg_end["io_rbytes"]

        if expected_world_count is not None and (0, 0, 0) in got_counts:
            verify_parity("count", expected_world_count, got_counts[(0, 0, 0)], label=f"{engine} HTTP world 0/0/0")
        if expected_counts is not None:
            val_sum = verify_tile_counts_complete(expected_counts, got_counts, label=f"{engine} HTTP")
            parity = {"kind": "count", "ok": True, "value": val_sum, "tiles_checked": len(expected_counts)}
        else:
            parity = {
                "kind": "reference",
                "ok": True,
                "value": sum(got_counts.values()),
                "tiles_checked": len(got_counts),
                "world_oracle_checked": expected_world_count is not None and (0, 0, 0) in got_counts,
            }
        if ref_pixel_digests is not None:
            n_px = verify_tile_pixels_complete(ref_pixel_digests, decoded_digests, label=f"{engine} HTTP")
            parity = {"kind": "pixels", "ok": True, "value": sum(got_counts.values()), "tiles_checked": n_px}

        return {
            "suite": "out_of_ram_http",
            "engine": engine,
            "transport": "http_keepalive" if wres["ka"] else "http_close",
            "image_digest": image_digest(image),
            "dataset": dataset_label,
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "disk_bytes": file_bytes,
            "status": "ok",
            "cold_resident_pct": cold_res_pct,
            "cold_total_pages": int(ev["total_pages"]),
            "cold_resident_pages": int(ev["resident_pages"]),
            "cold_ms": nearest_rank_percentiles(cold_samples),
            "warm_ms": nearest_rank_percentiles(warm_samples),
            "memory_peak_bytes": peak_bytes_max,
            "io_rbytes": io_rbytes_final,
            "vm_hwm_bytes": vm_hwm_max,
            "rss_anon_bytes": rss_anon_max,
            "rss_file_bytes": rss_file_max,
            "rss_scope": "gpstiles serve PID 1 /proc/1/status",
            "parity": parity,
        }, decoded_digests, got_counts
    finally:
        if client_cname:
            remove_container(client_cname)
        remove_container(cname)
        remove_network(net_name)


def bench_datamaps_tiles(
    vol_name,
    dm_txt_name,
    cap_spec,
    cpus,
    tiles,
    dataset_label,
    suite,
    run_id,
    allow_fits_ram=False,
    warm_repeats=3,
    expected_counts=None,
    run_tag="run",
    max_zoom=24,
):
    """Encodes with datamaps-encode in one container, then benchmarks VM-cold + primed warm
    datamaps-render in a SEPARATE fresh query-only container so memory.peak measures render only."""
    cap_bytes = parse_mem_cap(cap_spec)
    enc_cname = f"gpstiles-bench-dm-enc-{run_id}-{run_tag}"
    ren_cname = f"gpstiles-bench-dm-ren-{run_id}-{run_tag}"
    remove_container(enc_cname)
    remove_container(ren_cname)
    try:
        # Phase 1: Encode container (separate cgroup so encode RAM never pollutes render memory.peak!)
        run_cmd([
            "docker", "run", "-d", "--name", enc_cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=256),
            "--entrypoint", "sh",
            "--mount", f"type=volume,source={vol_name},target=/vol",
            LOCAL_DATAMAPS_IMAGE, "-c", "sleep 3600",
        ], timeout=60, container_on_timeout=enc_cname)
        cg_enc, _ = read_container_cgroup_and_proc(enc_cname, pid=1)
        if cg_enc["memory_max_bytes"] != cap_bytes or cg_enc["swap_max_bytes"] != 0:
            raise RuntimeError(f"datamaps encode cgroup mismatch: {cg_enc}")

        ev_before = read_container_memory_events(enc_cname)
        t_enc0 = time.monotonic()
        r_enc = run_cmd([
            "docker", "exec", enc_cname, "sh", "-c",
            f"rm -rf /vol/dm && /usr/local/bin/datamaps-encode -z {int(max_zoom)} -o /vol/dm < /vol/{dm_txt_name} && sync"
        ], check=False, timeout=600, container_on_timeout=enc_cname)
        ingest_sec = time.monotonic() - t_enc0
        ev_after = read_container_memory_events(enc_cname)
        if r_enc.returncode != 0:
            if detect_oom_kill(ev_before, ev_after, r_enc.returncode, inspect_oom(enc_cname)):
                return {
                    "suite": suite, "engine": "datamaps", "image_digest": image_digest(LOCAL_DATAMAPS_IMAGE),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "status": "oom_killed", "memory_peak_bytes": cap_bytes,
                }
            raise RuntimeError(f"datamaps-encode failed: {r_enc.stderr.decode('utf-8', 'replace')}")
        remove_container(enc_cname)

        # Phase 2: Fresh render-only container (mount /vol read-only!)
        run_cmd([
            "docker", "run", "-d", "--name", ren_cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=256),
            "--entrypoint", "sh",
            "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
            LOCAL_DATAMAPS_IMAGE, "-c", "sleep 3600",
        ], timeout=60, container_on_timeout=ren_cname)
        cg, _ = read_container_cgroup_and_proc(ren_cname, pid=1)
        if cg["memory_max_bytes"] != cap_bytes or cg["swap_max_bytes"] != 0:
            raise RuntimeError(f"datamaps render cgroup mismatch: {cg}")

        sz_r = run_cmd(["docker", "exec", ren_cname, "sh", "-c", "du -sb /vol/dm | awk '{print $1}'"], timeout=30)
        disk_bytes = int(sz_r.stdout.decode().strip())
        files_r = run_cmd(["docker", "exec", ren_cname, "sh", "-c", "find /vol/dm -type f -size +0c"], timeout=30)
        dm_files = [ln.strip() for ln in files_r.stdout.decode().splitlines() if ln.strip()]

        ev = evict_inside_container(ren_cname, dm_files, use_null_stdin=True, max_resident_pct=0.0)
        cold_res_pct = float(ev["resident_pct"])
        check_out_of_ram_gate(
            disk_bytes, cap_bytes, cg["swap_max_bytes"], cold_res_pct,
            allow_fits_ram=allow_fits_ram, total_pages=ev["total_pages"], max_resident_pct=0.0,
        )

        cold_samples = []
        warm_samples = []
        got_counts = {}
        vm_hwm = 0

        for z_raw, x_raw, y_raw in tiles:
            z, x, y = int(z_raw), int(x_raw), int(y_raw)
            evict_inside_container(ren_cname, dm_files, use_null_stdin=True, max_resident_pct=0.0)
            ev_before = read_container_memory_events(ren_cname)
            py_one = (
                "import json, resource, subprocess, time; "
                "t0=time.perf_counter(); "
                f"r=subprocess.run(['/usr/local/bin/datamaps-render','/vol/dm','{z}','{x}','{y}'],capture_output=True); "
                "dt=(time.perf_counter()-t0)*1000.0; "
                "rss=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss*1024; "
                "print(json.dumps({'rc':r.returncode,'ms':dt,'rss':rss,'bytes':len(r.stdout)}))"
            )
            r = run_cmd(["docker", "exec", ren_cname, "python3", "-I", "-B", "-c", py_one], check=False, timeout=180)
            ev_after = read_container_memory_events(ren_cname)
            if r.returncode != 0 or json.loads(r.stdout.decode())["rc"] != 0:
                rc_eff = r.returncode if r.returncode != 0 else json.loads(r.stdout.decode())["rc"]
                if detect_oom_kill(ev_before, ev_after, rc_eff, inspect_oom(ren_cname)):
                    cg_now, _ = read_container_cgroup_and_proc(ren_cname, pid=1)
                    return {
                        "suite": suite, "engine": "datamaps", "image_digest": image_digest(LOCAL_DATAMAPS_IMAGE),
                        "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                        "disk_bytes": disk_bytes, "status": "oom_killed",
                        "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                    }
                raise RuntimeError(f"datamaps-render {z}/{x}/{y} failed (rc={rc_eff})")
            res = json.loads(r.stdout.decode("utf-8"))
            cold_samples.append(res["ms"])
            vm_hwm = max(vm_hwm, int(res["rss"]))

        # Untimed priming pass + primed warm pass (checking rc on EVERY render!)
        py_warm = (
            "import json, resource, subprocess, time; "
            f"tiles={[(int(a), int(b), int(c)) for a, b, c in tiles]!r}; reps={int(warm_repeats)}\n"
            "for z, x, y in tiles:\n"
            "  r=subprocess.run(['/usr/local/bin/datamaps-render','/vol/dm',str(z),str(x),str(y)],capture_output=True)\n"
            "  if r.returncode != 0:\n"
            "    print(json.dumps({'rc':r.returncode})); raise SystemExit(0)\n"
            "samples=[]\n"
            "for _ in range(reps):\n"
            "  for z, x, y in tiles:\n"
            "    t0=time.perf_counter()\n"
            "    r=subprocess.run(['/usr/local/bin/datamaps-render','/vol/dm',str(z),str(x),str(y)],capture_output=True)\n"
            "    dt=(time.perf_counter()-t0)*1000.0\n"
            "    if r.returncode != 0:\n"
            "      print(json.dumps({'rc':r.returncode})); raise SystemExit(0)\n"
            "    samples.append(dt)\n"
            "print(json.dumps({'rc':0,'samples':samples,'rss':resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss*1024}))"
        )
        ev_before = read_container_memory_events(ren_cname)
        rw = run_cmd(["docker", "exec", ren_cname, "python3", "-I", "-B", "-c", py_warm], check=False, timeout=600)
        ev_after = read_container_memory_events(ren_cname)
        if rw.returncode != 0 or json.loads(rw.stdout.decode())["rc"] != 0:
            rc_eff = rw.returncode if rw.returncode != 0 else json.loads(rw.stdout.decode())["rc"]
            if detect_oom_kill(ev_before, ev_after, rc_eff, inspect_oom(ren_cname)):
                cg_now, _ = read_container_cgroup_and_proc(ren_cname, pid=1)
                return {
                    "suite": suite, "engine": "datamaps", "image_digest": image_digest(LOCAL_DATAMAPS_IMAGE),
                    "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                    "disk_bytes": disk_bytes, "status": "oom_killed",
                    "memory_peak_bytes": cg_now["memory_peak_bytes"] if cg_now else cap_bytes,
                }
            raise RuntimeError(f"datamaps warm render failed (rc={rc_eff})")
        wres = json.loads(rw.stdout.decode("utf-8"))
        warm_samples = wres["samples"]
        vm_hwm = max(vm_hwm, int(wres["rss"]))

        # Capture render-only cgroup memory.peak BEFORE running datamaps-render -d verification!
        cg_end, _ = read_container_cgroup_and_proc(ren_cname, pid=1)
        if cg_end is None or vm_hwm <= 0:
            raise RuntimeError("datamaps failed to capture render cgroup/RSS stats")
        remove_container(ren_cname)

        # Phase 3: Separate verification container for `datamaps-render -d` count parity (never pollutes render memory.peak!)
        ver_cname = f"gpstiles-bench-dm-ver-{run_id}-{run_tag}"
        remove_container(ver_cname)
        try:
            run_cmd([
                "docker", "run", "-d", "--name", ver_cname, *bench_labels(run_id),
                *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=256),
                "--entrypoint", "sh",
                "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
                LOCAL_DATAMAPS_IMAGE, "-c", "sleep 3600",
            ], timeout=60, container_on_timeout=ver_cname)
            for z_raw, x_raw, y_raw in tiles:
                z, x, y = int(z_raw), int(x_raw), int(y_raw)
                py_cnt = (
                    "import subprocess; "
                    f"p = subprocess.Popen(['/usr/local/bin/datamaps-render','-d','/vol/dm','{z}','{x}','{y}'], "
                    "stdout=subprocess.PIPE, stderr=subprocess.DEVNULL); "
                    f"sh = 32 - {z}; cnt = 0\n"
                    "for ln in p.stdout:\n"
                    "  idx = ln.find(b'//')\n"
                    "  if idx < 0: continue\n"
                    "  toks = ln[idx+2:].split()\n"
                    f"  if len(toks) >= 2 and (int(toks[0], 16) >> sh) == {x} and (int(toks[1], 16) >> sh) == {y}:\n"
                    "    cnt += 1\n"
                    "rc = p.wait()\n"
                    "if rc != 0: raise SystemExit(rc)\n"
                    "print(cnt)"
                )
                ev_b = read_container_memory_events(ver_cname)
                r_cnt = run_cmd(["docker", "exec", ver_cname, "python3", "-I", "-B", "-c", py_cnt], check=False, timeout=180)
                ev_a = read_container_memory_events(ver_cname)
                if r_cnt.returncode != 0:
                    if detect_oom_kill(ev_b, ev_a, r_cnt.returncode, inspect_oom(ver_cname)):
                        return {
                            "suite": suite, "engine": "datamaps", "image_digest": image_digest(LOCAL_DATAMAPS_IMAGE),
                            "dataset": dataset_label, "cap_bytes": cap_bytes, "swap_bytes": 0,
                            "disk_bytes": disk_bytes, "status": "oom_killed",
                            "memory_peak_bytes": cg_end["memory_peak_bytes"],
                        }
                    raise RuntimeError(f"datamaps-render -d {z}/{x}/{y} failed (rc={r_cnt.returncode})")
                got_counts[(z, x, y)] = int(r_cnt.stdout.decode().strip())
        finally:
            remove_container(ver_cname)

        if expected_counts is not None:
            val_sum = verify_tile_counts_complete(expected_counts, got_counts, label="datamaps")
            parity = {
                "kind": "count",
                "ok": True,
                "value": val_sum,
                "tiles_checked": len(expected_counts),
                "pixel_parity": "na (datamaps uses its own dot-density gamma/alpha)",
            }
            status_out = "ok"
        else:
            parity = {
                "kind": "unverified",
                "ok": False,
                "value": sum(got_counts.values()),
                "tiles_checked": len(got_counts),
                "reason": "no expected_counts oracle provided",
            }
            status_out = "error"

        return {
            "suite": suite,
            "engine": "datamaps",
            "transport": "cli",
            "image_digest": image_digest(LOCAL_DATAMAPS_IMAGE),
            "dataset": dataset_label,
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "disk_bytes": disk_bytes,
            "ingest_sec": round(ingest_sec, 3),
            "status": status_out,
            "cold_resident_pct": cold_res_pct,
            "cold_total_pages": int(ev["total_pages"]),
            "cold_resident_pages": int(ev["resident_pages"]),
            "cold_ms": nearest_rank_percentiles(cold_samples),
            "warm_ms": nearest_rank_percentiles(warm_samples),
            "memory_peak_bytes": cg_end["memory_peak_bytes"],
            "io_rbytes": cg_end["io_rbytes"],
            "vm_hwm_bytes": vm_hwm,
            "rss_anon_bytes": None,
            "rss_file_bytes": None,
            "rss_scope": "datamaps-render CLI child ru_maxrss (separate from encode & -d verify)",
            "parity": parity,
        }
    finally:
        remove_container(enc_cname)
        remove_container(ren_cname)


def bench_clickhouse_time_queries(
    tsv_host_path,
    cap_spec,
    cpus,
    queries,
    dataset_label,
    suite,
    run_id,
    v2_image,
    warm_repeats=5,
    run_tag="run",
):
    """Benchmarks ClickHouse space-first (ORDER BY morton with covering Z-order range decomposition
    + verified granule pruning) and time-first (ORDER BY (ts, morton)) in SEPARATE volumes and
    SEPARATE fresh query-only containers on an --internal network with per-run credentials and
    per-query evict_check-verified VM-cold eviction."""
    cap_bytes = parse_mem_cap(cap_spec)
    max_mem = int(cap_bytes * 0.75)
    ch_user = "bench"
    ch_pass = secrets.token_hex(16)
    net_name = f"gpstiles-bench-chnet-{run_id}-{run_tag}"
    client_cname = None
    results = []
    engine_version = None
    granule_pruning = {}

    remove_network(net_name)
    create_internal_network(net_name, run_id)

    def _run_ch_sql(ccname, host, sql, settings=None, timeout_s=600):
        params = {"use_query_cache": "0", "max_memory_usage": str(max_mem)}
        if settings:
            params.update(settings)
        py = (
            "import http.client, json, os, time, urllib.parse; "
            f"host={host!r}; qs=urllib.parse.urlencode({params!r}); sql={sql!r}; "
            f"hdrs={{'Host':host,'X-ClickHouse-User':{ch_user!r},'X-ClickHouse-Key':os.environ['CH_PASS']}}; "
            f"c=http.client.HTTPConnection(host, 8123, timeout={int(timeout_s)}); "
            "t0=time.perf_counter(); c.request('POST', '/?' + qs, body=sql.encode('utf-8'), headers=hdrs); "
            "r=c.getresponse(); body=r.read().decode('utf-8','replace').strip(); dt=(time.perf_counter()-t0)*1000.0; "
            "c.close(); print(json.dumps({'status':r.status,'body':body,'ms':dt}))"
        )
        r = run_cmd(
            ["docker", "exec", "-e", f"CH_PASS={ch_pass}", ccname, "python3", "-I", "-B", "-c", py],
            timeout=timeout_s + 20, redact=[ch_pass],
        )
        res = json.loads(r.stdout.decode("utf-8"))
        if res["status"] != 200:
            raise RuntimeError(f"ClickHouse SQL error ({res['status']}): {res['body']}")
        return res["body"], res["ms"]

    def _start_ch_container(cname, vol_name, mount_tsv=False):
        remove_container(cname)
        args = [
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net_name),
            "-e", "CLICKHOUSE_DB=bench",
            "-e", f"CLICKHOUSE_USER={ch_user}",
            "-e", f"CLICKHOUSE_PASSWORD={ch_pass}",
            "--mount", f"type=volume,source={vol_name},target=/var/lib/clickhouse",
        ]
        if mount_tsv:
            args.extend(ro_file_mount(tsv_host_path, "/in/pts.tsv"))
        args.append(CLICKHOUSE_IMAGE)
        run_cmd(args, timeout=60, container_on_timeout=cname)
        _wait_http_in_net(
            client_cname, cname, 8123, path="/ping",
            headers={"X-ClickHouse-User": ch_user, "X-ClickHouse-Key": ch_pass},
            timeout_s=60.0,
        )

    def _evict_ch_store(vol_name, cname):
        # Stop ClickHouse cleanly so mark/uncompressed/mmap/page refs are 100% cleared,
        # evict every file in /var/lib/clickhouse/store with evict_check (assert 0.0% resident),
        # then restart ClickHouse cleanly!
        run_cmd(["docker", "stop", "-t", "30", cname], timeout=45)
        # ClickHouse files are owned by uid 101 (clickhouse); match uid so --cap-drop ALL mincore works.
        ev = evict_volume_paths(vol_name, "store", run_id, v2_image, is_subdir=True, uid="101", max_resident_pct=0.0)
        run_cmd(["docker", "start", cname], timeout=45)
        _wait_http_in_net(
            client_cname, cname, 8123, path="/ping",
            headers={"X-ClickHouse-User": ch_user, "X-ClickHouse-Key": ch_pass},
            timeout_s=60.0,
        )
        return ev

    try:
        client_cname = start_client_container(net_name, run_id, v2_image)

        for eng_name, table_name, order_by, use_morton_ranges in (
            ("clickhouse_morton", "bench.pts_morton", "morton", True),
            ("clickhouse_time", "bench.pts_time", "(ts, morton)", False),
        ):
            vol_name = f"gpstiles-bench-{eng_name}-vol-{run_id}-{run_tag}"
            ing_cname = f"gpstiles-bench-{eng_name}-ing-{run_id}-{run_tag}"
            q_cname = f"gpstiles-bench-{eng_name}-q-{run_id}-{run_tag}"
            remove_container(ing_cname)
            remove_container(q_cname)
            remove_volume(vol_name)
            create_volume(vol_name, run_id)
            try:
                # Phase 1: Ingest container (destroyed before query phase so ingest RAM never pollutes query peak!)
                _start_ch_container(ing_cname, vol_name, mount_tsv=True)
                cg_ing, _ = read_container_cgroup_and_proc(ing_cname, pid=1)
                if cg_ing["memory_max_bytes"] != cap_bytes or cg_ing["swap_max_bytes"] != 0:
                    raise RuntimeError(f"{eng_name} ingest cgroup mismatch: {cg_ing}")
                if engine_version is None:
                    engine_version, _ = _run_ch_sql(client_cname, ing_cname, "SELECT version()")

                _run_ch_sql(client_cname, ing_cname, "CREATE DATABASE IF NOT EXISTS bench")
                _run_ch_sql(client_cname, ing_cname, f"""
                    CREATE TABLE {table_name} (
                        x UInt32, y UInt32, morton UInt64, ts Int64
                    ) ENGINE = MergeTree()
                    ORDER BY {order_by}
                """)
                t0 = time.monotonic()
                run_cmd([
                    "docker", "exec", "-e", f"CH_PASS={ch_pass}", ing_cname, "sh", "-c",
                    f"clickhouse-client --user {ch_user} --password \"$CH_PASS\" "
                    f"--query='INSERT INTO {table_name} FORMAT TabSeparated' < /in/pts.tsv"
                ], timeout=1200, container_on_timeout=ing_cname)
                _run_ch_sql(client_cname, ing_cname, f"OPTIMIZE TABLE {table_name} FINAL", timeout_s=1200)
                for _ in range(60):
                    m_cnt, _ = _run_ch_sql(client_cname, ing_cname, "SELECT count() FROM system.merges")
                    if m_cnt == "0":
                        break
                    time.sleep(0.2)
                _run_ch_sql(client_cname, ing_cname, "SYSTEM FLUSH LOGS")
                ingest_sec = time.monotonic() - t0
                disk_str, _ = _run_ch_sql(
                    client_cname, ing_cname,
                    f"SELECT sum(bytes_on_disk) FROM system.parts WHERE database='bench' AND table='{table_name.split('.')[1]}' AND active",
                )
                disk_bytes = int(disk_str)
                run_cmd(["docker", "stop", "-t", "30", ing_cname], timeout=45)
                remove_container(ing_cname)

                # Phase 2: Fresh query-only container!
                _start_ch_container(q_cname, vol_name, mount_tsv=False)
                cg_q, _ = read_container_cgroup_and_proc(q_cname, pid=1)
                if cg_q["memory_max_bytes"] != cap_bytes or cg_q["swap_max_bytes"] != 0:
                    raise RuntimeError(f"{eng_name} query cgroup mismatch: {cg_q}")

                for q in queries:
                    if not q.get("supported", True):
                        results.append({
                            "suite": suite, "engine": eng_name, "image_digest": image_digest(CLICKHOUSE_IMAGE),
                            "dataset": dataset_label, "query_label": q["label"],
                            "cap_bytes": cap_bytes, "swap_bytes": 0, "disk_bytes": disk_bytes,
                            "status": "unsupported_query",
                        })
                        continue

                    clauses = []
                    if use_morton_ranges:
                        ranges = box_morton_ranges(q["x0"], q["y0"], q["x1"], q["y1"], max_ranges=32)
                        m_or = " OR ".join(f"(morton >= {lo} AND morton <= {hi})" for lo, hi in ranges)
                        clauses.append(f"({m_or})")
                    clauses.append(f"x >= {int(q['x0'])} AND x <= {int(q['x1'])} AND y >= {int(q['y0'])} AND y <= {int(q['y1'])}")
                    if q.get("sql_start") is not None:
                        clauses.append(f"ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}")
                    sql = f"SELECT count() FROM {table_name} WHERE " + " AND ".join(clauses)

                    # Verify primary-key granule pruning via EXPLAIN indexes = 1 on space-first schema!
                    pruned_info = None
                    if use_morton_ranges:
                        exp_txt, _ = _run_ch_sql(client_cname, q_cname, f"EXPLAIN indexes = 1 {sql}")
                        m_gr = re.search(r"Granules:\s*(\d+)/(\d+)", exp_txt)
                        if m_gr:
                            sel_g, tot_g = int(m_gr.group(1)), int(m_gr.group(2))
                            pruned_info = {"selected_granules": sel_g, "total_granules": tot_g}
                            granule_pruning[q["label"]] = pruned_info

                    # True per-query VM-cold eviction (stop -> evict_check 0.0% -> start)
                    ev = _evict_ch_store(vol_name, q_cname)

                    # Measure 1 VM-cold query + 1 untimed priming query + warm_repeats warm queries over persistent keep-alive
                    py_q = (
                        "import http.client, json, os, time, urllib.parse; "
                        f"host={q_cname!r}; sql={sql!r}; reps={int(warm_repeats)}; "
                        f"qs=urllib.parse.urlencode({{'use_query_cache':'0','max_memory_usage':str({max_mem})}}); "
                        f"hdrs={{'Host':host,'Connection':'keep-alive','X-ClickHouse-User':{ch_user!r},'X-ClickHouse-Key':os.environ['CH_PASS']}}; "
                        "c=http.client.HTTPConnection(host, 8123, timeout=180)\n"
                        "def one():\n"
                        "  t0=time.perf_counter()\n"
                        "  c.request('POST','/?'+qs,body=sql.encode('utf-8'),headers=hdrs)\n"
                        "  r=c.getresponse(); b=r.read().decode('utf-8','replace').strip()\n"
                        "  dt=(time.perf_counter()-t0)*1000.0\n"
                        "  if r.status!=200: raise RuntimeError(f'CH HTTP {r.status}: {b}')\n"
                        "  return int(b), dt\n"
                        "cnt_c, cold_ms = one()\n"
                        "cnt_p, _ = one() # untimed priming\n"
                        "warm_s = []\n"
                        "for _ in range(reps):\n"
                        "  cnt_w, wms = one()\n"
                        "  if cnt_w != cnt_c: raise RuntimeError('count drift')\n"
                        "  warm_s.append(wms)\n"
                        "c.close()\n"
                        "print(json.dumps({'cnt':cnt_c,'cold':cold_ms,'warm':warm_s}))"
                    )
                    rq = run_cmd(
                        ["docker", "exec", "-e", f"CH_PASS={ch_pass}", client_cname, "python3", "-I", "-B", "-c", py_q],
                        timeout=600, redact=[ch_pass],
                    )
                    qres = json.loads(rq.stdout.decode("utf-8"))
                    verify_parity("count", q["expected_count"], qres["cnt"], label=f"{eng_name} {q['label']}")

                    cg_now, _ = read_container_cgroup_and_proc(q_cname, pid=1)
                    ps_agg = read_all_matching_proc_status(q_cname, "clickhouse")
                    if cg_now is None or ps_agg["vm_hwm_bytes"] <= 0:
                        raise RuntimeError(f"{eng_name} failed to capture cgroup/proc stats")
                    rec = {
                        "suite": suite,
                        "engine": eng_name,
                        "transport": "linux_internal_tcp",
                        "image_digest": image_digest(CLICKHOUSE_IMAGE),
                        "dataset": dataset_label,
                        "query_label": q["label"],
                        "cap_bytes": cap_bytes,
                        "swap_bytes": cg_q["swap_max_bytes"],
                        "disk_bytes": disk_bytes,
                        "ingest_sec": round(ingest_sec, 3),
                        "status": "ok",
                        "cold_resident_pct": float(ev["resident_pct"]),
                        "cold_total_pages": int(ev["total_pages"]),
                        "cold_resident_pages": int(ev["resident_pages"]),
                        "cold_ms": nearest_rank_percentiles([qres["cold"]]),
                        "warm_ms": nearest_rank_percentiles(qres["warm"]),
                        "memory_peak_bytes": cg_now["memory_peak_bytes"],
                        "vm_hwm_bytes": ps_agg["vm_hwm_bytes"],
                        "rss_anon_bytes": ps_agg["rss_anon_bytes"],
                        "rss_file_bytes": ps_agg["rss_file_bytes"],
                        "rss_scope": f"all clickhouse processes ({ps_agg['proc_count']} procs, query-only container)",
                        "parity": {"kind": "count", "ok": True, "value": qres["cnt"]},
                    }
                    if pruned_info:
                        rec["granule_pruning"] = pruned_info
                    results.append(rec)
            finally:
                remove_container(ing_cname)
                remove_container(q_cname)
                remove_volume(vol_name)
        return results, {"clickhouse": engine_version or "unknown"}, granule_pruning
    finally:
        if client_cname:
            remove_container(client_cname)
        remove_network(net_name)


def bench_postgis_time_queries(
    tsv_host_path,
    cap_spec,
    cpus,
    queries,
    dataset_label,
    suite,
    run_id,
    v2_image,
    warm_repeats=5,
    run_tag="run",
):
    """Benchmarks native PostgreSQL 16.16 + pinned PostGIS 3.7.0 with --network none and
    listen_addresses='', zero-dead-tuple CTAS load (no unused morton column), fresh query-only
    container, per-query evict_check-verified VM-cold eviction, and live postmaster+backend RSS."""
    cap_bytes = parse_mem_cap(cap_spec)
    sb_mb = min(1024, max(128, int((cap_bytes // (1024 * 1024)) * 0.25)))
    ec_mb = max(256, int((cap_bytes // (1024 * 1024)) * 0.75))
    ing_cname = f"gpstiles-bench-pg-ing-{run_id}-{run_tag}"
    q_cname = f"gpstiles-bench-pg-q-{run_id}-{run_tag}"
    vol_name = f"gpstiles-bench-pg-vol-{run_id}-{run_tag}"
    remove_container(ing_cname)
    remove_container(q_cname)
    remove_volume(vol_name)
    create_volume(vol_name, run_id)

    def _wait_pg_final(cname):
        # Codex M12: wait until PID 1 is actually `postgres` (not docker-entrypoint.sh's temp initdb!)
        deadline = time.monotonic() + 90.0
        while time.monotonic() < deadline:
            r = run_cmd(
                [
                    "docker", "exec", cname, "sh", "-c",
                    "test \"$(cat /proc/1/comm 2>/dev/null)\" = postgres && "
                    "psql -U postgres -d bench -t -A -c 'SELECT 1'"
                ],
                check=False, timeout=5,
            )
            if r.returncode == 0 and r.stdout.decode("utf-8", errors="replace").strip() == "1":
                return
            time.sleep(0.25)
        raise RuntimeError(f"PostGIS ({cname}) failed to reach final postmaster readiness")

    def _create_pg_container(cname, mount_tsv=False):
        remove_container(cname)
        args = [
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none"),
            f"--shm-size={sb_mb}m",
            "-e", "POSTGRES_HOST_AUTH_METHOD=trust",
            "-e", "POSTGRES_DB=bench",
            "--mount", f"type=volume,source={vol_name},target=/var/lib/postgresql/data",
        ]
        if mount_tsv:
            args.extend(ro_file_mount(tsv_host_path, "/in/pts.tsv"))
        args.extend([
            LOCAL_POSTGIS_IMAGE,
            "postgres",
            "-c", "listen_addresses=",
            "-c", f"shared_buffers={sb_mb}MB",
            "-c", f"effective_cache_size={ec_mb}MB",
            "-c", "work_mem=64MB",
            "-c", "maintenance_work_mem=512MB",
            "-c", "jit=off",
            "-c", "autovacuum=off",
            "-c", f"max_parallel_workers_per_gather={min(4, int(cpus))}",
        ])
        run_cmd(args, timeout=60, container_on_timeout=cname)
        _wait_pg_final(cname)

    try:
        # Phase 1: Ingest container (zero dead tuples, zero unused morton column!)
        _create_pg_container(ing_cname, mount_tsv=True)
        cg_ing, _ = read_container_cgroup_and_proc(ing_cname, pid=1)
        if cg_ing["memory_max_bytes"] != cap_bytes or cg_ing["swap_max_bytes"] != 0:
            raise RuntimeError(f"PostGIS ingest cgroup mismatch: {cg_ing}")

        def psql_ing(sql):
            r = run_cmd(
                ["docker", "exec", ing_cname, "psql", "-U", "postgres", "-d", "bench", "-t", "-A", "-v", "ON_ERROR_STOP=1", "-c", sql],
                timeout=1200, container_on_timeout=ing_cname,
            )
            return r.stdout.decode("utf-8").strip()

        t_ing0 = time.monotonic()
        psql_ing("CREATE EXTENSION IF NOT EXISTS postgis;")
        pg_ver = psql_ing("SELECT current_setting('server_version');")
        postgis_ver = psql_ing("SELECT postgis_lib_version();")
        psql_ing("CREATE UNLOGGED TABLE pts_stage (x BIGINT NOT NULL, y BIGINT NOT NULL, morton NUMERIC(20,0) NOT NULL, ts BIGINT NOT NULL);")
        run_cmd([
            "docker", "exec", ing_cname, "sh", "-c",
            "psql -U postgres -d bench -v ON_ERROR_STOP=1 -c \"COPY pts_stage(x, y, morton, ts) FROM STDIN\" < /in/pts.tsv"
        ], timeout=1200, container_on_timeout=ing_cname)
        psql_ing(
            "CREATE TABLE pts AS SELECT x, y, ts, "
            "ST_MakePoint(x::double precision, y::double precision)::geometry(Point, 0) AS geom "
            "FROM pts_stage;"
        )
        psql_ing("DROP TABLE pts_stage;")
        psql_ing("CREATE INDEX idx_pts_geom ON pts USING GIST (geom);")
        psql_ing("CREATE INDEX idx_pts_ts_xy ON pts (ts, x, y);")
        psql_ing("CREATE INDEX idx_pts_ts_brin ON pts USING BRIN (ts);")
        psql_ing("VACUUM (FREEZE, ANALYZE) pts;")
        psql_ing("CHECKPOINT;")
        ingest_sec = time.monotonic() - t_ing0
        disk_bytes = int(psql_ing("SELECT pg_total_relation_size('pts');"))
        # Clean graceful shutdown -> remove ingest container!
        run_cmd(["docker", "stop", "-t", "30", ing_cname], timeout=45)
        remove_container(ing_cname)

        # Phase 2: Fresh query-only container!
        _create_pg_container(q_cname, mount_tsv=False)
        cg_q, _ = read_container_cgroup_and_proc(q_cname, pid=1)
        if cg_q["memory_max_bytes"] != cap_bytes or cg_q["swap_max_bytes"] != 0:
            raise RuntimeError(f"PostGIS query cgroup mismatch: {cg_q}")
        # Stop before query #1 so every single query follows identical stop -> evict_check(0.0%) -> start!
        run_cmd(["docker", "stop", "-t", "30", q_cname], timeout=45)

        results = []
        for q in queries:
            if not q.get("supported", True):
                results.append({
                    "suite": suite, "engine": "postgis", "image_digest": image_digest(LOCAL_POSTGIS_IMAGE),
                    "dataset": dataset_label, "query_label": q["label"],
                    "cap_bytes": cap_bytes, "swap_bytes": 0, "disk_bytes": disk_bytes,
                    "status": "unsupported_query",
                })
                continue

            # True per-query VM-cold eviction while Postgres is stopped (shared_buffers empty + 0.0% page cache!)
            # Postgres files are owned by uid 999 (postgres); pass uid="999" so --cap-drop ALL mincore works.
            ev = evict_volume_paths(vol_name, "base", run_id, v2_image, is_subdir=True, uid="999", max_resident_pct=0.0)
            run_cmd(["docker", "start", q_cname], timeout=45)
            _wait_pg_final(q_cname)

            env_sql = (
                f"geom && ST_MakeEnvelope({int(q['x0'])}, {int(q['y0'])}, {int(q['x1'])}, {int(q['y1'])}, 0) "
                f"AND x >= {int(q['x0'])} AND x <= {int(q['x1'])} AND y >= {int(q['y0'])} AND y <= {int(q['y1'])}"
            )
            if q.get("sql_start") is not None:
                env_sql += f" AND ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}"
            sql = f"SELECT count(*) FROM pts WHERE {env_sql};"

            # Establish psql connection first via untimed `SELECT 1;` (touches zero user table pages!)
            # so psql fork + socket connect + backend auth are excluded from the cold SQL query timer.
            py_pg = (
                "import json, pathlib, subprocess, time; "
                f"sql = {sql!r}; reps = {int(warm_repeats)}; "
                "p = subprocess.Popen(['psql','-U','postgres','-d','bench','-t','-A','-v','ON_ERROR_STOP=1'],"
                "stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)\n"
                "p.stdin.write('SELECT 1;\\n'); p.stdin.flush()\n"
                "if p.stdout.readline().strip() != '1': raise RuntimeError('psql connect failed: ' + p.stderr.read())\n"
                "def one():\n"
                "  t0=time.perf_counter()\n"
                "  p.stdin.write(sql + '\\n'); p.stdin.flush()\n"
                "  line=p.stdout.readline().strip()\n"
                "  dt=(time.perf_counter()-t0)*1000.0\n"
                "  if not line: raise RuntimeError('psql EOF: ' + p.stderr.read())\n"
                "  return int(line), dt\n"
                "cnt, cold_ms = one()\n"
                "cnt_p, _ = one() # untimed priming\n"
                "warm_s = []\n"
                "for _ in range(reps):\n"
                "  cw, wms = one()\n"
                "  if cw != cnt: raise RuntimeError('count drift')\n"
                "  warm_s.append(wms)\n"
                "proc_texts = []\n"
                "for pr in pathlib.Path('/proc').iterdir():\n"
                "  if not pr.name.isdigit(): continue\n"
                "  try:\n"
                "    if (pr / 'comm').read_text().strip().startswith('postgres'):\n"
                "      proc_texts.append((pr / 'status').read_text())\n"
                "  except OSError: pass\n"
                "p.stdin.close(); rc = p.wait()\n"
                "if rc != 0: raise RuntimeError('psql failed: ' + p.stderr.read())\n"
                "print(json.dumps({'cnt':cnt,'cold':cold_ms,'warm':warm_s,'procs':proc_texts}))"
            )
            r = run_cmd(["docker", "exec", q_cname, "python3", "-I", "-B", "-c", py_pg], timeout=600, container_on_timeout=q_cname)
            res = json.loads(r.stdout.decode("utf-8"))
            verify_parity("count", q["expected_count"], res["cnt"], label=f"postgis {q['label']}")

            cg_now, _ = read_container_cgroup_and_proc(q_cname, pid=1)
            ps_agg = parse_proc_status_multi(res["procs"])
            if cg_now is None or ps_agg["vm_hwm_bytes"] <= 0:
                raise RuntimeError("PostGIS failed to capture cgroup/live-backend RSS stats")
            results.append({
                "suite": suite,
                "engine": "postgis",
                "transport": "unix_socket",
                "image_digest": image_digest(LOCAL_POSTGIS_IMAGE),
                "dataset": dataset_label,
                "query_label": q["label"],
                "cap_bytes": cap_bytes,
                "swap_bytes": cg_q["swap_max_bytes"],
                "disk_bytes": disk_bytes,
                "ingest_sec": round(ingest_sec, 3),
                "status": "ok",
                "cold_resident_pct": float(ev["resident_pct"]),
                "cold_total_pages": int(ev["total_pages"]),
                "cold_resident_pages": int(ev["resident_pages"]),
                "cold_ms": nearest_rank_percentiles([res["cold"]]),
                "warm_ms": nearest_rank_percentiles(res["warm"]),
                "memory_peak_bytes": cg_now["memory_peak_bytes"],
                "vm_hwm_bytes": ps_agg["vm_hwm_bytes"],
                "rss_anon_bytes": ps_agg["rss_anon_bytes"],
                "rss_file_bytes": ps_agg["rss_file_bytes"],
                "rss_scope": f"sum of {ps_agg['proc_count']} live postgres processes (postmaster + bg + query backend; includes shared_buffers overlap)",
                "parity": {"kind": "count", "ok": True, "value": res["cnt"]},
            })
            # Stop cleanly ready for next query's VM-cold eviction!
            run_cmd(["docker", "stop", "-t", "30", q_cname], timeout=45)

        return results, {"postgresql": pg_ver, "postgis": postgis_ver}
    finally:
        remove_container(ing_cname)
        remove_container(q_cname)
        remove_volume(vol_name)


def bench_gpstiles_time_queries(
    vol_name,
    gpt2_name,
    cap_spec,
    cpus,
    queries,
    dataset_label,
    suite,
    file_bytes,
    run_id,
    v2_image,
    warm_repeats=5,
    run_tag="run",
):
    """Benchmarks gpstiles_v2 timed .gpt2 over persistent HTTP/1.1 keep-alive on an --internal
    Docker network (same Linux bridge TCP transport as ClickHouse!), with per-query evict_check
    VM-cold eviction (0.0% resident) and primed warm passes."""
    cap_bytes = parse_mem_cap(cap_spec)
    net_name = f"gpstiles-bench-g2tnet-{run_id}-{run_tag}"
    cname = f"gpstiles-bench-gpst2-time-{run_id}-{run_tag}"
    client_cname = None
    ds_id = pathlib.Path(gpt2_name).stem
    remove_container(cname)
    remove_network(net_name)
    create_internal_network(net_name, run_id)
    try:
        client_cname = start_client_container(net_name, run_id, v2_image)
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net_name, harden=True, pids_limit=256),
            "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
            v2_image,
            "serve", "--host", "0.0.0.0", "--port", "8080", f"/vol/{gpt2_name}",
        ], timeout=60, container_on_timeout=cname)
        _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=30.0)
        cg, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg["memory_max_bytes"] != cap_bytes or cg["swap_max_bytes"] != 0:
            raise RuntimeError(f"gpstiles_v2 time cgroup mismatch: {cg}")

        results = []
        for q in queries:
            if not q.get("supported", True):
                results.append({
                    "suite": suite, "engine": "gpstiles_v2", "image_digest": image_digest(v2_image),
                    "dataset": dataset_label, "query_label": q["label"],
                    "cap_bytes": cap_bytes, "swap_bytes": 0, "disk_bytes": file_bytes,
                    "status": "unsupported_query",
                })
                continue

            run_cmd(["docker", "stop", "-t", "10", cname], timeout=30)
            ev = evict_volume_paths(vol_name, [gpt2_name], run_id, v2_image, max_resident_pct=0.0)
            run_cmd(["docker", "start", cname], timeout=30)
            _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=30.0)
            # Evict any directory/header pages loaded during serve startup so cold_ms starts at 0% OS cache too.
            ev = evict_volume_paths(vol_name, [gpt2_name], run_id, v2_image, max_resident_pct=0.0)
            bbox = f"{q['west']!r},{q['south']!r},{q['east']!r},{q['north']!r}"
            url = f"/api/datasets/{ds_id}/count?bbox={bbox}"
            if q.get("gpstiles_t0") is not None:
                url += f"&t0={int(q['gpstiles_t0'])}&t1={int(q['gpstiles_t1'])}"
            turl = None
            if "tile" in q:
                tz, tx, ty = (int(q["tile"][0]), int(q["tile"][1]), int(q["tile"][2]))
                turl = f"/tiles/{ds_id}/{tz}/{tx}/{ty}.png"
                if q.get("gpstiles_t0") is not None:
                    turl += f"?t0={int(q['gpstiles_t0'])}&t1={int(q['gpstiles_t1'])}"

            py_q = (
                "import base64, http.client, json, time; "
                f"host={cname!r}; url={url!r}; turl={turl!r}; reps={int(warm_repeats)}; "
                "c=http.client.HTTPConnection(host, 8080, timeout=180)\n"
                "def get_json(p):\n"
                "  t0=time.perf_counter()\n"
                "  c.request('GET', p, headers={'Host':'127.0.0.1'})\n"
                "  r=c.getresponse(); b=r.read(); dt=(time.perf_counter()-t0)*1000.0\n"
                "  if r.status!=200: raise RuntimeError(f'HTTP {r.status}: {b!r}')\n"
                "  return int(json.loads(b)['count']), dt\n"
                "def get_tile(p):\n"
                "  t0=time.perf_counter()\n"
                "  c.request('GET', p, headers={'Host':'127.0.0.1'})\n"
                "  r=c.getresponse(); b=r.read(); dt=(time.perf_counter()-t0)*1000.0\n"
                "  if r.status!=200: raise RuntimeError(f'HTTP {r.status}')\n"
                "  xp = r.getheader('X-Points')\n"
                "  return dt, b, (int(xp) if xp is not None else None)\n"
                "cnt, cold_ms = get_json(url)\n"
                "cnt_p, _ = get_json(url) # untimed priming\n"
                "warm_s = []\n"
                "for _ in range(reps):\n"
                "  cw, wms = get_json(url)\n"
                "  if cw != cnt: raise RuntimeError('count drift')\n"
                "  warm_s.append(wms)\n"
                "tile_s = None; tile_b64 = None; tile_xp = None\n"
                "if turl is not None:\n"
                "  _, tb, tile_xp = get_tile(turl) # untimed tile priming + payload check\n"
                "  tile_b64 = base64.b64encode(tb).decode()\n"
                "  tile_s = []\n"
                "  for _ in range(reps):\n"
                "    tms, tb2, xp2 = get_tile(turl)\n"
                "    if xp2 != tile_xp or len(tb2) != len(tb): raise RuntimeError('tile response drift')\n"
                "    tile_s.append(tms)\n"
                "c.close()\n"
                "print(json.dumps({'cnt':cnt,'cold':cold_ms,'warm':warm_s,'tile':tile_s,'tile_b64':tile_b64,'tile_xp':tile_xp}))"
            )
            r = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py_q], timeout=600)
            qres = json.loads(r.stdout.decode("utf-8"))
            verify_parity("count", q["expected_count"], qres["cnt"], label=f"gpstiles_v2 {q['label']}")
            if qres["tile_b64"] is not None:
                import base64
                tile_rules = _load_tile_rules()
                _decode_png_digest(tile_rules, base64.b64decode(qres["tile_b64"]))
                if qres["tile_xp"] is None or int(qres["tile_xp"]) < 0:
                    raise RuntimeError(f"gpstiles_v2 timed tile missing X-Points header: {q['label']}")
                if q.get("tile") == (0, 0, 0):
                    verify_parity("count", q["expected_count"], qres["tile_xp"], label=f"gpstiles_v2 timed tile 0/0/0 {q['label']}")

            cg_now, ps_now = read_container_cgroup_and_proc(cname, pid=1)
            if cg_now is None or ps_now is None or ps_now["vm_hwm_bytes"] <= 0:
                raise RuntimeError("gpstiles_v2 time server failed to capture live PID 1 RSS/cgroup stats")
            rec = {
                "suite": suite,
                "engine": "gpstiles_v2",
                "transport": "linux_internal_tcp",
                "image_digest": image_digest(v2_image),
                "dataset": dataset_label,
                "query_label": q["label"],
                "cap_bytes": cap_bytes,
                "swap_bytes": cg["swap_max_bytes"],
                "disk_bytes": file_bytes,
                "status": "ok",
                "cold_resident_pct": float(ev["resident_pct"]),
                "cold_total_pages": int(ev["total_pages"]),
                "cold_resident_pages": int(ev["resident_pages"]),
                "cold_ms": nearest_rank_percentiles([qres["cold"]]),
                "warm_ms": nearest_rank_percentiles(qres["warm"]),
                "memory_peak_bytes": cg_now["memory_peak_bytes"],
                "vm_hwm_bytes": ps_now["vm_hwm_bytes"],
                "rss_anon_bytes": ps_now["rss_anon_bytes"],
                "rss_file_bytes": ps_now["rss_file_bytes"],
                "rss_scope": "gpstiles serve PID 1 /proc/1/status",
                "parity": {"kind": "count", "ok": True, "value": qres["cnt"]},
            }
            if qres["tile"] is not None:
                rec["tile_warm_ms"] = nearest_rank_percentiles(qres["tile"])
            results.append(rec)
        return results
    finally:
        if client_cname:
            remove_container(client_cname)
        remove_container(cname)
        remove_network(net_name)


def bench_http_server_engine(
    engine,
    image,
    vol_name,
    filename,
    cap_spec,
    cpus,
    tile_zxy,
    dataset_label,
    run_id,
    v2_image,
    n_reqs=200,
    run_tag="run",
):
    """Benchmarks HTTP/1.1 tile delivery, indexed PNG size, ETag/304, and 64-tile (8-in-flight)
    export concurrency isolation on an --internal Linux Docker network via a sibling client container,
    verifying all 4 export streams stay actively occupied throughout the entire tile burst."""
    cap_bytes = parse_mem_cap(cap_spec)
    net_name = f"gpstiles-bench-httpnet-{run_id}-{run_tag}"
    cname = f"gpstiles-bench-http-{engine}-{run_id}-{run_tag}"
    client_cname = None
    ds_id = pathlib.Path(filename).stem
    tz, tx, ty = int(tile_zxy[0]), int(tile_zxy[1]), int(tile_zxy[2])
    tile_path = f"/tiles/{ds_id}/{tz}/{tx}/{ty}.png"
    world_export = f"/api/datasets/{ds_id}/export.csv?bbox=-180,-85.05112877980659,180,85.05112877980659"
    remove_container(cname)
    remove_network(net_name)
    create_internal_network(net_name, run_id)
    try:
        client_cname = start_client_container(net_name, run_id, v2_image)
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net_name, harden=True, pids_limit=256),
            "--mount", f"type=volume,source={vol_name},target=/vol,readonly",
            image, "serve", "--host", "0.0.0.0", "--port", "8080", "--timeout", "10", f"/vol/{filename}",
        ], timeout=60, container_on_timeout=cname)
        _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=30.0)
        cg, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg["memory_max_bytes"] != cap_bytes or cg["swap_max_bytes"] != 0:
            raise RuntimeError(f"HTTP cgroup mismatch: {cg}")

        py_bench = (
            "import concurrent.futures, http.client, json, select, socket, time; "
            f"host={cname!r}; tile_path={tile_path!r}; world_export={world_export!r}; n_reqs={int(n_reqs)}\n"
            "def get_one(c, path, hdrs=None):\n"
            "  h={'Host':'127.0.0.1'}\n"
            "  if hdrs: h.update(hdrs)\n"
            "  t0=time.perf_counter()\n"
            "  c.request('GET', path, headers=h)\n"
            "  r=c.getresponse(); b=r.read(); dt=(time.perf_counter()-t0)*1000.0\n"
            "  return r.status, {k.lower():v for k,v in r.getheaders()}, b, dt\n"
            "# Warm up + detect keep-alive & ETag\n"
            "c0=http.client.HTTPConnection(host, 8080, timeout=15)\n"
            "st, hdrs, png_body, _ = get_one(c0, tile_path)\n"
            "if st != 200: raise RuntimeError(f'warmup HTTP {st}')\n"
            "supports_ka = hdrs.get('connection','').lower() == 'keep-alive'\n"
            "etag = hdrs.get('etag')\n"
            "c0.close()\n"
            "# 1. Sequential baseline\n"
            "base_s = []\n"
            "t_b0 = time.perf_counter()\n"
            "if supports_ka:\n"
            "  c=http.client.HTTPConnection(host, 8080, timeout=15)\n"
            "  for _ in range(n_reqs):\n"
            "    s, _, b, ms = get_one(c, tile_path)\n"
            "    if s != 200 or len(b) != len(png_body): raise RuntimeError(f'seq fail {s}')\n"
            "    base_s.append(ms)\n"
            "  c.close()\n"
            "else:\n"
            "  for _ in range(n_reqs):\n"
            "    c=http.client.HTTPConnection(host, 8080, timeout=15)\n"
            "    s, _, b, ms = get_one(c, tile_path)\n"
            "    c.close()\n"
            "    if s != 200 or len(b) != len(png_body): raise RuntimeError(f'seq fail {s}')\n"
            "    base_s.append(ms)\n"
            "base_qps = n_reqs / max(1e-6, time.perf_counter() - t_b0)\n"
            "# 2. ETag / 304\n"
            "s304 = None; qps304 = None\n"
            "if etag:\n"
            "  s304 = []\n"
            "  c=http.client.HTTPConnection(host, 8080, timeout=15)\n"
            "  t30 = time.perf_counter()\n"
            "  for _ in range(n_reqs):\n"
            "    s, _, b, ms = get_one(c, tile_path, {'If-None-Match': etag})\n"
            "    if s != 304 or b != b'': raise RuntimeError(f'expected 304 got {s}')\n"
            "    s304.append(ms)\n"
            "  c.close()\n"
            "  qps304 = n_reqs / max(1e-6, time.perf_counter() - t30)\n"
            "# 3a. Concurrent baseline: 64 tiles (8 in flight) with 0 exports (apples-to-apples denominator for isolation ratio!)\n"
            "def one_t(_):\n"
            "  c=http.client.HTTPConnection(host, 8080, timeout=15)\n"
            "  try:\n"
            "    s, _, b, ms = get_one(c, tile_path)\n"
            "    if s != 200 or len(b) != len(png_body): raise RuntimeError(f'conc tile fail {s}')\n"
            "    return ms\n"
            "  finally: c.close()\n"
            "t_c0 = time.perf_counter()\n"
            "with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:\n"
            "  conc_idle_s = list(ex.map(one_t, range(64)))\n"
            "conc_idle_qps = 64.0 / max(1e-6, time.perf_counter() - t_c0)\n"
            "# 3b. 64 tiles (8 in flight) under 4 pinned slow-reading full-world exports\n"
            "stuck = []\n"
            "fifth_status = None\n"
            "try:\n"
            "  for _ in range(4):\n"
            "    sk = socket.create_connection((host, 8080), timeout=5)\n"
            "    sk.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)\n"
            "    sk.sendall(f'GET {world_export} HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\n\\r\\n'.encode())\n"
            "    sk.settimeout(5.0)\n"
            "    # Read complete HTTP headers past \\r\\n\\r\\n so post-burst recv() reads body rows, not headers\n"
            "    hdr_buf = b''\n"
            "    while b'\\r\\n\\r\\n' not in hdr_buf:\n"
            "      chunk = sk.recv(256)\n"
            "      if not chunk: break\n"
            "      hdr_buf += chunk\n"
            "    if not hdr_buf.startswith(b'HTTP/1.1 200'): raise RuntimeError(f'export start fail: {hdr_buf[:80]!r}')\n"
            "    stuck.append(sk)\n"
            "  # Causal proof on v2 (4-worker isolated export pool): open a 5th queued export socket.\n"
            "  # It must receive 0 bytes BOTH before and after all 64 tiles finish (proving all 4 export\n"
            "  # workers stayed 100% occupied throughout the entire burst), and then immediately receive\n"
            "  # HTTP/1.1 200 once the 4 pinned exports are closed!\n"
            "  sk5 = None\n"
            "  if supports_ka:\n"
            "    sk5 = socket.create_connection((host, 8080), timeout=5)\n"
            "    sk5.sendall(f'GET {world_export} HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\n\\r\\n'.encode())\n"
            "    rdy_before, _, _ = select.select([sk5], [], [], 0.15)\n"
            "    if rdy_before:\n"
            "      raise RuntimeError('5th export admitted before burst -> 4 export workers were NOT saturated!')\n"
            "  t_i0 = time.perf_counter()\n"
            "  with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:\n"
            "    iso_s = list(ex.map(one_t, range(64)))\n"
            "  iso_qps = 64.0 / max(1e-6, time.perf_counter() - t_i0)\n"
            "  if sk5 is not None:\n"
            "    rdy_after, _, _ = select.select([sk5], [], [], 0.05)\n"
            "    if rdy_after:\n"
            "      raise RuntimeError('5th export admitted during burst -> pinned exports finished early!')\n"
            "  # Verify every pinned export socket STILL delivers streaming CSV body bytes after all 64 tiles finished!\n"
            "  exports_still_active = 0\n"
            "  for sk in stuck:\n"
            "    sk.settimeout(2.0)\n"
            "    more = sk.recv(4096)\n"
            "    if more:\n"
            "      exports_still_active += 1\n"
            "  # Close pinned exports and confirm queued 5th export is immediately admitted with HTTP/1.1 200!\n"
            "  for sk in stuck:\n"
            "    try: sk.close()\n"
            "    except OSError: pass\n"
            "  stuck.clear()\n"
            "  if sk5 is not None:\n"
            "    sk5.settimeout(5.0)\n"
            "    h5 = sk5.recv(64)\n"
            "    fifth_status = 200 if h5.startswith(b'HTTP/1.1 200') else 0\n"
            "    sk5.close()\n"
            "finally:\n"
            "  for sk in stuck:\n"
            "    try: sk.close()\n"
            "    except OSError: pass\n"
            "print(json.dumps({'ka':supports_ka,'png_bytes':len(png_body),'base_s':base_s,'base_qps':base_qps,"
            "'conc_idle_s':conc_idle_s,'conc_idle_qps':conc_idle_qps,'fifth_status':fifth_status,"
            "'s304':s304,'qps304':qps304,'iso_s':iso_s,'iso_qps':iso_qps,'exports_active':exports_still_active}))"
        )
        r = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py_bench], timeout=300)
        res = json.loads(r.stdout.decode("utf-8"))
        if res["exports_active"] != 4:
            raise RuntimeError(
                f"{engine} export isolation invalid: only {res['exports_active']}/4 exports remained active during tile burst"
            )
        if res["ka"] and res["fifth_status"] != 200:
            raise RuntimeError(
                f"{engine} queued 5th export did not admit after release (status={res['fifth_status']})"
            )

        cg_end, ps_end = read_container_cgroup_and_proc(cname, pid=1)
        if cg_end is None or ps_end is None or ps_end["vm_hwm_bytes"] <= 0:
            raise RuntimeError(f"{engine} HTTP server failed to capture cgroup/RSS stats")

        base_stats = nearest_rank_percentiles(res["base_s"])
        conc_idle_stats = nearest_rank_percentiles(res["conc_idle_s"])
        iso_stats = nearest_rank_percentiles(res["iso_s"])
        # Pure apples-to-apples export isolation ratio: 8-in-flight under 4 exports / 8-in-flight idle!
        iso_ratio = iso_stats["p95"] / max(0.001, conc_idle_stats["p95"])

        out = [{
            "suite": "http",
            "engine": engine,
            "transport": "linux_internal_tcp",
            "image_digest": image_digest(image),
            "dataset": dataset_label,
            "query_label": f"tile {tz}/{tx}/{ty} ({'keep-alive' if res['ka'] else 'close'})",
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "status": "ok",
            "png_bytes": int(res["png_bytes"]),
            "warm_ms": base_stats,
            "qps": round(float(res["base_qps"]), 1),
            "memory_peak_bytes": cg_end["memory_peak_bytes"],
            "vm_hwm_bytes": ps_end["vm_hwm_bytes"],
            "rss_anon_bytes": ps_end["rss_anon_bytes"],
        }]
        if res["s304"] is not None:
            out.append({
                "suite": "http",
                "engine": engine,
                "transport": "linux_internal_tcp",
                "image_digest": image_digest(image),
                "dataset": dataset_label,
                "query_label": f"tile {tz}/{tx}/{ty} If-None-Match -> 304",
                "cap_bytes": cap_bytes,
                "swap_bytes": cg["swap_max_bytes"],
                "status": "ok",
                "png_bytes": 0,
                "warm_ms": nearest_rank_percentiles(res["s304"]),
                "qps": round(float(res["qps304"]), 1),
                "memory_peak_bytes": cg_end["memory_peak_bytes"],
                "vm_hwm_bytes": ps_end["vm_hwm_bytes"],
            })
        else:
            out.append({
                "suite": "http",
                "engine": engine,
                "transport": "linux_internal_tcp",
                "image_digest": image_digest(image),
                "dataset": dataset_label,
                "query_label": f"tile {tz}/{tx}/{ty} If-None-Match -> 304",
                "cap_bytes": cap_bytes,
                "swap_bytes": cg["swap_max_bytes"],
                "status": "unsupported_query",
            })

        out.append({
            "suite": "http",
            "engine": engine,
            "transport": "linux_internal_tcp",
            "image_digest": image_digest(image),
            "dataset": dataset_label,
            "query_label": "64 tiles (8 in flight) idle (0 exports)",
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "status": "ok",
            "png_bytes": int(res["png_bytes"]),
            "warm_ms": conc_idle_stats,
            "qps": round(float(res["conc_idle_qps"]), 1),
            "memory_peak_bytes": cg_end["memory_peak_bytes"],
            "vm_hwm_bytes": ps_end["vm_hwm_bytes"],
        })
        out.append({
            "suite": "http",
            "engine": engine,
            "transport": "linux_internal_tcp",
            "image_digest": image_digest(image),
            "dataset": dataset_label,
            "query_label": "64 tiles (8 in flight) under 4 pinned exports",
            "cap_bytes": cap_bytes,
            "swap_bytes": cg["swap_max_bytes"],
            "status": "ok",
            "png_bytes": int(res["png_bytes"]),
            "warm_ms": iso_stats,
            "qps": round(float(res["iso_qps"]), 1),
            "isolation_ratio": round(iso_ratio, 2),
            "exports_verified_active": int(res["exports_active"]),
            "fifth_export_status": res["fifth_status"],
            "memory_peak_bytes": cg_end["memory_peak_bytes"],
            "vm_hwm_bytes": ps_end["vm_hwm_bytes"],
        })
        return out
    finally:
        if client_cname:
            remove_container(client_cname)
        remove_container(cname)
        remove_network(net_name)

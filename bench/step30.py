"""step30.py: Step 30 4 GiB (swap=0) cgroup v2 billion-scale timed build proof and
5-engine held-out head-to-head benchmark runner (gpstiles_v2, gpstiles_v100 [v1.0.0],
clickhouse_morton, clickhouse_time, postgis) with resumable checkpoints, independent
raw-data pixel & count parity, and honest failure taxonomy."""
import array
import base64
import datetime
import glob
import hashlib
import importlib.util
import json
import os
import pathlib
import platform
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import threading
import time

_BENCH_DIR = str(pathlib.Path(__file__).resolve().parent)
if _BENCH_DIR not in sys.path:
    sys.path.insert(0, _BENCH_DIR)

from config import (
    CLICKHOUSE_IMAGE,
    LOCAL_POSTGIS_IMAGE,
    SCHEMA_VERSION_STEP30,
    V100_COMMIT,
    V100_TAG,
    atomic_write_text,
    box_morton_ranges,
    check_paths_no_alias,
    detect_oom_kill,
    docker_cap_flags,
    nearest_rank_percentiles,
    parse_cgroup_v2,
    parse_mem_cap,
    parse_memory_events,
    parse_proc_status,
    parse_proc_status_multi,
    validate_summary_json,
    verify_parity,
)
from engines import (
    ROOT,
    _copy_into_volume,
    _load_tile_rules,
    _next_tmp_name,
    _wait_http_in_net,
    bench_labels,
    cleanup_run_resources,
    compute_bench_fingerprint,
    compute_v2_src_fingerprint,
    create_internal_network,
    create_volume,
    docker_version,
    ensure_images,
    evict_volume_paths,
    image_digest,
    new_run_id,
    read_all_matching_proc_status,
    read_container_cgroup_and_proc,
    remove_container,
    remove_network,
    remove_volume,
    ro_file_mount,
    run_cmd,
    start_client_container,
)
from queries import ensure_raw_oracle_bin, sha256_shuffle, validate_manifest


def _git_info():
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


def _inspect_oom_killed(cname):
    r = run_cmd(["docker", "inspect", "-f", "{{.State.OOMKilled}}", cname], check=False, timeout=10)
    return r.returncode == 0 and r.stdout.decode("utf-8", errors="replace").strip().lower() == "true"


def _read_cgroup_anon(cname):
    r = run_cmd(
        ["docker", "exec", cname, "sh", "-c",
         "awk '$1==\"anon\"{print $2}' /sys/fs/cgroup/memory.stat 2>/dev/null || echo 0"],
        check=False, timeout=5,
    )
    if r.returncode != 0:
        return 0
    try:
        return int(r.stdout.decode("utf-8", errors="replace").strip() or "0")
    except ValueError:
        return 0


def _read_container_ev(cname):
    r = run_cmd(
        ["docker", "exec", cname, "sh", "-c", "cat /sys/fs/cgroup/memory.events 2>/dev/null || true"],
        check=False, timeout=5,
    )
    return parse_memory_events(r.stdout.decode("utf-8", errors="replace")) if r.returncode == 0 else parse_memory_events("")


def _dir_du_bytes(cname, path):
    r = run_cmd(["docker", "exec", cname, "du", "-sb", path], check=False, timeout=15)
    if r.returncode != 0:
        return 0
    try:
        return int(r.stdout.decode("utf-8", errors="replace").split()[0])
    except (ValueError, IndexError):
        return 0


def run_build_4g(
    pts_paths,
    out_gpt2_host,
    time_step,
    dataset_label,
    mem_arg="1536M",
    cap_spec="4g",
    cpus=4,
    engine="gpstiles_v2",
    rebuild_v2=False,
):
    """Builds a timed .gpt2 file strictly inside a --memory=4g --memory-swap=4g --cpus=4
    cgroup v2 Linux Docker container on container-local ext4, sampling anon RSS & VmHWM,
    verifying oom_kill == 0, running `gpstiles verify` inside the same 4 GiB cap, and copying
    the verified .gpt2 back to out_gpt2_host."""
    cap_bytes = parse_mem_cap(cap_spec)
    images, digests = ensure_images({engine, "gpstiles_v2"}, rebuild_v2=rebuild_v2)
    eng_img = images[engine]
    v2_img = images["gpstiles_v2"]
    run_id = new_run_id()
    vol = f"gpstiles-b4g-vol-{run_id}"
    cname = f"gpstiles-b4g-{engine}-{run_id}"
    v_cname = f"gpstiles-b4g-ver-{run_id}"
    pts_list = [pathlib.Path(p).resolve() for p in pts_paths]
    if not pts_list:
        raise ValueError("pts_paths cannot be empty")
    check_paths_no_alias([("--out-gpt2", out_gpt2_host)], [("--pts", str(p)) for p in pts_list])

    # Mount each distinct input parent directory read-only at /in/d<k> (never commonpath -> /!).
    parent_to_idx = {}
    in_mounts = []
    rel_pts = []
    for p in pts_list:
        par = p.parent
        par_s = str(par)
        if "," in par_s or "\n" in par_s:
            raise ValueError(f"unsupported bind-mount character in path: {par_s!r}")
        if par not in parent_to_idx:
            idx = len(parent_to_idx)
            parent_to_idx[par] = idx
            in_mounts.extend(["--mount", f"type=bind,source={par_s},target=/in/d{idx},readonly"])
        rel_pts.append(f"/in/d{parent_to_idx[par]}/{p.name}")

    remove_container(cname)
    remove_container(v_cname)
    remove_volume(vol)
    create_volume(vol, run_id)
    try:
        # Run sleep-wrapper container so cgroup stays inspectable right after gpstiles build exits!
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=4096),
            *in_mounts,
            "--mount", f"type=volume,source={vol},target=/vol",
            "--entrypoint", "sleep",
            eng_img, "86400",
        ], timeout=60, container_on_timeout=cname)
        cg0, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg0["memory_max_bytes"] != cap_bytes or cg0["swap_max_bytes"] != 0:
            raise RuntimeError(f"build_4g cgroup mismatch: {cg0}")
        ev0 = _read_container_ev(cname)

        run_cmd(["docker", "exec", cname, "mkdir", "-p", "/vol/tmp"], timeout=15)

        # Single lightweight in-container monitor polling at 20 Hz (0.05s) without repeated docker exec spawns.
        py_build = r"""
import json, os, pathlib, resource, subprocess, sys, time
cmd = json.loads(sys.stdin.read())
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
anon_pk = hwm_pk = rss_anon_pk = tmp_pk = 0
t0 = time.monotonic()

def sample():
    global anon_pk, hwm_pk, rss_anon_pk, tmp_pk
    try:
        for ln in pathlib.Path("/sys/fs/cgroup/memory.stat").read_text().splitlines():
            if ln.startswith("anon "):
                v = int(ln.split()[1])
                if v > anon_pk:
                    anon_pk = v
                break
    except OSError:
        pass
    try:
        st = pathlib.Path(f"/proc/{p.pid}/status").read_text()
        for ln in st.splitlines():
            if ln.startswith("VmHWM:"):
                v = int(ln.split()[1]) * 1024
                if v > hwm_pk:
                    hwm_pk = v
            elif ln.startswith("RssAnon:"):
                v = int(ln.split()[1]) * 1024
                if v > rss_anon_pk:
                    rss_anon_pk = v
    except OSError:
        pass
    try:
        # Measure both named and unlinked open scratch files under /vol/tmp via /proc/<pid>/fd
        seen_ino = set()
        tb = 0
        for f in pathlib.Path("/vol/tmp").iterdir():
            if f.is_file():
                s = f.stat()
                seen_ino.add(s.st_ino)
                tb += s.st_size
        fd_dir = pathlib.Path(f"/proc/{p.pid}/fd")
        for fd_e in fd_dir.iterdir():
            try:
                tgt = os.readlink(fd_e)
                if "/vol/tmp/" in tgt:
                    s = os.stat(fd_e)
                    if s.st_ino not in seen_ino:
                        seen_ino.add(s.st_ino)
                        tb += s.st_size
            except OSError:
                pass
        if tb > tmp_pk:
            tmp_pk = tb
    except OSError:
        pass

while p.poll() is None:
    sample()
    time.sleep(0.05)
sample()
out_b, err_b = p.communicate()
ru_hwm = int(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss) * 1024
if ru_hwm > hwm_pk:
    hwm_pk = ru_hwm
elapsed = time.monotonic() - t0
print(json.dumps({
    "rc": p.returncode,
    "elapsed": elapsed,
    "stdout": out_b.decode("utf-8", errors="replace").strip(),
    "stderr": err_b.decode("utf-8", errors="replace").strip(),
    "anon_bytes": anon_pk,
    "vm_hwm_bytes": hwm_pk,
    "rss_anon_bytes": rss_anon_pk,
    "tmp_bytes": tmp_pk,
}))
"""
        build_cmd = [
            "/usr/local/bin/gpstiles", "build",
            "--mem", mem_arg,
            "--tmp", "/vol/tmp",
            "--time-step", str(int(time_step)),
            "-o", "/vol/out.gpt2",
            *rel_pts,
        ]
        rb = subprocess.run(
            ["docker", "exec", "-i", cname, "python3", "-I", "-B", "-c", py_build],
            input=json.dumps(build_cmd).encode("utf-8"),
            capture_output=True, timeout=7200,
        )
        ev1 = _read_container_ev(cname)
        cg1, _ = read_container_cgroup_and_proc(cname, pid=1)
        if rb.returncode == 0 and rb.stdout.strip():
            bres = json.loads(rb.stdout.decode("utf-8"))
            b_rc = int(bres["rc"])
            elapsed = float(bres["elapsed"])
            build_stdout = bres["stdout"]
            build_stderr = bres["stderr"]
            peaks = {
                "anon_bytes": int(bres["anon_bytes"]),
                "vm_hwm_bytes": int(bres["vm_hwm_bytes"]),
                "rss_anon_bytes": int(bres["rss_anon_bytes"]),
                "tmp_bytes": int(bres["tmp_bytes"]),
            }
        else:
            b_rc = rb.returncode or 1
            elapsed = 0.0
            build_stdout = ""
            build_stderr = rb.stderr.decode("utf-8", errors="replace").strip()
            peaks = {"anon_bytes": 0, "vm_hwm_bytes": 0, "rss_anon_bytes": 0, "tmp_bytes": 0}

        oom = detect_oom_kill(ev0, ev1, b_rc, _inspect_oom_killed(cname))
        oom_cnt = max(ev1["oom_kill"] - ev0["oom_kill"], 1 if oom else 0)
        if oom or b_rc != 0:
            return {
                "suite": "build_4g",
                "engine": engine,
                "bench_sha": compute_bench_fingerprint(),
                "dataset": dataset_label,
                "cap_bytes": cap_bytes,
                "swap_bytes": 0,
                "mem_arg": mem_arg,
                "time_step": int(time_step),
                "status": "oom_killed" if oom else "error",
                "returncode": b_rc,
                "elapsed_sec": round(elapsed, 2),
                "memory_peak_bytes": cg1["memory_peak_bytes"] if cg1 else 0,
                "anon_peak_bytes": peaks["anon_bytes"],
                "vm_hwm_bytes": peaks["vm_hwm_bytes"],
                "oom_kill_count": oom_cnt,
                "stderr_tail": build_stderr[-400:],
            }

        sz_r = run_cmd(["docker", "exec", cname, "stat", "-c", "%s", "/vol/out.gpt2"], timeout=15)
        out_bytes = int(sz_r.stdout.decode("utf-8").strip())
        # Verify zero leftover temp files in /vol/tmp
        tmp_left = run_cmd(["docker", "exec", cname, "sh", "-c", "ls -A /vol/tmp | wc -l"], timeout=15)
        if int(tmp_left.stdout.decode("utf-8").strip()) != 0:
            raise RuntimeError("gpstiles build left scratch files in /vol/tmp")
        remove_container(cname)

        # Verify built .gpt2 strictly inside a fresh 4 GiB (swap=0) container via Stage 7 `gpstiles verify`!
        run_cmd([
            "docker", "run", "-d", "--name", v_cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none", harden=True, pids_limit=256),
            "--mount", f"type=volume,source={vol},target=/vol,readonly",
            "--entrypoint", "sleep",
            v2_img, "86400",
        ], timeout=60, container_on_timeout=v_cname)
        cg_v0, _ = read_container_cgroup_and_proc(v_cname, pid=1)
        if cg_v0["memory_max_bytes"] != cap_bytes or cg_v0["swap_max_bytes"] != 0:
            raise RuntimeError(f"build_4g verify cgroup mismatch: {cg_v0}")
        tv0 = time.monotonic()
        rv = run_cmd(["docker", "exec", v_cname, "/usr/local/bin/gpstiles", "verify", "/vol/out.gpt2"], timeout=1800)
        verify_sec = time.monotonic() - tv0
        verify_line = rv.stdout.decode("utf-8", errors="replace").strip()
        if "checksums=verified" not in verify_line:
            raise RuntimeError(f"verify failed on built .gpt2: {verify_line}")
        cg_v, _ = read_container_cgroup_and_proc(v_cname, pid=1)
        remove_container(v_cname)

        # Copy verified .gpt2 back to host cleanly via exclusive temp file -> atomic os.replace
        out_host = pathlib.Path(out_gpt2_host).resolve()
        if "," in str(out_host.parent) or "\n" in str(out_host.parent):
            raise ValueError(f"unsupported bind-mount character in output path: {out_host.parent!r}")
        out_host.parent.mkdir(parents=True, exist_ok=True)
        fd_tmp, tmp_name = tempfile.mkstemp(prefix=f".{out_host.name}.", suffix=".tmp", dir=str(out_host.parent))
        os.close(fd_tmp)
        tmp_host = pathlib.Path(tmp_name)
        cp_cname = _next_tmp_name(run_id, "cpout")
        try:
            run_cmd([
                "docker", "run", "--rm", "--name", cp_cname, *bench_labels(run_id),
                "--network", "none",
                "--mount", f"type=volume,source={vol},target=/vol,readonly",
                "--mount", f"type=bind,source={out_host.parent},target=/host_out",
                "--entrypoint", "cp",
                v2_img, "/vol/out.gpt2", f"/host_out/{tmp_host.name}",
            ], timeout=600, container_on_timeout=cp_cname)
            os.chmod(tmp_host, 0o644)
            os.replace(tmp_host, out_host)
        finally:
            if tmp_host.exists():
                tmp_host.unlink()

        try:
            rel_out = str(out_host.relative_to(ROOT))
        except ValueError:
            rel_out = out_host.name
        return {
            "suite": "build_4g",
            "engine": engine,
            "bench_sha": compute_bench_fingerprint(),
            "image_digest": image_digest(eng_img),
            "dataset": dataset_label,
            "cap_bytes": cap_bytes,
            "swap_bytes": 0,
            "mem_arg": mem_arg,
            "time_step": int(time_step),
            "status": "ok",
            "disk_bytes": out_bytes,
            "elapsed_sec": round(elapsed, 2),
            "memory_peak_bytes": cg1["memory_peak_bytes"],
            "memory_peak_note": "includes reclaimable Linux page cache",
            "anon_peak_bytes": peaks["anon_bytes"],
            "vm_hwm_bytes": peaks["vm_hwm_bytes"],
            "rss_anon_bytes": peaks["rss_anon_bytes"],
            "tmp_peak_bytes": peaks["tmp_bytes"],
            "io_rbytes": cg1["io_rbytes"],
            "io_wbytes": cg1["io_wbytes"],
            "oom_kill_count": oom_cnt,
            "build_stdout": build_stdout,
            "verify_sec": round(verify_sec, 2),
            "verify_line": verify_line,
            "verify_memory_peak_bytes": cg_v["memory_peak_bytes"] if cg_v else 0,
            "out_host_path": rel_out,
        }
    finally:
        remove_container(cname)
        remove_container(v_cname)
        remove_volume(vol)
        cleanup_run_resources(run_id)


def _verify_tile_pixels_against_oracle(url_host, url_port, ds_id, manifest, pixels_bin_path, max_pixels_by_zoom, client_cname, run_tag):
    """Fetches all 18 pixel_oracle timed tiles from gpstiles serve inside Docker, verifies exact
    X-Points == expected_count AND 65,536/65,536 exact RGBA pixel equality against raw-oracle grid."""
    tile_rules = _load_tile_rules()
    raw_pix = pathlib.Path(pixels_bin_path).read_bytes()
    tqs = manifest["tile_queries"]
    assert len(raw_pix) == len(tqs) * 65536 * 8

    # Fetch all 18 tiles in one python exec inside the sibling client container
    reqs = [
        {
            "id": t["id"],
            "path": f"/tiles/{ds_id}/{t['z']}/{t['x']}/{t['y']}.png?t0={int(t['gpstiles_t0'])}&t1={int(t['gpstiles_t1'])}",
        }
        for t in tqs
    ]
    py = (
        "import base64, http.client, json; "
        f"host={url_host!r}; port={int(url_port)}; reqs={reqs!r}\n"
        "c = http.client.HTTPConnection(host, port, timeout=180)\n"
        "out = []\n"
        "for rq in reqs:\n"
        "  c.request('GET', rq['path'], headers={'Host':'127.0.0.1'})\n"
        "  r = c.getresponse(); b = r.read()\n"
        "  if r.status != 200: raise RuntimeError(f'tile {rq[\"id\"]} HTTP {r.status}: {b[:120]!r}')\n"
        "  out.append({'id': rq['id'], 'xp': int(r.getheader('X-Points')), 'png_b64': base64.b64encode(b).decode()})\n"
        "c.close()\n"
        "print(json.dumps(out))\n"
    )
    r = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py], timeout=1800)
    got_list = json.loads(r.stdout.decode("utf-8"))

    verified = 0
    mismatches = 0
    if len(got_list) != len(tqs):
        raise RuntimeError(f"{run_tag} tile count mismatch: got={len(got_list)} want={len(tqs)}")
    for ti, (t, got) in enumerate(zip(tqs, got_list)):
        assert got["id"] == t["id"]
        if got["xp"] != int(t["expected_count"]):
            raise RuntimeError(f"{run_tag} tile {t['id']} X-Points mismatch: got={got['xp']} want={t['expected_count']}")
        chunk = raw_pix[ti * 65536 * 8:(ti + 1) * 65536 * 8]
        want_grid_sha = t.get("pixel_grid_sha256")
        if not isinstance(want_grid_sha, str) or len(want_grid_sha) != 64:
            raise RuntimeError(f"{run_tag} tile {t['id']} missing 64-hex pixel_grid_sha256 in manifest")
        got_grid_sha = hashlib.sha256(chunk).hexdigest()
        if got_grid_sha != want_grid_sha:
            raise RuntimeError(f"{run_tag} tile {t['id']} pixels.bin SHA-256 mismatch: got={got_grid_sha} want={want_grid_sha}")
        arr = array.array("Q")
        arr.frombytes(chunk)
        max_px = int(max_pixels_by_zoom[int(t["z"])])
        tile_max_px = max(arr) if arr else 0
        if tile_max_px > max_px:
            raise RuntimeError(f"{run_tag} tile {t['id']} raw pixel max {tile_max_px} exceeds file zoom max {max_px}")
        png_bytes = base64.b64decode(got["png_b64"])
        w, h, rows = tile_rules.decode_png(png_bytes)
        if (w, h) != (256, 256):
            raise RuntimeError(f"{run_tag} tile {t['id']} bad dims {(w, h)}")
        for py_i in range(256):
            row = rows[py_i]
            base = py_i * 256
            for px_i in range(256):
                want_rgba = tile_rules.color(arr[base + px_i], max_px)
                if row[px_i] != want_rgba:
                    mismatches += 1
                    raise RuntimeError(
                        f"{run_tag} tile {t['id']} pixel ({px_i},{py_i}) mismatch: "
                        f"got={row[px_i]} want={want_rgba} cnt={arr[base + px_i]} max={max_px}"
                    )
        verified += 1
    return {"tiles_verified": verified, "tiles_total": len(tqs), "pixels_checked": verified * 65536, "pixel_mismatches": mismatches}


def _summarize_heldout_classes(manifest, warm_by_id, cold_by_id, status_by_id):
    """Builds per-class + aggregate nearest-rank percentiles and censoring counts."""
    by_class = {}
    all_warm = []
    all_cold = []
    all_censored_w = 0
    all_censored_c = 0
    for cname in manifest["classes"]:
        qs = [q for q in manifest["queries"] if q["class"] == cname]
        w_vals = []
        c_vals = []
        w_cens = 0
        c_cens = 0
        for q in qs:
            qid = q["id"]
            st_w = status_by_id.get(("w", qid), "ok")
            if st_w == "ok" and qid in warm_by_id:
                w_vals.append(warm_by_id[qid])
                all_warm.append(warm_by_id[qid])
            else:
                w_cens += 1
                all_censored_w += 1
            if q.get("cold_sample"):
                st_c = status_by_id.get(("c", qid), "ok")
                if st_c == "ok" and qid in cold_by_id:
                    c_vals.append(cold_by_id[qid])
                    all_cold.append(cold_by_id[qid])
                else:
                    c_cens += 1
                    all_censored_c += 1
        by_class[cname] = {
            "n_boxes": len(qs),
            "warm_ok": len(w_vals),
            "warm_censored": w_cens,
            "warm_ms": nearest_rank_percentiles(w_vals) if w_vals else None,
            "cold_ok": len(c_vals),
            "cold_censored": c_cens,
            "cold_ms": nearest_rank_percentiles(c_vals) if c_vals else None,
        }
    return {
        "by_class": by_class,
        "aggregate_warm_ok": len(all_warm),
        "aggregate_warm_censored": all_censored_w,
        "aggregate_warm_ms": nearest_rank_percentiles(all_warm) if all_warm else None,
        "aggregate_cold_ok": len(all_cold),
        "aggregate_cold_censored": all_censored_c,
        "aggregate_cold_ms": nearest_rank_percentiles(all_cold) if all_cold else None,
    }


def _heldout_terminal_status(summary, status_by_id, manifest):
    """Returns 'ok' ONLY when 100% of warm and cold queries across every class completed cleanly;
    otherwise returns the most specific failure status without masking partial censoring/timeouts."""
    want_warm = len(manifest["classes"]) * int(manifest["per_class"])
    want_cold = len(manifest["classes"]) * int(manifest["cold_per_class"])
    if (
        summary["aggregate_warm_ok"] == want_warm
        and summary["aggregate_cold_ok"] == want_cold
        and summary["aggregate_warm_censored"] == 0
        and summary["aggregate_cold_censored"] == 0
    ):
        return "ok"
    non_ok = [v for v in status_by_id.values() if v != "ok"]
    for st in ("oom_killed", "memory_limit", "query_timeout", "censored", "error"):
        if st in non_ok:
            return st
    return "query_timeout"


def run_heldout_gpstiles(
    engine,
    gpt2_host_path,
    manifest,
    pixels_bin_path,
    cap_spec,
    cpus,
    run_id,
    v2_img,
    eng_img,
    cache_mib=64,
    warm_timeout=60,
    cold_timeout=180,
):
    """Runs Step 30 held-out suite on gpstiles_v2 (with --cache-mib) or gpstiles_v100 (no cache flag)."""
    cap_bytes = parse_mem_cap(cap_spec)
    g2_path = pathlib.Path(gpt2_host_path).resolve()
    file_bytes = g2_path.stat().st_size
    ds_id = "ds_timed"
    gpt2_name = f"{ds_id}.gpt2"
    vol = f"gpstiles-s30-{engine}-c{cache_mib}-vol-{run_id}"
    net = f"gpstiles-s30-{engine}-c{cache_mib}-net-{run_id}"
    cname = f"gpstiles-s30-{engine}-c{cache_mib}-{run_id}"
    pcname = f"gpstiles-s30-pix-{engine}-{run_id}"
    client_cname = None

    # Read verified max_pixel_count[0..24] via `gpstiles info`
    r_info = run_cmd([
        "docker", "run", "--rm", *bench_labels(run_id), "--network", "none",
        *ro_file_mount(g2_path, "/in/ds.gpt2"),
        v2_img, "info", "/in/ds.gpt2",
    ], timeout=60)
    max_pixels_by_zoom = None
    for ln in r_info.stdout.decode("utf-8").splitlines():
        if ln.startswith("max_pixel="):
            max_pixels_by_zoom = [int(x) for x in ln.split("=", 1)[1].split(",")]
    assert max_pixels_by_zoom and len(max_pixels_by_zoom) == 25

    remove_container(cname)
    remove_container(pcname)
    remove_network(net)
    remove_volume(vol)
    create_volume(vol, run_id)
    create_internal_network(net, run_id)

    def serve_args():
        args = ["serve", "--host", "0.0.0.0", "--port", "8080", "--timeout", str(max(60, int(cold_timeout)))]
        if engine == "gpstiles_v2":
            args.extend(["--cache-mib", str(int(cache_mib))])
        args.append(f"/vol/{gpt2_name}")
        return args

    try:
        _copy_into_volume(vol, {g2_path: gpt2_name}, run_id, v2_img)
        client_cname = start_client_container(net, run_id, v2_img)

        # 1. Separate pixel-oracle verification container (destroyed before count benchmark!)
        run_cmd([
            "docker", "run", "-d", "--name", pcname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net, harden=True, pids_limit=4096),
            "--mount", f"type=volume,source={vol},target=/vol,readonly",
            eng_img, *serve_args(),
        ], timeout=60, container_on_timeout=pcname)
        _wait_http_in_net(client_cname, pcname, 8080, path="/api/datasets", timeout_s=60.0)
        pix_res = _verify_tile_pixels_against_oracle(
            pcname, 8080, ds_id, manifest, pixels_bin_path, max_pixels_by_zoom, client_cname, f"{engine}-c{cache_mib}"
        )
        remove_container(pcname)

        # Evict 100% of staged/pixel-check file pages BEFORE starting the measured warm container
        # so NO file page charged outside cname's 4 GiB cgroup can warm-hit or understate memory.peak!
        ev_pre = evict_volume_paths(vol, [gpt2_name], run_id, v2_img, max_resident_pct=0.0)
        if int(ev_pre["resident_pages"]) != 0 or int(ev_pre["total_pages"]) <= 0:
            raise RuntimeError(f"{engine} pre-warm eviction failed: {ev_pre}")

        # 2. Fresh query container for warm cross-box pass (600 shuffled held-out boxes + 20 controls)
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net, harden=True, pids_limit=4096),
            "--mount", f"type=volume,source={vol},target=/vol,readonly",
            eng_img, *serve_args(),
        ], timeout=60, container_on_timeout=cname)
        _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=60.0)
        cg0, _ = read_container_cgroup_and_proc(cname, pid=1)
        if cg0["memory_max_bytes"] != cap_bytes or cg0["swap_max_bytes"] != 0:
            raise RuntimeError(f"{engine} cgroup mismatch: {cg0}")
        ev0 = _read_container_ev(cname)

        ctrl_qs = [q for q in manifest["queries"] if q["class"] in manifest["control_classes"]]
        main_qs = sha256_shuffle(
            [q for q in manifest["queries"] if q["class"] in manifest["classes"]],
            manifest["seed"],
            f"warm_order_{manifest['dataset']}",
        )

        # Build compact payload for in-container keep-alive client (avoids 600 docker exec overheads!)
        warm_spec = {
            "host": cname,
            "port": 8080,
            "ds_id": ds_id,
            "warm_timeout": int(warm_timeout),
            "ctrl": [
                {"id": q["id"], "cls": q["class"], "bbox": f"{q['west']},{q['south']},{q['east']},{q['north']}",
                 "t0": int(q["gpstiles_t0"]), "t1": int(q["gpstiles_t1"]), "exp": int(q["expected_count"])}
                for q in ctrl_qs
            ],
            "main": [
                {"id": q["id"], "cls": q["class"], "bbox": f"{q['west']},{q['south']},{q['east']},{q['north']}",
                 "t0": int(q["gpstiles_t0"]), "t1": int(q["gpstiles_t1"]), "exp": int(q["expected_count"])}
                for q in main_qs
            ],
        }
        py_warm = r"""
import http.client, json, socket, sys, time
spec = json.loads(sys.stdin.read())
host, port, ds, to = spec["host"], spec["port"], spec["ds_id"], spec["warm_timeout"]

def run_one(conn, q):
    url = f"/api/datasets/{ds}/count?bbox={q['bbox']}&t0={q['t0']}&t1={q['t1']}"
    t0 = time.perf_counter()
    conn.request("GET", url, headers={"Host": "127.0.0.1", "Connection": "keep-alive"})
    r = conn.getresponse()
    body = r.read()
    dt = (time.perf_counter() - t0) * 1000.0
    if r.status != 200:
        raise RuntimeError(f"HTTP {r.status} on {q['id']}: {body[:120]!r}")
    cnt = int(json.loads(body)["count"])
    if cnt != q["exp"]:
        raise RuntimeError(f"COUNT MISMATCH on {q['id']}: got={cnt} exp={q['exp']}")
    return dt

conn = http.client.HTTPConnection(host, port, timeout=to)
# Disjoint warm-up on control queries (verifying their exact counts too!)
for q in spec["ctrl"]:
    try:
        run_one(conn, q)
    except (socket.timeout, TimeoutError, http.client.HTTPException):
        conn.close()
        conn = http.client.HTTPConnection(host, port, timeout=to)

warm_ms = {}
status = {}
cls_to = {}
for q in spec["main"]:
    c = q["cls"]
    if cls_to.get(c, 0) >= 10:
        status[q["id"]] = "censored"
        continue
    try:
        ms = run_one(conn, q)
        warm_ms[q["id"]] = ms
        status[q["id"]] = "ok"
    except (socket.timeout, TimeoutError):
        cls_to[c] = cls_to.get(c, 0) + 1
        status[q["id"]] = "query_timeout"
        conn.close()
        conn = http.client.HTTPConnection(host, port, timeout=to)
    except (http.client.HTTPException, OSError):
        status[q["id"]] = "error"
        conn.close()
        conn = http.client.HTTPConnection(host, port, timeout=to)
conn.close()
print(json.dumps({"warm_ms": warm_ms, "status": status}))
"""
        rw = subprocess.run(
            ["docker", "exec", "-i", client_cname, "python3", "-I", "-B", "-c", py_warm],
            input=json.dumps(warm_spec).encode("utf-8"),
            capture_output=True, timeout=7200,
        )
        if rw.returncode != 0:
            raise RuntimeError(f"{engine} warm pass failed: {rw.stderr.decode('utf-8', errors='replace')[-500:]}")
        wres = json.loads(rw.stdout.decode("utf-8"))
        warm_by_id = wres["warm_ms"]
        status_by_id = {("w", k): v for k, v in wres["status"].items()}

        cg_w, ps_w = read_container_cgroup_and_proc(cname, pid=1)
        ev_w = _read_container_ev(cname)
        oom_total = max(0, ev_w["oom_kill"] - ev0["oom_kill"])
        max_peak = cg_w["memory_peak_bytes"]
        max_hwm = ps_w["vm_hwm_bytes"]
        max_anon = ps_w["rss_anon_bytes"]

        # 3. VM-cold pass: first 20 boxes per class (120 distinct cold trials!)
        cold_qs = [q for q in manifest["queries"] if q.get("cold_sample")]
        cold_by_id = {}
        cold_cls_to = {}
        cold_pages_total = 0
        cold_pages_res = 0
        for q in cold_qs:
            c = q["class"]
            qid = q["id"]
            if cold_cls_to.get(c, 0) >= 10:
                status_by_id[("c", qid)] = "censored"
                continue
            # gpstiles serve is 100% read-only and PID 1 has default SIGTERM disposition; kill immediately
            # instead of waiting 10s per trial for Docker's SIGTERM->SIGKILL grace timeout (identical state).
            run_cmd(["docker", "kill", cname], check=False, timeout=30)
            run_cmd(["docker", "wait", cname], check=False, timeout=30)
            evict_volume_paths(vol, [gpt2_name], run_id, v2_img, max_resident_pct=0.0)
            run_cmd(["docker", "start", cname], timeout=30)
            _wait_http_in_net(client_cname, cname, 8080, path="/api/datasets", timeout_s=60.0)
            ev_c0 = _read_container_ev(cname)
            # Evict any metadata pages read at startup so data pages are 0.0% resident
            ev = evict_volume_paths(vol, [gpt2_name], run_id, v2_img, max_resident_pct=0.0)
            cold_pages_total = int(ev["total_pages"])
            cold_pages_res = max(cold_pages_res, int(ev["resident_pages"]))
            url = f"/api/datasets/{ds_id}/count?bbox={q['west']},{q['south']},{q['east']},{q['north']}&t0={int(q['gpstiles_t0'])}&t1={int(q['gpstiles_t1'])}"
            py_c = (
                "import http.client, json, socket, time; "
                f"c=http.client.HTTPConnection({cname!r}, 8080, timeout={int(cold_timeout)}); "
                "t0=time.perf_counter()\n"
                "try:\n"
                f"  c.request('GET', {url!r}, headers={{'Host':'127.0.0.1'}})\n"
                "  r=c.getresponse(); b=r.read(); dt=(time.perf_counter()-t0)*1000.0\n"
                "  if r.status != 200: print(json.dumps({'status':'error','http':r.status}))\n"
                "  else: print(json.dumps({'status':'ok','cnt':int(json.loads(b)['count']),'ms':dt}))\n"
                "except (socket.timeout, TimeoutError):\n"
                "  print(json.dumps({'status':'query_timeout'}))\n"
                "except OSError as exc:\n"
                "  print(json.dumps({'status':'error','err':str(exc)}))\n"
                "finally: c.close()"
            )
            try:
                rc = run_cmd(["docker", "exec", client_cname, "python3", "-I", "-B", "-c", py_c], timeout=int(cold_timeout) + 30)
                cres = json.loads(rc.stdout.decode("utf-8"))
            except subprocess.TimeoutExpired:
                cres = {"status": "query_timeout"}
            if cres["status"] == "ok":
                verify_parity("count", q["expected_count"], cres["cnt"], label=f"{engine} cold {qid}")
                cold_by_id[qid] = cres["ms"]
                status_by_id[("c", qid)] = "ok"
            else:
                oom_c = _inspect_oom_killed(cname)
                if oom_c:
                    oom_total += 1
                    status_by_id[("c", qid)] = "oom_killed"
                else:
                    if cres["status"] == "query_timeout":
                        cold_cls_to[c] = cold_cls_to.get(c, 0) + 1
                    status_by_id[("c", qid)] = cres["status"]
            ev_c1 = _read_container_ev(cname)
            oom_total += max(0, ev_c1["oom_kill"] - ev_c0["oom_kill"])
            cg_i, ps_i = read_container_cgroup_and_proc(cname, pid=1)
            if cg_i and cg_i["memory_peak_bytes"] > max_peak:
                max_peak = cg_i["memory_peak_bytes"]
            if ps_i and ps_i["vm_hwm_bytes"] > max_hwm:
                max_hwm = ps_i["vm_hwm_bytes"]
            if ps_i and ps_i["rss_anon_bytes"] > max_anon:
                max_anon = ps_i["rss_anon_bytes"]

        summary = _summarize_heldout_classes(manifest, warm_by_id, cold_by_id, status_by_id)
        term_st = "oom_killed" if oom_total > 0 else _heldout_terminal_status(summary, status_by_id, manifest)
        return {
            "suite": "held_out",
            "engine": engine,
            "cache_mib": int(cache_mib) if engine == "gpstiles_v2" else 0,
            "image_digest": image_digest(eng_img),
            "dataset": manifest["dataset_label"],
            "manifest_sha256": manifest["manifest_sha256"],
            "oracle_sha256": manifest["oracle_sha256"],
            "cap_bytes": cap_bytes,
            "cpus": int(cpus),
            "swap_bytes": 0,
            "disk_bytes": file_bytes,
            "status": term_st,
            "pre_warm_total_pages": int(ev_pre["total_pages"]),
            "pre_warm_resident_pages": int(ev_pre["resident_pages"]),
            "cold_total_pages": cold_pages_total,
            "cold_resident_pages": cold_pages_res,
            "cold_ms": summary["aggregate_cold_ms"],
            "warm_ms": summary["aggregate_warm_ms"],
            "memory_peak_bytes": max_peak,
            "vm_hwm_bytes": max_hwm,
            "rss_anon_bytes": max_anon,
            "oom_kill_count": oom_total,
            "rss_scope": "gpstiles serve PID 1 /proc/1/status",
            "parity": {"kind": "pixels", "ok": (term_st == "ok" and pix_res["pixel_mismatches"] == 0), "count_mismatches": 0, **pix_res},
            "held_out": summary,
        }
    finally:
        if client_cname:
            remove_container(client_cname)
        remove_container(pcname)
        remove_container(cname)
        remove_network(net)
        remove_volume(vol)


def run_heldout_clickhouse(
    eng_name,
    pts_paths,
    manifest,
    cap_spec,
    cpus,
    run_id,
    v2_img,
    ingest_timeout=3600,
    warm_timeout=60,
    cold_timeout=180,
):
    """Runs Step 30 held-out suite on clickhouse_morton or clickhouse_time under strict 4 GiB (swap=0)
    with fair RowBinary streaming ingest, external sort/group-by enabled, and honest OOM/memory_limit/timeout handling."""
    cap_bytes = parse_mem_cap(cap_spec)
    max_mem = int(cap_bytes * 0.75)
    ext_sort = int(cap_bytes * 0.375)
    table_name = "bench.pts_morton" if eng_name == "clickhouse_morton" else "bench.pts_time"
    order_by = "morton" if eng_name == "clickhouse_morton" else "(ts, morton)"
    use_morton = eng_name == "clickhouse_morton"

    ch_user = "bench"
    ch_pass = secrets.token_hex(16)
    net = f"gpstiles-s30-{eng_name}-net-{run_id}"
    vol = f"gpstiles-s30-{eng_name}-vol-{run_id}"
    ing_c = f"gpstiles-s30-{eng_name}-ing-{run_id}"
    q_c = f"gpstiles-s30-{eng_name}-q-{run_id}"
    client_c = None
    oracle_bin = ensure_raw_oracle_bin()

    remove_container(ing_c)
    remove_container(q_c)
    remove_network(net)
    remove_volume(vol)
    create_volume(vol, run_id)
    create_internal_network(net, run_id)

    def _start_ch(cname, do_not_chown=False):
        remove_container(cname)
        extra_env = ["-e", "CLICKHOUSE_DO_NOT_CHOWN=1"] if do_not_chown else []
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network=net),
            "--pids-limit=4096",
            "-e", "CLICKHOUSE_DB=bench",
            "-e", f"CLICKHOUSE_USER={ch_user}",
            "-e", f"CLICKHOUSE_PASSWORD={ch_pass}",
            *extra_env,
            "--mount", f"type=volume,source={vol},target=/var/lib/clickhouse",
            CLICKHOUSE_IMAGE,
        ], timeout=60, container_on_timeout=cname)
        _wait_http_in_net(
            client_c, cname, 8123, path="/ping",
            headers={"X-ClickHouse-User": ch_user, "X-ClickHouse-Key": ch_pass},
            timeout_s=180.0,
        )

    def _ch_sql(cname, sql, timeout_s=600):
        params = {
            "use_query_cache": "0",
            "max_memory_usage": str(max_mem),
            "max_bytes_before_external_sort": str(ext_sort),
            "max_bytes_before_external_group_by": str(ext_sort),
            "max_threads": str(int(cpus)),
        }
        py = (
            "import http.client, json, os, time, urllib.parse; "
            f"host={cname!r}; qs=urllib.parse.urlencode({params!r}); sql={sql!r}; "
            f"hdrs={{'Host':host,'X-ClickHouse-User':{ch_user!r},'X-ClickHouse-Key':os.environ['CH_PASS']}}; "
            f"c=http.client.HTTPConnection(host, 8123, timeout={int(timeout_s)}); "
            "t0=time.perf_counter(); c.request('POST', '/?'+qs, body=sql.encode('utf-8'), headers=hdrs); "
            "r=c.getresponse(); b=r.read().decode('utf-8','replace').strip(); dt=(time.perf_counter()-t0)*1000.0; "
            "c.close(); print(json.dumps({'status':r.status,'body':b,'ms':dt}))"
        )
        r = run_cmd(
            ["docker", "exec", "-e", f"CH_PASS={ch_pass}", client_c, "python3", "-I", "-B", "-c", py],
            check=False, timeout=timeout_s + 30, redact=[ch_pass],
        )
        if r.returncode != 0:
            return None, r.stderr.decode("utf-8", errors="replace"), 0.0
        res = json.loads(r.stdout.decode("utf-8"))
        return res["status"], res["body"], res["ms"]

    try:
        client_c = start_client_container(net, run_id, v2_img)
        _start_ch(ing_c)
        cg0, _ = read_container_cgroup_and_proc(ing_c, pid=1)
        if cg0["memory_max_bytes"] != cap_bytes or cg0["swap_max_bytes"] != 0:
            raise RuntimeError(f"{eng_name} ingest cgroup mismatch: {cg0}")
        ev0 = _read_container_ev(ing_c)
        st_v, ch_ver, _ = _ch_sql(ing_c, "SELECT version()")
        if st_v != 200:
            raise RuntimeError(f"{eng_name} version failed: {ch_ver}")
        _ch_sql(ing_c, "CREATE DATABASE IF NOT EXISTS bench")
        st_c, b_c, _ = _ch_sql(ing_c, f"CREATE TABLE {table_name} (x UInt32, y UInt32, morton UInt64, ts Int64) ENGINE = MergeTree() ORDER BY {order_by}")
        if st_c != 200:
            raise RuntimeError(f"{eng_name} CREATE TABLE failed: {b_c}")

        # Stream RowBinary (24 B/row) straight from verified .pts files into clickhouse-client stdin!
        t_ing0 = time.monotonic()
        with tempfile.TemporaryFile() as conv_err_f:
            p_conv = subprocess.Popen([oracle_bin, "pts2bin", "--format", "rowbinary", *[str(p) for p in pts_paths]],
                                      stdout=subprocess.PIPE, stderr=conv_err_f)
            p_ins = subprocess.Popen([
                "docker", "exec", "-i", "-e", f"CH_PASS={ch_pass}", ing_c, "sh", "-c",
                f"clickhouse-client --user {ch_user} --password \"$CH_PASS\" "
                f"--max_memory_usage={max_mem} --max_bytes_before_external_sort={ext_sort} "
                f"--max_insert_block_size=1048576 --max_threads={int(cpus)} "
                f"--query='INSERT INTO {table_name} FORMAT RowBinary'"
            ], stdin=p_conv.stdout, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            p_conv.stdout.close()
            ing_timed_out = False
            try:
                _, ins_err_b = p_ins.communicate(timeout=ingest_timeout)
                p_conv.wait(timeout=60)
            except subprocess.TimeoutExpired:
                ing_timed_out = True
                p_ins.kill()
                p_conv.kill()
                _, ins_err_b = p_ins.communicate()
                p_conv.wait()
            conv_err_f.seek(0)
            conv_err_b = conv_err_f.read()

        ins_err = ins_err_b.decode("utf-8", errors="replace").strip()
        ev1 = _read_container_ev(ing_c)
        cg_ing, _ = read_container_cgroup_and_proc(ing_c, pid=1)
        oom = detect_oom_kill(ev0, ev1, p_ins.returncode or 0, _inspect_oom_killed(ing_c))
        if ing_timed_out or oom or p_ins.returncode != 0 or p_conv.returncode != 0:
            is_mem_lim = ("MEMORY_LIMIT_EXCEEDED" in ins_err) or ("Code: 241" in ins_err)
            st_fail = "oom_killed" if oom else ("memory_limit" if is_mem_lim else ("ingest_timeout" if ing_timed_out else "error"))
            return {
                "suite": "held_out",
                "engine": eng_name,
                "engine_version": ch_ver,
                "image_digest": image_digest(CLICKHOUSE_IMAGE),
                "dataset": manifest["dataset_label"],
                "manifest_sha256": manifest["manifest_sha256"],
                "cap_bytes": cap_bytes,
                "swap_bytes": 0,
                "status": st_fail,
                "failed_stage": "INSERT RowBinary",
                "elapsed_sec": round(time.monotonic() - t_ing0, 2),
                "memory_peak_bytes": cg_ing["memory_peak_bytes"] if cg_ing else 0,
                "oom_kill_count": ev1["oom_kill"] - ev0["oom_kill"],
                "error": ins_err[-400:] or conv_err_b.decode("utf-8", errors="replace")[-300:],
            }

        # Single monotonic ingest deadline covering INSERT + merge wait + OPTIMIZE FINAL + post-merge drain!
        ingest_deadline = t_ing0 + float(ingest_timeout)
        oom_total = max(0, ev1["oom_kill"] - ev0["oom_kill"])
        failed_stage = None

        def _ch_ingest_fail(st_code, stage_name, err_txt):
            return {
                "suite": "held_out",
                "engine": eng_name,
                "engine_version": ch_ver,
                "image_digest": image_digest(CLICKHOUSE_IMAGE),
                "dataset": manifest["dataset_label"],
                "manifest_sha256": manifest["manifest_sha256"],
                "oracle_sha256": manifest["oracle_sha256"],
                "cap_bytes": cap_bytes,
                "cpus": int(cpus),
                "swap_bytes": 0,
                "status": st_code,
                "failed_stage": stage_name,
                "elapsed_sec": round(time.monotonic() - t_ing0, 2),
                "memory_peak_bytes": cg_ing["memory_peak_bytes"] if cg_ing else 0,
                "oom_kill_count": oom_total,
                "error": str(err_txt)[-400:],
            }

        while time.monotonic() < ingest_deadline:
            st_m, m_cnt, _ = _ch_sql(ing_c, "SELECT count() FROM system.merges", timeout_s=min(30, max(5, int(ingest_deadline - time.monotonic()))))
            if st_m == 200 and m_cnt == "0":
                break
            time.sleep(1.0)
        else:
            return _ch_ingest_fail("ingest_timeout", "pre-optimize merge wait", "exceeded monotonic ingest_timeout")

        rem_t = int(ingest_deadline - time.monotonic())
        if rem_t <= 0:
            return _ch_ingest_fail("ingest_timeout", "OPTIMIZE FINAL", "exceeded monotonic ingest_timeout")
        st_opt, b_opt, _ = _ch_sql(ing_c, f"OPTIMIZE TABLE {table_name} FINAL", timeout_s=min(600, rem_t))
        if st_opt != 200:
            if _inspect_oom_killed(ing_c):
                oom_total += 1
                failed_stage = "OPTIMIZE FINAL"
            elif time.monotonic() >= ingest_deadline:
                return _ch_ingest_fail("ingest_timeout", "OPTIMIZE FINAL", b_opt or "timeout")
            r_run = run_cmd(["docker", "inspect", "-f", "{{.State.Running}}", ing_c], check=False, timeout=10)
            if r_run.stdout.decode("utf-8", errors="replace").strip().lower() != "true":
                run_cmd(["docker", "start", ing_c], timeout=60)
                _wait_http_in_net(
                    client_c, ing_c, 8123, path="/ping",
                    headers={"X-ClickHouse-User": ch_user, "X-ClickHouse-Key": ch_pass},
                    timeout_s=min(180.0, max(10.0, ingest_deadline - time.monotonic())),
                )
        while time.monotonic() < ingest_deadline:
            st_m, m_cnt, _ = _ch_sql(ing_c, "SELECT count() FROM system.merges", timeout_s=min(30, max(5, int(ingest_deadline - time.monotonic()))))
            if st_m == 200 and m_cnt == "0":
                break
            time.sleep(0.5)
        else:
            return _ch_ingest_fail("ingest_timeout", "post-optimize merge wait", "exceeded monotonic ingest_timeout")
        _ch_sql(ing_c, "SYSTEM FLUSH LOGS", timeout_s=min(60, max(5, int(ingest_deadline - time.monotonic()))))
        ev_ing_end = _read_container_ev(ing_c)
        if ev_ing_end["oom_kill"] > ev1["oom_kill"]:
            oom_total += ev_ing_end["oom_kill"] - ev1["oom_kill"]
            if failed_stage is None:
                failed_stage = "ingest/merge"
        ingest_sec = time.monotonic() - t_ing0

        st_cnt, cnt_s, _ = _ch_sql(ing_c, f"SELECT count() FROM {table_name}", timeout_s=120)
        if st_cnt != 200 or int(cnt_s) != int(manifest["raw_valid_count"]):
            raise RuntimeError(f"{eng_name} ingested count mismatch: got={cnt_s} want={manifest['raw_valid_count']}")
        _, disk_s, _ = _ch_sql(
            ing_c,
            f"SELECT sum(bytes_on_disk) FROM system.parts WHERE database='bench' AND table='{table_name.split('.')[1]}' AND active",
            timeout_s=60,
        )
        _, parts_s, _ = _ch_sql(
            ing_c,
            f"SELECT count() FROM system.parts WHERE database='bench' AND table='{table_name.split('.')[1]}' AND active",
            timeout_s=60,
        )
        disk_bytes = int(disk_s)
        active_parts = int(parts_s)
        run_cmd(["docker", "stop", "-t", "30", ing_c], timeout=60)
        remove_container(ing_c)
        # Evict 100% of ingest-cached pages BEFORE launching query-only container!
        ev_pre = evict_volume_paths(vol, "store", run_id, v2_img, is_subdir=True, uid="101", max_resident_pct=0.0)
        if int(ev_pre["resident_pages"]) != 0 or int(ev_pre["total_pages"]) <= 0:
            raise RuntimeError(f"{eng_name} pre-warm eviction failed: {ev_pre}")
        sys.stderr.write(f"[step30] {eng_name}: ingest ok ({ingest_sec:.1f}s, disk={disk_bytes/1024**3:.2f}GiB, parts={active_parts}); starting warm pass\n")
        sys.stderr.flush()

        # Phase 2: Fresh query-only container!
        _start_ch(q_c, do_not_chown=True)
        cg_q0, _ = read_container_cgroup_and_proc(q_c, pid=1)
        if cg_q0["memory_max_bytes"] != cap_bytes or cg_q0["swap_max_bytes"] != 0:
            raise RuntimeError(f"{eng_name} query cgroup mismatch: {cg_q0}")
        ev_q0 = _read_container_ev(q_c)

        def build_sql(q):
            clauses = []
            if use_morton:
                ranges = box_morton_ranges(q["x0"], q["y0"], q["x1"], q["y1"], max_ranges=32)
                m_or = " OR ".join(f"(morton >= {lo} AND morton <= {hi})" for lo, hi in ranges)
                clauses.append(f"({m_or})")
            clauses.append(f"x >= {int(q['x0'])} AND x <= {int(q['x1'])} AND y >= {int(q['y0'])} AND y <= {int(q['y1'])}")
            if q["window"] != "full":
                clauses.append(f"ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}")
            return f"SELECT count() FROM {table_name} WHERE " + " AND ".join(clauses)

        # Capture representative EXPLAIN indexes = 1 granule pruning per class on clickhouse_morton
        granule_pruning = {}
        if use_morton:
            for cname in manifest["classes"]:
                q0 = next(q for q in manifest["queries"] if q["class"] == cname)
                st_e, exp_txt, _ = _ch_sql(q_c, f"EXPLAIN indexes = 1 {build_sql(q0)}", timeout_s=30)
                if st_e == 200:
                    m_gr = re.search(r"Granules:\s*(\d+)/(\d+)", exp_txt)
                    if m_gr:
                        granule_pruning[cname] = {"selected": int(m_gr.group(1)), "total": int(m_gr.group(2))}

        # Warm cross-box pass
        ctrl_qs = [q for q in manifest["queries"] if q["class"] in manifest["control_classes"]]
        main_qs = sha256_shuffle(
            [q for q in manifest["queries"] if q["class"] in manifest["classes"]],
            manifest["seed"],
            f"warm_order_{manifest['dataset']}",
        )
        warm_spec = {
            "host": q_c, "user": ch_user, "warm_timeout": int(warm_timeout),
            "params": {
                "use_query_cache": "0",
                "max_memory_usage": str(max_mem),
                "max_bytes_before_external_sort": str(ext_sort),
                "max_bytes_before_external_group_by": str(ext_sort),
                "max_threads": str(int(cpus)),
            },
            "ctrl": [{"id": q["id"], "cls": q["class"], "sql": build_sql(q), "exp": int(q["expected_count"])} for q in ctrl_qs],
            "main": [{"id": q["id"], "cls": q["class"], "sql": build_sql(q), "exp": int(q["expected_count"])} for q in main_qs],
        }
        py_warm = r"""
import http.client, json, os, socket, sys, time, urllib.parse
spec = json.loads(sys.stdin.read())
host, to = spec["host"], spec["warm_timeout"]
qs = urllib.parse.urlencode(spec["params"])
hdrs = {"Host": host, "Connection": "keep-alive", "X-ClickHouse-User": spec["user"], "X-ClickHouse-Key": os.environ["CH_PASS"]}

def run_one(conn, q):
    t0 = time.perf_counter()
    conn.request("POST", "/?" + qs, body=q["sql"].encode("utf-8"), headers=hdrs)
    r = conn.getresponse()
    b = r.read().decode("utf-8", "replace").strip()
    dt = (time.perf_counter() - t0) * 1000.0
    if r.status != 200:
        if "MEMORY_LIMIT_EXCEEDED" in b or "Code: 241" in b:
            return "memory_limit", dt
        raise RuntimeError(f"CH HTTP {r.status} on {q['id']}: {b[:200]}")
    cnt = int(b)
    if cnt != q["exp"]:
        raise RuntimeError(f"COUNT MISMATCH on {q['id']}: got={cnt} exp={q['exp']}")
    return "ok", dt

conn = http.client.HTTPConnection(host, 8123, timeout=to)
for q in spec["ctrl"]:
    try:
        run_one(conn, q)
    except (socket.timeout, TimeoutError, http.client.HTTPException):
        conn.close()
        conn = http.client.HTTPConnection(host, 8123, timeout=to)

warm_ms = {}
status = {}
cls_to = {}
for q in spec["main"]:
    c = q["cls"]
    if cls_to.get(c, 0) >= 10:
        status[q["id"]] = "censored"
        continue
    try:
        st, ms = run_one(conn, q)
        status[q["id"]] = st
        if st == "ok":
            warm_ms[q["id"]] = ms
        else:
            cls_to[c] = cls_to.get(c, 0) + 1
    except (socket.timeout, TimeoutError):
        cls_to[c] = cls_to.get(c, 0) + 1
        status[q["id"]] = "query_timeout"
        conn.close()
        conn = http.client.HTTPConnection(host, 8123, timeout=to)
    except (http.client.HTTPException, OSError):
        status[q["id"]] = "error"
        conn.close()
        conn = http.client.HTTPConnection(host, 8123, timeout=to)
conn.close()
print(json.dumps({"warm_ms": warm_ms, "status": status}))
"""
        rw = subprocess.run(
            ["docker", "exec", "-i", "-e", f"CH_PASS={ch_pass}", client_c, "python3", "-I", "-B", "-c", py_warm],
            input=json.dumps(warm_spec).encode("utf-8"),
            capture_output=True, timeout=7200,
        )
        if rw.returncode != 0:
            raise RuntimeError(f"{eng_name} warm pass failed: {rw.stderr.decode('utf-8', errors='replace')[-500:]}")
        wres = json.loads(rw.stdout.decode("utf-8"))
        warm_by_id = wres["warm_ms"]
        status_by_id = {("w", k): v for k, v in wres["status"].items()}

        cg_w, _ = read_container_cgroup_and_proc(q_c, pid=1)
        ps_w = read_all_matching_proc_status(q_c, "clickhouse")
        ev_qw = _read_container_ev(q_c)
        oom_total += max(0, ev_qw["oom_kill"] - ev_q0["oom_kill"])
        max_peak = cg_w["memory_peak_bytes"]
        max_hwm = ps_w["vm_hwm_bytes"]
        max_anon = ps_w["rss_anon_bytes"]
        sys.stderr.write(f"[step30] {eng_name}: warm pass ok ({len(warm_by_id)}/600); starting 120 cold trials\n")
        sys.stderr.flush()

        # VM-cold pass: first 20 boxes per class (120 distinct cold trials!)
        cold_qs = [q for q in manifest["queries"] if q.get("cold_sample")]
        cold_by_id = {}
        cold_cls_to = {}
        cold_pages_total = 0
        cold_pages_res = 0
        for ci, q in enumerate(cold_qs, start=1):
            c = q["class"]
            qid = q["id"]
            if cold_cls_to.get(c, 0) >= 10:
                status_by_id[("c", qid)] = "censored"
                continue
            run_cmd(["docker", "stop", "-t", "30", q_c], timeout=60)
            ev = evict_volume_paths(vol, "store", run_id, v2_img, is_subdir=True, uid="101", max_resident_pct=0.0)
            cold_pages_total = int(ev["total_pages"])
            cold_pages_res = max(cold_pages_res, int(ev["resident_pages"]))
            run_cmd(["docker", "start", q_c], timeout=60)
            try:
                _wait_http_in_net(
                    client_c, q_c, 8123, path="/ping",
                    headers={"X-ClickHouse-User": ch_user, "X-ClickHouse-Key": ch_pass},
                    timeout_s=180.0,
                )
            except RuntimeError as exc:
                oom_boot = _inspect_oom_killed(q_c)
                rlog = run_cmd(["docker", "logs", "--tail", "30", q_c], check=False, timeout=15)
                tail = rlog.stdout.decode("utf-8", errors="replace") + rlog.stderr.decode("utf-8", errors="replace")
                if oom_boot:
                    oom_total += 1
                    sys.stderr.write(f"[step30] {eng_name}: OOMKilled on cold boot {ci}/120 ({qid})\n")
                    sys.stderr.flush()
                    return {
                        "suite": "held_out",
                        "engine": eng_name,
                        "engine_version": ch_ver,
                        "image_digest": image_digest(CLICKHOUSE_IMAGE),
                        "dataset": manifest["dataset_label"],
                        "manifest_sha256": manifest["manifest_sha256"],
                        "oracle_sha256": manifest.get("oracle_sha256"),
                        "cap_bytes": cap_bytes,
                        "cpus": int(cpus),
                        "swap_bytes": 0,
                        "disk_bytes": disk_bytes,
                        "ingest_sec": round(ingest_sec, 2),
                        "status": "oom_killed",
                        "oom_kill_count": oom_total,
                        "memory_peak_bytes": max(max_peak, cap_bytes),
                        "vm_hwm_bytes": max_hwm,
                        "error": f"OOMKilled during cold restart {ci}/120 ({qid})",
                    }
                raise RuntimeError(f"{exc} (cold {ci}/120 {qid}); container logs:\n{tail[-800:]}") from exc
            ev_c0 = _read_container_ev(q_c)
            try:
                st_c, body_c, ms_c = _ch_sql(q_c, build_sql(q), timeout_s=int(cold_timeout))
            except subprocess.TimeoutExpired:
                st_c, body_c, ms_c = None, "timed out", float(cold_timeout) * 1000.0
            if ci % 20 == 0:
                sys.stderr.write(f"[step30] {eng_name}: cold {ci}/{len(cold_qs)} done (last={ms_c:.1f}ms st={st_c})\n")
                sys.stderr.flush()
            if st_c == 200:
                verify_parity("count", q["expected_count"], int(body_c), label=f"{eng_name} cold {qid}")
                cold_by_id[qid] = ms_c
                status_by_id[("c", qid)] = "ok"
            else:
                oom_c = _inspect_oom_killed(q_c)
                is_ml = bool(body_c and ("MEMORY_LIMIT_EXCEEDED" in body_c or "Code: 241" in body_c))
                is_to = bool(st_c is None and body_c and ("timed out" in body_c.lower() or "timeout" in body_c.lower()))
                if oom_c:
                    oom_total += 1
                    status_by_id[("c", qid)] = "oom_killed"
                elif is_ml:
                    cold_cls_to[c] = cold_cls_to.get(c, 0) + 1
                    status_by_id[("c", qid)] = "memory_limit"
                elif is_to:
                    cold_cls_to[c] = cold_cls_to.get(c, 0) + 1
                    status_by_id[("c", qid)] = "query_timeout"
                else:
                    status_by_id[("c", qid)] = "error"
            ev_c1 = _read_container_ev(q_c)
            oom_total += max(0, ev_c1["oom_kill"] - ev_c0["oom_kill"])
            try:
                cg_i, _ = read_container_cgroup_and_proc(q_c, pid=1)
                if cg_i and cg_i["memory_peak_bytes"] > max_peak:
                    max_peak = cg_i["memory_peak_bytes"]
                ps_i = read_all_matching_proc_status(q_c, "clickhouse")
                if ps_i["vm_hwm_bytes"] > max_hwm:
                    max_hwm = ps_i["vm_hwm_bytes"]
                if ps_i["rss_anon_bytes"] > max_anon:
                    max_anon = ps_i["rss_anon_bytes"]
            except Exception:
                pass

        summary = _summarize_heldout_classes(manifest, warm_by_id, cold_by_id, status_by_id)
        term_st = "oom_killed" if oom_total > 0 else _heldout_terminal_status(summary, status_by_id, manifest)
        out_ch = {
            "suite": "held_out",
            "engine": eng_name,
            "engine_version": ch_ver,
            "image_digest": image_digest(CLICKHOUSE_IMAGE),
            "dataset": manifest["dataset_label"],
            "manifest_sha256": manifest["manifest_sha256"],
            "oracle_sha256": manifest["oracle_sha256"],
            "cap_bytes": cap_bytes,
            "cpus": int(cpus),
            "swap_bytes": 0,
            "disk_bytes": disk_bytes,
            "active_parts": active_parts,
            "ingest_sec": round(ingest_sec, 2),
            "optimize_final_ok": st_opt == 200,
            "status": term_st,
            "pre_warm_total_pages": int(ev_pre["total_pages"]),
            "pre_warm_resident_pages": int(ev_pre["resident_pages"]),
            "cold_total_pages": cold_pages_total,
            "cold_resident_pages": cold_pages_res,
            "cold_ms": summary["aggregate_cold_ms"],
            "warm_ms": summary["aggregate_warm_ms"],
            "memory_peak_bytes": max_peak,
            "vm_hwm_bytes": max_hwm,
            "rss_anon_bytes": max_anon,
            "oom_kill_count": oom_total,
            "rss_scope": "all clickhouse processes (query-only container)",
            "granule_pruning": granule_pruning,
            "parity": {"kind": "count", "ok": (term_st == "ok"), "count_mismatches": 0},
            "held_out": summary,
        }
        if failed_stage:
            out_ch["failed_stage"] = failed_stage
        return out_ch
    finally:
        if client_c:
            remove_container(client_c)
        remove_container(ing_c)
        remove_container(q_c)
        remove_network(net)
        remove_volume(vol)


def run_heldout_postgis(
    pts_paths,
    manifest,
    cap_spec,
    cpus,
    run_id,
    v2_img,
    ingest_timeout=3600,
    warm_timeout=60,
    cold_timeout=180,
):
    """Runs Step 30 held-out suite on native PostgreSQL 16.16 + PostGIS 3.7.0 under strict 4 GiB (swap=0)
    with fast COPY BINARY ingest, GiST + composite B-tree + BRIN indexes, and honest OOM/timeout handling."""
    cap_bytes = parse_mem_cap(cap_spec)
    sb_mb = min(1024, max(128, int((cap_bytes // (1024 * 1024)) * 0.25)))
    ec_mb = max(256, int((cap_bytes // (1024 * 1024)) * 0.75))
    ing_c = f"gpstiles-s30-pg-ing-{run_id}"
    q_c = f"gpstiles-s30-pg-q-{run_id}"
    vol = f"gpstiles-s30-pg-vol-{run_id}"
    oracle_bin = ensure_raw_oracle_bin()

    remove_container(ing_c)
    remove_container(q_c)
    remove_volume(vol)
    create_volume(vol, run_id)

    def _wait_pg(cname):
        deadline = time.monotonic() + 120.0
        while time.monotonic() < deadline:
            r = run_cmd([
                "docker", "exec", cname, "sh", "-c",
                "test \"$(cat /proc/1/comm 2>/dev/null)\" = postgres && psql -U postgres -d bench -t -A -c 'SELECT 1'"
            ], check=False, timeout=5)
            if r.returncode == 0 and r.stdout.decode("utf-8", errors="replace").strip() == "1":
                return
            time.sleep(0.25)
        raise RuntimeError(f"PostGIS ({cname}) failed to start")

    def _start_pg(cname):
        remove_container(cname)
        run_cmd([
            "docker", "run", "-d", "--name", cname, *bench_labels(run_id),
            *docker_cap_flags(cap_spec, cpus=cpus, network="none"),
            "--pids-limit=4096",
            f"--shm-size={sb_mb}m",
            "-e", "POSTGRES_HOST_AUTH_METHOD=trust",
            "-e", "POSTGRES_DB=bench",
            "--mount", f"type=volume,source={vol},target=/var/lib/postgresql/data",
            LOCAL_POSTGIS_IMAGE,
            "postgres",
            "-c", "listen_addresses=",
            "-c", f"shared_buffers={sb_mb}MB",
            "-c", f"effective_cache_size={ec_mb}MB",
            "-c", "work_mem=64MB",
            "-c", "maintenance_work_mem=512MB",
            "-c", "max_wal_size=4GB",
            "-c", "checkpoint_timeout=30min",
            "-c", "jit=off",
            "-c", "autovacuum=off",
            "-c", f"max_parallel_workers_per_gather={min(4, int(cpus))}",
        ], timeout=60, container_on_timeout=cname)
        _wait_pg(cname)

    try:
        _start_pg(ing_c)
        cg0, _ = read_container_cgroup_and_proc(ing_c, pid=1)
        if cg0["memory_max_bytes"] != cap_bytes or cg0["swap_max_bytes"] != 0:
            raise RuntimeError(f"PostGIS ingest cgroup mismatch: {cg0}")
        ev0 = _read_container_ev(ing_c)
        t_ing0 = time.monotonic()

        def fail_rec(stage, timed_out, rc, err_txt):
            ev1 = _read_container_ev(ing_c)
            cg1, _ = read_container_cgroup_and_proc(ing_c, pid=1)
            oom = detect_oom_kill(ev0, ev1, rc, _inspect_oom_killed(ing_c))
            partial_disk = _dir_du_bytes(ing_c, "/var/lib/postgresql/data")
            st = "oom_killed" if oom else ("ingest_timeout" if timed_out else ("disk_limit" if "No space left" in err_txt else "error"))
            return {
                "suite": "held_out",
                "engine": "postgis",
                "image_digest": image_digest(LOCAL_POSTGIS_IMAGE),
                "dataset": manifest["dataset_label"],
                "manifest_sha256": manifest["manifest_sha256"],
                "cap_bytes": cap_bytes,
                "swap_bytes": 0,
                "status": st,
                "failed_stage": stage,
                "elapsed_sec": round(time.monotonic() - t_ing0, 2),
                "partial_disk_bytes": partial_disk,
                "memory_peak_bytes": cg1["memory_peak_bytes"] if cg1 else 0,
                "oom_kill_count": ev1["oom_kill"] - ev0["oom_kill"],
                "error": err_txt[-400:],
            }

        def psql_step(stage, sql):
            rem = max(30, int(ingest_timeout - (time.monotonic() - t_ing0)))
            if rem <= 30 and (time.monotonic() - t_ing0) >= ingest_timeout:
                return None, fail_rec(stage, True, 124, "ingest budget exhausted")
            try:
                r = subprocess.run(
                    ["docker", "exec", ing_c, "psql", "-U", "postgres", "-d", "bench", "-t", "-A", "-v", "ON_ERROR_STOP=1", "-c", sql],
                    capture_output=True, text=True, timeout=rem,
                )
            except subprocess.TimeoutExpired:
                return None, fail_rec(stage, True, 124, f"timeout after {rem}s during {stage}")
            if r.returncode != 0:
                return None, fail_rec(stage, False, r.returncode, r.stderr.strip())
            return r.stdout.strip(), None

        _, err = psql_step("CREATE EXTENSION", "CREATE EXTENSION IF NOT EXISTS postgis;")
        if err:
            return err
        pg_ver, err = psql_step("pg_ver", "SELECT current_setting('server_version');")
        if err:
            return err
        postgis_ver, err = psql_step("postgis_ver", "SELECT postgis_lib_version();")
        if err:
            return err
        _, err = psql_step("CREATE pts_stage", "CREATE UNLOGGED TABLE pts_stage (x BIGINT NOT NULL, y BIGINT NOT NULL, ts BIGINT NOT NULL);")
        if err:
            return err

        # Stream PostgreSQL COPY BINARY (38 B/row, zero text parse!)
        rem = max(60, int(ingest_timeout - (time.monotonic() - t_ing0)))
        with tempfile.TemporaryFile() as conv_err_f:
            p_conv = subprocess.Popen([oracle_bin, "pts2bin", "--format", "pgbinary", *[str(p) for p in pts_paths]],
                                      stdout=subprocess.PIPE, stderr=conv_err_f)
            p_copy = subprocess.Popen([
                "docker", "exec", "-i", ing_c, "psql", "-U", "postgres", "-d", "bench", "-v", "ON_ERROR_STOP=1",
                "-c", "COPY pts_stage(x, y, ts) FROM STDIN WITH (FORMAT binary)"
            ], stdin=p_conv.stdout, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            p_conv.stdout.close()
            copy_to = False
            try:
                _, copy_err_b = p_copy.communicate(timeout=rem)
                p_conv.wait(timeout=60)
            except subprocess.TimeoutExpired:
                copy_to = True
                p_copy.kill()
                p_conv.kill()
                _, copy_err_b = p_copy.communicate()
                p_conv.wait()
            conv_err_f.seek(0)
            conv_err_b = conv_err_f.read()
        if copy_to or p_copy.returncode != 0 or p_conv.returncode != 0:
            err_msg = copy_err_b.decode("utf-8", errors="replace") or conv_err_b.decode("utf-8", errors="replace")
            return fail_rec("COPY BINARY pts_stage", copy_to, p_copy.returncode or 1, err_msg)

        for stage, sql in (
            ("CTAS pts", "CREATE TABLE pts AS SELECT x, y, ts, ST_MakePoint(x::double precision, y::double precision)::geometry(Point, 0) AS geom FROM pts_stage;"),
            ("DROP pts_stage", "DROP TABLE pts_stage;"),
            ("CREATE INDEX GiST", "CREATE INDEX idx_pts_geom ON pts USING GIST (geom);"),
            ("CREATE INDEX btree(ts,x,y)", "CREATE INDEX idx_pts_ts_xy ON pts (ts, x, y);"),
            ("CREATE INDEX BRIN(ts)", "CREATE INDEX idx_pts_ts_brin ON pts USING BRIN (ts);"),
            ("VACUUM ANALYZE", "VACUUM (FREEZE, ANALYZE) pts;"),
            ("CHECKPOINT", "CHECKPOINT;"),
        ):
            _, err = psql_step(stage, sql)
            if err:
                return err

        ingest_sec = time.monotonic() - t_ing0
        cnt_s, err = psql_step("count", "SELECT count(*) FROM pts;")
        if err:
            return err
        if int(cnt_s) != int(manifest["raw_valid_count"]):
            raise RuntimeError(f"PostGIS ingested count mismatch: got={cnt_s} want={manifest['raw_valid_count']}")
        disk_s, err = psql_step("size", "SELECT pg_total_relation_size('pts');")
        if err:
            return err
        disk_bytes = int(disk_s)
        ev_ing_end = _read_container_ev(ing_c)
        oom_total = max(0, ev_ing_end["oom_kill"] - ev0["oom_kill"])
        run_cmd(["docker", "stop", "-t", "30", ing_c], timeout=60)
        remove_container(ing_c)
        # Evict 100% of ingest-cached PostgreSQL pages (base + global) BEFORE launching query-only container!
        ev_pre = evict_volume_paths(vol, ["base", "global"], run_id, v2_img, is_subdir=True, uid="999", max_resident_pct=0.0)
        if int(ev_pre["resident_pages"]) != 0 or int(ev_pre["total_pages"]) <= 0:
            raise RuntimeError(f"PostGIS pre-warm eviction failed: {ev_pre}")
        sys.stderr.write(f"[step30] postgis: ingest ok ({ingest_sec:.1f}s, disk={disk_bytes/1024**3:.2f}GiB); starting warm pass\n")
        sys.stderr.flush()

        # Phase 2: Fresh query-only container!
        _start_pg(q_c)
        cg_q0, _ = read_container_cgroup_and_proc(q_c, pid=1)
        if cg_q0["memory_max_bytes"] != cap_bytes or cg_q0["swap_max_bytes"] != 0:
            raise RuntimeError(f"PostGIS query cgroup mismatch: {cg_q0}")
        ev_q0 = _read_container_ev(q_c)

        def build_sql(q):
            env = (
                f"geom && ST_MakeEnvelope({int(q['x0'])}, {int(q['y0'])}, {int(q['x1'])}, {int(q['y1'])}, 0) "
                f"AND x >= {int(q['x0'])} AND x <= {int(q['x1'])} AND y >= {int(q['y0'])} AND y <= {int(q['y1'])}"
            )
            if q["window"] != "full":
                env += f" AND ts >= {int(q['sql_start'])} AND ts < {int(q['sql_end'])}"
            return f"SELECT count(*) FROM pts WHERE {env};"

        ctrl_qs = [q for q in manifest["queries"] if q["class"] in manifest["control_classes"]]
        main_qs = sha256_shuffle(
            [q for q in manifest["queries"] if q["class"] in manifest["classes"]],
            manifest["seed"],
            f"warm_order_{manifest['dataset']}",
        )
        warm_spec = {
            "warm_timeout_ms": int(warm_timeout) * 1000,
            "ctrl": [{"id": q["id"], "cls": q["class"], "sql": build_sql(q), "exp": int(q["expected_count"])} for q in ctrl_qs],
            "main": [{"id": q["id"], "cls": q["class"], "sql": build_sql(q), "exp": int(q["expected_count"])} for q in main_qs],
        }
        py_warm = r"""
import json, pathlib, subprocess, sys, time
spec = json.loads(sys.stdin.read())
to_ms = spec["warm_timeout_ms"]

def open_psql():
    p = subprocess.Popen(["psql", "-U", "postgres", "-d", "bench", "-t", "-A", "-v", "ON_ERROR_STOP=1"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    p.stdin.write(f"SET statement_timeout = {to_ms};\nSELECT 1;\n")
    p.stdin.flush()
    while True:
        ln = p.stdout.readline().strip()
        if ln == "1":
            return p
        if not ln:
            raise RuntimeError("psql init failed: " + p.stderr.read())

def run_one(p, q):
    t0 = time.perf_counter()
    p.stdin.write(q["sql"] + "\n")
    p.stdin.flush()
    ln = p.stdout.readline().strip()
    dt = (time.perf_counter() - t0) * 1000.0
    if not ln:
        err = p.stderr.read()
        return ("query_timeout" if "statement timeout" in err else "error"), dt, err
    cnt = int(ln)
    if cnt != q["exp"]:
        raise RuntimeError(f"COUNT MISMATCH on {q['id']}: got={cnt} exp={q['exp']}")
    return "ok", dt, ""

p = open_psql()
for q in spec["ctrl"]:
    st, _, _ = run_one(p, q)
    if st != "ok":
        p.kill(); p.wait()
        p = open_psql()

warm_ms = {}
status = {}
cls_to = {}
for q in spec["main"]:
    c = q["cls"]
    if cls_to.get(c, 0) >= 10:
        status[q["id"]] = "censored"
        continue
    st, ms, _ = run_one(p, q)
    if st == "ok":
        warm_ms[q["id"]] = ms
        status[q["id"]] = "ok"
    else:
        if st == "query_timeout":
            cls_to[c] = cls_to.get(c, 0) + 1
        status[q["id"]] = st
        p.kill(); p.wait()
        try:
            p = open_psql()
        except Exception:
            break

procs = []
for pr in pathlib.Path("/proc").iterdir():
    if not pr.name.isdigit():
        continue
    try:
        if (pr / "comm").read_text().strip().startswith("postgres"):
            procs.append((pr / "status").read_text())
    except OSError:
        pass
p.stdin.close(); p.wait()
print(json.dumps({"warm_ms": warm_ms, "status": status, "procs": procs}))
"""
        rw = subprocess.run(
            ["docker", "exec", "-i", q_c, "python3", "-I", "-B", "-c", py_warm],
            input=json.dumps(warm_spec).encode("utf-8"),
            capture_output=True, timeout=7200,
        )
        if rw.returncode != 0:
            raise RuntimeError(f"PostGIS warm pass failed: {rw.stderr.decode('utf-8', errors='replace')[-500:]}")
        wres = json.loads(rw.stdout.decode("utf-8"))
        warm_by_id = wres["warm_ms"]
        status_by_id = {("w", k): v for k, v in wres["status"].items()}
        cg_w, _ = read_container_cgroup_and_proc(q_c, pid=1)
        ev_qw = _read_container_ev(q_c)
        oom_total += max(0, ev_qw["oom_kill"] - ev_q0["oom_kill"])
        ps_w = parse_proc_status_multi(wres["procs"])
        max_peak = cg_w["memory_peak_bytes"]
        max_hwm = ps_w["vm_hwm_bytes"]
        max_anon = ps_w["rss_anon_bytes"]
        sys.stderr.write(f"[step30] postgis: warm pass ok ({len(warm_by_id)}/600); starting 120 cold trials\n")
        sys.stderr.flush()

        # VM-cold pass: first 20 boxes per class (120 distinct cold trials!)
        cold_qs = [q for q in manifest["queries"] if q.get("cold_sample")]
        cold_by_id = {}
        cold_cls_to = {}
        cold_pages_total = 0
        cold_pages_res = 0
        for ci, q in enumerate(cold_qs, start=1):
            c = q["class"]
            qid = q["id"]
            if cold_cls_to.get(c, 0) >= 10:
                status_by_id[("c", qid)] = "censored"
                continue
            run_cmd(["docker", "stop", "-t", "30", q_c], timeout=60)
            ev = evict_volume_paths(vol, ["base", "global"], run_id, v2_img, is_subdir=True, uid="999", max_resident_pct=0.0)
            cold_pages_total = int(ev["total_pages"])
            cold_pages_res = max(cold_pages_res, int(ev["resident_pages"]))
            run_cmd(["docker", "start", q_c], timeout=60)
            _wait_pg(q_c)
            ev_c0 = _read_container_ev(q_c)
            sql = build_sql(q)
            py_c = (
                "import json, pathlib, subprocess, time; "
                f"sql={sql!r}; to_ms={int(cold_timeout) * 1000}\n"
                "p=subprocess.Popen(['psql','-U','postgres','-d','bench','-t','-A','-v','ON_ERROR_STOP=1'],"
                "stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)\n"
                "p.stdin.write(f'SET statement_timeout = {to_ms};\\nSELECT 1;\\n'); p.stdin.flush()\n"
                "init_ok = False\n"
                "while True:\n"
                "  raw_ln = p.stdout.readline()\n"
                "  if raw_ln == '': break\n"
                "  if raw_ln.strip() == '1': init_ok = True; break\n"
                "ln = ''; dt = 0.0\n"
                "if init_ok:\n"
                "  t0=time.perf_counter(); p.stdin.write(sql+'\\n'); p.stdin.flush()\n"
                "  raw_ln=p.stdout.readline(); dt=(time.perf_counter()-t0)*1000.0\n"
                "  ln=raw_ln.strip()\n"
                "procs=[]\n"
                "for pr in pathlib.Path('/proc').iterdir():\n"
                "  if pr.name.isdigit():\n"
                "    try:\n"
                "      if (pr/'comm').read_text().strip().startswith('postgres'): procs.append((pr/'status').read_text())\n"
                "    except OSError: pass\n"
                "_, err = p.communicate()\n"
                "if not init_ok or not ln or p.returncode != 0:\n"
                "  st = 'query_timeout' if 'statement timeout' in err else 'error'\n"
                "  print(json.dumps({'status':st,'err':err[-200:],'procs':procs}))\n"
                "else: print(json.dumps({'status':'ok','cnt':int(ln),'ms':dt,'procs':procs}))"
            )
            try:
                rc = run_cmd(["docker", "exec", q_c, "python3", "-I", "-B", "-c", py_c], timeout=int(cold_timeout) + 45)
                cres = json.loads(rc.stdout.decode("utf-8"))
            except subprocess.TimeoutExpired:
                cres = {"status": "query_timeout"}
            if cres["status"] == "ok":
                verify_parity("count", q["expected_count"], cres["cnt"], label=f"postgis cold {qid}")
                cold_by_id[qid] = cres["ms"]
                status_by_id[("c", qid)] = "ok"
            else:
                oom_c = _inspect_oom_killed(q_c)
                if oom_c:
                    oom_total += 1
                    status_by_id[("c", qid)] = "oom_killed"
                else:
                    if cres["status"] == "query_timeout":
                        cold_cls_to[c] = cold_cls_to.get(c, 0) + 1
                    status_by_id[("c", qid)] = cres["status"]
            ev_c1 = _read_container_ev(q_c)
            oom_total += max(0, ev_c1["oom_kill"] - ev_c0["oom_kill"])
            cg_i, _ = read_container_cgroup_and_proc(q_c, pid=1)
            if cg_i and cg_i["memory_peak_bytes"] > max_peak:
                max_peak = cg_i["memory_peak_bytes"]
            if cres.get("procs"):
                ps_i = parse_proc_status_multi(cres["procs"])
                if ps_i["vm_hwm_bytes"] > max_hwm:
                    max_hwm = ps_i["vm_hwm_bytes"]
                if ps_i["rss_anon_bytes"] > max_anon:
                    max_anon = ps_i["rss_anon_bytes"]

        summary = _summarize_heldout_classes(manifest, warm_by_id, cold_by_id, status_by_id)
        term_st = "oom_killed" if oom_total > 0 else _heldout_terminal_status(summary, status_by_id, manifest)
        return {
            "suite": "held_out",
            "engine": "postgis",
            "engine_version": f"PostgreSQL {pg_ver} / PostGIS {postgis_ver}",
            "image_digest": image_digest(LOCAL_POSTGIS_IMAGE),
            "dataset": manifest["dataset_label"],
            "manifest_sha256": manifest["manifest_sha256"],
            "oracle_sha256": manifest["oracle_sha256"],
            "cap_bytes": cap_bytes,
            "cpus": int(cpus),
            "swap_bytes": 0,
            "disk_bytes": disk_bytes,
            "ingest_sec": round(ingest_sec, 2),
            "status": term_st,
            "pre_warm_total_pages": int(ev_pre["total_pages"]),
            "pre_warm_resident_pages": int(ev_pre["resident_pages"]),
            "cold_total_pages": cold_pages_total,
            "cold_resident_pages": cold_pages_res,
            "cold_ms": summary["aggregate_cold_ms"],
            "warm_ms": summary["aggregate_warm_ms"],
            "memory_peak_bytes": max_peak,
            "vm_hwm_bytes": max_hwm,
            "rss_anon_bytes": max_anon,
            "oom_kill_count": oom_total,
            "rss_scope": "sum of live postgres processes (postmaster + bg + query backend)",
            "parity": {"kind": "count", "ok": (term_st == "ok"), "count_mismatches": 0},
            "held_out": summary,
        }
    finally:
        remove_container(ing_c)
        remove_container(q_c)
        remove_volume(vol)


def _input_fingerprint(gpt2_path, pts_paths, pixels_bin_path):
    """Fast deterministic fingerprint binding input file sizes and head/tail 64 KiB slices
    so stale checkpoints can never be reused if .gpt2, .pts, or pixels.bin are replaced."""
    h = hashlib.sha256()
    for tag, p in [("gpt2", gpt2_path), ("pixels", pixels_bin_path)] + [("pts", x) for x in sorted(pts_paths)]:
        pp = pathlib.Path(p).resolve()
        sz = pp.stat().st_size
        h.update(f"{tag}:{pp.name}:{sz}:".encode("utf-8"))
        with open(pp, "rb") as f:
            h.update(f.read(65536))
            if sz > 65536:
                f.seek(max(0, sz - 65536))
                h.update(f.read(65536))
        h.update(b"\x00")
    return h.hexdigest()[:16]


def run_heldout_suite(
    manifest_path,
    pixels_bin_path,
    gpt2_path,
    pts_paths,
    out_json,
    engines,
    cache_mibs=(64,),
    cap_spec="4g",
    cpus=4,
    ingest_timeout=3600,
    warm_timeout=60,
    cold_timeout=180,
    ckpt_dir=None,
    build_records=None,
    rebuild_v2=False,
    reproduce_cmd="",
):
    """Orchestrates the full Step 30 4 GiB held-out head-to-head with per-engine resumable checkpoints."""
    manifest = json.loads(pathlib.Path(manifest_path).read_text(encoding="utf-8"))
    validate_manifest(manifest, require_oracle=True)

    cap_bytes = parse_mem_cap(cap_spec)
    gpt2_sz = pathlib.Path(gpt2_path).resolve().stat().st_size
    if build_records:
        for br in build_records:
            if br.get("dataset") != manifest["dataset_label"]:
                raise ValueError(f"--build-json dataset {br.get('dataset')!r} != manifest {manifest['dataset_label']!r}")
            if br.get("cap_bytes") != cap_bytes or br.get("swap_bytes") != 0:
                raise ValueError(f"--build-json cap/swap mismatch: {br.get('cap_bytes')}/{br.get('swap_bytes')}")
            if int(br.get("time_step", -1)) != int(manifest["time_step"]):
                raise ValueError(f"--build-json time_step {br.get('time_step')} != manifest {manifest['time_step']}")
            if br.get("status") == "ok":
                if int(br.get("disk_bytes", -1)) != gpt2_sz:
                    raise ValueError(f"--build-json disk_bytes {br.get('disk_bytes')} != {gpt2_path} size {gpt2_sz}")
                if int(br.get("memory_peak_bytes", 0)) > cap_bytes:
                    raise ValueError(f"--build-json memory_peak_bytes {br.get('memory_peak_bytes')} > {cap_bytes}")
                if int(br.get("verify_memory_peak_bytes", 0)) > cap_bytes:
                    raise ValueError(f"--build-json verify_memory_peak_bytes {br.get('verify_memory_peak_bytes')} > {cap_bytes}")
                if "checksums=verified" not in str(br.get("verify_line", "")):
                    raise ValueError(f"--build-json missing checksums=verified: {br.get('verify_line')!r}")

    want_imgs = set(engines) | {"gpstiles_v2"}
    images, digests = ensure_images(want_imgs, rebuild_v2=rebuild_v2)
    v2_img = images["gpstiles_v2"]
    cur_bench_sha = compute_bench_fingerprint()
    cur_input_sha = _input_fingerprint(gpt2_path, pts_paths, pixels_bin_path)
    ckpt_p = pathlib.Path(ckpt_dir) if ckpt_dir else None
    if ckpt_p:
        ckpt_p.mkdir(parents=True, exist_ok=True)

    def _ckpt_matches(rec, exp_eng, exp_img_dig, exp_cache_mib=None):
        """Strict checkpoint provenance check: reuse ONLY when manifest, oracle, inputs, image, harness,
        cap, swap=0, CPUs, cache size, all timeouts, and ok status ALL match!"""
        if rec.get("engine") != exp_eng or rec.get("status") != "ok":
            return False
        if rec.get("manifest_sha256") != manifest["manifest_sha256"]:
            return False
        if rec.get("oracle_sha256") != manifest["oracle_sha256"]:
            return False
        if rec.get("input_sha") != cur_input_sha:
            return False
        if rec.get("image_digest") != exp_img_dig:
            return False
        if rec.get("cap_bytes") != cap_bytes or rec.get("swap_bytes") != 0 or rec.get("cpus") != int(cpus):
            return False
        if rec.get("bench_sha") != cur_bench_sha:
            return False
        if exp_cache_mib is not None and rec.get("cache_mib") != int(exp_cache_mib):
            return False
        if rec.get("ingest_timeout_sec") != int(ingest_timeout):
            return False
        if rec.get("warm_timeout_sec") != int(warm_timeout) or rec.get("cold_timeout_sec") != int(cold_timeout):
            return False
        return True

    def _stamp_ckpt(rec):
        rec["bench_sha"] = cur_bench_sha
        rec["input_sha"] = cur_input_sha
        rec["ingest_timeout_sec"] = int(ingest_timeout)
        rec["warm_timeout_sec"] = int(warm_timeout)
        rec["cold_timeout_sec"] = int(cold_timeout)
        return rec

    runs = list(build_records or [])
    for eng in engines:
        if eng == "gpstiles_v2":
            for cm in cache_mibs:
                key = f"gpstiles_v2_c{cm}"
                cf = ckpt_p / f"{key}.json" if ckpt_p else None
                if cf and cf.is_file():
                    rec = json.loads(cf.read_text(encoding="utf-8"))
                    if _ckpt_matches(rec, "gpstiles_v2", image_digest(v2_img), exp_cache_mib=cm):
                        runs.append(rec)
                        continue
                rid = new_run_id()
                try:
                    rec = _stamp_ckpt(run_heldout_gpstiles(
                        "gpstiles_v2", gpt2_path, manifest, pixels_bin_path, cap_spec, cpus, rid,
                        v2_img, v2_img, cache_mib=cm, warm_timeout=warm_timeout, cold_timeout=cold_timeout,
                    ))
                finally:
                    cleanup_run_resources(rid)
                if cf:
                    atomic_write_text(cf, json.dumps(rec, indent=2) + "\n")
                runs.append(rec)
        elif eng == "gpstiles_v100":
            cf = ckpt_p / "gpstiles_v100.json" if ckpt_p else None
            if cf and cf.is_file():
                rec = json.loads(cf.read_text(encoding="utf-8"))
                if _ckpt_matches(rec, "gpstiles_v100", image_digest(images["gpstiles_v100"]), exp_cache_mib=0):
                    runs.append(rec)
                    continue
            rid = new_run_id()
            try:
                rec = _stamp_ckpt(run_heldout_gpstiles(
                    "gpstiles_v100", gpt2_path, manifest, pixels_bin_path, cap_spec, cpus, rid,
                    v2_img, images["gpstiles_v100"], cache_mib=0, warm_timeout=warm_timeout, cold_timeout=cold_timeout,
                ))
            finally:
                cleanup_run_resources(rid)
            if cf:
                atomic_write_text(cf, json.dumps(rec, indent=2) + "\n")
            runs.append(rec)
        elif eng in ("clickhouse_morton", "clickhouse_time"):
            cf = ckpt_p / f"{eng}.json" if ckpt_p else None
            if cf and cf.is_file():
                rec = json.loads(cf.read_text(encoding="utf-8"))
                if _ckpt_matches(rec, eng, image_digest(CLICKHOUSE_IMAGE)):
                    runs.append(rec)
                    continue
            rid = new_run_id()
            try:
                rec = _stamp_ckpt(run_heldout_clickhouse(
                    eng, pts_paths, manifest, cap_spec, cpus, rid, v2_img,
                    ingest_timeout=ingest_timeout, warm_timeout=warm_timeout, cold_timeout=cold_timeout,
                ))
            finally:
                cleanup_run_resources(rid)
            if cf:
                atomic_write_text(cf, json.dumps(rec, indent=2) + "\n")
            runs.append(rec)
        elif eng == "postgis":
            cf = ckpt_p / "postgis.json" if ckpt_p else None
            if cf and cf.is_file():
                rec = json.loads(cf.read_text(encoding="utf-8"))
                if _ckpt_matches(rec, "postgis", image_digest(LOCAL_POSTGIS_IMAGE)):
                    runs.append(rec)
                    continue
            rid = new_run_id()
            try:
                rec = _stamp_ckpt(run_heldout_postgis(
                    pts_paths, manifest, cap_spec, cpus, rid, v2_img,
                    ingest_timeout=ingest_timeout, warm_timeout=warm_timeout, cold_timeout=cold_timeout,
                ))
            finally:
                cleanup_run_resources(rid)
            if cf:
                atomic_write_text(cf, json.dumps(rec, indent=2) + "\n")
            runs.append(rec)
        else:
            raise ValueError(f"unsupported step30 engine: {eng!r}")

    sha, dirty, src_dirty = _git_info()
    doc = {
        "schema_version": SCHEMA_VERSION_STEP30,
        "meta": {
            "git_sha": sha,
            "dirty": dirty,
            "src_dirty": src_dirty,
            "src_fingerprint": compute_v2_src_fingerprint(),
            "bench_sha": cur_bench_sha,
            "host": f"{platform.system()} {platform.release()}",
            "arch": platform.machine(),
            "docker_version": docker_version(),
            "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "mode": "held-out",
            "dataset": manifest["dataset"],
            "dataset_label": manifest["dataset_label"],
            "manifest_sha256": manifest["manifest_sha256"],
            "oracle_sha256": manifest.get("oracle_sha256"),
            "seed": manifest["seed"],
            "seed_sha256": manifest["seed_sha256"],
            "v100_tag": V100_TAG,
            "v100_commit": V100_COMMIT,
            "caps": [cap_spec],
            "cpus": int(cpus),
            "cache_mibs": list(cache_mibs),
            "ingest_timeout_sec": int(ingest_timeout),
            "warm_timeout_sec": int(warm_timeout),
            "cold_timeout_sec": int(cold_timeout),
            "image_digests": digests,
            "reproduce_cmd": reproduce_cmd,
            "cold_cache_note": (
                "VM-cold (guest-cold): dataset/DB stored on container-local Linux ext4 Docker volume; before every cold query, "
                "container stops cleanly and evict_check calls posix_fadvise(DONTNEED) + mincore() asserting total_pages > 0 "
                "and 0.0% Linux-VM resident. On macOS Docker Desktop, host macOS may still cache Docker.raw; bare-metal Linux NVMe deferred."
            ),
        },
        "runs": runs,
    }
    validate_summary_json(doc)
    atomic_write_text(out_json, json.dumps(doc, indent=2) + "\n")
    return doc


def load_build_records(paths):
    """Loads one or more --build-json files (accepting either bare build_4g records or
    {schema_version, meta, runs} summary envelopes) and validates each build_4g record upfront."""
    records = []
    for bp in paths:
        obj = json.loads(pathlib.Path(bp).read_text(encoding="utf-8"))
        if isinstance(obj, dict) and isinstance(obj.get("runs"), list):
            b4 = [r for r in obj["runs"] if isinstance(r, dict) and r.get("suite") == "build_4g"]
            if not b4:
                raise ValueError(f"--build-json {bp} contains no build_4g run records")
            records.extend(b4)
        elif isinstance(obj, dict) and obj.get("suite") == "build_4g":
            records.append(obj)
        else:
            raise ValueError(f"--build-json {bp} is neither a build_4g record nor a summary envelope")
    for r in records:
        if r.get("status") == "ok" and r.get("oom_kill_count") != 0:
            raise ValueError(f"invalid build_4g record: status=ok with oom_kill_count={r.get('oom_kill_count')!r}")
    return records


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(description="Step 30 4 GiB build proof & 5-engine held-out head-to-head")
    sub = ap.add_subparsers(dest="cmd", required=True)

    pb = sub.add_parser("build-4g")
    pb.add_argument("--pts-glob", required=True)
    pb.add_argument("--out-gpt2", required=True)
    pb.add_argument("--time-step", type=int, required=True)
    pb.add_argument("--dataset", required=True)
    pb.add_argument("--mem", default="1536M")
    pb.add_argument("--cap", default="4g")
    pb.add_argument("--cpus", type=int, default=4)
    pb.add_argument("--engine", default="gpstiles_v2", choices=["gpstiles_v2", "gpstiles_v100"])
    pb.add_argument("--rebuild-v2", action="store_true")
    pb.add_argument("--out-json", required=True)

    ph = sub.add_parser("held-out")
    ph.add_argument("--manifest", required=True)
    ph.add_argument("--pixels", required=True)
    ph.add_argument("--gpt2", required=True)
    ph.add_argument("--pts-glob", required=True)
    ph.add_argument("--engines", default="gpstiles_v2,gpstiles_v100,clickhouse_morton,clickhouse_time,postgis")
    ph.add_argument("--cache-mibs", default="64")
    ph.add_argument("--cap", default="4g")
    ph.add_argument("--cpus", type=int, default=4)
    ph.add_argument("--ingest-timeout", type=int, default=3600)
    ph.add_argument("--warm-timeout", type=int, default=60)
    ph.add_argument("--cold-timeout", type=int, default=180)
    ph.add_argument("--ckpt-dir", required=True)
    ph.add_argument("--build-json", action="append", default=[])
    ph.add_argument("--rebuild-v2", action="store_true")
    ph.add_argument("--out", required=True)

    args = ap.parse_args(argv)
    if args.cmd == "build-4g":
        pts = sorted(glob.glob(args.pts_glob))
        if not pts:
            raise SystemExit(f"no .pts matched {args.pts_glob}")
        check_paths_no_alias(
            [("--out-gpt2", args.out_gpt2), ("--out-json", args.out_json)],
            [("--pts-glob", p) for p in pts],
        )
        rec = run_build_4g(
            pts, args.out_gpt2, args.time_step, args.dataset,
            mem_arg=args.mem, cap_spec=args.cap, cpus=args.cpus,
            engine=args.engine, rebuild_v2=args.rebuild_v2,
        )
        atomic_write_text(args.out_json, json.dumps(rec, indent=2) + "\n")
        print(json.dumps(rec, indent=2))
        return 0 if rec["status"] == "ok" else 1

    pts = sorted(glob.glob(args.pts_glob))
    if not pts:
        raise SystemExit(f"no .pts matched {args.pts_glob}")
    check_paths_no_alias(
        [("--out", args.out)],
        [("--manifest", args.manifest), ("--pixels", args.pixels), ("--gpt2", args.gpt2), ("--ckpt-dir", args.ckpt_dir)]
        + [("--pts-glob", p) for p in pts]
        + [("--build-json", bp) for bp in (args.build_json or [])],
    )
    builds = load_build_records(args.build_json)
    engines = [e.strip() for e in args.engines.split(",") if e.strip()]
    cache_mibs = tuple(int(x.strip()) for x in args.cache_mibs.split(",") if x.strip())
    doc = run_heldout_suite(
        args.manifest, args.pixels, args.gpt2, pts, args.out,
        engines=engines, cache_mibs=cache_mibs, cap_spec=args.cap, cpus=args.cpus,
        ingest_timeout=args.ingest_timeout, warm_timeout=args.warm_timeout, cold_timeout=args.cold_timeout,
        ckpt_dir=args.ckpt_dir, build_records=builds, rebuild_v2=args.rebuild_v2,
    )
    print(json.dumps({
        "dataset": doc["meta"]["dataset"],
        "runs": [
            {
                "engine": r["engine"],
                "suite": r["suite"],
                "cache_mib": r.get("cache_mib"),
                "status": r["status"],
                "disk_bytes": r.get("disk_bytes"),
                "warm_p50": r["warm_ms"]["p50"] if r.get("warm_ms") else None,
                "warm_p95": r["warm_ms"]["p95"] if r.get("warm_ms") else None,
                "cold_p50": r["cold_ms"]["p50"] if r.get("cold_ms") else None,
                "cold_p95": r["cold_ms"]["p95"] if r.get("cold_ms") else None,
                "mem_peak": r.get("memory_peak_bytes"),
                "vm_hwm": r.get("vm_hwm_bytes"),
            }
            for r in doc["runs"]
        ],
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

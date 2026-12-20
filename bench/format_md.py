"""format_md.py: converts a validated bench/ summary.json into deterministic GitHub
Markdown tables (environment header, Out-of-RAM CLI & HTTP, Spatial+Time with programmatic
max-across-queries footprint summary, HTTP/1.1, and Smoke) with sample-size-honest tail labels."""
import json
import pathlib
import sys

_BENCH_DIR = str(pathlib.Path(__file__).resolve().parent)
if _BENCH_DIR not in sys.path:
    sys.path.insert(0, _BENCH_DIR)

from config import validate_summary_json


def _md_esc(val):
    """Escapes Markdown table delimiters and newlines so arbitrary labels never break tables."""
    s = "" if val is None else str(val)
    return s.replace("\r\n", " ").replace("\n", " ").replace("\r", " ").replace("|", r"\|")


def _fmt_bytes(n):
    if n is None:
        return "n/a"
    if n >= 1024 * 1024 * 1024:
        return f"{n / (1024 ** 3):.2f} GiB"
    if n >= 1024 * 1024:
        return f"{n / (1024 ** 2):.1f} MiB"
    if n >= 1024:
        return f"{n / 1024:.1f} KiB"
    return f"{n} B"


def _fmt_lat(lat):
    """Formats p50 and a sample-size-honest tail metric:
    p99 only when n >= 100, p95 when 20 <= n < 100, max when 2 <= n < 20, single value when n == 1."""
    if not lat:
        return "n/a"
    n = int(lat.get("n", 0))
    if n <= 1:
        return f"{lat['p50']:.2f} (n=1)"
    if n >= 100:
        return f"{lat['p50']:.2f} / {lat['p99']:.2f} (p99, n={n})"
    if n >= 20:
        return f"{lat['p50']:.2f} / {lat['p95']:.2f} (p95, n={n})"
    tail = lat.get("max", lat["p99"])
    return f"{lat['p50']:.2f} / {tail:.2f} (max, n={n})"


def _fmt_status(run):
    st = run["status"]
    if st == "ok":
        return "ok"
    if st == "oom_killed":
        return "**OOMKilled**"
    if st in ("memory_limit", "ingest_timeout", "query_timeout", "disk_limit", "censored"):
        return f"**{_md_esc(st)}**"
    if st == "unsupported_query":
        return "unsupported"
    return f"error ({_md_esc(run.get('error', 'failed'))})"


def step30_engine_label(run):
    """Canonical Step 30 engine label distinguishing cache_mib ablations and v1.0.0 baseline."""
    eng = run["engine"]
    if eng == "gpstiles_v2" and run.get("cache_mib") is not None:
        return f"gpstiles_v2 (cache {int(run['cache_mib'])} MiB)"
    if eng == "gpstiles_v100":
        return "gpstiles_v100 (v1.0.0)"
    return eng


def fmt_heldout_warm(run):
    w = run.get("warm_ms")
    if not w:
        return _fmt_status(run)
    n = int(w["n"])
    if n >= 100:
        return f"{w['p50']:.2f} / {w['p95']:.2f} / {w['p99']:.2f} (n={n})"
    if n >= 20:
        return f"{w['p50']:.2f} / {w['p95']:.2f} (p95, n={n})"
    return f"{w['p50']:.2f} / {w.get('max', w['p99']):.2f} (max, n={n})"


def fmt_heldout_cold(run):
    c = run.get("cold_ms")
    if not c:
        return _fmt_status(run)
    n = int(c["n"])
    if n >= 20:
        return f"{c['p50']:.2f} / {c['p95']:.2f} (n={n})"
    return f"{c['p50']:.2f} / {c.get('max', c['p99']):.2f} (max, n={n})"


def fmt_heldout_parity(run):
    par = run.get("parity")
    if not isinstance(par, dict):
        return "n/a"
    if par.get("ok") is False:
        return "FAIL"
    if run.get("status") != "ok":
        return "n/a (incomplete)"
    kind = par.get("kind", "n/a")
    if kind == "pixels" and par.get("ok") is True:
        tv = int(par.get("tiles_verified", 0))
        tt = int(par.get("tiles_total", tv))
        return f"counts + {tv}/{tt} tiles OK"
    if kind == "count" and par.get("ok") is True:
        return "counts OK"
    return _md_esc(kind)


def fmt_heldout_class_cell(cls_rec):
    if not cls_rec:
        return "n/a"
    w = cls_rec.get("warm_ms")
    c = cls_rec.get("cold_ms")
    wc = int(cls_rec.get("warm_censored", 0))
    cc = int(cls_rec.get("cold_censored", 0))
    if not w:
        return "**censored**" if wc else "**timeout**"
    wstr = f"{w['p50']:.2f} / {w['p95']:.2f}"
    if wc > 0:
        wstr += f" ({cls_rec.get('warm_ok', 0)}/{cls_rec.get('n_boxes', 0)})"
    if c:
        cstr = f"cold {c['p50']:.2f}"
        if cc > 0:
            cstr += f" ({cls_rec.get('cold_ok', 0)} ok)"
        return f"{wstr} ({cstr})"
    return f"{wstr} (cold **censored**)" if cc else f"{wstr} (cold **timeout**)"


def _fmt_cap(cap_bytes):
    if not cap_bytes:
        return "n/a"
    gib = 1024 ** 3
    if cap_bytes % gib == 0:
        return f"{cap_bytes // gib} GiB"
    return f"{cap_bytes // (1024 ** 2)} MiB"


def summarize_time_footprints(tc_runs):
    """Computes per-(cap_bytes, engine) footprint maxima across ALL queries (never first-query only)."""
    grouped = {}
    order = []
    for r in tc_runs:
        if r.get("status") != "ok":
            continue
        key = (r.get("cap_bytes"), r["engine"])
        if key not in grouped:
            order.append(key)
            grouped[key] = {
                "cap_bytes": r.get("cap_bytes"),
                "engine": r["engine"],
                "disk_bytes": 0,
                "max_vm_hwm_bytes": 0,
                "max_rss_anon_bytes": None,
                "max_memory_peak_bytes": 0,
                "ingest_sec": None,
                "rss_scope": r.get("rss_scope", "engine process"),
                "queries": 0,
            }
        g = grouped[key]
        g["queries"] += 1
        g["disk_bytes"] = max(g["disk_bytes"], int(r.get("disk_bytes") or 0))
        g["max_vm_hwm_bytes"] = max(g["max_vm_hwm_bytes"], int(r.get("vm_hwm_bytes") or 0))
        g["max_memory_peak_bytes"] = max(g["max_memory_peak_bytes"], int(r.get("memory_peak_bytes") or 0))
        if isinstance(r.get("rss_anon_bytes"), int):
            g["max_rss_anon_bytes"] = (
                r["rss_anon_bytes"]
                if g["max_rss_anon_bytes"] is None
                else max(g["max_rss_anon_bytes"], r["rss_anon_bytes"])
            )
        if isinstance(r.get("ingest_sec"), (int, float)):
            g["ingest_sec"] = (
                float(r["ingest_sec"])
                if g["ingest_sec"] is None
                else max(g["ingest_sec"], float(r["ingest_sec"]))
            )
    return [grouped[k] for k in order]


def format_markdown(doc):
    """Renders a validated summary JSON dict into deterministic GitHub Markdown."""
    validate_summary_json(doc)
    meta = doc["meta"]
    dirty_tag = " (dirty)" if meta.get("dirty") else ""
    src_dirty_tag = ""
    if "src_dirty" in meta:
        src_dirty_tag = " · `src/` clean" if not meta["src_dirty"] else " · `src/` dirty"
    lines = [
        f"### Benchmark environment (`{_md_esc(meta['mode'])}`)",
        "",
        f"- **Git commit:** `{_md_esc(meta['git_sha'])}{dirty_tag}`{src_dirty_tag} · **Timestamp (UTC):** `{_md_esc(meta['timestamp_utc'])}`",
        f"- **Host / Docker:** `{_md_esc(meta['host'])}` (`{_md_esc(meta['arch'])}`) · Docker `{_md_esc(meta['docker_version'])}` · CPUs: `{meta.get('cpus', 'n/a')}`",
        "- **Cgroup v2 enforcement:** `--memory == --memory-swap` (`swap=0`), equal `--cpus`, sequential isolated containers, cold runs verified via `posix_fadvise(DONTNEED)` + `mincore()` (`total_pages > 0`, `0.0%` Linux-VM resident).",
    ]
    if isinstance(meta.get("manifest"), dict):
        mf = meta["manifest"]
        lines.append(
            f"- **Tile manifest:** `{len(mf.get('tiles', []))} tiles` (seed `{mf.get('seed')}`, sha256 `{str(mf.get('sha256', ''))[:16]}…`)"
        )
    if meta.get("manifest_sha256"):
        lines.append(
            f"- **Held-out manifest:** dataset `{_md_esc(meta.get('dataset_label', meta.get('dataset', '')))}` · "
            f"seed sha256 `{str(meta.get('seed_sha256', ''))[:16]}…` · manifest sha256 `{str(meta['manifest_sha256'])[:16]}…`"
        )
    if meta.get("v100_commit"):
        lines.append(
            f"- **v1.0.0 baseline:** tag `{_md_esc(meta.get('v100_tag', 'v1.0.0'))}` (`{_md_esc(str(meta['v100_commit'])[:12])}`)"
        )
    if isinstance(meta.get("engine_versions"), dict) and meta["engine_versions"]:
        vparts = [f"{_md_esc(k)}=`{_md_esc(v)}`" for k, v in sorted(meta["engine_versions"].items())]
        lines.append(f"- **Runtime versions:** {' · '.join(vparts)}")
    if meta.get("reproduce_cmd"):
        lines.append(f"- **Reproduce:** `{_md_esc(meta['reproduce_cmd'])}`")
    if meta.get("cold_cache_note"):
        lines.append(f"- **Cache note:** {_md_esc(meta['cold_cache_note'])}")
    lines.append("")

    by_suite = {}
    for run in doc["runs"]:
        by_suite.setdefault(run["suite"], []).append(run)

    for suite_key, title in (
        ("out_of_ram", "Out-of-RAM CLI Tile Render (`gpstiles render` / `datamaps-render`)"),
        ("out_of_ram_http", "Out-of-RAM Persistent HTTP Server (`gpstiles serve`)"),
        ("smoke", "5-Engine Smoke Verification"),
    ):
        runs = by_suite.get(suite_key)
        if not runs:
            continue
        lines.extend([
            f"#### {title}",
            "",
            "| Engine | Dataset | Cap | Status | File Size | `RssAnon` / `VmHWM` | `memory.peak` | VM-Cold p50 / tail (ms) | Warm p50 / tail (ms) | Parity |",
            "|---|---|---:|---|---:|---:|---:|---:|---:|---|",
        ])
        for r in runs:
            rss_anon = _fmt_bytes(r.get("rss_anon_bytes"))
            vm_hwm = _fmt_bytes(r.get("vm_hwm_bytes"))
            peak = _fmt_bytes(r.get("memory_peak_bytes"))
            parity = r.get("parity", {})
            p_kind = parity.get("kind", "n/a")
            if p_kind == "reference":
                p_str = "reference (v1)"
            elif parity.get("ok") is True and p_kind != "na":
                p_str = f"{_md_esc(p_kind)} OK"
            elif parity.get("ok") is False:
                p_str = "FAIL"
            else:
                p_str = _md_esc(p_kind)
            lines.append(
                f"| `{_md_esc(r['engine'])}` | {_md_esc(r.get('dataset', ''))} | {_fmt_cap(r.get('cap_bytes'))} | "
                f"{_fmt_status(r)} | {_fmt_bytes(r.get('disk_bytes'))} | {rss_anon} / {vm_hwm} | "
                f"{peak} | {_fmt_lat(r.get('cold_ms'))} | {_fmt_lat(r.get('warm_ms'))} | {p_str} |"
            )
        lines.append("")

    tc_runs = by_suite.get("time_compare")
    if tc_runs:
        caps_order = []
        tc_by_cap = {}
        for r in tc_runs:
            cb = r.get("cap_bytes")
            if cb not in tc_by_cap:
                caps_order.append(cb)
                tc_by_cap[cb] = []
            tc_by_cap[cb].append(r)

        for cb in caps_order:
            cap_runs = tc_by_cap[cb]
            cap_str = _fmt_cap(cb)
            lines.extend([
                f"#### Spatial + Time Filtering Head-to-Head ({cap_str} cap, exact count parity)",
                "",
                f"##### Footprint summary (max across all queries, {cap_str} cap)",
                "",
                "| Engine | Disk Size | Max `VmHWM` | Max `memory.peak` | Ingest (s) | RSS Scope |",
                "|---|---:|---:|---:|---:|---|",
            ])
            for fp in summarize_time_footprints(cap_runs):
                ing = f"{fp['ingest_sec']:.1f}" if fp["ingest_sec"] is not None else "n/a"
                lines.append(
                    f"| `{_md_esc(fp['engine'])}` | {_fmt_bytes(fp['disk_bytes'])} | "
                    f"{_fmt_bytes(fp['max_vm_hwm_bytes'])} | {_fmt_bytes(fp['max_memory_peak_bytes'])} | "
                    f"{ing} | {_md_esc(fp['rss_scope'])} |"
                )
            lines.extend([
                "",
                "| Query | `gpstiles_v2` warm (tile / VM-cold) ms | `clickhouse_morton` warm (VM-cold) ms | `clickhouse_time` warm (VM-cold) ms | `postgis` warm (VM-cold) ms | Exact Count |",
                "|---|---:|---:|---:|---:|---:|",
            ])
            order = []
            grouped = {}
            for r in cap_runs:
                q = r.get("query_label", "query")
                if q not in grouped:
                    order.append(q)
                    grouped[q] = {}
                grouped[q][r["engine"]] = r
            for q in order:
                g = grouped[q]
                cnt = "n/a"
                for e in ("gpstiles_v2", "clickhouse_morton", "clickhouse_time", "postgis"):
                    if e in g and isinstance(g[e].get("parity"), dict) and "value" in g[e]["parity"]:
                        cnt = f"{g[e]['parity']['value']:,}"
                        break

                def cell(eng):
                    rec = g.get(eng)
                    if not rec:
                        return "n/a"
                    if rec["status"] != "ok":
                        return _fmt_status(rec)
                    w = rec.get("warm_ms")
                    c = rec.get("cold_ms")
                    tw = rec.get("tile_warm_ms")
                    wn = int(w["n"]) if w else 0
                    if eng == "gpstiles_v2" and w and tw and c:
                        return f"{w['p50']:.2f} (tile {tw['p50']:.2f} / cold {c['p50']:.2f}, n={wn})"
                    if eng == "gpstiles_v2" and w and tw:
                        return f"{w['p50']:.2f} (tile {tw['p50']:.2f}, n={wn})"
                    if c and w:
                        return f"{w['p50']:.2f} (cold {c['p50']:.2f}, n={wn})"
                    if w:
                        return f"{w['p50']:.2f} (n={wn})"
                    if c:
                        return f"{c['p50']:.2f} (n=1)"
                    return "n/a"

                lines.append(
                    f"| {_md_esc(q)} | {cell('gpstiles_v2')} | {cell('clickhouse_morton')} | "
                    f"{cell('clickhouse_time')} | {cell('postgis')} | {cnt} |"
                )
            lines.append("")

    http_runs = by_suite.get("http")
    if http_runs:
        lines.extend([
            "#### HTTP/1.1 Server, Indexed PNG, `304`, and Export Isolation",
            "",
            "| Engine | Scenario | Cap | Status | PNG Bytes | p50 / tail (ms) | QPS | Isolation Ratio |",
            "|---|---|---:|---|---:|---:|---:|---:|",
        ])
        for r in http_runs:
            qps = f"{r['qps']:.0f}" if isinstance(r.get("qps"), (int, float)) else "n/a"
            iso = f"{r['isolation_ratio']:.2f}×" if isinstance(r.get("isolation_ratio"), (int, float)) else "n/a"
            png_b = f"{r['png_bytes']:,} B" if isinstance(r.get("png_bytes"), int) else "n/a"
            lines.append(
                f"| `{_md_esc(r['engine'])}` | {_md_esc(r.get('query_label', ''))} | {_fmt_cap(r.get('cap_bytes'))} | "
                f"{_fmt_status(r)} | {png_b} | {_fmt_lat(r.get('warm_ms'))} | {qps} | {iso} |"
            )
        lines.append("")

    b4_runs = by_suite.get("build_4g")
    if b4_runs:
        lines.extend([
            "#### 4 GiB (`swap=0`) Build & `gpstiles verify` Proof",
            "",
            "| Dataset | Engine | Cap | `--mem` | `--time-step` | Status | Output Size | Build (s) | `anon` Peak / `VmHWM` | `memory.peak` (incl. page cache) | `oom_kill` | `verify` (s) |",
            "|---|---|---:|---|---:|---|---:|---:|---:|---:|---:|---:|",
        ])
        for r in b4_runs:
            ts = f"{int(r['time_step'])}s" if r.get("time_step") is not None else "n/a"
            el = f"{float(r['elapsed_sec']):.2f}" if isinstance(r.get("elapsed_sec"), (int, float)) else "n/a"
            vs = f"{float(r['verify_sec']):.2f}" if isinstance(r.get("verify_sec"), (int, float)) else "n/a"
            anon_hwm = f"{_fmt_bytes(r.get('anon_peak_bytes'))} / {_fmt_bytes(r.get('vm_hwm_bytes'))}"
            lines.append(
                f"| {_md_esc(r.get('dataset', ''))} | `{_md_esc(r['engine'])}` | {_fmt_cap(r.get('cap_bytes'))} | "
                f"`{_md_esc(r.get('mem_arg', 'n/a'))}` | {ts} | {_fmt_status(r)} | {_fmt_bytes(r.get('disk_bytes'))} | "
                f"{el} | {anon_hwm} | {_fmt_bytes(r.get('memory_peak_bytes'))} | {int(r.get('oom_kill_count', 0))} | {vs} |"
            )
        lines.append("")

    ho_runs = by_suite.get("held_out")
    if ho_runs:
        ds_lbl = _md_esc(ho_runs[0].get("dataset", meta.get("dataset_label", "")))
        cap_lbl = _fmt_cap(ho_runs[0].get("cap_bytes"))
        lines.extend([
            f"#### Held-Out Spatio-Temporal Benchmark ({ds_lbl}, {cap_lbl} cap, `swap=0`)",
            "",
            "| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |",
            "|---|---|---:|---:|---:|---:|---:|---:|---|",
        ])
        for r in ho_runs:
            ing = f"{float(r['ingest_sec']):.1f}" if isinstance(r.get("ingest_sec"), (int, float)) else "n/a"
            lines.append(
                f"| `{_md_esc(step30_engine_label(r))}` | {_fmt_status(r)} | {_fmt_bytes(r.get('disk_bytes'))} | "
                f"{ing} | {_fmt_bytes(r.get('vm_hwm_bytes'))} | {_fmt_bytes(r.get('memory_peak_bytes'))} | "
                f"{fmt_heldout_warm(r)} | {fmt_heldout_cold(r)} | {fmt_heldout_parity(r)} |"
            )
        lines.append("")

        class_order = ("wide_1d", "wide_1h", "city_1d", "city_1h", "local_1d", "local_1h")
        have_classes = any(isinstance((r.get("held_out") or {}).get("by_class"), dict) for r in ho_runs)
        if have_classes:
            hdr = ["Class"] + [f"`{_md_esc(step30_engine_label(r))}`" for r in ho_runs]
            sep = ["---"] + ["---:"] * len(ho_runs)
            lines.extend([
                f"##### Per-class warm p50 / p95 (VM-cold p50) ms — {ds_lbl}",
                "",
                "| " + " | ".join(hdr) + " |",
                "| " + " | ".join(sep) + " |",
            ])
            for cls in class_order:
                row = [f"`{cls}`"]
                for r in ho_runs:
                    bc = (r.get("held_out") or {}).get("by_class") or {}
                    if cls in bc:
                        row.append(fmt_heldout_class_cell(bc[cls]))
                    else:
                        row.append(_fmt_status(r))
                lines.append("| " + " | ".join(row) + " |")
            lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def main(argv):
    if len(argv) != 2:
        print("usage: python3 -I -B bench/format_md.py SUMMARY.json", file=sys.stderr)
        return 2
    with open(argv[1], "r", encoding="utf-8") as f:
        doc = json.load(f)
    sys.stdout.write(format_markdown(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

#!/bin/bash
# step-30.sh: validates step 30 (DESIGN §12.9, TESTING.md §9):
#   - All 6 frozen Step 30 held-out manifests & 4 GiB (swap=0) 5-engine benchmark JSONs
#     (bench/results/step30/{queries,bench}_{tdrive,nyc,ais}.json): schema v2, manifest SHA-256,
#     0 count/pixel mismatches, build_4g oom_kill==0 & verify checksums=verified, AIS 1.2B
#     out-of-RAM (> 4 GiB) + warm p50 <= 50 ms & p95 <= 100 ms (aggregate & all 6 classes),
#     and zero leaked developer home paths.
#   - Cell-for-cell verification of BOTH README.md (demo-first, Stage 7 tables, code line anchors,
#     Step 23 literal guards) and bench/README.md (all 3 datasets' build_4g, headline, and 6-class
#     tables) against bench/results/step30/bench_*.json, with built-in negative tampering regressions.
#   - Multi-arch release packaging (tools/release.sh): native make release-test, byte-for-byte
#     SOURCE_DATE_EPOCH reproducibility, <= 524,288 B stripped, zlib-only deps, 0 sanitizer/fault/fuzz
#     symbols, plus Linux arm64 & x86_64 Docker --package-only reproducibility when Docker is available.
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step30.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

# 1. Validate frozen Step 30 manifests, benchmark JSONs, README.md, and bench/README.md cell-for-cell.
python3 -I -B - "$ROOT" <<'PY' || fail "Step 30 JSON / README / bench/README verification failed"
import json, pathlib, re, sys

root = pathlib.Path(sys.argv[1])
sys.path.insert(0, str(root / "bench"))
import config, format_md, queries

EXPECTED_SEED = "gpstiles-step30-v2.0-heldout-20261219"
EXPECTED_SEED_SHA = "031ec071ee6acf9bbf07b5e5b36ec9cf5cfd8bcc036872f667c8c6c496f8fa96"
CAP_4G = 4 * 1024 ** 3
CLASSES = ("wide_1d", "wide_1h", "city_1d", "city_1h", "local_1d", "local_1h")
DATASETS = (
    ("tdrive", "T-Drive 10.1M"),
    ("nyc", "NYC Taxi 668M"),
    ("ais", "NOAA AIS 1.2B"),
)

def clean_cell(s):
    return s.strip().replace("**", "").replace("`", "")

def parse_table_after(text, heading):
    pos = text.find(heading)
    assert pos >= 0, f"heading not found: {heading}"
    lines = text[pos:].splitlines()
    rows = []
    in_tbl = False
    for ln in lines:
        s = ln.strip()
        if s.startswith("|"):
            in_tbl = True
            cells = [clean_cell(c) for c in s.strip("|").split("|")]
            if all(set(c) <= set("-:") and c for c in cells):
                continue
            rows.append(cells)
        elif in_tbl:
            break
    assert len(rows) >= 2, f"table empty after {heading}"
    return rows[0], rows[1:]

# 1a. Validate all 6 committed Step 30 JSON files.
manifests = {}
docs = {}
for ds_key, ds_lbl in DATASETS:
    qp = root / "bench/results/step30" / f"queries_{ds_key}.json"
    bp = root / "bench/results/step30" / f"bench_{ds_key}.json"
    assert qp.is_file(), f"missing manifest: {qp}"
    assert bp.is_file(), f"missing benchmark summary: {bp}"
    qtxt = qp.read_text(encoding="utf-8")
    btxt = bp.read_text(encoding="utf-8")
    assert "/Users/" not in qtxt and "/home/" not in qtxt, f"leaked host path in {qp}"
    assert "/Users/" not in btxt and "/home/" not in btxt, f"leaked host path in {bp}"

    mf = json.loads(qtxt)
    queries.validate_manifest(mf)
    assert mf["seed"] == EXPECTED_SEED and mf["seed_sha256"] == EXPECTED_SEED_SHA
    assert mf["dataset"] == ds_key and mf["dataset_label"] == ds_lbl
    assert isinstance(mf.get("oracle_sha256"), str) and len(mf["oracle_sha256"]) == 64
    if ds_key in ("tdrive", "ais"):
        assert int(mf["total_edge_ambig"]) == 0, (ds_key, mf["total_edge_ambig"])
    else:
        assert 0 <= int(mf["total_edge_ambig"]) <= 50000, (ds_key, mf["total_edge_ambig"])
    assert len(mf["classes"]) == 6 and len(mf["tile_queries"]) == 18
    main_qs = [q for q in mf["queries"] if q["class"] in mf["classes"]]
    assert len(main_qs) == 600, (ds_key, len(main_qs))
    assert all(int(q["expected_count"]) > 0 for q in main_qs), f"{ds_key} has zero-count main query"
    manifests[ds_key] = mf

    doc = json.loads(btxt)
    config.validate_summary_json(doc)
    assert doc["schema_version"] == 2
    meta = doc["meta"]
    assert meta["mode"] == "held-out" and meta["dataset"] == ds_key and meta["dataset_label"] == ds_lbl
    assert meta["seed"] == EXPECTED_SEED and meta["seed_sha256"] == EXPECTED_SEED_SHA
    assert meta["manifest_sha256"] == mf["manifest_sha256"]
    assert meta.get("oracle_sha256") == mf["oracle_sha256"], (ds_key, meta.get("oracle_sha256"), mf["oracle_sha256"])
    assert meta["v100_commit"] == config.V100_COMMIT
    assert meta["caps"] == ["4g"] and meta["cpus"] == 4

    # Idempotent format_md output
    md1 = format_md.format_markdown(doc)
    md2 = format_md.format_markdown(doc)
    assert md1 == md2 and "Held-Out Spatio-Temporal Benchmark" in md1

    # Validate build_4g + held_out invariants
    b4 = [r for r in doc["runs"] if r["suite"] == "build_4g"]
    ho = [r for r in doc["runs"] if r["suite"] == "held_out"]
    assert len(b4) == 1, (ds_key, len(b4))
    br = b4[0]
    assert br["status"] == "ok" and br["cap_bytes"] == CAP_4G and br["swap_bytes"] == 0
    assert br["dataset"] == ds_lbl and int(br["time_step"]) == int(mf["time_step"]), (ds_key, br)
    assert br["oom_kill_count"] == 0
    assert 100 * 1024 * 1024 < br["anon_peak_bytes"] < CAP_4G, (ds_key, br["anon_peak_bytes"])
    assert 100 * 1024 * 1024 < br["vm_hwm_bytes"] < CAP_4G, (ds_key, br["vm_hwm_bytes"])
    assert 0 < br["memory_peak_bytes"] <= CAP_4G, (ds_key, br["memory_peak_bytes"])
    assert 0 < br["verify_memory_peak_bytes"] <= CAP_4G, (ds_key, br["verify_memory_peak_bytes"])
    vline = br.get("verify_line", "")
    assert "checksums=verified" in vline, (ds_key, vline)
    assert f"points={int(mf['raw_valid_count'])}" in vline, (ds_key, vline, mf["raw_valid_count"])
    if ds_key == "ais":
        assert br["disk_bytes"] > CAP_4G, f"AIS .gpt2 must exceed 4 GiB cap: {br['disk_bytes']}"

    by_eng = {format_md.step30_engine_label(r): r for r in ho}
    for req_eng in ("gpstiles_v2 (cache 64 MiB)", "gpstiles_v100 (v1.0.0)", "clickhouse_morton", "clickhouse_time", "postgis"):
        assert req_eng in by_eng, (ds_key, req_eng, sorted(by_eng))
    if ds_key in ("nyc", "ais"):
        assert "gpstiles_v2 (cache 512 MiB)" in by_eng, (ds_key, sorted(by_eng))

    for lbl, r in by_eng.items():
        assert r["dataset"] == ds_lbl, (ds_key, lbl, r.get("dataset"))
        assert r["manifest_sha256"] == mf["manifest_sha256"], (ds_key, lbl)
        assert r.get("oracle_sha256") == mf["oracle_sha256"], (ds_key, lbl, r.get("oracle_sha256"))
        assert r.get("bench_sha") == meta["bench_sha"], (ds_key, lbl, r.get("bench_sha"), meta["bench_sha"])
        assert meta["image_digests"].get(r["engine"]) == r["image_digest"], (ds_key, lbl)
        assert r["cap_bytes"] == CAP_4G and r["swap_bytes"] == 0
        assert 0 < r["memory_peak_bytes"] <= CAP_4G, (ds_key, lbl, r["memory_peak_bytes"])
        assert r.get("pre_warm_resident_pages") == 0 and int(r.get("pre_warm_total_pages", 0)) > 0, (ds_key, lbl)
        if r["engine"] in ("gpstiles_v2", "gpstiles_v100"):
            assert r["status"] == "ok", (ds_key, lbl, r["status"])
            assert r["disk_bytes"] == br["disk_bytes"], (ds_key, lbl, r["disk_bytes"], br["disk_bytes"])
            assert r["oom_kill_count"] == 0
            assert r["cold_resident_pages"] == 0 and r["cold_total_pages"] > 0
            par = r["parity"]
            assert par["kind"] == "pixels" and par["ok"] is True
            assert par["count_mismatches"] == 0 and par["pixel_mismatches"] == 0
            assert par["tiles_verified"] == 18 and par["tiles_total"] == 18
            assert par["pixels_checked"] == 18 * 65536
        if r["status"] == "ok":
            assert r["oom_kill_count"] == 0
            assert r["cold_resident_pages"] == 0 and r["cold_total_pages"] > 0
            par = r["parity"]
            assert par["ok"] is True and par["count_mismatches"] == 0
            ho_m = r["held_out"]
            assert r["warm_ms"]["n"] == 600 and r["cold_ms"]["n"] == 120, (ds_key, lbl)
            assert ho_m["aggregate_warm_ok"] == 600 and ho_m["aggregate_warm_censored"] == 0, (ds_key, lbl)
            assert ho_m["aggregate_cold_ok"] == 120 and ho_m["aggregate_cold_censored"] == 0, (ds_key, lbl)
            assert ho_m["aggregate_warm_ms"] == r["warm_ms"], (ds_key, lbl)
            assert ho_m["aggregate_cold_ms"] == r["cold_ms"], (ds_key, lbl)
            for cls in CLASSES:
                cobj = ho_m["by_class"][cls]
                assert cobj["warm_ok"] == 100 and cobj["warm_censored"] == 0, (ds_key, lbl, cls)
                assert cobj["cold_ok"] == 20 and cobj["cold_censored"] == 0, (ds_key, lbl, cls)
            if r["engine"] == "clickhouse_morton":
                gp = r.get("granule_pruning", {})
                for cls in CLASSES:
                    assert cls in gp, (ds_key, cls, gp)
                    assert 0 < int(gp[cls]["selected"]) < int(gp[cls]["total"]), (ds_key, cls, gp[cls])

    # Pre-declared AIS 1.2B latency gate (DESIGN §12.9)
    if ds_key == "ais":
        g64 = by_eng["gpstiles_v2 (cache 64 MiB)"]
        assert g64["warm_ms"]["p50"] <= 50.0, g64["warm_ms"]
        assert g64["warm_ms"]["p95"] <= 100.0, g64["warm_ms"]
        bc = g64["held_out"]["by_class"]
        for cls in CLASSES:
            assert bc[cls]["warm_ms"]["p50"] <= 50.0, (cls, bc[cls]["warm_ms"])
            assert bc[cls]["warm_ms"]["p95"] <= 100.0, (cls, bc[cls]["warm_ms"])

    docs[ds_key] = doc

def verify_build4g_table(text, heading):
    _, rows = parse_table_after(text, heading)
    by_ds = {r[0]: r for r in rows}
    assert len(by_ds) == 3, rows
    for ds_key, ds_lbl in DATASETS:
        br = [r for r in docs[ds_key]["runs"] if r["suite"] == "build_4g"][0]
        assert ds_lbl in by_ds, (ds_lbl, list(by_ds))
        row = by_ds[ds_lbl]
        assert row[1] == br["mem_arg"], (ds_lbl, row[1], br["mem_arg"])
        assert row[2] == f"{int(br['time_step'])}s", (ds_lbl, row[2])
        assert row[3] == format_md._fmt_bytes(br["disk_bytes"]), (ds_lbl, row[3])
        assert row[4] == f"{float(br['elapsed_sec']):.2f}s", (ds_lbl, row[4])
        exp_anon_hwm = f"{format_md._fmt_bytes(br['anon_peak_bytes'])} / {format_md._fmt_bytes(br['vm_hwm_bytes'])}"
        assert row[5] == exp_anon_hwm, (ds_lbl, row[5], exp_anon_hwm)
        assert row[6] == format_md._fmt_bytes(br["memory_peak_bytes"]), (ds_lbl, row[6])
        assert row[7] == str(int(br["oom_kill_count"])), (ds_lbl, row[7])
        assert row[8] == f"{float(br['verify_sec']):.2f}s", (ds_lbl, row[8])

def verify_headline_table(text, heading, ds_key):
    _, rows = parse_table_after(text, heading)
    ho = [r for r in docs[ds_key]["runs"] if r["suite"] == "held_out"]
    by_eng = {r[0]: r for r in rows}
    assert len(by_eng) == len(ho), (ds_key, len(by_eng), len(ho))
    for r in ho:
        elbl = format_md.step30_engine_label(r)
        assert elbl in by_eng, (ds_key, elbl, list(by_eng))
        row = by_eng[elbl]
        assert row[1] == clean_cell(format_md._fmt_status(r)), (ds_key, elbl, row[1])
        assert row[2] == format_md._fmt_bytes(r.get("disk_bytes")), (ds_key, elbl, row[2])
        exp_ing = f"{float(r['ingest_sec']):.1f}" if isinstance(r.get("ingest_sec"), (int, float)) else "n/a"
        assert row[3] == exp_ing, (ds_key, elbl, row[3], exp_ing)
        assert row[4] == format_md._fmt_bytes(r.get("vm_hwm_bytes")), (ds_key, elbl, row[4])
        assert row[5] == format_md._fmt_bytes(r.get("memory_peak_bytes")), (ds_key, elbl, row[5])
        assert row[6] == clean_cell(format_md.fmt_heldout_warm(r)), (ds_key, elbl, row[6])
        assert row[7] == clean_cell(format_md.fmt_heldout_cold(r)), (ds_key, elbl, row[7])
        assert row[8] == clean_cell(format_md.fmt_heldout_parity(r)), (ds_key, elbl, row[8])

def verify_per_class_table(text, heading, ds_key):
    hdr, rows = parse_table_after(text, heading)
    ho = [r for r in docs[ds_key]["runs"] if r["suite"] == "held_out"]
    exp_hdr = ["Class"] + [format_md.step30_engine_label(r) for r in ho]
    assert hdr == exp_hdr, (ds_key, hdr, exp_hdr)
    by_cls = {r[0]: r for r in rows}
    assert tuple(r[0] for r in rows) == CLASSES, (ds_key, [r[0] for r in rows])
    for cls in CLASSES:
        row = by_cls[cls]
        for idx, r in enumerate(ho, start=1):
            bc = (r.get("held_out") or {}).get("by_class") or {}
            exp = clean_cell(format_md.fmt_heldout_class_cell(bc[cls])) if cls in bc else clean_cell(format_md._fmt_status(r))
            assert row[idx] == exp, (ds_key, cls, format_md.step30_engine_label(r), row[idx], exp)

def verify_granule_table(text, heading):
    hdr, rows = parse_table_after(text, heading)
    assert hdr == ["Dataset", "Total Granules", *CLASSES], hdr
    by_ds = {r[0]: r for r in rows}
    assert len(by_ds) == 3, rows
    for ds_key, ds_lbl in DATASETS:
        chm = [r for r in docs[ds_key]["runs"] if r["suite"] == "held_out" and r["engine"] == "clickhouse_morton"][0]
        gp = chm["granule_pruning"]
        row = by_ds[ds_lbl]
        tot = int(gp[CLASSES[0]]["total"])
        assert row[1] == f"{tot:,}", (ds_lbl, row[1], tot)
        for idx, cls in enumerate(CLASSES, start=2):
            assert int(gp[cls]["total"]) == tot
            assert row[idx] == f"{int(gp[cls]['selected']):,}", (ds_lbl, cls, row[idx], gp[cls])

def verify_docs(readme_txt, bench_readme_txt):
    assert "/Users/" not in readme_txt and "/home/" not in readme_txt, "leaked host path in README.md"
    assert "/Users/" not in bench_readme_txt and "/home/" not in bench_readme_txt, "leaked host path in bench/README.md"

    # Demo-first README ordering + Step 23 literal guards before <details>
    p_demo = readme_txt.find("make demo")
    p_bench = readme_txt.find("## Benchmarks")
    p_how = readme_txt.find("## How it works")
    assert 0 <= p_demo < p_bench and p_demo < p_how, (p_demo, p_bench, p_how)
    assert "gpstiles-2.0.0-" in readme_txt[:p_bench], "README top must include prebuilt release archive quickstart"

    p_det = readme_txt.find("#### 1a. Persistent HTTP server")
    assert p_det > 0, "README missing collapsed Step 23 historical section"
    pre_s23 = readme_txt[:p_det]
    for lit in ("13.23", "28.8×", "| **OSM 2.68B** | 2 GiB | `gpstiles_v2` |"):
        assert lit not in pre_s23, f"Step 23 negative-test literal {lit!r} appeared above Step 23 tables!"

    # Verify all src/*.c#L<N> code anchors in README.md point to exact symbol declarations!
    anchor_checks = {
        "src/geo.c": "geo_code(",
        "src/render.c": "count_cell(",
        "src/for64.c": "for64_encode_super(",
        "src/wm.c": "wm_range_count_many(",
        "src/server.c": "server_run(",
    }
    for rel, sym in anchor_checks.items():
        m = re.search(re.escape(rel) + r"#L(\d+)", readme_txt)
        assert m, f"README missing code anchor {rel}#L..."
        ln = int(m.group(1))
        src_lines = (root / rel).read_text(encoding="utf-8").splitlines()
        assert 1 <= ln <= len(src_lines) and sym in src_lines[ln - 1], f"{rel}:{ln} missing {sym}"

    # Verify Stage 7 tables in README.md cell-for-cell
    verify_build4g_table(readme_txt, "### 4 GiB (`swap=0`) build & `gpstiles verify` proof")
    verify_headline_table(readme_txt, "#### NOAA AIS 1.2B", "ais")
    verify_headline_table(readme_txt, "#### NYC Taxi 668M", "nyc")
    verify_headline_table(readme_txt, "#### T-Drive 10.1M", "tdrive")

    # Verify ALL tables in bench/README.md cell-for-cell (build_4g + 3 headline + 3 per-class + granule pruning!)
    verify_build4g_table(bench_readme_txt, "## 1. 4 GiB (`swap=0`) Build & `gpstiles verify` Proof")
    for ds_key, ds_lbl in DATASETS:
        verify_headline_table(bench_readme_txt, f"### Headline ({ds_lbl})", ds_key)
        verify_per_class_table(bench_readme_txt, f"### Per-class breakdown ({ds_lbl})", ds_key)
        assert manifests[ds_key]["manifest_sha256"][:16] in bench_readme_txt
    verify_granule_table(bench_readme_txt, "## 5. ClickHouse Morton Granule Pruning (`EXPLAIN indexes = 1`)")
    assert EXPECTED_SEED_SHA in bench_readme_txt

readme_txt = (root / "README.md").read_text(encoding="utf-8")
bench_readme_txt = (root / "bench/README.md").read_text(encoding="utf-8")
verify_docs(readme_txt, bench_readme_txt)

# Built-in negative tampering regressions (must mutate non-vacuously and MUST fail!)
ais_g64 = [r for r in docs["ais"]["runs"] if r["suite"] == "held_out" and r["engine"] == "gpstiles_v2" and r.get("cache_mib") == 64][0]
ais_warm_str = format_md.fmt_heldout_warm(ais_g64)
ais_wide_str = format_md.fmt_heldout_class_cell(ais_g64["held_out"]["by_class"]["wide_1d"])
ais_b4 = [r for r in docs["ais"]["runs"] if r["suite"] == "build_4g"][0]
ais_b4_sec = f"{float(ais_b4['elapsed_sec']):.2f}s"
ais_chm = [r for r in docs["ais"]["runs"] if r["suite"] == "held_out" and r["engine"] == "clickhouse_morton"][0]
ais_gp_tot = f"{int(ais_chm['granule_pruning']['wide_1d']['total']):,}"

muts = [
    ("readme_ais_warm", readme_txt.replace(ais_warm_str, "99.99 / 99.99 / 99.99 (n=600)", 1), bench_readme_txt),
    ("readme_ais_build_sec", readme_txt.replace(ais_b4_sec, "1.00s", 1), bench_readme_txt),
    ("bench_readme_per_class", readme_txt, bench_readme_txt.replace(ais_wide_str, "0.01 / 0.02 (cold 0.03)", 1)),
    ("bench_readme_granules", readme_txt, bench_readme_txt.replace(ais_gp_tot, "999,999", 1)),
    ("readme_swap_v2_ch", readme_txt.replace("`gpstiles_v2 (cache 64 MiB)`", "`__SWAP__`", 1)
                                     .replace("`clickhouse_time`", "`gpstiles_v2 (cache 64 MiB)`", 1)
                                     .replace("`__SWAP__`", "`clickhouse_time`", 1), bench_readme_txt),
]
for mname, mr, mb in muts:
    assert (mr != readme_txt) or (mb != bench_readme_txt), f"vacuous mutation {mname}"
    caught = False
    try:
        verify_docs(mr, mb)
    except AssertionError:
        caught = True
    assert caught, f"Step 30 doc verifier failed to reject {mname}!"
PY
ok "Step 30 manifests, 4 GiB 5-engine JSONs (T-Drive/NYC/AIS), README.md, and bench/README.md verified cell-for-cell (+ 5 tampering regressions rejected)"

# Portable SHA-256 helper (works on both macOS and Linux CI).
sha256_file() {
    if command -v sha256sum > /dev/null 2>&1; then
        sha256sum "$@"
    else
        shasum -a 256 "$@"
    fi
}
sha256_check() {
    if command -v sha256sum > /dev/null 2>&1; then
        sha256sum -c "$@"
    else
        shasum -a 256 -c "$@"
    fi
}

# 2. Native release-test + byte-for-byte SOURCE_DATE_EPOCH reproducibility + <= 512 KiB stripped check.
tags_before=$(git tag 2> /dev/null | sort)
dist_before=$(cd dist 2> /dev/null && sha256_file * 2> /dev/null || true)
rel_out=$(make --no-print-directory release-test 2>&1) || fail "make release-test failed: $(echo "$rel_out" | tail -10)"
echo "$rel_out" | grep -q '^release: smoke test green on the unpacked package' || fail "missing smoke green line"
[ "$(git tag 2> /dev/null | sort)" = "$tags_before" ] || fail "release-test modified git tags"
[ "$(cd dist 2> /dev/null && sha256_file * 2> /dev/null || true)" = "$dist_before" ] || fail "release-test modified dist/"

mkdir -p "$work/repro1" "$work/repro2"
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/repro1" > "$work/r1.log" 2>&1 ||
    fail "repro build 1 failed: $(tail -10 "$work/r1.log")"
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/repro2" > "$work/r2.log" 2>&1 ||
    fail "repro build 2 failed: $(tail -10 "$work/r2.log")"
t1=$(ls "$work/repro1"/gpstiles-test-*.tar.gz)
t2=$(ls "$work/repro2"/gpstiles-test-*.tar.gz)
(cd "$work/repro1" && sha256_check "$(basename "$t1").sha256" > /dev/null) || fail "repro1 .sha256 verification failed"
(cd "$work/repro2" && sha256_check "$(basename "$t2").sha256" > /dev/null) || fail "repro2 .sha256 verification failed"
h1=$(sha256_file "$t1" | awk '{print $1}')
h2=$(sha256_file "$t2" | awk '{print $1}')
[ "$h1" = "$h2" ] || fail "native release tarball not reproducible: $h1 != $h2"
ok "native release-test + byte-for-byte SOURCE_DATE_EPOCH reproducibility + .sha256 green ($(basename "$t1"), sha256=${h1:0:16}...)"

# 3. Cross-arch Linux arm64 & x86_64 Docker --package-only reproducibility + smoke (when Docker + CI images exist).
if [ "${STEP30_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (Linux Docker release-test): STEP30_SKIP_DOCKER=1"
    skipped=1
elif command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    host_m=$(uname -m)
    for pair in "linux/arm64:gpstiles-ci-arm64:latest:arm64" "linux/amd64:gpstiles-ci-amd64:latest:x86_64"; do
        plat="${pair%%:*}"
        rest="${pair#*:}"
        img="${rest%:*}"
        want_m="${rest##*:}"
        exec_mode="native"
        if [ "$want_m" = "arm64" ] && [ "$host_m" != "arm64" ] && [ "$host_m" != "aarch64" ]; then
            exec_mode="emulated on $host_m"
        elif [ "$want_m" = "x86_64" ] && [ "$host_m" != "x86_64" ] && [ "$host_m" != "amd64" ]; then
            exec_mode="emulated on $host_m"
        fi
        if docker image inspect "$img" > /dev/null 2>&1; then
            d_out=$(docker run --rm --platform "$plat" -v "$ROOT:/src:ro" "$img" bash -euo pipefail -c '
                mkdir -p /tmp/repo /tmp/o1 /tmp/o2
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/o1 >/dev/null
                SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/o2 >/dev/null
                t1=$(ls /tmp/o1/gpstiles-test-*.tar.gz)
                t2=$(ls /tmp/o2/gpstiles-test-*.tar.gz)
                (cd /tmp/o1 && sha256sum -c "$(basename "$t1").sha256" >/dev/null)
                (cd /tmp/o2 && sha256sum -c "$(basename "$t2").sha256" >/dev/null)
                h1=$(sha256sum "$t1" | awk "{print \$1}")
                h2=$(sha256sum "$t2" | awk "{print \$1}")
                [ "$h1" = "$h2" ] || { echo "MISMATCH $h1 != $h2" >&2; exit 1; }
                echo "$(basename "$t1") sha256=${h1:0:16}..."
            ' 2>&1) || fail "Docker $plat release reproducibility failed: $d_out"
            ok "Docker $plat ($exec_mode) release-test + byte-for-byte reproducibility + .sha256 green ($d_out)"
        else
            echo "  SKIPPED ($plat release-test): Docker image $img not built locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (Linux Docker release-test): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 30 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 30 VALIDATION PASSED"
fi

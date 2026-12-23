#!/bin/bash
# step-23.sh: validates step 23 (DESIGN §12.8, TESTING.md §9): make release-test (v1 + timed v2 .gpt2 + ETag/304),
# disposable-repo VERSION=1.0.0 release verification (self-contained git identity, no tag/dist change in real repo),
# offline row-by-row/cell-for-cell README-vs-bench/results/*.json diff + step-19.sh anchor verification, and
# Dockerized 2 GiB / 4 GiB 5-engine bench/ smoke suite with exact-matrix validation (cleanly SKIPPED without Docker).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step23.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
duckdb_for_releases

# 1. Pre-approval release-test (runs independently of Docker; never touches tags or dist/).
tags_before=$(git tag 2> /dev/null | sort)
dist_before=$(cd dist 2> /dev/null && shasum -a 256 * 2> /dev/null)
rel_out=$(make --no-print-directory release-test 2>&1) || fail "make release-test failed: $(echo "$rel_out" | tail -5)"
echo "$rel_out" | grep -q '^release: smoke test green on the unpacked package' || fail "missing smoke green line: $rel_out"
[ "$(git tag 2> /dev/null | sort)" = "$tags_before" ] || fail "release-test modified git tags"
[ "$(cd dist 2> /dev/null && shasum -a 256 * 2> /dev/null)" = "$dist_before" ] || fail "release-test modified dist/"
ok "make release-test passed (v1 .gpt + timed v2 .gpt2 + ETag/304 smoke green; tags & dist/ untouched)"

# 2. Literal VERSION=1.0.0 release dry run inside a disposable git repo copy (never tags the real repo!).
try="$work/repo"
mkdir -p "$try" && \
    rsync -a --exclude /data --exclude /build --exclude /dist --exclude /.git --exclude /.review --exclude /.claude ./ "$try/" && \
    (cd "$try" && GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null git init -q && \
     git config user.name step23 && git config user.email step23@example.invalid && \
     git config core.hooksPath /dev/null && \
     GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null git add -A && \
     GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null git commit -qm "step 23 v1.0.0 dry run") ||
    fail "could not create disposable git repo"
(cd "$try" && GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null \
    make --no-print-directory -s release VERSION=1.0.0 > "$work/rel100.out" 2>&1) ||
    fail "disposable make release VERSION=1.0.0 failed: $(tail -5 "$work/rel100.out")"
[ "$(git -C "$try" cat-file -t v1.0.0)" = tag ] || fail "v1.0.0 is not an annotated tag"
(cd "$try/dist" && shasum -a 256 -c gpstiles-1.0.0-macos-*.tar.gz.sha256 > /dev/null 2>&1) ||
    fail "v1.0.0 sha256 verification failed"
pkg100=$(ls "$try"/dist/gpstiles-1.0.0-macos-*.tar.gz 2> /dev/null)
[ -s "$pkg100" ] || fail "missing v1.0.0 tarball in disposable dist/"
ok "disposable VERSION=1.0.0 release verified: $(basename "$pkg100") + .sha256 + annotated tag v1.0.0"

# 3. Offline row-by-row, cell-for-cell README.md verification against bench/results/*.json + step-19.sh anchors.
python3 -I -B - "$ROOT" <<'PY' || fail "README row-by-row/cell-for-cell verification failed"
import json, pathlib, re, sys

root = pathlib.Path(sys.argv[1])
sys.path.insert(0, str(root / "bench"))
import config, format_md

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

def fmt_pair(lat):
    n = int(lat["n"])
    if n >= 100:
        return f"{lat['p50']:.2f} / {lat['p99']:.2f} (p99, n={n})"
    if n >= 20:
        return f"{lat['p50']:.2f} / {lat['p95']:.2f} (p95, n={n})"
    return f"{lat['p50']:.2f} / {lat['max']:.2f} (max, n={n})"

def verify_readme_against_results(readme, bench_readme, render_c_lines, docs):
    # Preserve step-19.sh anchors in README.md
    m = re.search(r"src/render\.c#L(\d+)", readme)
    assert m, "README.md missing src/render.c#L... link"
    ln = int(m.group(1))
    assert "count_cell(" in render_c_lines[ln - 1], f"src/render.c:{ln} does not declare count_cell("
    sec = readme.split("### Compared with tools you may know", 1)[1].split("\n## ", 1)[0]
    assert "github.com/e-n-f/datamaps" in sec and "github.com/ClickHouse/adsb.exposed" in sec

    # Historical Step 23 baseline tables live in bench/README.md §8
    # 1a. Persistent HTTP server table (exact 8 rows keyed by (dataset, cap, engine))
    _, rows_1a = parse_table_after(bench_readme, "#### 1a. Persistent HTTP server")
    map_1a = {(r[0], r[1], r[2]): r for r in rows_1a}
    exp_1a = []
    for fn in ("oor_osm.json", "oor_nyc.json", "datamaps_tdrive.json"):
        for r in docs[fn]["runs"]:
            if r["suite"] == "out_of_ram_http":
                exp_1a.append(r)
    assert len(map_1a) == len(exp_1a) == 8, (len(map_1a), len(exp_1a))
    for r in exp_1a:
        assert r["status"] == "ok" and r["cold_resident_pages"] == 0 and r["cold_total_pages"] > 0
        key = (r["dataset"], format_md._fmt_cap(r["cap_bytes"]), r["engine"])
        assert key in map_1a, f"1a missing row {key}"
        row = map_1a[key]
        assert row[3] == format_md._fmt_bytes(r["disk_bytes"]), (key, row[3])
        exp_rss = f"{format_md._fmt_bytes(r['rss_anon_bytes'])} / {format_md._fmt_bytes(r['vm_hwm_bytes'])}"
        assert row[4] == exp_rss, (key, row[4], exp_rss)
        assert row[5] == format_md._fmt_bytes(r["memory_peak_bytes"]), (key, row[5])
        assert row[6] == fmt_pair(r["cold_ms"]), (key, row[6], fmt_pair(r["cold_ms"]))
        assert row[7] == fmt_pair(r["warm_ms"]), (key, row[7], fmt_pair(r["warm_ms"]))
        exp_par = "reference (v1)" if r["parity"]["kind"] == "reference" else f"{r['parity']['kind']} OK"
        assert row[8] == exp_par, (key, row[8], exp_par)

    # 1b. CLI tile render table (exact 9 rows keyed by (dataset, cap, engine))
    _, rows_1b = parse_table_after(bench_readme, "#### 1b. CLI tile render")
    map_1b = {(r[0], r[1], r[2]): r for r in rows_1b}
    exp_1b = []
    for fn in ("oor_osm.json", "oor_nyc.json", "datamaps_tdrive.json"):
        for r in docs[fn]["runs"]:
            if r["suite"] == "out_of_ram":
                exp_1b.append(r)
    assert len(map_1b) == len(exp_1b) == 9, (len(map_1b), len(exp_1b))
    for r in exp_1b:
        assert r["status"] == "ok" and r["cold_resident_pages"] == 0 and r["cold_total_pages"] > 0
        key = (r["dataset"], format_md._fmt_cap(r["cap_bytes"]), r["engine"])
        assert key in map_1b, f"1b missing row {key}"
        row = map_1b[key]
        assert row[3] == format_md._fmt_bytes(r["disk_bytes"]), (key, row[3])
        assert row[4] == format_md._fmt_bytes(r["vm_hwm_bytes"]), (key, row[4])
        assert row[5] == format_md._fmt_bytes(r["memory_peak_bytes"]), (key, row[5])
        assert row[6] == fmt_pair(r["cold_ms"]), (key, row[6], fmt_pair(r["cold_ms"]))
        assert row[7] == fmt_pair(r["warm_ms"]), (key, row[7], fmt_pair(r["warm_ms"]))
        if r["engine"] == "datamaps":
            assert row[8].startswith("count OK"), (key, row[8])
        else:
            exp_par = "reference (v1)" if r["parity"]["kind"] == "reference" else f"{r['parity']['kind']} OK"
            assert row[8] == exp_par, (key, row[8], exp_par)

    # 2. Spatial + Time Footprint (max across all 9 queries) + exact 9 query rows + ratios!
    tc_doc = docs["time_tdrive.json"]
    fps = {fp["engine"]: fp for fp in format_md.summarize_time_footprints(tc_doc["runs"])}
    _, rows_fp = parse_table_after(bench_readme, "**Footprint (`10,064,891` timed points")
    map_fp = {r[0]: r for r in rows_fp}
    assert set(map_fp) == set(fps) == {"gpstiles_v2", "clickhouse_morton", "clickhouse_time", "postgis"}
    disk_ratio = f"{fps['postgis']['disk_bytes'] / fps['gpstiles_v2']['disk_bytes']:.1f}×"
    peak_ratio = f"{fps['postgis']['max_memory_peak_bytes'] / fps['gpstiles_v2']['max_memory_peak_bytes']:.1f}×"
    for eng, fp in fps.items():
        row = map_fp[eng]
        exp_disk = format_md._fmt_bytes(fp["disk_bytes"])
        if eng == "postgis":
            assert row[1] == f"{exp_disk} ({disk_ratio})", (row[1], exp_disk, disk_ratio)
            assert row[3] == f"{format_md._fmt_bytes(fp['max_memory_peak_bytes'])} ({peak_ratio})", (row[3], peak_ratio)
        else:
            assert row[1] == exp_disk, (eng, row[1], exp_disk)
            assert row[3] == format_md._fmt_bytes(fp["max_memory_peak_bytes"]), (eng, row[3])
        assert row[2] == format_md._fmt_bytes(fp["max_vm_hwm_bytes"]), (eng, row[2])
        exp_ing = "n/a" if fp["ingest_sec"] is None else f"{fp['ingest_sec']:.1f}"
        assert row[4] == exp_ing, (eng, row[4], exp_ing)

    _, rows_q = parse_table_after(bench_readme, "| Query (3 spatial scales")
    map_q = {r[0]: r for r in rows_q}
    by_q = {}
    for r in tc_doc["runs"]:
        assert r["status"] == "ok" and r["cold_resident_pages"] == 0 and r["cold_total_pages"] > 0
        by_q.setdefault(r["query_label"], {})[r["engine"]] = r
    assert len(map_q) == len(by_q) == 9
    for q_lbl, engs in by_q.items():
        row = map_q[q_lbl]
        g2 = engs["gpstiles_v2"]
        chm = engs["clickhouse_morton"]
        cht = engs["clickhouse_time"]
        pg = engs["postgis"]
        assert row[1] == f"{g2['warm_ms']['p50']:.2f} (tile {g2['tile_warm_ms']['p50']:.2f} / cold {g2['cold_ms']['p50']:.2f}, n={g2['warm_ms']['n']})", (q_lbl, row[1])
        assert row[2] == f"{chm['warm_ms']['p50']:.2f} (cold {chm['cold_ms']['p50']:.2f}, n={chm['warm_ms']['n']})", (q_lbl, row[2])
        assert row[3] == f"{cht['warm_ms']['p50']:.2f} (cold {cht['cold_ms']['p50']:.2f}, n={cht['warm_ms']['n']})", (q_lbl, row[3])
        assert row[4] == f"{pg['warm_ms']['p50']:.2f} (cold {pg['cold_ms']['p50']:.2f}, n={pg['warm_ms']['n']})", (q_lbl, row[4])
        assert row[5] == f"{g2['parity']['value']:,}", (q_lbl, row[5])
    gp = tc_doc["meta"]["granule_pruning"]["4g"]["Central Grid · Full span"]
    assert gp["selected_granules"] < gp["total_granules"], gp

    # 3. HTTP/1.1 table (exact 3 engine rows: PNG bytes, seq p50/p99/QPS, 304, idle 64, under-4-exports 64, isolation ratio)
    _, rows_http = parse_table_after(bench_readme, "### 3. HTTP/1.1 server")
    by_eng = {}
    for r in docs["http_tdrive.json"]["runs"]:
        by_eng.setdefault(r["engine"], []).append(r)
    assert len(rows_http) == 3
    for row in rows_http:
        eng = row[0].split()[0]
        assert eng in by_eng, row[0]
        erecs = by_eng[eng]
        seq = [x for x in erecs if "(keep-alive)" in x["query_label"] or "(close)" in x["query_label"]][0]
        r304 = [x for x in erecs if "304" in x["query_label"]][0]
        idle = [x for x in erecs if "idle" in x["query_label"]][0]
        iso = [x for x in erecs if "under 4 pinned exports" in x["query_label"]][0]
        assert f"{seq['png_bytes']:,} B" in row[1], (eng, row[1])
        assert row[2] == f"{seq['warm_ms']['p50']:.2f} / {seq['warm_ms']['p99']:.2f}", (eng, row[2])
        assert row[3] == f"{seq['qps']:.0f}", (eng, row[3])
        if r304["status"] == "ok":
            assert row[4] == f"{r304['warm_ms']['p50']:.2f} / {r304['warm_ms']['p99']:.2f} ms ({r304['qps']:.0f} QPS) (0 B)", (eng, row[4])
        else:
            assert row[4] == "unsupported", (eng, row[4])
        assert row[5] == f"{idle['warm_ms']['p50']:.2f} / {idle['warm_ms']['p95']:.2f} ms ({idle['qps']:.0f} QPS)", (eng, row[5])
        assert row[6] == f"{iso['warm_ms']['p50']:.2f} / {iso['warm_ms']['p95']:.2f} ms ({iso['qps']:.0f} QPS)", (eng, row[6])
        assert row[7] == f"{iso['isolation_ratio']:.2f}×", (eng, row[7])

readme_txt = (root / "README.md").read_text(encoding="utf-8")
bench_readme_txt = (root / "bench/README.md").read_text(encoding="utf-8")
render_c = (root / "src/render.c").read_text(encoding="utf-8").splitlines()
docs = {}
for fn in ("oor_osm.json", "oor_nyc.json", "datamaps_tdrive.json", "time_tdrive.json", "http_tdrive.json"):
    p = root / "bench/results" / fn
    assert p.is_file(), f"missing committed benchmark summary: {p}"
    d = json.loads(p.read_text(encoding="utf-8"))
    config.validate_summary_json(d)
    docs[fn] = d

verify_readme_against_results(readme_txt, bench_readme_txt, render_c, docs)

# Built-in Codex New H1 / Opus M2 negative regressions: swapped labels, fabricated tail, and bad ratio MUST fail!
mut_swap = bench_readme_txt.replace("| **OSM 2.68B** | 2 GiB | `gpstiles_v2` |", "| **OSM 2.68B** | 2 GiB | `__TMP__` |", 1)
mut_swap = mut_swap.replace("| **OSM 2.68B** | 2 GiB | `gpstiles_v1` |", "| **OSM 2.68B** | 2 GiB | `gpstiles_v2` |", 1)
mut_swap = mut_swap.replace("| **OSM 2.68B** | 2 GiB | `__TMP__` |", "| **OSM 2.68B** | 2 GiB | `gpstiles_v1` |", 1)
mut_tail = bench_readme_txt.replace("13.23", "999.99", 1)
mut_ratio = bench_readme_txt.replace("28.8×", "28.7×", 1)
for mname, mtxt in (("swap_osm_v1_v2", mut_swap), ("fake_nyc_tail", mut_tail), ("wrong_postgis_ratio", mut_ratio)):
    assert mtxt != bench_readme_txt, f"vacuous mutation {mname}"
    caught = False
    try:
        verify_readme_against_results(readme_txt, mtxt, render_c, docs)
    except AssertionError:
        caught = True
    assert caught, f"README verifier failed to reject {mname}!"
PY
ok "README.md verified row-by-row and cell-for-cell against bench/results/*.json (+ 3 negative tampering regressions rejected)"

# 4. Dockerized 2 GiB / 4 GiB 5-engine smoke benchmark (clean SKIPPED if Docker unavailable or offline pull fails).
if ! command -v docker > /dev/null 2>&1; then
    echo "  SKIPPED (Docker): docker CLI not installed"
    exit 0
fi
if ! python3 -I -B -c 'import subprocess, sys; r = subprocess.run(["docker", "info"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10); sys.exit(r.returncode)' 2> /dev/null; then
    echo "  SKIPPED (Docker): docker daemon not reachable"
    exit 0
fi

if ! python3 -I -B "$ROOT/bench/run.py" --mode smoke --caps 2g,4g --cpus 4 \
    --out "$work/smoke.json" --md "$work/smoke.md" > "$work/smoke.stdout" 2> "$work/smoke.stderr"; then
    if grep -qiE "no such host|dial tcp|temporary failure in name resolution|unable to resolve|failed to fetch" "$work/smoke.stderr"; then
        echo "  SKIPPED (Docker): benchmark image build/pull requires network ($(tail -1 "$work/smoke.stderr"))"
        exit 0
    fi
    fail "bench/run.py --mode smoke failed: $(tail -10 "$work/smoke.stderr")"
fi

python3 -I -B - "$ROOT/bench" "$work/smoke.json" "$work/smoke.md" <<'PY' || fail "smoke JSON/MD exact-matrix verification failed"
import copy, json, pathlib, sys
sys.path.insert(0, sys.argv[1])
import config, format_md

G2 = 2 * 1024 ** 3
G4 = 4 * 1024 ** 3
EXPECTED_TC_QUERIES = {
    "World · Full 72h", "World · 1 Day", "World · 1 Hour",
    "NYC Metro · Full 72h", "NYC Metro · 1 Day", "NYC Metro · 1 Hour",
    "Midtown · Full 72h", "Midtown · 1 Day", "Midtown · 1 Hour",
}

def validate_smoke_report(doc):
    config.validate_summary_json(doc)
    seen = set()
    for r in doc["runs"]:
        key = (r["suite"], r["cap_bytes"], r["engine"], r.get("query_label", ""))
        assert key not in seen, f"duplicate row in smoke report: {key}"
        seen.add(key)
        st = r["status"]
        if r["suite"] in ("smoke", "out_of_ram_http"):
            assert st == "ok", r
            assert r.get("cold_resident_pages") == 0 and r.get("cold_total_pages", 0) > 0, r
            assert r["memory_peak_bytes"] > 0 and r["vm_hwm_bytes"] > 0, r
            assert r["parity"]["ok"] is True, r
        elif r["suite"] == "time_compare":
            assert st == "ok", r
            assert r.get("cold_resident_pages") == 0 and r.get("cold_total_pages", 0) > 0, r
            assert r["memory_peak_bytes"] > 0 and r["vm_hwm_bytes"] > 0, r
            assert r["parity"]["kind"] == "count" and r["parity"]["ok"] is True, r
        elif r["suite"] == "http":
            ql = r.get("query_label", "")
            if r["engine"] == "gpstiles_v1" and "304" in ql:
                assert st == "unsupported_query", r
            else:
                assert st == "ok", r
                assert r["qps"] > 0 and r["warm_ms"]["n"] >= 50, r
                assert r.get("memory_peak_bytes", 0) > 0 and r.get("vm_hwm_bytes", 0) > 0, r
                if "under 4 pinned exports" in ql:
                    assert r.get("exports_verified_active") == 4, r
                    assert r.get("isolation_ratio", 0) > 0, r
                    if r["engine"] == "gpstiles_v2":
                        assert r.get("fifth_export_status") == 200, r

    expected = set()
    for cap_b in (G2, G4):
        for eng in ("gpstiles_v2", "gpstiles_v1", "datamaps"):
            expected.add(("smoke", cap_b, eng, ""))
        for eng in ("gpstiles_v2", "gpstiles_v1"):
            expected.add(("out_of_ram_http", cap_b, eng, ""))
        for eng in ("gpstiles_v2", "clickhouse_morton", "clickhouse_time", "postgis"):
            for ql in EXPECTED_TC_QUERIES:
                expected.add(("time_compare", cap_b, eng, ql))
        expected.add(("http", cap_b, "gpstiles_v2", "tile 10/301/384 (keep-alive)"))
        expected.add(("http", cap_b, "gpstiles_v2", "tile 10/301/384 If-None-Match -> 304"))
        expected.add(("http", cap_b, "gpstiles_v2", "64 tiles (8 in flight) idle (0 exports)"))
        expected.add(("http", cap_b, "gpstiles_v2", "64 tiles (8 in flight) under 4 pinned exports"))
        expected.add(("http", cap_b, "gpstiles_v1", "tile 10/301/384 (close)"))
        expected.add(("http", cap_b, "gpstiles_v1", "tile 10/301/384 If-None-Match -> 304"))
        expected.add(("http", cap_b, "gpstiles_v1", "64 tiles (8 in flight) idle (0 exports)"))
        expected.add(("http", cap_b, "gpstiles_v1", "64 tiles (8 in flight) under 4 pinned exports"))

    assert seen == expected, f"missing={expected - seen}, extra={seen - expected}"
    for cap_k in ("2g", "4g"):
        gp = doc["meta"]["granule_pruning"][cap_k]["Midtown · Full 72h"]
        assert gp["selected_granules"] < gp["total_granules"], (cap_k, gp)

doc = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
validate_smoke_report(doc)
md_again = format_md.format_markdown(doc)
assert md_again == pathlib.Path(sys.argv[3]).read_text(encoding="utf-8")

# Built-in Codex H5 negative regressions: malformed report, duplicate queries, swapped caps, missing HTTP RSS/export proof!
def assert_rejected(label, mut_doc):
    caught = False
    try:
        validate_smoke_report(mut_doc)
    except (ValueError, AssertionError, KeyError):
        caught = True
    assert caught, f"smoke validator failed to reject {label}!"

bad1 = copy.deepcopy(doc)
for r in bad1["runs"]:
    if r["suite"] == "http":
        r["status"] = "error"
    for k in ("cold_ms", "warm_ms", "vm_hwm_bytes", "memory_peak_bytes", "parity"):
        r.pop(k, None)
assert_rejected("http_error_and_stripped_fields", bad1)

bad2 = copy.deepcopy(doc)
for r in bad2["runs"]:
    if r["suite"] == "time_compare" and r["engine"] == "postgis":
        r["query_label"] = "World · Full 72h"
assert_rejected("duplicate_timed_queries", bad2)

bad3 = copy.deepcopy(doc)
for r in bad3["runs"]:
    if r["suite"] == "http" and r["engine"] == "gpstiles_v2":
        r.pop("exports_verified_active", None)
assert_rejected("missing_http_export_proof", bad3)

bad4 = copy.deepcopy(doc)
for r in bad4["runs"]:
    if r["suite"] == "http" and r["engine"] == "gpstiles_v2" and r["status"] == "ok":
        r.pop("vm_hwm_bytes", None)
assert_rejected("missing_http_rss", bad4)
PY
ok "Docker 2 GiB / 4 GiB 5-engine smoke suite passed (exact 98-row matrix, resident_pages==0, granule pruning, causal export proof, and 4 negative regressions green)"

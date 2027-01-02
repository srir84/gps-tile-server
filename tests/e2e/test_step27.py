"""End-to-end tests for Step 27: reactor-inline 304 (zero PNG encodes, zero disk reads, anti-spoof,
post-warm corruption, ctime-only chmod safety, restart persistence), /count 6-of-8 worker cap +
slow-export 4096 B/s rate floor, Prometheus /metrics 0.0.4 linter, and --access-log."""
import concurrent.futures
import http.client
import math
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import time

E2E = pathlib.Path(__file__).resolve().parent
ROOT = E2E.parent.parent
BIN = os.environ.get("GPSTILES_BIN", "build/gpstiles")
IS_SAN = os.environ.get("GPSTILES_SANITIZER", "") == "1"

ACCESS_LINE_RE = re.compile(
    r"^gpstiles access: ts=\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z "
    r"method=(GET|HEAD|OTHER) route=[a-z]+ dataset=[a-z0-9_-]+ status=\d{3} "
    r"bytes=\d+ dur_us=\d+ inline=[01]$"
)
METRIC_NAME_RE = re.compile(r"^[a-zA-Z_:][a-zA-Z0-9_:]*$")
LABEL_NAME_RE = re.compile(r"^[a-zA-Z_][a-zA-Z0-9_]*$")
SAMPLE_LINE_RE = re.compile(
    r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{([^}]*)\})? ([-+]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][-+]?\d+)?|[+-]?Inf|NaN)$"
)
LABEL_PAIR_RE = re.compile(r'([a-zA-Z_][a-zA-Z0-9_]*)="((?:[^"\\]|\\["\\n])*)"(?:,|$)')


def gpstiles(*args):
    return subprocess.run([BIN, *(str(a) for a in args)], capture_output=True, text=True)


class Server:
    """Runs gpstiles serve on a free port while capturing stderr into a separate file."""

    def __init__(self, *files, timeout=5, extra_args=()):
        self.files = [str(f) for f in files]
        self.timeout = timeout
        self.extra_args = [str(a) for a in extra_args]
        self.proc = None
        self.err_dir = None
        self.err_path = None
        self.err_file = None
        self.port = None

    def __enter__(self):
        self.err_dir = tempfile.TemporaryDirectory()
        self.err_path = pathlib.Path(self.err_dir.name) / "serve.err"
        self.err_file = open(self.err_path, "wb")
        cmd = [BIN, "serve", "--port", "0", "--timeout", str(self.timeout), *self.extra_args, *self.files]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self.err_file, text=True)
        line = self.proc.stdout.readline().strip()
        assert line.startswith("gpstiles serve: http://127.0.0.1:"), f"bad startup: {line!r} err={self.stderr()}"
        self.port = int(line.rsplit(":", 1)[1].rstrip("/"))
        return self

    def stderr(self):
        self.err_file.flush()
        return self.err_path.read_text(encoding="utf-8", errors="replace")

    def get(self, path, method="GET", headers=None, timeout=15):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            conn.request(method, path, headers=headers or {})
            r = conn.getresponse()
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            return r.status, hdrs, r.read()
        finally:
            conn.close()

    def raw(self, payload, timeout=15):
        with socket.create_connection(("127.0.0.1", self.port), timeout=timeout) as s:
            s.settimeout(timeout)
            s.sendall(payload)
            chunks = []
            while True:
                data = s.recv(65536)
                if not data:
                    break
                chunks.append(data)
            return b"".join(chunks)

    def __exit__(self, exc_type, *_):
        err_text = ""
        rc = None
        if self.proc is not None:
            self.proc.terminate()
            try:
                rc = self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                rc = self.proc.wait(timeout=5)
        if self.err_file is not None:
            err_text = self.stderr()
            self.err_file.close()
        if self.err_dir is not None:
            self.err_dir.cleanup()
        if exc_type is None:
            assert rc != 66, f"TSan exit 66 on server shutdown: {err_text}"
            assert "ThreadSanitizer" not in err_text and "AddressSanitizer" not in err_text, err_text


def make_timed_gpt2(tmp, name, count=6000):
    csv_path = tmp / f"{name}.csv"
    pts_path = tmp / f"{name}.pts"
    gpt2_path = tmp / f"{name}.gpt2"
    rows = ["lon,lat,ts\n"]
    t0 = 1704067200
    for i in range(count):
        lon = 116.20 + (i % 60) * 0.006
        lat = 39.75 + ((i // 60) % 50) * 0.006
        ts = t0 + (i % 120) * 60
        rows.append(f"{lon:.5f},{lat:.5f},{ts}\n")
    csv_path.write_text("".join(rows), encoding="utf-8")
    r1 = gpstiles("import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", pts_path, csv_path)
    assert r1.returncode == 0, r1
    r2 = gpstiles("build", "--time-step", "60", "-o", gpt2_path, pts_path)
    assert r2.returncode == 0, r2
    return gpt2_path


def first_superblock_offset(gpt2_path):
    data = gpt2_path.read_bytes()
    sb_cnt = struct.unpack_from("<Q", data, 280)[0]
    dir_off = struct.unpack_from("<Q", data, 312)[0]
    assert sb_cnt > 0
    return struct.unpack_from("<Q", data, dir_off + sb_cnt * 8)[0]


def corrupt_superblock_in_place(gpt2_path, bump_mtime=True, restore_mtime=False):
    """Flips one byte inside superblock 0 payload without altering the 512-byte header."""
    off = first_superblock_offset(gpt2_path) + 8
    st_before = os.stat(gpt2_path)
    with open(gpt2_path, "r+b") as f:
        f.seek(off)
        b = f.read(1)
        assert len(b) == 1
        f.seek(off)
        f.write(bytes([b[0] ^ 0x5A]))
        f.flush()
        os.fsync(f.fileno())
    if restore_mtime:
        # Restore exact nanosecond mtime while leaving ctime bumped (adversarial CTIME_ONLY tampering!).
        time.sleep(0.01)
        os.utime(gpt2_path, ns=(st_before.st_atime_ns, st_before.st_mtime_ns))
    elif bump_mtime:
        # Ensure mtime strictly advances even on coarse-resolution filesystems.
        os.utime(gpt2_path, (st_before.st_atime, st_before.st_mtime + 2.0))


def parse_and_lint_prometheus(text):
    """Strict Prometheus 0.0.4 + promtool check metrics linter. Returns dict[(name, frozenset(labels))] -> float."""
    assert "\r" not in text, "CR found in Prometheus exposition body (must be LF only)"
    assert text.endswith("\n"), "Prometheus exposition body must end with LF"
    families = {}
    samples = {}
    cur_help = None
    cur_type = None
    seen_families = set()

    for lineno, line in enumerate(text.splitlines(), 1):
        assert not line.endswith(" ") and not line.endswith("\t"), f"line {lineno}: trailing whitespace"
        if not line:
            continue
        if line.startswith("# HELP "):
            parts = line[7:].split(" ", 1)
            assert len(parts) == 2 and parts[1].strip(), f"line {lineno}: malformed HELP: {line!r}"
            fname = parts[0]
            assert METRIC_NAME_RE.match(fname), f"line {lineno}: invalid metric name {fname!r}"
            assert fname not in seen_families, f"line {lineno}: duplicate family {fname!r}"
            cur_help = fname
            cur_type = None
            families[fname] = {"help": parts[1], "type": None, "samples": []}
            seen_families.add(fname)
        elif line.startswith("# TYPE "):
            parts = line[7:].split(" ", 1)
            assert len(parts) == 2, f"line {lineno}: malformed TYPE: {line!r}"
            fname, mtype = parts
            assert fname == cur_help, f"line {lineno}: TYPE {fname!r} without matching HELP ({cur_help!r})"
            assert mtype in ("counter", "gauge", "histogram", "summary", "untyped"), f"line {lineno}: bad TYPE {mtype!r}"
            # promtool lint rules: counter naming & non-counter naming & base units
            if mtype == "counter":
                assert fname.endswith("_total"), f"promlint: counter {fname!r} must end with _total"
            else:
                assert not fname.endswith("_total"), f"promlint: {mtype} {fname!r} must not end with _total"
            for bad_unit in ("_ms", "_us", "_ns", "_kb", "_mb", "_mib"):
                assert not fname.endswith(bad_unit), f"promlint: {fname!r} uses non-base unit {bad_unit}"
            families[fname]["type"] = mtype
            cur_type = (fname, mtype)
        elif line.startswith("#"):
            raise AssertionError(f"line {lineno}: unexpected comment {line!r}")
        else:
            assert cur_type is not None, f"line {lineno}: sample before TYPE: {line!r}"
            m = SAMPLE_LINE_RE.match(line)
            assert m is not None, f"line {lineno}: malformed sample: {line!r}"
            sname, raw_labels, raw_val = m.groups()
            fname, mtype = cur_type
            if mtype == "histogram":
                assert sname in (f"{fname}_bucket", f"{fname}_sum", f"{fname}_count"), (
                    f"line {lineno}: unexpected histogram sample {sname!r} under {fname!r}"
                )
            else:
                assert sname == fname, f"line {lineno}: sample {sname!r} != family {fname!r}"
            labels = {}
            if raw_labels is not None and raw_labels != "":
                pos = 0
                while pos < len(raw_labels):
                    lm = LABEL_PAIR_RE.match(raw_labels, pos)
                    assert lm is not None, f"line {lineno}: malformed labels {raw_labels!r}"
                    lk, lv = lm.groups()
                    assert LABEL_NAME_RE.match(lk) and lk not in labels, f"line {lineno}: bad/dup label {lk!r}"
                    labels[lk] = lv
                    pos = lm.end()
            val = float(raw_val)
            assert not math.isnan(val) and not math.isinf(val), f"line {lineno}: non-finite value {raw_val!r}"
            assert val >= 0.0, f"line {lineno}: negative value {val} on {sname}"
            key = (sname, frozenset(labels.items()))
            assert key not in samples, f"line {lineno}: duplicate sample key {key!r}"
            samples[key] = val
            families[fname]["samples"].append((sname, labels, val))

    assert families, "no Prometheus metric families emitted"
    for fname, info in families.items():
        assert info["type"] is not None, f"family {fname!r} missing TYPE"
        assert info["samples"], f"family {fname!r} emitted HELP/TYPE with 0 samples"
        if info["type"] == "histogram":
            # Group by non-le labels and check ascending buckets, monotonicity, +Inf == _count, _sum >= 0.
            by_series = {}
            for sname, labels, val in info["samples"]:
                base_lbl = frozenset((k, v) for k, v in labels.items() if k != "le")
                ent = by_series.setdefault(base_lbl, {"buckets": [], "sum": None, "count": None})
                if sname.endswith("_bucket"):
                    assert "le" in labels, f"histogram bucket missing le label: {labels}"
                    ent["buckets"].append((labels["le"], val))
                elif sname.endswith("_sum"):
                    ent["sum"] = val
                elif sname.endswith("_count"):
                    ent["count"] = val
            for base_lbl, ent in by_series.items():
                assert ent["sum"] is not None and ent["count"] is not None, f"incomplete histogram {fname} {base_lbl}"
                assert ent["buckets"] and ent["buckets"][-1][0] == "+Inf", f"missing +Inf bucket on {fname} {base_lbl}"
                prev_le = -1.0
                prev_v = 0.0
                for le_str, bv in ent["buckets"]:
                    le_f = math.inf if le_str == "+Inf" else float(le_str)
                    assert le_f > prev_le, f"non-ascending le {le_str} after {prev_le} on {fname}"
                    assert bv >= prev_v, f"non-monotonic bucket count {bv} < {prev_v} on {fname}"
                    prev_le = le_f
                    prev_v = bv
                assert ent["buckets"][-1][1] == ent["count"], (
                    f"+Inf bucket {ent['buckets'][-1][1]} != _count {ent['count']} on {fname} {base_lbl}"
                )
    return samples


def mget(samples, name, **labels):
    return samples.get((name, frozenset(labels.items())), 0.0)


def scrape_metrics(srv):
    st, hdrs, body = srv.get("/metrics")
    assert st == 200, (st, body[:200])
    assert hdrs.get("content-type") == "text/plain; version=0.0.4; charset=utf-8", hdrs
    assert hdrs.get("cache-control") == "no-store", hdrs
    return parse_and_lint_prometheus(body.decode("utf-8"))


def test_step27_inline_304_zero_encodes_anti_spoof_and_post_warm_corruption():
    """catches: inline 304 firing on unverified/wildcard/corrupt/mutated tiles, PNG encodes or disk chunk reads during verified inline 304s, spoofed ETag hiding corrupt blocks, chmod ctime falsely returning 500, or ETag drifting across server restart (step 27)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        good = make_timed_gpt2(tmp, "good", count=6000)
        mut = tmp / "mut.gpt2"
        shutil.copy2(good, mut)
        restore_mut = tmp / "rmut.gpt2"
        shutil.copy2(good, restore_mut)
        magic_mut = tmp / "mmut.gpt2"
        shutil.copy2(good, magic_mut)
        append_mut = tmp / "amut.gpt2"
        shutil.copy2(good, append_mut)
        empty_mut = tmp / "emut.gpt2"
        shutil.copy2(good, empty_mut)

        # Subdir with identical filename "good.gpt2" and identical 512-byte header, but corrupted superblock 0.
        spoof_dir = tmp / "spoof"
        spoof_dir.mkdir()
        spoof_good = spoof_dir / "good.gpt2"
        shutil.copy2(good, spoof_good)
        corrupt_superblock_in_place(spoof_good, bump_mtime=False)

        t0, t1 = 1704067200, 1704067200 + 3599
        p_untimed = "/tiles/good/0/0/0.png"
        p_timed = f"/tiles/good/0/0/0.png?t0={t0}&t1={t1}"

        with Server(good, mut, restore_mut, magic_mut, append_mut, empty_mut, timeout=5) as srv:
            m_cold = scrape_metrics(srv)
            assert ("gpstiles_chunk_reads_total", frozenset()) in m_cold
            assert ("gpstiles_png_encodes_total", frozenset()) in m_cold
            rd_cold0 = m_cold[("gpstiles_chunk_reads_total", frozenset())]

            # 1. Warm untimed + timed tiles and capture strong pre-render ETags.
            st, h_u, body_u = srv.get(p_untimed)
            assert st == 200 and body_u.startswith(b"\x89PNG\r\n\x1a\n"), (st, h_u)
            e_u = h_u["etag"]
            assert e_u.startswith('"') and e_u.endswith('"') and len(e_u) == 35, e_u

            st, h_t, body_t = srv.get(p_timed)
            assert st == 200 and body_t.startswith(b"\x89PNG\r\n\x1a\n"), (st, h_t)
            e_t = h_t["etag"]
            assert e_t != e_u, "timed and untimed ETags collided"

            # Also verify static / and /api/datasets inline 304.
            for meta_path in ("/", "/api/datasets", "/api/datasets/good"):
                ms, mh, _ = srv.get(meta_path)
                assert ms == 200 and "etag" in mh, (meta_path, ms, mh)
                ms2, _, mb2 = srv.get(meta_path, headers={"If-None-Match": mh["etag"]})
                assert ms2 == 304 and mb2 == b"", (meta_path, ms2)

            m0 = scrape_metrics(srv)
            enc0 = m0[("gpstiles_png_encodes_total", frozenset())]
            rd0 = m0[("gpstiles_chunk_reads_total", frozenset())]
            in0 = m0[("gpstiles_tile_304_inline_total", frozenset())]
            assert enc0 >= 2.0, enc0
            assert rd0 > rd_cold0, f"positive control failed: cold tile did not increment chunk_reads_total ({rd_cold0} -> {rd0})"

            # 2. Send 20 conditional 304 requests (GET, HEAD, W/, comma list, multi-header, pipelined):
            #    MUST all be served inline with 0 PNG encodes and 0 disk chunk reads!
            conn = http.client.HTTPConnection("127.0.0.1", srv.port, timeout=10)
            try:
                variants = [
                    ("GET", p_untimed, {"If-None-Match": e_u}),
                    ("HEAD", p_untimed, {"If-None-Match": e_u}),
                    ("GET", p_untimed, {"If-None-Match": f"W/{e_u}"}),
                    ("GET", p_untimed, {"If-None-Match": f'"other-1", W/{e_u}, "other-2"'}),
                    ("GET", p_timed, {"If-None-Match": e_t}),
                    ("HEAD", p_timed, {"If-None-Match": f"W/{e_t}"}),
                ]
                for i in range(16):
                    meth, path, hdrs = variants[i % len(variants)]
                    conn.request(meth, path, headers=hdrs)
                    r = conn.getresponse()
                    rh = {k.lower(): v for k, v in r.getheaders()}
                    rb = r.read()
                    assert r.status == 304 and rb == b"", (i, r.status, rb)
                    assert rh.get("etag") == (e_u if path == p_untimed else e_t), rh
                    assert rh.get("cache-control") == "private, no-cache", rh
            finally:
                conn.close()

            # 12 pipelined inline 304 requests in ONE TCP write + immediate SHUT_WR (exceeds 8-iter reactor
            # yield cap: proves buffered pipelined requests drain cleanly before EOF without bogus 400s!).
            pipe_parts = [
                f"GET {p_untimed} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: \"aaa\"\r\nIf-None-Match: {e_u}\r\n\r\n",
                f"HEAD {p_timed} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: {e_t}\r\n\r\n",
                f"GET {p_untimed} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: W/{e_u}\r\n\r\n",
            ]
            for _ in range(9):
                pipe_parts.append(f"GET {p_timed} HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: {e_t}\r\n\r\n")
            pipe = "".join(pipe_parts).encode("ascii")
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as ps:
                ps.settimeout(10)
                ps.sendall(pipe)
                ps.shutdown(socket.SHUT_WR)
                chunks = []
                while True:
                    d = ps.recv(65536)
                    if not d:
                        break
                    chunks.append(d)
                raw_resp = b"".join(chunks)
            assert raw_resp.count(b"HTTP/1.1 304 Not Modified\r\n") == 12, raw_resp
            assert b"400 Bad Request" not in raw_resp, raw_resp

            m1 = scrape_metrics(srv)
            assert mget(m1, "gpstiles_tile_304_inline_total") - in0 == 28.0, (mget(m1, "gpstiles_tile_304_inline_total"), in0)
            assert mget(m1, "gpstiles_png_encodes_total") - enc0 == 0.0, "inline 304 triggered PNG encode!"
            assert mget(m1, "gpstiles_chunk_reads_total") - rd0 == 0.0, "inline 304 triggered disk chunk read!"

            # 3. If-None-Match: * MUST bypass inline 304 to the worker path (never fast-pathed!).
            wc0 = mget(m1, "gpstiles_tile_304_bypass_total", reason="wildcard")
            st, _, rb = srv.get(p_untimed, headers={"If-None-Match": "*"})
            assert st == 304 and rb == b"", (st, rb)
            m2 = scrape_metrics(srv)
            assert mget(m2, "gpstiles_tile_304_inline_total") == mget(m1, "gpstiles_tile_304_inline_total")
            assert mget(m2, "gpstiles_tile_304_bypass_total", reason="wildcard") == wc0 + 1.0

            # 4. Post-warm-hit chmod (ctime-only) vs on-disk corruption (mtime bumped):
            st, h_m, _ = srv.get("/tiles/mut/0/0/0.png")
            assert st == 200
            e_m = h_m["etag"]
            for _ in range(2):
                st, _, _ = srv.get("/tiles/mut/0/0/0.png", headers={"If-None-Match": e_m})
                assert st == 304
            m3 = scrape_metrics(srv)
            assert mget(m3, "gpstiles_tile_304_inline_total") == mget(m2, "gpstiles_tile_304_inline_total") + 2.0

            # chmod changes ctime only (never mtime or size): MUST NOT return 500, MUST re-verify
            # from disk once (bypass reason="ctime_changed"), and MUST recover inline 304 afterwards!
            cur_mode = os.stat(mut).st_mode & 0o777
            time.sleep(0.01)
            os.chmod(mut, cur_mode ^ 0o004)
            try:
                st, _, rb = srv.get("/tiles/mut/0/0/0.png", headers={"If-None-Match": e_m})
                assert st == 304 and rb == b"", f"chmod ctime-only broke healthy dataset: status={st}"
                m_ct1 = scrape_metrics(srv)
                assert mget(m_ct1, "gpstiles_dataset_corrupt", dataset="mut") == 0.0
                assert mget(m_ct1, "gpstiles_tile_304_bypass_total", reason="ctime_changed") >= 1.0
                in_after_chmod = mget(m_ct1, "gpstiles_tile_304_inline_total")

                # Next conditional request on mut MUST hit reactor-inline 304 again (not permanently stuck!).
                st, _, rb = srv.get("/tiles/mut/0/0/0.png", headers={"If-None-Match": e_m})
                assert st == 304 and rb == b"", st
                m_ct2 = scrape_metrics(srv)
                assert mget(m_ct2, "gpstiles_tile_304_inline_total") == in_after_chmod + 1.0

                # Codex R2 New #3: checked-data cache stays active after healthy chmod (2nd warm /count = 0 reads!).
                cnt_q = f"/api/datasets/mut/count?bbox=116.20,39.75,116.56,40.05&t0={t0}&t1={t1}"
                st, _, _ = srv.get(cnt_q); assert st == 200
                rd_post_chmod1 = scrape_metrics(srv)[("gpstiles_chunk_reads_total", frozenset())]
                st, _, _ = srv.get(cnt_q); assert st == 200
                rd_post_chmod2 = scrape_metrics(srv)[("gpstiles_chunk_reads_total", frozenset())]
                assert rd_post_chmod2 == rd_post_chmod1, f"chmod disabled cache permanently: {rd_post_chmod1} -> {rd_post_chmod2}"

                st, _, rb = srv.get("/tiles/mut/0/0/0.png")
                assert st == 200 and rb.startswith(b"\x89PNG\r\n\x1a\n"), st
            finally:
                os.chmod(mut, cur_mode)

            # Now corrupt mut.gpt2 superblock 0 on disk + bump mtime -> MUST fail closed with 500 + no-store
            # across ALL routes (tile, different empty tile, out-of-range timed /count, HEAD/wildcard/empty export)!
            corrupt_superblock_in_place(mut, bump_mtime=True)
            st, h_c1, _ = srv.get("/tiles/mut/0/0/0.png", headers={"If-None-Match": e_m})
            assert st == 500 and h_c1.get("cache-control") == "no-store", (st, h_c1)
            st, h_c2, _ = srv.get("/tiles/mut/0/0/0.png")
            assert st == 500 and h_c2.get("cache-control") == "no-store", (st, h_c2)
            # Codex H1 + R2 High #1: different tile, out-of-range /count, HEAD export, If-None-Match:* export, empty export!
            st, h_c3, _ = srv.get("/tiles/mut/1/0/0.png")
            assert st == 500 and h_c3.get("cache-control") == "no-store", (st, h_c3)
            st, h_c4, _ = srv.get("/api/datasets/mut/count?bbox=-180,-85,180,85&t0=1000000&t1=1000060")
            assert st == 500 and h_c4.get("cache-control") == "no-store", (st, h_c4)
            st, h_c5, _ = srv.get("/api/datasets/mut/export.csv?bbox=-180,-85,180,85&t0=1000000&t1=1000060", method="HEAD")
            assert st == 500 and h_c5.get("cache-control") == "no-store", (st, h_c5)
            st, h_c6, _ = srv.get("/api/datasets/mut/export.csv?bbox=-180,-85,180,85&t0=1000000&t1=1000060", headers={"If-None-Match": "*"})
            assert st == 500 and h_c6.get("cache-control") == "no-store", (st, h_c6)
            st, h_c7, _ = srv.get("/api/datasets/mut/export.csv?bbox=-180,-85,180,85&t0=1000000&t1=1000060")
            assert st == 500 and h_c7.get("cache-control") == "no-store", (st, h_c7)
            m4 = scrape_metrics(srv)
            assert mget(m4, "gpstiles_dataset_corrupt", dataset="mut") == 1.0
            assert mget(m4, "gpstiles_dataset_corrupt", dataset="good") == 0.0

            # Codex R2 High #4: Damaging file magic (header byte 0) + restoring exact mtime (CTIME_ONLY!)
            # MUST revalidate on-disk 512B header and fail closed with 500 + no-store!
            st, h_mm, _ = srv.get("/tiles/mmut/0/0/0.png")
            assert st == 200
            e_mm = h_mm["etag"]
            st, _, _ = srv.get("/tiles/mmut/0/0/0.png", headers={"If-None-Match": e_mm})
            assert st == 304
            st_mm0 = os.stat(magic_mut)
            with open(magic_mut, "r+b") as f:
                f.seek(0)
                f.write(b"X")
                f.flush()
                os.fsync(f.fileno())
            time.sleep(0.01)
            os.utime(magic_mut, ns=(st_mm0.st_atime_ns, st_mm0.st_mtime_ns))
            st, h_mm2, _ = srv.get("/tiles/mmut/0/0/0.png", headers={"If-None-Match": e_mm})
            assert st == 500 and h_mm2.get("cache-control") == "no-store", (st, h_mm2)
            assert mget(scrape_metrics(srv), "gpstiles_dataset_corrupt", dataset="mmut") == 1.0

            # Codex H2: Adversarial write + exact nanosecond mtime RESTORE (CTIME_ONLY!) on warm cached
            # rmut.gpt2 MUST bypass/purge cache, fail CRC-32 from disk, and return 500 + no-store!
            st, h_rm, _ = srv.get("/tiles/rmut/0/0/0.png")
            assert st == 200
            e_rm = h_rm["etag"]
            st, _, _ = srv.get("/tiles/rmut/0/0/0.png", headers={"If-None-Match": e_rm})
            assert st == 304
            corrupt_superblock_in_place(restore_mut, bump_mtime=False, restore_mtime=True)
            st, h_rm2, _ = srv.get("/tiles/rmut/0/0/0.png", headers={"If-None-Match": e_rm})
            assert st == 500 and h_rm2.get("cache-control") == "no-store", (st, h_rm2)
            m_rm = scrape_metrics(srv)
            assert mget(m_rm, "gpstiles_dataset_corrupt", dataset="rmut") == 1.0

            # Codex H3: Warm an EMPTY tile (1/0/0, strictly before Beijing first_keys[0], setting sb_verified[0]),
            # then corrupt superblock 0 -> MUST NOT trust stale sb_verified[0]; MUST return 500 + no-store!
            st, h_em, _ = srv.get("/tiles/emut/1/0/0.png")
            assert st == 200 and h_em.get("x-points") == "0", (st, h_em)
            e_em = h_em["etag"]
            st, _, _ = srv.get("/tiles/emut/1/0/0.png", headers={"If-None-Match": e_em})
            assert st == 304
            corrupt_superblock_in_place(empty_mut, bump_mtime=False, restore_mtime=True)
            st, h_em2, _ = srv.get("/tiles/emut/1/0/0.png", headers={"If-None-Match": e_em})
            assert st == 500 and h_em2.get("cache-control") == "no-store", (st, h_em2)
            st, h_em3, _ = srv.get("/tiles/emut/1/0/0.png")
            assert st == 500 and h_em3.get("cache-control") == "no-store", (st, h_em3)

            # Codex H4: Appending 1 byte to warm amut.gpt2 (size mutated!) MUST fail closed with 500 + no-store!
            st, h_am, _ = srv.get("/tiles/amut/0/0/0.png")
            assert st == 200
            e_am = h_am["etag"]
            st, _, _ = srv.get("/tiles/amut/0/0/0.png", headers={"If-None-Match": e_am})
            assert st == 304
            with open(append_mut, "ab") as f:
                f.write(b"\x00")
                f.flush()
                os.fsync(f.fileno())
            st, h_am2, _ = srv.get("/tiles/amut/0/0/0.png", headers={"If-None-Match": e_am})
            assert st == 500 and h_am2.get("cache-control") == "no-store", (st, h_am2)
            st, h_am3, _ = srv.get("/tiles/amut/0/0/0.png")
            assert st == 500 and h_am3.get("cache-control") == "no-store", (st, h_am3)
            st, h_am4, _ = srv.get("/api/datasets/amut/count?bbox=-180,-85,180,85")
            assert st == 500 and h_am4.get("cache-control") == "no-store", (st, h_am4)
            m_am = scrape_metrics(srv)
            assert mget(m_am, "gpstiles_dataset_mutated", dataset="amut") == 1.0

        # 5. Anti-spoof test: fresh server serving corrupt copy with IDENTICAL dataset id ("good") and
        #    IDENTICAL 512-byte header, hit with the exact guessed ETag e_u before any 200!
        with Server(spoof_good, timeout=5) as srv_spoof:
            st, hs, _ = srv_spoof.get(p_untimed, headers={"If-None-Match": e_u})
            assert st == 500 and hs.get("cache-control") == "no-store", f"spoofed ETag hid corruption: {st} {hs}"
            ms1 = scrape_metrics(srv_spoof)
            assert mget(ms1, "gpstiles_tile_304_inline_total") == 0.0
            assert mget(ms1, "gpstiles_tile_304_bypass_total", reason="unverified") == 1.0
            assert mget(ms1, "gpstiles_dataset_corrupt", dataset="good") == 1.0

            # Second request hits fail-closed corrupt latch (reason="corrupt") and STILL returns 500 + no-store.
            st, hs2, _ = srv_spoof.get(p_untimed, headers={"If-None-Match": e_u})
            assert st == 500 and hs2.get("cache-control") == "no-store", (st, hs2)
            ms2 = scrape_metrics(srv_spoof)
            assert mget(ms2, "gpstiles_tile_304_bypass_total", reason="corrupt") >= 1.0

        # 6. Restart persistence: fresh server on healthy good.gpt2 accepts previous process's e_u!
        #    1st request verifies via worker (0 PNG encodes!), 2nd request hits reactor-inline 304 (0 reads!).
        with Server(good, timeout=5) as srv2:
            st, h1, b1 = srv2.get(p_untimed, headers={"If-None-Match": e_u})
            assert st == 304 and b1 == b"" and h1.get("etag") == e_u, (st, h1)
            mr1 = scrape_metrics(srv2)
            assert mget(mr1, "gpstiles_tile_304_inline_total") == 0.0
            assert mget(mr1, "gpstiles_tile_304_bypass_total", reason="unverified") == 1.0
            assert mget(mr1, "gpstiles_png_encodes_total") == 0.0
            rd_after_first = mget(mr1, "gpstiles_chunk_reads_total")

            st, h2, b2 = srv2.get(p_untimed, headers={"If-None-Match": e_u})
            assert st == 304 and b2 == b"" and h2.get("etag") == e_u, (st, h2)
            mr2 = scrape_metrics(srv2)
            assert mget(mr2, "gpstiles_tile_304_inline_total") == 1.0
            assert mget(mr2, "gpstiles_png_encodes_total") == 0.0
            assert mget(mr2, "gpstiles_chunk_reads_total") == rd_after_first


def _open_export_socket(port, path, rcvbuf=4096):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    # Set SO_RCVBUF BEFORE connect() so Linux advertises the small window in SYN.
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.settimeout(10)
    s.connect(("127.0.0.1", port))
    s.settimeout(5)
    req = f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n".encode("ascii")
    s.sendall(req)
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(1024)
        assert chunk, f"export closed before headers: {buf!r}"
        buf += chunk
    head = buf.split(b"\r\n\r\n", 1)[0].decode("latin1")
    assert head.startswith("HTTP/1.1 200 OK"), f"unexpected export header: {head!r}"
    return s, buf.split(b"\r\n\r\n", 1)[1]


def test_step27_count_worker_cap_export_rate_floor_and_metrics_pinned():
    """catches: /count flood starving tile workers or /metrics, slow-trickler export holding an export worker slot past the 4096 B/s floor, or missing slow_client abort metric/log (step 27)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # 200,000 points -> ~5.5 MiB CSV export (overflows both macOS and Linux 4 MiB tcp_wmem buffers).
        iso = make_timed_gpt2(tmp, "iso", count=200000)

        with Server(iso, timeout=2, extra_args=("--workers", 8)) as srv:  # 6 of 8 may count
            exp_path = "/api/datasets/iso/export.csv?bbox=-180,-85,180,85&limit=500000"

            # Part A: Slow-trickler export (~1024 B/s << 4096 B/s floor) under --timeout 2 (6s idle deadline):
            # draining 1024 B every 1.0 s lets write() make periodic progress inside the 6s idle deadline while
            # exhausting the 4096 B/s token bucket (~8s), proving rate-floor depletion (not idle timeout)!
            sock, tail = _open_export_socket(srv.port, exp_path, rcvbuf=4096)
            t_start = time.monotonic()
            received = bytearray(tail)
            server_aborted = False
            max_wait = 35.0 if IS_SAN else 18.0
            try:
                sock.settimeout(2.0)
                while time.monotonic() - t_start < max_wait:
                    try:
                        data = sock.recv(512)
                    except socket.timeout:
                        data = b""
                    except (ConnectionResetError, BrokenPipeError):
                        server_aborted = True
                        break
                    if data:
                        received.extend(data)
                    ms = scrape_metrics(srv)
                    if (
                        mget(ms, "gpstiles_export_aborts_total", reason="slow_client") >= 1.0
                        and mget(ms, "gpstiles_workers_busy", pool="export") == 0.0
                    ):
                        server_aborted = True
                        break
                    time.sleep(0.5)  # 512 B / 0.5 s = 1024 B/s trickler (1/4 of 4096 B/s floor)

                assert server_aborted, f"slow-trickler export was NOT aborted within {max_wait}s"
                # Drain any remaining kernel-buffered bytes at full speed and confirm clean mid-stream EOF
                # (no final chunked 0\r\n\r\n terminator).
                sock.settimeout(5.0)
                eof = False
                while True:
                    try:
                        chunk = sock.recv(65536)
                    except (ConnectionResetError, BrokenPipeError):
                        eof = True
                        break
                    if not chunk:
                        eof = True
                        break
                    received.extend(chunk)
                assert eof, "socket did not reach EOF after server aborted slow export"
                assert not bytes(received).endswith(b"\r\n0\r\n\r\n"), "trickler unexpectedly finished full export"
            finally:
                sock.close()

            # Confirm structured stderr log line flushed by async logger thread.
            deadline = time.monotonic() + 5.0
            err_log = ""
            while time.monotonic() < deadline:
                err_log = srv.stderr()
                if 'reason="slow_client"' in err_log:
                    break
                time.sleep(0.05)
            assert 'reason="slow_client"' in err_log, f"missing slow_client stderr log:\n{err_log}"

            # Part B: 4 stalled exports + 8 concurrent /count floods MUST NOT starve tiles or /metrics!
            stalled = []
            stop_counts = False
            try:
                for _ in range(4):
                    s, _ = _open_export_socket(srv.port, exp_path, rcvbuf=4096)
                    stalled.append(s)

                t0, t1 = 1704067200, 1704067200 + 3599
                count_path = f"/api/datasets/iso/count?bbox=116.20,39.75,116.56,40.05&t0={t0}&t1={t1}"

                def count_flooder():
                    ok = 0
                    conn = http.client.HTTPConnection("127.0.0.1", srv.port, timeout=10)
                    try:
                        while not stop_counts:
                            conn.request("GET", count_path)
                            r = conn.getresponse()
                            _ = r.read()
                            if r.status == 200:
                                ok += 1
                    except Exception:
                        pass
                    finally:
                        conn.close()
                    return ok

                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
                    futs = [ex.submit(count_flooder) for _ in range(8)]
                    try:
                        time.sleep(0.05)
                        max_count_busy = 0.0
                        for _ in range(10):
                            st_t, _, body_t = srv.get("/tiles/iso/0/0/0.png", timeout=5)
                            assert st_t == 200 and body_t.startswith(b"\x89PNG\r\n\x1a\n"), st_t
                            ms = scrape_metrics(srv)
                            max_count_busy = max(max_count_busy, mget(ms, "gpstiles_workers_busy", pool="count"))
                            assert mget(ms, "gpstiles_workers_busy", pool="count") <= 6.0, (
                                f"/count exceeded 6-worker cap: {mget(ms, 'gpstiles_workers_busy', pool='count')}"
                            )
                    finally:
                        stop_counts = True
                    total_counts = sum(f.result(timeout=10) for f in futs)
                    assert total_counts >= 8, f"count flooders barely ran ({total_counts})"
            finally:
                stop_counts = True
                for s in stalled:
                    try:
                        s.close()
                    except OSError:
                        pass


def test_step27_prometheus_metrics_linter_and_access_log():
    """catches: malformed Prometheus 0.0.4 exposition or promtool lint violation on /metrics, missing HEAD /metrics, --access-log broken or enabled by default, or access log burst dropping 5xx error lines (step 27)"""
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        good = make_timed_gpt2(tmp, "good", count=3000)
        bad = tmp / "bad.gpt2"
        shutil.copy2(good, bad)
        corrupt_superblock_in_place(bad, bump_mtime=False)

        # 1. Default server (no --access-log): /metrics passes strict linter on very first scrape,
        #    HEAD /metrics matches Content-Length with empty body, and stderr has NO access lines.
        with Server(good, timeout=5) as srv:
            m_init = scrape_metrics(srv)
            st_h, hdr_h, body_h = srv.get("/metrics", method="HEAD")
            assert st_h == 200 and body_h == b"", (st_h, body_h)
            assert int(hdr_h["content-length"]) > 100, hdr_h
            assert hdr_h.get("cache-control") == "no-store", hdr_h
            # Codex R2 New #6: If-None-Match: * on GET and HEAD /metrics returns 304 + no-store.
            for m_inm in ("GET", "HEAD"):
                st_w, hdr_w, body_w = srv.get("/metrics", method=m_inm, headers={"If-None-Match": "*"})
                assert st_w == 304 and body_w == b"" and hdr_w.get("cache-control") == "no-store", (m_inm, st_w, hdr_w)

            # Perform 1 tile 200 + 2 inline 304s + 1 405 and verify monotonic counters.
            st, ht, _ = srv.get("/tiles/good/0/0/0.png")
            assert st == 200
            for _ in range(2):
                st, _, _ = srv.get("/tiles/good/0/0/0.png", headers={"If-None-Match": ht["etag"]})
                assert st == 304
            st_m, _, _ = srv.get("/metrics", method="POST")
            assert st_m == 405

            m_after = scrape_metrics(srv)
            assert mget(m_after, "gpstiles_http_requests_total", route="tile", code="200") == 1.0
            assert mget(m_after, "gpstiles_http_requests_total", route="tile", code="304") == 2.0
            assert mget(m_after, "gpstiles_http_requests_total", route="error", code="405") == 1.0
            assert mget(m_after, "gpstiles_http_requests_total", route="metrics", code="200") >= 2.0
            assert mget(m_after, "gpstiles_tile_304_inline_total") == 2.0
            assert mget(m_after, "gpstiles_png_encodes_total") == 1.0
            assert mget(m_after, "gpstiles_cache_capacity_bytes") == 64.0 * 1024.0 * 1024.0
            assert mget(m_after, "gpstiles_cache_used_bytes") > 0.0
            assert mget(m_after, "gpstiles_cache_entries") >= 1.0
            assert mget(m_after, "gpstiles_http_requests_total", route="metrics", code="200") > mget(
                m_init, "gpstiles_http_requests_total", route="metrics", code="200"
            )
            time.sleep(0.05)
            assert "gpstiles access:" not in srv.stderr(), f"access log leaked without --access-log:\n{srv.stderr()}"

        # 2. Server with --access-log passed BEFORE dataset paths (verifies boolean option parser):
        with Server(good, bad, timeout=5, extra_args=("--access-log",)) as srv_log:
            st, ht, _ = srv_log.get("/tiles/good/0/0/0.png")
            assert st == 200
            st, _, _ = srv_log.get("/tiles/good/0/0/0.png", headers={"If-None-Match": ht["etag"]})
            assert st == 304
            st, _, _ = srv_log.get("/metrics", method="HEAD")
            assert st == 200
            st, _, _ = srv_log.get("/metrics", method="POST")
            assert st == 405
            # Burst 40 inline 304s alongside a 500 on bad.gpt2: 5xx diagnostic error MUST still appear!
            for _ in range(40):
                st, _, _ = srv_log.get("/tiles/good/0/0/0.png", headers={"If-None-Match": ht["etag"]})
                assert st == 304
            st, _, _ = srv_log.get("/tiles/bad/0/0/0.png")
            assert st == 500

            deadline = time.monotonic() + 5.0
            err_text = ""
            while time.monotonic() < deadline:
                err_text = srv_log.stderr()
                if "status=500" in err_text and "method=OTHER" in err_text and err_text.count("inline=1") >= 40:
                    break  # the log is written behind the answers
                time.sleep(0.05)
            lines = err_text.splitlines()
            access_lines = [ln for ln in lines if ln.startswith("gpstiles access: ")]
            err_lines = [ln for ln in lines if ln.startswith("gpstiles serve: ")]
            assert len(access_lines) >= 40, f"too few access lines ({len(access_lines)}):\n{err_text}"
            for ln in access_lines:
                assert ACCESS_LINE_RE.match(ln), f"malformed access log line: {ln!r}"
            assert any("route=tile dataset=good status=200" in ln and "inline=0" in ln for ln in access_lines), access_lines
            assert any("route=tile dataset=good status=304" in ln and "inline=1" in ln for ln in access_lines), access_lines
            assert any("method=HEAD route=metrics" in ln and "status=200" in ln for ln in access_lines), access_lines
            assert any("method=OTHER" in ln and "status=405" in ln for ln in access_lines), access_lines
            assert any("status=500" in ln and "dataset=bad" in ln for ln in err_lines), err_lines

        # 3. Stalled stderr pipe + >1,200 access-log burst (Fable L4 / Codex M3):
        #    Fill a blocking stderr pipe, burst >1,200 inline 304s alongside a 500 error, prove the
        #    reactor NEVER stalls, access drops > 0, and the 5xx error line is STILL delivered!
        r_fd, w_fd = os.pipe()
        proc = None
        drained = bytearray()
        try:
            proc = subprocess.Popen(
                [BIN, "serve", "--port", "0", "--timeout", "5", "--access-log", str(good), str(bad)],
                stdout=subprocess.PIPE, stderr=w_fd, text=True,
            )
            line = proc.stdout.readline().strip()
            assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
            port = int(line.rsplit(":", 1)[1].rstrip("/"))

            os.set_blocking(w_fd, False)
            while True:
                try:
                    os.write(w_fd, b"X" * 4096)
                except BlockingIOError:
                    break
            os.set_blocking(w_fd, True)
            os.close(w_fd)
            w_fd = -1

            c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                c.request("GET", "/tiles/good/0/0/0.png")
                r = c.getresponse(); et = r.getheader("ETag"); _ = r.read(); assert r.status == 200
                # Burst 1,400 inline 304s over keep-alive (> 1,024 SPSC ring capacity!) while stderr is full.
                for i in range(1400):
                    if i > 0 and i % 95 == 0:
                        c.close()
                        c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                    c.request("GET", "/tiles/good/0/0/0.png", headers={"If-None-Match": et})
                    r = c.getresponse(); _ = r.read(); assert r.status == 304
                # Trigger a 500 error while access ring is overflowing!
                c.request("GET", "/tiles/bad/0/0/0.png")
                r = c.getresponse(); _ = r.read(); assert r.status == 500
                c.request("GET", "/metrics")
                r = c.getresponse(); mb = r.read().decode("utf-8"); assert r.status == 200
                ms = parse_and_lint_prometheus(mb)
                assert mget(ms, "gpstiles_log_dropped_total", stream="access") > 0.0, (
                    f"expected access drops > 0 under stalled stderr pipe, got {mget(ms, 'gpstiles_log_dropped_total', stream='access')}"
                )
                assert mget(ms, "gpstiles_log_dropped_total", stream="error") == 0.0
            finally:
                c.close()

            # Drain the pipe and confirm the 5xx diagnostic error line was preserved!
            os.set_blocking(r_fd, False)
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                try:
                    chunk = os.read(r_fd, 65536)
                    if chunk:
                        drained.extend(chunk)
                        if b"status=500" in drained and b"dataset=bad" in drained:
                            break
                except BlockingIOError:
                    time.sleep(0.02)
            assert b"status=500" in drained and b"dataset=bad" in drained, "5xx error line lost under access-log burst!"
        finally:
            if w_fd >= 0:
                os.close(w_fd)
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            os.close(r_fd)

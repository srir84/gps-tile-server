#!/bin/bash
# step-27.sh: validates step 27 (DESIGN §12.9, TESTING §9):
#   - Stripped binary <= 512 KiB and exact zlib-only runtime dependency allowlist (macOS + Linux)
#   - Step 13 cross-build compatibility against Step 12's src/render.c
#   - Prometheus /metrics strict 0.0.4 linter + real `promtool check metrics` (host or cached Docker)
#   - Reactor-inline 304 C keep-alive benchmark: p50 <= 0.1 ms, p99 <= 0.5 ms, QPS >= 20,000,
#     0 PNG encodes, 0 disk chunk reads; If-None-Match: * stays on worker path
#   - Post-warm-hit on-disk corruption returns HTTP 500 + Cache-Control: no-store on both 304 & GET
#   - Deflate Z_RLE tuning on T-Drive 11/1686/776: untimed/1h/1d 200 OK p50 <= 2.0 ms with exact
#     X-Points + decoded RGBA parity against independent raw .pts (or synthetic fixture) oracle
#   - Workload isolation: 8 C /count flooders (asserting busy==4<=4) + 4 active slow exports
#     (asserting busy==4) -> tile p95 <= 2.0x idle, inline 304 p99 <= 0.5 ms; plus dedicated
#     all-8-API-workers-pinned /metrics check (asserting busy==8 and /metrics p99 <= 5.0 ms)
#   - Slow-export 4096 B/s byte-rate floor kills 512 B/s trickler and frees export worker slot
#   - Linux strace 0-pread64 proof wrapping server directly with positive cold-read & 500-fstat/read controls
set -u
. "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

make --no-print-directory -s all > /dev/null || fail "build failed"

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step27.XXXXXX") || exit 1
trap 'rm -rf "$tmp_dir"' EXIT

# 1. Stripped binary <= 512 KiB & exact zlib-only runtime dependency allowlist.
cp build/gpstiles "$tmp_dir/gpstiles.stripped" || fail "copy failed"
strip "$tmp_dir/gpstiles.stripped" || fail "strip failed"
sz=$(wc -c < "$tmp_dir/gpstiles.stripped" | tr -d ' ')
[ "$sz" -le 524288 ] || fail "stripped binary too large: ${sz} B > 524288 B"
if [ "$(uname -s)" = "Darwin" ]; then
    command -v otool > /dev/null 2>&1 || fail "otool missing on macOS"
    deps=$(otool -L "$tmp_dir/gpstiles.stripped" | tail -n +2 | awk '{print $1}')
    bad_deps=$(printf "%s\n" "$deps" | grep -vE '^(/usr/lib/libz\.1\.dylib|/usr/lib/libSystem\.B\.dylib)$' || true)
    [ -z "$bad_deps" ] || fail "unexpected macOS shared library dependencies: $bad_deps"
    printf "%s\n" "$deps" | grep -q '^/usr/lib/libz\.1\.dylib$' || fail "libz.1.dylib missing from otool -L"
elif [ "$(uname -s)" = "Linux" ]; then
    command -v ldd > /dev/null 2>&1 || fail "ldd missing on Linux"
    deps=$(ldd "$tmp_dir/gpstiles.stripped" | awk '{print $1}')
    bad_deps=$(printf "%s\n" "$deps" | grep -vE '^(linux-vdso\.so\.[0-9]+|libz\.so\.1|libm\.so\.6|libc\.so\.6|libpthread\.so\.0|/lib[^ ]*/ld-linux[^ ]*)$' || true)
    [ -z "$bad_deps" ] || fail "unexpected Linux shared library dependencies: $bad_deps"
    printf "%s\n" "$deps" | grep -q '^libz\.so\.1$' || fail "libz.so.1 missing from ldd"
else
    fail "unsupported OS for dependency allowlist check: $(uname -s)"
fi
ok "stripped binary size: ${sz} B (<= 524,288 B), exact zlib-only deps"

# 2. Step 13 cross-build compatibility against Step 12's src/render.c on the CURRENT working tree.
cross_dir="$tmp_dir/cross"
mkdir -p "$cross_dir"
tar -C "$ROOT" --exclude=data --exclude=.git --exclude=build --exclude=.review -cf - . | tar -C "$cross_dir" -xf - || fail "cross export failed"
step12=$(git log --format=%H -n 1 --grep='^step 12: ' --extended-regexp) && [ -n "$step12" ] || fail "no step 12 commit"
git show "${step12}:src/render.c" > "$cross_dir/src/render.c" || fail "can't read step 12 render.c"
env -u MAKEFLAGS -u MFLAGS make -C "$cross_dir" -s all B="$cross_dir/build" > /dev/null 2>&1 || fail "step 13 cross-build against step 12 render.c failed"
ok "working tree links cleanly against step 12's src/render.c"

# 3. Compile tiny C multi-threaded HTTP/1.1 keep-alive harness supporting both 304 bench and load flooding.
cat > "$tmp_dir/bench_http.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static _Atomic int g_stop = 0;

static void on_term(int sig)
{
    (void)sig;
    atomic_store_explicit(&g_stop, 1, memory_order_relaxed);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static int connect_local(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = {5, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_req(int fd, const char *req, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, req + sent, len - sent, 0);
        if (w <= 0)
            return -1;
        sent += (size_t)w;
    }
    return 0;
}

/* Reads one HTTP/1.1 response with Content-Length (or 304 with no body). Returns status code or -1. */
static int read_resp(int fd, char *buf, size_t cap)
{
    size_t used = 0;
    char *hend = NULL;
    while (used < cap - 1) {
        ssize_t r = recv(fd, buf + used, cap - 1 - used, 0);
        if (r <= 0)
            return -1;
        used += (size_t)r;
        buf[used] = '\0';
        hend = strstr(buf, "\r\n\r\n");
        if (hend != NULL)
            break;
    }
    if (hend == NULL)
        return -1;
    int status = 0;
    if (strncmp(buf, "HTTP/1.1 ", 9) == 0)
        status = atoi(buf + 9);
    size_t head_len = (size_t)(hend - buf) + 4u;
    size_t clen = 0u;
    if (status != 304) {
        const char *p = buf;
        while (p < hend) {
            const char *nl = strstr(p, "\r\n");
            if (!nl || nl > hend)
                break;
            if ((size_t)(nl - p) > 15u && strncasecmp(p, "Content-Length:", 15) == 0) {
                clen = (size_t)strtoull(p + 15, NULL, 10);
                break;
            }
            p = nl + 2;
        }
    }
    size_t body_got = used - head_len;
    char sink[8192];
    while (body_got < clen) {
        size_t need = clen - body_got;
        if (need > sizeof sink)
            need = sizeof sink;
        ssize_t r = recv(fd, sink, need, 0);
        if (r <= 0)
            return -1;
        body_got += (size_t)r;
    }
    return status;
}

struct worker_arg {
    int port;
    int reqs;      /* >0: fixed count (304 mode); 0: flood until SIGTERM */
    int want_code; /* 304 or 200 */
    const char *req_buf;
    size_t req_len;
    double *lat_ms;
    int ok;
    int bad;
};

static void *worker_fn(void *arg)
{
    struct worker_arg *a = (struct worker_arg *)arg;
    int fd = -1;
    char buf[4096];
    int in_conn = 0;
    for (int i = 0; a->reqs > 0 ? (i < a->reqs) : !atomic_load_explicit(&g_stop, memory_order_relaxed); i++) {
        if (fd < 0 || in_conn >= 95) {
            if (fd >= 0)
                close(fd);
            fd = connect_local(a->port);
            if (fd < 0) {
                a->bad++;
                if (a->reqs == 0) {
                    struct timespec ts = {0, 5000000L};
                    nanosleep(&ts, NULL);
                }
                continue;
            }
            in_conn = 0;
        }
        double t0 = now_ms();
        if (send_req(fd, a->req_buf, a->req_len) != 0) {
            close(fd);
            fd = -1;
            a->bad++;
            continue;
        }
        int st = read_resp(fd, buf, sizeof buf);
        double t1 = now_ms();
        if (st != a->want_code) {
            close(fd);
            fd = -1;
            if (st != 503 || a->reqs > 0)
                a->bad++;
            continue;
        }
        if (a->lat_ms != NULL)
            a->lat_ms[a->ok] = t1 - t0;
        a->ok++;
        in_conn++;
    }
    if (fd >= 0)
        close(fd);
    return NULL;
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    if (argc < 5)
        return 2;
    const char *mode = argv[1];
    int port = atoi(argv[2]);
    const char *path = argv[3];
    if (strcmp(mode, "bench304") == 0 && argc == 7) {
        const char *etag = argv[4];
        int threads = atoi(argv[5]);
        int per_thread = atoi(argv[6]);
        char req[1024];
        int n = snprintf(req, sizeof req,
                         "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: %s\r\nConnection: keep-alive\r\n\r\n",
                         path, etag);
        if (n <= 0 || (size_t)n >= sizeof req)
            return 2;
        struct worker_arg *args = calloc((size_t)threads, sizeof *args);
        pthread_t *tids = calloc((size_t)threads, sizeof *tids);
        double *all = calloc((size_t)(threads * per_thread), sizeof *all);
        if (!args || !tids || !all)
            return 2;
        for (int t = 0; t < threads; t++) {
            args[t] = (struct worker_arg){
                .port = port, .reqs = per_thread, .want_code = 304,
                .req_buf = req, .req_len = (size_t)n, .lat_ms = all + (size_t)(t * per_thread),
            };
        }
        double t0 = now_ms();
        for (int t = 0; t < threads; t++)
            pthread_create(&tids[t], NULL, worker_fn, &args[t]);
        int ok_total = 0, bad_total = 0;
        for (int t = 0; t < threads; t++) {
            pthread_join(tids[t], NULL);
            ok_total += args[t].ok;
            bad_total += args[t].bad;
        }
        double elapsed_s = (now_ms() - t0) / 1000.0;
        if (ok_total == 0 || bad_total > 0) {
            fprintf(stderr, "bench304 failed: ok=%d bad=%d\n", ok_total, bad_total);
            return 1;
        }
        qsort(all, (size_t)ok_total, sizeof *all, cmp_dbl);
        double p50 = all[(size_t)((ok_total - 1) * 50 / 100)];
        double p99 = all[(size_t)((ok_total - 1) * 99 / 100)];
        double qps = (double)ok_total / elapsed_s;
        printf("ok=%d qps=%.1f p50=%.4f p99=%.4f elapsed=%.4f\n", ok_total, qps, p50, p99, elapsed_s);
        free(all);
        free(tids);
        free(args);
        return 0;
    }
    if (strcmp(mode, "flood") == 0 && argc == 5) {
        int threads = atoi(argv[4]);
        char req[1024];
        int n = snprintf(req, sizeof req,
                         "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n", path);
        if (n <= 0 || (size_t)n >= sizeof req)
            return 2;
        struct worker_arg *args = calloc((size_t)threads, sizeof *args);
        pthread_t *tids = calloc((size_t)threads, sizeof *tids);
        if (!args || !tids)
            return 2;
        for (int t = 0; t < threads; t++) {
            args[t] = (struct worker_arg){
                .port = port, .reqs = 0, .want_code = 200, .req_buf = req, .req_len = (size_t)n,
            };
            pthread_create(&tids[t], NULL, worker_fn, &args[t]);
        }
        int ok_total = 0;
        for (int t = 0; t < threads; t++) {
            pthread_join(tids[t], NULL);
            ok_total += args[t].ok;
        }
        printf("ok=%d\n", ok_total);
        free(tids);
        free(args);
        return 0;
    }
    return 2;
}
EOF
cc -O2 -pthread -o "$tmp_dir/bench_http" "$tmp_dir/bench_http.c" || fail "bench_http compile failed"

# 4. Run full Step 27 functional + latency + isolation + pinned /metrics + promtool + corruption validation.
python3 -I -B - "$ROOT" "$tmp_dir" "$tmp_dir/bench_http" <<'PY' || fail "step 27 validation failed"
import concurrent.futures
import hashlib
import http.client
import importlib.util
import json
import os
import pathlib
import shutil
import socket
import struct
import subprocess
import sys
import time

ROOT = pathlib.Path(sys.argv[1])
TMP = pathlib.Path(sys.argv[2])
BENCH_HTTP = sys.argv[3]
BIN = str(ROOT / "build" / "gpstiles")

def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m

s27_e2e = load_mod("test_step27", ROOT / "tests" / "e2e" / "test_step27.py")
tile_rules = load_mod("tile_rules", ROOT / "tests" / "oracle" / "tile_rules.py")
box_rules = load_mod("box_rules", ROOT / "tests" / "oracle" / "box_rules.py")

TD_GPT2 = ROOT / "data" / "build" / "tdrive-timed.gpt2"
TD_PTS = ROOT / "data" / "build" / "tdrive-timed.pts"
HAS_TDRIVE = TD_GPT2.is_file()

def png_rgba_sha256(png_bytes):
    w, h, rows = tile_rules.decode_png(png_bytes)
    assert (w, h) == (256, 256)
    buf = bytearray(256 * 256 * 4)
    o = 0
    for row in rows:
        for r, g, b, a in row:
            buf[o] = r; buf[o + 1] = g; buf[o + 2] = b; buf[o + 3] = a
            o += 4
    return hashlib.sha256(buf).hexdigest()

def counts_to_rgba_sha256(px_map, max_z11):
    buf = bytearray(256 * 256 * 4)
    o = 0
    for py in range(256):
        row_off = py << 8
        for px in range(256):
            r, g, b, a = tile_rules.color(px_map.get(row_off | px, 0), max_z11)
            buf[o] = r; buf[o + 1] = g; buf[o + 2] = b; buf[o + 3] = a
            o += 4
    return hashlib.sha256(buf).hexdigest()

# Independent oracle expectations for 11/1686/776 (untimed, 1h, 1d) computed from raw input.
oracle_pts = {}
oracle_rgba = {}
oracle_src = "none"

if HAS_TDRIVE:
    ds_path = TD_GPT2
    ds_id = "tdrive-timed"
    tile_path = "/tiles/tdrive-timed/11/1686/776.png"
    if TD_PTS.is_file():
        def spread32(v):
            r = 0
            for i in range(32):
                if (v >> i) & 1:
                    r |= 1 << (2 * i)
            return r
        U16 = [0] * 65536
        for v in range(65536):
            r = 0
            for b in range(8):
                if (v >> (2 * b)) & 1:
                    r |= 1 << b
            U16[v] = r
        t_min_raw, t_max_raw = (1 << 63) - 1, -(1 << 63)
        with open(TD_PTS, "rb") as f:
            hdr = f.read(36)
            assert hdr[:8] == b"GPSTPTT\0", hdr[:8]
            n_pts = struct.unpack_from("<Q", hdr, 16)[0]
            while True:
                buf = f.read(16 * 65536)
                if not buf:
                    break
                for (_, ts) in struct.iter_unpack("<Qq", buf):
                    if ts < t_min_raw: t_min_raw = ts
                    if ts > t_max_raw: t_max_raw = ts
        t_step = 10
        t_min_o = t_min_raw
        t_max_o = t_min_o + ((t_max_raw - t_min_o) // t_step) * t_step
        bmid_o = t_min_o + (t_max_o - t_min_o) // 2
        w1h_lo, w1h_hi = bmid_o, bmid_o + 3599
        w1d_lo, w1d_hi = bmid_o, bmid_o + 86399
        t_low = spread32(1686 << 21) | (spread32(776 << 21) << 1)
        t_high = t_low | ((1 << 42) - 1)
        z11_all = {}
        px_u, px_1h, px_1d = {}, {}, {}
        pu = p1h = p1d = 0
        with open(TD_PTS, "rb") as f:
            f.seek(36)
            while True:
                buf = f.read(16 * 65536)
                if not buf:
                    break
                for (code, ts) in struct.iter_unpack("<Qq", buf):
                    pk11 = code >> 26
                    z11_all[pk11] = z11_all.get(pk11, 0) + 1
                    if t_low <= code <= t_high:
                        c0 = code & 0x5555555555555555
                        c1 = (code >> 1) & 0x5555555555555555
                        wx = (U16[c0 & 0xFFFF] | (U16[(c0 >> 16) & 0xFFFF] << 8) |
                              (U16[(c0 >> 32) & 0xFFFF] << 16) | (U16[(c0 >> 48) & 0xFFFF] << 24))
                        wy = (U16[c1 & 0xFFFF] | (U16[(c1 >> 16) & 0xFFFF] << 8) |
                              (U16[(c1 >> 32) & 0xFFFF] << 16) | (U16[(c1 >> 48) & 0xFFFF] << 24))
                        k = (((wy >> 13) & 255) << 8) | ((wx >> 13) & 255)
                        pu += 1
                        px_u[k] = px_u.get(k, 0) + 1
                        q = t_min_o + ((ts - t_min_o) // t_step) * t_step
                        if w1d_lo <= q <= w1d_hi:
                            p1d += 1
                            px_1d[k] = px_1d.get(k, 0) + 1
                        if w1h_lo <= q <= w1h_hi:
                            p1h += 1
                            px_1h[k] = px_1h.get(k, 0) + 1
        max_z11 = max(z11_all.values())
        oracle_pts = {"untimed": pu, "1h": p1h, "1d": p1d}
        oracle_rgba = {
            "untimed": counts_to_rgba_sha256(px_u, max_z11),
            "1h": counts_to_rgba_sha256(px_1h, max_z11),
            "1d": counts_to_rgba_sha256(px_1d, max_z11),
        }
        oracle_src = f"raw .pts scan (max_z11={max_z11:,})"
else:
    # Build a 200K-point timed fixture (~5.5 MiB CSV export, exceeds Linux 4 MiB tcp_wmem) covering 11/1686/776.
    csv_p = TMP / "synth.csv"
    pts_p = TMP / "synth.pts"
    ds_path = TMP / "synth.gpt2"
    base_t = 1704067200
    t_step = 10
    rows_out = ["lon,lat,ts\n"]
    raw_pts = []
    t_min_raw, t_max_raw = (1 << 63) - 1, -(1 << 63)
    for i in range(200000):
        lon_s = f"{116.20 + ((i * 7919) % 10000) / 10000.0 * 0.38:.5f}"
        lat_s = f"{39.75 + ((i * 6271) % 10000) / 10000.0 * 0.33:.5f}"
        ts = base_t + (i * 37) % 172800
        rows_out.append(f"{lon_s},{lat_s},{ts}\n")
        if ts < t_min_raw: t_min_raw = ts
        if ts > t_max_raw: t_max_raw = ts
        raw_pts.append((float(lon_s), float(lat_s), ts))
    csv_p.write_text("".join(rows_out), encoding="utf-8")
    t_min_o = t_min_raw
    t_max_o = t_min_o + ((t_max_raw - t_min_o) // t_step) * t_step
    bmid_o = t_min_o + (t_max_o - t_min_o) // 2
    z11_all = {}
    px_u, px_1h, px_1d = {}, {}, {}
    pu = p1h = p1d = 0
    for lon, lat, ts in raw_pts:
        wx = box_rules.world_x(lon)
        wy = box_rules.world_y(lat)
        tx, ty = wx >> 21, wy >> 21
        px, py = (wx >> 13) & 255, (wy >> 13) & 255
        z11_all[(tx, ty, px, py)] = z11_all.get((tx, ty, px, py), 0) + 1
        if tx == 1686 and ty == 776:
            k = (py << 8) | px
            pu += 1; px_u[k] = px_u.get(k, 0) + 1
            q = t_min_o + ((ts - t_min_o) // t_step) * t_step
            if bmid_o <= q <= bmid_o + 86399:
                p1d += 1; px_1d[k] = px_1d.get(k, 0) + 1
            if bmid_o <= q <= bmid_o + 3599:
                p1h += 1; px_1h[k] = px_1h.get(k, 0) + 1
    max_z11 = max(z11_all.values())
    oracle_pts = {"untimed": pu, "1h": p1h, "1d": p1d}
    oracle_rgba = {
        "untimed": counts_to_rgba_sha256(px_u, max_z11),
        "1h": counts_to_rgba_sha256(px_1h, max_z11),
        "1d": counts_to_rgba_sha256(px_1d, max_z11),
    }
    oracle_src = f"synthetic 200K Python oracle (max_z11={max_z11:,})"
    subprocess.check_call([BIN, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", str(pts_p), str(csv_p)], stdout=subprocess.DEVNULL)
    subprocess.check_call([BIN, "build", "--time-step", "10", "-o", str(ds_path), str(pts_p)], stdout=subprocess.DEVNULL)
    ds_id = "synth"
    tile_path = "/tiles/synth/11/1686/776.png"

def nearest_rank(vals, q):
    s = sorted(vals)
    idx = max(0, min(len(s) - 1, int((len(s) * q + 99) // 100) - 1))
    return s[idx]

def start_server(*files, timeout=5, extra=()):
    err_f = open(TMP / f"srv_{time.monotonic_ns()}.err", "wb")
    p = subprocess.Popen(
        [BIN, "serve", "--port", "0", "--timeout", str(timeout), "--workers", "8", *extra, *(str(f) for f in files)],
        stdout=subprocess.PIPE, stderr=err_f, text=True,
    )
    line = p.stdout.readline().strip()
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), line
    port = int(line.rsplit(":", 1)[1].rstrip("/"))
    return p, port, err_f

def stop_server(p, err_f):
    p.terminate()
    try:
        p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait(timeout=5)
    err_f.close()

def get_one(conn, path, method="GET", headers=None):
    t0 = time.perf_counter()
    conn.request(method, path, headers=headers or {})
    r = conn.getresponse()
    body = r.read()
    dt_ms = (time.perf_counter() - t0) * 1000.0
    return r.status, {k.lower(): v for k, v in r.getheaders()}, body, dt_ms

def scrape(port):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        st, hdrs, body, dt = get_one(c, "/metrics")
        assert st == 200, st
        assert hdrs.get("content-type") == "text/plain; version=0.0.4; charset=utf-8", hdrs
        assert hdrs.get("cache-control") == "no-store", hdrs
        text = body.decode("utf-8")
        return s27_e2e.parse_and_lint_prometheus(text), text, dt
    finally:
        c.close()

def run_promtool(metrics_text):
    if shutil.which("promtool"):
        r = subprocess.run(["promtool", "check", "metrics"], input=metrics_text.encode("utf-8"), capture_output=True)
        assert r.returncode == 0, (r.stdout.decode(), r.stderr.decode())
        return "host promtool"
    if shutil.which("docker"):
        chk = subprocess.run(["docker", "image", "inspect", "prom/prometheus:v2.55.1"], capture_output=True)
        if chk.returncode == 0:
            r = subprocess.run(
                ["docker", "run", "--rm", "-i", "--entrypoint", "promtool", "prom/prometheus:v2.55.1", "check", "metrics"],
                input=metrics_text.encode("utf-8"), capture_output=True,
            )
            assert r.returncode == 0, (r.stdout.decode(), r.stderr.decode())
            return "docker prom/prometheus:v2.55.1"
    return None

corrupt_src = s27_e2e.make_timed_gpt2(TMP, "corrupt_copy", count=6000)

p, port, err_f = start_server(ds_path, corrupt_src, timeout=5)
try:
    # A. Initial /metrics lint. (promtool comes last: ending its container takes several processors, which the timings need.)
    m_init, txt_init, _ = scrape(port)

    c = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        st, _, ds_body, _ = get_one(c, f"/api/datasets/{ds_id}")
        assert st == 200
        ds_meta = json.loads(ds_body)
        t_min = ds_meta["time"]["min"]
        t_max = ds_meta["time"]["max"]
        bmid = t_min + (t_max - t_min) // 2

        # B. Deflate Z_RLE 200 OK latency + independent X-Points & decoded RGBA pixel parity on 11/1686/776.
        q_untimed = tile_path
        q_1h = f"{tile_path}?t0={bmid}&t1={bmid + 3599}"
        q_1d = f"{tile_path}?t0={bmid}&t1={bmid + 86399}"

        st, hu, bu, _ = get_one(c, q_untimed)
        assert st == 200 and bu.startswith(b"\x89PNG\r\n\x1a\n")
        etag_u = hu["etag"]
        st, h1h, b1h, _ = get_one(c, q_1h); assert st == 200 and b1h.startswith(b"\x89PNG\r\n\x1a\n")
        st, h1d, b1d, _ = get_one(c, q_1d); assert st == 200 and b1d.startswith(b"\x89PNG\r\n\x1a\n")

        if oracle_pts:
            for key, hdrs_x, raw_png in (("untimed", hu, bu), ("1h", h1h, b1h), ("1d", h1d, b1d)):
                assert int(hdrs_x["x-points"]) == oracle_pts[key], (key, hdrs_x["x-points"], oracle_pts[key])
                assert png_rgba_sha256(raw_png) == oracle_rgba[key], f"RGBA pixel mismatch vs oracle on {key}"
        else:
            for key, hdrs_x, raw_png in (("untimed", hu, bu), ("1h", h1h, b1h), ("1d", h1d, b1d)):
                assert int(hdrs_x["x-points"]) > 0, key
                _ = png_rgba_sha256(raw_png)
            # Codex R2 L1: even when .pts is absent, verify exact pixel rendering on corrupt_copy (built locally)
            # so a blank-PNG regression can never pass!
            st_chk, h_chk, b_chk, _ = get_one(c, "/tiles/corrupt_copy/0/0/0.png")
            assert st_chk == 200 and int(h_chk["x-points"]) == 6000
            _, _, chk_rows = tile_rules.decode_png(b_chk)
            assert any(px[3] == 255 for row in chk_rows for px in row), "blank PNG rendered for non-empty tile!"
            print("  SKIPPED: 11/1686/776 raw .pts RGBA oracle (data/build/tdrive-timed.pts absent)")

        lat_u, lat_1h, lat_1d = [], [], []
        for _ in range(35):
            st, _, b, dt = get_one(c, q_untimed); assert st == 200 and b == bu; lat_u.append(dt)
            st, _, b, dt = get_one(c, q_1h); assert st == 200 and b == b1h; lat_1h.append(dt)
            st, _, b, dt = get_one(c, q_1d); assert st == 200 and b == b1d; lat_1d.append(dt)
        p50_u = nearest_rank(lat_u, 50)
        p50_1h = nearest_rank(lat_1h, 50)
        p50_1d = nearest_rank(lat_1d, 50)
        assert p50_u <= 2.0, f"untimed 11/1686/776 p50={p50_u:.2f} ms > 2.0 ms"
        assert p50_1h <= 2.0, f"1h 11/1686/776 p50={p50_1h:.2f} ms > 2.0 ms"
        assert p50_1d <= 2.0, f"1d 11/1686/776 p50={p50_1d:.2f} ms > 2.0 ms"
        print(f"  ok  {ds_id} 11/1686/776 200 OK (Z_RLE): untimed p50={p50_u:.2f} ms ({len(bu)} B) · "
              f"1h p50={p50_1h:.2f} ms ({len(b1h)} B) · 1d p50={p50_1d:.2f} ms ({len(b1d)} B) (all <= 2.0 ms · oracle: {oracle_src})")
    finally:
        c.close()

    # C. Reactor-inline 304 C benchmark: 8 threads x 5,000 reqs = 40,000 inline 304s (bounded timeout=30).
    m_pre, _, _ = scrape(port)
    enc_pre = s27_e2e.mget(m_pre, "gpstiles_png_encodes_total")
    rd_pre = s27_e2e.mget(m_pre, "gpstiles_chunk_reads_total")
    in_pre = s27_e2e.mget(m_pre, "gpstiles_tile_304_inline_total")

    out = subprocess.check_output(
        [BENCH_HTTP, "bench304", str(port), q_untimed, etag_u, "8", "5000"], text=True, timeout=30
    ).strip()
    kv = dict(tok.split("=") for tok in out.split())
    qps = float(kv["qps"])
    p50_304 = float(kv["p50"])
    p99_304 = float(kv["p99"])
    ok_n = int(kv["ok"])
    assert ok_n == 40000, kv

    m_post, _, _ = scrape(port)
    d_in = s27_e2e.mget(m_post, "gpstiles_tile_304_inline_total") - in_pre
    d_enc = s27_e2e.mget(m_post, "gpstiles_png_encodes_total") - enc_pre
    d_rd = s27_e2e.mget(m_post, "gpstiles_chunk_reads_total") - rd_pre
    assert d_in == 40000.0, d_in
    assert d_enc == 0.0, f"inline 304 triggered {d_enc} PNG encodes"
    assert d_rd == 0.0, f"inline 304 triggered {d_rd} chunk reads"
    assert p50_304 <= 0.1, f"304 p50={p50_304:.4f} ms > 0.1 ms"
    assert p99_304 <= 0.5, f"304 p99={p99_304:.4f} ms > 0.5 ms"
    assert qps >= 20000.0, f"304 QPS={qps:.1f} < 20000"
    print(f"  ok  inline 304 (8 thr x 5,000 = 40,000 reqs): {qps:,.0f} QPS (>= 20K) · "
          f"p50={p50_304:.4f} ms (<= 0.1) · p99={p99_304:.4f} ms (<= 0.5) · 0 PNG encodes · 0 chunk reads")

    # Open a fresh HTTPConnection after the independent benchmark phase (avoid keep-alive idle timeout).
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        # Verify If-None-Match: * stays on worker path.
        wc_pre = s27_e2e.mget(m_post, "gpstiles_tile_304_bypass_total", reason="wildcard")
        st, _, b_wc, _ = get_one(c, q_untimed, headers={"If-None-Match": "*"})
        assert st == 304 and b_wc == b""
        m_wc, _, _ = scrape(port)
        assert s27_e2e.mget(m_wc, "gpstiles_tile_304_bypass_total", reason="wildcard") == wc_pre + 1.0
        assert s27_e2e.mget(m_wc, "gpstiles_tile_304_inline_total") == s27_e2e.mget(m_post, "gpstiles_tile_304_inline_total")

        # D. Post-warm-hit corruption returns 500 + Cache-Control: no-store.
        st, hc0, _, _ = get_one(c, "/tiles/corrupt_copy/0/0/0.png")
        assert st == 200
        e_cc = hc0["etag"]
        st, _, _, _ = get_one(c, "/tiles/corrupt_copy/0/0/0.png", headers={"If-None-Match": e_cc})
        assert st == 304
        s27_e2e.corrupt_superblock_in_place(corrupt_src, bump_mtime=True)
        st, hc1, _, _ = get_one(c, "/tiles/corrupt_copy/0/0/0.png", headers={"If-None-Match": e_cc})
        assert st == 500 and hc1.get("cache-control") == "no-store", (st, hc1)
        st, hc2, _, _ = get_one(c, "/tiles/corrupt_copy/0/0/0.png")
        assert st == 500 and hc2.get("cache-control") == "no-store", (st, hc2)
        m_cor, txt_cor, _ = scrape(port)
        assert s27_e2e.mget(m_cor, "gpstiles_dataset_corrupt", dataset="corrupt_copy") == 1.0
        assert s27_e2e.mget(m_cor, "gpstiles_dataset_corrupt", dataset=ds_id) == 0.0
        print("  ok  post-warm-hit corruption -> 500 + Cache-Control: no-store (If-None-Match & GET), dataset_corrupt=1")

        # E. Workload isolation: idle tile p95 vs loaded tile p95 under 8 native C /count flooders + 4 active slow exports!
        idle_lats = []
        for _ in range(60):
            st, _, _, dt = get_one(c, q_untimed)
            assert st == 200
            idle_lats.append(dt)
        idle_p95 = nearest_rank(idle_lats, 95)

        exp_path = f"/api/datasets/{ds_id}/export.csv?bbox=-180,-85,180,85&limit=1000000"
        cnt_path = f"/api/datasets/{ds_id}/count?bbox=116.35,39.88,116.45,39.95&t0={bmid}&t1={bmid + 86399}"
        stop_load = False
        exp_socks = []
        cnt_proc = None

        def slow_export_reader(sock):
            sock.settimeout(2.0)
            try:
                while not stop_load:
                    d = sock.recv(4096)
                    if not d:
                        break
                    time.sleep(0.25)
            except OSError:
                pass

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            exp_futs = []
            try:
                for _ in range(4):
                    s, _ = s27_e2e._open_export_socket(port, exp_path, rcvbuf=4096)
                    exp_socks.append(s)
                    exp_futs.append(ex.submit(slow_export_reader, s))
                # 8 native C keep-alive threads continuously saturating the 6-of-8 /count cap!
                cnt_proc = subprocess.Popen(
                    [BENCH_HTTP, "flood", str(port), cnt_path, "8"], stdout=subprocess.PIPE, text=True
                )
                time.sleep(0.1)

                out_304_load = subprocess.check_output(
                    [BENCH_HTTP, "bench304", str(port), q_untimed, etag_u, "1", "2000"], text=True, timeout=30
                ).strip()
                inline304_p99 = float(dict(tok.split("=") for tok in out_304_load.split())["p99"])

                loaded_tile_lats = []
                max_cnt_busy = 0.0
                max_exp_busy = 0.0
                both_sat = 0
                # Codex R2 L4: open a fresh foreground connection right before loaded tile sampling.
                c_load = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
                try:
                    for i in range(60):
                        st, _, _, dt = get_one(c_load, q_untimed)
                        assert st == 200, st
                        loaded_tile_lats.append(dt)
                        if i % 2 == 0:
                            ms, _, _ = scrape(port)
                            cb = s27_e2e.mget(ms, "gpstiles_workers_busy", pool="count")
                            eb = s27_e2e.mget(ms, "gpstiles_workers_busy", pool="export")
                            max_cnt_busy = max(max_cnt_busy, cb)
                            max_exp_busy = max(max_exp_busy, eb)
                            if cb == 6.0 and eb == 4.0:
                                both_sat += 1
                            assert cb <= 6.0, f"/count busy={cb} exceeded 6-worker cap"
                finally:
                    c_load.close()
            finally:
                stop_load = True
                if cnt_proc is not None:
                    cnt_proc.terminate()
                    cnt_out, _ = cnt_proc.communicate(timeout=10)
                else:
                    cnt_out = "ok=0"
                for s in exp_socks:
                    try:
                        s.close()
                    except OSError:
                        pass
                for f in exp_futs:
                    f.result(timeout=10)

        cnt_done = int(dict(tok.split("=") for tok in cnt_out.strip().split()).get("ok", "0")) if cnt_out.strip() else 0
        loaded_p95 = nearest_rank(loaded_tile_lats, 95)
        ratio = loaded_p95 / idle_p95 if idle_p95 > 0 else 999.0
        ncpu = os.cpu_count() or 1
        assert max_cnt_busy == 6.0 and max_exp_busy == 4.0 and both_sat >= 1, (
            f"simultaneous saturation not observed: max_cnt={max_cnt_busy}, max_exp={max_exp_busy}, both_sat={both_sat}"
        )
        assert cnt_done >= 100, f"too few /count completions during isolation test ({cnt_done})"
        assert ratio <= 2.0, f"tile p95 degraded {ratio:.2f}x under load (idle={idle_p95:.2f} ms, loaded={loaded_p95:.2f} ms)"
        assert inline304_p99 <= 0.5, f"inline 304 p99={inline304_p99:.3f} ms > 0.5 ms while workers saturated"

        # E2. Dedicated all-8-API-workers-pinned /metrics check: require >= 10 fully pinned (8/8) scrapes!
        tile_flood = subprocess.Popen(
            [BENCH_HTTP, "flood", str(port), q_1d, "16"], stdout=subprocess.PIPE, text=True
        )
        pinned_metrics_lats = []
        max_api_total = 0.0
        try:
            time.sleep(0.1)
            for _ in range(60):
                ms, _, mdt = scrape(port)
                api_tot = s27_e2e.mget(ms, "gpstiles_workers_busy", pool="api") + s27_e2e.mget(ms, "gpstiles_workers_busy", pool="count")
                max_api_total = max(max_api_total, api_tot)
                if api_tot == 8.0:
                    pinned_metrics_lats.append(mdt)
        finally:
            tile_flood.terminate()
            tile_flood.communicate(timeout=10)

        assert len(pinned_metrics_lats) >= 10, (
            f"too few fully-pinned (8/8) /metrics scrapes: got {len(pinned_metrics_lats)} (max_api={max_api_total})"
        )
        metrics_p99 = nearest_rank(pinned_metrics_lats, 99)
        assert metrics_p99 <= 5.0, f"/metrics p99={metrics_p99:.2f} ms > 5.0 ms with all 8 API workers pinned"

        print(f"  ok  isolation ({ncpu} cores, 8 C /count={cnt_done:,} reqs + 4 exports, {both_sat}/30 scrapes 6+4 simultaneous): "
              f"tile p95 {idle_p95:.2f}->{loaded_p95:.2f} ms ({ratio:.2f}x <= 2.0x) · "
              f"304 p99={inline304_p99:.3f} ms (<= 0.5) · /metrics ({len(pinned_metrics_lats)} pinned 8/8 scrapes) p99={metrics_p99:.2f} ms (<= 5.0)")

        prom_mode = run_promtool(txt_init)
        if prom_mode is not None:
            run_promtool(txt_cor)
            print(f"  ok  Prometheus /metrics passed strict 0.0.4 linter + real `promtool check metrics` ({prom_mode})")
        else:
            print("  ok  Prometheus /metrics passed strict 0.0.4 linter")
            print("  SKIPPED: external `promtool check metrics` (no host promtool or cached prom/prometheus:v2.55.1)")
    finally:
        c.close()
finally:
    stop_server(p, err_f)

# F. Slow-export 4096 B/s byte-rate floor under --timeout 1 kills 512 B/s trickler cleanly.
p2, port2, err_f2 = start_server(ds_path, timeout=1)
try:
    exp_path = f"/api/datasets/{ds_id}/export.csv?bbox=-180,-85,180,85&limit=1000000"
    sock, _ = s27_e2e._open_export_socket(port2, exp_path, rcvbuf=4096)
    t0 = time.monotonic()
    aborted = False
    try:
        sock.settimeout(2.0)
        while time.monotonic() - t0 < 12.0:
            try:
                _ = sock.recv(256)
            except (socket.timeout, ConnectionResetError, BrokenPipeError):
                pass
            ms, _, _ = scrape(port2)
            if (
                s27_e2e.mget(ms, "gpstiles_export_aborts_total", reason="slow_client") >= 1.0
                and s27_e2e.mget(ms, "gpstiles_workers_busy", pool="export") == 0.0
            ):
                aborted = True
                break
            time.sleep(0.5)
    finally:
        sock.close()
    dt = time.monotonic() - t0
    assert aborted, f"512 B/s trickler was NOT aborted within 12s"
    print(f"  ok  slow-export 4096 B/s floor aborted 512 B/s trickler in {dt:.2f} s and freed export slot")
finally:
    stop_server(p2, err_f2)

if not HAS_TDRIVE:
    print("  SKIPPED: real T-Drive 10.1M (no data/build/tdrive-timed.gpt2; synthetic 200K timed fixture validated)")
PY

# 5. Native Linux strace 0-pread64 proof wrapping server directly (works under Yama ptrace_scope=1, positive controls!).
if [ "$(uname -s)" = "Linux" ] && command -v strace > /dev/null 2>&1; then
    python3 -I -B - "$ROOT/build/gpstiles" "$tmp_dir" <<'PY' || fail "strace 0-pread proof failed"
import http.client, os, pathlib, signal, subprocess, sys, time
BIN, TMP = sys.argv[1], pathlib.Path(sys.argv[2])
csv_p, pts_p, g2_p = TMP / "st.csv", TMP / "st.pts", TMP / "st.gpt2"
csv_p.write_text("lon,lat,ts\n" + "".join(f"{116.3 + (i%50)*0.002:.5f},{39.9 + (i//50)*0.002:.5f},{1704067200 + i*60}\n" for i in range(2500)))
subprocess.check_call([BIN, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "--skip", "1", "-o", str(pts_p), str(csv_p)], stdout=subprocess.DEVNULL)
subprocess.check_call([BIN, "build", "--time-step", "60", "-o", str(g2_p), str(pts_p)], stdout=subprocess.DEVNULL)
trace_log = TMP / "strace.log"
p = subprocess.Popen(
    ["strace", "-f", "-e", "trace=pread64,preadv,read,fstat,newfstatat", "-o", str(trace_log), "--", BIN, "serve", "--port", "0", str(g2_p)],
    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True,
)
try:
    line = p.stdout.readline().strip()
    assert line.startswith("gpstiles serve: http://127.0.0.1:"), (line, p.stderr.read())
    port = int(line.rsplit(":", 1)[1].rstrip("/"))
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        # Positive control: cold 200 MUST emit >= 1 pread64 syscall!
        c.request("GET", "/tiles/st/0/0/0.png")
        r = c.getresponse(); etag = r.getheader("ETag"); _ = r.read(); assert r.status == 200
        time.sleep(0.15)
        warm_txt = trace_log.read_text(errors="replace")
        cold_preads = sum(1 for ln in warm_txt.splitlines() if "pread64(" in ln or "preadv(" in ln)
        assert cold_preads >= 1, f"positive control failed: expected >=1 pread64 on cold 200, got {cold_preads}"
        mark = trace_log.stat().st_size

        # Measured window: 500 inline 304s MUST emit 0 pread64/preadv, >=500 read, and >=500 fstat/newfstatat!
        for _ in range(500):
            c.request("GET", "/tiles/st/0/0/0.png", headers={"If-None-Match": etag})
            r = c.getresponse(); _ = r.read(); assert r.status == 304
        time.sleep(0.15)
        with open(trace_log, "rb") as f:
            f.seek(mark)
            tail = f.read().decode("utf-8", errors="replace")
        preads = [ln for ln in tail.splitlines() if "pread64(" in ln or "preadv(" in ln]
        reads = [ln for ln in tail.splitlines() if "read(" in ln]
        fstats = [ln for ln in tail.splitlines() if "fstat(" in ln or "newfstatat(" in ln]
        assert len(preads) == 0, f"expected 0 pread64/preadv during 500 inline 304s, saw {len(preads)}: {preads[:5]}"
        assert len(reads) >= 500, f"positive control failed: expected >=500 read(), saw {len(reads)}"
        assert len(fstats) >= 500, f"positive control failed: expected >=500 fstat/newfstatat(), saw {len(fstats)}"
        print(f"  ok  Linux strace: cold_pread64={cold_preads} (>=1) · 500 inline 304s: pread64/preadv=0, read={len(reads)}, fstat={len(fstats)}")
    finally:
        c.close()
finally:
    try:
        os.killpg(p.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        p.wait(timeout=5)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        p.wait(timeout=5)
PY
else
    echo "  SKIPPED: native Linux strace 0-pread proof (host=$(uname -s))"
fi

# 6. Optional Docker bench/run.py --mode http JSON check (matches current src_fingerprint, SKIPPED if absent).
S27_BENCH="$ROOT/build/bench/step27_http_tdrive.json"
if [ -f "$S27_BENCH" ]; then
    python3 -I -B - "$ROOT" "$S27_BENCH" <<'PY' || fail "step27_http_tdrive.json check failed"
import json, os, sys
ROOT, PATH = sys.argv[1], sys.argv[2]
sys.path.insert(0, os.path.join(ROOT, "bench"))
import config as bench_cfg, engines as bench_eng
doc = json.load(open(PATH))
bench_cfg.validate_summary_json(doc)
meta = doc["meta"]
assert meta.get("mode") == "http", meta.get("mode")
want_fp = bench_eng.compute_v2_src_fingerprint()
assert meta.get("src_fingerprint") == want_fp, (
    f"stale {PATH}: src_fingerprint={meta.get('src_fingerprint')} != current {want_fp}"
)
v2 = [r for r in doc["runs"] if r["engine"] == "gpstiles_v2" and r["status"] == "ok"]
by_lbl = {r["query_label"]: r for r in v2}
r200 = next(r for k, r in by_lbl.items() if "(keep-alive)" in k)
r304 = next(r for k, r in by_lbl.items() if "If-None-Match -> 304" in k)
riso = next(r for k, r in by_lbl.items() if "under 4 pinned exports" in k)
assert r200["warm_ms"]["p50"] <= 2.0, r200["warm_ms"]
assert r304["warm_ms"]["p50"] <= 0.1 and r304["warm_ms"]["p99"] <= 0.5, r304["warm_ms"]
assert riso["exports_verified_active"] == 4 and riso["isolation_ratio"] <= 2.0, riso
print(f"  ok  Docker bench --mode http (4 GiB/4 CPU, fresh src_fingerprint={want_fp}): "
      f"200 p50={r200['warm_ms']['p50']:.2f} ms (<=2.0) · "
      f"304 p50={r304['warm_ms']['p50']:.3f} ms / p99={r304['warm_ms']['p99']:.3f} ms (<=0.1/0.5) · "
      f"4-export isolation={riso['isolation_ratio']:.2f}x (<=2.0x)")
PY
else
    echo "  SKIPPED: Docker bench/run.py --mode http report (no build/bench/step27_http_tdrive.json)"
fi

ok "step 27 validation passed"

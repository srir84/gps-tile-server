"""Step 22 end-to-end tests (DESIGN §12.8, TESTING.md §9): 8-bit indexed PNG (PLTE+tRNS) with automatic
>255-color RGBA fallback, HTTP/1.1 keep-alive & pipelining & Nagle avoidance & request-smuggling rejection,
ETag/Cache-Control/If-None-Match -> 304 (including corrupt .gpt2 & WM anti-spoof), non-blocking reactor
response writes (no slow-reader worker pinning), slot-churn recovery, and export concurrency isolation."""
import concurrent.futures
import importlib.util
import json
import os
import pathlib
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]
ROOT = TESTS.parent
_BIN = os.environ.get("GPSTILES_BIN", "")
IS_TSAN = "/tsan/" in _BIN or bool(os.environ.get("TSAN_OPTIONS"))
IS_SAN = IS_TSAN or "/san/" in _BIN or bool(os.environ.get("ASAN_OPTIONS"))
SCALE = 5.0 if IS_TSAN else (3.0 if IS_SAN else 1.0)


def load(name, folder="oracle"):
    spec = importlib.util.spec_from_file_location(name, TESTS / folder / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gpt = load("gpt_rules")
tile = load("tile_rules")
srv_mod = load("test_server", "e2e")
Server, gpstiles, make_gpt = srv_mod.Server, srv_mod.gpstiles, srv_mod.make_gpt


def png_color_type(png_bytes):
    assert png_bytes[:8] == b"\x89PNG\r\n\x1a\n"
    assert png_bytes[12:16] == b"IHDR"
    return png_bytes[25]


def run_png_check(png_bytes, tmp_dir, name="tile.png", expect_ok=True):
    p = tmp_dir / name
    p.write_bytes(png_bytes)
    r = subprocess.run([sys.executable, "-I", "-B", str(ROOT / "tools" / "png_check.py"), str(p)],
                       capture_output=True, text=True)
    if expect_ok:
        assert r.returncode == 0, f"png_check.py failed on {name}: {r.stderr}"
    else:
        assert r.returncode != 0, f"png_check.py unexpectedly accepted invalid {name}"


def recv_http_response(sock, buf, is_head=False):
    """Reads one framed HTTP/1.1 response from `sock` using leftover buffer `buf`.
    Supports Content-Length and Transfer-Encoding: chunked. Returns (status, headers, body, rest)."""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(65536)
        if not chunk:
            raise EOFError(f"EOF before end of headers: {buf!r}")
        buf += chunk
    head_raw, _, rest = buf.partition(b"\r\n\r\n")
    lines = head_raw.decode("latin1").split("\r\n")
    parts = lines[0].split(" ", 2)
    assert parts[0] == "HTTP/1.1", lines[0]
    status = int(parts[1])
    headers = {}
    for line in lines[1:]:
        k, _, v = line.partition(":")
        headers[k.strip().lower()] = v.strip()
    if is_head or status == 304:
        return status, headers, b"", rest
    if "content-length" in headers:
        need = int(headers["content-length"])
        while len(rest) < need:
            chunk = sock.recv(65536)
            if not chunk:
                raise EOFError(f"EOF mid-body ({len(rest)}/{need})")
            rest += chunk
        return status, headers, rest[:need], rest[need:]
    if headers.get("transfer-encoding", "").lower() == "chunked":
        out = bytearray()
        while True:
            while b"\r\n" not in rest:
                ch = sock.recv(65536)
                if not ch:
                    raise EOFError("EOF mid-chunk size")
                rest += ch
            sz_line, _, rest = rest.partition(b"\r\n")
            sz = int(sz_line.split(b";", 1)[0], 16)
            if sz == 0:
                while len(rest) < 2:
                    ch = sock.recv(65536)
                    if not ch:
                        raise EOFError("EOF before chunk trailer CRLF")
                    rest += ch
                assert rest[:2] == b"\r\n"
                return status, headers, bytes(out), rest[2:]
            while len(rest) < sz + 2:
                ch = sock.recv(65536)
                if not ch:
                    raise EOFError("EOF mid-chunk body")
                rest += ch
            out.extend(rest[:sz])
            assert rest[sz:sz + 2] == b"\r\n"
            rest = rest[sz + 2:]
    raise AssertionError(f"unexpected framing without Content-Length: {headers}")


def make_chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)


def test_indexed_png_and_rgba_fallback_over_cli_and_http():
    """catches: broken indexed PLTE+tRNS tile encoding, wrong >255-color RGBA fallback, decoded pixel drift vs tile_rules.py, or png_check.py / tile_rules.decode_png() accepting opaque/malformed PNGs"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        distinct, seen = [], set()
        for c in range(1, 1001):
            rgb = tile.color(c, 1000)
            if rgb not in seen:
                seen.add(rgb)
                distinct.append(c)
        assert len(distinct) >= 256
        codes = []
        for idx in range(256):
            px = (idx % 128) + (0 if idx < 128 else 128)
            py = idx // 128
            cval = 1000 if idx == 255 else distinct[idx]
            codes.extend([gpt.code_of(px << 24, py << 24)] * cval)
        if 1000 not in distinct[:256]:
            codes.extend([gpt.code_of(2 << 24, 2 << 24)] * distinct[255])

        gpt_path = make_gpt(tmp, "palette", codes)
        max_px = gpt.header(sorted(codes))["max_pixel"]
        assert max_px[0] == 1000

        cases = [
            (0, 0, 0, 6),  # > 255 distinct colors -> automatic RGBA fallback
            (1, 0, 0, 3),  # 128 distinct colors -> 8-bit indexed PLTE+tRNS
            (1, 0, 1, 3),  # 0 points (empty tile) -> 8-bit indexed PLTE(1)+tRNS([0])
        ]
        with Server(gpt_path) as srv:
            for z, x, y, want_ctype in cases:
                out_png = tmp / f"z{z}_{x}_{y}.png"
                r = gpstiles("render", gpt_path, z, x, y, "-o", out_png)
                assert r.returncode == 0, r.stderr
                cli_bytes = out_png.read_bytes()
                assert png_color_type(cli_bytes) == want_ctype, (z, x, y, png_color_type(cli_bytes), want_ctype)
                run_png_check(cli_bytes, tmp, f"cli_{z}_{x}_{y}.png")

                st, hdr, http_bytes = srv.get(f"/tiles/palette/{z}/{x}/{y}.png")
                assert st == 200 and http_bytes == cli_bytes, (z, x, y, st)
                assert hdr.get("Date", "").endswith(" GMT"), hdr
                w, h, rows = tile.decode_png(http_bytes)
                assert (w, h) == (256, 256)
                want_counts = tile.pixel_counts(codes, z, x, y, gpt.x_of, gpt.y_of)
                assert int(hdr["X-Points"]) == sum(want_counts.values())
                for py in range(256):
                    for px in range(256):
                        assert rows[py][px] == tile.color(want_counts.get((px, py), 0), max_px[z]), (z, px, py)

        # Verify PNG type 6 with a valid suggested PLTE is ACCEPTED (PNG spec §11.2.2) by both decoder and png_check.py.
        ihdr2 = make_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 3, 0, 0, 0))
        ihdr2_rgba = make_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0))
        idat_ok = make_chunk(b"IDAT", zlib.compress(b"\x00\x00\x00\x00\x00\x00"))
        idat_oob = make_chunk(b"IDAT", zlib.compress(b"\x00\x00\x01\x00\x00\x00"))
        iend = make_chunk(b"IEND", b"")
        rgba2_raw = bytes([0, 10, 20, 30, 255, 40, 50, 60, 255, 0, 1, 2, 3, 4, 5, 6, 7, 8])
        rgba2_with_plte = (
            b"\x89PNG\r\n\x1a\n" + ihdr2_rgba + make_chunk(b"PLTE", b"\x11\x22\x33") +
            make_chunk(b"IDAT", zlib.compress(rgba2_raw)) + iend
        )
        w2, h2, r2 = tile.decode_png(rgba2_with_plte)
        assert (w2, h2) == (2, 2) and r2 == [[(10, 20, 30, 255), (40, 50, 60, 255)], [(1, 2, 3, 4), (5, 6, 7, 8)]]

        ihdr256_6 = make_chunk(b"IHDR", struct.pack(">IIBBBBB", 256, 256, 8, 6, 0, 0, 0))
        idat256_6 = make_chunk(b"IDAT", zlib.compress(bytes(256 * 1025)))
        run_png_check(b"\x89PNG\r\n\x1a\n" + ihdr256_6 + make_chunk(b"PLTE", b"\x00\x00\x00") + idat256_6 + iend,
                      tmp, "rgba_suggested_plte.png", expect_ok=True)

        # Verify tile_rules.decode_png() and tools/png_check.py reject invalid PNG layouts:
        # missing PLTE, bad PLTE length, tRNS > PLTE, OOB palette index, truncated chunk (ValueError not struct.error),
        # non-consecutive IDAT, invalid PLTE or tRNS inside RGBA, unknown critical chunk, bad tRNS, and bad RGBA filter.
        bad_decode = [
            b"\x89PNG\r\n\x1a\n" + ihdr2 + idat_ok + iend,  # missing PLTE
            b"\x89PNG\r\n\x1a\n" + ihdr2 + make_chunk(b"PLTE", b"\x00\x00") + idat_ok + iend,  # len % 3 != 0
            b"\x89PNG\r\n\x1a\n" + ihdr2 + make_chunk(b"PLTE", b"\x00\x00\x00") + make_chunk(b"tRNS", b"\x00\xff") + idat_ok + iend,
            b"\x89PNG\r\n\x1a\n" + ihdr2 + make_chunk(b"PLTE", b"\x00\x00\x00") + idat_oob + iend,  # index 1 >= 1
            b"\x89PNG\r\n\x1a\n" + ihdr2 + struct.pack(">I4s", 100, b"IDAT") + b"short",  # truncated chunk -> ValueError
            b"\x89PNG\r\n\x1a\n" + ihdr2 + make_chunk(b"PLTE", b"\x00\x00\x00") + make_chunk(b"IDAT", b"a") + make_chunk(b"tEXt", b"k\x00v") + make_chunk(b"IDAT", b"b") + iend,
            b"\x89PNG\r\n\x1a\n" + ihdr2_rgba + make_chunk(b"PLTE", b"\x00\x00") + make_chunk(b"IDAT", zlib.compress(bytes(2 * 9))) + iend,
            b"\x89PNG\r\n\x1a\n" + ihdr2_rgba + make_chunk(b"tRNS", b"\x00") + make_chunk(b"IDAT", zlib.compress(bytes(2 * 9))) + iend,
            b"\x89PNG\r\n\x1a\n" + ihdr2 + make_chunk(b"PLTE", b"\x00\x00\x00") + make_chunk(b"FOOB", b"x") + idat_ok + iend,
        ]
        for idx, bad in enumerate(bad_decode):
            try:
                tile.decode_png(bad)
            except ValueError:
                pass
            else:
                raise AssertionError(f"tile_rules.decode_png accepted bad PNG #{idx}")

        ihdr256_3 = make_chunk(b"IHDR", struct.pack(">IIBBBBB", 256, 256, 8, 3, 0, 0, 0))
        idat256_3 = make_chunk(b"IDAT", zlib.compress(bytes(256 * 257)))
        bad_rgba_raw = bytearray(256 * 1025)
        bad_rgba_raw[1025] = 5  # invalid PNG row filter 5 on row 1
        run_png_check(b"\x89PNG\r\n\x1a\n" + ihdr256_3 + make_chunk(b"PLTE", b"\x00\x00\x00") + idat256_3 + iend,
                      tmp, "no_trns.png", expect_ok=False)
        run_png_check(b"\x89PNG\r\n\x1a\n" + ihdr256_3 + make_chunk(b"PLTE", b"\x00\x00\x00") + make_chunk(b"tRNS", b"\xff") + idat256_3 + iend,
                      tmp, "opaque_trns.png", expect_ok=False)
        run_png_check(b"\x89PNG\r\n\x1a\n" + ihdr256_3 + make_chunk(b"PLTE", b"\x00\x00\x00\xff\x00\x00") + make_chunk(b"tRNS", b"\x00\x00") + idat256_3 + iend,
                      tmp, "extra_zero_trns.png", expect_ok=False)
        run_png_check(b"\x89PNG\r\n\x1a\n" + ihdr256_6 + make_chunk(b"IDAT", zlib.compress(bytes(bad_rgba_raw))) + iend,
                      tmp, "bad_rgba_filter.png", expect_ok=False)


def test_http11_keepalive_pipelining_nagle_limits_idle_and_smuggling():
    """catches: sockets not reused on keep-alive, Nagle/delayed-ACK stall on sequential keep-alive tiles, pipelined bytes dropped, bad Host accepted on 2nd keep-alive request, POST-with-body returning 400 instead of 405, obs-fold or leading-CRLF bugs, or request smuggling accepted"""
    with tempfile.TemporaryDirectory() as tmp:
        sets = srv_mod.datasets_folder(pathlib.Path(tmp))
        path, _ = sets["big"]
        with Server(path, extra=("--timeout", "1")) as srv:
            # 1. Sequential requests over ONE socket (including leading CRLF, Content-Length: 0, Date on 200 & 404).
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                local_ep = s.getsockname()
                buf = b""
                seq = [
                    ("GET", "/", b"", b"\r\n"),  # single leading CRLF allowed per RFC 9112 §2.2
                    ("GET", "/app.js", b"", b""),
                    ("GET", "/api/datasets", b"", b""),
                    ("GET", "/tiles/big/0/0/0.png", b"", b""),
                    ("GET", "/api/datasets/big/count?bbox=-180,-85,180,85", b"", b""),
                    ("GET", "/nope", b"", b""),
                    ("HEAD", "/tiles/big/0/0/0.png", b"", b""),
                    ("GET", "/api/datasets", b"Content-Length: 0\r\n", b""),
                ]
                want_statuses = [200, 200, 200, 200, 200, 404, 200, 200]
                for (method, target, extra, prefix), want_st in zip(seq, want_statuses):
                    req = prefix + f"{method} {target} HTTP/1.1\r\nHost: 127.0.0.1\r\n".encode() + extra + b"\r\n"
                    s.sendall(req)
                    st, hdr, body, buf = recv_http_response(s, buf, is_head=(method == "HEAD"))
                    assert st == want_st, (method, target, st, hdr)
                    assert hdr.get("connection") == "keep-alive", (target, hdr)
                    assert hdr.get("date", "").endswith(" GMT"), (target, hdr)
                    assert "timeout=1" in hdr.get("keep-alive", ""), hdr
                    assert s.getsockname() == local_ep
                    if target.endswith(".png") and method == "GET":
                        assert tile.decode_png(body)[:2] == (256, 256)

                # 2. Pipelined 3-request burst on the SAME socket + Connection: keep-alive, Close.
                pipe_req = (
                    b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                    b"GET /tiles/big/0/0/0.png HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                    b"GET /missing HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive, Close\r\n\r\n"
                )
                s.sendall(pipe_req)
                st1, _, b1, buf = recv_http_response(s, buf)
                st2, _, b2, buf = recv_http_response(s, buf)
                st3, h3, _, buf = recv_http_response(s, buf)
                assert (st1, st2, st3) == (200, 200, 404), (st1, st2, st3)
                assert json.loads(b1)["datasets"][0]["id"] == "big"
                assert tile.decode_png(b2)[:2] == (256, 256)
                assert h3.get("connection") == "close" and h3.get("date", "").endswith(" GMT"), h3
                t0 = time.monotonic()
                assert buf == b"" and s.recv(4096) == b""
                assert time.monotonic() - t0 < 0.8 * SCALE

            # 3. 50 sequential 200 tiles on ONE keep-alive socket: catches Nagle + delayed-ACK (~40ms/req -> 2s+).
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                buf = b""
                t0 = time.monotonic()
                for _ in range(50):
                    s.sendall(b"GET /tiles/big/0/0/0.png HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    st, hdr, body, buf = recv_http_response(s, buf)
                    assert st == 200 and len(body) > 0 and hdr.get("connection") == "keep-alive"
                elapsed = time.monotonic() - t0
                assert elapsed < 1.0 * SCALE, f"50 keep-alive tiles took {elapsed:.2f}s (Nagle/delayed-ACK?)"

            # 3b. Split leading CRLF (\r in read 1, \nGET... in read 2) must still be skipped (RFC 9112 §2.2).
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"\r")
                time.sleep(0.03)
                s.sendall(b"\nGET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                st, hdr, body, _ = recv_http_response(s, b"")
                assert st == 200 and hdr.get("connection") == "keep-alive" and json.loads(body)["datasets"], (st, hdr)

            # 4. Bad Host on 2nd keep-alive request MUST be refused with 403 + close (no DNS rebinding bypass).
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                st1, _, _, buf = recv_http_response(s, b"")
                assert st1 == 200
                s.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: evil.example\r\n\r\n")
                st2, h2, _, buf = recv_http_response(s, buf)
                assert st2 == 403 and h2.get("connection") == "close"
                assert buf == b"" and s.recv(4096) == b""

            # 5. NUL byte in pipelined 2nd request after valid 1st request: 1st succeeds (200), 2nd fails (400) + closes.
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\nGET /bad\x00 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                st1, _, _, buf = recv_http_response(s, b"")
                st2, h2, _, buf = recv_http_response(s, buf)
                assert st1 == 200 and st2 == 400 and h2.get("connection") == "close"
                assert buf == b"" and s.recv(4096) == b""

            # 6. HTTP/1.0 default close vs HTTP/1.0 + Connection: keep-alive reuse.
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"GET /api/datasets HTTP/1.0\r\n\r\n")
                st, hdr, _, buf = recv_http_response(s, b"")
                assert st == 200 and hdr.get("connection") == "close"
                assert buf == b"" and s.recv(4096) == b""

            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"GET /api/datasets HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n")
                st1, h1, _, buf = recv_http_response(s, b"")
                assert st1 == 200 and h1.get("connection") == "keep-alive"
                s.sendall(b"GET /api/datasets/big HTTP/1.0\r\n\r\n")
                st2, h2, _, buf = recv_http_response(s, buf)
                assert st2 == 200 and h2.get("connection") == "close"
                assert buf == b"" and s.recv(4096) == b""

            # 7. SERVER_KEEPALIVE_MAX = 100: 99 keep-alive answers, 100th closes cleanly.
            with socket.create_connection(("127.0.0.1", srv.port), timeout=15) as s:
                buf = b""
                for i in range(1, 101):
                    s.sendall(b"GET /api/datasets/big HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    st, hdr, _, buf = recv_http_response(s, buf)
                    assert st == 200, i
                    assert hdr.get("connection") == ("keep-alive" if i < 100 else "close"), (i, hdr)
                assert buf == b"" and s.recv(4096) == b""

            # 8. Idle keep-alive connection closes silently after idle_timeout (NO 408).
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                st, hdr, _, buf = recv_http_response(s, b"")
                assert st == 200 and hdr.get("connection") == "keep-alive"
                t0 = time.monotonic()
                eof = s.recv(4096)
                elapsed = time.monotonic() - t0
                assert eof == b"", f"idle keep-alive must close silently: {eof!r}"
                assert 0.5 <= elapsed < 3.5 * SCALE, elapsed

            # 9. Request-smuggling, obs-fold, POST-with-body (405 + Allow!), and export no-pipelining exception.
            smuggle = b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
            bad_cases = [
                (b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n" + smuggle, 400, None),
                (b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5\r\n\r\nhello" + smuggle, 400, None),
                (b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n" + smuggle, 400, None),
                (b"GET /api/data\tsets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" + smuggle, 400, None),
                (b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nX-A: 1\r\n continued\r\n\r\n" + smuggle, 400, None),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5\r\n\r\nhello" + smuggle, 405, "GET, HEAD"),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n" + smuggle, 405, "GET, HEAD"),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n" + smuggle, 405, "GET, HEAD"),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: gzip\r\n\r\n" + smuggle, 400, None),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked, gzip\r\n\r\n" + smuggle, 400, None),
                (b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked, chunked\r\n\r\n" + smuggle, 400, None),
            ]
            for req, want_st, want_allow in bad_cases:
                with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                    s.sendall(req)
                    st, hdr, _, buf = recv_http_response(s, b"")
                    assert st == want_st and hdr.get("connection") == "close", (req[:60], st, hdr)
                    assert hdr.get("cache-control") == "no-store" and hdr.get("date", "").endswith(" GMT"), hdr
                    if want_allow is not None:
                        assert hdr.get("allow") == want_allow, hdr
                    assert buf == b"" and s.recv(4096) == b"", "smuggled second request must never be answered"

            # Export always closes (Connection: close) even if followed by a pipelined request.
            with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                s.sendall(
                    b"HEAD /api/datasets/big/export.csv?bbox=-180,-85,180,85&limit=5 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                    + smuggle
                )
                st, hdr, _, buf = recv_http_response(s, b"", is_head=True)
                assert st == 200 and hdr.get("connection") == "close" and hdr.get("date", "").endswith(" GMT"), hdr
                assert buf == b"" and s.recv(4096) == b""


def test_etag_cache_control_if_none_match_304_and_corrupt_no_spoof():
    """catches: missing ETag/Cache-Control/Date/CSP on 304, broken If-None-Match (strong/weak/split headers/*), export If-None-Match:* not returning 304, or early 304 hiding corrupt .gpt2 superblock or corrupt WM time index"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        # Timed .gpt2 so we can test BOTH corrupt superblock AND corrupt WM time index under If-None-Match: *.
        csv_p = tmp / "pts.csv"
        base_ts = 1700000000
        with open(csv_p, "w", encoding="utf-8") as f:
            for i in range(60000):
                lon = -170.0 + (i / 60000.0) * 340.0
                lat = -40.0 + (i % 80) * 1.0
                ts = base_ts + (i % 100) * 60
                f.write(f"{i},{ts},{lon:.6f},{lat:.6f}\n")
        t_pts = tmp / "t.pts"
        assert gpstiles("import", "--time-col", "2", "--lon-col", "3", "--lat-col", "4", "-o", t_pts, csv_p).returncode == 0
        good_f = tmp / "good.gpt2"
        corrupt_sb = tmp / "corrupt_sb.gpt2"
        corrupt_wm = tmp / "corrupt_wm.gpt2"
        assert gpstiles("build", "--time-step", "60", "-o", good_f, t_pts).returncode == 0

        raw_sb = bytearray(good_f.read_bytes())
        sb0_off = struct.unpack_from("<Q", raw_sb, 296)[0]
        raw_sb[sb0_off + 20] ^= 0xFF
        corrupt_sb.write_bytes(raw_sb)

        raw_wm = bytearray(good_f.read_bytes())
        wm_off = struct.unpack_from("<Q", raw_wm, 344)[0]
        raw_wm[wm_off + 192 + 64 * 64 + 16] ^= 0xFF  # level 0 chunk 1
        corrupt_wm.write_bytes(raw_wm)

        with Server(good_f, corrupt_sb, corrupt_wm) as srv:
            cacheable = [
                "/",
                "/app.js",
                "/api/datasets",
                "/api/datasets/good",
                "/tiles/good/0/0/0.png",
                f"/tiles/good/0/0/0.png?t0={base_ts + 600}&t1={base_ts + 3000}",
                "/api/datasets/good/count?bbox=-180,-85,180,85",
            ]
            for path in cacheable:
                with socket.create_connection(("127.0.0.1", srv.port), timeout=10) as s:
                    buf = b""
                    s.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    st, hdr, body, buf = recv_http_response(s, buf)
                    assert st == 200 and len(body) > 0, (path, st)
                    etag = hdr.get("etag", "")
                    # A file of the page is named by its checksum and size, everything else by 128 bits
                    assert re.fullmatch(r'"\d+-\d+"' if path in ("/", "/app.js") else r'"[0-9a-f]{16}-[0-9a-f]{16}"', etag), (path, etag)
                    assert hdr.get("cache-control") == "private, no-cache", (path, hdr)
                    assert hdr.get("date", "").endswith(" GMT"), (path, hdr)

                    for method, inm_hdrs in [
                        ("GET", f"If-None-Match: {etag}\r\n"),
                        ("GET", f"If-None-Match: W/{etag}\r\n"),
                        ("GET", f'If-None-Match: "nope", W/{etag}, "other"\r\n'),
                        ("GET", f'If-None-Match: "first"\r\nIf-None-Match: {etag}\r\n'),  # split across 2 headers
                        ("GET", "If-None-Match: *\r\n"),
                        ("HEAD", f"If-None-Match: {etag}\r\n"),
                    ]:
                        s.sendall(f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n{inm_hdrs}\r\n".encode())
                        st3, h3, b3, buf = recv_http_response(s, buf, is_head=(method == "HEAD"))
                        assert st3 == 304 and b3 == b"", (path, method, inm_hdrs, st3, h3)
                        assert h3.get("etag") == etag and h3.get("cache-control") == "private, no-cache", h3
                        assert "content-length" not in h3 and "x-points" not in h3, h3
                        assert h3.get("date", "").endswith(" GMT"), h3
                        assert h3.get("connection") == "keep-alive", h3
                        if path in ("/", "/app.js"):
                            assert "default-src 'none'" in h3.get("content-security-policy", ""), h3

                    # Non-matching, lowercase w/, spaces in tag, and malformed single- or multi-line If-None-Match -> 200.
                    bad_inm_blocks = [
                        f"If-None-Match: w/{etag}\r\n",
                        'If-None-Match: "different"\r\n',
                        "If-None-Match: *bogus\r\n",
                        'If-None-Match: "other", *\r\n',
                        f"If-None-Match: {etag}, *\r\n",
                        'If-None-Match: "a b"\r\n',
                        f'If-None-Match: {etag}, "a b"\r\n',
                        'If-None-Match: "old"\r\nIf-None-Match: *\r\n',
                        f"If-None-Match: {etag}\r\nIf-None-Match: garbage\r\n",
                        "If-None-Match: *\r\nIf-None-Match: *\r\n",
                    ]
                    for inm_blk in bad_inm_blocks:
                        s.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n{inm_blk}\r\n".encode())
                        st2, _, b2, buf = recv_http_response(s, buf)
                        assert st2 == 200 and b2 == body, (path, inm_blk, st2)

            # CSV export: RFC 9110 §13.1.2 standalone If-None-Match: * returns bodyless 304 + no-store + Date + close;
            # normal GET without wildcard streams 200 with Cache-Control: no-store and Date (no ETag).
            st, hdr, body = srv.get("/api/datasets/good/export.csv?bbox=-180,-85,180,85&limit=5",
                                    headers={"If-None-Match": "*"})
            assert st == 304 and body == b"" and hdr.get("Cache-Control") == "no-store", (st, hdr)
            assert hdr.get("Date", "").endswith(" GMT") and "Content-Length" not in hdr, hdr
            st, hdr, body = srv.get("/api/datasets/good/export.csv?bbox=-180,-85,180,85&limit=5",
                                    headers={"If-None-Match": '"some-tag"'})
            assert st == 200 and hdr.get("Cache-Control") == "no-store" and "ETag" not in hdr, hdr
            assert hdr.get("Date", "").endswith(" GMT"), hdr

            # Corrupt .gpt2 superblock AND corrupt WM time index MUST return 500 + no-store even with If-None-Match: *!
            for bad_path in (
                "/tiles/corrupt_sb/0/0/0.png",
                "/api/datasets/corrupt_sb/count?bbox=-180,-85,180,85",
                f"/tiles/corrupt_wm/0/0/0.png?t0={base_ts + 600}&t1={base_ts + 3000}",
                f"/api/datasets/corrupt_wm/count?bbox=0,-40,170,40&t0={base_ts + 600}&t1={base_ts + 3000}",
                f"/api/datasets/corrupt_wm/export.csv?bbox=0,-40,170,40&t0={base_ts + 600}&t1={base_ts + 3000}",
            ):
                st, hdr, _ = srv.get(bad_path, headers={"If-None-Match": "*"})
                assert st == 500 and hdr.get("Cache-Control") == "no-store", (bad_path, st, hdr)


def test_export_isolation_worker_pinning_and_slot_churn_recovery():
    """catches: exports starving tiles, missing/out-of-order waiter promotion, half-closed waiter dropped, cancelled queued exports leaking wait slots, stalled export not releasing slot on idle timeout, slow tile/static readers pinning the 8 API workers, or leaked active_conns slots after 320+ mixed connections"""
    world = "-180,-85.05112877980659,180,85.05112877980659"
    with tempfile.TemporaryDirectory() as tmp:
        codes = [gpt.code_of(x * 4096, 0) for x in range(250_000)]  # ~6 MB CSV export
        path = make_gpt(pathlib.Path(tmp), "big", codes)

        # Part A1: Export concurrency isolation + FIFO waiter promotion + half-close preservation + confirmed RST cancel.
        with Server(path, extra=("--timeout", "3")) as srv:
            running = []
            waiting = []
            try:
                # 1. Start 4 active exports and confirm each actually starts streaming 200 OK (proves all 4 export workers active).
                for _ in range(4):
                    s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    s.sendall(f"GET /api/datasets/big/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    s.settimeout(5.0)
                    head = s.recv(128)
                    assert head.startswith(b"HTTP/1.1 200 OK"), head
                    running.append(s)

                # 2. Enqueue 4 waiting exports into CONN_EXPORT_WAIT (w1 half-closes with SHUT_WR per RFC 9112 §9.6!).
                wait_limits = [11, 12, 13, 14]
                for idx, lim in enumerate(wait_limits):
                    s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    s.sendall(f"GET /api/datasets/big/export.csv?bbox={world}&limit={lim} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    if idx == 1:
                        s.shutdown(socket.SHUT_WR)  # clean half-close MUST be preserved through promotion!
                    waiting.append((s, lim))

                # Confirm the 9th GET and HEAD exports immediately get 503 + Retry-After: 1 + Date + no-store.
                deadline_503 = time.monotonic() + 2.0 * SCALE
                while True:
                    st, hdr, _ = srv.get(f"/api/datasets/big/export.csv?bbox={world}&limit=5")
                    if st == 503:
                        break
                    assert time.monotonic() < deadline_503, f"expected 503 on 9th export, got {st}"
                    time.sleep(0.02)
                assert hdr.get("Retry-After") == "1" and hdr.get("Cache-Control") == "no-store", hdr
                assert hdr.get("Date", "").endswith(" GMT"), hdr
                st_h, hdr_h, _ = srv.get(f"/api/datasets/big/export.csv?bbox={world}&limit=5", method="HEAD")
                assert st_h == 503 and hdr_h.get("Retry-After") == "1", (st_h, hdr_h)

                # 3. Cancel w3 with a CONFIRMED TCP RST (SO_LINGER {1,0}): reactor MUST free its wait slot immediately!
                rst_sock, _ = waiting.pop()
                rst_sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                rst_sock.close()
                time.sleep(0.05)
                rep = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                rep.sendall(f"GET /api/datasets/big/export.csv?bbox={world}&limit=15 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                waiting.append((rep, 15))
                time.sleep(0.05)
                assert srv.get(f"/api/datasets/big/export.csv?bbox={world}&limit=5")[0] == 503
                rep.setblocking(False)
                try:
                    got = rep.recv(64)
                    assert not got.startswith(b"HTTP/1.1 503"), f"replacement waiter got 503: {got!r}"
                except BlockingIOError:
                    pass
                rep.setblocking(True)

                # 4. While all 4 export workers + 4 waiters are occupied, 32 concurrent tile/API requests answer fast!
                targets = ["/tiles/big/0/0/0.png", "/tiles/big/4/0/0.png", "/api/datasets",
                           f"/api/datasets/big/count?bbox={world}"] * 8
                t0 = time.monotonic()
                with concurrent.futures.ThreadPoolExecutor(16) as pool:
                    results = list(pool.map(srv.get, targets))
                elapsed = time.monotonic() - t0
                assert elapsed < 1.5 * SCALE, f"tiles stalled by exports ({elapsed:.2f}s)"
                assert all(st == 200 for st, _, _ in results)

                # 5. Release the 4 running exports BEFORE waiter timeout: ALL 4 queued waiters (including SHUT_WR w1!)
                #    MUST be promoted and return 200 OK with their exact requested X-Rows and CSV bodies!
                for rs in running:
                    rs.close()
                running.clear()
                for idx, (ws, lim) in enumerate(waiting):
                    ws.settimeout(5.0 * SCALE)
                    st_w, hdr_w, body_w, _ = recv_http_response(ws, b"")
                    assert st_w == 200 and int(hdr_w.get("x-rows", -1)) == lim, (idx, lim, st_w, hdr_w)
                    assert body_w.startswith(b"lon,lat\n") and body_w.count(b"\n") == lim + 1, (idx, lim, body_w[:80])
                    ws.close()
                waiting.clear()

                # 6. Prove strict FIFO promotion order: fill 4 running exports, queue w_first (large) then w_second
                #    (limit=7), release ONLY 1 running export -> w_first starts streaming 200 while w_second waits;
                #    release a 2nd running export -> w_second completes 200 with X-Rows: 7!
                for _ in range(4):
                    s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    s.sendall(f"GET /api/datasets/big/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    s.settimeout(5.0)
                    assert s.recv(128).startswith(b"HTTP/1.1 200 OK")
                    running.append(s)
                w_first = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                w_first.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                w_first.sendall(f"GET /api/datasets/big/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                waiting.append((w_first, 0))
                time.sleep(0.05)  # deterministic arrival order: w_first before w_second
                w_second = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                w_second.sendall(f"GET /api/datasets/big/export.csv?bbox={world}&limit=7 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                waiting.append((w_second, 7))
                time.sleep(0.05)
                running.pop().close()  # frees 1 slot -> must promote w_first, NOT w_second!
                w_first.settimeout(5.0 * SCALE)
                assert w_first.recv(128).startswith(b"HTTP/1.1 200 OK")
                time.sleep(0.05)
                w_second.setblocking(False)
                try:
                    early = w_second.recv(64)
                    raise AssertionError(f"FIFO broken: second waiter responded early: {early!r}")
                except BlockingIOError:
                    pass
                w_second.setblocking(True)
                running.pop().close()  # frees 2nd slot -> now promotes w_second!
                w_second.settimeout(5.0 * SCALE)
                st2, h2, b2, _ = recv_http_response(w_second, b"")
                assert st2 == 200 and int(h2.get("x-rows", -1)) == 7 and b2.count(b"\n") == 8, (st2, h2)
            finally:
                for s in running:
                    s.close()
                for s, _ in waiting:
                    s.close()

        # Part A2: Waiter timeout 503 (~1s) + stalled running exports recovering on 3*timeout (3s) WITHOUT disconnect!
        with Server(path, extra=("--timeout", "1")) as srv:
            running = []
            try:
                for _ in range(4):
                    s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    s.sendall(f"GET /api/datasets/big/export.csv?bbox={world} HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    s.settimeout(5.0)
                    assert s.recv(128).startswith(b"HTTP/1.1 200 OK")
                    running.append(s)
                with socket.create_connection(("127.0.0.1", srv.port), timeout=5) as ws:
                    ws.sendall(f"GET /api/datasets/big/export.csv?bbox={world}&limit=5 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n".encode())
                    ws.settimeout(3.0 * SCALE)
                    assert ws.recv(512).startswith(b"HTTP/1.1 503 ")
                recover_deadline = time.monotonic() + 7.0 * SCALE
                recovered = False
                while time.monotonic() < recover_deadline:
                    st, hdr, _ = srv.get(f"/api/datasets/big/export.csv?bbox={world}&limit=5")
                    if st == 200 and int(hdr["X-Rows"]) == 5:
                        recovered = True
                        break
                    time.sleep(0.2)
                assert recovered, "stalled running exports did not release slots on idle-write timeout"
            finally:
                for s in running:
                    s.close()

        # Part B: Non-blocking reactor response writes (12 non-reading clients on pipelined /leaflet/leaflet.js
        # must NEVER pin the 8 API worker threads!) + 320-connection slot churn + 128 simultaneous keep-alives (with 192 files it has no more)!
        with Server(path, extra=("--timeout", "2", "--workers", "8"), files=192) as srv:
            slow_readers = []
            try:
                burst = b"GET /leaflet/leaflet.js HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" * 40
                for _ in range(12):  # > 8 API workers!
                    sr = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    sr.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    sr.sendall(burst)
                    slow_readers.append(sr)
                time.sleep(0.1)
                t0 = time.monotonic()
                with concurrent.futures.ThreadPoolExecutor(16) as pool:
                    res = list(pool.map(srv.get, ["/tiles/big/0/0/0.png"] * 32))
                elapsed = time.monotonic() - t0
                assert elapsed < 1.5 * SCALE, f"API workers pinned by slow readers ({elapsed:.2f}s)"
                assert all(st == 200 for st, _, _ in res)
            finally:
                for sr in slow_readers:
                    sr.close()

            # Burst 24 concurrent tile requests where 16 confirm-RST immediately (exercises CONN_API_WAIT RST drop)
            # alongside 8 healthy requests that must all succeed cleanly without leaking slots.
            rst_api = []
            ok_api = []
            try:
                for i in range(24):
                    s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    s.sendall(b"GET /tiles/big/0/0/0.png HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    if i % 3 == 0:
                        ok_api.append(s)
                    else:
                        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                        rst_api.append(s)
                for s in rst_api:
                    s.close()
                for s in ok_api:
                    st, _, body, _ = recv_http_response(s, b"")
                    assert st == 200 and tile.decode_png(body)[:2] == (256, 256)
            finally:
                for s in ok_api:
                    s.close()

            # Cycle 320 connections across every path (200 close, 400, 405, half-close, immediate RST) then
            # hold 128 concurrent keep-alive sockets and complete TWO requests on EVERY original socket!
            for i in range(320):
                kind = i % 5
                s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                if kind == 0:
                    s.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
                    assert s.recv(128).startswith(b"HTTP/1.1 200 ")
                elif kind == 1:
                    s.sendall(b"BAD\r\n\r\n")
                    assert s.recv(128).startswith(b"HTTP/1.1 400 ")
                elif kind == 2:
                    s.sendall(b"POST /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n")
                    assert s.recv(128).startswith(b"HTTP/1.1 405 ")
                elif kind == 3:
                    s.sendall(b"GET /api/data")
                    s.shutdown(socket.SHUT_WR)
                    assert s.recv(128).startswith(b"HTTP/1.1 400 ")
                else:
                    s.sendall(b"GET /leaflet/leaflet.js HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))  # RST mid-response
                s.close()

            # Allow any brief lingering closes to finish, then open 128 simultaneous keep-alive connections
            # and verify TWO full 200 OK exchanges on ALL 128 original sockets (proves zero leaked slots!).
            time.sleep(0.1)
            conns = []
            bufs = [b""] * 128
            try:
                for _ in range(128):
                    c = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
                    c.sendall(b"GET /api/datasets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    conns.append(c)
                for idx, c in enumerate(conns):
                    st, hdr, _, bufs[idx] = recv_http_response(c, bufs[idx])
                    assert st == 200 and hdr.get("connection") == "keep-alive", (idx, st, hdr)
                for c in conns:
                    c.sendall(b"GET /api/datasets/big HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                for idx, c in enumerate(conns):
                    st, hdr, body, bufs[idx] = recv_http_response(c, bufs[idx])
                    assert st == 200 and hdr.get("connection") == "keep-alive", (idx, st, hdr)
                    assert json.loads(body)["id"] == "big"
            finally:
                for c in conns:
                    c.close()

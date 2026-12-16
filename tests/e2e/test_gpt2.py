"""End-to-end tests for Step 20 (.gpt2 out-of-RAM compressed format): independent Python FOR-64
decoding against sorted() and oracle pixel/box rules, populated dense & sparse CLI/HTTP parity,
multi-run determinism, concurrent pread() requests, corrupt/truncated refusal, and dataset ids."""
import concurrent.futures
import http.client
import importlib.util
import json
import os
import pathlib
import random
import select
import socket
import struct
import subprocess
import tempfile
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]


def load(name):
    spec = importlib.util.spec_from_file_location(name, TESTS / "oracle" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gpt = load("gpt_rules")
box = load("box_rules")
tile = load("tile_rules")


def interleave(x, y):
    c = 0
    for b in range(32):
        c |= ((x >> b) & 1) << (2 * b)
        c |= ((y >> b) & 1) << (2 * b + 1)
    return c


def unsplit(code):
    return gpt.x_of(code), gpt.y_of(code)


def decode_gpt2_codes(raw):
    """Independent pure-Python FOR-64 .gpt2 superblock decoder (checks header/dir/block CRCs)."""
    assert raw[:8] == b"GPSTILE2"
    ver, hsz, hcrc, flags = struct.unpack_from("<IIII", raw, 8)
    assert ver == 2 and hsz == 512 and flags == 0
    hcopy = bytearray(raw[:512])
    hcopy[16:20] = b"\x00\x00\x00\x00"
    assert (zlib.crc32(hcopy) & 0xFFFFFFFF) == hcrc
    count = struct.unpack_from("<Q", raw, 24)[0]
    b_cnt = struct.unpack_from("<Q", raw, 280)[0]
    dir_off, pidx_off = struct.unpack_from("<QQ", raw, 312)
    dir_crc = struct.unpack_from("<I", raw, 336)[0]
    assert (zlib.crc32(raw[dir_off:pidx_off]) & 0xFFFFFFFF) == dir_crc
    block_offs = struct.unpack_from(f"<{b_cnt + 1}Q", raw, dir_off + 8 * b_cnt)
    block_crcs = struct.unpack_from(f"<{b_cnt}I", raw, dir_off + 8 * b_cnt + 8 * (b_cnt + 1))

    out = []
    for b in range(b_cnt):
        sb = raw[block_offs[b]:block_offs[b + 1]]
        assert (zlib.crc32(sb) & 0xFFFFFFFF) == block_crcs[b]
        n = min(4096, count - 4096 * b)
        nsb = (n + 63) // 64
        rel_offs = struct.unpack_from(f"<{nsb}H", sb, 0)
        for j in range(nsb):
            m = min(64, n - 64 * j)
            pos = rel_offs[j]
            base = struct.unpack_from("<Q", sb, pos)[0]
            bw = sb[pos + 8]
            out.append(base)
            if m > 1:
                plen = ((m - 1) * bw + 7) // 8
                packed = sb[pos + 9:pos + 9 + plen]
                bits = int.from_bytes(packed, "little") if plen else 0
                mask = (1 << bw) - 1
                for i in range(1, m):
                    out.append(base + ((bits >> ((i - 1) * bw)) & mask))
    assert len(out) == count
    return out


def gpstiles(*args, timeout=60):
    return subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True,
                          timeout=timeout)


def parse_kv(text):
    out = {}
    for line in text.splitlines():
        k, v = line.split("=", 1)
        out[k] = v
    return out


def make_clustered_pts(path, n_cluster=135000, n_global=15000, seed=20):
    """Writes a 150k-point .pts with a dense Beijing cluster (>= 131,072 pts, triggering the
    default sparse pyramid across zooms 0..10) plus global scattered points. Returns raw codes."""
    rng = random.Random(seed)
    bx, by = box.world_x(116.391), box.world_y(39.907)
    codes_list = []
    codes = bytearray(8 * (n_cluster + n_global))
    pack = struct.Struct("<Q").pack_into
    off = 0
    for i in range(n_cluster):
        if i < 500:
            x, y = bx, by
        else:
            x = (bx & ~0x3FFFFF) | rng.getrandbits(22)
            y = (by & ~0x3FFFFF) | rng.getrandbits(22)
        c = interleave(x, y)
        codes_list.append(c)
        pack(codes, off, c)
        off += 8
    for _ in range(n_global):
        c = rng.getrandbits(64)
        codes_list.append(c)
        pack(codes, off, c)
        off += 8
    path.write_bytes(codes)
    return codes_list


def populated_tiles_for_cluster(codes):
    """Picks populated dense (z=0,1,5,10) and populated multi-superblock sparse (z=11,12,14) tiles
    directly from the fixture's points so no parity assertion ever compares blank-to-blank."""
    # Exact cluster center tile at z=10 and a populated sparse child at z=11, z=12, z=14.
    sample = codes[0]  # hotspot point (bx, by)
    sx, sy = unsplit(sample)
    # Also find the busiest zoom-11 tile (11/1686/776 has ~34k pts across 9 superblocks!).
    z11_counts = {}
    for c in codes[:135000]:
        wx, wy = unsplit(c)
        k = (wx >> 21, wy >> 21)
        z11_counts[k] = z11_counts.get(k, 0) + 1
    busiest_z11 = max(z11_counts, key=z11_counts.get)
    return [
        (0, 0, 0),
        (1, sx >> 31, sy >> 31),
        (5, sx >> 27, sy >> 27),
        (10, sx >> 22, sy >> 22),
        (11, busiest_z11[0], busiest_z11[1]),
        (11, sx >> 21, sy >> 21),
        (12, sx >> 20, sy >> 20),
        (14, sx >> 18, sy >> 18),
    ]


class Server:
    def __init__(self, *files, extra=()):
        self.log = tempfile.TemporaryFile()
        self.process = subprocess.Popen([os.environ["GPSTILES_BIN"], "serve", *extra, "--port", "0", *map(str, files)],
                                        stdout=subprocess.PIPE, stderr=self.log, text=True)
        try:
            ready, _, _ = select.select([self.process.stdout], [], [], 10)
            line = self.process.stdout.readline() if ready else ""
            assert line.startswith("gpstiles serve: http://127.0.0.1:"), f"no address line: {line!r}"
            self.port = int(line.rsplit(":", 1)[1].strip().rstrip("/"))
        except BaseException:
            self.__exit__()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.process.kill()
        self.process.wait()
        self.process.stdout.close()
        self.log.close()

    def get(self, path, method="GET"):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path)
            resp = conn.getresponse()
            return resp.status, dict(resp.getheaders()), resp.read()
        finally:
            conn.close()

    def raw(self, data, timeout=20):
        with socket.create_connection(("127.0.0.1", self.port), timeout=timeout) as sock:
            sock.settimeout(timeout)
            sock.sendall(data)
            chunks = []
            while True:
                got = sock.recv(65536)
                if not got:
                    break
                chunks.append(got)
            return b"".join(chunks)


def test_gpt2_build_formats_and_cli_parity():
    """catches: .gpt2 format/--format bugs, sort error vs Python sorted(), pyramid/sparse render error vs tile_rules.py, or .gpt2 accepted as .pts"""
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        pts = d / "beijing.pts"
        raw_codes = make_clustered_pts(pts)
        want_sorted = sorted(raw_codes)

        v1 = d / "beijing.gpt"
        v2 = d / "beijing.gpt2"
        v2_many = d / "beijing-many.gpt2"
        v2_explicit = d / "explicit.gpt"
        v1_explicit = d / "explicit.gpt2"

        r1 = gpstiles("build", "-o", v1, pts)
        r2 = gpstiles("build", "-o", v2, pts)
        r2m = gpstiles("build", "--mem", "1M", "--tmp", d, "-o", v2_many, pts)
        r2e = gpstiles("build", "--format", "v2", "-o", v2_explicit, pts)
        r1e = gpstiles("build", "--format", "v1", "-o", v1_explicit, pts)
        assert r1.returncode == 0 and r1.stdout == "points=150000 runs=1\n", r1
        assert r2.returncode == 0 and r2.stdout == "points=150000 runs=1\n", r2
        assert r2m.returncode == 0 and r2m.stdout == "points=150000 runs=2\n", r2m
        assert r2e.returncode == 0 and r1e.returncode == 0

        # Independent Python FOR-64 decode of EVERY code in .gpt2 == Python sorted(raw_codes)!
        b2 = v2.read_bytes()
        assert decode_gpt2_codes(b2) == want_sorted, "decoded .gpt2 codes differ from Python sorted()"

        # Deterministic byte-for-byte across 1-run, multi-run, and explicit --format v2.
        assert b2 == v2_many.read_bytes(), "multi-run .gpt2 differs from 1-run .gpt2"
        assert b2 == v2_explicit.read_bytes(), "--format v2 differs from .gpt2 suffix"
        assert v1.read_bytes() == v1_explicit.read_bytes(), "--format v1 differs from .gpt suffix"
        assert b2[:8] == b"GPSTILE2" and v1.read_bytes()[:8] == b"GPSTILE\x00"
        assert len(b2) < len(v1.read_bytes()) * 0.75, (len(b2), len(v1.read_bytes()))

        # Invalid --format refused with exit 2; feeding .gpt2 as input refused with exit 1.
        bad_fmt = gpstiles("build", "--format", "v3", "-o", d / "x.gpt2", pts)
        assert bad_fmt.returncode == 2 and "--format" in bad_fmt.stderr, bad_fmt
        as_pts = gpstiles("build", "-o", d / "out.gpt", v2)
        assert as_pts.returncode == 1 and "not a .pts" in as_pts.stderr, as_pts

        # Empty .pts builds valid 520-byte .gpt2.
        empty_pts, empty_gpt2 = d / "empty.pts", d / "empty.gpt2"
        empty_pts.write_bytes(b"")
        re = gpstiles("build", "-o", empty_gpt2, empty_pts)
        assert re.returncode == 0 and re.stdout == "points=0 runs=0\n", re
        ei = parse_kv(gpstiles("info", empty_gpt2).stdout)
        assert ei["points"] == "0" and ei["bytes"] == "520" and ei["format"] == "2"
        assert ei["superblocks"] == "0" and ei["pyramid_tiles"] == "0"

        # info parity on all 5 v1 keys + v2 metadata keys.
        i1 = parse_kv(gpstiles("info", v1).stdout)
        i2 = parse_kv(gpstiles("info", v2).stdout)
        for k in ("points", "bounds", "view", "max_pixel"):
            assert i1[k] == i2[k], (k, i1[k], i2[k])
        assert list(i1.keys()) == ["points", "bytes", "bounds", "view", "max_pixel"]
        assert i2["format"] == "2" and int(i2["superblocks"]) == 37 and int(i2["pyramid_tiles"]) >= 1
        max_pixels = [int(v) for v in i2["max_pixel"].split(",")]

        # count + render parity across POPULATED dense (pyramid hit) and POPULATED sparse (multi-SB miss) tiles,
        # verified against BOTH v1 AND independent tile_rules.py oracle!
        tiles = populated_tiles_for_cluster(raw_codes)
        sparse_tested = 0
        for z, x, y in tiles:
            c1 = gpstiles("count", v1, z, x, y)
            c2 = gpstiles("count", v2, z, x, y)
            assert c1.returncode == 0 and c2.returncode == 0 and c1.stdout == c2.stdout, (z, x, y, c1, c2)
            pts_in_tile = int(parse_kv(c2.stdout)["points"])
            assert pts_in_tile > 0, f"test tile {z}/{x}/{y} must be populated, got 0"
            if z >= 11:
                sparse_tested += 1
            p1, p2 = d / f"v1_{z}_{x}_{y}.png", d / f"v2_{z}_{x}_{y}.png"
            rr1 = gpstiles("render", v1, z, x, y, "-o", p1)
            rr2 = gpstiles("render", v2, z, x, y, "-o", p2)
            assert rr1.returncode == 0 and rr2.returncode == 0 and rr1.stdout == rr2.stdout, (z, x, y, rr1, rr2)
            assert p1.read_bytes() == p2.read_bytes(), f"PNG mismatch at {z}/{x}/{y}"

            # Independent Python pixel/color oracle on 1 dense pyramid hit (z=10) and 1 multi-SB sparse tile (z=11).
            if (z, x, y) in (tiles[3], tiles[4]):
                want_px = tile.pixel_counts(raw_codes, z, x, y, gpt.x_of, gpt.y_of)
                assert sum(want_px.values()) == pts_in_tile
                w, h, rows = tile.decode_png(p2.read_bytes())
                assert (w, h) == (256, 256)
                for py in range(256):
                    for px in range(256):
                        assert rows[py][px] == tile.color(want_px.get((px, py), 0), max_pixels[z])
        assert sparse_tested >= 4

        # 4-child sum check on v2.
        tz, tx, ty = tiles[3]
        parent = int(parse_kv(gpstiles("count", v2, tz, tx, ty).stdout)["points"])
        children = sum(int(parse_kv(gpstiles("count", v2, tz + 1, tx * 2 + dx, ty * 2 + dy).stdout)["points"])
                       for dx in (0, 1) for dy in (0, 1))
        assert parent == children and parent > 100000

        # bench succeeds on .gpt2.
        rb = gpstiles("bench", v2)
        assert rb.returncode == 0 and "zoom renders tiles" in rb.stdout and "\n24 " in rb.stdout, rb


def test_gpt2_mixed_http_parity_and_concurrency():
    """catches: v1 vs v2 HTTP divergence on /api/datasets, populated dense & sparse /tiles, /count vs box_rules, /export.csv, or concurrent pread() races"""
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        pts = d / "data.pts"
        raw_codes = make_clustered_pts(pts)
        raw_xy = [unsplit(c) for c in raw_codes]
        tiles = populated_tiles_for_cluster(raw_codes)
        v1 = d / "city-v1.gpt"
        v2 = d / "city-v2.gpt2"
        assert gpstiles("build", "-o", v1, pts).returncode == 0
        assert gpstiles("build", "-o", v2, pts).returncode == 0

        with Server(v1, v2) as srv:
            st, _, body = srv.get("/api/datasets")
            assert st == 200
            ds = {item["id"]: item for item in json.loads(body)["datasets"]}
            assert set(ds.keys()) == {"city-v1", "city-v2"}
            for field in ("points", "bounds", "view", "max_zoom", "max_pixel"):
                assert ds["city-v1"][field] == ds["city-v2"][field], field

            # Populated dense (z=0..10) AND populated multi-superblock sparse (z=11..14) tiles byte-identical.
            for z, x, y in tiles:
                s1, h1, b1 = srv.get(f"/tiles/city-v1/{z}/{x}/{y}.png")
                s2, h2, b2 = srv.get(f"/tiles/city-v2/{z}/{x}/{y}.png")
                assert s1 == 200 and s2 == 200 and b1 == b2 and h1["X-Points"] == h2["X-Points"], (z, x, y)
                assert int(h2["X-Points"]) > 0, f"expected populated tile at {z}/{x}/{y}"

            # Boxes verified against independent Python box_rules.slow_count + v1 export parity.
            boxes = [
                "116.1,39.7,116.6,40.1",
                "116.35,39.88,116.42,39.93",
                "-180,-85,180,85",
                "-10,-10,10,10",
            ]
            for bbox in boxes:
                parsed = box.parse_bbox(bbox)
                want_cnt = box.slow_count(raw_xy, parsed)
                s1, _, b1 = srv.get(f"/api/datasets/city-v1/count?bbox={bbox}")
                s2, _, b2 = srv.get(f"/api/datasets/city-v2/count?bbox={bbox}")
                assert s1 == 200 and s2 == 200
                assert json.loads(b1)["count"] == want_cnt and json.loads(b2)["count"] == want_cnt, bbox

                e1, eh1, eb1 = srv.get(f"/api/datasets/city-v1/export.csv?bbox={bbox}&limit=500")
                e2, eh2, eb2 = srv.get(f"/api/datasets/city-v2/export.csv?bbox={bbox}&limit=500")
                assert e1 == 200 and e2 == 200 and eb1 == eb2
                assert int(eh2["X-Total-Points"]) == want_cnt
                assert eh1["X-Total-Points"] == eh2["X-Total-Points"] and eh1["X-Rows"] == eh2["X-Rows"]

            # 48 concurrent requests exercising parallel pread() on shared immutable gpt2_file,
            # verifying every response body and key header matches the serial baseline byte-for-byte.
            bz, bx_t, by_t = tiles[4]
            urls = [
                "/tiles/city-v2/0/0/0.png",
                f"/tiles/city-v2/{tiles[3][0]}/{tiles[3][1]}/{tiles[3][2]}.png",
                f"/tiles/city-v2/{bz}/{bx_t}/{by_t}.png",
                "/api/datasets/city-v2/count?bbox=116.1,39.7,116.6,40.1",
                "/api/datasets/city-v2/export.csv?bbox=116.35,39.88,116.42,39.93&limit=200",
            ]
            serial = {u: srv.get(u) for u in urls}
            for u, (st, _, _) in serial.items():
                assert st == 200, (u, st)

            def fetch(u):
                return u, srv.get(u)

            with concurrent.futures.ThreadPoolExecutor(max_workers=16) as ex:
                results = list(ex.map(fetch, [urls[i % len(urls)] for i in range(48)]))
            for u, (st, hdrs, body) in results:
                want_st, want_hdrs, want_body = serial[u]
                assert st == want_st == 200 and body == want_body, (u, st)
                for hk in ("X-Points", "X-Total-Points", "X-Rows"):
                    if hk in want_hdrs:
                        assert hdrs.get(hk) == want_hdrs[hk], (u, hk, hdrs.get(hk), want_hdrs[hk])


def test_gpt2_serve_dataset_ids_and_duplicates():
    """catches: serve rejecting valid .gpt2 names or allowing duplicate dataset ids across .gpt and .gpt2"""
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        pts = d / "tiny.pts"
        pts.write_bytes(gpt.to_le_bytes([interleave(1000, 2000), interleave(3000, 4000)]))
        a_v1 = d / "same.gpt"
        a_v2 = d / "same.gpt2"
        assert gpstiles("build", "-o", a_v1, pts).returncode == 0
        assert gpstiles("build", "-o", a_v2, pts).returncode == 0

        dup = gpstiles("serve", "--port", "0", a_v1, a_v2)
        assert dup.returncode == 2 and "same dataset id" in dup.stderr, dup

        bad_name = d / "BadUpper.gpt2"
        bad_name.write_bytes(a_v2.read_bytes())
        r = gpstiles("serve", "--port", "0", bad_name)
        assert r.returncode == 2 and "file name" in r.stderr, r

        too_long = d / ("a" * 33 + ".gpt2")
        too_long.write_bytes(a_v2.read_bytes())
        r = gpstiles("serve", "--port", "0", too_long)
        assert r.returncode == 2 and "file name" in r.stderr, r


def test_gpt2_corrupt_and_truncated_refused_cleanly():
    """catches: corrupted .gpt2 blocks/pyramids/headers returning HTTP 200, CLI exit 0, fake 0\r\n\r\n CSV terminator, or crashing serve"""
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        pts = d / "beijing.pts"
        make_clustered_pts(pts)
        good_v1 = d / "healthy.gpt"
        good_v2 = d / "good.gpt2"
        assert gpstiles("build", "-o", good_v1, pts).returncode == 0
        assert gpstiles("build", "-o", good_v2, pts).returncode == 0
        raw = bytearray(good_v2.read_bytes())

        sb_off = struct.unpack_from("<Q", raw, 296)[0]
        dir_off = struct.unpack_from("<Q", raw, 312)[0]
        pidx_off = struct.unpack_from("<Q", raw, 320)[0]
        root_pyr_off = struct.unpack_from("<Q", raw, pidx_off + 8)[0]

        bad_cases = {
            "hdr.gpt2": bytearray(raw),
            "dir.gpt2": bytearray(raw),
            "pidx.gpt2": bytearray(raw),
            "trunc.gpt2": bytearray(raw[:-1]),
        }
        bad_cases["hdr.gpt2"][24] ^= 0x01
        bad_cases["dir.gpt2"][dir_off] ^= 0x01
        bad_cases["pidx.gpt2"][pidx_off] ^= 0x01
        for name, data in bad_cases.items():
            p = d / name
            p.write_bytes(data)
            for cmd in (("info", p), ("count", p, "0", "0", "0"), ("serve", "--port", "0", p)):
                r = gpstiles(*cmd)
                assert r.returncode == 1 and len(r.stderr.strip().splitlines()) == 1, (name, cmd, r)

        corrupt_sb = d / "corrupt-sb.gpt2"
        sb_data = bytearray(raw)
        sb_data[sb_off + 12] ^= 0x80
        corrupt_sb.write_bytes(sb_data)

        corrupt_pyr = d / "corrupt-pyr.gpt2"
        pyr_data = bytearray(raw)
        pyr_data[root_pyr_off] ^= 0x40
        corrupt_pyr.write_bytes(pyr_data)

        out_png = d / "must-not-exist.png"
        assert gpstiles("render", corrupt_pyr, "0", "0", "0", "-o", out_png).returncode == 1
        assert not out_png.exists()
        assert gpstiles("bench", corrupt_sb).returncode == 1

        first_key = struct.unpack_from("<Q", raw, dir_off)[0]
        wx, wy = unsplit(first_key)
        tx12, ty12 = wx >> 20, wy >> 20
        assert gpstiles("count", corrupt_sb, "12", str(tx12), str(ty12)).returncode == 1
        assert gpstiles("render", corrupt_sb, "12", str(tx12), str(ty12), "-o", out_png).returncode == 1
        assert not out_png.exists()

        with Server(good_v1, corrupt_sb, corrupt_pyr) as srv:
            st_p, _, _ = srv.get("/tiles/corrupt-pyr/0/0/0.png")
            assert st_p == 500, st_p

            st_sb, _, _ = srv.get(f"/tiles/corrupt-sb/12/{tx12}/{ty12}.png")
            assert st_sb == 500, st_sb

            lon = box.lon_of_x(wx)
            lat = box.lat_of_y(wy)
            west, east = max(-180.0, lon - 0.5), min(180.0, lon + 0.5)
            south, north = max(-85.0, lat - 0.5), min(85.0, lat + 0.5)
            st_cnt, _, _ = srv.get(f"/api/datasets/corrupt-sb/count?bbox={west:.6f},{south:.6f},{east:.6f},{north:.6f}")
            assert st_cnt == 500, st_cnt

            raw_resp = srv.raw(
                b"GET /api/datasets/corrupt-sb/export.csv?bbox=-180,-85.05112877980659,180,85.05112877980659&limit=100 HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n\r\n"
            )
            assert raw_resp.startswith(b"HTTP/1.1 200 OK\r\n"), raw_resp[:120]
            assert b"Transfer-Encoding: chunked\r\n" in raw_resp
            assert not raw_resp.endswith(b"0\r\n\r\n"), "corrupt mid-stream CSV emitted final 0 chunk!"

            st_ok, _, b_ok = srv.get("/tiles/healthy/0/0/0.png")
            assert st_ok == 200 and b_ok.startswith(b"\x89PNG\r\n\x1a\n")

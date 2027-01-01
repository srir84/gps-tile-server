"""Comprehensive Python wheel & bridge test suite for gpstiles (Step 34).
Covers: GPSCNT1 decoder vs all golden vectors, NumPy 1M + edge cases, PyArrow units/tz/nulls/
chunked/pre-1970 vs CSV byte-exact oracle, GeoParquet WKB Point + multi-file glob projection,
DuckDB 5M-row x 50-box + time + histogram exact oracle, mid-stream truncation atomic refusal,
and multi-dataset Server + Jupyter show() CSP & lifecycle cleanup."""
from __future__ import annotations

import json
import math
import pathlib
import random
import struct
import subprocess
import tempfile
import threading
import urllib.request
import zlib

import numpy as np
import pytest

import gpstiles as gt
from gpstiles._binary import GpstilesError, find_binary
from gpstiles._ingest import _stream_import_and_build

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
GOLDEN_DIR = REPO_ROOT / "tests" / "golden" / "format"


def _world_x(lon: float) -> int:
    if lon == 180.0:
        return 0
    return min(max(math.floor((lon + 180.0) / 360.0 * 4294967296.0), 0), 0xFFFFFFFF)


def _world_y(lat: float) -> int:
    pi = 3.14159265358979323846
    return min(max(math.floor((1.0 - math.asinh(math.tan(lat * (pi / 180.0))) / pi) / 2.0 * 4294967296.0), 0), 0xFFFFFFFF)


def _compact8(c: int) -> int:
    c &= 0x5555
    c = (c | (c >> 1)) & 0x3333
    c = (c | (c >> 2)) & 0x0F0F
    c = (c | (c >> 4)) & 0x00FF
    return c


def test_counts_decoder_matches_all_golden_vectors() -> None:
    """catches: gpstiles.decode_counts() diverging from docs/FORMAT.md §5 on C1-C10 or accepting N1-N21 / zip-bombs (step 34), or giving sums of values to the wrong pixels (step 50)"""
    manifest = json.loads((GOLDEN_DIR / "manifest.json").read_text(encoding="utf-8"))
    counts_cases = [c for c in manifest["cases"] if c["kind"] == "counts"]
    assert len(counts_cases) == 40 and sum("base" in c for c in counts_cases) == 7

    for case in counts_cases:
        raw = (GOLDEN_DIR / case["file"]).read_bytes()
        if case["expect"] == "ok":
            tile = gt.decode_counts(raw)
            assert tile.grid.shape == (256, 256) and tile.grid.dtype == np.uint64
            assert tile.z == case["z"] and tile.x == case["x"] and tile.y == case["y"]
            assert tile.t0 == case["t0"] and tile.t1 == case["t1"]
            assert tile.points == case["count"] and tile.max_cell == case["max_cell"]
            assert tile.codec == case["codec"]
            assert int(tile.grid.sum(dtype=object)) == case["count"]
            assert int(tile.grid.max()) == case["max_cell"]
            for mc_s, want_v in case.get("nz_sample", {}).items():
                mc = int(mc_s)
                px = _compact8(mc)
                py = _compact8(mc >> 1)
                assert int(tile.grid[py, px]) == want_v, (case["name"], mc, px, py)
            assert (tile.base, tile.decimals, tile.sums is None) == (case.get("base", 0), case.get("decimals", 0), "base" not in case), case["name"]
            for mc_s, want_v in case.get("sums_sample", {}).items():
                at = _compact8(int(mc_s) >> 1), _compact8(int(mc_s))
                average = (case["base"] + want_v / case["nz_sample"][mc_s]) / 10 ** case["decimals"]
                assert int(tile.sums[at]) == want_v and tile.mean()[at] == pytest.approx(average, rel=1e-12), (case["name"], mc_s)
            if tile.sums is not None:
                assert np.array_equal(np.isnan(tile.mean()), tile.grid == 0) and not tile.sums[tile.grid == 0].any(), case["name"]
        else:
            with pytest.raises(GpstilesError):
                gt.decode_counts(raw)

    # Zip-bomb guard: 1 MiB of zeros compressing tiny, declared raw_len=65 -> must raise before allocating 1 MiB.
    bomb_body = zlib.compress(b"\x00" * (1 << 20), 9)
    hdr = bytearray(80)
    hdr[0:8] = b"GPSCNT1\x00"
    struct.pack_into("<HBBBB", hdr, 8, 80, 1, 1, 0, 0)
    struct.pack_into("<IIqqQQIII", hdr, 16, 0, 0, 0, 0, 0, 0, 65, 0, len(bomb_body))
    struct.pack_into("<I", hdr, 76, zlib.crc32(bytes(hdr[:76])) & 0xFFFFFFFF)
    with pytest.raises(GpstilesError):
        gt.decode_counts(bytes(hdr) + bomb_body)


def test_numpy_1m_and_edge_cases_exact_stats_and_count(tmp_path: pathlib.Path) -> None:
    """catches: NumPy ingest mishandling (0,0), -0.0, single-axis zeros, NaN/Inf, lat=86, lon=±180,
    pre-1970 sub-second datetime64 floor, or nanosecond NaT turning into year 1677 (step 34)"""
    rng = np.random.default_rng(34)
    n_rand = 1_000_000
    rand_lon = rng.uniform(-179.9, 179.9, size=n_rand)
    rand_lat = rng.uniform(-84.0, 84.0, size=n_rand)
    # Exclude accidental exact (0,0) (virtually impossible for float64 uniform, guard anyway)
    rand_lon[(rand_lon == 0.0) & (rand_lat == 0.0)] = 0.1
    rand_ts = np.datetime64("2024-01-01T00:00:00", "ns") + rng.integers(0, 3600, size=n_rand).astype("timedelta64[s]")

    # Explicit edge rows:
    # 1. (0.0, 0.0) -> skipped_zero
    # 2. (-0.0, 0.0) -> skipped_zero
    # 3. (0.0, 40.7) -> KEPT (single-axis zero)
    # 4. (-74.0, 0.0) -> KEPT (single-axis zero)
    # 5. (NaN, 40.7) -> skipped_malformed
    # 6. (Inf, 40.7) -> skipped_malformed
    # 7. (-74.0, 86.0) -> skipped_out_of_range
    # 8. (180.0, 40.7) -> KEPT
    # 9. (-180.0, 40.7) -> KEPT
    # 10. (-74.0, 40.7, NaT ns) -> skipped_malformed (MUST NOT become year 1677!)
    # 11. (-73.9, 40.7, 1969-12-31T23:59:59.500Z) -> KEPT, floored to -1 (pre-1970!)
    edge_lon = np.array([0.0, -0.0, 0.0, -74.0, np.nan, np.inf, -74.0, 180.0, -180.0, -74.0, -73.9], dtype="<f8")
    edge_lat = np.array([0.0, 0.0, 40.7, 0.0, 40.7, 40.7, 86.0, 40.7, 40.7, 40.7, 40.7], dtype="<f8")
    edge_ts = np.array(
        [
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "2024-01-01T00:00:00",
            "NaT",
            "1969-12-31T23:59:59.500000000",
        ],
        dtype="datetime64[ns]",
    )

    lon = np.concatenate([rand_lon, edge_lon])
    lat = np.concatenate([rand_lat, edge_lat])
    ts = np.concatenate([rand_ts, edge_ts])

    out_f = tmp_path / "np1m.gpt2"
    with gt.from_numpy(lon, lat, ts, out=out_f, mem="128M") as ds:
        assert ds.stats is not None
        assert ds.stats.rows == n_rand + 11
        assert ds.stats.skipped_zero == 2
        assert ds.stats.skipped_out_of_range == 1
        assert ds.stats.skipped_malformed == 3  # NaN, Inf, NaT
        assert ds.stats.imported == n_rand + 5
        assert "checksums=verified" in ds.verify()

        with ds.serve() as srv:
            world = (-180.0, -85.05112877980659, 180.0, 85.05112877980659)
            assert srv.count(world) == n_rand + 5
            # Check pre-1970 row was floored to -1 (not truncated to 0!)
            assert srv.count(world, t0=-10, t1=-1) == 1
            tile0 = srv.counts_tile(0, 0, 0)
            assert tile0.points == n_rand + 5

    # overwrite=False must refuse existing output without touching it.
    with pytest.raises(FileExistsError):
        gt.from_numpy([1.0], [2.0], out=out_f, overwrite=False)


def test_pyarrow_units_tz_nulls_chunked_pre1970_vs_csv_parity(tmp_path: pathlib.Path) -> None:
    """catches: PyArrow timestamp unit conversion (s/ms/us/ns/tz/date32/pre-1970/nulls/chunked arrays)
    diverging from C CSV import (step 34)"""
    pa = pytest.importorskip("pyarrow")

    # Test every unit & tz type on the exact same logical rows (including pre-1970 sub-second & nulls).
    # Logical Unix seconds (floored): [1704067200, -1 (1969-12-31T23:59:59.500Z), None -> malformed, 0, 1704070800]
    lons = [pa.array([-74.006, 116.397, -73.9]), pa.array([None, 2.3522], type=pa.float64())]
    lats = [pa.array([40.7128, 39.908, 40.7]), pa.array([48.8, 48.8566], type=pa.float64())]

    # Reference CSV built directly through C `gpstiles import` (54-year span -> time_step=86400; plus 1s precision check below)
    csv_f = tmp_path / "ref.csv"
    csv_f.write_text(
        "-74.006,40.7128,1704067200\n"
        "116.397,39.908,-1\n"
        "2.3522,48.8566,1704070800\n",
        encoding="utf-8",
    )
    ref_pts = tmp_path / "ref.pts"
    ref_g2 = tmp_path / "ref.gpt2"
    bin_p = str(find_binary())
    subprocess.run([bin_p, "import", "--lon-col", "1", "--lat-col", "2", "--time-col", "3", "-o", str(ref_pts), str(csv_f)], check=True)
    subprocess.run([bin_p, "build", "--time-step", "86400", "-o", str(ref_g2), str(ref_pts)], check=True)
    ref_bytes = ref_g2.read_bytes()

    ts_variants = [
        # (name, chunked Arrow array)
        ("s_naive", [pa.array([1704067200, -1, None], type=pa.timestamp("s")), pa.array([0, 1704070800], type=pa.timestamp("s"))]),
        ("ms_utc", [pa.array([1704067200_500, -500, None], type=pa.timestamp("ms", tz="UTC")), pa.array([0, 1704070800_999], type=pa.timestamp("ms", tz="UTC"))]),
        ("us_ny", [pa.array([1704067200_000_123, -1, None], type=pa.timestamp("us", tz="America/New_York")), pa.array([0, 1704070800_000_000], type=pa.timestamp("us", tz="America/New_York"))]),
        ("ns_utc", [pa.array([1704067200_000_000_001, -1, None], type=pa.timestamp("ns", tz="UTC")), pa.array([0, 1704070800_999_999_999], type=pa.timestamp("ns", tz="UTC"))]),
        ("int64", [pa.array([1704067200, -1, None], type=pa.int64()), pa.array([0, 1704070800], type=pa.int64())]),
    ]

    for name, ts_chunks in ts_variants:
        tbl = pa.table(
            {
                "lon": pa.chunked_array(lons),
                "lat": pa.chunked_array(lats),
                "ts": pa.chunked_array(ts_chunks),
            }
        )
        out_f = tmp_path / f"arrow_{name}.gpt2"
        with gt.from_arrow(tbl, lon="lon", lat="lat", time="ts", out=out_f, time_step=86400) as ds:
            assert ds.stats is not None
            assert ds.stats.rows == 5 and ds.stats.imported == 3 and ds.stats.skipped_malformed == 2, (name, ds.stats)
            # Resulting .gpt2 must be BYTE-IDENTICAL to the CSV reference build!
            assert out_f.read_bytes() == ref_bytes, f"Arrow {name} .gpt2 differed from CSV oracle"

    # Exact 1-second resolution check for pre-1970 sub-second floor (-1 ns -> -1 s, NOT 0 s!)
    tbl_sub = pa.table(
        {
            "lon": pa.array([-74.0, 2.35]),
            "lat": pa.array([40.7, 48.85]),
            "ts": pa.array([-1, 0], type=pa.timestamp("ns", tz="UTC")),
        }
    )
    with gt.from_arrow(tbl_sub, lon="lon", lat="lat", time="ts", time_step=1) as ds_sub:
        with ds_sub.serve() as srv:
            assert srv.count((-180, -85, 180, 85), t0=-1, t1=-1) == 1
            assert srv.count((-180, -85, 180, 85), t0=0, t1=0) == 1

    # Also verify date32 (days -> * 86400)
    tbl_d32 = pa.table(
        {
            "lon": pa.array([-74.0, 2.35]),
            "lat": pa.array([40.7, 48.85]),
            "d": pa.array([-1, 19723], type=pa.date32()),  # 1969-12-31 (-86400) & 2024-01-01 (1704067200)
        }
    )
    with gt.from_arrow(tbl_d32, lon="lon", lat="lat", time="d", time_step=86400) as ds_d:
        with ds_d.serve() as srv:
            info = srv.dataset()
            assert info["time"]["min"] == -86400 and info["time"]["max"] == 1704067200


def test_geoparquet_wkb_and_parquet_glob_projection(tmp_path: pathlib.Path) -> None:
    """catches: from_parquet() globbing, column projection, or GeoParquet WKB Point decoding (LE/BE/EWKB/Z/null/non-Point) failing (step 34)"""
    pa = pytest.importorskip("pyarrow")
    pq = pytest.importorskip("pyarrow.parquet")

    def wkb_pt_le(x: float, y: float) -> bytes:
        return struct.pack("<BIdd", 1, 1, x, y)

    def wkb_pt_be(x: float, y: float) -> bytes:
        return struct.pack(">BIdd", 0, 1, x, y)

    def ewkb_pt_srid(x: float, y: float) -> bytes:
        return struct.pack("<BIIAdd".replace("A", ""), 1, 0x20000001, 4326, x, y)

    def wkb_pt_z(x: float, y: float, z: float) -> bytes:
        return struct.pack("<BIddd", 1, 1001, x, y, z)

    def wkb_linestring() -> bytes:
        return struct.pack("<BII", 1, 2, 0)  # non-Point -> malformed

    pdir = tmp_path / "gpq"
    pdir.mkdir()
    t1 = pa.table(
        {
            "extra_unused": ["a", "b", "c"],
            "geometry": pa.array([wkb_pt_le(-74.0, 40.7), wkb_pt_be(116.4, 39.9), None], type=pa.binary()),
            "ts": pa.array([1704067200, 1704067260, 1704067320], type=pa.int64()),
        }
    )
    t2 = pa.table(
        {
            "extra_unused": ["d", "e", "f"],
            "geometry": pa.array([ewkb_pt_srid(2.35, 48.85), wkb_pt_z(-0.12, 51.5, 15.0), wkb_linestring()], type=pa.binary()),
            "ts": pa.array([1704067380, 1704067440, 1704067500], type=pa.int64()),
        }
    )
    pq.write_table(t1, pdir / "part-0.parquet")
    pq.write_table(t2, pdir / "part-1.parquet")

    # Auto-detects `geometry` column when lon/lat absent!
    with gt.from_parquet(str(pdir / "*.parquet"), time="ts") as ds:
        assert ds.stats is not None
        assert ds.stats.rows == 6 and ds.stats.imported == 4 and ds.stats.skipped_malformed == 2
        with ds.serve() as srv:
            assert srv.count((-180, -85, 180, 85)) == 4
            assert srv.counts_tile(0, 0, 0).points == 4

    # strict=True must refuse malformed WKB atomically without creating output!
    strict_out = tmp_path / "strict.gpt2"
    with pytest.raises(GpstilesError):
        gt.from_parquet(str(pdir / "*.parquet"), time="ts", out=strict_out, strict=True)
    assert not strict_out.exists()


def test_duckdb_5m_rows_50_boxes_time_and_histogram_oracle(tmp_path: pathlib.Path) -> None:
    """catches: DuckDB Arrow batch streaming losing rows, mis-projecting coordinates, or disagreeing with
    DuckDB SQL count(*) across 5,000,000 rows x 50 (bbox, time) queries and histograms (step 34)"""
    duckdb = pytest.importorskip("duckdb")
    pytest.importorskip("pyarrow")

    con = duckdb.connect()
    try:
        # Generate 5,000,000 deterministic spatiotemporal rows spanning 10 hours (36,000s <= 65,535 -> exact time_step=1!)
        epoch = 1704067200
        con.execute(
            f"""
            CREATE TABLE pings AS
            SELECT
                -74.20 + (((i * 1103515245 + 12345) & 65535) / 65535.0) * 0.50 AS lon,
                40.55  + (((i * 214013 + 2531011) & 65535) / 65535.0) * 0.35 AS lat,
                {epoch} + CAST((i * 131) % 36000 AS BIGINT) AS ts
            FROM range(5000000) t(i)
            """
        )
        out_f = tmp_path / "duck5m.gpt2"
        with gt.from_duckdb("SELECT lon, lat, ts FROM pings", con=con, lon="lon", lat="lat", time="ts",
                            out=out_f, mem="256M", time_step=1) as ds:
            assert ds.stats is not None
            assert ds.stats.rows == 5_000_000 and ds.stats.imported == 5_000_000
            assert "checksums=verified" in ds.verify()

            # Precompute exact Web Mercator integer coordinates inside DuckDB using the exact C formula
            # (so boundary rounding agrees 100% with docs/FORMAT.md §1!).
            con.execute(
                """
                CREATE TABLE pings_xy AS
                SELECT
                    CAST(LEAST(GREATEST(floor((lon + 180.0) / 360.0 * 4294967296.0), 0), 4294967295) AS BIGINT) AS wx,
                    CAST(LEAST(GREATEST(floor((1.0 - asinh(tan(lat * (3.14159265358979323846 / 180.0))) / 3.14159265358979323846) / 2.0 * 4294967296.0), 0), 4294967295) AS BIGINT) AS wy,
                    ts
                FROM pings
                """
            )

            rng = random.Random(3405)
            with ds.serve() as srv:
                # Full-world tile check
                assert srv.counts_tile(0, 0, 0).points == 5_000_000

                # 50 random (bbox, t0, t1) queries cross-checked against DuckDB SQL oracle + histogram sum parity!
                for idx in range(50):
                    w = round(rng.uniform(-74.22, -73.80), 4)
                    e = round(w + rng.uniform(0.02, 0.25), 4)
                    s = round(rng.uniform(40.53, 40.80), 4)
                    n = round(s + rng.uniform(0.02, 0.18), 4)
                    t0 = epoch + rng.randint(0, 30000)
                    t1 = t0 + rng.randint(60, 5999)

                    x0, x1 = _world_x(w), _world_x(e)
                    y0, y1 = _world_y(n), _world_y(s)  # north has smaller Web Mercator y
                    want_time = con.execute(
                        "SELECT count(*) FROM pings_xy WHERE wx BETWEEN ? AND ? AND wy BETWEEN ? AND ? AND ts BETWEEN ? AND ?",
                        [x0, x1, y0, y1, t0, t1],
                    ).fetchone()[0]
                    got_time = srv.count((w, s, e, n), t0=t0, t1=t1)
                    assert got_time == want_time, (idx, (w, s, e, n), (t0, t1), got_time, want_time)

                    if idx < 10:
                        want_all = con.execute(
                            "SELECT count(*) FROM pings_xy WHERE wx BETWEEN ? AND ? AND wy BETWEEN ? AND ?",
                            [x0, x1, y0, y1],
                        ).fetchone()[0]
                        got_all = srv.count((w, s, e, n))
                        hist = srv.histogram((w, s, e, n), bins=64)
                        assert got_all == want_all == hist["total"] == sum(hist["counts"])
    finally:
        con.close()


def test_mid_stream_truncation_raises_and_leaves_no_output(tmp_path: pathlib.Path) -> None:
    """catches: mid-stream pipe truncation or killed feeder silently producing a partial .gpt2 (step 34)"""
    out_f = tmp_path / "trunc.gpt2"

    def two_batches():
        lon = np.full(1000, -74.0, dtype="<f8")
        lat = np.full(1000, 40.7, dtype="<f8")
        yield lon, lat, None
        yield lon, lat, None

    def kill_after_first(rows_sent: int, proc: subprocess.Popen[bytes]) -> None:
        if rows_sent == 1000:
            proc.kill()

    with pytest.raises(GpstilesError):
        _stream_import_and_build(two_batches(), has_time=False, out=out_f, _after_batch=kill_after_first)
    assert not out_f.exists(), "partial output file was left behind after killed import"

    # Also test feeder raising an exception mid-stream -> must clean up & leave no output.
    def failing_batches():
        yield np.array([-74.0], dtype="<f8"), np.array([40.7], dtype="<f8"), None
        raise RuntimeError("boom mid-stream")

    with pytest.raises(RuntimeError, match="boom mid-stream"):
        _stream_import_and_build(failing_batches(), has_time=False, out=out_f)
    assert not out_f.exists()


def test_server_multi_dataset_tilejson_counts_export_and_jupyter_show(tmp_path: pathlib.Path) -> None:
    """catches: gt.serve(ds1, ds2) failing to serve multiple datasets, bad TileJSON/counts/export helpers,
    or ds.show() omitting --allow-frame-origin CSP header or leaking server processes (step 34)"""
    epoch = 1704067200
    f_a = tmp_path / "cargo.gpt2"
    f_b = tmp_path / "tanker.gpt2"
    ds_a = gt.from_numpy([-74.0, -73.99], [40.71, 40.72], [epoch, epoch + 60], out=f_a)
    ds_b = gt.from_numpy([2.35, 2.36, 2.37], [48.85, 48.86, 48.87], [epoch, epoch + 60, epoch + 120], out=f_b)

    with gt.serve(ds_a, ds_b, cors="*") as srv:
        ds_ids = [d["id"] for d in srv.datasets()]
        assert ds_ids == ["cargo", "tanker"]
        with pytest.raises(ValueError, match="dataset_id is required"):
            srv.count((-180, -85, 180, 85))

        tj_a = srv.tilejson("cargo")
        assert tj_a["tilejson"] == "3.0.0" and tj_a["name"] == "cargo"
        assert srv.count((-180, -85, 180, 85), dataset_id="cargo") == 2
        assert srv.count((-180, -85, 180, 85), dataset_id="tanker") == 3
        assert srv.counts_tile(0, 0, 0, dataset_id="tanker").points == 3

        csv_txt = srv.export_csv((-180, -85, 180, 85), include_time=True, dataset_id="cargo")
        lines = csv_txt.strip().splitlines()
        assert lines[0] == "lon,lat,time_utc" and len(lines) == 3

    assert not srv.is_running()

    # Jupyter ds.show() embeds via opt-in --allow-frame-origin CSP and closes cleanly!
    with gt.open(f_a) as opened:
        frame = opened.show(height=500, allow_frame_origin="http://127.0.0.1:8888")
        html = frame._repr_html_()
        assert "<iframe" in html and "500" in html
        assert opened._show_server is not None and opened._show_server.is_running()
        url = opened._show_server.url
        with urllib.request.urlopen(f"{url}/", timeout=5) as resp:
            csp = resp.headers.get("Content-Security-Policy", "")
            assert "frame-ancestors 'self' http://127.0.0.1:8888" in csp, csp
        show_srv = opened._show_server
    assert not show_srv.is_running()


def test_r1_audit_regressions_columns_wkb_numpy_empty_temp_ids_xss_and_symlinks(tmp_path: pathlib.Path) -> None:
    """catches: missing/duplicate Arrow columns reading column(-1), malformed/projected GeoParquet WKB,
    big-endian/stepped-NaT/coarse-overflow/masked-int NumPy inputs, empty 0-row inputs, duplicate temp
    dataset IDs, dangling-symlink overwrite bypass, and unescaped _HtmlFrame XSS (step 34 R1)"""
    pa = pytest.importorskip("pyarrow")
    pq = pytest.importorskip("pyarrow.parquet")
    from gpstiles._server import _HtmlFrame

    # 1. Missing or ambiguous Arrow columns MUST raise KeyError/ValueError — even on 0-row tables!
    t_ok = pa.table({"lon": [1.0, 2.0], "lat": [3.0, 4.0], "ts": [100, 200]})
    with pytest.raises(KeyError):
        gt.from_arrow(t_ok, lon="missing", lat="lat")
    with pytest.raises(KeyError):
        gt.from_arrow(t_ok, lon="lon", lat="lat", time="missing_ts")
    t_empty = pa.table({"lon": pa.array([], type=pa.float64()), "lat": pa.array([], type=pa.float64())})
    with pytest.raises(KeyError):
        gt.from_arrow(t_empty, lon="nope", lat="lat")
    t_dup = pa.Table.from_arrays([pa.array([1.0]), pa.array([2.0]), pa.array([3.0])], names=["lon", "lon", "lat"])
    with pytest.raises(ValueError, match="ambiguous"):
        gt.from_arrow(t_dup, lon="lon", lat="lat")

    # 2. Empty NumPy & all-null Arrow time columns work cleanly
    with gt.from_numpy([], [], []) as ds_e:
        assert ds_e.stats is not None and ds_e.stats.rows == 0 and ds_e.stats.imported == 0
    t_allnull = pa.table({"lon": pa.array([None, None]), "lat": pa.array([None, None]), "ts": pa.array([None, None])})
    with gt.from_arrow(t_allnull, lon="lon", lat="lat", time="ts") as ds_n:
        assert ds_n.stats is not None and ds_n.stats.rows == 2 and ds_n.stats.skipped_malformed == 2

    # 3. Masked int coordinates, big-endian >M8[ns], stepped NaT datetime64[2s], coarse datetime64[2D] overflow
    m_lon = np.ma.array([-74, 0], mask=[False, True])
    m_lat = np.ma.array([40, 0], mask=[False, True])
    with gt.from_numpy(m_lon, m_lat) as ds_m:
        assert ds_m.stats is not None and ds_m.stats.imported == 1 and ds_m.stats.skipped_malformed == 1

    be_ts = np.array(["2024-01-01T00:00:00"], dtype=">M8[ns]")
    with gt.from_numpy([-74.0], [40.7], be_ts, time_step=1) as ds_be:
        with ds_be.serve() as srv:
            assert srv.dataset()["time"]["min"] == 1704067200

    step_ts = np.array(["NaT", "2024-01-01T00:00:00"], dtype="datetime64[2s]")
    with gt.from_numpy([-74.0, -73.9], [40.7, 40.7], step_ts) as ds_st:
        assert ds_st.stats is not None and ds_st.stats.imported == 1 and ds_st.stats.skipped_malformed == 1

    ovf_ts = np.array([10**15], dtype="datetime64[2D]")
    with gt.from_numpy([-74.0], [40.7], ovf_ts) as ds_ov:
        assert ds_ov.stats is not None and ds_ov.stats.imported == 0 and ds_ov.stats.skipped_malformed == 1

    # 4. Strict WKB/EWKB rejection (truncated PointZ, unsupported type 4001, trailing bytes, non-4326 SRID)
    #    + GeoParquet primary_column discovery + projected CRS EPSG:3857 rejection!
    bad_wkb = [
        struct.pack("<BIdd", 1, 1001, -74.0, 40.7),            # truncated ISO PointZ (21 B instead of 29 B)
        struct.pack("<BIdd", 1, 0x80000001, -74.0, 40.7),      # truncated EWKB PointZ
        struct.pack("<BIdd", 1, 4001, -74.0, 40.7),            # unsupported type 4001
        struct.pack("<BIddI", 1, 1, -74.0, 40.7, 0xDEADBEEF),  # trailing 4 garbage bytes
        struct.pack("<BIIdd", 1, 0x20000001, 3857, 10.0, 20.0),# non-4326 SRID (3857)
    ]
    tbl_badwkb = pa.table({"geometry": pa.array(bad_wkb, type=pa.binary())})
    with gt.from_arrow(tbl_badwkb, geometry="geometry") as ds_bw:
        assert ds_bw.stats is not None and ds_bw.stats.imported == 0 and ds_bw.stats.skipped_malformed == 5
    with pytest.raises(GpstilesError):
        gt.from_arrow(tbl_badwkb, geometry="geometry", strict=True)

    # GeoParquet custom primary_column + WGS84 succeeds, while EPSG:3857 CRS is rejected cleanly!
    gpq_ok = tmp_path / "primary_wgs84.parquet"
    schema_ok = pa.schema(
        [("geom_pt", pa.binary())],
        metadata={b"geo": json.dumps({"primary_column": "geom_pt", "columns": {"geom_pt": {"encoding": "WKB"}}}).encode()},
    )
    pq.write_table(pa.Table.from_arrays([pa.array([struct.pack("<BIdd", 1, 1, -74.0, 40.7)])], schema=schema_ok), gpq_ok)
    with gt.from_parquet(gpq_ok) as ds_gpq:
        assert ds_gpq.stats is not None and ds_gpq.stats.imported == 1

    gpq_3857 = tmp_path / "proj_3857.parquet"
    schema_3857 = pa.schema(
        [("geometry", pa.binary())],
        metadata={
            b"geo": json.dumps({
                "primary_column": "geometry",
                "columns": {"geometry": {"encoding": "WKB", "crs": {"id": {"authority": "EPSG", "code": 3857}}}},
            }).encode()
        },
    )
    pq.write_table(pa.Table.from_arrays([pa.array([struct.pack("<BIdd", 1, 1, 10.0, 20.0)])], schema=schema_3857), gpq_3857)
    with pytest.raises(ValueError, match="EPSG:3857"):
        gt.from_parquet(gpq_3857)

    # Explicit wrong lon/lat on a Parquet file with a geometry column MUST raise KeyError (not silently read geometry!)
    with pytest.raises(KeyError):
        gt.from_parquet(gpq_ok, lon="wrong_lon", lat="wrong_lat")

    # 5. Two default temporary datasets get unique IDs and can be served together!
    with gt.from_numpy([-74.0], [40.7]) as t1, gt.from_numpy([2.35], [48.85]) as t2:
        assert t1.id != t2.id
        with gt.serve(t1, t2) as srv:
            assert len(srv.datasets()) == 2
            assert srv.count((-180, -85, 180, 85), dataset_id=t1.id) == 1
            assert srv.count((-180, -85, 180, 85), dataset_id=t2.id) == 1

    # 6. overwrite=False refuses dangling symlinks!
    link_p = tmp_path / "dangling.gpt2"
    link_p.symlink_to(tmp_path / "does_not_exist.gpt2")
    with pytest.raises(FileExistsError):
        gt.from_numpy([-74.0], [40.7], out=link_p, overwrite=False)

    # 7. _HtmlFrame escapes HTML attributes (src, width, height) and rejects javascript: URLs!
    with pytest.raises(ValueError):
        _HtmlFrame("javascript:alert(1)", "100%", 600, None)  # type: ignore[arg-type]
    frame = _HtmlFrame(
        'http://127.0.0.1:8080/?q=" onerror="alert(1)',
        '100%" onload="alert(1)',
        '600" onclick="x()',
        None,  # type: ignore[arg-type]
    )
    rendered = frame._repr_html_()
    assert 'onerror="' not in rendered and 'onload="' not in rendered and 'onclick="' not in rendered
    assert "&quot;" in rendered and 'referrerpolicy="no-referrer"' in rendered


def test_r2_audit_regressions_atomic_overwrite_mixed_crs_coarse_time_and_show_retention(
    tmp_path: pathlib.Path,
) -> None:
    """catches: overwrite=False TOCTOU race clobbering existing dataset, mixed-CRS Parquet glob slipping
    past dataset.schema, GeoParquet explicit crs:null & EPSG:43260/PROJCRS bypass, extreme datetime64[Y]/[M]/[m]
    int64 wraparound, timedelta64 interpreted as epoch seconds, empty table in iterable bypassing missing-column
    check, and temporary gt.from_numpy(...).show() server dying immediately on GC (step 34 R2)"""
    pa = pytest.importorskip("pyarrow")
    pq = pytest.importorskip("pyarrow.parquet")
    import gc
    import urllib.request

    # 1. Atomic overwrite=False via os.link(): two concurrent threads racing for same output -> exactly 1 wins!
    race_out = tmp_path / "race.gpt2"
    outcomes: list[str] = []

    def _worker(lon_v: float) -> None:
        try:
            ds = gt.from_numpy([lon_v] * 2000, [40.7] * 2000, out=race_out, overwrite=False)
            ds.close()
            outcomes.append("ok")
        except FileExistsError:
            outcomes.append("exists")

    t1 = threading.Thread(target=_worker, args=(-74.0,))
    t2 = threading.Thread(target=_worker, args=(-73.9,))
    t1.start()
    t2.start()
    t1.join(timeout=20)
    t2.join(timeout=20)
    assert sorted(outcomes) == ["exists", "ok"], outcomes
    with gt.open(race_out) as ds_r:
        assert "checksums=verified" in ds_r.verify()

    # 2. Mixed-CRS Parquet glob (file1=EPSG:4326, file2=EPSG:3857) + explicit crs:null + EPSG:43260/PROJCRS WKT!
    mix_dir = tmp_path / "mix"
    mix_dir.mkdir()
    wkb_pt = pa.array([struct.pack("<BIdd", 1, 1, -74.0, 40.7)], type=pa.binary())
    s_4326 = pa.schema(
        [("geometry", pa.binary())],
        metadata={b"geo": json.dumps({"primary_column": "geometry", "columns": {"geometry": {"encoding": "WKB"}}}).encode()},
    )
    s_3857 = pa.schema(
        [("geometry", pa.binary())],
        metadata={
            b"geo": json.dumps({
                "primary_column": "geometry",
                "columns": {"geometry": {"encoding": "WKB", "crs": {"id": {"authority": "EPSG", "code": 3857}}}},
            }).encode()
        },
    )
    pq.write_table(pa.Table.from_arrays([wkb_pt], schema=s_4326), mix_dir / "a_4326.parquet")
    pq.write_table(pa.Table.from_arrays([wkb_pt], schema=s_3857), mix_dir / "b_3857.parquet")
    with pytest.raises(ValueError, match="EPSG:3857"):
        gt.from_parquet(str(mix_dir / "*.parquet"))

    for bad_name, bad_crs in (
        ("null_crs", None),
        ("epsg_43260", "EPSG:43260"),
        ("proj_wkt", 'PROJCRS["Web Mercator",BASEGEOGCRS["WGS 84",AUTHORITY["EPSG","4326"]]]'),
    ):
        p_bad = tmp_path / f"{bad_name}.parquet"
        s_bad = pa.schema(
            [("geometry", pa.binary())],
            metadata={
                b"geo": json.dumps({
                    "primary_column": "geometry",
                    "columns": {"geometry": {"encoding": "WKB", "crs": bad_crs}},
                }).encode()
            },
        )
        pq.write_table(pa.Table.from_arrays([wkb_pt], schema=s_bad), p_bad)
        with pytest.raises(ValueError):
            gt.from_parquet(p_bad)

    # 3. Extreme datetime64[Y]/[M]/[m] never wrap into valid timestamps; timedelta64 rejected!
    wrap_y = np.array([584554049254], dtype="int64").view("datetime64[Y]")
    with gt.from_numpy([-74.0], [40.7], wrap_y) as ds_wy:
        assert ds_wy.stats is not None and ds_wy.stats.imported == 0 and ds_wy.stats.skipped_malformed == 1

    wrap_m = np.array([-153722867280912931], dtype="int64").view("datetime64[m]")
    with gt.from_numpy([-74.0], [40.7], wrap_m) as ds_wm:
        assert ds_wm.stats is not None and ds_wm.stats.imported == 0 and ds_wm.stats.skipped_malformed == 1

    with pytest.raises(TypeError, match="timedelta64"):
        gt.from_numpy([-74.0], [40.7], np.array([1000], dtype="timedelta64[ms]"))

    # 4. Empty Arrow table wrapped in an iterable still validates missing columns!
    t_empty = pa.table({"lon": pa.array([], type=pa.float64()), "lat": pa.array([], type=pa.float64())})
    with pytest.raises(KeyError):
        gt.from_arrow([t_empty], lon="missing_lon", lat="lat")

    # 5. One-liner `gt.from_numpy(...).show()` stays alive after temporary Dataset drops out of scope!
    from gpstiles._server import _SHOW_RETENTION

    frame_tmp = gt.from_numpy([-74.0], [40.7]).show(allow_frame_origin="http://127.0.0.1:8888")
    gc.collect()
    src_url = getattr(frame_tmp, "src", None)
    assert isinstance(src_url, str) and src_url.startswith("http://127.0.0.1:")
    with urllib.request.urlopen(src_url, timeout=5) as resp:
        assert resp.status == 200
    # Clean up retained preview server cleanly
    for ds_ref, srv_ref in list(_SHOW_RETENTION):
        if srv_ref.url + "/" == src_url:
            ds_ref.close()
    assert not any(srv_ref.url + "/" == src_url for _, srv_ref in _SHOW_RETENTION)



def test_server_poly_count_histogram_and_export(tmp_path: pathlib.Path) -> None:
    """catches: rounding a small west edge to zero, failing to open a closed ring or counting the notch."""
    west = 1e-7
    ring = np.array([(west, 1), (4, 1), (4, 2), (2, 2), (2, 4), (west, 4), (west, 1)])
    points = [(0, 2), (west, 2), (1, 1), (2, 3), (3, 2), (3, 3), (4, 1), (5, 5)]
    times = list(range(len(points)))
    inside = [i for i, (x, y) in enumerate(points) if west <= x <= 4 and 1 <= y <= 4 and (x <= 2 or y <= 2)]
    lon, lat = zip(*points)
    with gt.from_numpy(lon, lat, times, time_step=1, out=tmp_path / "shape.gpt2") as ds, ds.serve() as srv:
        bbox = (west, 1, 4, 4)
        assert srv.count(bbox) == sum(west <= x <= 4 and 1 <= y <= 4 for x, y in points)
        assert srv.count((1e-300, 1, 4, 4)) == sum(0 <= x <= 4 and 1 <= y <= 4 for x, y in points)
        for tiny in (1e-300, 6.123233995736766e-17, -6.123233995736766e-17):  # cos(90 degrees), as in any circle
            assert srv.count(poly=[(tiny, 1), (4, 1), (4, 4), (tiny, 4)]) == sum(0 <= x <= 4 and 1 <= y <= 4 for x, y in points)
        for poly in (ring, ring.ravel(), ring[:-1].tolist()):
            assert srv.count(poly=poly) == len(inside)
            assert srv.count(poly=poly, t0=2, t1=5) == sum(2 <= t <= 5 for t in inside)
            assert srv.histogram(poly=poly, bins=64)["counts"] == [int(t in inside) for t in range(64)]
            rows = srv.export_csv(poly=poly, t0=2, t1=5, include_time=True).splitlines()
            assert rows[0] == "lon,lat,time_utc"
            assert sorted(row.split(",")[-1] for row in rows[1:]) == [
                f"1970-01-01T00:00:{t:02d}Z" for t in inside if 2 <= t <= 5
            ]
        for query in (srv.count, srv.histogram, srv.export_csv):
            with pytest.raises(ValueError, match="exactly one"):
                query()
            with pytest.raises(ValueError, match="exactly one"):
                query(bbox, poly=ring)


def test_server_snapshot_changed() -> None:
    """catches: losing coordinate precision, omitting or misquoting snapshot, or treating 409 as a generic error."""
    from http.server import BaseHTTPRequestHandler, HTTPServer
    from urllib.parse import parse_qs, urlsplit

    requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            requests.append(urlsplit(self.path))
            self.send_response(409)
            self.end_headers()
            self.wfile.write(b"dataset version changed")

        def log_message(self, *args):
            pass

    tiny = -1.23456789012345e-7
    snapshot = "old+v&1"
    circle = tuple(v for k in range(64) for v in (-179.1 + 0.9 * math.cos(k / 32 * math.pi + 0.1), -84.2 + 0.8 * math.sin(k / 32 * math.pi + 0.1)))
    assert sum(len(repr(v)) >= 18 for v in circle) > 100  # as many digits as a number can have
    with HTTPServer(("127.0.0.1", 0), Handler) as httpd:
        thread = threading.Thread(target=httpd.serve_forever)
        thread.start()
        try:
            client = gt.Server.__new__(gt.Server)
            client._connect_host, client.port = httpd.server_address
            client._dataset_ids = ["demo"]
            for method, endpoint in ((client.count, "count"), (client.histogram, "histogram"),
                                     (client.export_csv, "export.csv")):
                for key, coords in (("bbox", (tiny, -1, 1, 2)), ("poly", (tiny, -1, 1, 0, 0, 2)), ("poly", circle)):
                    with pytest.raises(gt.SnapshotChanged, match="HTTP 409") as error:
                        method(**{key: coords}, snapshot=snapshot)
                    assert isinstance(error.value, gt.GpstilesError)
                    request = requests[-1]
                    assert request.path == f"/api/datasets/demo/{endpoint}"
                    params = parse_qs(request.query)
                    assert params["snapshot"] == [snapshot]
                    tokens = params[key][0].split(",")
                    assert all("e" not in token.lower() for token in tokens)
                    assert tuple(map(float, tokens)) == coords and len(params[key][0]) <= 3199  # bit for bit, and accepted
            # Only a number next to 0 has more digits than the server reads. What it loses is far below one world unit.
            for value in (-5.551115123125783e-17, 1.2345678901234567e-06):
                with pytest.raises(gt.SnapshotChanged):
                    client.count(poly=(value, 1, 4, 1, 4, 4))
                token = parse_qs(requests[-1].query)["poly"][0].split(",")[0]
                assert len(token) <= 24 and abs(float(token) - value) < 1e-20, token
            # Three corners at least, not counting the one that closes the ring.
            with pytest.raises(ValueError, match="at least three"):
                client.count(poly=[(0, 0), (1, 0), (0, 0)])
        finally:
            httpd.shutdown()
            thread.join()


def test_basemap_reaches_the_page(tmp_path: pathlib.Path) -> None:
    """catches: a basemap that is accepted and ignored, one of the three ways to start a server forgetting it, a notebook
    map that keeps the old one (step 42)"""
    path = tmp_path / "pts.gpt2"
    gt.from_numpy([10.0], [50.0], out=path)
    url = "https://tiles.example.org/{z}/{x}/{y}.png"

    def told(srv: gt.Server) -> tuple[object, str]:
        with urllib.request.urlopen(f"{srv.url}/", timeout=5) as resp:
            csp = resp.headers["Content-Security-Policy"]
        return srv._get_json("/api/datasets").get("basemap", "absent"), csp

    with gt.serve(path) as srv:
        answer, csp = told(srv)
        assert answer == "absent" and "tile.openstreetmap.org" in csp, (answer, csp)
    with gt.serve(path, basemap="none") as srv:
        answer, csp = told(srv)
        assert answer is None and "http" not in csp, (answer, csp)
    with gt.open(path) as ds:
        with ds.serve(basemap=url, basemap_credit="© Example & Söhne") as srv:
            answer, csp = told(srv)
            assert answer == {"url": url, "credit": "© Example & Söhne"} and "https://tiles.example.org" in csp, (answer, csp)
        ds.show()
        first = ds._show_server
        ds.show()
        assert ds._show_server is first is not None
        ds.show(basemap="none")
        assert ds._show_server is not first and not first.is_running() and told(ds._show_server)[0] is None
    with pytest.raises(gt.GpstilesError, match="--basemap"):
        gt.serve(path, basemap="https://{s}.example.org/{z}/{x}/{y}.png")

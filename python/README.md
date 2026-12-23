# gpstiles Python bindings

`gpstiles` turns millions to billions of GPS points into an interactive web map and fast spatiotemporal analytics, powered by one `< 512 KiB` C11 binary (`zlib`-only) bundled directly inside the wheel.

```python
import gpstiles as gt

# Bounded-memory Arrow batch streaming (~24 MB per 1M-row numeric batch; WKB decodes per-batch Python bytes) from GeoParquet / Parquet / DuckDB / NumPy
ds = gt.from_parquet("trips/*.parquet", lon="lon", lat="lat", time="ts", out="trips.gpt2")
ds.verify()

with ds.serve() as srv:
    print("Total in Manhattan:", srv.count((-74.02, 40.70, -73.93, 40.80)))
    triangle = [(-74.02, 40.70), (-73.97, 40.71), (-73.93, 40.80)]  # or a NumPy array: 3 to 64 corners, closed or not
    print("In a triangle:", srv.count(poly=triangle))
    now = srv.dataset()["v"]  # pins the version: gpstiles.SnapshotChanged if a .gpsm gets other data in between
    print(srv.count(poly=triangle, snapshot=now), srv.histogram(poly=triangle, bins=64, snapshot=now)["total"])
    tile = srv.counts_tile(z=12, x=1205, y=1539)  # exact (256, 256) uint64 NumPy grid
    print("Peak cell:", tile.max_cell, "Total:", tile.points)

# Or embed interactively in a Jupyter notebook:
ds.show(height=600)  # basemap="none" for a notebook without internet
```

Supported wheels in `v2.4.0`:
- `py3-none-macosx_13_0_arm64` (Apple Silicon macOS 13+)
- `py3-none-manylinux_2_28_x86_64` (Linux x86-64, glibc >= 2.28: Ubuntu 22.04+, Debian 12+, RHEL/AlmaLinux 8+, Colab)
- `py3-none-manylinux_2_28_aarch64` (Linux arm64, glibc >= 2.28)

# gpstiles for Python

Exact answers about millions to billions of GPS points, from one file, inside your own process: no server, no database, nothing to load first. And the same file as an interactive map.

```python
import gpstiles as gt

ships = gt.open("ships.gpt2")                       # or a .gpsm of many segments
harbor = (-74.3, 40.4, -73.7, 40.9)                 # west, south, east, north; or poly=[(lon, lat), ...] with 3 to 64 corners

ships.count(harbor, t0=datetime(2023, 3, 1))        # exact, also over a billion points
ships.quantiles([0.5, 0.95], harbor)                # when half of them, and 95 %, had come
ships.histogram(harbor, every="day").counts         # or "month", 3600, or edges=[...] of your own
ships.tile(z=12, x=1205, y=1539)                    # 256 x 256 exact counts of a map tile

rows = ships.rows(harbor)                           # reads no points yet
rows.to_pandas()                                    # or to_numpy(), to_arrow(): with several threads
polars.DataFrame(rows)                              # anything that reads Arrow streams: Polars, PyArrow, DuckDB
duckdb.sql("SELECT date_trunc('hour', time AT TIME ZONE 'UTC') AS hour, count(*) FROM rows GROUP BY hour")
geopandas.GeoDataFrame.from_arrow(ships.rows(harbor, columns=["time", "geometry"]))
```

Rows come in batches, so an area with more points than your memory holds can still be read: `for batch in rows`. Times are in UTC, also those that you give without a zone and the days of `every="day"`, and rounded down to the file's time step (`ships.info().time_step`), unless the file was made with `seconds=True`: then they are as they were given. An area that needs more work than is reasonable raises `gt.LimitError`, never a wrong or partial answer; for a polygon, `effort=10` allows ten times more.

## Make a file

```python
ds = gt.from_parquet("trips/*.parquet", lon="lon", lat="lat", time="ts", out="trips.gpt2")   # also GeoParquet, NumPy, Arrow, DuckDB
ds.verify()
```

Points are read in batches, about 24 MB for a million rows of numbers. With `seconds=True` the file keeps each time to the second, for half a byte to two bytes more a point, depending on the time step: windows may then begin and end at any second.

## Points in your own areas

```python
from gpstiles import zones

zones.write("taxi.gpzone", "taxi_zones.geojson", id="locationid", name="zone")   # GeoJSON as a path or a dict, or a GeoDataFrame
```

or `python -m gpstiles.zones taxi_zones.geojson taxi.gpzone --id locationid --name zone`. Then `gpstiles zones trips.gpt2 taxi.gpzone` counts the points in each zone at each time step, once. The map, `gpstiles zones trips.gpt2 taxi --csv` and `/zonal` answer from that table for any window of time. Holes, islands, zones on top of each other and across the 180th meridian all work. What isn't clear is refused with the feature's name: another coordinate system, a border that crosses itself, two names for one id.

## Show it, or serve it

```python
ds.show(height=600)                                 # in a notebook; basemap="none" for one without internet

with ds.serve() as srv:                             # the same map and answers over HTTP
    now = srv.dataset()["v"]                        # pins the version: gt.SnapshotChanged if a .gpsm gets other data in between
    print(srv.url, srv.count(harbor, snapshot=now))
```

One wheel holds the program and the library, each under 512 KiB; it needs only NumPy. Wheels:
- `py3-none-macosx_13_0_arm64` (Apple Silicon macOS 13+)
- `py3-none-manylinux_2_28_x86_64` (Linux x86-64, glibc >= 2.28: Ubuntu 22.04+, Debian 12+, RHEL/AlmaLinux 8+, Colab)
- `py3-none-manylinux_2_28_aarch64` (Linux arm64, glibc >= 2.28)

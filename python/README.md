# gpstiles for Python

Exact answers about millions to billions of GPS points, from one file, inside your own process: no server, no database, nothing to load first. And the same file as an interactive map.

From the repo's folder: `make all lib && pip install -e 'python[arrow]'` (Python 3.10 and later; `arrow` brings PyArrow, which `from_parquet` needs).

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

Rows come in batches, so an area with more points than your memory holds can still be read: `for batch in rows`. Times are in UTC, also those that you give without a zone and the days of `every="day"`, and rounded down to the file's time step (`ships.info().time_step`), unless the file was made with `seconds=True` or `tracks=`: then they are as they were given. A question that needs more work than is reasonable raises `gt.LimitError`, never a wrong or partial answer; for a polygon, for questions about values and for tracks, `effort=10` allows ten times more.

## Make a file

```python
ds = gt.from_parquet("trips/*.parquet", lon="lon", lat="lat", time="ts", out="trips.gpt2")   # also GeoParquet, NumPy, Arrow, DuckDB
ds.verify()
```

Points are read in batches, about 24 MB for a million rows of numbers, and 8 MB more for each column of values. With `seconds=True` the file keeps each time to the second, for half a byte to two bytes more a point, depending on the time step: windows may then begin and end at any second.

With `by_time=True` it keeps the points a second time, in the order of time: larger, and faster for short windows over large areas.

## Values: speeds, types, prices

Points can have up to 8 more columns, numbers or names, and every answer but those of `histogram()` and `quantiles()` can be about them (for spans of time there is `measure(every=…)`):

```python
ds = gt.from_parquet("ais/*.parquet", lon="LON", lat="LAT", time="BaseDateTime", out="ships.gpt2", values={
    "speed": gt.Number("SOG", decimals=1, low=0, high=102.2),       # what is outside of the range is none
    "type": gt.Category("VesselType"),                              # texts, whole numbers or booleans
})

ds.measure(harbor, of="speed")                                      # points, with_value, sum, avg, least, most
ds.measure(harbor, of="speed", by="type").avg                       # for each type
ds.measure(harbor, of="speed", every=3600, where={"type": ["80", "89"], "speed": (0.5, None)})   # each hour, only ships of these two types that move
ds.count(harbor, where="type:80,89;speed:0.5..")                    # the same condition as a text
ds.tile(z=12, x=1205, y=1539, of="speed").avg                       # the average in each cell of a map tile
ds.rows(harbor, columns=["time", "speed", "type"], where={"type": "80"}).to_pandas()
```

Sums are added up in whole units of the last decimal, so they are exact, and an average is the float nearest to the exact one. Numbers come as floats, which can't tell all whole numbers above 2⁵³ apart: `rows(…).to_arrow()` keeps those. `ds.columns` says what there is. Speed, length, type and status of a ship together take 10.5 bits a point.

## Tracks: how many ships, and where each one went

A column of names can also say whose point it is. With `tracks=` the file keeps the points once more, ship by ship and each one's in the order of time, for about six bytes more a point:

```python
ds = gt.from_parquet("ais/*.parquet", lon="LON", lat="LAT", time="BaseDateTime", out="ships.gpt2", tracks="ship", values={
    "ship": gt.Category("MMSI", most=1_000_000),                    # up to 1,048,575 different names
    "speed": gt.Number("SOG", decimals=1, low=0, high=102.2),
})

ds.measure(harbor, of="ship").different                             # how many different ships there were: exactly, no estimate
ds.measure(harbor, of="ship", every=86400).different                # on each day
ds.tracks(where={"ship": "367488370"}).to_pandas()                  # where one of them went, at once, among a billion points
ds.tracks(harbor, every=600, columns=["ship", "time", "lon", "lat", "speed"])   # all of them, with at most one point in ten minutes
```

Different ships are counted in every file with such a column; only `tracks()` needs `tracks=`, and questions about a few ships are faster with it. All names of a file together can take 16 MiB, so a million of them just under 15 bytes each. The numbers of different ships in two groups can't be added up: a ship can be in both.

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

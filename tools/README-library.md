# libgpstiles

Exact counts, histograms, quantiles, map tiles and rows from `.gpt2` and `.gpsm` files of GPS points, inside your own program or DuckDB. The files are made by `gpstiles`: https://github.com/srir84/gps-tile-server

| File | For |
|---|---|
| `include/gpstiles.h` | C and everything that calls C. It is the manual, too |
| `lib/` | the library, shared and static, and `pkgconfig/gpstiles.pc`. Needs only zlib. You can move the folder anywhere |
| `duckdb/gpstiles.duckdb_extension` | DuckDB 1.2 and later |

```bash
export PKG_CONFIG_PATH=$PWD/lib/pkgconfig
cc -o myprogram myprogram.c $(pkg-config --cflags --libs gpstiles)
```

```sql
-- duckdb -unsigned     (the extension isn't signed by DuckDB)
LOAD '/full/path/to/duckdb/gpstiles.duckdb_extension';  -- DuckDB's program on a Mac takes no other
SELECT date_trunc('hour', time) AS hour, count(*) FROM gpstiles_scan('ships.gpt2', bbox := [-74.3, 40.4, -73.7, 40.9]) GROUP BY hour;
SELECT name, gpstiles_count('ships.gpt2', ring) FROM zones;
```

`$(pkg-config …)` needs a folder without spaces in its name. In DuckDB, the functions read every `.gpt2` and `.gpsm` that the process can, whatever `allowed_directories` says. All of them: https://github.com/srir84/gps-tile-server#ask-in-sql-or-python

The Python package `gpstiles` has the library inside.

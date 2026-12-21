# gpstiles

Single-binary GPS heat-map tile server and spatio-temporal query engine in C11 (`zlib` only).

Source, benchmarks, and documentation: https://github.com/srir84/gps-tile-server

## Quick start (zero downloads)

Generate 2,000,000 synthetic timed global flights (`.gpt2`) and open the interactive map at `http://127.0.0.1:8080/`:

```sh
./gpstiles demo
```

Save the demo dataset without starting HTTP:

```sh
./gpstiles demo --count 500000 --no-serve -o demo.gpt2
```

## Load your own CSV / TSV / GPX

```sh
# 1. Import by header name (or 1-based column number); RFC-4180 single-line CSV quotes & ISO-8601 UTC/offsets supported
./gpstiles import --lon-col longitude --lat-col latitude --time-col timestamp -o trips.pts trips.csv

# 2. Build a compressed, CRC-32-checksummed .gpt2 dataset (fits inside bounded --mem)
./gpstiles build --mem 1G -o trips.gpt2 trips.pts

# 3. Verify sort order, header stats, CRC-32 checksums, pyramid tiles, and wavelet time index
./gpstiles verify trips.gpt2

# 4. Serve over HTTP/1.1 (add --cors ORIGIN, --allow-host HOST, --public-cache behind a reverse proxy or CDN)
./gpstiles serve --port 8080 trips.gpt2
```

## HTTP endpoints

| Endpoint | Description |
|---|---|
| `GET /` | Embedded map-first Leaflet analytics UI (auto-hotspots, wide timeline + Peak Finder, Blue/Red Time Diff compare, Area A vs B, opacity, CSV export, Engine Inspector) |
| `GET /healthz` | `200 {"status":"ok","datasets":N}` or `503` if any dataset is corrupt/mutated |
| `GET /metrics` | Prometheus metrics (`gpstiles_http_requests_total`, latency histograms, cache & queue gauges, process RSS, build info) |
| `GET /api/datasets` | Dataset catalog (bounds, start view, time span, `.gpt2` storage stats, immutable `?v=` tag) |
| `GET /tiles/{id}/{z}/{x}/{y}.png[?t0=&t1=[&t0b=&t1b=]&max=&v=]` | 256×256 heat-map or diverging Blue/Red `B − A` diff PNG (`t0/t1` = A, `t0b/t1b` = B; `X-Points`, `X-Points-A`, `X-Points-B`, `Server-Timing`, `ETag`, `304`) |
| `GET /api/datasets/{id}/count?bbox=w,s,e,n[&t0=&t1=]` | Exact point count in box & optional time window |
| `GET /api/datasets/{id}/histogram?bbox=w,s,e,n&bins=64\|128\|256` | Wavelet-matrix time distribution |
| `GET /api/datasets/{id}/hotspots[?bbox=w,s,e,n][&t0=&t1=][&t0b=&t1b=][&k=1..8][&v=]` | Spatially separated top-K hotspots (or surges & drops in diff mode) with exact bbox clipping |
| `GET /api/datasets/{id}/export.csv?bbox=w,s,e,n[&limit=N][&t0=&t1=][&include_time=1]` | Streaming CSV export |

Run `./gpstiles --help` or `./gpstiles <command> --help` for full options.

## Licenses

- `gpstiles`: see `LICENSE` and the repository.
- Embedded Leaflet 1.9.4: see `LEAFLET-LICENSE`.

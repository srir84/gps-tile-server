"""gpstiles: interactive billion-point spatiotemporal tile engine for Python, DuckDB, and GeoParquet."""
from __future__ import annotations

from ._binary import GpstilesError, ImportStats, binary_version, find_binary
from ._counts import CountsTile, decode_counts
from ._ingest import build, from_arrow, from_duckdb, from_numpy, from_parquet
from ._server import Dataset, Server, SnapshotChanged, open, serve
from ._version import __version__

__all__ = [
    "CountsTile",
    "Dataset",
    "GpstilesError",
    "ImportStats",
    "Server",
    "SnapshotChanged",
    "__version__",
    "binary_version",
    "build",
    "decode_counts",
    "find_binary",
    "from_arrow",
    "from_duckdb",
    "from_numpy",
    "from_parquet",
    "open",
    "serve",
]

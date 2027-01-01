"""gpstiles: exact answers about billions of GPS points from one file, in this process, and the same file as a map."""
from __future__ import annotations

from ._binary import GpstilesError, ImportStats, binary_version, find_binary
from ._counts import CountsTile, decode_counts
from ._ingest import build, from_arrow, from_duckdb, from_numpy, from_parquet
from ._lib import Cells, Column, Info, LimitError, Measure, Rows, SnapshotChanged, find_library
from ._server import Dataset, Histogram, Server, open, serve
from ._values import Category, Number
from ._version import __version__

__all__ = [
    "Category",
    "Cells",
    "Column",
    "CountsTile",
    "Dataset",
    "GpstilesError",
    "Histogram",
    "ImportStats",
    "Info",
    "LimitError",
    "Measure",
    "Number",
    "Rows",
    "Server",
    "SnapshotChanged",
    "__version__",
    "binary_version",
    "build",
    "decode_counts",
    "find_binary",
    "find_library",
    "from_arrow",
    "from_duckdb",
    "from_numpy",
    "from_parquet",
    "open",
    "serve",
]

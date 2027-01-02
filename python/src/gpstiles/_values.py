"""Values that points have beside their place and time: how a file is told to keep them, and conditions on them in the library's words
(include/gpstiles.h)."""
from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from decimal import Decimal
import math
import operator
import re
from typing import Any

import numpy as np

Where = str | Mapping[str, Any]


@dataclass(frozen=True, eq=False)
class Number:
    """A number of each point, such as a speed or a price, kept with so many `decimals` (0 to 9). One that isn't from `low` to
    `high` is left out: its point has none. The narrower this range, the smaller the file. Without a range, numbers may have up to
    2,147,483,647 units of the last decimal on both sides of 0.

    `source`: the name of the column that has them, or for from_numpy() an array. None, NaN and nulls are none."""

    source: Any
    decimals: int = 0
    low: float | Decimal | None = None
    high: float | Decimal | None = None


@dataclass(frozen=True, eq=False)
class Category:
    """One of a few names for each point, such as a ship's type: texts, whole numbers or booleans. More than `most` different ones
    are an error; `most` can be up to 1,048,575.

    `source`: the name of the column that has them, or for from_numpy() an array. None, NaN, nulls and empty texts are none."""

    source: Any
    most: int = 255


def average(units: np.ndarray, n: np.ndarray | int, decimals: int | None) -> np.ndarray:
    """What n numbers are on average that add up to so many units of the last decimal: the nearest float64s, NaN for n = 0."""
    ten, n = 10 ** (decimals or 0), np.asarray(n)
    far, many = (max(abs(int(a.min())), abs(int(a.max()))) if a.size else 0 for a in (units, n))
    if units.dtype != object and far <= 2 ** 53 and many * ten <= 2 ** 53:  # exact as float64, all but the one division
        with np.errstate(invalid="ignore"):
            return np.divide(units, n * ten, dtype=np.float64)
    pairs = zip(units.ravel().tolist(), np.broadcast_to(n, units.shape).ravel().tolist())
    return np.array([u / (k * ten) if k else math.nan for u, k in pairs], dtype=np.float64).reshape(units.shape)


def decimal(v: Any) -> str:
    """A number without an exponent: for a float, the shortest one that stands for it."""
    if isinstance(v, (float, np.floating)):
        if not math.isfinite(v):
            raise ValueError(f"{v} isn't a number that a point can have")
        return np.format_float_positional(v, trim="-")
    return format(v, "f") if isinstance(v, Decimal) else str(operator.index(v))


def _allowed(v: Any) -> str:
    if v is None:
        return ""
    if isinstance(v, str):  # a name: these signs have a meaning between names
        return "%61ny" if v == "any" else v.replace("%", "%25").replace(",", "%2C").replace(";", "%3B")
    if isinstance(v, (bool, np.bool_)):
        return "true" if v else "false"
    if isinstance(v, tuple):
        if len(v) != 2 or any(isinstance(end, str) for end in v):
            raise TypeError(f"where: a tuple is a range of numbers (low, high), and {v!r} is none: put several values in a list")
        return "any" if v == (None, None) else "..".join("" if end is None else decimal(end) for end in v)
    return decimal(v)


def conditions(where: Where) -> str:
    """The text for gpstiles_where.values, and for `where=` of a server. In a dict, each column has what its value may be: a name, a
    number, a range (low, high) in which None is an open end, None for the points without a value, or a list of all these."""
    if isinstance(where, str):
        return where
    out = []
    for column, v in where.items():
        if not re.fullmatch("[a-z][a-z0-9_]*", column):
            raise ValueError(f"where: {column!r} can't be a column of values")
        several = v if isinstance(v, (Sequence, set, frozenset, np.ndarray)) and not isinstance(v, (str, tuple)) else [v]
        if len(several) == 0:
            raise ValueError(f"where: no point can meet the empty list of {column}")
        out.append(f"{column}:{','.join(map(_allowed, several))}")
    return ";".join(out)

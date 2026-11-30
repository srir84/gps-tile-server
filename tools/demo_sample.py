#!/usr/bin/env python3
"""Generate a deterministic 300,000-point synthetic GPS dataset for instant `make demo` preview."""

from __future__ import annotations

import math
import random
import sys


def main() -> int:
    out = sys.argv[1] if len(sys.argv) > 1 else "build/demo-sample.csv"
    rng = random.Random(42)
    # Four synthetic city/corridor clusters around NYC / Hudson River so the map opens over real roads.
    hubs = [
        (-73.9857, 40.7484, 0.018, 0.014, 120_000),  # Midtown
        (-74.0060, 40.7128, 0.014, 0.012, 70_000),   # Lower Manhattan
        (-73.8740, 40.7769, 0.020, 0.012, 55_000),   # LGA corridor
        (-73.7781, 40.6413, 0.025, 0.015, 55_000),   # JFK corridor
    ]
    with open(out, "w", encoding="utf-8") as f:
        f.write("lon,lat\n")
        for lon0, lat0, sx, sy, n in hubs:
            for _ in range(n):
                lon = lon0 + rng.gauss(0.0, sx)
                lat = lat0 + rng.gauss(0.0, sy)
                f.write(f"{lon:.6f},{lat:.6f}\n")
        # Add connecting arterial curves between hubs
        for i in range(len(hubs) - 1):
            x0, y0 = hubs[i][0], hubs[i][1]
            x1, y1 = hubs[i + 1][0], hubs[i + 1][1]
            for k in range(10_000):
                t = k / 10_000.0
                lon = x0 + (x1 - x0) * t + rng.gauss(0.0, 0.0025)
                lat = y0 + (y1 - y0) * t + 0.006 * math.sin(math.pi * t) + rng.gauss(0.0, 0.0025)
                f.write(f"{lon:.6f},{lat:.6f}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

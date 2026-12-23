"""The points of a timed .pts file, and what is true about them, counted by NumPy: no code shared with gpstiles. And random questions
about the taxis of T-Drive. For step-43.sh and step-44.sh."""
import math

import numpy as np

WORLD = 2**32


def every_other_bit(v):
    v = v & np.uint64(0x5555555555555555)
    for shift, mask in ((1, 0x3333333333333333), (2, 0x0F0F0F0F0F0F0F0F), (4, 0x00FF00FF00FF00FF), (8, 0x0000FFFF0000FFFF), (16, 0xFFFFFFFF)):
        v = (v | v >> np.uint64(shift)) & np.uint64(mask)
    return v.astype(np.int64)


def to_world(lon, lat):
    """The world unit of a place, as DESIGN §9.4 defines it."""
    return (min(math.floor((lon + 180) / 360 * WORLD), WORLD - 1),
            min(max(math.floor((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * WORLD), 0), WORLD - 1))


class Points:
    """x, y and time of all points, sorted by place and then by time. Times are rounded down to whole steps since `first`."""

    def __init__(self, path, first, step):
        rows = np.fromfile(path, dtype=[("code", "<u8"), ("time", "<i8")], offset=36)
        rows = rows[np.lexsort((rows["time"], rows["code"]))]
        self.x, self.y = every_other_bit(rows["code"]), every_other_bit(rows["code"] >> np.uint64(1))
        self.time = first + (rows["time"] - first) // step * step

    def __len__(self):
        return len(self.x)

    def degrees(self, k):
        """The middle of the k-th point's world unit."""
        return ((int(self.x[k]) + 0.5) / WORLD * 360 - 180,
                math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (int(self.y[k]) + 0.5) / WORLD)))))

    def between(self, x0, y0, x1, y1):
        return (self.x >= x0) & (self.x <= x1) & (self.y >= y0) & (self.y <= y1)

    def in_box(self, west, south, east, north):
        (x0, y1), (x1, y0) = to_world(west, south), to_world(east, north)
        return self.between(x0, y0, x1, y1)

    def in_polygon(self, corners):
        """Inside or on the border: an exact winding number in whole numbers."""
        ring = [to_world(*c) for c in corners]
        xs, ys = [x for x, _ in ring], [y for _, y in ring]
        assert max(xs) - min(xs) < 2**30 and max(ys) - min(ys) < 2**30  # so no product below leaves 64 bits
        inside = self.between(min(xs), min(ys), max(xs), max(ys))
        near = np.flatnonzero(inside)
        x, y = self.x[near], self.y[near]
        turns, border = np.zeros(len(near), np.int64), np.zeros(len(near), bool)
        for (ax, ay), (bx, by) in zip(ring, ring[1:] + ring[:1]):
            side = (bx - ax) * (y - ay) - (by - ay) * (x - ax)
            border |= (side == 0) & (x >= min(ax, bx)) & (x <= max(ax, bx)) & (y >= min(ay, by)) & (y <= max(ay, by))
            turns += ((ay <= y) & (by > y) & (side > 0)).astype(np.int64) - ((ay > y) & (by <= y) & (side < 0))
        inside[near] = border | (turns != 0)
        return inside

    def asked(self, w):
        """Which points a question means: the arguments bbox or poly, t0 and t1 of count()."""
        mask = self.in_polygon(w["poly"]) if "poly" in w else self.in_box(*w["bbox"]) if "bbox" in w else np.ones(len(self), bool)
        return mask & (self.time >= w["t0"]) & (self.time <= w["t1"]) if "t0" in w else mask


DAY, FIRST = 86400, 1201910400  # T-Drive's first day: 2008-02-02


def questions(pts, rng, n):
    """Boxes, some of whose edges are points, polygons that don't cross themselves, and everywhere; most with a time window."""
    for i in range(n):
        lon, lat, size = rng.uniform(116.2, 116.6), rng.uniform(39.8, 40.05), 10 ** rng.uniform(-3, -0.4)
        w = dict(zip(("t0", "t1"), sorted(rng.randrange(FIRST - DAY, FIRST + 8 * DAY) for _ in "ab"))) if i % 5 else {}
        if i % 3 == 0:
            corners = rng.choice([3, 5, 8, 64])
            w["poly"] = [(lon + size * r * math.cos(a), lat + 0.77 * size * r * math.sin(a)) for j in range(corners)
                         for a, r in [((j + rng.uniform(0.26, 0.74)) / corners * 2 * math.pi, rng.uniform(0.3, 1))]]
        elif i % 3 == 1:  # the edges are points of the dataset
            (a, b), (c, d) = (pts.degrees(rng.randrange(len(pts))) for _ in "ab")
            w["bbox"] = (min(a, c), min(b, d), max(a, c), max(b, d)) if i % 2 else (lon - size, lat - size, lon + size, lat + size)
        yield w

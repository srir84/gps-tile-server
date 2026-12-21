"""Independent Python big-int polygon oracle for Step 37 (exact ST_Covers semantics).

Written completely apart from src/area.c: uses Python arbitrary-precision integers,
exact winding number (independent of C parity ray and quadtree walk), explicit
closed-edge boundary inclusion, and raw-point evaluation matching DESIGN §9.2/§9.4
and src/build.c:459 tie ordering (Morton key asc, signed raw timestamp asc)."""

import math
import re

MAX_LAT = 85.05112877980659
WORLD = 1 << 32
MAX_COORD = WORLD - 1
HALF_WORLD = 1 << 31
POLY_MIN_VERTS = 3
POLY_MAX_VERTS = 64
POLY_MAX_TEXT = 3199
COORD_RE = re.compile(r"^-?[0-9]+(\.[0-9]+)?$")


def world_x_edge(lon: float) -> int:
    """Query edge x: +180.0 snaps to UINT32_MAX (per bbox rule)."""
    if lon == 180.0:
        return MAX_COORD
    v = math.floor((lon + 180.0) / 360.0 * WORLD)
    return min(max(v, 0), MAX_COORD)


def world_x_point(lon: float) -> int:
    """Stored point x: +180.0 wraps to 0 (DESIGN §9.4)."""
    if lon == 180.0:
        return 0
    v = math.floor((lon + 180.0) / 360.0 * WORLD)
    return min(max(v, 0), MAX_COORD)


def world_y(lat: float) -> int:
    v = math.floor((1.0 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2.0 * WORLD)
    return min(max(v, 0), MAX_COORD)


def morton_code(x: int, y: int) -> int:
    c = 0
    for b in range(32):
        c |= ((x >> b) & 1) << (2 * b)
        c |= ((y >> b) & 1) << (2 * b + 1)
    return c


def cross(a, b, p) -> int:
    """Exact arbitrary-precision integer cross product (b-a) x (p-a) in y-down plane."""
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


def on_closed_seg(a, b, p) -> bool:
    if cross(a, b, p) != 0:
        return False
    return (min(a[0], b[0]) <= p[0] <= max(a[0], b[0]) and
            min(a[1], b[1]) <= p[1] <= max(a[1], b[1]))


def segs_intersect_closed(a, b, c, d) -> bool:
    if max(a[0], b[0]) < min(c[0], d[0]) or max(c[0], d[0]) < min(a[0], b[0]):
        return False
    if max(a[1], b[1]) < min(c[1], d[1]) or max(c[1], d[1]) < min(a[1], b[1]):
        return False
    o1 = cross(a, b, c)
    o2 = cross(a, b, d)
    o3 = cross(c, d, a)
    o4 = cross(c, d, b)
    if o1 == 0 and on_closed_seg(a, b, c):
        return True
    if o2 == 0 and on_closed_seg(a, b, d):
        return True
    if o3 == 0 and on_closed_seg(c, d, a):
        return True
    if o4 == 0 and on_closed_seg(c, d, b):
        return True
    return (o1 > 0) != (o2 > 0) and (o3 > 0) != (o4 > 0)


def parse_poly(text: str):
    """Validates decoded poly text. Returns ('ok', [(x,y), ...]) | ('bad', why) | ('limit', why)."""
    if text is None:
        return ("bad", "missing poly")
    if len(text.encode("utf-8")) > POLY_MAX_TEXT:
        return ("limit", "exceeds 3199 bytes")
    if not text:
        return ("bad", "empty poly")

    tokens = text.split(",")
    if len(tokens) % 2 != 0:
        return ("bad", "odd coordinate count")

    verts = []
    too_many = False
    for i in range(0, len(tokens), 2):
        s_lon, s_lat = tokens[i], tokens[i + 1]
        if not (1 <= len(s_lon) <= 24 and 1 <= len(s_lat) <= 24):
            return ("bad", "token length out of 1..24")
        if not COORD_RE.fullmatch(s_lon) or not COORD_RE.fullmatch(s_lat):
            return ("bad", "bad decimal grammar")
        lon, lat = float(s_lon), float(s_lat)
        if not (math.isfinite(lon) and math.isfinite(lat)):
            return ("bad", "nonfinite")
        if not (-180.0 <= lon <= 180.0 and -MAX_LAT <= lat <= MAX_LAT):
            return ("bad", "out of domain")
        if len(verts) < POLY_MAX_VERTS:
            verts.append((world_x_edge(lon), world_y(lat)))
        else:
            too_many = True

    if too_many:
        return ("limit", "exceeds 64 vertices")

    n = len(verts)
    if n < POLY_MIN_VERTS:
        return ("bad", "fewer than 3 vertices")
    xs = [v[0] for v in verts]
    if max(xs) - min(xs) > HALF_WORLD:
        return ("bad", "span > 2^31")
    if len(set(verts)) != n:
        return ("bad", "repeated projected vertex")
    for i in range(n):
        if cross(verts[(i - 1) % n], verts[i], verts[(i + 1) % n]) == 0:
            return ("bad", "collinear consecutive edges")
    for i in range(n):
        inext = (i + 1) % n
        for j in range(i + 2, n):
            if i == 0 and j == n - 1:
                continue
            jnext = (j + 1) % n
            if segs_intersect_closed(verts[i], verts[inext], verts[j], verts[jnext]):
                return ("bad", "self-intersection")
    return ("ok", verts)


def covers(verts, p) -> bool:
    """Exact ST_Covers via big-int winding number + explicit closed-edge boundary inclusion."""
    n = len(verts)
    wn = 0
    for i in range(n):
        a = verts[i]
        b = verts[(i + 1) % n]
        c = cross(a, b, p)
        if c == 0 and min(a[0], b[0]) <= p[0] <= max(a[0], b[0]) and min(a[1], b[1]) <= p[1] <= max(a[1], b[1]):
            return True
        if a[1] <= p[1]:
            if b[1] > p[1] and c > 0:
                wn += 1
        else:
            if b[1] <= p[1] and c < 0:
                wn -= 1
    return wn != 0


def quantize_bucket(ts: int, t_epoch: int, t_step: int) -> int:
    return (ts - t_epoch) // t_step


def eval_count(raw_pts, verts, t_epoch=None, t_step=None, t0=None, t1=None) -> int:
    """raw_pts: iterable of (wx, wy) or (wx, wy, raw_ts)."""
    total = 0
    for pt in raw_pts:
        wx, wy = pt[0], pt[1]
        if not covers(verts, (wx, wy)):
            continue
        if t0 is not None and t1 is not None:
            bkt = quantize_bucket(pt[2], t_epoch, t_step)
            q = t_epoch + bkt * t_step
            if not (t0 <= q <= t1):
                continue
        total += 1
    return total


def eval_histogram(raw_pts, verts, t_epoch: int, t_step: int, wm_bits: int, max_bucket: int, req_bins: int):
    req_levels = {64: 6, 128: 7, 256: 8}[req_bins]
    depth = min(req_levels, wm_bits)
    shift = wm_bits - depth
    active_bins = (max_bucket >> shift) + 1
    counts = [0] * req_bins
    total = 0
    for wx, wy, ts in raw_pts:
        if not covers(verts, (wx, wy)):
            continue
        bkt = quantize_bucket(ts, t_epoch, t_step)
        bi = bkt >> shift
        counts[bi] += 1
        total += 1
    return {
        "requested_bins": req_bins,
        "bins": req_bins,
        "active_bins": active_bins,
        "bin_buckets": 1 << shift,
        "bin_seconds": (1 << shift) * t_step,
        "total": total,
        "counts": counts,
    }


def eval_export(raw_pts, verts, t_epoch=None, t_step=None, t0=None, t1=None, limit=1_000_000):
    """Returns (total_matching, [(wx, wy, q_ts_or_None), ...]) ordered by (morton, raw_ts)."""
    hits = []
    for pt in raw_pts:
        wx, wy = pt[0], pt[1]
        if not covers(verts, (wx, wy)):
            continue
        ts = pt[2] if len(pt) > 2 else None
        q = None
        if t_epoch is not None and t_step is not None and ts is not None:
            bkt = quantize_bucket(ts, t_epoch, t_step)
            q = t_epoch + bkt * t_step
            if t0 is not None and t1 is not None and not (t0 <= q <= t1):
                continue
        hits.append((morton_code(wx, wy), ts if ts is not None else 0, wx, wy, q))
    hits.sort(key=lambda r: (r[0], r[1]))
    total = len(hits)
    return total, [(r[2], r[3], r[4]) for r in hits[:limit]]

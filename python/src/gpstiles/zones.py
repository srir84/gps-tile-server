"""Turns areas in GeoJSON (districts, delivery zones, ports) into a zones file, in which `gpstiles zones` counts points:

    python -m gpstiles.zones taxi_zones.geojson nyc.gpzone --id locationid --name zone

It needs only the standard library, and also runs by its path without the package. In a zones file (docs/FORMAT.md 8) the corners are
cells of the map's grid, whole numbers below 2^32, so every program finds the same points in a zone. An edge is straight in degrees, as
in the GeoJSON. Where that is a curve on the map, corners are added until it is off by a centimeter at most."""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
import tempfile
import zlib
from typing import Any, Iterable

WORLD = 1 << 32
MAX_LAT = 85.05112877980659  # where the map ends
EARTH = 6378137.0  # its radius in meters
MOST_ZONES, MOST_BYTES, MOST_ID, MOST_NAME = 4096, 16 << 20, 64, 200

Corner = "tuple[float, float]"  # longitude, latitude
Ring = "list[Corner]"  # without the first corner again at its end


class ZonesError(ValueError):
    """These areas can't become zones. The text says which one, and why."""


# ---- From GeoJSON to rings of degrees ----


def _polygons_of(geometry: Any, where: str) -> list:
    kind = geometry.get("type") if geometry else None
    if kind is None:
        return []
    if kind == "Polygon":
        return [geometry["coordinates"]] if geometry["coordinates"] else []
    if kind == "MultiPolygon":
        return [p for p in geometry["coordinates"] if p]
    if kind == "GeometryCollection":
        return [p for g in geometry["geometries"] for p in _polygons_of(g, where)]
    raise ZonesError(f"{where} is a {kind}, but a zone needs polygons")


def _ring_of(positions: Any, where: str, dateline: bool) -> Ring:
    corners = [(float(position[0]), float(position[1])) for position in positions]
    for lon, lat in corners:
        if not (abs(lon) <= 540.0 and abs(lat) <= 90.0):
            raise ZonesError(f"{where} has a corner at {lon:g}, {lat:g}: these aren't degrees of longitude and latitude (WGS 84). "
                             "Convert the file first, for example with ogr2ogr -t_srs EPSG:4326")
    corners += corners[:1]
    # From 180 to -180 it is no way at all, or once around the world. Beyond the map's ends that can't be seen, and shapes of the
    # Antarctic have such an edge along the pole: there it goes around, if the ring closes then.
    for around in (True, False):
        ring, turn = corners[:1], 0.0
        for (lon0, lat0), (lon, lat) in zip(corners, corners[1:]):
            if abs(lon - lon0) > 180.0 and not (around and lon == -lon0 and abs(lon) == 180.0 and (min(lat, lat0) >= MAX_LAT or max(lat, lat0) <= -MAX_LAT)):
                if not dateline:
                    raise ZonesError(f"{where} has an edge from longitude {lon0:g} to {lon:g}. If it is meant to go the short way, across "
                                     "the 180th meridian, say so with --dateline; if it is meant to be that long, give it a corner on the way")
                turn += 360.0 * round((lon0 - lon) / 360.0)
            ring.append((lon + turn, lat))
        if turn == 0.0:
            break
    else:
        raise ZonesError(f"{where} goes around a pole: cut it at the 180th meridian first")
    while len(ring) > 1 and ring[0] == ring[-1]:
        ring.pop()
    return ring


def _together(rings: list) -> list:
    """The rings of a polygon, each of which was read alone, in the same turn around the world: its outline may go from 170 to 190 degrees
    and have a hole at -175."""
    ranges = [(min(ring)[0], max(ring)[0]) for ring in rings]
    west, east = max(ranges, key=lambda r: r[1] - r[0], default=(0.0, 0.0))
    moved = []
    for ring, (first, last) in zip(rings, ranges):
        turn = next((t for t in (0.0, 360.0, -360.0, 720.0, -720.0) if first + t >= west and last + t <= east), 0.0)
        moved.append([(lon + turn, lat) for lon, lat in ring] if turn else ring)
    return moved


def _edges(ring: list) -> Iterable:
    return zip(ring, ring[1:] + ring[:1])


def _side(a: Corner, b: Corner, p: Corner) -> int:
    """On which side of the line from a to b is p? 0 also where rounding could decide it: a number with decimals up to 180 isn't exact, but may be off by 1.5e-14."""
    across, up, p_across, p_up = b[0] - a[0], b[1] - a[1], p[0] - a[0], p[1] - a[1]
    left, right = across * p_up, up * p_across
    unsure = 2e-15 * (abs(left) + abs(right)) + 6e-14 * (abs(across) + abs(up) + abs(p_across) + abs(p_up))
    return 0 if abs(left - right) <= unsure else 1 if left > right else -1


def _crossing(rings: list[Ring]) -> Corner | None:
    """A place where two edges of a polygon cross, or None. Rings may touch."""
    active: list = []
    for a, b in sorted((min(e), max(e)) for ring in rings for e in _edges(ring) if e[0] != e[1]):
        low, high = min(a[1], b[1]), max(a[1], b[1])
        active = [e for e in active if e[1][0] > a[0]]
        for c, d in active:
            if max(c[1], d[1]) > low and min(c[1], d[1]) < high and _side(a, b, c) * _side(a, b, d) < 0 \
                    and _side(c, d, a) * _side(c, d, b) < 0:
                t = ((c[0] - a[0]) * (d[1] - c[1]) - (c[1] - a[1]) * (d[0] - c[0])) / \
                    ((b[0] - a[0]) * (d[1] - c[1]) - (b[1] - a[1]) * (d[0] - c[0]))
                return a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t
        active.append((a, b))
    return None


# ---- From degrees to the grid ----


def _clip(rings: list[Ring], axis: int, limit: float, above: bool) -> list[Ring]:
    """The part of a polygon on one side of a line. What is cut open is closed along the line: a polygon's edges, sorted by where they
    cross it, are by turns where the inside begins and where it ends."""
    whole, pieces = [], []
    for ring in rings:
        inside = [(p[axis] >= limit) == above for p in ring]
        if all(inside):
            whole.append(ring)
        if all(inside) or not any(inside):
            continue
        start = next(i for i in range(len(ring)) if inside[i] and not inside[i - 1])
        for i in [*range(start, len(ring)), *range(start)]:
            if inside[i] != inside[i - 1]:
                a, b = sorted((ring[i - 1], ring[i]))  # so the zone on the other side of the edge finds the same place
                cut = a[1 - axis] + (b[1 - axis] - a[1 - axis]) * ((limit - a[axis]) / (b[axis] - a[axis]))
                corner = (cut, limit) if axis else (limit, cut)
                if inside[i]:
                    pieces.append([])
                pieces[-1].append(corner)
            if inside[i]:
                pieces[-1].append(ring[i])
    ends = sorted((piece[-end][1 - axis], n, end) for n, piece in enumerate(pieces) for end in (0, 1))
    partner = {}
    for (_, n, end), (_, m, other) in zip(ends[::2], ends[1::2]):
        partner[n, end], partner[m, other] = (m, other), (n, end)
    left = dict.fromkeys(range(len(pieces)))
    while left:
        first = at = (next(iter(left)), 0)
        ring = []
        while not ring or at != first:
            n, end = at
            ring += pieces[n][::-1] if end else pieces[n]
            left.pop(n)
            at = partner[n, 1 - end]
        whole.append(ring)
    return whole


def _parts(rings: list[Ring]) -> Iterable[list[Ring]]:
    """The polygon without what lies beyond the map's north and south edges, and cut where it leaves the map in the east or west: that
    part comes in again on the other side."""
    lats = [p[1] for ring in rings for p in ring]
    if max(lats) > MAX_LAT:
        rings = _clip(rings, 1, MAX_LAT, False)
    if min(lats) < -MAX_LAT:
        rings = _clip(rings, 1, -MAX_LAT, True)
    lons = [p[0] for ring in rings for p in ring] or [0.0]
    first = math.floor((min(lons) + 180.0) / 360.0)
    for world in range(first, max(first + 1, math.ceil((max(lons) + 180.0) / 360.0))):
        west, part = 360.0 * world - 180.0, rings
        if min(lons) < west:
            part = _clip(part, 0, west, True)
        if max(lons) > west + 360.0:
            part = _clip(part, 0, west + 360.0, False)
        yield [[(lon - 360.0 * world, lat) for lon, lat in ring] for ring in part] if world else part


def _straight(ring: Ring, tolerance: float) -> Ring:
    """The ring with more corners on long slanting edges. They are counted from an edge's smaller end, so the zone on its other side gets
    the same ones."""
    out: Ring = []
    for p, q in _edges(ring):
        out.append(p)
        (lon, lat), (lon1, lat1) = min(p, q), max(p, q)
        dlon, dlat = lon1 - lon, lat1 - lat
        if dlon and dlat:
            phi = math.radians(max(abs(lat), abs(lat1)))
            off = EARTH * math.radians(dlat) ** 2 / 8 * math.tan(phi) / math.cos(phi) * dlon / math.hypot(dlon, dlat)
            n = math.ceil(math.sqrt(off / tolerance))
            more = [(lon + dlon * i / n, lat + dlat * i / n) for i in range(1, n)]
            out += more if p < q else more[::-1]
    return out


def _cell(lon: float, lat: float) -> tuple[int, int]:
    """Where a point there is on the grid (src/geo.c). The map's east and south edges belong to its last cells."""
    x = math.floor((lon + 180.0) / 360.0 * WORLD)
    y = math.floor((1.0 - math.asinh(math.tan(lat * (math.pi / 180.0))) / math.pi) / 2.0 * WORLD)
    return min(x, WORLD - 1), min(max(y, 0), WORLD - 1)


def _is_line(ring: list) -> bool:
    """Whether all corners lie on one line."""
    (x0, y0), (x1, y1) = min(ring), max(ring)
    return all((x1 - x0) * (y - y0) == (y1 - y0) * (x - x0) for x, y in ring)


def _on_grid(ring: Ring) -> list[tuple[int, int]]:
    cells: list[tuple[int, int]] = []
    for corner in ring:
        cell = _cell(*corner)
        if not cells or cell != cells[-1]:
            cells.append(cell)
    while len(cells) > 1 and cells[0] == cells[-1]:
        cells.pop()
    return cells


# ---- The file ----


def _number(n: int) -> bytes:
    """Unsigned LEB128."""
    out = bytearray()
    while n > 127:
        out.append(n & 127 | 128)
        n >>= 7
    out.append(n)
    return bytes(out)


def _signed(n: int) -> bytes:
    return _number(2 * n if n >= 0 else -2 * n - 1)


def encode(zones: list[tuple[str, str, list]]) -> bytes:
    """The bytes of a .gpzone. A zone is its id, its name and its polygons; these are rings of cells of the grid."""
    names, shapes = bytearray(), bytearray()
    polygons = rings = corners = x = y = 0
    for zone_id, name, shape in zones:
        for text in (zone_id, name):
            raw = text.encode()
            names += _number(len(raw)) + raw
        shapes += _number(len(shape))
        polygons += len(shape)
        for polygon in shape:
            shapes += _number(len(polygon))
            rings += len(polygon)
            for ring in polygon:
                shapes += _number(len(ring))
                corners += len(ring)
                for cx, cy in ring:
                    shapes += _signed(cx - x) + _signed(cy - y)
                    x, y = cx, cy
    head = struct.pack("<8s9I16x", b"GPSZONE1", 1, len(zones), polygons, rings, corners, len(names), len(shapes), zlib.crc32(names),
                       zlib.crc32(shapes))
    data = head + struct.pack("<I", zlib.crc32(head)) + names + shapes
    if len(data) > MOST_BYTES:
        raise ZonesError(f"these zones take {len(data):,} bytes, and a zones file may have {MOST_BYTES:,}: simplify them first")
    return data


def _text(value: Any, where: str, prop: str, least: int, most: int) -> str:
    if value is None and least:
        raise ZonesError(f"{where} has no {prop}")
    text = "" if value is None else str(int(value)) if isinstance(value, float) and value.is_integer() else str(value)
    if not least <= len(text.encode()) <= most:
        raise ZonesError(f"{where}: its {prop} must have {least} to {most} bytes, and {text[:40]!r}{'...' * (len(text) > 40)} has {len(text.encode())}")
    if any(ord(c) < 32 or 127 <= ord(c) < 160 for c in text):
        raise ZonesError(f"{where}: its {prop} {text!r} has control characters")
    return text


def _load(source: Any) -> dict:
    if hasattr(source, "__geo_interface__"):  # a GeoDataFrame, for example
        crs = getattr(source, "crs", None)
        if crs is not None and getattr(crs, "to_epsg", lambda: 4326)() != 4326:
            raise ZonesError("these shapes aren't in degrees of longitude and latitude: give source.to_crs(4326)")
        source = source.__geo_interface__
    elif not isinstance(source, dict):
        with sys.stdin if source == "-" else open(source, encoding="utf-8") as f:
            source = json.load(f)
    if not isinstance(source, dict) or "type" not in source:
        raise ZonesError("this isn't GeoJSON")
    crs = str(((source.get("crs") or {}).get("properties") or {}).get("name", "CRS84"))
    if not crs.endswith(("CRS84", ":4326")):
        raise ZonesError(f"the file is in {crs}, not in WGS 84. Convert it first, for example with ogr2ogr -t_srs EPSG:4326")
    return source


def read(source: Any, id: str | None = None, name: str | None = None, tolerance: float = 0.01, dateline: bool = False,
         even_odd: bool = False) -> tuple[list[tuple[str, str, list]], list[str]]:
    """The zones in `source` (the path of a GeoJSON file, such a dict, or a GeoDataFrame) for encode(), and what should be said about them."""
    if not tolerance > 0.0:
        raise ZonesError("the tolerance must be above 0 meters")
    source = _load(source)
    features = source["features"] if source["type"] == "FeatureCollection" else [source]
    zones: dict[str, tuple[str, list]] = {}
    notes, repeated, added = [], {}, 0
    for number, feature in enumerate(features, 1):
        where = f"feature {number}"
        properties = feature.get("properties") or {}
        for prop in (id, name):
            if prop is not None and prop not in properties:
                raise ZonesError(f"{where} has no property {prop!r}, only {', '.join(map(repr, properties)) or 'none'}")
        zone_id = _text(properties[id] if id is not None else feature.get("id", number), where, "id", 1, MOST_ID)
        where += f" ({zone_id})" if zone_id != str(number) else ""
        zone_name = _text(properties[name] if name is not None else None, where, "name", 0, MOST_NAME)
        if zone_id in zones:
            repeated[zone_id] = repeated.get(zone_id, 1) + 1
            if zones[zone_id][0] != zone_name:
                raise ZonesError(f"{where} is named {zone_name!r}, but an earlier feature with this id is {zones[zone_id][0]!r}")
        shape = zones.setdefault(zone_id, (zone_name, []))[1]
        geometry = feature.get("geometry") if feature["type"] == "Feature" else feature
        for polygon in _polygons_of(geometry, where):
            rings = _together([ring for ring in (_ring_of(positions, where, dateline) for positions in polygon) if len(ring) > 2])
            place = None if even_odd or not rings else _crossing(rings)
            if place is not None:
                raise ZonesError(f"{where} crosses itself near {place[0]:.6f}, {place[1]:.6f}. Repair it (ST_MakeValid, make_valid), or take what "
                                 "an odd number of its edges encloses with --even-odd")
            for part in _parts(rings) if rings else ():
                more = [_straight(ring, tolerance) for ring in part]
                added += sum(map(len, more)) - sum(map(len, part))
                cells = [ring for ring in map(_on_grid, more) if len(ring) > 2 and not _is_line(ring)]
                if cells:
                    shape.append(cells)
        if not shape:
            notes.append(f"{where} has no area")
    if not 1 <= len(zones) <= MOST_ZONES:
        raise ZonesError(f"there are {len(zones):,} zones, and a zones file has 1 to {MOST_ZONES:,}")
    if repeated:
        notes.append("features with the same id became one zone: " + ", ".join(f"{k} ({n})" for k, n in repeated.items()))
    if added:
        notes.append(f"{added:,} corners added to long edges, so that these are straight in degrees within {tolerance:g} m")
    return [(zone_id, zone_name, shape) for zone_id, (zone_name, shape) in zones.items()], notes


def write(path: str | os.PathLike, source: Any, **options: Any) -> list[str]:
    """Writes the zones in `source` as a .gpzone. The options are those of read(). Returns what should be said about them."""
    path = os.fspath(path)
    zones, notes = read(source, **options)
    data = encode(zones)
    fd, temporary = tempfile.mkstemp(dir=os.path.dirname(path) or ".", prefix=".gpstiles-zones-")
    try:
        with open(fd, "wb") as f:
            f.write(data)
        umask = os.umask(0)
        os.umask(umask)
        os.chmod(temporary, 0o666 & ~umask)
        os.replace(temporary, path)
    except BaseException:
        os.unlink(temporary)
        raise
    polygons = [p for _, _, shape in zones for p in shape]
    return [f"{path}: {len(zones):,} zones, {len(polygons):,} polygons, {sum(len(r) for p in polygons for r in p):,} corners, "
            f"{len(data):,} bytes", *notes]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m gpstiles.zones", description="Turns areas in GeoJSON into a zones file for `gpstiles zones`.")
    parser.add_argument("geojson", help="a GeoJSON file in degrees of longitude and latitude, or - for the standard input")
    parser.add_argument("output", help="the zones file to write, NAME.gpzone")
    parser.add_argument("--id", metavar="PROPERTY", help="what tells the zones apart (else: a feature's id, or its number). Features with the same id are one zone")
    parser.add_argument("--name", metavar="PROPERTY", help="what people call them")
    parser.add_argument("--tolerance", type=float, default=0.01, metavar="METERS", help="how far an edge may be from a straight line in degrees (%(default)s)")
    parser.add_argument("--dateline", action="store_true", help="edges longer than 180 degrees go the short way, across the 180th meridian")
    parser.add_argument("--even-odd", action="store_true", help="take polygons that cross themselves: inside is what an odd number of edges encloses")
    args = parser.parse_args(argv)
    try:
        notes = write(args.output, args.geojson, id=args.id, name=args.name, tolerance=args.tolerance, dateline=args.dateline,
                      even_odd=args.even_odd)
    except (OSError, AttributeError, KeyError, IndexError, RecursionError, TypeError, ValueError) as error:
        broken = not isinstance(error, (OSError, ValueError))
        print(f"gpstiles.zones: {'this GeoJSON is broken: ' * broken}{error!r}" if broken else f"gpstiles.zones: {error}", file=sys.stderr)
        return 1
    print("\n".join(notes))
    return 0


if __name__ == "__main__":
    sys.exit(main())

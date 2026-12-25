"""For step-48.sh: does python/src/gpstiles/zones.py make the zones that are meant? Random points, half of them within 40 m of a border, lie in the same
random zones for shapely, which has the zones in degrees, and in the shapes that the tool made of them for the map's grid. Arguments: [SEED]"""
import json, math, pathlib, random, sys

import numpy as np
import shapely
from shapely.geometry import Polygon, mapping, shape

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / d) for d in ("python/src/gpstiles", "tools")]
import format_ref  # noqa: E402
import zones as tool  # noqa: E402

EDGE = 85.05  # the map ends a little beyond


def on_the_grid(polygons):
    """A zone of a .gpzone as one shape in the grid's units: in each polygon an odd number of rings around a place is inside."""
    out = []
    for rings in polygons:
        part = Polygon()
        for ring in rings:
            part = shapely.symmetric_difference(part, shapely.make_valid(Polygon(ring)))
        out.append(part)
    return shapely.unary_union(out) if out else Polygon()


def wrapped(geometry):
    """The same place with longitudes from -180 to 180, as files have it: a ring over the 180th meridian jumps from one end to the other."""
    turn = lambda ring: [[(lon + 180) % 360 - 180, lat] for lon, lat in ring]
    return {**geometry, "coordinates": [turn(ring) for ring in geometry["coordinates"]] if geometry["type"] == "Polygon" else [[turn(ring) for ring in polygon] for polygon in geometry["coordinates"]]}


def check(rng, shapes, given=lambda geometry: geometry, n=4000, **options):
    """-> how many points were compared, and how many of them lie within a meter of a border"""
    features = [{"type": "Feature", "properties": {"nr": i}, "geometry": given(json.loads(json.dumps(mapping(s))))} for i, s in enumerate(shapes)]
    made = format_ref.decode_zones(tool.encode(tool.read({"type": "FeatureCollection", "features": features}, id="nr", **options)[0]))
    assert made["zone_ids"] == [str(i) for i in range(len(shapes))]
    compared = near = 0
    for i, (zone, polygons) in enumerate(zip(shapes, made["shapes"])):
        west, south, east, north = zone.bounds
        south, north = max(south, -EDGE), min(north, EDGE)
        if south >= north:  # beyond the map's end
            assert polygons == [] or max(abs(south), abs(north)) < EDGE + 0.0013, i
            continue
        lon = rng.uniform(west - 0.1 * (east - west), east + 0.1 * (east - west), n)
        lat = rng.uniform(south - 0.1 * (north - south), north + 0.1 * (north - south), n)
        border = zone.boundary
        places = shapely.line_interpolate_point(border, rng.uniform(0, border.length, n // 2))
        away, turn = 10 ** rng.uniform(-7, -3.4, n // 2), rng.uniform(0, 2 * math.pi, n // 2)
        lon[: n // 2], lat[: n // 2] = shapely.get_x(places) + away * np.cos(turn), shapely.get_y(places) + away * np.sin(turn)
        lat = np.clip(lat, -EDGE, EDGE)
        copies = [shapely.points(lon + turns, lat) for turns in (-360.0, 0.0, 360.0)]
        right = np.any([shapely.covers(zone, c) for c in copies], axis=0)
        distance = np.min([shapely.distance(border, c) for c in copies], axis=0)
        cells = np.array([tool._cell(float(a), float(b)) for a, b in zip((lon + 180.0) % 360.0 - 180.0, lat)])
        got = shapely.covers(on_the_grid(polygons), shapely.points(cells))
        # Within 3 cm of a border both are right: a cell is 9 mm wide, and a corner that the tool adds on a long edge lies up to 10 mm beside it.
        sure = distance > 3.0e-7 / np.maximum(np.cos(np.radians(lat)), 0.05)
        wrong = np.flatnonzero((right != got) & sure)
        assert not len(wrong), f"zone {i}: {lon[wrong[0]]}, {lat[wrong[0]]} is {'in' if right[wrong[0]] else 'outside'}, {distance[wrong[0]]} degrees from its border; {len(wrong)} such points"
        compared, near = compared + int(sure.sum()), near + int((sure & (distance < 1e-5)).sum())
    return compared, near


def blob(rng, lon, lat, width, height, corners, holes):
    """A shape with holes, which may also have several parts"""
    turns = sorted(rng.uniform(0, 2 * math.pi) for _ in range(corners))
    out = shapely.make_valid(Polygon([(lon + width * r * math.cos(a), lat + height * r * math.sin(a)) for a, r in ((a, rng.uniform(0.35, 1)) for a in turns)]))
    out = max(shapely.get_parts(out), key=lambda part: part.area)
    for _ in range(holes):
        hole = shapely.affinity.translate(shapely.affinity.scale(out, 0.25, 0.25), rng.uniform(-0.2, 0.2) * width, rng.uniform(-0.2, 0.2) * height)
        out = out.difference(hole)
    return out


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    rng, dots = random.Random(seed), np.random.default_rng(seed)
    side = lambda a, b: rng.choice([-1, 1]) * rng.uniform(a, b)
    over = [blob(rng, side(170, 190), rng.uniform(-60, 60), 15, 12, rng.randint(3, 60), rng.randint(0, 3)) for _ in range(60)]
    box = lambda west, south, east, north: Polygon([(west, south), (east, south), (east, north), (west, north)])
    end = 85.05112877980659
    parts = {
        "small ones": check(dots, [blob(rng, rng.uniform(-179, 179), rng.uniform(-80, 80), 0.05, 0.03, rng.randint(3, 40), rng.randint(0, 3)) for _ in range(60)]),
        "long edges": check(dots, [blob(rng, rng.uniform(-120, 120), rng.uniform(-50, 50), 50, 30, rng.randint(3, 9), rng.randint(0, 2)) for _ in range(60)]),
        "over 180°": check(dots, over),
        "from 180° to −180°": check(dots, over, wrapped, dateline=True),
        "over the map's ends": check(dots, [blob(rng, rng.uniform(-100, 100), side(78, 88), 30, 2, rng.randint(4, 30), rng.randint(0, 2)) for _ in range(60)]),
        "the whole world": check(dots, [box(-180, -90, 180, 90), box(-180, -end, 180, end), box(170, 10, 180, 20)]),
    }
    official = ROOT / "data/raw/nyc-zones/taxi_zones.geojson"
    if official.exists():
        parts["New York's"] = check(dots, [shape(f["geometry"]) for f in json.loads(official.read_text())["features"][::4]], n=1000)
    assert all(near > 100 for name, (_, near) in parts.items() if name != "the whole world"), parts
    print(f"zones.py: {sum(n for n, _ in parts.values()):,} random points, {sum(near for _, near in parts.values()):,} of them within a meter of a border, lie in the same zones for "
          f"shapely {shapely.__version__} ({', '.join(parts)})")


if __name__ == "__main__":
    main()

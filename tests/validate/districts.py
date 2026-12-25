"""districts.py POINTS.pts OUT.geojson: 200 made-up districts of a city, for step-48.sh, laid through its points so that many lie exactly on borders and
corners. 100 blocks share borders and corners with their neighbors; half of these run straight north and east. 20 of the blocks have a hole, and
another district fills it. 30 districts have several parts, and 50 have up to 400 corners. The last 80 lie across everything else."""
import json, math, mmap, pathlib, random, struct, sys

CENTER, SIZE, N = (116.40, 39.91), (0.36, 0.28), 10  # Beijing, within its fourth ring road or so
WORLD = 2 ** 32


def degrees(code):
    """The middle of a point's world unit: the tool finds the same unit again."""
    x, y = (sum((code >> (2 * i + odd) & 1) << i for i in range(32)) for odd in (0, 1))
    return (x + 0.5) / WORLD * 360 - 180, math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * (y + 0.5) / WORLD))))


def star(rng, lon, lat, corners, size):
    """Its corners go around the middle, so it doesn't cross itself."""
    ring = []
    for i in range(corners):
        a, r = (i + rng.uniform(0.26, 0.74)) / corners * 2 * math.pi, size * rng.uniform(0.5, 1)
        ring.append((lon + r * math.cos(a), lat + 0.77 * r * math.sin(a)))
    return ring


def main(points, out):
    rng = random.Random(48)
    with open(points, "rb") as f:
        data = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        count = struct.unpack_from("<Q", data, 16)[0]
        places = [degrees(struct.unpack_from("<Q", data, 36 + 16 * rng.randrange(count))[0]) for _ in range(40_000)]
    west, south, dx, dy = CENTER[0] - SIZE[0] / 2, CENTER[1] - SIZE[1] / 2, SIZE[0] / N, SIZE[1] / N
    near = {}  # for each corner of the blocks a point nearby
    for lon, lat in places:
        i, j = round((lon - west) / dx), round((lat - south) / dy)
        far = max(abs((lon - west) / dx - i), abs((lat - south) / dy - j))
        if 0 <= i <= N and 0 <= j <= N and far < 0.3:
            near.setdefault((i, j), (lon, lat))
    corner = {}
    for i in range(N + 1):
        for j in range(N + 1):
            lon, lat = near.get((i, j), (west + i * dx, south + j * dy))
            corner[i, j] = (near[i, 0][0] if i <= N // 2 and (i, 0) in near else lon, near[0, j][1] if i <= N // 2 and (0, j) in near else lat)
    shapes = []
    parks = set(rng.sample(range(N * N), 20))
    for k in range(N * N):
        i, j = k % N, k // N
        ring = [corner[i, j], corner[i + 1, j], corner[i + 1, j + 1], corner[i, j + 1]]
        shapes.append([[ring]])
        if k in parks:
            middle = [sum(p[d] for p in ring) / 4 for d in (0, 1)]
            hole = star(rng, *middle, rng.randrange(4, 60), 0.15 * min(dx, dy))
            shapes[-1][0].append(hole)
            shapes.append([[hole]])
    spot = lambda: rng.choice(places)
    for _ in range(30):  # parts that lie apart from each other: side by side
        lon, lat = spot()
        parts = rng.randrange(2, 7)
        shapes.append([[star(rng, lon + 0.05 * p, lat, rng.randrange(3, 40), 0.024)] for p in range(parts)])
    for _ in range(50):
        shapes.append([[star(rng, *spot(), rng.randrange(3, 401), 10 ** rng.uniform(-2.5, -1))]])
    features = [{"type": "Feature", "properties": {"id": i, "name": f"District {i}"},
                 "geometry": {"type": "MultiPolygon", "coordinates": [[[*ring, ring[0]] for ring in rings] for rings in shape]}} for i, shape in enumerate(shapes, 1)]
    pathlib.Path(out).write_text(json.dumps({"type": "FeatureCollection", "features": features}))


main(*sys.argv[1:])

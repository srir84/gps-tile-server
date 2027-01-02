#!/usr/bin/env python3
"""make_data.py FOLDER GPSTILES: the files for contract.c and unload.c, and their points as text, so that the answers those
programs compare with are their own (step 43)."""
import argparse
import csv
from pathlib import Path
import random
import struct
import subprocess
import tempfile
from urllib.parse import quote

# What a ship can be; "" is nothing. Some names need care in a condition.
KINDS = ["", "", "Cargo", "Tanker", "Cargo ship", "a, b", "Tug; 50% off", "F\u00e4hre", "x:y", "0..5", "any", "none", " ", "z" * 200]


def generate(folder, program):
    rng = random.Random(0x475053)
    total = 0

    def run(*args):
        subprocess.run([program, *args], cwd=folder, check=True,
                       stdout=subprocess.DEVNULL)

    def build(name, points, *options, timed=True):
        nonlocal total
        total += len(points)
        assert total <= 50000
        record = struct.Struct("<ddq" if timed else "<dd")
        with (folder / (name + ".raw")).open("wb") as raw, (
                folder / (name + ".txt")).open("w", encoding="ascii") as text:
            for lon, lat, t in points:
                assert (lon, lat) != (0, 0)
                raw.write(record.pack(lon, lat, t) if timed else record.pack(lon, lat))
                print(lon, lat, t if timed else 0, file=text)
        run("import", "--strict", "--raw", str(record.size), "-o", name + ".pts", name + ".raw")
        run("build", "--tmp", ".", *options, "-o", name + ".gpt2", name + ".pts")

    def cloud(n, start):
        return [(rng.uniform(-180, 180), rng.uniform(-85, 85),
                 start + rng.randrange(60000)) for _ in range(n)]

    edges = [(x, y, i * 10 + j)
             for i, x in enumerate((-180, -179.99999999, -90, -45, 0, 45, 90, 179.99999999, 180))
             for j, y in enumerate((-85.0511, -45, -1e-8, 0, 1e-8, 45, 85.0511))
             if x or y]
    # Exactly 100 rows allow quantile ranks close to integral products.
    tiny = edges + [(45, 0, 42)] * (100 - len(edges))
    build("tiny", tiny, "--time-step", "1")
    build("empty", [])
    build("plain", edges + cloud(800, 0), timed=False)
    run("build", "--format", "v1", "-o", "older.gpt", "plain.pts")
    build("rounded", [(10, 10, t) for t in (-119, -61, -60, -59, -1, 0, 1, 59, 60, 61, 119, 120)]
          + cloud(700, 0), "--grid", "-119:60")
    run("build", "--time-step", "60", "-o", "unanchored.gpt2", "rounded.pts")
    run("build", "--grid", "-119:60", "--seconds", "-o", "exact.gpt2", "rounded.pts")
    # A dense region extending over several batches, plus scattered global data.
    dense = [(45 + (i % 31) * 1e-7, (i % 43) * 1e-7, i % 300) for i in range(9500)]
    build("world", tiny + dense + [(45, 0, 42)] * 3000 + cloud(21500, 0),
          "--time-step", "1")

    # Keep successive versions beside their immutable segments. The C test
    # publishes each version by rename, without needing a CLI at test time.
    manifest = "series.gpsm"
    for i, slot in enumerate((-80000, -1, 0, 1, 4, 13, 100, 80000)):
        name = f"part{i}"
        start = slot * 65536
        build(name, cloud(900, start) + [(45, 0, start), (-90, 45, start + 65535)],
              "--grid", "0:1", "--slot", str(slot))
        run("manifest", "add", manifest, name + ".gpt2")
        if i in (0, 6):
            (folder / ("first.gpsm" if i == 0 else "seven.gpsm")).write_bytes(
                (folder / manifest).read_bytes())
        if i == 6:
            before = set(folder.glob("*.gpt2"))
            run("merge", "--rollup", manifest)
            rollup, = set(folder.glob("*.gpt2")) - before
            (folder / "rollup.gpt2").write_bytes(rollup.read_bytes())  # for its size
            (folder / "rolled.gpsm").write_bytes((folder / manifest).read_bytes())
    # Ships with a speed, a kind and a depth: three segments, each of which lacks other kinds; all in one file that knows the
    # seconds and has the points by time, too; in two that only know steps of ten minutes, one of them with the points by time, too;
    # and in segments with steps of 512 seconds, so that no two of them have points of the same step.
    berths = [(rng.uniform(-180, 180), rng.uniform(-85, 85)) for _ in range(20)]
    parts = [f"ships{i}" for i in range(3)]
    for i, name in enumerate(parts):
        total += 900
        assert total <= 50000
        kinds = [kind for k, kind in enumerate(KINDS) if k < 2 or k % 4 != i]
        with (folder / (name + ".csv")).open("w", encoding="utf-8", newline="") as table, (
                folder / (name + ".txt")).open("w", encoding="ascii") as text:
            rows = csv.writer(table)
            rows.writerow(["lon", "lat", "time", "kind", "speed", "depth"])
            for _ in range(900):
                lon, lat = rng.choice(berths) if rng.random() < .6 else (rng.uniform(-60, 60), rng.uniform(-60, 60))
                t = (5, 6, 9)[i] * 65536 + (rng.randrange(120) if rng.random() < .3 else rng.randrange(65536))
                kind = rng.choice(kinds)
                speed = rng.choice(["", "0.0", f"{rng.uniform(-5, 102.2):.1f}", f"{rng.gauss(12, 3):.1f}"])
                depth = rng.choice(["", str(rng.randint(-500, 500)), str(rng.randint(-20, 5))])
                rows.writerow([repr(lon), repr(lat), t, kind, speed, depth])
                # As a condition has a name: %XX for all that isn't a letter or a digit, and "any" would be any of them.
                said = "%61ny" if kind == "any" else quote(kind, safe="").replace(".", "%2E")
                print(lon, lat, t, round(float(speed) * 10) if speed else "-", said or "-", depth or "-", file=text)
        run("import", "--strict", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "speed=speed:1:-5..102.2",
            "--category", "kind=kind", "--value", "depth=depth:0:-500..500", "-o", name + ".pts", name + ".csv")
        run("build", "--grid", "0:1", "-o", name + ".gpt2", name + ".pts")
        run("manifest", "add", "ships.gpsm", name + ".gpt2")
        run("build", "--grid", "-512:512", *(["--by-time"] if i == 1 else []), "-o", f"slow{i}.gpt2", name + ".pts")
        run("manifest", "add", "slow.gpsm", f"slow{i}.gpt2")
    run("merge", "--rollup", "ships.gpsm")
    run("build", "--time-step", "60", "--seconds", "--by-time", "-o", "cargo.gpt2", *(name + ".pts" for name in parts))
    run("build", "--time-step", "600", "-o", "slow.gpt2", *(name + ".pts" for name in parts))
    run("build", "--time-step", "600", "--by-time", "-o", "slowly.gpt2", *(name + ".pts" for name in parts))
    # And as tracks, kind by kind: in one file, and in three segments.
    run("build", "--time-step", "60", "--tracks", "kind", "-o", "tracks.gpt2", *(name + ".pts" for name in parts))
    for i, name in enumerate(parts):
        run("build", "--grid", "0:1", "--tracks", "kind", *(["--by-time"] if i == 1 else []), "-o", f"track{i}.gpt2", name + ".pts")
        run("manifest", "add", "tracks.gpsm", f"track{i}.gpt2")
    print(f"Generated {total} source points")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("gpstiles", type=Path)
    args = parser.parse_args()
    args.folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.folder) as temp:
        stage = Path(temp)
        generate(stage, args.gpstiles.resolve())
        for path in stage.iterdir():
            path.replace(args.folder / path.name)


if __name__ == "__main__":
    main()

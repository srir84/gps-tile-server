#!/usr/bin/env python3
"""step51.py: which ships were there, and where did they go? How long gpstiles serve takes to say so.

  python3 bench/step50.py ships --tracks ...     makes the files: all positions of five months, with each ship's number, and the ships' tracks
  python3 bench/step51.py --data FILE.gpt2 --gpstiles PROGRAM --out FILE.json [--each 100]

The places and days are those of step50.py. The ships are drawn by lot from all that left 1,000 points or more. Only times are measured here. That the answers are right is what
tests/validate/step-51.sh is for.
"""
import argparse, json, pathlib, random, sys

from step50 import ROOT, WINDOWS, Served, boxes, tiles, where


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--gpstiles", type=pathlib.Path, default=ROOT / "build/gpstiles")
    p.add_argument("--data", type=pathlib.Path, required=True)
    p.add_argument("--out", type=pathlib.Path)
    p.add_argument("--each", type=int, default=100, help="boxes of each size, and ships")
    p.add_argument("--cache-mib", type=int, default=64)
    args = p.parse_args()
    with Served(args) as served:
        ships = json.loads(served.get(served.path("values", by="ship", limit=65536))[1])
        served.result["ships"] = ships["different"]
        known = [g["name"] for g in ships["groups"] if g["name"] and g["points"] >= 1000]
        some = random.Random(51).sample(known, args.each)
        track = dict(order="track", include_time=1, include_values=1)
        served.ask("one ship, five months, average speed", [served.path("values", of="speed", where=f"ship:{ship}") for ship in some])
        served.ask("one ship, five months, points for each day", [served.path("values", every=86400, where=f"ship:{ship}") for ship in some])
        served.ask("one ship, five months, its track, a point in 10 minutes", [served.path("export.csv", where=f"ship:{ship}", every=600, **track) for ship in some])
        served.ask("one ship, five months, its track, every point", [served.path("export.csv", where=f"ship:{ship}", **track) for ship in some])
        for place, there in boxes(args.each).items():
            served.ask(f"{place}, from 12:03:17 to 12:04:43, points", [served.path("count", bbox=where(q, "one day")["bbox"], t0=day + 43397, t1=day + 43483)
                                                                    for q in there for day in [q["gpstiles_t0"] // 86400 * 86400]])
            for window in WINDOWS:
                span = 3600 if window == "one day" else 86400
                for kind, more in {"different ships": {"of": "ship"}, "different tankers": {"of": "ship", "where": "type:Tanker"}, "different ships for each type": {"of": "ship", "by": "type"},
                                   f"different ships for each {'hour' if span == 3600 else 'day'}": {"of": "ship", "every": span},
                                   "the 10 ships with the most points": {"by": "ship", "limit": 10}, "the 100 ships with the most points": {"by": "ship", "limit": 100}}.items():
                    served.ask(f"{place}, {window}, {kind}", [served.path("values", **where(q, window), **more) for q in there])
        tiles(served, "ship", args.each)
        served.write(args.out)


if __name__ == "__main__":
    sys.exit(main())

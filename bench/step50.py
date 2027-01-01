#!/usr/bin/env python3
"""step50.py: how fast were the ships there, and how long does gpstiles serve take to say so?

  ships --raw FOLDER --work FOLDER --gpstiles PROGRAM
          makes FOLDER/ships.gpt2 and ships-by-time.gpt2 from NOAA's raw archives (AIS_*.zip): each position with its speed, and the length, type
          and status of its ship. 40 GB of disk for 1.2 billion positions, 28 GB of it only for a while.
  serve --data FILE.gpt2 --gpstiles PROGRAM --out FILE.json [--each 100]
          asks over HTTP, one question after the other: an average, one of some ships only, one for each type, one for each hour or day, and the
          averages of a map tile's pixels.

The places are the boxes of step 47's race (results/step47/queries_ais.json), drawn by chance from where ships were: a hundred of about 6 x 5
degrees ("region"), of 0.8 x 0.6 ("city") and of 0.1 x 0.07 ("quarter"). Each is asked for one day, which was drawn, too, and for all five months.
Only times are measured here. That the answers are right is what tests/validate/step-50.sh is for.
"""
import argparse, http.client, json, pathlib, platform, subprocess, sys, time, urllib.parse
from concurrent.futures import ThreadPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parent.parent
SCALES = {"wide_1d": "region", "city_1d": "city", "local_1d": "quarter"}
TANKERS = "type:Tanker;speed:0.5.."

# NOAA's numbers for the types of ships (AIS codes, and its own ones above 1000), and the 16 states of the AIS standard, ITU-R M.1371.
SHIPS = r"""
BEGIN { FS = OFS = ","; print "lon,lat,time,speed,length,type,status"
    split("Under way,At anchor,Not under command,Restricted manoeuvrability,Constrained by draught,Moored,Aground,Fishing,Under sail," \
          "Reserved 9,Reserved 10,Towing astern,Pushing or towing alongside,Reserved 13,AIS-SART", state, ",") }
NR == 1 { next }
NF != 17 { print "?", "?", "?", "", "", "", ""; next }  # a field too many: import counts it as malformed
{   v = $11 + 0; type = $11 == "" || v == 0 ? "" : "Other"
    if ((v >= 70 && v <= 79) || v == 1003 || v == 1004 || v == 1016) type = "Cargo"
    else if ((v >= 80 && v <= 89) || v == 1017 || v == 1024) type = "Tanker"
    else if (v == 30 || v == 1001 || v == 1002) type = "Fishing"
    else if ((v >= 60 && v <= 69) || (v >= 1012 && v <= 1015)) type = "Passenger"
    else if (v == 36 || v == 37 || v == 1019) type = "Pleasure craft"
    else if (v == 21 || v == 22 || v == 31 || v == 32 || v == 52 || v == 1023 || v == 1025) type = "Tug"
    else if (v == 35 || v == 1021) type = "Military"
    print $4, $3, $2, $5, $13, type, ($12 == "" ? "" : state[$12 + 1]) }
"""


DAY = """set -o pipefail
unzip -p "$1" | LC_ALL=C awk -f "$2" | "$3" import --lon-col lon --lat-col lat --time-col time --value speed=speed:1:0..102.2 \\
    --value length=length:0:0..500 --category type=type --category status=status -o "$4" /dev/stdin"""


def ships(args):
    args.work.mkdir(parents=True, exist_ok=True)
    rules = args.work / "ships.awk"
    rules.write_text(SHIPS)
    days = sorted(args.raw.glob("AIS_*.zip"))
    assert days, f"no AIS_*.zip in {args.raw}"

    def read(day):
        points = args.work / f"{day.stem}.pts"
        subprocess.run(["bash", "-c", DAY, "day", day, rules, args.gpstiles, points], check=True, stdout=subprocess.DEVNULL)
        return points

    with ThreadPoolExecutor(args.jobs) as pool:
        points = list(pool.map(read, days))
    for name, options in (("ships.gpt2", []), ("ships-by-time.gpt2", ["--by-time"])):
        subprocess.run([args.gpstiles, "build", "--mem", "4G", "--time-step", "300", *options, "-o", args.work / name, *points], check=True)
    for path in points:
        path.unlink()


def quick(ms):
    ms = sorted(ms)
    return {"questions": len(ms), "p50_ms": round(ms[len(ms) // 2], 3), "p95_ms": round(ms[min(len(ms) - 1, len(ms) * 95 // 100)], 3), "max_ms": round(ms[-1], 3)}


def serve(args):
    race = json.loads((ROOT / "bench/results/step47/queries_ais.json").read_text())
    program = subprocess.Popen([args.gpstiles, "serve", "--port", "0", "--cache-mib", str(args.cache_mib), args.data], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        line = http.client.HTTPConnection("127.0.0.1", int(program.stdout.readline().rsplit(":", 1)[1].split("/")[0]), timeout=120)

        def get(path):
            for again in (False, True):
                try:
                    start = time.perf_counter()
                    line.request("GET", path)
                    answer = line.getresponse()
                    body = answer.read()
                    return answer.status, body, 1e3 * (time.perf_counter() - start)
                except (http.client.RemoteDisconnected, ConnectionError):  # after 100 questions, or 2 seconds without one
                    line.close()
                    assert not again, path

        about = json.loads(get("/api/datasets")[1])["datasets"][0]
        version = subprocess.run([args.gpstiles, "--version"], capture_output=True, text=True).stdout.split()[1]
        result = {"program": f"gpstiles {version}", "machine": f"{platform.system()} {platform.machine()}", "points": about["points"], "bytes": args.data.stat().st_size,
                  "by_time": bool(about["storage"].get("by_time_bytes")), "cache_mib": args.cache_mib, "classes": {}}
        for scale, place in SCALES.items():
            boxes = [q for q in race["queries"] if q["class"] == scale][: args.each]
            for window in ("one day", "five months"):
                kinds = {"points": {}, "average": {"of": "speed"}, "tankers under way": {"of": "speed", "where": TANKERS}, "for each type": {"of": "speed", "by": "type"},
                         "for each hour" if window == "one day" else "for each day": {"of": "speed", "every": 3600 if window == "one day" else 86400}}
                for kind, more in kinds.items():
                    took, refused = [], 0
                    for q in boxes:
                        ask = {"bbox": f"{q['west']},{q['south']},{q['east']},{q['north']}", **more}
                        if window == "one day":
                            ask |= {"t0": q["gpstiles_t0"], "t1": q["gpstiles_t1"]}
                        path = f"/api/datasets/{about['id']}/{'values' if more else 'count'}?{urllib.parse.urlencode(ask)}"
                        answers = [get(path) for _ in range(3)]  # the first one may find its pieces of the file outside of the program's cache
                        assert all(a[0] in (200, 422) for a in answers), (path, answers[0][:2])
                        refused += answers[0][0] == 422
                        if answers[0][0] == 200:
                            took.append(sorted(a[2] for a in answers)[1])
                    row = {**(quick(took) if took else {}), "refused": refused}
                    result["classes"][f"{place}, {window}, {kind}"] = row
                    print(f"{place:8s} {window:12s} {kind:18s} {row}", flush=True)
        for window in ("one day", "five months"):
            for z in (6, 9, 12):
                took = []
                for q in [q for name in SCALES for q in race["queries"] if q["class"] == name][:: max(1, 300 // args.each)]:
                    x, y = (q["x0"] + q["x1"]) // 2 >> 32 - z, (q["y0"] + q["y1"]) // 2 >> 32 - z
                    ask = {"of": "speed"} | ({"t0": q["gpstiles_t0"], "t1": q["gpstiles_t1"]} if window == "one day" else {})
                    answers = [get(f"/tiles/{about['id']}/{z}/{x}/{y}.counts?{urllib.parse.urlencode(ask)}") for _ in range(3)]
                    assert all(a[0] == 200 for a in answers), (z, x, y, answers[0][:2])
                    took.append(sorted(a[2] for a in answers)[1])
                result["classes"][f"map tile, zoom {z}, {window}, average"] = row = quick(took)
                print(f"map tile zoom {z:2d}  {window:12s} average {row}", flush=True)
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(result, indent=1) + "\n")
    finally:
        program.terminate()
        program.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = p.add_subparsers(dest="command", required=True)
    make, ask = commands.add_parser("ships"), commands.add_parser("serve")
    for c in (make, ask):
        c.add_argument("--gpstiles", type=pathlib.Path, default=ROOT / "build/gpstiles")
    make.add_argument("--raw", type=pathlib.Path, required=True)
    make.add_argument("--work", type=pathlib.Path, required=True)
    make.add_argument("--jobs", type=int, default=8)
    ask.add_argument("--data", type=pathlib.Path, required=True)
    ask.add_argument("--out", type=pathlib.Path)
    ask.add_argument("--each", type=int, default=100, help="boxes of each size")
    ask.add_argument("--cache-mib", type=int, default=64)
    args = p.parse_args()
    {"ships": ships, "serve": serve}[args.command](args)


if __name__ == "__main__":
    sys.exit(main())

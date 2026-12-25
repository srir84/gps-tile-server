#!/usr/bin/env python3
"""gen_race_chart.py: draws docs/images/race.svg from the committed results of step 47's race (bench/results/step47/race_*.json): for each kind of question
how long half of the answers took (dot) and 95 of 100 (end of the line). It also prints the small table for README.md and the numbers that the text
around it uses. With --check it fails if the picture, the table or one of these numbers isn't the one of the results."""
import argparse
import json
import math
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT, README = ROOT / "docs" / "images" / "race.svg", ROOT / "README.md"
CLASSES = {"wide_1d": "wide · 1 day", "wide_1h": "wide · 1 hour", "city_1d": "city · 1 day", "city_1h": "city · 1 hour",
           "local_1d": "local · 1 day", "local_1h": "local · 1 hour"}
PANELS = (("nyc", "New York's taxis, 668 million points"), ("ais", "Ships off the US, 1.2 billion points"))
ROWS = (("clickhouse", "#4f46e5", 5), ("place", "#9ca3af", 4), ("both", "#0d9488", 5))
LOW, HIGH = 0.1, 200.0  # ms


def measured(dataset):
    """{row: its runs that came to an end}"""
    runs = [r for r in json.loads((ROOT / f"bench/results/step47/race_{dataset}.json").read_text())["runs"] if r["status"] == "ok"]
    out = {"clickhouse": [r for r in runs if r["engine"].startswith("clickhouse")],
           "place": [r for r in runs if r["variant"].startswith("gpstiles, by place") and "time" not in r["variant"]],
           "both": [r for r in runs if r["variant"].startswith("gpstiles, by place and by time")]}
    assert out["clickhouse"] and len(out["place"]) >= 2 and len(out["both"]) >= 2, dataset
    return out


def took(runs, c, pick, phase="warm_ms"):
    return tuple(pick(r["held_out"]["by_class"][c][phase][p] for r in runs) for p in ("p50", "p95"))


def series(dataset):
    """{row: {class: (p50, p95)}}, warm. ClickHouse: for each class the best number that any of its tables has. gpstiles: the worse one of two runs."""
    return {name: {c: took(runs, c, min if name == "clickhouse" else max) for c in CLASSES} for name, runs in measured(dataset).items()}


def for_readme():
    """The table, and what README.md says around it."""
    rows = {"ClickHouse, the fastest table for this": [], "ClickHouse, sorted by time and by place": [], "`gpstiles`": [], "`gpstiles --by-time`": []}
    said = []
    for dataset, title in (("nyc", "New York's taxis"), ("ais", "the ships")):
        runs = measured(dataset)
        twice = [r for r in runs["clickhouse"] if "+place" in r["variant"]]
        once = [r for r in runs["clickhouse"] if r not in twice]
        for name, some, pick in zip(rows, (once, twice, runs["place"], runs["both"]), (min, min, max, max)):
            best = min(some, key=lambda r: r["held_out"]["by_class"]["city_1h"]["warm_ms"]["p50"])
            p50, p95 = took([best] if pick is min else some, "city_1h", pick)
            rows[name] += [f"{best['disk_bytes'] / 1e9:.1f} GB", f"{p50:.2f} / {p95:.2f} ms"]
        data = series(dataset)
        for i, share in ((0, "half of the answers"), (1, "95 of 100")):
            times = [data["clickhouse"][c][i] / data["both"][c][i] for c in CLASSES]
            said.append((f"{title}, {share}", f"{min(times):.1f} to {max(times):.1f}"))
    lines = ["| | New York's taxis: on disk | a city, one hour | Ships: on disk | a city, one hour |", "|---|---:|---:|---:|---:|"]
    lines += [f"| {name} | " + " | ".join(cells) + " |" for name, cells in rows.items()]
    return "\n".join(lines), said


def draw():
    wide, top, row, gap = 572, 142, 15, 19
    high = top + len(CLASSES) * (3 * row + gap) + 46
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="{high + 16}" viewBox="0 0 1200 {high + 16}" font-family="-apple-system, \'Segoe UI\', Helvetica, Arial, sans-serif">',
           "  <!-- Made by tools/gen_race_chart.py from bench/results/step47/race_*.json -->",
           f'  <rect width="1200" height="{high + 16}" rx="14" fill="#ffffff"/>',
           '  <text x="28" y="36" font-size="19" font-weight="700" fill="#111827">How many points are in this box, in this hour or on this day?</text>',
           '  <text x="28" y="56" font-size="12.5" fill="#4b5563">600 questions a dataset that neither side was tuned with, over HTTP, 4 GiB of memory, 4 processors. The dot: half of the answers took less. The end of the line: 95 of 100 did.</text>']
    x = 28
    for (_, color, r), text in zip(ROWS, ("ClickHouse: for each kind of question the best of its tables", "gpstiles, points by place only", "gpstiles build --by-time: the slower of two runs")):
        out.append(f'  <circle cx="{x + 6}" cy="78" r="{r}" fill="{color}"/>')
        out.append(f'  <text x="{x + 18}" y="82" font-size="12" font-weight="600" fill="#374151">{text}</text>')
        x += 46 + int(6.35 * len(text))
    for (dataset, title), left in zip(PANELS, (20, 608)):
        data, a, b = series(dataset), left + 116, left + wide - 118
        at = lambda ms: a + (b - a) * math.log(ms / LOW) / math.log(HIGH / LOW)
        out.append(f'  <rect x="{left}" y="96" width="{wide}" height="{high - 96}" rx="10" fill="#f9fafb" stroke="#e5e7eb" stroke-width="1.5"/>')
        out.append(f'  <text x="{left + 16}" y="121" font-size="14.5" font-weight="700" fill="#111827">{title}</text>')
        out.append(f'  <text x="{left + wide - 16}" y="121" font-size="11" fill="#4b5563" text-anchor="end">times as fast, half / 95 %</text>')
        for ms in (0.1, 1, 10, 100):
            out.append(f'  <line x1="{at(ms):.1f}" y1="{top - 8}" x2="{at(ms):.1f}" y2="{high - 30}" stroke="#e5e7eb" stroke-width="1"/>')
            out.append(f'  <text x="{at(ms):.1f}" y="{high - 13}" font-size="10.5" fill="#6b7280" text-anchor="middle">{ms:g} ms</text>')
        y = top
        for c, label in CLASSES.items():
            out.append(f'  <text x="{a - 12}" y="{y + row + 8}" font-size="12" font-weight="600" fill="#374151" text-anchor="end">{label}</text>')
            for k, (name, color, r) in enumerate(ROWS):
                p50, p95 = data[name][c]
                assert LOW <= p50 <= p95 <= HIGH, (dataset, name, c, p50, p95)
                mid = y + k * row + 4
                out.append(f'  <line x1="{at(p50):.1f}" y1="{mid}" x2="{at(p95):.1f}" y2="{mid}" stroke="{color}" stroke-width="2" stroke-linecap="round"/>')
                out.append(f'  <line x1="{at(p95):.1f}" y1="{mid - 4}" x2="{at(p95):.1f}" y2="{mid + 4}" stroke="{color}" stroke-width="2" stroke-linecap="round"/>')
                out.append(f'  <circle cx="{at(p50):.1f}" cy="{mid}" r="{r}" fill="{color}" stroke="#f9fafb" stroke-width="2" paint-order="stroke"/>')
            faster = " / ".join(f"{data['clickhouse'][c][i] / data['both'][c][i]:.1f}" for i in (0, 1))
            out.append(f'  <text x="{left + wide - 16}" y="{y + row + 8}" font-size="12.5" font-weight="700" fill="#111827" text-anchor="end">{faster}</text>')
            y += 3 * row + gap
    return "\n".join([*out, "</svg>"]) + "\n"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--check", action="store_true", help="fail if the picture or README.md don't fit the committed results")
    lines, said = for_readme()
    if p.parse_args().check:
        if not OUT.is_file() or OUT.read_text() != draw():
            sys.exit("docs/images/race.svg isn't the picture of bench/results/step47/race_*.json: run python3 tools/gen_race_chart.py")
        text = README.read_text()
        for what, words in (("the table of the race", lines), *said):
            if words not in text:
                sys.exit(f"README.md doesn't have {what}:\n{words}")
    else:
        OUT.write_text(draw())
        print(lines, *(f"{what}: {times} times as fast as ClickHouse" for what, times in said), sep="\n")


if __name__ == "__main__":
    main()

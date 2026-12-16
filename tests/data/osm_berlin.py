"""Independent box count for OSM Berlin (13.2,52.4,13.6,52.6) over data/build/osm-gps.gpt (DESIGN §13).
Scans every point in the smallest single tile enclosing the box with tests/oracle/box_rules.py and
gpt_rules.py (independent of src/area.c, though it reads the .gpt built by gpstiles)."""
import mmap
import pathlib
import struct
import sys

TESTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TESTS / "oracle"))
import box_rules  # noqa: E402
import gpt_rules  # noqa: E402


def main():
    gpt_path = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else TESTS.parent / "data" / "build" / "osm-gps.gpt"
    bbox = sys.argv[2] if len(sys.argv) > 2 else "13.2,52.4,13.6,52.6"
    box = box_rules.parse_bbox(bbox)
    assert box is not None, f"bad bbox: {bbox}"
    x0, y0, x1, y1 = box
    tz = tx = ty = 0
    for z in range(24, -1, -1):
        shift = 32 - z
        if (x0 >> shift) == (x1 >> shift) and (y0 >> shift) == (y1 >> shift):
            tz, tx, ty = z, x0 >> shift, y0 >> shift
            break
    low = gpt_rules.code_of(tx << (32 - tz), ty << (32 - tz))
    high = low | ((1 << (64 - 2 * tz)) - 1) if tz > 0 else (1 << 64) - 1

    with open(gpt_path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        n = struct.unpack_from("<Q", m, 16)[0]

        def code_at(i):
            return struct.unpack_from("<Q", m, 256 + 8 * i)[0]

        def lower_bound(val):
            lo, hi = 0, n
            while lo < hi:
                mid = (lo + hi) // 2
                if code_at(mid) < val:
                    lo = mid + 1
                else:
                    hi = mid
            return lo

        a = lower_bound(low)
        b = lower_bound(high + 1) if high < (1 << 64) - 1 else n
        view = memoryview(m)[256 + 8 * a : 256 + 8 * b].cast("Q")
        count = 0
        for c in view:
            x = gpt_rules.x_of(c)
            y = gpt_rules.y_of(c)
            if x0 <= x <= x1 and y0 <= y <= y1:
                count += 1
        del view
    print(f"tile={tz}/{tx}/{ty} scanned={b - a} bbox={bbox} count={count}")


if __name__ == "__main__":
    main()

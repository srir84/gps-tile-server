"""The examples' shared script (examples/gpstiles-counts.js), run in headless Chrome against a real server (step 42)."""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import browser  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[2]


def test_the_examples_cache_has_a_limit_in_bytes():
    """catches: the tile cache limited by number, so that 256 decoded tiles fill 128 MiB of the reader's browser; a tile used again thrown away first; bytes counted wrong when a tile is stored twice (step 42)"""
    if not browser.available():
        return "SKIPPED: no Chrome"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "p.csv").write_text("lon,lat\n-73.98,40.75\n2.35,48.86\n")
        for args in (["import", "--lon-col", "lon", "--lat-col", "lat", "-o", tmp / "p.pts", tmp / "p.csv"], ["build", "-o", tmp / "p.gpt2", tmp / "p.pts"]):
            subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], check=True, capture_output=True)
        server = subprocess.Popen([os.environ["GPSTILES_BIN"], "serve", "--port", "0", str(tmp / "p.gpt2")], stdout=subprocess.PIPE, text=True)
        try:
            port = re.search(r"127\.0\.0\.1:(\d+)", server.stdout.readline())[1]
            with browser.Browser(800, 600) as chrome:
                chrome.open(f"http://127.0.0.1:{port}/")
                chrome.js((ROOT / "examples/gpstiles-counts.js").read_text(encoding="utf-8") + ";0")
                chrome.js("""(async () => {
                    const url = (i) => `/tiles/p/9/${i}/200.counts`, cache = new GpstilesCounts.CountsTileCache(), seen = [];
                    for (let i = 0; i < 300; i++) {
                      await cache.fetch(url(i));
                      if (i >= 100) await cache.fetch(url(50));  // tile 50 stays in use
                      seen.push([cache.size(), cache.bytes]);
                    }
                    const kept = [...Array(300).keys()].filter((i) => cache.peek(url(i)));
                    const small = new GpstilesCounts.CountsTileCache(1000), tile = await small.fetch(url(1));
                    await Promise.all([cache.fetch(url(7)), cache.fetch(url(7))]);
                    window.told = {seen, kept, asked: cache.networkFetches, bytes: cache.bytes, size: cache.size(),
                                   small: [tile.grid.length, small.size(), small.bytes]};
                  })().catch((e) => { window.told = String(e); }), 0""")
                chrome.wait("window.told")
                told = chrome.js("window.told")
                assert isinstance(told, dict), told
                tile, limit = 65536 * 8, 64 << 20
                assert all(n * tile == b <= limit for n, b in told["seen"]) and told["seen"][-1] == [128, limit], told["seen"][-3:]
                assert told["kept"] == [50, *range(173, 300)], told["kept"]
                assert told["asked"] == 301 and told["size"] * tile == told["bytes"] == limit, json.dumps(told)[-300:]
                assert told["small"] == [65536, 0, 0], told["small"]  # a tile over the limit is handed out, but not kept
        finally:
            server.terminate()
            server.wait()
            server.stdout.close()

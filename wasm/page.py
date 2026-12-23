#!/usr/bin/env python3
"""page.py: writes the two pages of the browser reader into wasm/dist (`make wasm`): index.html, which opens files, and in it map.html, the
page of `gpstiles serve` (www/index.html), changed so that it works in any folder of a web server. `gpstiles serve` also says in an HTTP
header which scripts may run, and where things may come from. A web host doesn't, so here the pages say it themselves."""
import base64
import hashlib
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[1]
EVERYWHERE = "default-src 'none'; connect-src 'self'; base-uri 'none'; form-action 'none'"


def with_policy(html, script, style, rest):
    """Only the scripts and styles of the page's own folder may run, and those that are in the page now."""
    def written_here(tag):
        texts = re.findall(rf"<{tag}>(.*?)</{tag}>", html, re.S)
        return "".join(f" 'sha256-{base64.b64encode(hashlib.sha256(t.encode()).digest()).decode()}'" for t in texts)

    policy = f"{EVERYWHERE}; script-src {script}{written_here('script')}; style-src {style}{written_here('style')}; {rest}"
    first = '<meta charset="utf-8">\n'
    assert html.count(first) == 1
    return html.replace(first, f'{first}<meta http-equiv="Content-Security-Policy" content="{policy}">\n')


page = (ROOT / "wasm/index.html").read_text(encoding="utf-8")
page = with_policy(page, "'self' 'wasm-unsafe-eval'", "'self'", "img-src data:; worker-src 'self'; frame-src 'self'")

chart = (ROOT / "www/index.html").read_text(encoding="utf-8")
chart = re.sub(r'(href|src)="/', r'\1="', chart)
before = '<script src="app.js">'
assert chart.count(before) == 1
chart = chart.replace(before, f"<script>parent.mapStarts?.(window)</script>{before}")  # wasm/index.html helps it first
chart = with_policy(chart, "'self'", "'self'", "img-src 'self' data: blob: https://tile.openstreetmap.org; worker-src 'self'")

for name, text in (("index.html", page), ("map.html", chart)):
    (ROOT / "wasm/dist" / name).write_text(text, encoding="utf-8")

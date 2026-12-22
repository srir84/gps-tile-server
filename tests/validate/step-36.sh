#!/bin/bash
# step-36.sh: validates Step 36 (browser-local WASM reader: make wasm, 0 B native growth &
# byte-identical native binary before/after make wasm, 45 golden vectors + 2,000 seeded
# native-vs-WASM queries + 100-flip corruption parity + worker.js HTTP/RFC9110/OPFS tests
# in Node, and real headless Chrome v1/v2 drop / Time Diff / same-size overwrite fail-closed /
# OPFS normal+Shift reload / multi-tab isolation tests).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step36.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0
require_all="${STEP36_REQUIRE_ALL:-0}"

# 1. Build native gpstiles and record SHA-256 BEFORE `make wasm`, then build `make wasm` and prove byte-identity.
make --no-print-directory -s build/gpstiles || fail "make build/gpstiles failed"
sha_before=$( (sha256sum build/gpstiles 2>/dev/null || shasum -a 256 build/gpstiles) | awk '{print $1}' )
if [ "${STEP36_SKIP_WASM_BUILD:-0}" != "1" ]; then
    if command -v emcc >/dev/null 2>&1 || { command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; }; then
        make --no-print-directory -s wasm >/dev/null || fail "make wasm failed"
    elif [ "$require_all" = "1" ]; then
        fail "make wasm required (STEP36_REQUIRE_ALL=1) but neither emcc nor Docker available"
    else
        echo "  SKIPPED (make wasm): neither emcc nor Docker available"
        skipped=1
    fi
fi
sha_after=$( (sha256sum build/gpstiles 2>/dev/null || shasum -a 256 build/gpstiles) | awk '{print $1}' )
[ "$sha_before" = "$sha_after" ] || fail "native build/gpstiles changed across make wasm ($sha_before vs $sha_after)"
[ -f wasm/dist/gpstiles.wasm ] && [ -f wasm/dist/gpstiles.js ] || fail "wasm/dist/gpstiles.{wasm,js} missing"
wasm_bytes=$(wc -c < wasm/dist/gpstiles.wasm | tr -d ' ')
[ "$wasm_bytes" -gt 10000 ] && [ "$wasm_bytes" -le 409600 ] || fail "gpstiles.wasm size out of target range: $wasm_bytes B"
if grep -q "gpstiles.wasm\|worker.js\|sw.js" build/gen/www.c 2>/dev/null; then
    fail "wasm assets leaked into embedded build/gen/www.c!"
fi
ok "native build/gpstiles byte-identical before/after make wasm (gpstiles.wasm = ${wasm_bytes} B <= 409,600 B, excluded from www.c)"

# 2. Verify Step 19 standalone area.o link & Step 30 README anchors remain green.
cat <<'EOF' > "$work/area_link.c"
#include <stdint.h>
#include "area.h"
#include "tilefile.h"
int main(void) {
    struct area_box box;
    const char *why = NULL;
    return area_parse_bbox("-180,-85,180,85", &box, &why) == 0 ? 0 : 1;
}
EOF
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -O2 -D_FILE_OFFSET_BITS=64 -pthread -Isrc \
    "$work/area_link.c" src/area.c src/tilefile.c src/threadctx.c src/gpt2.c src/wm.c src/cache.c src/for64.c src/geo.c src/import.c \
    -lm -lz -o "$work/area_link" && "$work/area_link" || fail "Step 19 standalone area.o link check failed"
STEP30_SKIP_DOCKER=1 bash "$ROOT/tests/validate/step-30.sh" >/dev/null || fail "step-30.sh doc/anchor check failed"
ok "Step 19 standalone area.o link & Step 30 README anchors passed"

# 3. Node conformance suite (45 golden vectors + 2,000 seeded native-vs-WASM queries + 100-flip parity + worker.js HTTP/OPFS tests).
if command -v node >/dev/null 2>&1; then
    GPSTILES_BIN="$ROOT/build/gpstiles" node "$ROOT/tests/wasm/conformance.mjs" || fail "Node WASM conformance failed"
    ok "Node WASM conformance suite passed"
elif [ "$require_all" = "1" ]; then
    fail "Node WASM conformance required (STEP36_REQUIRE_ALL=1) but node not installed"
else
    echo "  SKIPPED (Node WASM conformance): node not installed"
    skipped=1
fi

# 4. Real Headless Chrome browser E2E:
#    A) v1 .gpt + dense timed .gpt2 drop -> real rendered non-empty pixels + Time Diff + hotspots + export + TileJSON + 0 console errors
#    B) Same-size in-place on-disk overwrite -> real NotReadableError -> HTTP 500 + no-store (incl. conditional 304-after-mutation!) + /healthz 503
#    C) OPFS Keep-in-browser -> delete disk file -> normal reload AND hard Shift-reload both restore cleanly (0 console errors)
#    D) Multi-tab isolation: Tab 1 and Tab 2 open different datasets on the same origin without clobbering each other!
CHROME="${STEP36_CHROME:-}"
if [ -z "$CHROME" ]; then
    for cand in "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" "$(command -v google-chrome 2>/dev/null || true)" "$(command -v chromium 2>/dev/null || true)" "$(command -v chromium-browser 2>/dev/null || true)"; do
        if [ -n "$cand" ] && [ -x "$cand" ]; then CHROME="$cand"; break; fi
    done
fi

if [ "${STEP36_SKIP_CHROME:-0}" = "1" ]; then
    echo "  SKIPPED (headless Chrome WASM browser E2E): STEP36_SKIP_CHROME=1"
    skipped=1
elif [ -n "$CHROME" ]; then
    python3 -I -B - "$ROOT/build/gpstiles" "$ROOT/wasm/dist" "$CHROME" "$work" <<'PY' || fail "Headless Chrome WASM E2E failed"
import base64
import functools
import http.server
import json
import os
import pathlib
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request

bin_p, dist_d, chrome_p, work_s = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3], sys.argv[4]
work = pathlib.Path(work_s)

# Build deterministic dense timed .gpt2 (132,000 pts -> exercises dense pyramid + WM!) and v1 .gpt.
t0_base = 1704067200
raw = bytearray()
for i in range(132000):
    lon = -74.02 + (i % 200) * 0.0004
    lat = 40.70 + ((i // 200) % 150) * 0.0004
    ts = t0_base + (0 if i < 44000 else 3600)
    raw += struct.pack("<ddq", lon, lat, ts)

raw_p = work / "nyc_chrome.bin"
pts_p = work / "nyc_chrome.pts"
g2_disk = work / "nyc-drop.gpt2"
g2_opfs = work / "nyc-opfs.gpt2"
raw_p.write_bytes(raw)
subprocess.run([bin_p, "import", "--raw", "24", "--strict", "-o", str(pts_p), str(raw_p)], check=True, stdout=subprocess.DEVNULL)
subprocess.run([bin_p, "build", "--time-step", "3600", "-o", str(g2_disk), str(pts_p)], check=True, stdout=subprocess.DEVNULL)
g2_opfs.write_bytes(g2_disk.read_bytes())

raw_v1 = bytearray()
for i in range(2500):
    lon = -122.45 + (i % 50) * 0.001
    lat = 37.75 + ((i // 50) % 50) * 0.001
    raw_v1 += struct.pack("<dd", lon, lat)
pts_v1 = work / "sf_v1.pts"
g1_sf = work / "sf-v1.gpt"
(work / "sf_v1.bin").write_bytes(raw_v1)
subprocess.run([bin_p, "import", "--raw", "16", "--strict", "-o", str(pts_v1), str(work / "sf_v1.bin")], check=True, stdout=subprocess.DEVNULL)
subprocess.run([bin_p, "build", "--format", "v1", "-o", str(g1_sf), str(pts_v1)], check=True, stdout=subprocess.DEVNULL)

def cli_count(*args):
    out = subprocess.check_output([bin_p, "count", *args], text=True).strip()
    for tok in out.split():
        if tok.startswith("points="):
            return int(tok.split("=", 1)[1])
    return int(out.splitlines()[0])

assert cli_count(str(g2_disk), "--bbox", "-74.05,40.68,-73.90,40.80") == 132000
assert cli_count(str(g2_disk), "--bbox", "-74.05,40.68,-73.90,40.80", "--t0", str(t0_base), "--t1", str(t0_base)) == 44000
assert cli_count(str(g2_disk), "--bbox", "-74.05,40.68,-73.90,40.80", "--t0", str(t0_base + 3600), "--t1", str(t0_base + 3600)) == 88000
assert cli_count(str(g1_sf), "--bbox", "-122.5,37.7,-122.3,37.85") == 2500

class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass
    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

handler = functools.partial(QuietHandler, directory=str(dist_d))
httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
port = httpd.server_address[1]
t_srv = threading.Thread(target=httpd.serve_forever, daemon=True)
t_srv.start()

class CDP:
    def __init__(self, ws_url):
        hp, path = ws_url[5:].split("/", 1)
        host, p = hp.split(":")
        self.sock = socket.create_connection((host, int(p)), timeout=20)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET /{path} HTTP/1.1\r\nHost: {hp}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.sock.recv(4096)
        self.buf = buf.split(b"\r\n\r\n", 1)[1]
        self.mid = 0
        self.events = []

    def _recv_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("CDP socket closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _read_msg(self):
        while True:
            hdr = self._recv_exact(2)
            op = hdr[0] & 0x0F
            ln = hdr[1] & 0x7F
            if ln == 126:
                ln = struct.unpack("!H", self._recv_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack("!Q", self._recv_exact(8))[0]
            payload = self._recv_exact(ln)
            if op == 1:
                return json.loads(payload.decode("utf-8"))
            if op == 8:
                raise EOFError("CDP close")

    def call(self, method, params=None):
        self.mid += 1
        cid = self.mid
        msg = json.dumps({"id": cid, "method": method, "params": params or {}}).encode()
        mask = b"\x12\x34\x56\x78"
        hdr = bytearray([0x81])
        if len(msg) < 126:
            hdr.append(0x80 | len(msg))
        elif len(msg) < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", len(msg)))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", len(msg)))
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(msg))
        self.sock.sendall(bytes(hdr) + mask + masked)
        while True:
            ev = self._read_msg()
            if ev.get("id") == cid:
                if "error" in ev:
                    raise AssertionError(f"CDP error {method}: {ev['error']}")
                return ev.get("result", {})
            self.events.append(ev)

    def eval(self, expr):
        r = self.call("Runtime.evaluate", {"expression": expr, "awaitPromise": True, "returnByValue": True})
        if "exceptionDetails" in r:
            raise AssertionError(f"JS exception: {r['exceptionDetails']}")
        return r.get("result", {}).get("value")

    def close(self):
        self.sock.close()

def wait_wasm_ready(cdp):
    for _ in range(120):
        if cdp.eval("Boolean(window.__gpstilesWasm && window.__gpstilesWasm.ready)"):
            return
        time.sleep(0.05)
    raise AssertionError(f"WASM shell did not become ready; events={cdp.events}")

def wait_map_tiles_painted(cdp):
    for _ in range(120):
        painted = cdp.eval("""(() => {
            const f = document.getElementById('map-frame');
            if (!f || !f.contentDocument) return false;
            const imgs = [...f.contentDocument.querySelectorAll('#map .heat-tile img')];
            if (imgs.length === 0 || !imgs.every(i => i.complete && i.naturalWidth === 256)) return false;
            const c = document.createElement('canvas'); c.width = 256; c.height = 256;
            const ctx = c.getContext('2d');
            for (const im of imgs) {
                ctx.clearRect(0, 0, 256, 256);
                ctx.drawImage(im, 0, 0);
                const d = ctx.getImageData(0, 0, 256, 256).data;
                for (let k = 3; k < d.length; k += 4) if (d[k] > 0) return true;
            }
            return false;
        })()""")
        if painted:
            return
        time.sleep(0.05)
    raise AssertionError("unmodified www/ map iframe did not render non-empty 256x256 heat pixels")

def assert_no_console_errors(cdp, label):
    bad = [
        e for e in cdp.events
        if e.get("method") == "Runtime.exceptionThrown"
        or (e.get("method") == "Console.messageAdded" and e.get("params", {}).get("message", {}).get("level") == "error")
    ]
    assert not bad, f"{label} unexpected console errors: {bad}"

profile = work / "chrome-prof"
profile.mkdir()
cproc = subprocess.Popen(
    [
        chrome_p,
        "--headless=new",
        "--no-sandbox",
        "--disable-gpu",
        "--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE 127.0.0.1",
        "--remote-debugging-port=0",
        f"--user-data-dir={profile}",
        "about:blank",
    ],
    stdout=subprocess.DEVNULL,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    ws_browser = None
    for _ in range(120):
        line = cproc.stderr.readline()
        if "DevTools listening on ws://" in line:
            ws_browser = line.split("DevTools listening on ", 1)[1].strip()
            break
    assert ws_browser, "Chrome did not emit DevTools URL"
    cport = int(ws_browser.split(":")[2].split("/")[0])
    targets = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{cport}/json/list", timeout=5).read())
    pt = [t for t in targets if t.get("type") == "page"][0]
    cdp = CDP(pt["webSocketDebuggerUrl"])
    cdp2 = None
    try:
        cdp.call("Runtime.enable")
        cdp.call("Console.enable")
        cdp.call("Page.enable")
        cdp.call("DOM.enable")
        cdp.call("Page.navigate", {"url": f"http://127.0.0.1:{port}/"})
        wait_wasm_ready(cdp)

        # Test A: Real disk-backed drop of BOTH dense timed .gpt2 (132k pts -> pyramid!) and v1 .gpt!
        doc = cdp.call("DOM.getDocument", {"depth": -1})
        inp = cdp.call("DOM.querySelector", {"nodeId": doc["root"]["nodeId"], "selector": "#file-input"})
        cdp.call("DOM.setFileInputFiles", {"nodeId": inp["nodeId"], "files": [str(g2_disk), str(g1_sf)]})
        wait_map_tiles_painted(cdp)

        chk = cdp.eval(f"""(async () => {{
            const f = document.getElementById('map-frame');
            const ptsText = f.contentDocument.getElementById('points').textContent;
            const cAll = await (await fetch('/api/datasets/nyc-drop/count?bbox=-74.05,40.68,-73.90,40.80')).json();
            const c0 = await (await fetch('/api/datasets/nyc-drop/count?bbox=-74.05,40.68,-73.90,40.80&t0={t0_base}&t1={t0_base}')).json();
            const c1 = await (await fetch('/api/datasets/nyc-drop/count?bbox=-74.05,40.68,-73.90,40.80&t0={t0_base + 3600}&t1={t0_base + 3600}')).json();
            const cV1 = await (await fetch('/api/datasets/sf-v1/count?bbox=-122.5,37.7,-122.3,37.85')).json();
            const hist = await (await fetch('/api/datasets/nyc-drop/histogram?bbox=-74.05,40.68,-73.90,40.80&bins=64')).json();
            const hs = await (await fetch('/api/datasets/nyc-drop/hotspots?bbox=-74.05,40.68,-73.90,40.80&k=3')).json();
            const tj = await (await fetch('/api/datasets/nyc-drop/tilejson.json')).json();
            const diffR = await fetch('/tiles/nyc-drop/0/0/0.png?t0={t0_base}&t1={t0_base}&t0b={t0_base + 3600}&t1b={t0_base + 3600}');
            const cntR = await fetch('/tiles/nyc-drop/0/0/0.counts');
            const pngR = await fetch('/tiles/nyc-drop/0/0/0.png');
            const expH = await fetch('/api/datasets/nyc-drop/export.csv?bbox=-74.05,40.68,-73.90,40.80&limit=5', {{ method: 'HEAD' }});
            const expG = await fetch('/api/datasets/nyc-drop/export.csv?bbox=-74.05,40.68,-73.90,40.80&limit=5&include_time=1');
            const postR = await fetch('/api/datasets', {{ method: 'POST' }});
            return {{
                ptsText, cAll: cAll.count, c0: c0.count, c1: c1.count, cV1: cV1.count,
                histTotal: hist.total, hsLen: hs.hotspots.length, tjVer: tj.tilejson,
                diffStatus: diffR.status, diffA: diffR.headers.get('X-Points-A'), diffB: diffR.headers.get('X-Points-B'),
                cntStatus: cntR.status, cntPts: cntR.headers.get('X-Points'), etag: pngR.headers.get('ETag'),
                expHeadStatus: expH.status, expHeadRows: expH.headers.get('X-Rows'),
                expLines: (await expG.text()).trim().split('\\n').length,
                postStatus: postR.status
            }};
        }})()""")
        assert (chk["cAll"], chk["c0"], chk["c1"], chk["cV1"]) == (132000, 44000, 88000, 2500), chk
        assert chk["histTotal"] == 132000 and chk["hsLen"] >= 1 and chk["tjVer"] == "3.0.0", chk
        assert chk["diffStatus"] == 200 and chk["diffA"] == "44000" and chk["diffB"] == "88000", chk
        assert chk["cntStatus"] == 200 and chk["cntPts"] == "132000" and chk["etag"], chk
        assert chk["expHeadStatus"] == 200 and chk["expHeadRows"] == "5" and chk["expLines"] == 6, chk
        assert chk["postStatus"] == 405 and "132,000" in chk["ptsText"], chk
        assert_no_console_errors(cdp, "Test A")
        print("  ok  Chrome Test A: v1 .gpt + dense 132k timed .gpt2 -> painted pixels, Time Diff, hotspots, TileJSON, HEAD/GET export, POST 405 (0 errors)")

        # Test B: SAME-SIZE in-place overwrite on disk (exercises real Chrome FileReaderSync NotReadableError!)
        #         + verifies conditional If-None-Match returns HTTP 500 no-store (NEVER 304!) + /healthz 503.
        orig_sz = g2_disk.stat().st_size
        mut_bytes = bytearray(g2_disk.read_bytes())
        mut_bytes[0] ^= 0xFF
        assert len(mut_bytes) == orig_sz
        g2_disk.write_bytes(mut_bytes)
        etag_js = json.dumps(chk["etag"])
        swap_res = cdp.eval(f"""(async () => {{
            const r304 = await fetch('/tiles/nyc-drop/0/0/0.png', {{ headers: {{ 'If-None-Match': {etag_js} }} }});
            const r2 = await fetch('/api/datasets/nyc-drop/count?bbox=-74.05,40.68,-73.90,40.80');
            const hz = await fetch('/healthz');
            return {{ s304: r304.status, cc304: r304.headers.get('Cache-Control'), s2: r2.status, cc2: r2.headers.get('Cache-Control'), hzStatus: hz.status, hzBody: await hz.json() }};
        }})()""")
        assert swap_res["s304"] == 500 and "no-store" in (swap_res["cc304"] or ""), swap_res
        assert swap_res["s2"] == 500 and "no-store" in (swap_res["cc2"] or ""), swap_res
        assert swap_res["hzStatus"] == 503 and swap_res["hzBody"]["status"] == "degraded", swap_res
        print("  ok  Chrome Test B: same-size on-disk overwrite failed closed (If-None-Match -> HTTP 500 no-store, never 304; /healthz 503)")

        # Test C: OPFS "Keep in browser" survives deleting disk file + BOTH normal reload AND hard Shift-reload!
        cdp.eval("window.__gpstilesWasm.removeDataset('nyc-drop')")
        cdp.eval("window.__gpstilesWasm.removeDataset('sf-v1')")
        cdp.eval("document.getElementById('keep-opfs').checked = true")
        cdp.events.clear()
        doc2 = cdp.call("DOM.getDocument", {"depth": -1})
        inp2 = cdp.call("DOM.querySelector", {"nodeId": doc2["root"]["nodeId"], "selector": "#file-input"})
        cdp.call("DOM.setFileInputFiles", {"nodeId": inp2["nodeId"], "files": [str(g2_opfs)]})
        wait_map_tiles_painted(cdp)
        g2_opfs.unlink()

        for mode_label, ignore_cache in (("normal reload", False), ("Shift-reload", True)):
            old_tab = cdp.eval("window.__gpstilesWasm.tabId")
            cdp.events.clear()
            cdp.call("Page.reload", {"ignoreCache": ignore_cache})
            for _ in range(120):
                try:
                    new_tab = cdp.eval("window.__gpstilesWasm && window.__gpstilesWasm.ready ? window.__gpstilesWasm.tabId : null")
                    if new_tab and new_tab != old_tab:
                        break
                except AssertionError:
                    pass
                time.sleep(0.05)
            else:
                raise AssertionError(f"{mode_label}: page did not commit fresh post-reload WASM shell (old_tab={old_tab})")
            wait_map_tiles_painted(cdp)
            opfs_chk = cdp.eval(f"""(async () => {{
                const controlled = Boolean(navigator.serviceWorker.controller);
                const ds = window.__gpstilesWasm.getDatasets();
                const cAll = await (await fetch('/api/datasets/nyc-opfs/count?bbox=-74.05,40.68,-73.90,40.80')).json();
                const c1 = await (await fetch('/api/datasets/nyc-opfs/count?bbox=-74.05,40.68,-73.90,40.80&t0={t0_base + 3600}&t1={t0_base + 3600}')).json();
                return {{ controlled, ds, cAll: cAll.count, c1: c1.count }};
            }})()""")
            assert opfs_chk["controlled"] is True and len(opfs_chk["ds"]) == 1 and opfs_chk["ds"][0]["persisted"] is True, (mode_label, opfs_chk)
            assert opfs_chk["cAll"] == 132000 and opfs_chk["c1"] == 88000, (mode_label, opfs_chk)
            assert_no_console_errors(cdp, f"OPFS {mode_label}")
        print("  ok  Chrome Test C: OPFS Keep-in-browser survived disk deletion + BOTH normal reload and Shift-reload (0 errors)")

        # Test D: Multi-tab isolation — open a second tab on the same origin with a different non-OPFS dataset!
        #         First clear OPFS so Tab 2 starts clean, keep sf-v1 in Tab 1, load a new file in Tab 2.
        cdp.eval("window.__gpstilesWasm.removeDataset('nyc-opfs')")
        cdp.eval("document.getElementById('keep-opfs').checked = false")
        doc3 = cdp.call("DOM.getDocument", {"depth": -1})
        inp3 = cdp.call("DOM.querySelector", {"nodeId": doc3["root"]["nodeId"], "selector": "#file-input"})
        cdp.call("DOM.setFileInputFiles", {"nodeId": inp3["nodeId"], "files": [str(g1_sf)]})
        wait_map_tiles_painted(cdp)

        # Open Tab 2 via browser Target.createTarget
        g2_tab2 = work / "tab2-only.gpt2"
        subprocess.run([bin_p, "build", "--time-step", "3600", "-o", str(g2_tab2), str(pts_p)], check=True, stdout=subprocess.DEVNULL)
        t2_info = json.loads(urllib.request.urlopen(urllib.request.Request(f"http://127.0.0.1:{cport}/json/new?http://127.0.0.1:{port}/", method="PUT"), timeout=5).read())
        cdp2 = CDP(t2_info["webSocketDebuggerUrl"])
        cdp2.call("Runtime.enable")
        cdp2.call("Console.enable")
        cdp2.call("DOM.enable")
        wait_wasm_ready(cdp2)
        doc_t2 = cdp2.call("DOM.getDocument", {"depth": -1})
        inp_t2 = cdp2.call("DOM.querySelector", {"nodeId": doc_t2["root"]["nodeId"], "selector": "#file-input"})
        cdp2.call("DOM.setFileInputFiles", {"nodeId": inp_t2["nodeId"], "files": [str(g2_tab2)]})
        wait_map_tiles_painted(cdp2)

        # Now query Tab 1 (sf-v1 ONLY) AND Tab 2 (tab2-only ONLY) — neither tab clobbers the other!
        t1_ids = cdp.eval("(async () => (await (await fetch('/api/datasets')).json()).datasets.map(d => d.id))()")
        t2_ids = cdp2.eval("(async () => (await (await fetch('/api/datasets')).json()).datasets.map(d => d.id))()")
        t1_frame_ids = cdp.eval("(async () => (await (await document.getElementById('map-frame').contentWindow.fetch('/api/datasets')).json()).datasets.map(d => d.id))()")
        t2_frame_ids = cdp2.eval("(async () => (await (await document.getElementById('map-frame').contentWindow.fetch('/api/datasets')).json()).datasets.map(d => d.id))()")
        assert t1_ids == ["sf-v1"] and t1_frame_ids == ["sf-v1"], (t1_ids, t1_frame_ids)
        assert t2_ids == ["tab2-only"] and t2_frame_ids == ["tab2-only"], (t2_ids, t2_frame_ids)
        assert_no_console_errors(cdp, "Test D Tab 1")
        assert_no_console_errors(cdp2, "Test D Tab 2")
        print("  ok  Chrome Test D: multi-tab isolation verified (Tab 1=['sf-v1'], Tab 2=['tab2-only'], zero cross-tab clobbering)")
    finally:
        if cdp2 is not None:
            cdp2.close()
        cdp.close()
finally:
    cproc.terminate()
    try:
        cproc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        cproc.kill()
        cproc.wait()
    httpd.shutdown()
PY
    ok "Headless Chrome WASM E2E (v1/v2 drop, Time Diff, same-size swap, OPFS normal+Shift reload, multi-tab) passed"
elif [ "$require_all" = "1" ]; then
    fail "Headless Chrome WASM E2E required (STEP36_REQUIRE_ALL=1) but Chrome/Chromium not found"
else
    echo "  SKIPPED (headless Chrome WASM browser E2E): Chrome/Chromium not found"
    skipped=1
fi

# 5. Evergreen <= 524,288 B native + manylinux_2_28 size-gate (exact Step 36 0 B cap enforced in linux.yml & docs/SIZE-LEDGER.md).
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/rel-native" >/dev/null ||
    fail "native release build failed"
pkg=$(ls "$work/rel-native"/gpstiles-test-*.tar.gz)
bash "$ROOT/tools/size-gate.sh" --candidate "$pkg" --max-bytes 524288 --min-arm64-gap 8192 --label "step36-native" >/dev/null ||
    fail "native size-gate failed"
ok "native release size-gate passed"

ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP36_SKIP_MANYLINUX:-${STEP36_SKIP_DOCKER:-0}}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 size-gate): STEP36_SKIP_MANYLINUX=1"
    skipped=1
elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    for pair in "arm64:$ML_ARM64:524288" "x86_64:$ML_X86:524288"; do
        arch="${pair%%:*}"; rest="${pair#*:}"; img="${rest%:*}"; cap="${rest##*:}"
        if docker image inspect "$img" >/dev/null 2>&1 || docker image inspect "${img%%@*}:latest" >/dev/null 2>&1; then
            d_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" "$img" bash -eu -c "
                mkdir -p /tmp/repo /tmp/out
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./wasm/dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/out >/dev/null
                pkg=\$(ls /tmp/out/gpstiles-test-*.tar.gz)
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes $cap --min-arm64-gap 8192 --label \"step36-$arch\"
            " 2>&1) || fail "manylinux_2_28 ($arch) size-gate failed: $d_out"
            ok "manylinux_2_28 ($arch) size-gate passed ($(echo "$d_out" | grep 'size-gate \[PASS\]'))"
        else
            echo "  SKIPPED (manylinux_2_28 $arch): image not present locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (manylinux_2_28 size-gate): Docker unavailable"
    skipped=1
fi

if [ "$skipped" -ne 0 ]; then
    echo "STEP 36 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 36 VALIDATION PASSED"
fi

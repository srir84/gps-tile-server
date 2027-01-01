#!/bin/bash
# step-34.sh: validates Step 34 (pip install gpstiles Python wheel + DuckDB/GeoParquet/PyArrow/NumPy
# bridge + MapLibre/deck.gl examples + docs/VERIFY.md + SECURITY.md + 0 B C binary growth).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1

work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step34.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

skipped=0

# 1. Pick Python with numpy + pyarrow + duckdb (prefer repo data/tools/venv if present, else python3).
PY="${STEP34_PYTHON:-}"
if [ -z "$PY" ]; then
    if [ -x "$ROOT/data/tools/venv/bin/python" ]; then
        PY="$ROOT/data/tools/venv/bin/python"
    else
        PY="$(command -v python3)"
    fi
fi
[ -x "$PY" ] || fail "no python3 executable found"

# Create isolated test venv inheriting parent venv's numpy/pyarrow/duckdb via .pth (after the venv's own site-packages!).
"$PY" -m venv "$work/venv" || fail "failed to create test venv"
VPY="$work/venv/bin/python"
parent_site=$("$PY" -c "import sysconfig; print(sysconfig.get_path('purelib'))")
venv_site=$("$VPY" -c "import sysconfig; print(sysconfig.get_path('purelib'))")
if [ -d "$parent_site" ] && [ "$parent_site" != "$venv_site" ]; then
    printf '%s\n' "$parent_site" > "$venv_site/zz_parent_site.pth"
fi

# Ensure what builds and tests the wheel is available inside the isolated temp venv (never modifies repo!).
if ! "$VPY" -c "import hatchling, build, pytest, pandas, polars, geopandas" >/dev/null 2>&1; then
    "$VPY" -m pip install --quiet hatchling build pytest pandas polars geopandas || fail "failed to install hatchling/build/pytest/pandas/polars/geopandas in temp venv"
fi

# 2. Build native release tarball & package native wheel; verify exact binary SHA-256 identity & wheel tag!
SOURCE_DATE_EPOCH=1700000000 bash "$ROOT/tools/release.sh" --package-only test "$work/rel-native" >/dev/null ||
    fail "native release build failed"
pkg=$(ls "$work/rel-native"/gpstiles-test-*.tar.gz)
libpkg=$(ls "$work/rel-native"/libgpstiles-test-*.tar.gz)
bash "$ROOT/tools/size-gate.sh" --candidate "$pkg" --max-bytes 524288 --min-arm64-gap 8192 --label "step34-native" >/dev/null ||
    fail "native size-gate failed"
mkdir -p "$work/unpacked" "$work/wheels"
tar -xzf "$pkg" -C "$work/unpacked" && tar -xzf "$libpkg" -C "$work/unpacked"
native_bin=$(find "$work/unpacked" -maxdepth 2 -name gpstiles -type f)
[ -x "$native_bin" ] || fail "unpacked release binary missing"
native_lib=$(find "$work/unpacked" -name 'libgpstiles.*1*' -type f)
[ -f "$native_lib" ] || fail "unpacked release library missing"

GPSTILES_BIN="$native_bin" GPSTILES_LIB="$native_lib" "$VPY" -m build --wheel --no-isolation --outdir "$work/wheels" "$ROOT/python" >/dev/null ||
    fail "wheel build failed"
whl=$(ls "$work/wheels"/gpstiles-*.whl)

"$VPY" - "$native_bin" "$whl" "$native_lib" <<'PY' || fail "wheel layout / SHA-256 verification failed"
import hashlib, pathlib, stat, sys, zipfile
bin_p, whl_p, lib_p = map(pathlib.Path, sys.argv[1:4])
assert "py3-none-" in whl_p.name and ("macosx_13_0_arm64" in whl_p.name or "manylinux_2_28_" in whl_p.name), whl_p.name
bin_h = hashlib.sha256(bin_p.read_bytes()).hexdigest()
with zipfile.ZipFile(whl_p) as zf:
    info = zf.getinfo("gpstiles/_bin/gpstiles")
    mode = (info.external_attr >> 16) & 0o777
    assert mode & stat.S_IXUSR, f"bundled binary missing +x mode: {oct(mode)}"
    whl_h = hashlib.sha256(zf.read(info)).hexdigest()
    assert zf.read(f"gpstiles/_bin/{lib_p.name}") == lib_p.read_bytes(), "the wheel's library isn't the release's"
    lic_names = [n for n in zf.namelist() if n.endswith("/licenses/LICENSE")]
    leaf_names = [n for n in zf.namelist() if n.endswith("/licenses/LEAFLET-LICENSE")]
    assert lic_names and b"MIT License" in zf.read(lic_names[0]), f"MIT LICENSE missing from wheel: {zf.namelist()}"
    assert leaf_names and b"BSD 2-Clause License" in zf.read(leaf_names[0]), f"LEAFLET-LICENSE missing: {zf.namelist()}"
assert bin_h == whl_h, (bin_h, whl_h)
print(f"  ok  wheel {whl_p.name}: mode={oct(mode)}, MIT+Leaflet licenses included, sha256={whl_h[:16]}... == release tarball")
PY

# 3. Install the built wheel into the isolated venv & verify CLI entry point + full Python test suite (incl. 5M DuckDB)!
"$VPY" -m pip install --quiet --force-reinstall --no-deps "$whl" || fail "pip install wheel failed"
cli_ver=$("$work/venv/bin/gpstiles" --version) || fail "installed gpstiles CLI failed"
ok "installed wheel CLI works: $cli_ver"

# Unset GPSTILES_BIN so tests strictly execute the wheel-bundled _bin/gpstiles!
py_out=$(env -u GPSTILES_BIN "$VPY" -m pytest -v -rs "$ROOT/python/tests" 2>&1) || fail "python/tests failed: $py_out"
echo "$py_out" | tail -n 12
if echo "$py_out" | grep -q " skipped"; then
    if [ "${STEP34_ALLOW_SKIP:-0}" != "1" ]; then
        fail "python/tests skipped optional suite unexpectedly (install numpy/pyarrow/duckdb or set STEP34_ALLOW_SKIP=1)"
    fi
    skipped=1
    ok "python/tests passed on installed wheel (with STEP34_ALLOW_SKIP=1)"
else
    ok "python/tests passed on installed wheel with 0 skips (17 golden .counts + 1M NumPy + PyArrow + GeoParquet WKB/CRS + 5M DuckDB oracle + truncation + R1/R2 regressions)"
fi

# 4. Headless Chrome verification of examples/maplibre.html and examples/deckgl.html (0 console errors, 0 refetches on recolor!).
CHROME="${GPSTILES_CHROME:-}"
if [ -z "$CHROME" ]; then
    for cand in "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" "$(command -v google-chrome 2>/dev/null || true)" "$(command -v chromium 2>/dev/null || true)"; do
        if [ -n "$cand" ] && [ -x "$cand" ]; then
            CHROME="$cand"
            break
        fi
    done
fi

if [ -n "$CHROME" ] && [ -x "$CHROME" ]; then
    "$VPY" - "$native_bin" "$CHROME" "$ROOT/examples" "$work" "${STEP34_OFFLINE:-0}" <<'PY' || fail "headless Chrome examples check failed"
import http.server, json, pathlib, socketserver, subprocess, sys, threading, time, urllib.request
import gpstiles as gt

bin_p, chrome_p, examples_d, work, offline_only = (
    sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3]), pathlib.Path(sys.argv[4]), sys.argv[5] == "1"
)

# Build two tiny real datasets (cargo + tanker) to test single-dataset recolor & 2-dataset share composition!
f_a = work / "cargo.gpt2"
f_b = work / "tanker.gpt2"
gt.from_numpy([-74.0 + i * 0.01 for i in range(200)], [40.7 + (i % 20) * 0.005 for i in range(200)], out=f_a)
gt.from_numpy([-74.0 + i * 0.01 for i in range(200)], [40.72 + (i % 20) * 0.005 for i in range(200)], out=f_b)

class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=str(examples_d), **kw)
    def log_message(self, *a):
        pass

httpd = socketserver.TCPServer(("127.0.0.1", 0), QuietHandler)
ex_port = httpd.server_address[1]
t_http = threading.Thread(target=httpd.serve_forever, daemon=True)
t_http.start()

# Minimal CDP client over raw RFC 6455 WebSocket (stdlib only, zero third-party deps).
import base64, hashlib, socket, struct

class CDP:
    def __init__(self, ws_url):
        host_port, path = ws_url.replace("ws://", "", 1).split("/", 1)
        host, port = host_port.split(":")
        self.sock = socket.create_connection((host, int(port)), timeout=15)
        key = base64.b64encode(b"gpstiles-cdp-key").decode()
        req = (f"GET /{path} HTTP/1.1\r\nHost: {host_port}\r\nUpgrade: websocket\r\n"
               f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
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
                return ev.get("result", {})
            self.events.append(ev)

    def eval(self, expr):
        r = self.call("Runtime.evaluate", {"expression": expr, "awaitPromise": True, "returnByValue": True})
        if "exceptionDetails" in r:
            raise AssertionError(f"JS exception: {r['exceptionDetails']}")
        return r.get("result", {}).get("value")

    def close(self):
        self.sock.close()

with gt.serve(f_a, f_b, cors="*") as srv:
    profile = work / "chrome-prof"
    profile.mkdir()
    cproc = subprocess.Popen(
        [
            chrome_p,
            "--headless=new",
            "--no-sandbox",
            "--enable-unsafe-swiftshader",
            "--use-gl=angle",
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
        for _ in range(100):
            line = cproc.stderr.readline()
            if "DevTools listening on ws://" in line:
                ws_browser = line.split("DevTools listening on ", 1)[1].strip()
                break
        assert ws_browser, "Chrome did not emit DevTools URL"
        cport = int(ws_browser.split(":")[2].split("/")[0])

        for page in ("maplibre.html", "deckgl.html"):
            targets = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{cport}/json/list", timeout=5).read())
            pt = [t for t in targets if t.get("type") == "page"][0]
            cdp = CDP(pt["webSocketDebuggerUrl"])
            try:
                cdp.call("Runtime.enable")
                cdp.call("Console.enable")
                # Test offline=1 deterministic canvas mode (zero external CDN flakiness) verifying real GPSCNT1 decode,
                # non-empty rendered pixels, zero console errors, zero HTTP refetches on recolor, and 2-dataset share!
                url = f"http://127.0.0.1:{ex_port}/{page}?api={srv.url}&dataset=cargo&compare=tanker&offline=1"
                cdp.call("Page.enable")
                cdp.call("Page.navigate", {"url": url})
                for _ in range(80):
                    ready = cdp.eval("Boolean(window.__gpstilesExample)")
                    if ready:
                        break
                    time.sleep(0.05)
                assert ready, f"{page} did not initialize __gpstilesExample; events={cdp.events}"
                st0 = cdp.eval("window.__gpstilesExample.getStats()")
                assert st0["hasNonEmptyPixel"] is True and st0["loadedTiles"] >= 1, (page, st0)
                fetches_before = st0["networkFetches"]

                # Recolor heat -> ice -> viridis: MUST trigger ZERO additional HTTP requests!
                cdp.eval("window.__gpstilesExample.setPalette('ice')")
                cdp.eval("window.__gpstilesExample.setPalette('viridis')")
                st1 = cdp.eval("window.__gpstilesExample.getStats()")
                assert st1["palette"] == "viridis" and st1["networkFetches"] == fetches_before, (page, st0, st1)
                assert st1["cacheHits"] > st0["cacheHits"], (page, st0, st1)

                # Switch to 2-dataset category share (cargo vs tanker) and verify tanker actually loaded & painted!
                cdp.eval("window.__gpstilesExample.setMode('share')")
                st2 = cdp.eval("window.__gpstilesExample.getStats()")
                assert st2["mode"] == "share" and st2["hasNonEmptyPixel"] is True and st2["hasDatasetBLoaded"] is True, (page, st2)
                assert st2["networkFetches"] > fetches_before, (page, "share mode did not fetch dataset B", st0, st2)

                # Also verify browser JS GpstilesCounts.decodeCounts() against all golden .counts vectors + zip-bomb + BigInt 2^62!
                if page == "maplibre.html":
                    gdir = examples_d.parent / "tests" / "golden" / "format"
                    manifest = json.loads((gdir / "manifest.json").read_text())
                    g_cases = [c for c in manifest["cases"] if c["kind"] == "counts"]
                    assert len(g_cases) == 40
                    for gc in g_cases:
                        b64 = base64.b64encode((gdir / gc["file"]).read_bytes()).decode()
                        res = cdp.eval(f"""(async () => {{
                            const raw = Uint8Array.from(atob("{b64}"), c => c.charCodeAt(0));
                            try {{
                                const t = await window.GpstilesCounts.decodeCounts(raw.buffer);
                                return {{ ok: true, z: t.z, x: t.x, y: t.y, codec: t.codec, points: t.points.toString(), maxCell: t.maxCell.toString(), t0: t.t0.toString(), t1: t.t1.toString() }};
                            }} catch (e) {{
                                return {{ ok: false, err: String(e) }};
                            }}
                        }})()""")
                        if gc["expect"] == "ok" and "base" not in gc:  # (a tile with sums of values, step 50, has a flag that this decoder doesn't know)
                            assert res["ok"] is True, (gc["name"], res)
                            assert (res["z"], res["x"], res["y"], res["codec"]) == (gc["z"], gc["x"], gc["y"], gc["codec"]), (gc["name"], res)
                            assert int(res["points"]) == gc["count"] and int(res["maxCell"]) == gc["max_cell"], (gc["name"], res)
                            assert int(res["t0"]) == gc["t0"] and int(res["t1"]) == gc["t1"], (gc["name"], res)
                        else:
                            assert res["ok"] is False, (gc["name"], "JS decoder accepted a tile that it must refuse!", res)

                    # Verify JS DecompressionStream zip-bomb rejection (1 MiB zeros declared raw_len=65)!
                    import zlib as _zlib
                    bomb_body = _zlib.compress(b"\x00" * (1 << 20), 9)
                    bhdr = bytearray(80)
                    bhdr[0:8] = b"GPSCNT1\x00"
                    struct.pack_into("<HBBBB", bhdr, 8, 80, 1, 1, 0, 0)
                    struct.pack_into("<IIqqQQIII", bhdr, 16, 0, 0, 0, 0, 0, 0, 65, 0, len(bomb_body))
                    struct.pack_into("<I", bhdr, 76, _zlib.crc32(bytes(bhdr[:76])) & 0xFFFFFFFF)
                    bomb_b64 = base64.b64encode(bytes(bhdr) + bomb_body).decode()
                    bomb_res = cdp.eval(f"""(async () => {{
                        const raw = Uint8Array.from(atob("{bomb_b64}"), c => c.charCodeAt(0));
                        try {{ await window.GpstilesCounts.decodeCounts(raw.buffer); return true; }} catch (_) {{ return false; }}
                    }})()""")
                    assert bomb_res is False, "JS decoder accepted zip-bomb!"

                # Check zero console errors or uncaught exceptions!
                bad_ev = [
                    e for e in cdp.events
                    if e.get("method") == "Runtime.exceptionThrown"
                    or (e.get("method") == "Console.messageAdded" and e.get("params", {}).get("message", {}).get("level") == "error")
                ]
                assert not bad_ev, (page, bad_ev)

                # Live CDN WebGL check for real MapLibre GL JS 4.7.1 & deck.gl 9.0.34 (incl. exact hover zoom parity!)
                if not offline_only:
                    want_eng = "maplibre" if page == "maplibre.html" else "deckgl"
                    cdp.events.clear()
                    live_url = f"http://127.0.0.1:{ex_port}/{page}?api={srv.url}&dataset=cargo&compare=tanker"
                    cdp.call("Page.navigate", {"url": live_url})
                    ready = False
                    for _ in range(150):
                        ready = cdp.eval("Boolean(window.__gpstilesExample)")
                        if ready:
                            break
                        time.sleep(0.1)
                    assert ready, f"live {page} did not initialize; events={cdp.events}"
                    for _ in range(30):
                        lst0 = cdp.eval("window.__gpstilesExample.getStats()")
                        if lst0["hasNonEmptyPixel"]:
                            break
                        time.sleep(0.1)
                    assert lst0["engine"] == want_eng and lst0["hasNonEmptyPixel"] is True, (page, want_eng, lst0)
                    # Verify hoverCount returns exact loaded tile zoom (matching visible 256px tile, not off by -1)!
                    hv = cdp.eval("window.__gpstilesExample.hoverCount(-74.0, 40.7, 4)")
                    assert hv is not None and hv["z"] == lst0["lastRenderedZoom"], (page, hv, lst0)
                    lf0 = lst0["networkFetches"]
                    cdp.eval("window.__gpstilesExample.setPalette('ice')")
                    cdp.eval("window.__gpstilesExample.setPalette('viridis')")
                    lst1 = cdp.eval("window.__gpstilesExample.getStats()")
                    assert lst1["networkFetches"] == lf0, (page, lst0, lst1)
                    cdp.eval("window.__gpstilesExample.setMode('share')")
                    time.sleep(0.25)
                    lst2 = cdp.eval("window.__gpstilesExample.getStats()")
                    assert lst2["hasDatasetBLoaded"] is True and lst2["hasNonEmptyPixel"] is True, (page, lst2)
                    bad_live = [
                        e for e in cdp.events
                        if e.get("method") == "Runtime.exceptionThrown"
                        or (e.get("method") == "Console.messageAdded" and e.get("params", {}).get("message", {}).get("level") == "error")
                    ]
                    assert not bad_live, (page, "live CDN errors", bad_live)
            finally:
                cdp.close()
        mode_note = "offline-only" if offline_only else "offline + live CDN MapLibre 4.7.1 & deck.gl 9.0.34 WebGL + hover-zoom"
        print(f"  ok  headless Chrome verified examples/maplibre.html & examples/deckgl.html ({mode_note}, 0 console errors, 0 refetches on recolor, 2-dataset share OK)")
    finally:
        cproc.terminate()
        cproc.wait(timeout=10)
        httpd.shutdown()
PY
    if [ "${STEP34_OFFLINE:-0}" = "1" ]; then
        skipped=1
    fi
else
    echo "  SKIPPED (headless Chrome examples check): Chrome not found"
    skipped=1
fi

# 5. Build Linux manylinux_2_28 wheels, run size-gate + SHA-256 parity + MIT LICENSE + install/smoke checks inside Docker.
ML_ARM64="quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6"
ML_X86="quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"
if [ "${STEP34_SKIP_DOCKER:-0}" = "1" ]; then
    echo "  SKIPPED (manylinux_2_28 wheel + size-gate + smoke check): STEP34_SKIP_DOCKER=1"
    skipped=1
elif command -v docker > /dev/null 2>&1 && docker info > /dev/null 2>&1; then
    for pair in "aarch64:$ML_ARM64" "x86_64:$ML_X86"; do
        arch="${pair%%:*}"
        img="${pair#*:}"
        plat="manylinux_2_28_${arch}"
        if docker image inspect "$img" > /dev/null 2>&1 || docker image inspect "${img%%@*}:latest" > /dev/null 2>&1; then
            w_out=$(docker run --rm --cpus=2 --memory=1g -v "$ROOT:/src:ro" -v "$work/wheels:/out" "$img" bash -eu -c "
                mkdir -p /tmp/repo /tmp/rel /tmp/unp
                tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
                cd /tmp/repo
                RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/rel >/dev/null
                pkg=\$(ls /tmp/rel/gpstiles-test-*.tar.gz)
                tar -xzf /tmp/rel/libgpstiles-test-*.tar.gz -C /tmp/unp
                lib=\$(realpath \"\$(find /tmp/unp -name libgpstiles.so.1)\")
                GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate \"\$pkg\" --max-bytes 524288 --min-arm64-gap 8192 --label \"step34-$arch\" >/dev/null
                tar -xzf \"\$pkg\" -C /tmp/unp
                bin=\$(realpath \"\$(find /tmp/unp -maxdepth 2 -name gpstiles -type f)\")
                /opt/python/cp312-cp312/bin/python -m pip install --quiet hatchling==1.27.0 build==1.2.2.post1
                GPSTILES_BIN=\"\$bin\" GPSTILES_LIB=\"\$lib\" GPSTILES_PLAT=\"$plat\" /opt/python/cp312-cp312/bin/python -m build --wheel --no-isolation --outdir /out python >/dev/null
                whl=\$(ls /out/gpstiles-*-py3-none-$plat.whl)
                /opt/python/cp312-cp312/bin/python - \"\$bin\" \"\$whl\" \"\$lib\" <<'PY'
import hashlib, pathlib, stat, sys, zipfile
bh = hashlib.sha256(pathlib.Path(sys.argv[1]).read_bytes()).hexdigest()
with zipfile.ZipFile(sys.argv[2]) as zf:
    info = zf.getinfo('gpstiles/_bin/gpstiles')
    assert ((info.external_attr >> 16) & stat.S_IXUSR) != 0
    assert hashlib.sha256(zf.read(info)).hexdigest() == bh
    assert zf.read('gpstiles/_bin/libgpstiles.so.1') == pathlib.Path(sys.argv[3]).read_bytes()
    assert any(n.endswith('/licenses/LICENSE') for n in zf.namelist())
    assert any(n.endswith('/licenses/LEAFLET-LICENSE') for n in zf.namelist())
PY
                /opt/python/cp312-cp312/bin/python -m venv /tmp/tv
                /tmp/tv/bin/python -m pip install --quiet \"\$whl\"
                /tmp/tv/bin/gpstiles --version
                /tmp/tv/bin/python -c 'import gpstiles as gt, os, signal, subprocess, sys, time
ds = gt.from_numpy([-74.0, 2.35], [40.7, 48.85])
assert \"checksums=verified\" in ds.verify()
srv = ds.serve()
assert srv.count((-180,-85,180,85)) == 2
assert ds.count((-180,-85,180,85)) == 2  # by the library, in this process
assert srv.counts_tile(0,0,0).points == 2
srv.stop()
# Also prove Linux PR_SET_PDEATHSIG kills gpstiles serve immediately on abrupt parent SIGKILL!
child = subprocess.Popen([sys.executable, \"-c\", f\"import gpstiles as gt, time; s = gt.open({str(ds.path)!r}).serve(); print(s._proc.pid, flush=True); time.sleep(60)\"], stdout=subprocess.PIPE, text=True)
gpid = int(child.stdout.readline().strip())
os.kill(child.pid, signal.SIGKILL)
child.wait(timeout=5)
for _ in range(30):
    try:
        os.kill(gpid, 0)
        time.sleep(0.05)
    except ProcessLookupError:
        break
else:
    raise AssertionError(f\"gpstiles pid {gpid} survived parent SIGKILL!\")
ds.close()
print(\"OK\", gt.binary_version(), \"pdeathsig=verified\")'
            " 2>&1) || fail "manylinux_2_28 ($arch) wheel build/smoke failed: $w_out"
            ok "manylinux_2_28 ($arch) wheel built, size-gated, SHA-256+LICENSE checked & smoke-tested ($(echo "$w_out" | tail -n 1))"
        else
            echo "  SKIPPED (manylinux_2_28 $arch wheel): image not present locally"
            skipped=1
        fi
    done
else
    echo "  SKIPPED (manylinux_2_28 wheel): Docker unavailable"
    skipped=1
fi

# 6. Verify docs/VERIFY.md, SECURITY.md, and .github/workflows/wheels.yml exist and are non-empty.
for f in docs/VERIFY.md SECURITY.md .github/workflows/wheels.yml examples/gpstiles-counts.js examples/maplibre.html examples/deckgl.html; do
    [ -s "$ROOT/$f" ] || fail "missing or empty deliverable: $f"
done
ok "docs/VERIFY.md, SECURITY.md, wheels.yml, and examples/ verified"

if [ "$skipped" -ne 0 ]; then
    echo "STEP 34 VALIDATION PASSED (WITH SKIPPED CHECKS)"
else
    echo "STEP 34 VALIDATION PASSED"
fi

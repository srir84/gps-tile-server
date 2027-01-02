#!/usr/bin/env node
// conformance.mjs: Node conformance suite for Step 36 browser-local WASM reader.
// Runs the exact wasm/dist/gpstiles.{js,wasm} artifact against:
//  1) All reader golden vectors in tests/golden/format/ (gpt, gpt2, GPSCNT1 counts, .gpsm)
//  2) 2,400 seeded requests plus polygons vs native `gpstiles serve` (tiles PNG/diff, .counts tokens, /count, /histogram,
//     /hotspots, /export.csv, /values, /tilejson.json, /api/datasets), and points in zones (/zonal, step 48)
//  3) 100-flip fail-closed corruption parity vs native `gpstiles verify` + sticky latches
//  4) Simulated NotReadableError (-EIO) fail-closed mutation latch.
"use strict";

import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { createRequire } from "node:module";
import vm from "node:vm";
import zlib from "node:zlib";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, "../..");
const BIN = process.env.GPSTILES_BIN || path.join(ROOT, "build", "gpstiles");
const WASM_JS = path.join(ROOT, "wasm", "dist", "gpstiles.js");

const require = createRequire(import.meta.url);
const createGpstiles = require(WASM_JS);

const enc = new TextEncoder();
const dec = new TextDecoder();

// Deterministic xorshift64* PRNG
function makeRng(seed) {
  let s = BigInt(seed);
  return {
    u64() {
      s ^= s >> 12n;
      s ^= (s << 25n) & 0xffffffffffffffffn;
      s ^= s >> 27n;
      return (s * 0x2545f4914f6cdd1dn) & 0xffffffffffffffffn;
    },
    int(lo, hi) {
      return lo + Number(this.u64() % BigInt(hi - lo + 1));
    },
    float(lo, hi) {
      const f = Number(this.u64() >> 11n) / 9007199254740992.0;
      return lo + f * (hi - lo);
    },
  };
}

// Pure-JS PNG decoder (8-bit indexed PLTE+tRNS & 32-bit RGBA) so pixel parity is checked even if zlibVersion() differs.
function decodePngRgba(buf) {
  assert.ok(buf.length >= 33, "PNG too short");
  assert.deepEqual(buf.subarray(0, 8), Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), "bad PNG sig");
  let off = 8, w = 0, h = 0, bitDepth = 0, colorType = 0;
  let plte = null, trns = null;
  const idats = [];
  while (off + 12 <= buf.length) {
    const len = buf.readUInt32BE(off);
    const type = buf.subarray(off + 4, off + 8).toString("ascii");
    const data = buf.subarray(off + 8, off + 8 + len);
    const crcWant = buf.readUInt32BE(off + 8 + len);
    const crcGot = zlib.crc32(buf.subarray(off + 4, off + 8 + len)) >>> 0;
    assert.equal(crcGot, crcWant, `PNG CRC mismatch on ${type}`);
    off += 12 + len;
    if (type === "IHDR") {
      w = data.readUInt32BE(0);
      h = data.readUInt32BE(4);
      bitDepth = data[8];
      colorType = data[9];
    } else if (type === "PLTE") {
      plte = data;
    } else if (type === "tRNS") {
      trns = data;
    } else if (type === "IDAT") {
      idats.push(data);
    } else if (type === "IEND") {
      break;
    }
  }
  assert.equal(w, 256);
  assert.equal(h, 256);
  assert.equal(bitDepth, 8);
  const raw = zlib.inflateSync(Buffer.concat(idats));
  const bpp = colorType === 3 ? 1 : 4;
  const stride = w * bpp;
  assert.equal(raw.length, h * (1 + stride));
  const recon = Buffer.alloc(h * stride);
  for (let y = 0; y < h; y++) {
    const f = raw[y * (1 + stride)];
    const srcOff = y * (1 + stride) + 1;
    const dstOff = y * stride;
    for (let i = 0; i < stride; i++) {
      const x = raw[srcOff + i];
      const a = i >= bpp ? recon[dstOff + i - bpp] : 0;
      const b = y > 0 ? recon[dstOff - stride + i] : 0;
      const c = y > 0 && i >= bpp ? recon[dstOff - stride + i - bpp] : 0;
      let val = x;
      if (f === 1) val = (x + a) & 0xff;
      else if (f === 2) val = (x + b) & 0xff;
      else if (f === 3) val = (x + ((a + b) >> 1)) & 0xff;
      else if (f === 4) {
        const p = a + b - c;
        const pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        const pr = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        val = (x + pr) & 0xff;
      }
      recon[dstOff + i] = val;
    }
  }
  if (colorType === 6) return recon;
  assert.equal(colorType, 3, `unexpected colorType ${colorType}`);
  assert.ok(plte, "missing PLTE");
  const rgba = Buffer.alloc(w * h * 4);
  for (let i = 0; i < w * h; i++) {
    const idx = recon[i];
    rgba[i * 4] = plte[idx * 3];
    rgba[i * 4 + 1] = plte[idx * 3 + 1];
    rgba[i * 4 + 2] = plte[idx * 3 + 2];
    rgba[i * 4 + 3] = trns && idx < trns.length ? trns[idx] : 255;
  }
  return rgba;
}

// Extract raw uncompressed GPSCNT1 token stream + header fields for byte-exact token comparison.
function unpackCountsTokens(buf) {
  assert.ok(buf.length >= 80, "counts payload < 80 B");
  assert.equal(buf.subarray(0, 8).toString("latin1"), "GPSCNT1\0");
  const codec = buf[11];
  const z = buf[12];
  const flags = buf[13];
  const x = buf.readUInt32LE(16);
  const y = buf.readUInt32LE(20);
  const t0 = buf.readBigInt64LE(24);
  const t1 = buf.readBigInt64LE(32);
  const points = buf.readBigUInt64LE(40);
  const maxCell = buf.readBigUInt64LE(48);
  const rawLen = buf.readUInt32LE(56);
  const rawCrc = buf.readUInt32LE(60);
  const bodyLen = buf.readUInt32LE(64), decimals = buf[14], base = buf.readBigInt64LE(68); // of a column's sums, step 50
  assert.equal(buf.length, 80 + bodyLen);
  const body = buf.subarray(80);
  const tokens = codec === 1 ? zlib.inflateSync(body) : Buffer.from(body);
  assert.equal(tokens.length, rawLen);
  assert.equal(zlib.crc32(tokens) >>> 0, rawCrc);
  return { codec, z, flags, x, y, t0, t1, points, maxCell, rawLen, rawCrc, decimals, base, tokens }; // not bodyLen: another zlib makes another one
}

function httpGet(port, reqPath, method = "GET", headers = {}) {
  return new Promise((resolve, reject) => {
    const req = http.request({ host: "127.0.0.1", port, path: reqPath, method, headers }, (res) => {
      const chunks = [];
      res.on("data", (c) => chunks.push(c));
      res.on("end", () => resolve({ status: res.statusCode, headers: res.headers, body: Buffer.concat(chunks) }));
    });
    req.on("error", reject);
    req.end();
  });
}

async function startServer(files) {
  const proc = spawn(BIN, ["serve", "--port", "0", ...files], { stdio: ["ignore", "pipe", "pipe"] });
  let errOut = "";
  proc.stderr.on("data", (d) => { errOut += d.toString(); });
  const port = await new Promise((resolve, reject) => {
    let buf = "";
    const onData = (d) => {
      buf += d.toString();
      const nl = buf.indexOf("\n");
      if (nl >= 0) {
        const line = buf.slice(0, nl).trim();
        proc.stdout.off("data", onData);
        const m = line.match(/http:\/\/127\.0\.0\.1:(\d+)/);
        if (!m) reject(new Error(`unexpected server line: ${line} stderr=${errOut}`));
        else resolve(Number(m[1]));
      }
    };
    proc.stdout.on("data", onData);
    proc.on("exit", (code) => reject(new Error(`server exited ${code}: ${errOut}`)));
  });
  return {
    port,
    stop() {
      return new Promise((resolve) => {
        if (proc.exitCode !== null) return resolve();
        proc.once("exit", () => resolve());
        proc.kill("SIGTERM");
      });
    },
  };
}

async function main() {
  // Handle table for synchronous Node fs.readSync backing WASM gpsRead().
  let nextHandle = 1;
  const fds = new Map(); // handle -> { fd, size, failNext }
  let mod = null;

  function gpsRead(handle, ptr, len, offBig) {
    const entry = fds.get(handle);
    if (!entry) return -9; // -EBADF
    if (entry.failIo) return -5; // -EIO
    const off = Number(offBig);
    if (!Number.isSafeInteger(off) || off < 0 || off > entry.size) return -5;
    if (len === 0) return 0;
    const avail = Math.min(len, entry.size - off);
    if (avail <= 0) return 0;
    try {
      const view = mod.HEAPU8.subarray(ptr, ptr + avail);
      return fs.readSync(entry.fd, view, 0, avail, off);
    } catch {
      return -5;
    }
  }

  mod = await createGpstiles({ gpsRead });
  const wasmZlib = mod.UTF8ToString(mod._gpsw_zlib_version());

  function openFsHandle(filePath) {
    const fd = fs.openSync(filePath, "r");
    const st = fs.fstatSync(fd);
    const h = nextHandle++;
    fds.set(h, { fd, size: st.size, failIo: false });
    return { handle: h, size: st.size };
  }
  function closeFsHandle(h) {
    const e = fds.get(h);
    if (e) {
      fs.closeSync(e.fd);
      fds.delete(h);
    }
  }
  function withCString(str, fn) {
    const b = enc.encode(str);
    const p = mod._gpsw_alloc(b.length + 1);
    assert.ok(p !== 0, "wasm OOM");
    try {
      mod.HEAPU8.set(b, p);
      mod.HEAPU8[p + b.length] = 0;
      return fn(p);
    } finally {
      mod._gpsw_free(p);
    }
  }
  function withBytes(buf, fn) {
    const p = mod._gpsw_alloc(Math.max(1, buf.length));
    assert.ok(p !== 0, "wasm OOM");
    try {
      if (buf.length > 0) mod.HEAPU8.set(buf, p);
      return fn(p, buf.length);
    } finally {
      mod._gpsw_free(p);
    }
  }
  // The bytes that the last call has made
  function takeOut() {
    const ptr = mod._gpsw_out_ptr() >>> 0, copy = Buffer.from(mod.HEAPU8.subarray(ptr, ptr + (mod._gpsw_out_len() >>> 0)));
    mod._gpsw_out_clear();
    return copy;
  }
  function lastErr() {
    return mod.UTF8ToString(mod._gpsw_last_error() >>> 0);
  }
  // One whole request to one dataset, asked as wasm/worker.js does it
  function askWasm(ds, target, { method = "GET", tags = "", scheme = "http", host = "localhost" } = {}) {
    const texts = [method, target, tags, scheme, host], headers = {};
    const call = (...p) => (p.length < texts.length ? withCString(texts[p.length], (next) => call(...p, next)) : mod._gpsw_ask(ds, ...p));
    const status = call(), why = lastErr();
    for (const line of mod.UTF8ToString(mod._gpsw_head()).split("\r\n")) {
      const at = line.indexOf(": ");
      if (at > 0) headers[line.slice(0, at).toLowerCase()] = line.slice(at + 2);
    }
    return { status, why, headers, body: takeOut() };
  }

  // ---- 1. All golden vectors of the formats that the reader reads ----
  const gdir = path.join(ROOT, "tests", "golden", "format");
  const manifest = JSON.parse(fs.readFileSync(path.join(gdir, "manifest.json"), "utf8"));
  let goldenGpt = 0, goldenCounts = 0, goldenManifest = 0, goldenPtsSkipped = 0, goldenSidecars = 0, goldenTables = 0;
  for (const c of manifest.cases) {
    const fpath = path.join(gdir, c.file);
    if (c.kind === "pts" || c.kind === "pts_timed") {
      goldenPtsSkipped++;
      continue;
    }
    if (c.kind === "gpt" || c.kind === "gpt2") {
      goldenGpt++;
      const { handle, size } = openFsHandle(fpath);
      try {
        const vrc = mod._gpsw_verify_handle(handle, BigInt(size));
        if (c.expect === "ok") {
          if ((c.sections || []).every((name) => ["TORD", "SECS", "VALS", "TRAK"].includes(name))) {
            assert.equal(vrc, 0, `golden ${c.name} failed verify: ${lastErr()}`);
            const info = JSON.parse(takeOut().toString("utf8"));
            assert.equal(info.points, c.count, `golden ${c.name} count`);
          } else { // a newer program's: it can be read, but not all of it can be checked
            assert.notEqual(vrc, 0, `golden ${c.name}: verify says nothing about a part that it can't check`);
            assert.match(lastErr(), /a section [A-Z]{4}, which this program doesn't know\. The rest is right/);
          }
          const ds = withCString("g", (idp) => mod._gpsw_open(handle, BigInt(size), idp, 0));
          assert.ok(ds !== 0, `golden ${c.name} open failed: ${lastErr()}`);
          assert.equal(mod._gpsw_info_json(ds), 0);
          const dsInfo = JSON.parse(takeOut().toString("utf8"));
          assert.equal(dsInfo.points, c.count);
          mod._gpsw_close(ds);
        } else {
          assert.notEqual(vrc, 0, `negative golden ${c.name} was accepted by WASM verify!`);
          // Some of these must not even be opened (as in tests/unit/test_format_golden.c); the rest is found when its bytes are used, or by verify alone.
          const openErr = c.error_match || "", atOnce = c.name.startsWith("gpt2_values_")
            ? /head of the list|wrong name|can't be what|too long, or empty|don't fill their room|behind the last name|out of order$|isn't UTF-8|control character|more than 64 bits|sum of all points|chunk 0 CRC-32|no room for the pages|without times/.test(openErr) && !openErr.startsWith("points 0")
            : c.name.startsWith("gpt2_tracks_") ? /more than 2\^32|without the points' seconds|names no category|chunk 0 CRC-32|no room for the pages/.test(openErr)
            : /magic|version|flag|reserved|later bucket|the one for buckets|outside the epoch slot|grid_anchor|header CRC|directory CRC|pyramid index|alignment padding|wm_bits|max_pixel|gap or overlap/i.test(openErr);
          if (atOnce) {
            const badDs = withCString("bad", (idp) => mod._gpsw_open(handle, BigInt(size), idp, 0));
            assert.equal(badDs, 0, `negative golden ${c.name} (${openErr}) unexpectedly opened!`);
          }
        }
      } finally {
        closeFsHandle(handle);
      }
    } else if (c.kind === "counts") {
      goldenCounts++;
      const raw = fs.readFileSync(fpath);
      const rc = withBytes(raw, (p, n) => mod._gpsw_verify_counts_wire(p, n, 0));
      if (c.expect === "ok") {
        assert.equal(rc, 0, `golden counts ${c.name} failed: ${lastErr()}`);
        const hdr = JSON.parse(takeOut().toString("utf8"));
        assert.equal(hdr.z, c.z);
        assert.equal(hdr.x, c.x);
        assert.equal(hdr.y, c.y);
        assert.equal(hdr.codec, c.codec);
        assert.equal(hdr.t0, c.t0);
        assert.equal(hdr.t1, c.t1);
        assert.equal(hdr.points, c.count);
        assert.equal(hdr.max_cell, c.max_cell);
        if (c.nz_sample) {
          const crc = withBytes(raw, (p, n) => mod._gpsw_verify_counts_wire(p, n, 1));
          assert.equal(crc, 0);
          const cellsBuf = takeOut();
          assert.equal(cellsBuf.length, 65536 * 8);
          const dv = new DataView(cellsBuf.buffer, cellsBuf.byteOffset, cellsBuf.byteLength);
          const mortonToRowMajor = (m) => {
            let x = 0, y = 0;
            for (let b = 0; b < 8; b++) {
              x |= ((m >> (2 * b)) & 1) << b;
              y |= ((m >> (2 * b + 1)) & 1) << b;
            }
            return (y << 8) | x;
          };
          for (const [idxStr, wantVal] of Object.entries(c.nz_sample)) {
            const rm = mortonToRowMajor(Number(idxStr));
            const gotVal = dv.getBigUint64(rm * 8, true);
            assert.equal(gotVal, BigInt(wantVal), `counts ${c.name} morton cell ${idxStr} (rm ${rm})`);
          }
        }
      } else {
        assert.notEqual(rc, 0, `negative golden counts ${c.name} accepted by WASM!`);
        const rcCells = withBytes(raw, (p, n) => mod._gpsw_verify_counts_wire(p, n, 1));
        assert.notEqual(rcCells, 0, `negative golden counts ${c.name} accepted with return_cells=1!`);
      }
    } else if (c.kind === "manifest") {
      goldenManifest++;
      const raw = fs.readFileSync(fpath);
      const rc = withBytes(raw, (p, n) => mod._gpsw_manifest_filenames(p, n));
      if (c.expect === "ok") {
        assert.equal(rc, 0, `golden manifest ${c.name} failed: ${lastErr()}`);
        const names = JSON.parse(takeOut().toString("utf8"));
        assert.ok(Array.isArray(names) && names.length === c.seg_count + (c.rollup_covers ? 1 : 0), `golden manifest ${c.name} files`);
      } else {
        assert.notEqual(rc, 0, `negative golden manifest ${c.name} accepted by WASM!`);
      }
    } else if (c.kind === "sidecar") {
      // Only their first 512 bytes: tests/e2e/test_remote.py opens them and asks them questions.
      goldenSidecars++;
      const raw = fs.readFileSync(fpath);
      const rc = withBytes(raw, (p, n) => mod._gpsw_remote_info(p, n));
      if (/^sidecar_n(0[1-8]|1[01]|4[89]|50|8[6-8]|10[0-3])_/.test(c.name)) assert.notEqual(rc, 0, `golden sidecar ${c.name} accepted by WASM!`);
      else {
        assert.equal(rc, 0, `golden sidecar ${c.name} failed: ${lastErr()}`);
        assert.equal(JSON.parse(takeOut().toString("utf8")).bytes, raw.length + (c.name === "sidecar_n09_cut_off" ? 1 : 0));
      }
    } else if (c.kind === "zone_table") {
      // As tests/unit/test_format_golden.c does it with the native program. The reader never counts again, so it can't see what only that finds.
      goldenTables++;
      const data = openFsHandle(path.join(gdir, c.parent)), table = openFsHandle(fpath), what = c.name.split("_")[1];
      const ds = withCString("d", (p) => mod._gpsw_open(data.handle, BigInt(data.size), p, 0));
      assert.ok(ds, c.parent);
      const step = JSON.parse((mod._gpsw_info_json(ds), takeOut())).time?.step || 0;
      assert.equal(mod._gpsw_zone_files(ds), c.parent.endsWith(".gpt2") ? 1 : 0);
      // Which data a table belongs to is asked without reading its zones' names: opening it does that.
      assert.equal(mod._gpsw_zone_file(ds, table.handle, BigInt(table.size)), what === "open" && !/_zones_name(s_crc)?$/.test(c.name) ? -1 : 0, c.name);
      const opened = withCString("s", (n) => withBytes(Buffer.from(new Int32Array([table.handle]).buffer), (h) =>
        withBytes(Buffer.from(new BigUint64Array([BigInt(table.size)]).buffer), (s) => mod._gpsw_zone_open(ds, n, h, s))));
      assert.equal(opened, what === "open" ? 404 : 0, `${c.name}: ${lastErr()}`);
      if (opened === 0) {
        const all = askWasm(ds, `/api/datasets/d/zonal?zones=s${step ? `&every=${step}` : ""}`);
        assert.equal(all.status, what === "use" ? 500 : 200, `${c.name}: ${all.why}`);
        if (what === "of") assert.equal(zlib.crc32(all.body) >>> 0, c.answer_crc32, c.name); // the text that tools/format_ref.py gives
        assert.equal(askWasm(ds, "/api/datasets/d/zonal?zones=s&format=gpzone").status, what === "shapes" ? 500 : 200, c.name);
      }
      mod._gpsw_close(ds);
      closeFsHandle(data.handle);
      if (opened !== 0) closeFsHandle(table.handle);
    }
  }
  assert.equal(goldenGpt, 225, "expected 225 gpt/gpt2 golden vectors");
  assert.equal(goldenSidecars, 113, "expected 113 sidecar golden vectors");
  assert.equal(goldenTables, 95, "expected 95 golden tables of zones");
  assert.equal(goldenCounts, 40, "expected 40 counts golden vectors");
  assert.equal(goldenManifest, 56, "expected 56 manifest golden vectors");
  console.log(`  ok  WASM verified all ${goldenGpt + goldenCounts + goldenManifest + goldenSidecars + goldenTables} reader golden vectors (${goldenGpt} gpt/gpt2 + ${goldenCounts} GPSCNT1 + ${goldenManifest} .gpsm + ${goldenSidecars} .gpri + ${goldenTables} .gpzt, ${goldenPtsSkipped} pts skipped)`);

  // ---- 2. Build deterministic v1, v2 untimed, and dense v2 timed (with pyramid + WM) test files ----
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "gpstiles-wasm-conf-"));
  try {
    const rng = makeRng(20260336n);
    const fRawTimed = path.join(tmp, "dense_timed.bin");
    const fPtsTimed = path.join(tmp, "dense_timed.pts");
    const fGpt2Timed = path.join(tmp, "dense-timed.gpt2");
    const fRawPlain = path.join(tmp, "plain.bin");
    const fPtsPlain = path.join(tmp, "plain.pts");
    const fGpt1Plain = path.join(tmp, "plain-v1.gpt");
    const fGpt2Untimed = path.join(tmp, "untimed-v2.gpt2");

    // 145,000 timed points: 135,000 clustered around NYC (forces dense pyramid >= 131,072!) + 10,000 global sparse
    const N_TIMED = 145000;
    const tBase = 1700000000;
    const tStep = 300;
    const bufTimed = Buffer.alloc(N_TIMED * 24);
    for (let i = 0; i < N_TIMED; i++) {
      let lon, lat;
      if (i < 135000) {
        lon = -74.05 + rng.float(0, 0.15);
        lat = 40.68 + rng.float(0, 0.14);
      } else {
        lon = rng.float(-179.5, 179.5);
        lat = rng.float(-70.0, 70.0);
      }
      const ts = BigInt(tBase + rng.int(0, 99) * tStep);
      bufTimed.writeDoubleLE(lon, i * 24);
      bufTimed.writeDoubleLE(lat, i * 24 + 8);
      bufTimed.writeBigInt64LE(ts, i * 24 + 16);
    }
    fs.writeFileSync(fRawTimed, bufTimed);
    execFileSync(BIN, ["import", "--raw", "24", "--strict", "-o", fPtsTimed, fRawTimed]);
    execFileSync(BIN, ["build", "--time-step", String(tStep), "-o", fGpt2Timed, fPtsTimed]);
    const fGpt2Both = path.join(tmp, "dense-both.gpt2"); // the same points, in the order of time, too (step 47)
    execFileSync(BIN, ["build", "--time-step", String(tStep), "--by-time", "-o", fGpt2Both, fPtsTimed]);

    // The same places with times at any second, and a file that keeps these, by place and by time (step 49)
    const fGpt2Exact = path.join(tmp, "dense-exact.gpt2");
    for (let i = 0; i < N_TIMED; i++) bufTimed.writeBigInt64LE(bufTimed.readBigInt64LE(i * 24 + 16) + BigInt(rng.int(0, tStep - 1)), i * 24 + 16);
    fs.writeFileSync(path.join(tmp, "dense_exact.bin"), bufTimed);
    execFileSync(BIN, ["import", "--raw", "24", "--strict", "-o", path.join(tmp, "dense_exact.pts"), path.join(tmp, "dense_exact.bin")]);
    execFileSync(BIN, ["build", "--time-step", String(tStep), "--seconds", "--by-time", "-o", fGpt2Exact, path.join(tmp, "dense_exact.pts")]);

    // 30,000 ships with a speed and a kind, some without one (step 50)
    const fGpt2Cargo = path.join(tmp, "cargo.gpt2"), kinds = ["Cargo", "Tanker", "a, b", "Tug; 50% off", "Fähre"];
    fs.writeFileSync(path.join(tmp, "cargo.csv"), ["lon,lat,time,speed,kind", ...Array.from({ length: 30000 }, () => [
      rng.float(-74.05, -73.90).toFixed(6), rng.float(40.68, 40.82).toFixed(6), tBase + rng.int(0, 100 * tStep - 1),
      rng.int(0, 5) ? (rng.int(0, 450) / 10).toFixed(1) : "", `"${kinds[rng.int(0, kinds.length)] ?? ""}"`].join(","))].join("\n") + "\n");
    execFileSync(BIN, ["import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "speed=speed:1:0..60", "--category", "kind=kind",
      "-o", path.join(tmp, "cargo.pts"), path.join(tmp, "cargo.csv")]);
    execFileSync(BIN, ["build", "--time-step", String(tStep), "-o", fGpt2Cargo, path.join(tmp, "cargo.pts")]);
    execFileSync(BIN, ["build", "--time-step", String(tStep), "--tracks", "kind", "-o", path.join(tmp, "voyages.gpt2"), path.join(tmp, "cargo.pts")]);

    // 8,000 untimed points for v1 .gpt & untimed v2 .gpt2
    const N_PLAIN = 8000;
    const bufPlain = Buffer.alloc(N_PLAIN * 16);
    for (let i = 0; i < N_PLAIN; i++) {
      const lon = -122.6 + rng.float(0, 0.6);
      const lat = 37.5 + rng.float(0, 0.6);
      bufPlain.writeDoubleLE(lon, i * 16);
      bufPlain.writeDoubleLE(lat, i * 16 + 8);
    }
    fs.writeFileSync(fRawPlain, bufPlain);
    execFileSync(BIN, ["import", "--raw", "16", "--strict", "-o", fPtsPlain, fRawPlain]);
    execFileSync(BIN, ["build", "--format", "v1", "-o", fGpt1Plain, fPtsPlain]);
    execFileSync(BIN, ["build", "-o", fGpt2Untimed, fPtsPlain]);

    // Verify native file actually built a dense pyramid + WM!
    const vOut = execFileSync(BIN, ["verify", fGpt2Timed], { encoding: "utf8" }).trim();
    assert.ok(vOut.includes("time=yes") && !vOut.includes("pyramid_tiles=0"), `expected dense timed pyramid: ${vOut}`);

    // Build a 2-segment cross-slot .gpsm manifest (slot 0 + slot 1 on grid tBase:tStep) for Step 38 parity!
    const manDir = path.join(tmp, "mandir");
    fs.mkdirSync(manDir);
    const fManSeg0 = path.join(tmp, "man_s0.gpt2");
    const fManSeg1 = path.join(tmp, "man_s1.gpt2");
    const fManGpsm = path.join(manDir, "multi-seg.gpsm");
    for (let s = 0; s < 2; s++) {
      const fRaw = path.join(tmp, `man_s${s}.bin`);
      const fPts = path.join(tmp, `man_s${s}.pts`);
      const fOut = s === 0 ? fManSeg0 : fManSeg1;
      const nSeg = 4000;
      const bSeg = Buffer.alloc(nSeg * 24);
      const slotEpoch = tBase + s * 65536 * tStep;
      for (let i = 0; i < nSeg; i++) {
        const lon = -74.05 + rng.float(0, 0.15);
        const lat = 40.68 + rng.float(0, 0.14);
        const ts = BigInt(slotEpoch + rng.int(5, 45) * tStep);
        bSeg.writeDoubleLE(lon, i * 24);
        bSeg.writeDoubleLE(lat, i * 24 + 8);
        bSeg.writeBigInt64LE(ts, i * 24 + 16);
      }
      fs.writeFileSync(fRaw, bSeg);
      execFileSync(BIN, ["import", "--raw", "24", "--strict", "-o", fPts, fRaw]);
      execFileSync(BIN, ["build", "--grid", `${tBase}:${tStep}`, "--slot", String(s), "-o", fOut, fPts]);
    }
    execFileSync(BIN, ["manifest", "add", fManGpsm, fManSeg0, fManSeg1]);
    // The same two segments with a rollup (step 41)
    const rolledDir = path.join(tmp, "rolleddir");
    fs.mkdirSync(rolledDir);
    const fRolledGpsm = path.join(rolledDir, "multi-rolled.gpsm");
    execFileSync(BIN, ["manifest", "add", fRolledGpsm, fManSeg0, fManSeg1]);
    execFileSync(BIN, ["merge", "--rollup", fRolledGpsm]);

    // Optionally include real T-Drive 10.1M timed dataset if present locally!
    const dsFiles = [
      { id: "plain-v1", path: fGpt1Plain, timed: false, bounds: [-122.6, 37.5, -122.0, 38.1] },
      { id: "untimed-v2", path: fGpt2Untimed, timed: false, bounds: [-122.6, 37.5, -122.0, 38.1] },
      { id: "dense-timed", path: fGpt2Timed, timed: true, tMin: tBase, tStep, tBuckets: 100, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "dense-both", path: fGpt2Both, timed: true, tMin: tBase, tStep, tBuckets: 100, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "dense-exact", path: fGpt2Exact, timed: true, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "cargo", path: fGpt2Cargo, timed: true, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "voyages", path: path.join(tmp, "voyages.gpt2"), timed: true, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "multi-seg", path: fManGpsm, timed: true, isManifest: true, manDir, files: 2, bounds: [-74.05, 40.68, -73.90, 40.82] },
      { id: "multi-rolled", path: fRolledGpsm, timed: true, isManifest: true, manDir: rolledDir, files: 3, bounds: [-74.05, 40.68, -73.90, 40.82] },
    ];
    const tdrivePath = path.join(ROOT, "data", "build", "tdrive-timed.gpt2");
    if (fs.existsSync(tdrivePath)) {
      dsFiles.push({ id: "tdrive-timed", path: tdrivePath, timed: true, bounds: [116.1, 39.7, 116.7, 40.2], realData: true });
    }

    const srv = await startServer(dsFiles.map((d) => d.path));
    const opened = new Map();
    try {
      // Open all datasets in WASM (both single files and multi-segment .gpsm manifests)
      for (const d of dsFiles) {
        let handle = -1;
        let segHandles = [];
        let dsPtr = 0;
        if (d.isManifest) {
          const manBytes = fs.readFileSync(d.path);
          const fnRc = withBytes(manBytes, (p, n) => mod._gpsw_manifest_filenames(p, n));
          assert.equal(fnRc, 0, `manifest_filenames failed for ${d.id}: ${lastErr()}`);
          const names = JSON.parse(takeOut().toString("utf8"));
          assert.equal(names.length, d.files);
          const segSizes = [];
          for (const nm of names) {
            const fh = openFsHandle(path.join(d.manDir, nm));
            segHandles.push(fh.handle);
            segSizes.push(BigInt(fh.size));
          }
          const hPtr = mod._gpsw_alloc(segHandles.length * 4);
          const sPtr = mod._gpsw_alloc(segSizes.length * 8);
          try {
            const dvH = new DataView(mod.HEAPU8.buffer, hPtr, segHandles.length * 4);
            const dvS = new DataView(mod.HEAPU8.buffer, sPtr, segSizes.length * 8);
            for (let i = 0; i < segHandles.length; i++) {
              dvH.setInt32(i * 4, segHandles[i], true);
              dvS.setBigUint64(i * 8, segSizes[i], true);
            }
            dsPtr = withBytes(manBytes, (mp, ml) =>
              withCString(d.id, (idp) => mod._gpsw_open_manifest(mp, ml, hPtr, sPtr, segHandles.length, idp))
            );
          } finally {
            mod._gpsw_free(hPtr);
            mod._gpsw_free(sPtr);
          }
          assert.ok(dsPtr !== 0, `WASM failed to open manifest ${d.id}: ${lastErr()}`);
        } else {
          const fh = openFsHandle(d.path);
          handle = fh.handle;
          dsPtr = withCString(d.id, (idp) => mod._gpsw_open(handle, BigInt(fh.size), idp, 0));
          assert.ok(dsPtr !== 0, `WASM failed to open ${d.id}: ${lastErr()}`);
        }
        assert.equal(mod._gpsw_info_json(dsPtr), 0);
        const info = JSON.parse(takeOut().toString("utf8"));
        if (info.time) {
          d.tMin = info.time.min;
          d.tMax = info.time.max;
          d.tStep = info.time.step;
          d.tBuckets = Math.floor((d.tMax - d.tMin) / d.tStep) + 1;
        }
        opened.set(d.id, { ...d, handle, segHandles, dsPtr, info });
      }

      // Check /api/datasets + detect whether native zlibVersion() matches WASM zlibVersion()
      const natDsResp = await httpGet(srv.port, "/api/datasets");
      assert.equal(natDsResp.status, 200);
      const natDsDoc = JSON.parse(natDsResp.body.toString("utf8"));
      const natById = new Map(natDsDoc.datasets.map((x) => [x.id, x]));
      // Probe if v tags match (only differ when zlibVersion() differs across host vs Emscripten port)
      const denseNat = natById.get("dense-timed");
      const denseWasm = opened.get("dense-timed").info;
      const zlibExactMatch = denseNat.v === denseWasm.v;
      console.log(`  ok  WASM zlibVersion=${wasmZlib} (${zlibExactMatch ? "byte-exact zlib match with native" : "different zlib build from host: verifying byte-exact token streams + decoded RGBA pixels"})`);

      // Asks both sides the same; the status, the body and what the head says about it must be the same. Each has its own version (v) of the data, and
      // makes other bytes of the same picture or tokens, if the zlib inside differs.
      const about = ["content-type", "content-disposition", "x-points", "x-points-a", "x-points-b", "x-total-points", "x-rows"];
      async function compare(d, target) {
        const nat = await httpGet(srv.port, target), got = askWasm(d.dsPtr, target, { host: `127.0.0.1:${srv.port}` });
        assert.deepEqual([nat.status, got.status], [200, 200], `${target}: native ${nat.body.toString("utf8", 0, 200)}, wasm ${got.why}`);
        for (const name of about) assert.equal(got.headers[name], nat.headers[name], `${name} of ${target}`);
        const { v } = natById.get(d.id), read = target.startsWith("/tiles/") ? (/\.counts/.test(target) ? unpackCountsTokens : decodePngRgba)
          : (body) => [v, d.info.v].reduce((said, version) => (version ? said.replaceAll(version, "V") : said), body.toString("utf8"));
        if (zlibExactMatch) {
          assert.ok(got.body.equals(nat.body), `another body: ${target}`);
          assert.equal(got.headers.etag, nat.headers.etag, target);
        } else assert.deepEqual(read(got.body), read(nat.body), target);
      }

      // Compare /api/datasets, /api/datasets/ID & /tilejson.json for EVERY dataset
      for (const d of opened.values()) {
        const natMeta = structuredClone(natById.get(d.id));
        const wasmMeta = structuredClone(d.info);
        if (!zlibExactMatch) { delete natMeta.v; delete wasmMeta.v; }
        assert.deepEqual(wasmMeta, natMeta, `metadata mismatch for ${d.id}`);

        for (const target of [`/api/datasets/${d.id}/tilejson.json`, `/api/datasets/${d.id}`]) await compare(d, target);
      }

      // Helper: pick a tile covering dataset bounds at zoom z
      function tileForLonLat(lon, lat, z) {
        const n = 2 ** z;
        const x = Math.min(n - 1, Math.max(0, Math.floor(((lon + 180) / 360) * n)));
        const rad = (lat * Math.PI) / 180;
        const y = Math.min(n - 1, Math.max(0, Math.floor(((1 - Math.asinh(Math.tan(rad)) / Math.PI) / 2) * n)));
        return { z, x, y };
      }
      function randWindow(d) {
        const a = rng.int(0, d.tBuckets - 1);
        const b = rng.int(a, Math.min(d.tBuckets - 1, a + rng.int(0, Math.max(1, Math.floor(d.tBuckets / 4)))));
        return [BigInt(d.tMin + a * d.tStep), BigInt(d.tMin + b * d.tStep)];
      }
      function randBox(d) {
        const [w0, s0, e0, n0] = d.bounds;
        const lon1 = rng.float(w0 - 0.05, e0 + 0.05);
        const lon2 = rng.float(w0 - 0.05, e0 + 0.05);
        const lat1 = rng.float(s0 - 0.05, n0 + 0.05);
        const lat2 = rng.float(s0 - 0.05, n0 + 0.05);
        const w = Math.max(-180, Math.min(lon1, lon2));
        const e = Math.min(180, Math.max(lon1, lon2));
        const s = Math.max(-85.05, Math.min(lat1, lat2));
        const n = Math.min(85.05, Math.max(lat1, lat2));
        return `${w.toFixed(6)},${s.toFixed(6)},${e.toFixed(6)},${n.toFixed(6)}`;
      }

      const dsList = [...opened.values()];
      const timedList = dsList.filter((d) => d.timed);
      let checked = { counts: 0, png: 0, diffPng: 0, countApi: 0, hist: 0, hotspots: 0, exportCsv: 0 };
      // Chance says which question has a window, not its number: every second one would leave out every second dataset.
      const oneIn = (n) => rng.int(0, n - 1) === 0;
      const asked = new Map();
      const note = (kind, d, useTime) => { const key = `${kind} ${d.id} ${useTime}`; asked.set(key, (asked.get(key) || 0) + 1); };

      // 2a. 700 seeded .counts tiles (untimed & timed, v1 & v2, dense pyramid & sparse)
      for (let i = 0; i < 700; i++) {
        const d = dsList[i % dsList.length];
        const z = rng.int(0, 14);
        const lon = rng.float(d.bounds[0], d.bounds[2]);
        const lat = rng.float(d.bounds[1], d.bounds[3]);
        const { x, y } = tileForLonLat(lon, lat, z);
        const useTime = d.timed && !oneIn(3);
        const [t0, t1] = useTime ? randWindow(d) : [0n, 0n];
        const q = useTime ? `?t0=${t0}&t1=${t1}` : "";
        await compare(d, `/tiles/${d.id}/${z}/${x}/${y}.counts${q}`);
        checked.counts++;
        note("counts", d, useTime);
      }

      // 2b. 500 seeded PNG tiles (untimed, timed, ?max=, and Time Diff ?t0=&t1=&t0b=&t1b=)
      for (let i = 0; i < 500; i++) {
        const d = dsList[i % dsList.length];
        const z = rng.int(0, 14);
        const lon = rng.float(d.bounds[0], d.bounds[2]);
        const lat = rng.float(d.bounds[1], d.bounds[3]);
        const { x, y } = tileForLonLat(lon, lat, z);
        const isDiff = d.timed && oneIn(7);
        const useTime = isDiff || (d.timed && oneIn(2));
        const [t0, t1] = useTime ? randWindow(d) : [0n, 0n];
        const [t0b, t1b] = isDiff ? randWindow(d) : [0n, 0n];
        const maxOv = oneIn(11) ? BigInt(rng.int(10, 5000)) : 0n;
        const qp = [];
        if (useTime) qp.push(`t0=${t0}`, `t1=${t1}`);
        if (isDiff) qp.push(`t0b=${t0b}`, `t1b=${t1b}`);
        if (maxOv > 0n) qp.push(`max=${maxOv}`);
        const q = qp.length ? `?${qp.join("&")}` : "";
        await compare(d, `/tiles/${d.id}/${z}/${x}/${y}.png${q}`);
        note("png", d, isDiff ? "two" : useTime);
        checked[isDiff ? "diffPng" : "png"]++;
      }

      // 2c. 400 seeded /count queries (byte-identical JSON)
      for (let i = 0; i < 400; i++) {
        const d = dsList[i % dsList.length];
        const bbox = randBox(d);
        const useTime = d.timed && oneIn(2);
        const [t0, t1] = useTime ? randWindow(d) : [0n, 0n];
        const q = `bbox=${bbox}` + (useTime ? `&t0=${t0}&t1=${t1}` : "");
        await compare(d, `/api/datasets/${d.id}/count?${q}`);
        checked.countApi++;
        note("count", d, useTime);
      }

      // 2d. 200 seeded /histogram queries (byte-identical JSON)
      const binChoices = [64, 128, 256];
      for (let i = 0; i < 200; i++) {
        const d = timedList[i % timedList.length];
        const bbox = randBox(d);
        const bins = binChoices[rng.int(0, binChoices.length - 1)];
        await compare(d, `/api/datasets/${d.id}/histogram?bbox=${bbox}&bins=${bins}`);
        checked.hist++;
      }

      // 2e. 200 seeded /hotspots queries (normal, timed, diff — byte-identical JSON)
      for (let i = 0; i < 200; i++) {
        const d = dsList[i % dsList.length];
        const bbox = oneIn(10) ? "" : randBox(d);
        const k = rng.int(1, 8);
        const isDiff = d.timed && oneIn(3);
        const useTime = isDiff || (d.timed && oneIn(2));
        const [t0, t1] = useTime ? randWindow(d) : [0n, 0n];
        const [t0b, t1b] = isDiff ? randWindow(d) : [0n, 0n];
        const qp = [`k=${k}`];
        if (bbox) qp.push(`bbox=${bbox}`);
        if (useTime) qp.push(`t0=${t0}`, `t1=${t1}`);
        if (isDiff) qp.push(`t0b=${t0b}`, `t1b=${t1b}`);
        await compare(d, `/api/datasets/${d.id}/hotspots?${qp.join("&")}`);
        checked.hotspots++;
        note("hotspots", d, isDiff ? "two" : useTime);
      }

      // 2f. 100 seeded /export.csv queries (byte-identical CSV + X-Total-Points + X-Rows)
      for (let i = 0; i < 100; i++) {
        const d = dsList[i % dsList.length];
        const bbox = randBox(d);
        const limit = rng.int(1, 200);
        const useTime = d.timed && oneIn(2);
        const incTime = d.timed && oneIn(3);
        const [t0, t1] = useTime ? randWindow(d) : [0n, 0n];
        const qp = [`bbox=${bbox}`, `limit=${limit}`];
        if (useTime) qp.push(`t0=${t0}`, `t1=${t1}`);
        if (incTime) qp.push("include_time=1");
        await compare(d, `/api/datasets/${d.id}/export.csv?${qp.join("&")}`);
        checked.exportCsv++;
        note("export", d, useTime);
      }

      // 2h. 300 questions about values: of all points, by name or by time; counts, rows, pictures and sums of a tile's pixels, with and without conditions; how many different names
      // there are, those with the most points, and the tracks of a file that has them
      const escape = (name) => encodeURIComponent(name.replace(/[%,;]/g, (c) => `%${c.charCodeAt(0).toString(16)}`));
      for (let i = 0; i < 300; i++) {
        const cargo = opened.get(oneIn(2) ? "voyages" : "cargo"), api = `/api/datasets/${cargo.id}`, tracks = cargo.id === "voyages" && oneIn(2);
        const low = rng.int(0, 30), named = kinds.filter(() => oneIn(2)), query = (...parts) => `?${parts.filter(Boolean).join("&")}`;
        const speed = ["speed:any", "speed:", `speed:${low}..${low + rng.int(0, 15)}`, `speed:${low}.5,40..`][rng.int(0, 3)], kind = `kind:${named.map(escape).join()}`;
        const where = oneIn(4) ? "" : `where=${[speed, kind, `${speed};${kind}`][rng.int(0, 2)]}`, of = ["of=speed", "of=kind", ""][rng.int(0, 2)];
        const [t0, t1] = randWindow(cargo), time = oneIn(2) ? `t0=${t0}&t1=${t1}` : "", box = `bbox=${randBox(cargo)}`, split = [oneIn(2) ? "by=kind" : `by=kind&limit=${rng.int(1, 7)}`, `every=${oneIn(2) ? tStep * rng.int(1, 30) : rng.int(50, 5000)}`, ""][rng.int(0, 2)];
        const { z, x, y } = tileForLonLat(rng.float(cargo.bounds[0], cargo.bounds[2]), rng.float(cargo.bounds[1], cargo.bounds[3]), rng.int(8, 16));
        const order = tracks && `order=track${oneIn(2) ? `&every=${rng.int(1, 5000)}` : ""}`;
        await compare(cargo, [`${api}/values${query(oneIn(4) ? "" : box, time, where, of, split, oneIn(3) && "format=csv")}`, `${api}/count${query(box, time, where)}`,
          `${api}/export.csv${query(tracks && oneIn(3) ? "" : box, time, where, order, "include_values=1", oneIn(2) && "include_time=1", `limit=${rng.int(1, 500)}`)}`,
          `/tiles/${cargo.id}/${z}/${x}/${y}.counts${query(time, where, of)}`, `/tiles/${cargo.id}/${z}/${x}/${y}.png${query(time, where)}`][i % 5]);
        checked.tracks = (checked.tracks || 0) + (tracks && i % 5 === 2);
        checked.values = (checked.values || 0) + 1;
      }

      const totalQueries = Object.values(checked).reduce((a, b) => a + b, 0) - checked.tracks;
      assert.ok(totalQueries === 2400 && checked.tracks > 5, JSON.stringify(checked));
      for (const d of dsList) {
        for (const kind of ["counts", "png", "count", "hotspots", "export"]) {
          for (const useTime of d.timed ? [true, false, ...(["png", "hotspots"].includes(kind) ? ["two"] : [])] : [false]) {
            assert.ok(asked.get(`${kind} ${d.id} ${useTime}`) >= 1, `${kind} of ${d.id} was never asked with ${useTime === "two" ? "two windows" : useTime ? "a window" : "no window"}`);
          }
        }
      }
      console.log(`  ok  2,400 seeded native-vs-WASM requests matched 100% (${JSON.stringify(checked)}, datasets=${dsFiles.map((d) => d.id).join(",")})`);

      // 2g. The tags of a tile's answers: one for each thing that can be asked, the same each time, and what a client has isn't sent again
      const dense = opened.get("dense-timed").dsPtr, tagOf = (query, more) => askWasm(dense, `/tiles/dense-timed/4/4/6${query}`, more).headers.etag;
      const tags = [".png", ".counts", `.png?t0=${tBase}&t1=${tBase + tStep}`, ".png?max=500"].map((query) => tagOf(query));
      for (const tag of tags) assert.match(tag, /^"[0-9a-f]{16}-[0-9a-f]{16}"$/);
      assert.equal(new Set(tags).size, 4, "ETags must be distinct across fmt/time/max");
      assert.equal(tagOf(".png"), tags[0]);
      const known = askWasm(dense, "/tiles/dense-timed/4/4/6.png", { tags: `"x", ${tags[0]}` });
      assert.deepEqual([known.status, known.body.length, known.headers.etag], [304, 0, tags[0]]);
      console.log("  ok  ETags of tiles verified (strong format, distinct fmt/time/max, deterministic, 304)");
    } finally {
      for (const d of opened.values()) {
        mod._gpsw_close(d.dsPtr);
        if (d.handle >= 0) closeFsHandle(d.handle);
        for (const sh of (d.segHandles || [])) closeFsHandle(sh);
      }
      await srv.stop();
    }

    // ---- 3. 100-flip fail-closed corruption parity vs native `gpstiles verify` ----
    const origBytes = fs.readFileSync(fGpt2Timed);
    const flipPath = path.join(tmp, "flipped.gpt2");
    let flippedDetected = 0;
    for (let i = 0; i < 100; i++) {
      // Spread flips uniformly across the entire file (header, superblocks, pyramid, directory, WM)
      const pos = Math.floor((i * (origBytes.length - 1)) / 99);
      const mut = Buffer.from(origBytes);
      mut[pos] ^= (1 << (i & 7));
      fs.writeFileSync(flipPath, mut);

      let nativeFailed = false;
      try {
        execFileSync(BIN, ["verify", flipPath], { stdio: "ignore" });
      } catch {
        nativeFailed = true;
      }
      const { handle, size } = openFsHandle(flipPath);
      let wasmRc = 0;
      try {
        wasmRc = mod._gpsw_verify_handle(handle, BigInt(size));
      } finally {
        closeFsHandle(handle);
      }
      assert.equal(nativeFailed, true, `native verify missed bit flip at offset ${pos}`);
      assert.notEqual(wasmRc, 0, `WASM verify missed bit flip at offset ${pos}`);
      flippedDetected++;
    }
    assert.equal(flippedDetected, 100);

    // Also prove runtime query corruption latches fail-closed on a flipped superblock byte
    const sbFlip = Buffer.from(origBytes);
    sbFlip[512 + 32] ^= 0x80; // flip inside superblock 0 payload (header/dir/pidx still valid at open!)
    fs.writeFileSync(flipPath, sbFlip);
    const fhSb = openFsHandle(flipPath);
    const dsSb = withCString("sbflip", (idp) => mod._gpsw_open(fhSb.handle, BigInt(fhSb.size), idp, 0));
    assert.ok(dsSb !== 0, "expected open to succeed before lazy superblock CRC check");
    // Query a deep sparse tile or bbox touching superblock 0 -> MUST fail closed & latch corrupt!
    const told = ({ status, why, body }) => [status, why, body.length];
    assert.deepEqual(told(askWasm(dsSb, "/api/datasets/sbflip/export.csv?bbox=-180,-85,180,85&limit=10")), [500, "corrupt dataset", 0]);
    assert.equal(mod._gpsw_is_bad(dsSb), 1, "expected corrupt latch == 1");
    // Subsequent tile query on any tile MUST stay latched fail-closed!
    assert.deepEqual(told(askWasm(dsSb, "/tiles/sbflip/0/0/0.png")), [500, "corrupt dataset", 0]);
    mod._gpsw_close(dsSb);
    closeFsHandle(fhSb.handle);

    // An export is made in the browser's memory: more than 128 MiB of rows are refused, whatever limit= says, and the next answer is whole.
    const longName = '"'.repeat(200), wide = path.join(tmp, "wide.csv"), wideFile = path.join(tmp, "wide.gpt2");
    fs.writeFileSync(wide, "lon,lat,time,name\n" + `7.5,47.5,1700000000,"${longName.repeat(2)}"\n`.repeat(330000)); // a quotation mark is written twice
    execFileSync(BIN, ["import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--category", "name=name", "-o", path.join(tmp, "wide.pts"), wide]);
    execFileSync(BIN, ["build", "--time-step", "60", "-o", wideFile, path.join(tmp, "wide.pts")]);
    const fhWide = openFsHandle(wideFile), dsWide = withCString("wide", (idp) => mod._gpsw_open(fhWide.handle, BigInt(fhWide.size), idp, 0));
    const wideExport = (limit) => askWasm(dsWide, `/api/datasets/wide/export.csv?bbox=7,47,8,48&include_values=1&limit=${limit}`);
    assert.deepEqual(told(wideExport(1000000)), [422, "the export takes more memory than a browser has for it: pass a smaller limit", 0]);
    const wideRows = wideExport(2);
    assert.deepEqual([wideRows.status, Buffer.from(wideRows.body).toString().split("\n").map((row) => row.length)], [200, [12, 427, 427, 0]]); // 11 + 12 digits and points, 2 commas, and 402 of the name
    mod._gpsw_close(dsWide);
    closeFsHandle(fhWide.handle);
    console.log(`  ok  100/100 single-bit flips rejected identically by native & WASM verify + runtime corrupt latch proven`);

    // ---- 4. Simulated NotReadableError (-EIO) fail-closed mutation latch ----
    const fhMut = openFsHandle(fGpt2Timed);
    const dsMut = withCString("muttest", (idp) => mod._gpsw_open(fhMut.handle, BigInt(fhMut.size), idp, 0));
    assert.ok(dsMut !== 0);
    // Healthy query succeeds
    assert.equal(askWasm(dsMut, "/tiles/muttest/0/0/0.png").status, 200);
    // Inject -EIO (simulating FileReaderSync NotReadableError after on-disk swap)
    fds.get(fhMut.handle).failIo = true;
    assert.equal(askWasm(dsMut, "/tiles/muttest/1/0/0.png").status, 500);
    assert.equal(mod._gpsw_is_bad(dsMut), 2, "expected mutated latch == 2");
    // Even if subsequent reads would work, handle MUST remain latched fail-closed!
    fds.get(fhMut.handle).failIo = false;
    assert.deepEqual(told(askWasm(dsMut, "/tiles/muttest/0/0/0.png")), [500, "mutated dataset", 0]);
    mod._gpsw_close(dsMut);
    closeFsHandle(fhMut.handle);
    console.log("  ok  NotReadableError (-EIO) fail-closed sticky mutation latch proven");

    // ---- 5. Direct Node VM verification of wasm/worker.js HTTP router, RFC 9110 If-None-Match,
    //         304-after-mutation, >4 GiB / >MAX_SAFE_INTEGER offsets, concurrency & OPFS truncation/GC ----
    {
      const opfsStore = new Map();
      opfsStore.set("stale-orphan.gpt2", Buffer.from("junk"));
      const makeSyncHandle = (name) => ({
        closed: false,
        truncate(n) { const cur = opfsStore.get(name) || Buffer.alloc(0); opfsStore.set(name, cur.subarray(0, n)); },
        write(u8, { at = 0 } = {}) {
          const cur = opfsStore.get(name) || Buffer.alloc(0);
          const end = at + u8.byteLength;
          const next = end > cur.length ? Buffer.concat([cur, Buffer.alloc(end - cur.length)]) : Buffer.from(cur);
          Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength).copy(next, at);
          opfsStore.set(name, next);
          return u8.byteLength;
        },
        read(u8, { at = 0 } = {}) {
          const cur = opfsStore.get(name) || Buffer.alloc(0);
          const avail = Math.max(0, Math.min(u8.byteLength, cur.length - at));
          cur.copy(Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength), 0, at, at + avail);
          return avail;
        },
        getSize() { return (opfsStore.get(name) || Buffer.alloc(0)).length; },
        flush() {},
        close() { this.closed = true; },
      });
      const opfsDir = {
        async getFileHandle(name, opts) {
          if (!opfsStore.has(name)) {
            if (opts && opts.create) opfsStore.set(name, Buffer.alloc(0));
            else throw new Error("NotFoundError");
          }
          return {
            async getFile() {
              const b = opfsStore.get(name) || Buffer.alloc(0);
              return { async text() { return b.toString("utf8"); } };
            },
            async createSyncAccessHandle() { return makeSyncHandle(name); },
          };
        },
        async removeEntry(name) { opfsStore.delete(name); },
        async *keys() { for (const k of [...opfsStore.keys()]) yield k; },
      };

      class MockFile {
        constructor(name, bytes, opts = {}) {
          this.name = name;
          this._bytes = Buffer.from(bytes);
          this.size = opts.fakeSize !== undefined ? opts.fakeSize : this._bytes.length;
          this.lastModified = opts.lastModified || 1700000000000;
          this.throwNotReadable = false;
          this.truncateSlice = Boolean(opts.truncateSlice);
          this.lastSliceOff = -1;
        }
        slice(a, b) {
          this.lastSliceOff = a;
          return { _file: this, a, b };
        }
      }
      class MockFileReaderSync {
        readAsArrayBuffer(sl) {
          const f = sl._file || sl;
          if (f.throwNotReadable) {
            const err = new Error("NotReadableError");
            err.name = "NotReadableError";
            throw err;
          }
          if (f.truncateSlice) {
            return new ArrayBuffer(0); // simulate mid-copy truncation
          }
          const a = sl._file ? sl.a : 0;
          const b = sl._file ? sl.b : f._bytes.length;
          const sub = f._bytes.subarray(a, b);
          return sub.buffer.slice(sub.byteOffset, sub.byteOffset + sub.byteLength);
        }
      }

      const posted = [];
      const selfObj = {
        navigator: { storage: { async getDirectory() { return { async getDirectoryHandle() { return opfsDir; } }; } } },
        postMessage(m) { posted.push(m); },
        onmessage: null,
      };
      const sandbox = {
        self: selfObj,
        createGpstiles,
        FileReaderSync: MockFileReaderSync,
        TextEncoder,
        TextDecoder,
        performance,
        console,
        Uint8Array,
        ArrayBuffer,
        Map,
        Set,
        BigInt,
        Number,
        Math,
        JSON,
        Error,
        Promise,
        Object,
        Array,
        String,
        Boolean,
        RegExp,
        decodeURIComponent,
        AbortController,
        URL,
        setTimeout,
      };
      vm.createContext(sandbox);
      for (const name of ["remote.js", "worker.js"])
        vm.runInContext(fs.readFileSync(path.join(ROOT, "wasm", name), "utf8"), sandbox, { filename: `wasm/${name}` });

      let mid = 1;
      const callWorker = (payload) => new Promise((resolve) => {
        const id = mid++;
        const origPost = selfObj.postMessage;
        selfObj.postMessage = (m) => {
          if (m.id === id && m.type !== "progress") {
            selfObj.postMessage = origPost;
            resolve(m);
          }
        };
        void selfObj.onmessage({ data: { id, ...payload } });
      });

      // Init sweeps stale orphan OPFS blob cleanly!
      const initR = await callWorker({ type: "init" });
      assert.equal(initR.ok, true);
      assert.equal(opfsStore.has("stale-orphan.gpt2"), false, "orphan OPFS file was not GC'd on init");

      // Concurrent open-file serialization: 2 simultaneous drops with identical mixed-case name
      const timedBytes = fs.readFileSync(fGpt2Timed);
      const plainBytes = fs.readFileSync(fGpt2Untimed);
      const fA = new MockFile("My Drop.GPT2", timedBytes);
      const fB = new MockFile("My Drop.GPT2", timedBytes);
      const pRes = [];
      selfObj.postMessage = (m) => { if (m.type !== "progress") pRes.push(m); };
      await Promise.all([
        selfObj.onmessage({ data: { id: 101, type: "open-file", file: fA, keep: true } }),
        selfObj.onmessage({ data: { id: 102, type: "open-file", file: fB, keep: false } }),
      ]);
      const r101 = pRes.find((m) => m.id === 101);
      const r102 = pRes.find((m) => m.id === 102);
      assert.equal(r101.ok, true, `concurrent open 101 failed: ${r101.error}`);
      assert.equal(r102.ok, true, `concurrent open 102 failed: ${r102.error}`);
      assert.deepEqual([r101.dataset.id, r102.dataset.id].sort(), ["my-drop", "my-drop-2"]);

      // Mid-copy OPFS truncation must fail fast (no infinite loop) and leave no partial OPFS file!
      const fTrunc = new MockFile("trunc.gpt2", timedBytes, { truncateSlice: true });
      const rTrunc = await callWorker({ type: "open-file", file: fTrunc, keep: true });
      assert.equal(rTrunc.ok, false);
      assert.match(rTrunc.error, /source file changed/);
      assert.equal(opfsStore.has("trunc.gpt2"), false, "partial truncated OPFS blob was not cleaned up");

      // Open untimed file to test untimed-with-t0 rejection
      const fUnt = new MockFile("untimed.gpt2", plainBytes);
      assert.equal((await callWorker({ type: "open-file", file: fUnt, keep: false })).ok, true);

      // Helper to call real worker handleHttp directly
      const httpCall = (req) => vm.runInContext(`handleHttp(${JSON.stringify(req)})`, sandbox);

      // catches: dropping boundary points, filling concave notches, or mixing time slots in polygon CSV.
      const polySrv = await startServer([...dsFiles.map((d) => d.path), flipPath]);
      let comparisons = 0;
      async function compareArea(id, route, query, status = 200) {
        const pathname = `/api/datasets/${id}/${route}`;
        const search = `?${query}`;
        const nat = await httpGet(polySrv.port, pathname + search);
        const got = httpCall({ pathname, search });
        assert.equal(nat.status, status, `native ${pathname}${search}: ${nat.body.toString("utf8", 0, 100)}`);
        assert.equal(got.status, nat.status, pathname + search);
        assert.deepEqual(Buffer.from(got.body), nat.body, pathname + search);
        if (status !== 200) assert.equal(got.headers["Cache-Control"], "no-store");
        else if (route === "export.csv") {
          assert.equal(got.headers["X-Total-Points"], nat.headers["x-total-points"]);
          assert.equal(got.headers["X-Rows"], nat.headers["x-rows"]);
        }
        comparisons++;
      }
      const ring = (x, y, r, n) => Array.from({ length: n }, (_, i) => {
        const a = 2 * Math.PI * i / n;
        return `${(x + r * Math.cos(a)).toFixed(8)},${(y + r * Math.sin(a)).toFixed(8)}`;
      }).join(",");
      const triangle = "poly=0,0,1,0,0,1";
      const square = "poly=-74.1,40.6,-73.8,40.6,-73.8,40.9,-74.1,40.9";
      const routes = [
        ["count", "", "count takes bbox or poly and optional t0, t1, where, snapshot"],
        ["histogram", "&bins=64", "histogram takes bbox or poly, bins and optional snapshot"],
        ["export.csv", "&limit=5", "export takes bbox or poly, optional limit, order, every, t0, t1, where, include_time, include_values, snapshot"],
      ];
      try {
        const mock = (p) => new MockFile(path.basename(p), fs.readFileSync(p));
        for (const d of dsFiles) {
          const openedFile = d.isManifest
            ? await callWorker({ type: "open-manifest", manifestFile: mock(d.path),
                segmentFiles: fs.readdirSync(d.manDir).filter((n) => n.endsWith(".gpt2")).map((n) => mock(path.join(d.manDir, n))) })
            : await callWorker({ type: "open-file", file: mock(d.path) });
          assert.equal(openedFile.ok, true, openedFile.error);
          const [w, s, e, n] = d.bounds;
          const x = rng.float(w + 0.02, e - 0.02), y = rng.float(s + 0.02, n - 0.02);
          const r = d.realData ? 0.001 : 0.015;
          const polys = [ring(x, y, r, 3), ring(x, y, r, 64),
            [x - r, y - r, x + r, y - r, x, y, x + r, y + r, x - r, y + r].join(",")];
          if (!d.realData) {
            const raw = d.isManifest ? fs.readFileSync(path.join(tmp, "man_s0.bin")) : d.timed ? bufTimed : bufPlain;
            polys.push([0, 1, 2].map((i) => {
              const off = i * (d.timed ? 24 : 16);
              return `${raw.readDoubleLE(off)},${raw.readDoubleLE(off + 8)}`;
            }).join(","));
          }
          for (const poly of polys) {
            const shape = `poly=${encodeURIComponent(poly)}`;
            await compareArea(d.id, "count", shape);
            await compareArea(d.id, "export.csv", shape + "&limit=37");
            if (d.timed) {
              const start = d.tMin + d.tStep * rng.int(1, 4);
              const end = d.isManifest ? d.tMin + 25 * d.tStep : d.tMin + Math.floor(d.tBuckets / 2) * d.tStep;
              const window = `&t0=${start}&t1=${end}`;
              await compareArea(d.id, "histogram", shape + `&bins=${64 << rng.int(0, 2)}`);
              await compareArea(d.id, "count", shape + window);
              await compareArea(d.id, "export.csv", shape + "&limit=37&include_time=1");
              await compareArea(d.id, "export.csv", shape + window + "&limit=37");
              await compareArea(d.id, "export.csv", shape + window + "&limit=37&include_time=1");
            } else {
              await compareArea(d.id, "histogram", shape + "&bins=64", 400);
            }
          }
        }

        // catches: treating a malformed ring as a box, or returning 400 for a work limit.
        for (const [route, extra] of routes) {
          for (const q of ["", "poly=", "poly=%00", "poly=%XX", "poly=0,0,1,1", "poly=0,0,1,1,0,1,1,0",
                           "poly=0,0,1,0,2,0", "poly=-100,0,100,0,0,1", triangle + "&poly=x", triangle + "&bbox=0,0,1,1"]) {
            await compareArea("dense-timed", route, q + (q ? extra : extra.slice(1)), 400);
          }
          await compareArea("dense-timed", route, "poly=" + ring(0, 0, 1, 65) + extra, 422);
          await compareArea("dense-timed", route, "poly=" + "%31".repeat(100) + "1".repeat(3099) + extra, 400);
          await compareArea("dense-timed", route, "poly=" + "1".repeat(3200) + extra, 422);
        }
        await compareArea("dense-timed", "count", "poly=" + "1".repeat(8200), 414);
        await compareArea("missing", "count", "poly=" + "1".repeat(8200), 414);
        await compareArea("dense-timed", "count", triangle + "&t0=1", 400);
        await compareArea("dense-timed", "histogram", triangle + "&bins=064", 400);
        await compareArea("dense-timed", "export.csv", triangle + "&limit=1000001", 400);
        await compareArea("plain-v1", "export.csv", triangle + "&include_time=1", 400);
        await compareArea("dense-timed", "export.csv", square, 422);
        for (const opts of [{ method: "HEAD" }, { ifNoneMatch: "*" }]) {
          assert.equal(httpCall({ pathname: "/api/datasets/dense-timed/export.csv", search: "?" + square, ...opts }).status, 422);
        }

        // catches: a snapshot refused with other words than the server's, or checked in another order than there. Each side
        // has its own version of a dataset (the zlib inside can differ), so V stands for it.
        const versionsOf = (body) => new Map(JSON.parse(body).datasets.map((d) => [d.id, d.v]));
        const nativeV = versionsOf((await httpGet(polySrv.port, "/api/datasets")).body.toString());
        let wasmV = versionsOf(dec.decode(httpCall({ pathname: "/api/datasets" }).body)), snapshots = 0;
        const compareSnapshot = async (id, route, query, status) => {
          const pathname = `/api/datasets/${id}/${route}`, search = "?" + query;
          const own = (v, text) => (v ? text.replaceAll(v, "V") : text);
          const nat = await httpGet(polySrv.port, pathname + search.replaceAll("V", nativeV.get(id) || "none"));
          const got = httpCall({ pathname, search: search.replaceAll("V", wasmV.get(id) || "none") });
          assert.equal(got.status, nat.status, pathname + search);
          assert.equal(own(wasmV.get(id), dec.decode(got.body)), own(nativeV.get(id), nat.body.toString()), pathname + search);
          if (status) assert.equal(got.status, status, pathname + search);
          snapshots++;
        };
        for (const { id } of dsFiles) {
          for (const [route, extra] of routes) {
            for (const shape of [triangle, "bbox=0,0,1,1", "poly=0,1", "poly=0,0,1,1,0,1,1,0", "bbox=1,1,0,0", "poly=" + "1".repeat(3200)]) {
              for (const snap of ["V", "", "a.b", "%", "%00", "x".repeat(33), "Old_9-", "V&snapshot=V", "V&t0=1", "V&snapshot=%00",
                                  "%00&snapshot=V", "x".repeat(33) + "&snapshot=V", "&snapshot=V"]) {
                await compareSnapshot(id, route, `${shape}${extra}&snapshot=${snap}`);
              }
            }
          }
        }

        // catches: hiding a corrupt block behind a geometry error or an export limit. And the other way round: a request that
        // nobody could answer, or that is meant for another version, said to be the file's fault on one side only.
        assert.equal((await callWorker({ type: "open-file", file: mock(flipPath) })).ok, true);
        wasmV = versionsOf(dec.decode(httpCall({ pathname: "/api/datasets" }).body));
        await compareArea("flipped", "export.csv", "poly=-180,0,-1,0,-1,85,-180,85&limit=1", 500);
        await compareArea("flipped", "count", "poly=0,1", 500);
        await compareArea("flipped", "histogram", "poly=" + "1".repeat(3200) + "&bins=64", 500);
        for (const [route, extra] of routes) {
          for (const [query, status] of [["bbox=1,1,0,0", 400], [triangle + "&snapshot=%00", 400], [triangle + "&snapshot=Old", 500], ["bbox=0,0,1,1&snapshot=Old", 500],
                                         [triangle + "&snapshot=V", 500], ["poly=" + "1".repeat(3200) + "&snapshot=Old", 500]]) {
            await compareSnapshot("flipped", route, query + extra, status);
          }
        }
        console.log(`  ok  ${snapshots} requests with a snapshot answered like the native server`);
        await callWorker({ type: "remove", datasetId: "flipped" });

        // ---- Zones (step 48) ----
        // catches: another number, name or refusal than the server's; tables that are taken for the wrong file, or left open; zones that are said to be
        // there though a table of them is missing.
        const star = (x, y, r, n) => {
          const angles = Array.from({ length: n }, () => rng.float(0, 2 * Math.PI)).sort((p, q) => p - q);
          const corners = angles.map((a) => [x + r * Math.cos(a), y + r * Math.sin(a) * 0.7].map((v) => Number(v.toFixed(6))));
          return [...corners, corners[0]];
        };
        const areas = [["ring", star(-73.97, 40.75, 0.06, 40)], ['"q" \\ Ünï', star(-73.99, 40.72, 0.03, 9)], ["bay, all", star(-122.3, 37.8, 0.2, 30)], ["none", star(10, 10, 0.1, 5)],
          ...Array.from({ length: 9 }, (_, i) => [`s${i}`, star(rng.float(-74.05, -73.9), rng.float(40.68, 40.82), rng.float(0.002, 0.05), rng.int(3, 20))])];
        const feature = ([title, ring], i) => ({ type: "Feature", properties: { nr: `${i}${["", "é", "", " +"][i % 4]}`, title }, geometry: { type: "Polygon", coordinates: [ring] } });
        for (const [name, those] of [["areas", areas], ["a-0_z", areas.slice(0, 2)]]) {
          fs.writeFileSync(path.join(tmp, `${name}.geojson`), JSON.stringify({ type: "FeatureCollection", features: those.map(feature) }));
          execFileSync("python3", ["-I", path.join(ROOT, "python/src/gpstiles/zones.py"), path.join(tmp, `${name}.geojson`), path.join(tmp, `${name}.gpzone`), "--id", "nr", "--name", "title", "--even-odd"]);
        }
        const withZones = dsFiles.filter((d) => !d.realData && d.id !== "plain-v1"); // nothing is written beside the real data
        for (const { path: data } of withZones)
          for (const name of ["areas", "a-0_z"]) execFileSync(BIN, ["zones", data, path.join(tmp, `${name}.gpzone`)]);
        const tablesOf = (d) => {
          const folder = path.dirname(d.path), names = d.isManifest ? fs.readdirSync(folder).filter((n) => n.endsWith(".gpzt")) : fs.readdirSync(folder).filter((n) => n.startsWith(`${path.basename(d.path)}.`) && n.endsWith(".gpzt"));
          return names.map((n) => mock(path.join(folder, n)));
        };
        const openZones = async (files) => [...(await callWorker({ type: "open-zones", files })).errors];
        const handlesNow = () => vm.runInContext("handles.size", sandbox);
        const manifest = withZones.find((d) => d.id === "multi-seg"), all = tablesOf(manifest), before = handlesNow();
        assert.equal(all.length, 4);
        const zoneErrors = await openZones([...all.filter((f) => f.name.endsWith(".areas.gpzt")).slice(1), mock(fGpt2Untimed), new MockFile("old.gpzt", Buffer.alloc(100))]);
        assert.deepEqual(zoneErrors, [...["multi-seg", "multi-rolled"].map((id) => `zones areas: only 1 of the 2 files of ${id} have a table here`), // the same segments
          ...["untimed-v2.gpt2", "old.gpzt"].map((n) => `${n}: isn't a table of zones for a file that is open (gpstiles zones makes them)`)]);
        assert.equal(handlesNow(), before, "a table that isn't used stays open");
        let zonal = 0;
        const ownZv = JSON.parse((await httpGet(polySrv.port, "/api/datasets/untimed-v2/zonal")).body).zones.find((z) => z.name === "areas").zv;
        wasmV = versionsOf(dec.decode(httpCall({ pathname: "/api/datasets" }).body));
        const compareZonal = async (id, query, status, more = {}) => { // V, Z: the versions of the data and of the zones
          const pathname = `/api/datasets/${id}/zonal`, fill = (q, v) => q.replaceAll("V", v || "none").replaceAll("Z", ownZv);
          const plainOf = (v, body) => (v ? Buffer.from(body).toString("latin1").replaceAll(v, "V") : Buffer.from(body).toString("latin1"));
          const nat = await httpGet(polySrv.port, pathname + fill(query, nativeV.get(id))), got = httpCall({ pathname, search: fill(query, wasmV.get(id)), ...more });
          const say = `${pathname}${query} native ${nat.status} ${nat.body.toString("utf8", 0, 200)} got ${got.status} ${dec.decode(got.body).slice(0, 200)}`;
          assert.equal(got.status, nat.status, say);
          if (status) assert.equal(got.status, status, say);
          assert.equal(plainOf(wasmV.get(id), got.body), plainOf(nativeV.get(id), nat.body), say);
          assert.equal(got.headers["Content-Type"].replace(/;.*/, ""), nat.headers["content-type"].replace(/;.*/, ""), say);
          assert.equal(/immutable/.test(got.headers["Cache-Control"]), /immutable/.test(nat.headers["cache-control"]), say);
          assert.equal(got.headers["X-Snapshot"], nat.headers["x-snapshot"] && wasmV.get(id), say);
          zonal++;
          return got;
        };
        await compareZonal("plain-v1", "", 200);
        await compareZonal("plain-v1", "?zones=areas", 404);
        const notYet = (search) => { const r = httpCall({ pathname: "/api/datasets/multi-seg/zonal", search }); return [r.status, dec.decode(r.body)]; };
        assert.deepEqual(notYet(""), [200, '{"id":"multi-seg","zones":[]}\n']);
        assert.deepEqual(notYet("?zones=areas"), [404, `404 ${all[0].name.split(".gpt2.")[0]}.gpt2.areas.gpzt isn't there: gpstiles zones makes it\n`]);
        for (const d of withZones) {
          await compareZonal(d.id, "?zones=other", 404);
          assert.deepEqual(await openZones(tablesOf(d)), []);
          const list = JSON.parse(dec.decode((await compareZonal(d.id, "", 200)).body));
          assert.deepEqual(list.zones.map((z) => [z.name, z.count]), [["a-0_z", 2], ["areas", 13]]);
          const { min, max, step, grid } = d.timed ? JSON.parse(dec.decode(httpCall({ pathname: "/api/datasets" }).body)).datasets.find((x) => x.id === d.id).time : {};
          assert.equal(grid !== undefined, ["dense-exact", "voyages"].includes(d.id)); // then a part of a step can't be counted: that is refused (422)
          const answers = { 200: 0, 422: 0 };
          for (let i = 0; i < 60 || (i < 600 && grid !== undefined && answers[422] < 5); i++) { // which are refused is drawn by lot
            let query = `?zones=${rng.int(0, 3) ? "areas" : "a-0_z"}`;
            if (rng.int(0, 2) === 0) query += `&zone=${["0", "1%C3%A9", "2", "12", "7+%2B", "7%20%2b", "7++", "nobody", ""][rng.int(0, 8)]}`;
            if (d.timed && rng.int(0, 2)) {
              const span = d.isManifest && rng.int(0, 1) ? 50 * step : max - min;
              let at = min + rng.int(-2 * step, span), end = at + rng.int(0, span);
              if (grid !== undefined && rng.int(0, 2)) [at, end] = [Math.floor((at - grid) / step) * step + grid, Math.floor((end - grid) / step + 1) * step + grid - 1];
              query += `&t0=${at}&t1=${end}`;
              if (rng.int(0, 2)) query += `&every=${step * Math.max(1, Math.ceil((end - at) / step / rng.int(1, 200)))}`;
            } else if (d.timed && rng.int(0, 2) === 0) query += `&every=${step * (d.isManifest ? 500 : 1) * rng.int(1, 40)}`;
            if (rng.int(0, 1)) query += `&format=${["json", "csv", "gpzone"][rng.int(0, 2)]}`;
            if (rng.int(0, 2) === 0) query += "&snapshot=V";
            if (rng.int(0, 2) === 0) query += query.includes("areas") ? "&zv=Z" : "&zv=x";
            answers[(await compareZonal(d.id, query)).status]++;
          }
          assert.ok(answers[200] >= 15 && (grid === undefined || answers[422] >= 5), JSON.stringify(answers));
          for (const [query, status] of [
            ["?zones=areas&other=1", 400], ["?zones=areas&zones=areas", 400], ["?zones=%XX", 400], ["?zones=", 400], ["?zones=UP", 400], ["?t0=1&t1=2", 400], [`?zones=${"a".repeat(33)}`, 400], ["?zones=a%62", 404],
            ["?zones=areas&zone=1&zone=2", 400], ["?zones=areas&zone=%", 400], [`?zones=areas&zone=${"1".repeat(65)}`, 400], [`?zones=areas&zone=${"1".repeat(64)}`, 404], ["?zones=areas&zone=3+%2B", 200], ["?zones=areas&zone=3%20%2B", 200], ["?zones=areas&zone=3++", 404], ["?zones=areas&zone=3%2B%2B", 404],
            ["?zones=areas&every=+600", 400], ["?zones=areas&t0=+1&t1=2", 400], ["?zones=are+as", 400], ["?zones=areas&zv=Z&zv=Z", 400],
            [`?zones=areas&zv=${"1".repeat(33)}`, 400], ["?zones=areas&zv=0", 409], ["?zones=areas&zv=", 200], ["?zones=areas&format=xml", 400], ["?zones=areas&format=", 400], ["?zones=areas&format=csv&format=csv", 400],
            ["?zones=areas&every=0", 400], ["?zones=areas&every=01", 400], ["?zones=areas&every=", 400], ["?zones=areas&every=18446744073709551616", 400], ["?zones=areas&every=18446744073709551615", 400], ["?zones=areas&every=7", 400],
            ["?zones=areas&t0=1", 400], ["?zones=areas&t0=2&t1=1", 400], ["?zones=areas&t0=1&t1=x", 400], ["?zones=areas&t0=1&t1=2&t0=1", 400], ["?zones=areas&snapshot=%", 400], ["?zones=areas&snapshot=old", 409],
            ["?zones=areas&snapshot=old&snapshot=old", 400], ["?zones=areas&snapshot=V&zv=0", 409], ["?zones=nobody&snapshot=old", 409], ["?zones=nobody&zv=0", 404], ["?zones=nobody&every=x", 400], ["?snapshot=V", 400], ["?", 200],
            ["?zones=areas&zone=nobody&every=7", 404]]) await compareZonal(d.id, query, d.timed || !/t0=1&t1=2$|every=[17]/.test(query) ? status : undefined);
          const whole = await compareZonal(d.id, "?zones=areas&snapshot=V&zv=Z", 200);
          assert.match(whole.headers["Cache-Control"], /immutable/);
          const got = httpCall({ pathname: `/api/datasets/${d.id}/zonal`, search: "?zones=areas", method: "HEAD" });
          assert.deepEqual([got.status, got.body.byteLength], [200, 0]);
          assert.deepEqual(await openZones(tablesOf(d)), [], "the same tables once more");
        }
        const held = handlesNow();
        await callWorker({ type: "remove", datasetId: "multi-seg" });
        assert.equal(handlesNow(), held - 3 - 4, "tables stay open after their data are gone"); // the manifest and its segments; two sets of tables
        await callWorker({ type: "open-manifest", manifestFile: mock(manifest.path), segmentFiles: fs.readdirSync(manDir).filter((n) => n.endsWith(".gpt2")).map((n) => mock(path.join(manDir, n))) });
        console.log(`  ok  ${zonal} questions about zones answered like the native server`);
      } finally {
        await polySrv.stop();
      }
      console.log(`  ok  ${comparisons} polygon responses matched native status and bytes`);

      // catches: returning stale data, reading points before checking the version, or hiding bad parameters.
      const versions = JSON.parse(dec.decode(httpCall({ pathname: "/api/datasets" }).body)).datasets;
      for (const { id, timed } of dsFiles) {
        const { v } = versions.find((d) => d.id === id);
        for (const [route, extra, usage] of routes) {
          const pathname = `/api/datasets/${id}/${route}`;
          const ask = (q) => httpCall({ pathname, search: "?" + q + extra });
          const reject = (q, status, msg) => {
            const resp = ask(q);
            assert.equal(resp.status, status, pathname + q);
            assert.equal(dec.decode(resp.body), `${status} ${msg}\n`);
            assert.equal(resp.headers["Cache-Control"], "no-store");
          };
          reject(triangle + "&other=1", 400, "unknown parameter: " + usage);
          if (route === "histogram" && !timed) {
            reject(triangle + "&snapshot=%", 400, "dataset has no time index");
            continue;
          }
          for (const bad of ["", "a.b", "x".repeat(33)]) {
            reject(triangle + "&snapshot=" + bad, 400, "snapshot must be a version (v) from /api/datasets");
          }
          reject("snapshot=%&poly=0,1", 400, "snapshot has a bad %-escape");
          reject("snapshot=old&bbox=1,1,0,0", 400, "bbox must have west <= east and south <= north (no boxes across the 180 line)");
          reject(triangle + "&snapshot=%00", 400, "snapshot has a bad %-escape");
          reject(triangle + "&snapshot=%ZZ", 400, "snapshot has a bad %-escape");
          reject(triangle + "&snapshot=a&snapshot=b", 400, "snapshot is given more than once");
          if (id === "plain-v1") {
            assert.equal(v, undefined);
            reject(triangle + "&snapshot=x", 400, "dataset has no version (v)");
            continue;
          }
          assert.match(v, /^[a-f0-9]{32}$/);
          for (const shape of [square, "bbox=-74.1,40.6,-73.8,40.9"]) {
            const before = vm.runInContext("stats.bytesRead", sandbox);
            for (const stale of ["Old_9-", (v[0] === "a" ? "b" : "a") + v.slice(1)])
              reject(shape + "&snapshot=" + stale, 409, `the dataset's version is now ${v}`);
            assert.equal(vm.runInContext("stats.bytesRead", sandbox), before);
            assert.equal(ask(shape + "&snapshot=" + v).status, 200);
          }
        }
        await callWorker({ type: "remove", datasetId: id });
      }
      console.log("  ok  worker.js snapshots and parameter precedence");

      // catches: a wrong request that is answered, or refused with another status or other words than by the native server
      for (const [id, file] of [["my-drop", fGpt2Timed], ["untimed", fGpt2Untimed]]) fs.copyFileSync(file, path.join(tmp, `${id}.gpt2`));
      const strict = await startServer(["my-drop.gpt2", "untimed.gpt2", "cargo.gpt2"].map((name) => path.join(tmp, name)));
      try {
        assert.equal((await callWorker({ type: "open-file", file: new MockFile("cargo.gpt2", fs.readFileSync(fGpt2Cargo)) })).ok, true);
        const wrong = [["/tiles/my-drop/", ["-0/0/0.png", "0/+0/0.png", "0/0/0", "0/0/0.gif", "0/1/0.png", "26/0/0.png", "0/0/0.png?v=bad!tag", "0/0/0.png?foo=1", "0/0/0.png?t0=2&t1=1", "0/0/0.png?t0b=1&t1b=2", "0/0/0.png?t0=1",
            "0/0/0.png?max=0", "0/0/0.png?max=1&max=2", "0/0/0.png?max=x", "0/0/0.counts?max=10", "0/0/0.counts?t0=1&t1=2&t0b=1&t1b=2", "0/0/0.png?where=speed:1", "0/0/0.counts?of=speed"]],
          ["/tiles/untimed/", ["0/0/0.png?t0=1&t1=2"]], ["/tiles/", ["", "nobody/0/0/0.png", "UP/0/0/0.png"]], ["/api/", ["", "datasets/", "datasets/nobody", "datasets/my-drop/", "datasets/my-drop/nothing", "datasets/nobody/count?bbox=0,0,1,1"]],
          ["/api/datasets/my-drop/", ["count", "count?bbox=-1,-1,1,1%00x", "count?bbox=-1,-1,1,1&bbox=-1,-1,1,1", "histogram?bbox=-1,-1,1,1", "histogram?bbox=-1,-1,1,1&bins=99", "histogram?bbox=-1,-1,1,1&bins=64&t0=1&t1=2", "hotspots?bbox=",
            "hotspots?k=9", "hotspots?k=0", "hotspots?snapshot=1", "export.csv", "export.csv?bbox=-1,-1,1,1&limit=0", "export.csv?bbox=-1,-1,1,1&include_time=2", "export.csv?bbox=-1,-1,1,1&include_values=1", "values?of=speed", "values?by=kind", "count?bbox=-1,-1,1,1&where=speed:1"]],
          ["/api/datasets/untimed/", ["export.csv?bbox=-1,-1,1,1&include_time=1", "values?every=300", "histogram?bbox=0,0,1,1&bins=64"]],
          ["/api/datasets/cargo/", ["values?limit=1", "values?by=kind&limit=0", "values?by=kind&limit=65537", "values?every=300&limit=5", "export.csv?order=track", "export.csv?order=place&bbox=0,0,1,1",
            "export.csv?bbox=0,0,1,1&every=60", "export.csv?bbox=0,0,1,1&order=track&every=0", "values?by=speed", "values?of=none", "values?of=UP", "values?of=", "values?by=kind&every=300", "values?every=0", "values?every=x", "values?format=xml", "values?bbox=0,0,1", "values?t0=1",
            "values?snapshot=old", "values?other=1", "values?of=speed&of=speed", "values?where=", "values?where=speed", "values?where=speed:x", "values?where=speed:5..1", "values?where=kind:Nobody", "values?where=kind:Cargo;kind:Tanker", "values?where=size:1", "values?where=%",
            `values?where=${"a".repeat(1001)}`, "values?where=speed:1&where=speed:2", "count?bbox=0,0,1,1&where=kind:Nobody", "export.csv?bbox=0,0,1,1&include_values=2", "export.csv?bbox=0,0,1,1&include_values=%", "histogram?bbox=0,0,1,1&bins=64&where=speed:1", "zonal?zones=other"]],
          ["/tiles/cargo/", ["0/0/0.png?where=speed", "0/0/0.png?of=speed", "0/0/0.counts?of=cargo", "0/0/0.counts?where=kind:Nobody"]]].flatMap(([begin, those]) => those.map((rest) => begin + rest));
        for (const target of wrong) for (const method of ["GET", "HEAD"]) {
          const [pathname, search = ""] = target.split(/(?=\?)/), nat = await httpGet(strict.port, target, method), got = httpCall({ method, pathname, search });
          const text = (body) => Buffer.from(body).toString().replace(/version is now [0-9a-f]{32}/, "version is now V");
          assert.ok(nat.status >= 400 && nat.status < 500, `native ${method} ${target}: ${nat.status}`);
          assert.deepEqual([got.status, text(got.body), got.headers["Cache-Control"]], [nat.status, text(nat.body), nat.headers["cache-control"]], `${method} ${target}`);
          // Whoever has the answer already, whatever it is, hasn't got one to a question that has none.
          const any = { "If-None-Match": "*" }, natAny = await httpGet(strict.port, target, method, any), gotAny = httpCall({ method, pathname, search, ifNoneMatch: "*" });
          assert.deepEqual([gotAny.status, natAny.status, text(gotAny.body)], [nat.status, nat.status, text(nat.body)], `${method} ${target}, If-None-Match: *`);
        }
        for (const method of ["POST", "PUT", "OPTIONS2"]) assert.deepEqual([httpCall({ method, pathname: "/api/datasets/cargo/count", search: "?bbox=0,0,1,1" })].map((r) => [r.status, r.headers.Allow])[0], [405, "GET, HEAD"], method);
        await callWorker({ type: "remove", datasetId: "cargo" });
        console.log(`  ok  ${wrong.length} wrong requests refused with the native server's words`);
      } finally {
        await strict.stop();
      }

      // Strict RFC 9110 If-None-Match (incl. comma-adjacent wildcard rejection) + HEAD/If-None-Match:* on /export.csv
      const etagRe = /^"[0-9a-f]{16}-[0-9a-f]{16}"$/;
      const tileOk = httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "" });
      assert.equal(tileOk.status, 200);
      const validEtag = tileOk.headers.ETag;
      assert.match(validEtag, etagRe);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: validEtag }).status, 304);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: `W/${validEtag}` }).status, 304);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: `${validEtag}, garbage` }).status, 200);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: `${validEtag}, *` }).status, 200);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: "*, " }).status, 200);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: ", *" }).status, 200);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: `"a b", ${validEtag}` }).status, 200);
      const expHead = httpCall({ method: "HEAD", pathname: "/api/datasets/my-drop-2/export.csv", search: "?bbox=-74.05,40.68,-73.90,40.82&limit=50" });
      assert.equal(expHead.status, 200);
      assert.equal(expHead.body.byteLength, 0);
      assert.equal(expHead.headers["X-Rows"], "50");
      assert.equal(httpCall({ method: "GET", pathname: "/api/datasets/my-drop-2/export.csv", search: "?bbox=-74.05,40.68,-73.90,40.82", ifNoneMatch: "*" }).status, 304);

      // catches: an answer of the browser reader that doesn't say of which version it is, so that the map page can't tell two of them apart.
      const listed = () => JSON.parse(dec.decode(httpCall({ pathname: "/api/datasets" }).body)).datasets;
      const nameOf = (id) => listed().find((d) => d.id === id).v;
      const area = "?bbox=-74.05,40.68,-73.90,40.82", withTimes = listed().find((d) => d.time && d.v).id, { min, max } = listed().find((d) => d.id === withTimes).time;
      for (const [id, route, search] of [["my-drop-2", "png", ""], ["my-drop-2", "counts", `?v=${nameOf("my-drop-2")}`], ["my-drop-2", "counts", "?v=0"], ["my-drop-2", "count", area],
        ["my-drop-2", "hotspots", area], [withTimes, "png", ""], [withTimes, "counts", `?t0=${min}&t1=${max}&v=${nameOf(withTimes)}`], [withTimes, "count", area], [withTimes, "histogram", area + "&bins=64"], [withTimes, "hotspots", area]]) {
        const pathname = route === "png" || route === "counts" ? `/tiles/${id}/0/0/0.${route}` : `/api/datasets/${id}/${route}`, whole = httpCall({ method: "GET", pathname, search });
        assert.match(nameOf(id), /^[0-9a-f]{32}$/);
        assert.deepEqual([whole.status, whole.headers["X-Snapshot"]], [200, nameOf(id)], pathname + search);
        const any = httpCall({ method: "GET", pathname, search, ifNoneMatch: "*" }), told = ({ headers }) => [headers["X-Snapshot"], headers["Cache-Control"]];
        assert.deepEqual([any.status, any.body.byteLength, ...told(any)], [304, 0, ...told(whole)], pathname + search);
        if (!whole.headers.ETag) continue;
        const short = httpCall({ method: "GET", pathname, search, ifNoneMatch: whole.headers.ETag });
        assert.deepEqual([short.status, short.headers["X-Snapshot"]], [304, nameOf(id)], pathname + search);
      }

      // 304-after-mutation: trip NotReadableError on fB (my-drop-2) -> If-None-Match MUST return 500 no-store, NEVER 304!
      fB.throwNotReadable = true;
      const mut304 = httpCall({ method: "GET", pathname: "/tiles/my-drop-2/0/0/0.png", search: "", ifNoneMatch: validEtag });
      assert.equal(mut304.status, 500, "mutated file returned 304 instead of 500!");
      assert.match(mut304.headers["Cache-Control"], /no-store/);

      // >4 GiB (5 GiB) offset passes cleanly without 32-bit truncation;
      // >MAX_SAFE_INTEGER (2^53+1) MUST fail on MAX_SAFE_INTEGER guard even when fakeSize = 2^53+2 (non-vacuous)!
      const bigFile = new MockFile("big.gpt2", Buffer.alloc(64), { fakeSize: 6 * 1024 * 1024 * 1024 });
      bigFile.slice = (a, b) => {
        bigFile.lastSliceOff = a;
        return { _file: { throwNotReadable: false, truncateSlice: false, _bytes: Buffer.alloc(b - a, 0x5a) }, a: 0, b: b - a };
      };
      const hugeUnsafeFile = new MockFile("huge.gpt2", Buffer.alloc(64), { fakeSize: 9007199254740994 });
      hugeUnsafeFile.slice = (a, b) => ({ _file: { throwNotReadable: false, truncateSlice: false, _bytes: Buffer.alloc(b - a, 0x5a) }, a: 0, b: b - a });
      sandbox.__testBig = bigFile;
      sandbox.__testHuge = hugeUnsafeFile;
      const bigRes = vm.runInContext(`(() => {
        const h1 = nextHandle++;
        handles.set(h1, { kind: "file", file: __testBig, size: __testBig.size, lastModified: __testBig.lastModified, mutated: false });
        const h2 = nextHandle++;
        handles.set(h2, { kind: "file", file: __testHuge, size: __testHuge.size, lastModified: __testHuge.lastModified, mutated: false });
        const p = mod._gpsw_alloc(16);
        const r5g = gpsRead(h1, p, 16, 5n * 1024n * 1024n * 1024n);
        const off5g = __testBig.lastSliceOff;
        const rUnsafe = gpsRead(h2, p, 16, 9007199254740993n); // 2^53 + 1 < fakeSize (2^53 + 2), MUST reject!
        mod._gpsw_free(p);
        handles.delete(h1);
        handles.delete(h2);
        return { r5g, off5g, rUnsafe };
      })()`, sandbox);
      assert.equal(bigRes.r5g, 16);
      assert.equal(bigRes.off5g, 5 * 1024 * 1024 * 1024);
      assert.equal(bigRes.rUnsafe, -5);

      // Cross-tab OPFS NoModificationAllowedError MUST preserve persisted metadata & blob intact!
      const lockedBlob = Buffer.from(timedBytes);
      opfsStore.set("locked-ds.gpt2", lockedBlob);
      const curMeta = JSON.parse(opfsStore.get("_datasets.json").toString("utf8"));
      curMeta.push({ id: "locked-ds", filename: "locked-ds.gpt2", opfsName: "locked-ds.gpt2", size: lockedBlob.length });
      opfsStore.set("_datasets.json", Buffer.from(JSON.stringify(curMeta)));
      const origGetFH = opfsDir.getFileHandle.bind(opfsDir);
      opfsDir.getFileHandle = async (name, opts) => {
        const fh = await origGetFH(name, opts);
        if (name === "locked-ds.gpt2") {
          return {
            ...fh,
            async createSyncAccessHandle() {
              const e = new Error("locked by another tab");
              e.name = "NoModificationAllowedError";
              throw e;
            },
          };
        }
        return fh;
      };
      await vm.runInContext("restoreOpfsDatasets()", sandbox);
      assert.equal(opfsStore.has("locked-ds.gpt2"), true, "NoModificationAllowedError deleted persisted OPFS blob!");
      const afterMeta = JSON.parse(opfsStore.get("_datasets.json").toString("utf8"));
      assert.ok(afterMeta.some((m) => m.id === "locked-ds"), "NoModificationAllowedError dropped locked entry from _datasets.json!");

      // Post-copy lastModified mutation during OPFS copy must reject and clean up blob
      const fMutCopy = new MockFile("mutcopy.gpt2", timedBytes);
      const origSlice = fMutCopy.slice.bind(fMutCopy);
      fMutCopy.slice = (a, b) => { fMutCopy.lastModified += 1000; return origSlice(a, b); };
      const rMutCopy = await callWorker({ type: "open-file", file: fMutCopy, keep: true });
      assert.equal(rMutCopy.ok, false);
      assert.match(rMutCopy.error, /modified during OPFS copy/);
      assert.equal(opfsStore.has("mutcopy.gpt2"), false);

      // Step 38 worker.js open-manifest multi-file drop + missing-segment refusal + segment mutation latch!
      const manRaw = fs.readFileSync(fManGpsm);
      const segFilesInDir = fs.readdirSync(manDir).filter((n) => n.endsWith(".gpt2"));
      assert.equal(segFilesInDir.length, 2);
      const mockManFile = new MockFile("multi-seg.gpsm", manRaw);
      const mockSegFiles = segFilesInDir.map((n) => new MockFile(n, fs.readFileSync(path.join(manDir, n))));
      // Missing 2nd segment MUST fail cleanly
      const rManMiss = await callWorker({ type: "open-manifest", manifestFile: mockManFile, segmentFiles: [mockSegFiles[0]] });
      assert.equal(rManMiss.ok, false);
      assert.match(rManMiss.error, /missing segment file/i);
      // Full manifest + segments opens & serves tiles + count + histogram + export
      const rManOk = await callWorker({ type: "open-manifest", manifestFile: mockManFile, segmentFiles: mockSegFiles });
      assert.equal(rManOk.ok, true, `worker open-manifest failed: ${rManOk.error}`);
      assert.equal(rManOk.dataset.id, "multi-seg");
      const mTile = httpCall({ method: "GET", pathname: "/tiles/multi-seg/0/0/0.png", search: "" });
      assert.equal(mTile.status, 200);
      assert.equal(mTile.headers["X-Points"], "8000");
      const atVersion = (v) => httpCall({ method: "GET", pathname: "/api/datasets/multi-seg/count", search: `?bbox=-74.1,40.6,-73.8,40.9&snapshot=${v}` }).status;
      assert.deepEqual([atVersion(mTile.headers["X-Snapshot"]), atVersion("0".repeat(32))], [200, 409]);
      assert.equal(httpCall({ method: "GET", pathname: "/tiles/multi-seg/0/0/0.png", search: "", ifNoneMatch: mTile.headers.ETag }).status, 304);
      const mCnt = httpCall({ method: "GET", pathname: "/api/datasets/multi-seg/count", search: "?bbox=-74.1,40.6,-73.8,40.9" });
      assert.equal(mCnt.status, 200);
      assert.equal(JSON.parse(Buffer.from(mCnt.body).toString("utf8")).count, 8000);
      // Mutate segment 1 -> If-None-Match MUST return 500 no-store, NEVER 304!
      mockSegFiles[1].throwNotReadable = true;
      const mMut = httpCall({ method: "GET", pathname: "/tiles/multi-seg/0/0/0.png", search: "", ifNoneMatch: mTile.headers.ETag });
      assert.equal(mMut.status, 500, "mutated manifest segment returned 304 instead of 500!");
      assert.match(mMut.headers["Cache-Control"], /no-store/);
      // A manifest with a rollup needs its file as well, and is one dataset like the other
      const mockRolled = new MockFile("multi-rolled.gpsm", fs.readFileSync(fRolledGpsm));
      const rolledFiles = fs.readdirSync(rolledDir).filter((n) => n.endsWith(".gpt2")).map((n) => new MockFile(n, fs.readFileSync(path.join(rolledDir, n))));
      assert.equal(rolledFiles.length, 3);
      const rNoRollup = await callWorker({ type: "open-manifest", manifestFile: mockRolled, segmentFiles: rolledFiles.filter((f) => !f.name.includes(".rollup.")) });
      assert.equal(rNoRollup.ok, false);
      assert.match(rNoRollup.error, /missing segment file.*rollup/i);
      const rRolled = await callWorker({ type: "open-manifest", manifestFile: mockRolled, segmentFiles: rolledFiles });
      assert.equal(rRolled.ok, true, `worker open-manifest with a rollup failed: ${rRolled.error}`);
      const about = JSON.parse(Buffer.from(httpCall({ method: "GET", pathname: "/api/datasets/multi-rolled", search: "" }).body).toString("utf8"));
      const rollupBytes = rolledFiles.find((f) => f.name.includes(".rollup.")).size;
      assert.deepEqual([about.storage.segments, about.storage.rollup_segments, about.storage.rollup_bytes], [2, 2, rollupBytes]);
      const rTile = httpCall({ method: "GET", pathname: "/tiles/multi-rolled/0/0/0.png", search: "" });
      assert.equal(rTile.status, 200);
      assert.equal(rTile.headers["X-Points"], "8000");
      assert.deepEqual(Buffer.from(rTile.body), Buffer.from(mTile.body));
      console.log("  ok  worker.js HTTP router, RFC 9110 If-None-Match, 304-after-mutation, open-manifest multi-file drop, >4 GiB / non-vacuous >2^53 offsets, concurrency & OPFS lock/truncation/GC passed");
    }

    console.log("WASM NODE CONFORMANCE PASSED");
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error("WASM CONFORMANCE FAILED:", err);
  process.exit(1);
});

/* worker.js: dedicated Web Worker hosting gpstiles.wasm with synchronous FileReaderSync
 * (zero-copy drop) and OPFS FileSystemSyncAccessHandle (persisted across reload), serving
 * exact native-compatible HTTP responses over the Service Worker MessagePort (step 36).
 * Datasets on a web server are read piece by piece with HTTP Range requests (step 45, remote.js). */
"use strict";

// In wasm/dist, both stand in front of this file: one request instead of three (Makefile).
if (typeof importScripts === "function" && typeof createGpstiles === "undefined") {
  importScripts("./gpstiles.js", "./remote.js");
}

const OPFS_DIR = "gpstiles-opfs";
const OPFS_META = "_datasets.json";
const MAX_COPY_CHUNK = 4 * 1024 * 1024;
const EIO = 5;
const SAFE_OPFS_RE = /^[a-z0-9_-]{1,32}\.(gpt|gpt2)$/;
const VALID_VTAG_RE = /^[A-Za-z0-9_-]{1,32}$/;

let mod = null;
let modReadyPromise = null;
let swPort = null;
let opChain = Promise.resolve();
let nextHandle = 1;
const handles = new Map(); // handle -> { kind: "file"|"opfs"|"remote", file?, sync?, opfsName?, size, lastModified?, mutated }
const datasets = new Map(); // id -> { id, filename, handle, dsPtr, persisted, opfsName, infoObj, vTag }
const promised = new Set(); // ids of datasets that are being opened: nothing else gets these names
const stats = { requests: 0, pngEncodes: 0, countsEncodes: 0, chunkReads: 0, bytesRead: 0, inline304: 0 };

const enc = new TextEncoder();
const dec = new TextDecoder();

function runExclusive(fn) {
  const next = opChain.then(fn, fn);
  opChain = next.catch(() => {});
  return next;
}

// Strict native server_valid_id() match: lowercase [a-z0-9_-]{1,32}
function sanitizeDatasetId(filename, taken = datasets) {
  let base = String(filename || "dataset").replace(/^.*[\\/]/, "");
  base = base.replace(/\.(gpt2|gpsm|gpt)$/i, "").toLowerCase();
  base = base.replace(/[^a-z0-9_-]+/g, "-").replace(/^-+|-+$/g, "");
  if (!base) base = "dataset";
  if (base.length > 26) base = base.slice(0, 26);
  let id = base;
  let n = 2;
  while (datasets.has(id) || taken.has(id) || promised.has(id)) {
    id = `${base}-${n++}`;
  }
  return id;
}

function withCString(str, fn) {
  const bytes = enc.encode(str);
  const ptr = mod._gpsw_alloc(bytes.length + 1);
  if (!ptr) throw new Error("wasm OOM allocating string");
  try {
    mod.HEAPU8.set(bytes, ptr);
    mod.HEAPU8[ptr + bytes.length] = 0;
    return fn(ptr);
  } finally {
    mod._gpsw_free(ptr);
  }
}

function readOutBytes() {
  const ptr = mod._gpsw_out_ptr() >>> 0;
  const len = mod._gpsw_out_len() >>> 0;
  const copy = len > 0 ? mod.HEAPU8.slice(ptr, ptr + len) : new Uint8Array(0);
  mod._gpsw_out_clear();
  return copy;
}

function lastError() {
  const p = mod._gpsw_last_error() >>> 0;
  return p ? mod.UTF8ToString(p) : "unknown error";
}

function gpsRead(handle, ptr, len, offBig) {
  const h = handles.get(handle);
  if (!h || h.mutated) return -EIO;
  if (h.kind === "remote") return remoteRead(h.file, ptr, len, Number(offBig));
  // Exact BigInt bounds check BEFORE Number() conversion so offBig > 2^53 cannot silently round!
  if (typeof offBig !== "bigint" || offBig < 0n || offBig > BigInt(Number.MAX_SAFE_INTEGER) || offBig > BigInt(h.size)) {
    h.mutated = true;
    return -EIO;
  }
  const off = Number(offBig);
  if (len === 0) return 0;
  const avail = Math.min(len, h.size - off);
  if (avail <= 0) return 0;

  try {
    if (h.kind === "opfs") {
      const dst = mod.HEAPU8.subarray(ptr, ptr + avail);
      const got = h.sync.read(dst, { at: off });
      if (got !== avail) {
        h.mutated = true;
        return -EIO;
      }
      stats.bytesRead += got;
      return got;
    }
    // Zero-copy slice read via FileReaderSync (fails closed with NotReadableError if file changes on disk!).
    if (h.file.size !== h.size || (h.lastModified !== undefined && h.file.lastModified !== h.lastModified)) {
      h.mutated = true;
      return -EIO;
    }
    const reader = new FileReaderSync();
    const buf = reader.readAsArrayBuffer(h.file.slice(off, off + avail));
    if (buf.byteLength !== avail) {
      h.mutated = true;
      return -EIO;
    }
    mod.HEAPU8.set(new Uint8Array(buf), ptr);
    stats.bytesRead += avail;
    return avail;
  } catch (_err) {
    // Browser throws DOMException(NotReadableError) if the underlying dropped File changed on disk.
    h.mutated = true;
    return -EIO;
  }
}

// The page fetches and compiles the program while this worker starts, and sends it; null if that failed.
let giveModule = null;
const compiled = self.location && self.location.hash === "#module" ? new Promise((resolve) => { giveModule = resolve; }) : null;

async function ensureWasm() {
  if (mod) return mod;
  if (!modReadyPromise) {
    modReadyPromise = (async () => {
      const module = await compiled;
      const m = await new Promise((resolve, reject) => createGpstiles({
        gpsRead, gpsHave, gpsWrong,
        ...(module && {
          instantiateWasm(imports, done) {
            WebAssembly.instantiate(module, imports).then((instance) => done(instance, module)).catch(reject);
            return {};
          },
        }),
      }).then(resolve, reject));
      mod = m;
      return m;
    })();
  }
  return modReadyPromise;
}

async function getOpfsDir() {
  if (!self.navigator || !self.navigator.storage || typeof self.navigator.storage.getDirectory !== "function") {
    throw new Error("OPFS is not supported in this browser");
  }
  const root = await self.navigator.storage.getDirectory();
  return root.getDirectoryHandle(OPFS_DIR, { create: true });
}

async function readOpfsMeta(dir) {
  try {
    const fh = await dir.getFileHandle(OPFS_META);
    const f = await fh.getFile();
    const parsed = JSON.parse(await f.text());
    return Array.isArray(parsed) ? parsed : [];
  } catch {
    return [];
  }
}

async function writeOpfsMeta(dir, list) {
  const fh = await dir.getFileHandle(OPFS_META, { create: true });
  const sync = await fh.createSyncAccessHandle();
  try {
    const data = enc.encode(JSON.stringify(list));
    sync.truncate(0);
    const n = sync.write(data, { at: 0 });
    if (n !== data.byteLength) throw new Error("short OPFS metadata write");
    sync.flush();
  } finally {
    sync.close();
  }
}

function releaseHandle(handle) {
  const h = handles.get(handle);
  if (!h) return;
  handles.delete(handle);
  if (h.sync) {
    try { h.sync.close(); } catch {}
  }
  if (h.kind === "remote") net.close(h.file);
}

function closeEntry(ds) {
  if (mod && ds.dsPtr) mod._gpsw_close(ds.dsPtr);
  for (const h of [ds.handle, ...(ds.segHandles || [])]) releaseHandle(h);
}

function closeDatasetInternal(id) {
  const ds = datasets.get(id);
  if (!ds) return;
  datasets.delete(id);
  closeEntry(ds);
}

async function openManifestFiles(manifestFile, companionFiles) {
  await ensureWasm();
  const mSize = manifestFile.size;
  if (!Number.isSafeInteger(mSize) || mSize < 512 || mSize > 65536) {
    throw new Error("invalid .gpsm manifest file size");
  }
  const reader = new FileReaderSync();
  const manBuf = new Uint8Array(reader.readAsArrayBuffer(manifestFile));
  if (manBuf.byteLength !== mSize) throw new Error("manifest file changed during read");
  const manPtr = mod._gpsw_alloc(manBuf.byteLength);
  if (!manPtr) throw new Error("wasm OOM allocating manifest buffer");
  let names = null;
  try {
    mod.HEAPU8.set(manBuf, manPtr);
    if (mod._gpsw_manifest_filenames(manPtr, manBuf.byteLength) !== 0) {
      throw new Error(lastError() || "invalid .gpsm manifest");
    }
    names = JSON.parse(dec.decode(readOutBytes()));
  } finally {
    mod._gpsw_free(manPtr);
  }
  if (!Array.isArray(names) || names.length === 0 || names.length > 65) {
    throw new Error("manifest contains invalid segment list");
  }
  const byName = new Map();
  const compList = companionFiles || [];
  for (let i = 0; i < compList.length; i++) {
    const f = compList[i];
    if (f && f.name) byName.set(String(f.name).replace(/^.*[\\/]/, ""), { file: f, idx: i });
  }
  const matchedIndices = [];
  for (const segName of names) {
    const m = byName.get(segName);
    if (m) matchedIndices.push(m.idx);
  }
  const segHandles = [];
  const segSizes = [];
  const manHandle = nextHandle++;
  handles.set(manHandle, {
    kind: "file",
    file: manifestFile,
    size: mSize,
    lastModified: manifestFile.lastModified,
    mutated: false,
  });
  try {
    for (const segName of names) {
      const m = byName.get(segName);
      if (!m) throw new Error(`missing segment file '${segName}' for ${manifestFile.name}`);
      const sf = m.file;
      if (!Number.isSafeInteger(sf.size) || sf.size < 512) throw new Error(`invalid segment size for '${segName}'`);
      const sh = nextHandle++;
      handles.set(sh, { kind: "file", file: sf, size: sf.size, lastModified: sf.lastModified, mutated: false });
      segHandles.push(sh);
      segSizes.push(BigInt(sf.size));
    }
    const id = sanitizeDatasetId(manifestFile.name);
    const mPtr = mod._gpsw_alloc(manBuf.byteLength);
    const hPtr = mod._gpsw_alloc(segHandles.length * 4);
    const sPtr = mod._gpsw_alloc(segHandles.length * 8);
    if (!mPtr || !hPtr || !sPtr) {
      if (mPtr) mod._gpsw_free(mPtr);
      if (hPtr) mod._gpsw_free(hPtr);
      if (sPtr) mod._gpsw_free(sPtr);
      throw new Error("wasm OOM opening manifest");
    }
    let dsPtr = 0;
    try {
      mod.HEAPU8.set(manBuf, mPtr);
      const dvH = new DataView(mod.HEAPU8.buffer, hPtr, segHandles.length * 4);
      const dvS = new DataView(mod.HEAPU8.buffer, sPtr, segHandles.length * 8);
      for (let i = 0; i < segHandles.length; i++) {
        dvH.setInt32(i * 4, segHandles[i], true);
        dvS.setBigUint64(i * 8, segSizes[i], true);
      }
      dsPtr = withCString(id, (idPtr) =>
        mod._gpsw_open_manifest(mPtr, manBuf.byteLength, hPtr, sPtr, segHandles.length, idPtr)
      );
      if (!dsPtr) throw new Error(lastError() || "failed to open manifest");
      if (mod._gpsw_info_json(dsPtr) !== 0) throw new Error(lastError() || "failed to serialize manifest metadata");
      const infoObj = JSON.parse(dec.decode(readOutBytes()));
      closeDatasetInternal(id);
      const entry = {
        id,
        filename: manifestFile.name,
        handle: manHandle,
        segHandles,
        consumedSegNames: names,
        consumedSegIndices: matchedIndices,
        dsPtr,
        persisted: false,
        opfsName: null,
        infoObj,
        vTag: infoObj.v || "",
      };
      datasets.set(id, entry);
      return entry;
    } catch (err) {
      if (dsPtr) {
        try { mod._gpsw_close(dsPtr); } catch {}
      }
      throw err;
    } finally {
      mod._gpsw_free(mPtr);
      mod._gpsw_free(hPtr);
      mod._gpsw_free(sPtr);
    }
  } catch (err) {
    releaseHandle(manHandle);
    for (const sh of segHandles) releaseHandle(sh);
    if (err && typeof err === "object") err.consumedIndices = matchedIndices;
    throw err;
  }
}

function openHandleAsDataset(handle, size, id, filename, persisted, opfsName, publish = true) {
  let dsPtr = 0;
  try {
    dsPtr = withCString(id, (idPtr) => mod._gpsw_open(handle, BigInt(size), idPtr, 0));
    if (!dsPtr) throw new Error(lastError() || "failed to open dataset");
    if (mod._gpsw_info_json(dsPtr) !== 0) throw new Error(lastError() || "failed to serialize dataset metadata");
    const infoObj = JSON.parse(dec.decode(readOutBytes()));
    const entry = {
      id,
      filename,
      handle,
      dsPtr,
      persisted: !!persisted,
      opfsName: opfsName || null,
      infoObj,
      vTag: infoObj.v || "",
    };
    if (publish) datasets.set(id, entry);
    return entry;
  } catch (err) {
    if (dsPtr) {
      try { mod._gpsw_close(dsPtr); } catch {}
    }
    releaseHandle(handle);
    throw err;
  }
}

async function openFile(file, keep, progressCb) {
  await ensureWasm();
  const startSize = file.size;
  const startMod = file.lastModified;
  if (!Number.isSafeInteger(startSize) || startSize < 0) {
    throw new Error("unsupported file size");
  }
  // Its copy may not take the name of one that is kept already, even if that isn't open here, or goes by another name today.
  const dir = keep ? await getOpfsDir() : null, taken = new Set();
  for (const m of keep ? await readOpfsMeta(dir) : []) if (m) taken.add(m.id).add(String(m.opfsName).replace(/\.\w+$/, ""));
  const id = sanitizeDatasetId(file.name, taken);
  if (keep) {
    promised.add(id);
    return keepFile(file, id, dir, progressCb).finally(() => promised.delete(id));
  }

  const handle = nextHandle++;
  handles.set(handle, { kind: "file", file, size: startSize, lastModified: startMod, mutated: false });
  return openHandleAsDataset(handle, startSize, id, file.name, false, null);
}

// Copies a file into the browser's own storage, for the next visit, and opens the copy.
async function keepFile(file, id, dir, progressCb) {
  const startSize = file.size, startMod = file.lastModified;
  const ext = file.name.toLowerCase().endsWith(".gpt") ? ".gpt" : ".gpt2";
  const opfsName = `${id}${ext}`;
  if (!SAFE_OPFS_RE.test(opfsName)) throw new Error("invalid OPFS filename");
  const fh = await dir.getFileHandle(opfsName, { create: true });
  const sync = await fh.createSyncAccessHandle();
  try {
    sync.truncate(0);
    const reader = new FileReaderSync();
    let off = 0;
    while (off < startSize) {
      const end = Math.min(off + MAX_COPY_CHUNK, startSize);
      const want = end - off;
      const buf = reader.readAsArrayBuffer(file.slice(off, end));
      if (buf.byteLength !== want) throw new Error("source file changed during OPFS copy");
      const written = sync.write(new Uint8Array(buf), { at: off });
      if (written !== want) throw new Error("short OPFS write");
      off += written;
      if (progressCb) progressCb(off, startSize);
    }
    if (file.size !== startSize || (startMod !== undefined && file.lastModified !== startMod)) {
      throw new Error("source file modified during OPFS copy");
    }
    sync.flush();
  } catch (e) {
    try { sync.close(); } catch {}
    try { await dir.removeEntry(opfsName); } catch {}
    throw e;
  }
  const handle = nextHandle++;
  handles.set(handle, { kind: "opfs", sync, opfsName, size: startSize, mutated: false });
  let entry;
  try {
    entry = openHandleAsDataset(handle, startSize, id, file.name, true, opfsName, false);
  } catch (e) {
    try { await dir.removeEntry(opfsName); } catch {}
    throw e;
  }
  try {
    const meta = (await readOpfsMeta(dir)).filter((m) => m && m.opfsName !== opfsName);
    meta.push({ id, filename: file.name, opfsName, size: startSize });
    await writeOpfsMeta(dir, meta);
  } catch (e) {
    if (mod && entry.dsPtr) mod._gpsw_close(entry.dsPtr);
    releaseHandle(entry.handle);
    try { await dir.removeEntry(opfsName); } catch {}
    throw e;
  }
  datasets.set(id, entry);
  return entry;
}

async function restoreOpfsDatasets() {
  await ensureWasm();
  const restored = [];
  let dir;
  try {
    dir = await getOpfsDir();
  } catch {
    return restored;
  }
  const meta = await readOpfsMeta(dir);
  const keptMeta = [];
  const activeNames = new Set([OPFS_META]);
  for (const item of meta) {
    if (!item || typeof item.id !== "string" || typeof item.opfsName !== "string") continue;
    if (!SAFE_OPFS_RE.test(item.opfsName)) continue;
    let sync = null;
    try {
      const fh = await dir.getFileHandle(item.opfsName);
      sync = await fh.createSyncAccessHandle();
      const size = sync.getSize();
      if (!Number.isSafeInteger(size) || size < 0) throw new Error("bad OPFS size");
      const handle = nextHandle++;
      handles.set(handle, { kind: "opfs", sync, opfsName: item.opfsName, size, mutated: false });
      sync = null; // ownership transferred to handles map
      // Links to the page's own data, and to those in its address, have their names in them: they keep those.
      const id = datasets.has(item.id) || promised.has(item.id) ? sanitizeDatasetId(item.id) : item.id;
      const entry = openHandleAsDataset(handle, size, id, item.filename || item.opfsName, true, item.opfsName);
      restored.push(summarizeDataset(entry));
      keptMeta.push(item);
      activeNames.add(item.opfsName);
    } catch (err) {
      if (sync) {
        try { sync.close(); } catch {}
      }
      // If another tab currently holds the exclusive OPFS lock, preserve the entry and blob intact!
      if (err && err.name === "NoModificationAllowedError") {
        keptMeta.push(item);
        activeNames.add(item.opfsName);
      } else {
        try { await dir.removeEntry(item.opfsName); } catch {}
      }
    }
  }
  if (keptMeta.length !== meta.length) {
    try { await writeOpfsMeta(dir, keptMeta); } catch {}
  }
  // Sweep orphaned OPFS blobs (e.g. left by a mid-copy crash or corrupt _datasets.json).
  if (typeof dir.keys === "function") {
    try {
      for await (const name of dir.keys()) {
        if (!activeNames.has(name)) {
          try { await dir.removeEntry(name); } catch {}
        }
      }
    } catch {}
  }
  return restored;
}

async function removeDataset(id) {
  const ds = datasets.get(id);
  const opfsName = ds ? ds.opfsName : null;
  closeDatasetInternal(id);
  if (opfsName && SAFE_OPFS_RE.test(opfsName)) {
    try {
      const dir = await getOpfsDir();
      await dir.removeEntry(opfsName);
      await writeOpfsMeta(dir, (await readOpfsMeta(dir)).filter((m) => m && m.opfsName !== opfsName));
    } catch {}
  }
}

function summarizeDataset(entry) {
  return {
    id: entry.id,
    filename: entry.filename,
    points: entry.infoObj.points,
    url: entry.remote ? entry.remote.url : undefined,
    format: entry.infoObj.format,
    hasTime: Boolean(entry.infoObj.time),
    persisted: entry.persisted,
    bytes: entry.remote ? entry.remote.bytes : entry.infoObj.storage ? entry.infoObj.storage.bytes : (handles.get(entry.handle)?.size || 0),
    bad: mod ? mod._gpsw_is_bad(entry.dsPtr) : 0,
  };
}

function listSummaries() {
  return [...datasets.values()].map(summarizeDataset);
}

/* ---- HTTP Router (exact parity with src/server.c) ---- */

function textResp(status, msg, extraHeaders) {
  const headers = Object.assign(
    { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store", "X-Content-Type-Options": "nosniff" },
    extraHeaders || {}
  );
  return { status, headers, body: enc.encode(`${status} ${msg}\n`).buffer };
}

function parseIntStrict(s, minVal, maxVal, maxDigits = 20) {
  if (typeof s !== "string" || s.length === 0 || s.length > maxDigits) return null;
  if (s === "-0") return null;
  const minB = BigInt(minVal), maxB = BigInt(maxVal);
  if (minB >= 0n) {
    if (!/^(0|[1-9]\d*)$/.test(s)) return null;
  } else {
    if (!/^-?(0|[1-9]\d*)$/.test(s)) return null;
  }
  let bi;
  try { bi = BigInt(s); } catch { return null; }
  if (bi < minB || bi > maxB) return null;
  return bi;
}

function parseQuery(search) {
  const out = new Map();
  const raw = search.startsWith("?") ? search.slice(1) : search;
  if (!raw) return { params: out, err: null };
  for (const part of raw.split("&")) {
    if (!part) continue;
    const eq = part.indexOf("=");
    if (eq < 0) return { params: out, err: "malformed query parameter" };
    let k, v;
    try {
      k = decodeURIComponent(part.slice(0, eq).replace(/\+/g, " "));
      v = decodeURIComponent(part.slice(eq + 1).replace(/\+/g, " "));
    } catch {
      return { params: out, err: "bad %-escape in query" };
    }
    if (k.includes("\0") || v.includes("\0")) return { params: out, err: "NUL byte in query parameter" };
    if (out.has(k)) return { params: out, err: `${k} is given more than once` };
    out.set(k, v);
  }
  return { params: out, err: null };
}

function checkAllowed(params, allowed) {
  for (const k of params.keys()) {
    if (!allowed.has(k)) return `unknown parameter: ${k}`;
  }
  return null;
}

function parseTimePair(params, k0, k1) {
  const has0 = params.has(k0), has1 = params.has(k1);
  if (has0 !== has1) return { err: `${k0} and ${k1} must both be given` };
  if (!has0) return { has: false, t0: 0n, t1: 0n, err: null };
  const t0 = parseIntStrict(params.get(k0), -9223372036854775808n, 9223372036854775807n, 20);
  const t1 = parseIntStrict(params.get(k1), -9223372036854775808n, 9223372036854775807n, 20);
  if (t0 === null || t1 === null) return { err: `${k0}/${k1} must be signed 64-bit integers` };
  if (t0 > t1) return { err: `${k0} must be <= ${k1}` };
  return { has: true, t0, t1, err: null };
}

// Strict RFC 9110 §8.8.3 / §13.1.2 If-None-Match validator (mirrors src/server.c:parse_inm_list).
// Requires standalone "*" (no commas) for wildcard; rejects malformed/unquoted tokens & spaces in opaque-tags.
function etagMatches(inm, strongEtag) {
  if (!inm || typeof inm !== "string") return false;
  let s = 0, e = inm.length;
  while (s < e && (inm[s] === " " || inm[s] === "\t")) s++;
  while (e > s && (inm[e - 1] === " " || inm[e - 1] === "\t")) e--;
  if (s >= e) return false;
  if (e - s === 1 && inm[s] === "*") return true;

  let i = s;
  let tags = 0, matched = false;
  const skipWs = () => {
    while (i < e && (inm[i] === " " || inm[i] === "\t")) i++;
  };
  while (i < e) {
    if (inm[i] === ",") {
      i++;
      skipWs();
      continue;
    }
    if (inm[i] === "*") return false;
    if (inm[i] === "W" && i + 1 < e && inm[i + 1] === "/") {
      i += 2;
    }
    if (i >= e || inm[i] !== '"') return false;
    const start = i++;
    while (i < e && inm[i] !== '"') {
      const code = inm.charCodeAt(i);
      if (code < 0x21 || code === 0x7f || code > 0xff) return false;
      i++;
    }
    if (i >= e || inm[i] !== '"') return false;
    const tag = inm.slice(start, i + 1);
    i++;
    tags++;
    if (strongEtag && tag === strongEtag) matched = true;
    skipWs();
    if (i < e && inm[i] !== ",") return false;
    if (i < e && inm[i] === ",") { i++; skipWs(); }
  }
  return tags > 0 && Boolean(strongEtag && matched);
}

// What the last question read, and what the cache has: [bytes, bytes at most, hits, misses].
function explained() {
  return mod && mod._gpsw_explain_json() === 0 ? JSON.parse(dec.decode(readOutBytes())) : null;
}

function formatServerTiming(durMs) {
  const ex = explained();
  const parts = [`q;dur=${durMs.toFixed(2)}`];
  if (ex) {
    stats.chunkReads += ex.chunk_reads || 0;
    parts.push(`reads;desc="${ex.chunk_reads || 0}"`, `hits;desc="${ex.cache_hits || 0}"`);
    if (ex.ranks > 0) parts.push(`ranks;desc="${ex.ranks}"`);
  }
  return parts.join(", ");
}

/* Probing a disk-backed File on every request mirrors native server.c's per-request fstat()
 * guard: catches on-disk swaps even before inline 304s, v1 reads, or metadata-only queries. */
function probeHandleAlive(ds) {
  if (!ds || !mod) return false;
  if (ds.remote) return true; // each piece is checked when it comes
  if (mod._gpsw_is_bad(ds.dsPtr)) return false;
  const list = Array.isArray(ds.segHandles)
    ? (ds.handle >= 0 ? [ds.handle, ...ds.segHandles] : ds.segHandles)
    : [ds.handle];
  if (list.length === 0) {
    mod._gpsw_latch_mutated(ds.dsPtr);
    return false;
  }
  for (const hid of list) {
    const h = handles.get(hid);
    if (!h || h.mutated) {
      mod._gpsw_latch_mutated(ds.dsPtr);
      return false;
    }
    if (h.kind === "file") {
      try {
        if (h.file.size !== h.size || (h.lastModified !== undefined && h.file.lastModified !== h.lastModified)) {
          h.mutated = true;
          mod._gpsw_latch_mutated(ds.dsPtr);
          return false;
        }
        if (h.size > 0) {
          const probeLen = Math.min(1, h.size);
          const reader = new FileReaderSync();
          const buf = reader.readAsArrayBuffer(h.file.slice(0, probeLen));
          if (buf.byteLength !== probeLen) {
            h.mutated = true;
            mod._gpsw_latch_mutated(ds.dsPtr);
            return false;
          }
        }
      } catch (_err) {
        h.mutated = true;
        mod._gpsw_latch_mutated(ds.dsPtr);
        return false;
      }
    }
  }
  return true;
}

// Keep bad escapes and duplicates until their parameter's turn. A bad snapshot comes last.
function areaParams(search, allowed) {
  const q = new Map(), twice = new Set();
  const raw = search.startsWith("?") ? search.slice(1) : search;
  for (const part of raw ? raw.split("&") : []) {
    const eq = part.indexOf("=");
    const name = part.slice(0, eq);
    if (eq < 1 || !allowed.includes(name)) return null;
    if (q.has(name)) {
      twice.add(name);
      continue;
    }
    // Native query_value decodes bytes, leaves '+' alone and rejects NUL.
    // Non-ASCII bytes each count as one invalid character in these ASCII grammars.
    const value = part.slice(eq + 1).replace(/%([0-9a-f]{2})?/gi, (_, hex) =>
      hex ? String.fromCharCode(parseInt(hex, 16)) : "\0");
    q.set(name, value.includes("\0") ? null : value.replace(/[\x80-\xff]/g, "!"));
  }
  return { q, twice };
}

function areaError(rc) {
  // The native server keeps file-specific details out of HTTP errors.
  if (rc === -3) return textResp(500, "corrupt dataset");
  if (rc === -4) return textResp(500, "read error");
  return textResp(rc === -1 ? 400 : rc === -6 ? 422 : 500, lastError());
}

function areaResponse(ds, sub, search, method, ifNoneMatch, start) {
  const hist = sub === "/histogram", csv = sub === "/export.csv";
  const allowed = ["bbox", "poly", "snapshot", ...(hist ? ["bins"] : ["t0", "t1"])];
  if (csv) allowed.push("limit", "include_time");
  const params = areaParams(search, allowed);
  if (!params) {
    return textResp(400, hist ? "unknown parameter: histogram takes bbox or poly, bins and optional snapshot"
      : csv ? "unknown parameter: export takes bbox or poly, optional limit, t0, t1, include_time, snapshot"
            : "unknown parameter: count takes bbox or poly and optional t0, t1, snapshot");
  }
  const { q, twice } = params;
  let bins = 0, limit = 0, includeTime = 0;
  const hasTime = q.has("t0") || q.has("t1");
  let t0 = 0n, t1 = 0n;
  if (hist) {
    const b = q.get("bins");
    if (b === null) return textResp(400, "bins has a bad %-escape");
    if (b === undefined || b.length > 31) return textResp(400, "bins is required (64, 128, or 256)");
    if (twice.has("bins")) return textResp(400, "bins is given more than once");
    if (!["64", "128", "256"].includes(b)) return textResp(400, "bins must be 64, 128, or 256");
    bins = Number(b);
  }
  if (csv) {
    const value = q.has("limit") ? q.get("limit") : "1000000";
    if (value !== null && value.length <= 127 && twice.has("limit")) return textResp(400, "limit is given more than once");
    limit = Number(value);
    if (!/^\d{1,9}$/.test(value) || limit < 1 || limit > 1000000)
      return textResp(400, "limit must be a whole number from 1 to 1000000");
  }
  if (hasTime) {
    if (twice.has("t0") || twice.has("t1")) return textResp(400, "t0 or t1 is given more than once");
    const a = q.get("t0"), b = q.get("t1");
    if (a === undefined || b === undefined) return textResp(400, "t0 and t1 must both be set");
    if (a === null || b === null) return textResp(400, "t0 or t1 has a bad %-escape");
    const signed = (s) => s.length <= 31 && /^-?\d+$/.test(s) ? BigInt(s) : null;
    t0 = signed(a);
    t1 = signed(b);
    if (t0 === null || t1 === null || BigInt.asIntN(64, t0) !== t0 || BigInt.asIntN(64, t1) !== t1)
      return textResp(400, "t0 and t1 must be whole signed integers");
    if (t0 > t1) return textResp(400, "t0 must be <= t1");
  }
  if ((hist || hasTime) && !ds.infoObj.time) return textResp(400, "dataset has no time index");
  if (q.has("include_time")) {
    const v = q.get("include_time");
    if (v === null) return textResp(400, "include_time has a bad %-escape");
    if (v.length <= 127 && twice.has("include_time")) return textResp(400, "include_time is given more than once");
    if (v !== "0" && v !== "1") return textResp(400, "include_time must be 0 or 1");
    includeTime = Number(v);
    if (includeTime && !ds.infoObj.time) return textResp(400, "dataset has no time index");
  }

  const poly = q.has("poly");
  if (poly && q.has("bbox")) return textResp(400, "specify only one of bbox or poly");
  if (!poly && !q.has("bbox")) return textResp(400, "bbox=west,south,east,north is required");
  const key = poly ? "poly" : "bbox", shape = q.get(key);
  if (twice.has("poly")) return textResp(400, "poly is given more than once");
  if (shape === null) return textResp(400, `${key} has a bad %-escape`);
  if (poly && !shape) return textResp(400, "poly must list 3 to 64 lon,lat vertices");
  if (!poly && shape.length > 127) return textResp(400, "bbox is too long (127 characters at most)");
  if (twice.has("bbox")) return textResp(400, "bbox is given more than once");
  // As in the native server: first what is wrong with the request (but a polygon's shape comes last), then a damaged file,
  // then a snapshot of another version.
  const rc = poly ? 0 : withCString(shape, (p) => mod._gpsw_validate_bbox(p));
  if (rc) return areaError(rc);
  const wrongSnapshot = snapshotError(ds, q, twice);
  if (wrongSnapshot && wrongSnapshot.status === 400) return wrongSnapshot;
  if (!probeHandleAlive(ds))
    return textResp(500, mod._gpsw_is_bad(ds.dsPtr) === 1 ? "corrupt dataset" : "mutated dataset");
  if (wrongSnapshot) return wrongSnapshot;
  if (poly && shape.length > 3199) return textResp(422, "poly exceeds 3199 decoded bytes");

  return runArea(ds, shape, { poly, bins, limit, includeTime, hasTime, t0, t1 }, method, ifNoneMatch, start);
}

// The header that says of which version an answer is.
const snapshotOf = (ds) => (ds.vTag ? { "X-Snapshot": ds.vTag } : {});

// The answer to a snapshot= that is no version, or not the one of the open file; null if there is nothing to say.
function snapshotError(ds, q, twice) {
  if (!q.has("snapshot")) return null;
  const v = q.get("snapshot");
  if (v === null) return textResp(400, "snapshot has a bad %-escape");
  if (v.length <= 32 && twice.has("snapshot")) return textResp(400, "snapshot is given more than once");
  if (!VALID_VTAG_RE.test(v)) return textResp(400, "snapshot must be a version (v) from /api/datasets");
  if (!ds.vTag) return textResp(400, "dataset has no version (v)");
  return v === ds.vTag ? null : textResp(409, `the dataset's version is now ${ds.vTag}`);
}

function runArea(ds, shape, params, method, ifNoneMatch, start) {
  const { poly, bins, limit, includeTime, hasTime, t0, t1 } = params;
  const csv = limit > 0;
  const wildcard = etagMatches(ifNoneMatch, null);
  const headersOnly = method === "HEAD" || wildcard;
  return withCString(shape, (p) => {
    // Polygon exports must stage rows even for HEAD and 304, so the same budgets apply.
    let rc;
    if (poly) rc = mod._gpsw_poly(ds.dsPtr, p, Number(hasTime), t0, t1, bins, limit, includeTime, Number(headersOnly));
    else if (bins) rc = mod._gpsw_histogram(ds.dsPtr, p, bins);
    else if (csv && !headersOnly) rc = mod._gpsw_export_csv(ds.dsPtr, p, Number(hasTime), t0, t1, limit, includeTime);
    else rc = mod._gpsw_count(ds.dsPtr, p, Number(hasTime), t0, t1);
    if (rc) return areaError(rc);
    const headers = { "Cache-Control": csv ? "no-store" : "no-cache", ...(csv ? {} : snapshotOf(ds)) };
    if (wildcard) {
      mod._gpsw_out_clear();
      return { status: 304, headers, body: new ArrayBuffer(0) };
    }
    if (csv) {
      const total = mod._gpsw_out_u64(0);
      const rows = !poly && headersOnly ? (total < BigInt(limit) ? total : BigInt(limit)) : mod._gpsw_out_u64(1);
      headers["Content-Type"] = "text/csv; charset=utf-8";
      headers["Content-Disposition"] = `attachment; filename="${ds.id}-export.csv"`;
      headers["X-Total-Points"] = total.toString();
      headers["X-Rows"] = rows.toString();
    }
    const bytes = readOutBytes();
    if (!csv) {
      headers["Content-Type"] = "application/json";
      headers["Server-Timing"] = formatServerTiming(performance.now() - start);
    }
    return { status: 200, headers, body: headersOnly ? new ArrayBuffer(0) : bytes.buffer };
  });
}

function handleHttp(req) {
  stats.requests++;
  const t0 = req.since || performance.now();
  const method = (req.method || "GET").toUpperCase();
  const { pathname, search, scheme, host, ifNoneMatch } = req;
  if (method.length + pathname.length + (search || "").length + "  HTTP/1.1\r\n".length > 8192)
    return textResp(414, "request line too long");

  if (pathname === "/healthz") {
    let anyBad = false;
    const dsList = [];
    for (const d of datasets.values()) {
      probeHandleAlive(d);
      const bad = mod._gpsw_is_bad(d.dsPtr);
      if (bad) anyBad = true;
      dsList.push({ id: d.id, status: bad === 1 ? "corrupt" : bad === 2 ? "mutated" : "ok" });
    }
    const payload = JSON.stringify({ status: anyBad ? "degraded" : "ok", engine: "wasm", datasets: dsList }) + "\n";
    return {
      status: anyBad ? 503 : 200,
      headers: { "Content-Type": "application/json", "Cache-Control": "no-store" },
      body: enc.encode(payload).buffer,
    };
  }

  if (pathname === "/metrics") {
    const memBytes = mod && mod.HEAPU8 ? mod.HEAPU8.byteLength : 0;
    const [used, capacity, hits, misses] = explained()?.cache || [0, 0, 0, 0];
    const body = [
      "# TYPE gpstiles_process_resident_memory_bytes gauge",
      `gpstiles_process_resident_memory_bytes ${memBytes}`,
      "# TYPE gpstiles_tile_304_inline_total counter",
      `gpstiles_tile_304_inline_total ${stats.inline304}`,
      "# TYPE gpstiles_chunk_reads_total counter",
      `gpstiles_chunk_reads_total ${stats.chunkReads}`,
      "# TYPE gpstiles_png_encodes_total counter",
      `gpstiles_png_encodes_total ${stats.pngEncodes}`,
      "# TYPE gpstiles_cache_used_bytes gauge",
      `gpstiles_cache_used_bytes ${used}`,
      "# TYPE gpstiles_cache_capacity_bytes gauge",
      `gpstiles_cache_capacity_bytes ${capacity}`,
      "# TYPE gpstiles_cache_hits_total counter",
      `gpstiles_cache_hits_total ${hits}`,
      "# TYPE gpstiles_cache_misses_total counter",
      `gpstiles_cache_misses_total ${misses}`,
      "",
    ].join("\n");
    return {
      status: 200,
      headers: { "Content-Type": "text/plain; version=0.0.4; charset=utf-8", "Cache-Control": "no-store" },
      body: enc.encode(body).buffer,
    };
  }

  if (pathname === "/api/datasets") {
    if (search) return textResp(400, "datasets does not take query parameters");
    const items = [];
    for (const d of datasets.values()) {
      if (!probeHandleAlive(d)) return textResp(500, "mutated or corrupt dataset");
      if (mod._gpsw_info_json(d.dsPtr) !== 0) continue;
      const text = dec.decode(readOutBytes());
      items.push(d.remote ? `${text.slice(0, -1)},"remote":true}` : text);
    }
    const body = `{"datasets":[${items.join(",")}]}\n`;
    return {
      status: 200,
      headers: { "Content-Type": "application/json", "Cache-Control": "no-cache" },
      body: enc.encode(body).buffer,
    };
  }

  const area = /^\/api\/datasets\/([^/]+)(\/(?:count|histogram|export\.csv))$/.exec(pathname);
  if (area) {
    const ds = datasets.get(area[1]);
    if (!ds) return textResp(404, "unknown dataset");
    return areaResponse(ds, area[2], search || "", method, ifNoneMatch, t0);
  }

  const parsedQ = parseQuery(search || "");
  if (parsedQ.err) return textResp(400, parsedQ.err);
  const q = parsedQ.params;

  if (pathname.startsWith("/api/datasets/")) {
    const rest = pathname.slice("/api/datasets/".length);
    const slash = rest.indexOf("/");
    const id = slash < 0 ? rest : rest.slice(0, slash);
    const sub = slash < 0 ? "" : rest.slice(slash);
    const ds = datasets.get(id);
    if (!ds) return textResp(404, "no such dataset");

    if (sub === "") {
      if (search) return textResp(400, "dataset info does not take query parameters");
      if (!probeHandleAlive(ds)) return textResp(500, "mutated or corrupt dataset");
      if (mod._gpsw_info_json(ds.dsPtr) !== 0) return textResp(500, lastError());
      const body = dec.decode(readOutBytes()) + "\n";
      return { status: 200, headers: { "Content-Type": "application/json", "Cache-Control": "no-cache" }, body: enc.encode(body).buffer };
    }

    if (sub === "/tilejson.json") {
      if (search) return textResp(400, "tilejson does not take query parameters");
      if (!probeHandleAlive(ds)) return textResp(500, "mutated or corrupt dataset");
      const rc = withCString(scheme || "http", (sp) => withCString(host || "localhost", (hp) => mod._gpsw_tilejson(ds.dsPtr, sp, hp)));
      if (rc !== 0) return textResp(rc === -1 ? 400 : 500, lastError());
      return { status: 200, headers: { "Content-Type": "application/json", "Cache-Control": "private, no-cache" }, body: readOutBytes().buffer };
    }

    if (sub === "/hotspots") {
      const unk = checkAllowed(q, new Set(["bbox", "t0", "t1", "t0b", "t1b", "k", "v"]));
      if (unk) return textResp(400, unk);
      const tp = parseTimePair(q, "t0", "t1");
      if (tp.err) return textResp(400, tp.err);
      const tb = parseTimePair(q, "t0b", "t1b");
      if (tb.err) return textResp(400, tb.err);
      if (q.has("v") && !VALID_VTAG_RE.test(q.get("v"))) return textResp(400, "v must be 1 to 32 [A-Za-z0-9_-] characters");
      const kBi = q.has("k") ? parseIntStrict(q.get("k"), 1, 8, 2) : 5n;
      if (kBi === null) return textResp(400, "k must be an integer from 1 to 8");
      if (!probeHandleAlive(ds)) return textResp(500, "mutated or corrupt dataset");
      const hasBbox = q.has("bbox");
      const bbox = hasBbox ? q.get("bbox") : "";
      if (hasBbox && bbox === "") return textResp(400, "bad bbox");
      const rc = withCString(bbox, (bp) => mod._gpsw_hotspots(ds.dsPtr, hasBbox ? bp : 0, tp.has ? 1 : 0, tp.t0, tp.t1, tb.has ? 1 : 0, tb.t0, tb.t1, Number(kBi)));
      if (rc !== 0) return textResp(rc === -1 ? 400 : 500, lastError());
      const bytes = readOutBytes();
      const cc = ds.vTag && q.get("v") === ds.vTag ? "private, max-age=31536000, immutable" : "no-cache";
      const headers = { "Cache-Control": cc, "Server-Timing": formatServerTiming(performance.now() - t0), ...snapshotOf(ds) };
      if (etagMatches(ifNoneMatch, null)) return { status: 304, headers, body: new ArrayBuffer(0) };
      return { status: 200, headers: { "Content-Type": "application/json", ...headers }, body: bytes.buffer };
    }

    return textResp(404, "not found");
  }

  if (pathname.startsWith("/tiles/")) {
    const parts = pathname.slice("/tiles/".length).split("/");
    if (parts.length !== 4) return textResp(404, "bad tile path");
    const [id, zStr, xStr, yFile] = parts;
    const ds = datasets.get(id);
    if (!ds) return textResp(404, "no such dataset");
    let fmt = -1, yStr = "";
    if (yFile.endsWith(".png")) { fmt = 0; yStr = yFile.slice(0, -4); }
    else if (yFile.endsWith(".counts")) { fmt = 1; yStr = yFile.slice(0, -7); }
    else return textResp(404, "unknown tile format");

    const zBi = parseIntStrict(zStr, 0, 24, 2);
    if (zBi === null) return textResp(404, "no such tile");
    const z = Number(zBi);
    const maxCoord = (1n << BigInt(z)) - 1n;
    const xBi = parseIntStrict(xStr, 0n, maxCoord, 9);
    const yBi = parseIntStrict(yStr, 0n, maxCoord, 9);
    if (xBi === null || yBi === null) return textResp(404, "no such tile");
    const x = Number(xBi), y = Number(yBi);

    const allowed = fmt === 1 ? new Set(["t0", "t1", "v"]) : new Set(["t0", "t1", "t0b", "t1b", "max", "v"]);
    const unk = checkAllowed(q, allowed);
    if (unk) return textResp(400, unk);
    if (q.has("v") && !VALID_VTAG_RE.test(q.get("v"))) return textResp(400, "v must be 1 to 32 [A-Za-z0-9_-] characters");
    const tp = parseTimePair(q, "t0", "t1");
    if (tp.err) return textResp(400, tp.err);
    const tb = fmt === 0 ? parseTimePair(q, "t0b", "t1b") : { has: false, t0: 0n, t1: 0n, err: null };
    if (tb.err) return textResp(400, tb.err);
    if (tb.has && !tp.has) return textResp(400, "t0b and t1b require t0 and t1");
    if ((tp.has || tb.has) && !ds.infoObj.time) return textResp(400, "dataset has no time index");
    let maxOv = 0n;
    if (fmt === 0 && q.has("max")) {
      const mBi = parseIntStrict(q.get("max"), 1n, 18446744073709551615n, 20);
      if (mBi === null) return textResp(400, "invalid max");
      maxOv = mBi;
    }

    if (!probeHandleAlive(ds)) return textResp(500, "mutated or corrupt dataset");
    const vMatch = Boolean(ds.vTag && q.get("v") === ds.vTag && !mod._gpsw_is_bad(ds.dsPtr));
    const cc = vMatch ? "private, max-age=31536000, immutable" : "no-cache";
    let etag = "";
    if (!tb.has && ds.infoObj.format === 2 && !mod._gpsw_is_bad(ds.dsPtr)) {
      if (mod._gpsw_tile_etag(ds.dsPtr, fmt, z, x, y, tp.has ? 1 : 0, tp.t0, tp.t1, maxOv > 0n ? 1 : 0, maxOv) === 0) {
        etag = dec.decode(readOutBytes());
      }
      if (etag && etagMatches(ifNoneMatch, etag)) {
        stats.inline304++;
        return {
          status: 304,
          headers: { ETag: etag, "Cache-Control": cc, "Server-Timing": `inline;dur=${(performance.now() - t0).toFixed(2)}`, ...snapshotOf(ds) },
          body: new ArrayBuffer(0),
        };
      }
    }

    if (fmt === 1) {
      const rc = mod._gpsw_tile_counts(ds.dsPtr, z, x, y, tp.has ? 1 : 0, tp.t0, tp.t1);
      if (rc !== 0) return textResp(rc === -1 ? 400 : rc === -5 ? 404 : 500, lastError());
      stats.countsEncodes++;
      const pts = mod._gpsw_out_u64(0).toString();
      const bytes = readOutBytes();
      const st = formatServerTiming(performance.now() - t0);
      const headers = {
        "Content-Type": "application/vnd.gpstiles.counts",
        "X-Points": pts,
        "Cache-Control": cc,
        "Server-Timing": st,
        ...snapshotOf(ds),
      };
      if (etag) headers.ETag = etag;
      return { status: 200, headers, body: bytes.buffer };
    }

    const rc = mod._gpsw_tile_png(ds.dsPtr, z, x, y, tp.has ? 1 : 0, tp.t0, tp.t1, tb.has ? 1 : 0, tb.t0, tb.t1, maxOv);
    if (rc !== 0) return textResp(rc === -1 ? 400 : rc === -5 ? 404 : 500, lastError());
    stats.pngEncodes++;
    const pts = mod._gpsw_out_u64(0).toString();
    const ptsA = tb.has ? mod._gpsw_out_u64(1).toString() : null;
    const ptsB = tb.has ? mod._gpsw_out_u64(2).toString() : null;
    const bytes = readOutBytes();
    const st = formatServerTiming(performance.now() - t0);
    const headers = {
      "Content-Type": "image/png",
      "X-Points": pts,
      "Cache-Control": cc,
      "Server-Timing": st,
      ...snapshotOf(ds),
    };
    if (tb.has) {
      headers["X-Points-A"] = ptsA;
      headers["X-Points-B"] = ptsB;
    }
    if (etag) headers.ETag = etag;
    return { status: 200, headers, body: bytes.buffer };
  }

  return textResp(404, "not found");
}

/* ---- Datasets on a web server (step 45) ---- */

// The reader can't wait in the middle of a question. It notes the pieces that aren't here (wants), finishes with made-up ones,
// and is asked again when they have come, until nothing was missing. Only that answer counts.
const REMOTE_HEAD = 512; // of a .gpt2: its header
const REMOTE_MANIFEST = 65536; // of a .gpsm: all of it
const REMOTE_START = 128 << 10; // of a sidecar: its root, and the first pages of the pyramid's index
const REMOTE_BUDGET = 64 << 20; // bytes for one question; one that needs more is refused
const REMOTE_ROUNDS = 200;
const REMOTE_REPAIRS = 3; // how often one question fetches a piece again, and then opens the dataset again, because it is wrong
const REMOTE_PATIENCE = 3000; // milliseconds: of several files that are opened together, the map then shows those that are open

const net = new RemoteNet((url, init) => fetch(url, init), (bytes, requests) => self.postMessage({ type: "traffic", bytes, requests }));
const asking = new Set(); // the questions that aren't answered yet, the oldest first: {uses, wants}, of their last run
const waiting = []; // wakes those of them that wait until there is room
let run = null; // what the reader does right now

// One run of a question: what it uses, and what it misses.
class Run {
  constructor(budget) {
    this.number = ++net.run;
    this.budget = budget; // bytes that it may still ask for
    this.start = performance.now();
    this.uses = new Set(); // parts of files
    this.wants = []; // [file, from, to]
    this.ends = new Map(); // the same: file -> Map(from -> to)
    this.bytes = 0;
    this.over = false;
    this.wrong = new Map(); // what is here, but isn't what the index says: a name for each -> [file, from, to]
  }

  // Notes a piece; false if this run shall end here.
  add(file, from, to) {
    let ends = this.ends.get(file);
    if (!ends) this.ends.set(file, (ends = new Map()));
    if (ends.get(from) >= to) return true;
    const now = performance.now();
    if (this.wants.length === 0) this.patience = Math.max(150, 2 * (now - this.start));
    else if (now - this.start > this.patience) return false;
    this.over = this.bytes + to - from > this.budget;
    if (this.over) return false;
    ends.set(from, to);
    this.wants.push([file, from, to]);
    this.bytes += to - from;
    return true;
  }
}

function gpsHave(handle, offBig, lenBig, ask) {
  const { file } = handles.get(handle);
  const from = Number(offBig), to = from + Number(lenBig);
  if (file.size && to > file.size) return 1; // the file ends before: reading says so
  if (file.has(from, to, run)) return 1;
  return ask && !run.add(file, from, to) ? -1 : 0;
}

function gpsWrong(handle, offBig, lenBig) {
  const { file } = handles.get(handle), from = Number(offBig);
  run.wrong.set(`${from} ${file.url}`, [file, from, from + Number(lenBig)]);
}

const ABSENT = -2147483647;

function remoteRead(file, ptr, len, off) {
  if (off > file.size) return -EIO;
  const to = Math.min(off + len, file.size);
  if (to === off) return 0;
  if (!file.has(off, to, run)) {
    run.add(file, off, to);
    return ABSENT;
  }
  file.copy(off, to, mod.HEAPU8.subarray(ptr, ptr + to - off));
  stats.bytesRead += to - off;
  return to - off;
}

// Runs `question` until it had all it needed, and says what it returned then. repair(error): opens the dataset again, because it
// isn't what its index says. large: what to say if the question needs too much.
async function askRemote(question, { signal, repair, large }) {
  const me = { uses: new Set(), wants: [] }, wrong = new Map(); // piece -> how often it was wrong
  const stillAsked = () => {
    if (signal && signal.aborted) throw new RemoteError(499, "nobody waits for the answer any more");
  };
  asking.add(me);
  try {
    let left = REMOTE_BUDGET, repairs = 0;
    for (let round = 0; ; round++) {
      stillAsked();
      const now = new Run(left), counted = { ...stats };
      let result;
      run = now;
      mod._gpsw_remote_begin();
      try {
        result = question();
      } finally {
        run = null;
      }
      const missing = mod._gpsw_remote_missing(), damaged = mod._gpsw_remote_damaged();
      if (!missing && !damaged) return result;
      Object.assign(stats, counted); // as if this run hadn't been
      if (now.over)
        throw new RemoteError(422, large || `the answer lies in more than ${REMOTE_BUDGET >> 20} MB of the file on the server: ask about a smaller place or a shorter time`);
      if (round === REMOTE_ROUNDS) throw new RemoteError(500, "the question needs too many steps");
      Object.assign(me, { uses: now.uses, wants: now.wants });
      try {
        for (const [piece, [file, from, to]] of now.wrong) {
          wrong.set(piece, (wrong.get(piece) || 0) + 1);
          if (wrong.get(piece) > REMOTE_REPAIRS) throw new RemoteError(500, "changed or damaged on the server", "changed", file);
          net.doubt(file, from, to);
        }
        if (damaged && now.wrong.size === 0) throw new RemoteError(500, `changed or damaged on the server (${lastError()})`, "changed");
        if (me.wants.length === 0 && now.wrong.size === 0) throw new RemoteError(500, "the reader misses something, and doesn't say what");
        while (me.wants.length > 0 && !roomFor(me)) {
          await new Promise((go) => {
            waiting.push(go);
            if (signal) signal.addEventListener("abort", go, { once: true });
          });
          stillAsked();
        }
        await net.bring(me.wants, signal);
        left -= now.bytes;
      } catch (e) {
        if (!(e instanceof RemoteError) || !["changed", "none"].includes(e.kind) || !repair || ++repairs > REMOTE_REPAIRS) throw e;
        done(me); // or its pieces would be in the way of those that are needed now
        await repair(e);
        asking.add(me);
        wrong.clear();
        left = REMOTE_BUDGET;
      }
    }
  } finally {
    done(me);
  }
}

// A question needs its pieces no more: those that wait for room may go on.
function done(me) {
  asking.delete(me);
  net.trim(asking);
  for (const go of waiting.splice(0)) go();
}

// All questions together may need more than there is memory for. The oldest gets what it needs, the others when it is done.
function roomFor(me) {
  const most = net.most(me.wants);
  if (asking.values().next().value === me || net.held() + most <= REMOTE_MOST) return true;
  net.trim(asking);
  return net.held() + most <= REMOTE_MOST;
}

async function answerRemote(req, id, signal) {
  const since = performance.now(), { url } = datasets.get(id).remote;
  let asked = datasets.get(id);
  const repair = async (e) => {
    const ds = datasets.get(id);
    if (ds && ds === asked) await reopenRemote(id, ds, e); // else it was, for another question
    asked = datasets.get(id);
  };
  const question = () => {
    const ds = datasets.get(id); // meanwhile somebody may have opened another file of this name
    if (!ds || !ds.remote || ds.remote.url !== url) throw new RemoteError(404, "this dataset was closed");
    return handleHttp({ ...req, since });
  };
  try {
    return await askRemote(question, { signal, repair });
  } catch (e) {
    if (e instanceof RemoteError) return textResp(e.status, e.message);
    throw e;
  }
}

function withBytes(bytes, fn) {
  const ptr = mod._gpsw_alloc(bytes.length + 1);
  if (!ptr) throw new Error("wasm OOM");
  try {
    mod.HEAPU8.set(bytes, ptr);
    return fn(ptr);
  } finally {
    mod._gpsw_free(ptr);
  }
}

// What a function of the reader says about the start of a file.
function about(file, bytes, call) {
  return withBytes(bytes, (p) => {
    if (call(p, bytes.length) !== 0) throw new RemoteError(500, lastError(), "changed", file);
    return JSON.parse(dec.decode(readOutBytes()));
  });
}

// The part of a sidecar that the reader needs at once, or null if there is none.
async function sidecarRoot(side) {
  let start;
  try {
    start = await net.first(side, REMOTE_START, REMOTE_HEAD);
  } catch (e) {
    if (e instanceof RemoteError) return null;
    throw e;
  }
  await ensureWasm();
  const { bytes, root_end: end } = about(side, start, mod._gpsw_remote_info);
  if (side.size && side.size !== bytes) throw new RemoteError(500, "has another size than it says", "changed", side);
  side.size = bytes;
  while (side.lacking(0, end).length > 0) await net.bring([[side, 0, end]]);
  const root = new Uint8Array(end);
  side.copy(0, end, root);
  return root;
}

// The files that a .gpsm names; `head` is all of it.
function filesOf(manifest, head) {
  const names = about(manifest, head, mod._gpsw_manifest_filenames), view = new DataView(head.buffer);
  return names.map((name, i) => {
    const file = net.open(new URL(encodeURIComponent(name), manifest.url).href, manifest.dataset), of = (off) => view.getBigUint64(512 + 128 * i + off, true);
    file.size = Number(of(40));
    file.tag = `${encodeURIComponent(file.url)}/${of(48).toString(16)}-${of(56).toString(16)}`; // its fingerprint: a commit leaves most files as they are
    return file;
  });
}

// Opens the data at `url`: with the sidecar beside it, if there is one and it fits, or else without.
async function openRemoteOnce(url, id, sidecar) {
  const files = [], own = []; // of the dataset, and the reader's numbers for those that it reads
  const numberOf = (file) => {
    handles.set(nextHandle, { kind: "remote", file, size: file.size, mutated: false });
    own.push(nextHandle);
    return nextHandle++;
  };
  let dsPtr = 0;
  try {
    net.batch++; // it isn't answered later because of what others ask
    const several = /\.gpsm$/i.test(new URL(url).pathname), data = net.open(url, files);
    const side = sidecar ? net.open(Object.assign(new URL(url), { pathname: `${new URL(url).pathname}.gpri` }).href, files) : null;
    const [head, root] = await Promise.all([net.first(data, several ? REMOTE_MANIFEST : REMOTE_HEAD, REMOTE_HEAD), side && sidecarRoot(side)]);
    await ensureWasm();
    if (!several && dec.decode(head.subarray(0, 8)) !== "GPSTILE2") throw new RemoteError(500, "isn't a .gpt2 file", "changed", data);
    if (head.length < REMOTE_HEAD) throw new RemoteError(500, "is too short to be a .gpt2 or .gpsm file", "changed", data);
    if (!several && !data.size) data.size = Number(new DataView(head.buffer).getBigUint64(328, true)); // the server hasn't told it
    const numbers = new Int32Array((several ? filesOf(data, head) : [data]).map(numberOf)), sideNumber = root ? numberOf(side) : -1;
    // With a sidecar this needs nothing more. Without one the reader goes through all of the files' indexes.
    const question = () => withCString(id, (idPtr) => withBytes(root || new Uint8Array(0), (p) => withBytes(head, (q) => withBytes(new Uint8Array(numbers.buffer), (n) =>
      mod._gpsw_open_remote(p, root ? root.length : 0, sideNumber, q, head.length, n, numbers.length, BigInt(data.size), idPtr)))));
    dsPtr = await askRemote(() => {
      const p = question();
      // Unless something isn't here yet, or came damaged: then the reader is asked again.
      if (!p && !mod._gpsw_remote_missing() && run.wrong.size === 0) throw new RemoteError(500, lastError(), "changed", data);
      return p;
    }, { large: `${data.name}: its index has more than ${REMOTE_BUDGET >> 20} MB. That takes a sidecar beside it (tools/site.py makes one)` });
    if (mod._gpsw_info_json(dsPtr) !== 0) throw new Error(lastError());
    const infoObj = JSON.parse(dec.decode(readOutBytes()));
    if (!several) data.tag = `${encodeURIComponent(url)}/${infoObj.v}`;
    if (root) side.tag = `${encodeURIComponent(side.url)}/${new DataView(root.buffer).getUint32(508, true).toString(16)}`; // its header's CRC-32
    if (several) net.close(data);
    if (side && !root) net.close(side);
    return {
      id, filename: data.name, handle: own[0], segHandles: own.slice(1), dsPtr, persisted: false, opfsName: null, infoObj, vTag: infoObj.v || "",
      remote: { url, side: root ? side : null, reopening: null, bytes: files.reduce((n, f) => n + f.size, 0) },
    };
  } catch (e) {
    if (dsPtr) mod._gpsw_close(dsPtr);
    for (const h of own) releaseHandle(h);
    for (const f of files) net.close(f);
    throw e;
  }
}

// What comes may not fit together, because it is just being replaced: tries again. The third time it is done without the sidecar:
// that only says where to look, and all it says is in the data as well.
async function openRemoteEntry(url, id, sidecar = true) {
  for (let n = 1; ; n++) {
    try {
      return await openRemoteOnce(url, id, sidecar && n < 3);
    } catch (e) {
      const again = e instanceof RemoteError && (e.kind === "changed" || (e.kind === "none" && e.file.url !== url));
      if (!again || n === 5) throw e;
    }
  }
}

// Files that are being opened: address -> {done, ok, no}, a promise that ends when the dataset is listed, or can't be opened.
const coming = new Map();

// Opens files on web servers, all at once, while anything else can go on. -> what went wrong, a line for each that isn't open. They are
// listed in this order: when all are open, or after a while those that are, and then each one that comes. atStart: before the files
// that this browser has kept. tell(missing): the list has changed, or that while is over; these addresses may still come
async function openUrls(addresses, atStart, tell) {
  ensureWasm().catch(() => {}); // meanwhile the first bytes of each can come
  const errors = [], entries = [], missing = new Set(addresses), mine = new Set();
  let waited = false;
  const list = () => {
    const come = entries.filter(Boolean);
    entries.fill(null);
    for (const entry of come) {
      datasets.set(entry.id, entry);
      promised.delete(entry.id);
      coming.get(entry.remote.url).ok();
      coming.delete(entry.remote.url);
    }
    for (const kept of atStart && come.length > 0 ? [...datasets.values()].filter((d) => d.persisted) : []) {
      datasets.delete(kept.id);
      datasets.set(kept.id, kept);
    }
    if (come.length > 0 || missing.size > 0) tell([...missing]);
  };
  const late = setTimeout(() => { waited = true; list(); }, REMOTE_PATIENCE);
  await Promise.all(addresses.map(async (address, i) => {
    let url = {}, id = "";
    try {
      url = Object.assign(new URL(address, self.location.href), { hash: "" });
      if (!/^https?:$/.test(url.protocol)) throw new Error("only http and https addresses can be opened");
      if (!/\.(gpt2|gpsm)$/i.test(url.pathname)) throw new Error("the address has to end with .gpt2 or .gpsm");
      if (mine.has(url.href) || coming.has(url.href) || [...datasets.values()].some((d) => d.remote && d.remote.url === url.href)) {
        if (coming.has(url.href) && !mine.has(url.href)) await coming.get(url.href).done; // somebody opens it: what goes wrong is said here, too
        missing.delete(address);
        return;
      }
      mine.add(url.href);
      id = sanitizeDatasetId(decoded(url.pathname));
      promised.add(id);
      const it = {};
      it.done = new Promise((ok, no) => Object.assign(it, { ok, no }));
      it.done.catch(() => {}); // it is said below
      coming.set(url.href, it);
      entries[i] = await openRemoteEntry(url.href, id);
      missing.delete(address);
    } catch (e) {
      const own = e.file && address.endsWith(e.file.name); // then its name is there already
      errors.push(`can't open "${address.slice(0, 200)}": ${own ? e.reason : e.message}`);
      missing.delete(address);
      if (id) {
        promised.delete(id);
        coming.get(url.href).no(e);
        coming.delete(url.href);
      }
    }
    if (waited) list();
  }));
  clearTimeout(late);
  list();
  return errors;
}

// The data were replaced, it seems, or something is damaged: opens dataset `ds` again, once for all questions that find that out.
// Without its sidecar, if that is what is wrong, or if nobody knows what is.
function reopenRemote(id, ds, reason) {
  const { url, side } = ds.remote;
  if (!ds.remote.reopening) {
    ds.remote.reopening = openRemoteEntry(url, id, Boolean(reason.file) && reason.file !== side).then((entry) => {
      const open = datasets.get(id) === ds, same = entry.vTag === ds.vTag && !entry.remote.side === !side;
      if (open && !same) datasets.set(id, entry); // in its place
      closeEntry(open && !same ? ds : entry);
      if (open && same) throw reason; // what is wrong stays wrong: the other questions can go on
    }, (e) => {
      throw new RemoteError(500, `${reason.message}, and it can't be opened again: ${e.message}`);
    }).catch((e) => {
      setTimeout(() => { ds.remote.reopening = null; }, 1000); // the next question may try again, but not at once
      throw e;
    });
  }
  return ds.remote.reopening;
}

function remoteIdOf(pathname) {
  const m = /^\/(?:api\/datasets|tiles)\/([^/]+)/.exec(pathname);
  const ds = m && datasets.get(m[1]);
  return ds && ds.remote ? m[1] : "";
}

// What the page is opening. The map is loaded meanwhile, and its question for the datasets waits until there are some.
let told = null; // the names of the datasets that it got as an answer the last time
const allNames = () => [...datasets.keys()].join();
// For the page: the datasets that are open. late: the map has been told others, and has to be loaded again. That is said once.
function listed() {
  const late = told !== null && told !== allNames();
  if (late) told = allNames();
  return { datasets: listSummaries(), late };
}
const opening = new Set();
function starting(work) {
  opening.add(work);
  work.catch(() => {}).then(() => opening.delete(work));
  return work;
}

// The page's number of a request -> what stops it. The page may give a request up before it is here, or after it was answered,
// so the last ones that are over are remembered.
const stops = new Map(), over = new Set();
function stopOf(ask) {
  if (!ask) return new AbortController();
  if (!stops.has(ask)) stops.set(ask, new AbortController());
  return stops.get(ask);
}

function isOver(ask) {
  over.add(ask);
  if (over.size <= 1000) return;
  const [first] = over;
  over.delete(first);
  stops.delete(first);
}

function attachSwPort(port) {
  const old = swPort;
  if (old && old !== port) setTimeout(() => old.close(), 60000); // it may still wait for answers
  swPort = port;
  port.onmessage = async (ev) => {
    const req = ev.data || {};
    if (req.type !== "http") return;
    const alive = setInterval(() => port.postMessage({ id: req.id, busy: true }), 5000);
    try {
      await ensureWasm();
      if (req.pathname === "/api/datasets") {
        await Promise.allSettled([...opening]);
        if (req.ask) told = allNames();
      }
      const remoteId = remoteIdOf(req.pathname);
      let resp;
      if (remoteId) {
        resp = await answerRemote(req, remoteId, stopOf(req.ask).signal);
      } else {
        resp = handleHttp(req);
      }
      const transfer = resp.body && resp.body.byteLength > 0 ? [resp.body] : [];
      port.postMessage({ id: req.id, status: resp.status, headers: resp.headers, body: resp.body }, transfer);
    } catch (err) {
      const body = enc.encode(`500 ${err && err.message ? err.message : "worker error"}\n`).buffer;
      port.postMessage(
        { id: req.id, status: 500, headers: { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store" }, body },
        [body]
      );
    } finally {
      clearInterval(alive);
      if (req.ask) isOver(req.ask);
    }
  };
  port.start();
}

self.onmessage = async (ev) => {
  const msg = ev.data || {};
  try {
    if (msg.type === "attach-sw-port" && ev.ports && ev.ports[0]) {
      attachSwPort(ev.ports[0]);
      self.postMessage({ id: msg.id, ok: true });
      return;
    }
    if (msg.type === "cancel") {
      stopOf(msg.ask).abort();
      isOver(msg.ask);
      return;
    }
    if (msg.type === "module") {
      if (giveModule) giveModule(msg.module);
      return;
    }
    if (msg.type === "init") {
      const out = await starting(runExclusive(async () => {
        await ensureWasm();
        const restored = await restoreOpfsDatasets();
        const zver = mod.UTF8ToString(mod._gpsw_zlib_version());
        return { zlibVersion: zver, ...listed(), restored };
      }));
      self.postMessage(Object.assign({ id: msg.id, ok: true }, out));
      return;
    }
    if (msg.type === "open-manifest") {
      const out = await runExclusive(async () => {
        const entry = await openManifestFiles(msg.manifestFile, msg.segmentFiles);
        return {
          dataset: summarizeDataset(entry),
          consumed: entry.consumedSegNames || [],
          consumedIndices: entry.consumedSegIndices || [],
          datasets: listSummaries(),
        };
      });
      self.postMessage(Object.assign({ id: msg.id, ok: true }, out));
      return;
    }
    if (msg.type === "open-file") {
      const out = await runExclusive(async () => {
        const entry = await openFile(msg.file, Boolean(msg.keep), (done, total) => {
          self.postMessage({ type: "progress", id: msg.id, done, total, filename: msg.file.name });
        });
        return { dataset: summarizeDataset(entry), datasets: listSummaries() };
      });
      self.postMessage(Object.assign({ id: msg.id, ok: true }, out));
      return;
    }
    if (msg.type === "open-urls") {
      let some;
      starting(new Promise((ok) => { some = ok; }));
      const errors = await openUrls(msg.urls, msg.atStart, (missing) => {
        if (datasets.size > 0) some();
        self.postMessage({ type: "datasets", ...listed(), missing });
      }).finally(() => some());
      self.postMessage({ id: msg.id, ok: true, errors, ...listed() });
      return;
    }
    if (msg.type === "remove") {
      const out = await runExclusive(async () => {
        await removeDataset(msg.datasetId);
        return { datasets: listSummaries() };
      });
      self.postMessage(Object.assign({ id: msg.id, ok: true }, out));
      return;
    }
    if (msg.type === "list") {
      self.postMessage({ id: msg.id, ok: true, datasets: listSummaries() });
      return;
    }
  } catch (err) {
    self.postMessage({
      id: msg.id,
      ok: false,
      error: err && err.message ? err.message : String(err),
      consumedIndices: err && Array.isArray(err.consumedIndices) ? err.consumedIndices : [],
    });
  }
};

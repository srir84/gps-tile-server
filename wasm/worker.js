/* worker.js: dedicated Web Worker hosting gpstiles.wasm with synchronous FileReaderSync
 * (zero-copy drop) and OPFS FileSystemSyncAccessHandle (persisted across reload), serving
 * exact native-compatible HTTP responses over the Service Worker MessagePort (step 36). */
"use strict";

if (typeof importScripts === "function") {
  importScripts("./gpstiles.js");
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
const handles = new Map(); // handle -> { kind: "file"|"opfs", file?, sync?, opfsName?, size, lastModified?, mutated }
const datasets = new Map(); // id -> { id, filename, handle, dsPtr, persisted, opfsName, infoObj, vTag }
const stats = { requests: 0, pngEncodes: 0, countsEncodes: 0, chunkReads: 0, bytesRead: 0, inline304: 0 };

const enc = new TextEncoder();
const dec = new TextDecoder();

function runExclusive(fn) {
  const next = opChain.then(fn, fn);
  opChain = next.catch(() => {});
  return next;
}

// Strict native server_valid_id() match: lowercase [a-z0-9_-]{1,32}
function sanitizeDatasetId(filename) {
  let base = String(filename || "dataset").replace(/^.*[\\/]/, "");
  base = base.replace(/\.(gpt2|gpsm|gpt)$/i, "").toLowerCase();
  base = base.replace(/[^a-z0-9_-]+/g, "-").replace(/^-+|-+$/g, "");
  if (!base) base = "dataset";
  if (base.length > 26) base = base.slice(0, 26);
  let id = base;
  let n = 2;
  while (datasets.has(id)) {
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

async function ensureWasm() {
  if (mod) return mod;
  if (!modReadyPromise) {
    modReadyPromise = createGpstiles({ gpsRead }).then((m) => {
      mod = m;
      return m;
    });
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
}

function closeDatasetInternal(id) {
  const ds = datasets.get(id);
  if (!ds) return;
  datasets.delete(id);
  if (mod && ds.dsPtr) mod._gpsw_close(ds.dsPtr);
  if (Array.isArray(ds.segHandles)) {
    for (const sh of ds.segHandles) releaseHandle(sh);
  }
  releaseHandle(ds.handle);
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
  const id = sanitizeDatasetId(file.name);
  if (keep) {
    const dir = await getOpfsDir();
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
      const meta = (await readOpfsMeta(dir)).filter((m) => m.id !== id && m.opfsName !== opfsName);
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

  const handle = nextHandle++;
  handles.set(handle, { kind: "file", file, size: startSize, lastModified: startMod, mutated: false });
  return openHandleAsDataset(handle, startSize, id, file.name, false, null);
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
    if (!SAFE_OPFS_RE.test(item.opfsName) || datasets.has(item.id)) continue;
    let sync = null;
    try {
      const fh = await dir.getFileHandle(item.opfsName);
      sync = await fh.createSyncAccessHandle();
      const size = sync.getSize();
      if (!Number.isSafeInteger(size) || size < 0) throw new Error("bad OPFS size");
      const handle = nextHandle++;
      handles.set(handle, { kind: "opfs", sync, opfsName: item.opfsName, size, mutated: false });
      sync = null; // ownership transferred to handles map
      const entry = openHandleAsDataset(handle, size, item.id, item.filename || item.opfsName, true, item.opfsName);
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
      const meta = (await readOpfsMeta(dir)).filter((m) => m.id !== id && m.opfsName !== opfsName);
      await writeOpfsMeta(dir, meta);
    } catch {}
  }
}

function summarizeDataset(entry) {
  return {
    id: entry.id,
    filename: entry.filename,
    points: entry.infoObj.points,
    format: entry.infoObj.format,
    hasTime: Boolean(entry.infoObj.time),
    persisted: entry.persisted,
    bytes: entry.infoObj.storage ? entry.infoObj.storage.bytes : (handles.get(entry.handle)?.size || 0),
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

function formatServerTiming(durMs) {
  let ex = null;
  if (mod._gpsw_explain_json() === 0) {
    try { ex = JSON.parse(dec.decode(readOutBytes())); } catch {}
  }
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
    const cc = csv ? "no-store" : "no-cache";
    if (wildcard) {
      mod._gpsw_out_clear();
      return { status: 304, headers: { "Cache-Control": cc }, body: new ArrayBuffer(0) };
    }
    const headers = { "Cache-Control": cc };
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
  const t0 = performance.now();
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
      "gpstiles_cache_used_bytes 0",
      "# TYPE gpstiles_cache_capacity_bytes gauge",
      "gpstiles_cache_capacity_bytes 0",
      "# TYPE gpstiles_cache_hits_total counter",
      "gpstiles_cache_hits_total 0",
      "# TYPE gpstiles_cache_misses_total counter",
      `gpstiles_cache_misses_total ${stats.chunkReads}`,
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
      if (mod._gpsw_info_json(d.dsPtr) === 0) items.push(dec.decode(readOutBytes()));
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
      const st = formatServerTiming(performance.now() - t0);
      const cc = ds.vTag && q.get("v") === ds.vTag ? "private, max-age=31536000, immutable" : "no-cache";
      return { status: 200, headers: { "Content-Type": "application/json", "Cache-Control": cc, "Server-Timing": st }, body: bytes.buffer };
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
          headers: { ETag: etag, "Cache-Control": cc, "Server-Timing": `inline;dur=${(performance.now() - t0).toFixed(2)}` },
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

function attachSwPort(port) {
  if (swPort && swPort !== port) {
    try { swPort.close(); } catch {}
  }
  swPort = port;
  port.onmessage = async (ev) => {
    const req = ev.data || {};
    if (req.type !== "http") return;
    try {
      await ensureWasm();
      const resp = handleHttp(req);
      const transfer = resp.body && resp.body.byteLength > 0 ? [resp.body] : [];
      port.postMessage({ id: req.id, status: resp.status, headers: resp.headers, body: resp.body }, transfer);
    } catch (err) {
      const body = enc.encode(`500 ${err && err.message ? err.message : "worker error"}\n`).buffer;
      port.postMessage(
        { id: req.id, status: 500, headers: { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store" }, body },
        [body]
      );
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
    if (msg.type === "init") {
      const out = await runExclusive(async () => {
        await ensureWasm();
        const restored = await restoreOpfsDatasets();
        const zver = mod.UTF8ToString(mod._gpsw_zlib_version());
        return { zlibVersion: zver, datasets: listSummaries(), restored };
      });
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

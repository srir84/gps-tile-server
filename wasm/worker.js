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

let mod = null;
let modReadyPromise = null;
let swPort = null;
let opChain = Promise.resolve();
let nextHandle = 1;
const handles = new Map(); // handle -> { kind: "file"|"opfs"|"remote", file?, sync?, opfsName?, size, lastModified?, mutated }
const datasets = new Map(); // id -> { id, filename, handle, dsPtr, persisted, opfsName, infoObj, vTag, tables }
const promised = new Set(); // ids of datasets that are being opened: nothing else gets these names
const stats = { requests: 0, pngEncodes: 0, countsEncodes: 0, chunkReads: 0, bytesRead: 0, inline304: 0 };

const enc = new TextEncoder();
const dec = new TextDecoder();

function runExclusive(fn) {
  const next = opChain.then(fn, fn);
  opChain = next.catch(() => {});
  return next;
}

// A name as the native server takes it: [a-z0-9_-], at most `most` of them, or "" if nothing is left.
const plainName = (name, most) => name.toLowerCase().replace(/[^a-z0-9_-]+/g, "-").replace(/^-+|-+$/g, "").slice(0, most);

function sanitizeDatasetId(filename, taken = datasets) {
  const base = plainName(String(filename || "").replace(/^.*[\\/]/, "").replace(/\.(gpt2|gpsm|gpt)$/i, ""), 26) || "dataset";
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

// The same for several texts.
function withCStrings(texts, fn, ...done) {
  return texts.length ? withCString(texts[0], (p) => withCStrings(texts.slice(1), fn, ...done, p)) : fn(...done);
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
  for (const h of [ds.handle, ...(ds.segHandles || []), ...[...ds.tables.values()].flat()]) releaseHandle(h);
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
        tables: new Map(),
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
      tables: new Map(), // of zones: the name of a set -> the handles of its tables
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

/* ---- Zones (step 48): gpstiles zones writes a table for each file of the data, X.gpt2.SET.gpzt ---- */

// Opens a set of zones: a table for each file with points, in their order. sizes: null if they lie on a server. -> 0, or an HTTP status
function openTables(ds, name, tables, sizes) {
  const numbers = new Uint8Array(new Int32Array(tables).buffer);
  return withCString(name, (n) => withBytes(numbers, (t) => (sizes
    ? withBytes(new Uint8Array(new BigUint64Array(sizes.map(BigInt)).buffer), (s) => mod._gpsw_zone_open(ds.dsPtr, n, t, s))
    : mod._gpsw_zone_open(ds.dsPtr, n, t, 0))));
}

// Opens tables of zones that somebody picked. Each belongs to the open files that it was made from, whatever its name is by now: only the set's
// name comes from there. -> what went wrong, a line for each
async function openZoneFiles(files) {
  await ensureWasm();
  const errors = [], idle = new Set(files.map((f) => f.name));
  const local = (file) => {
    handles.set(nextHandle, { kind: "file", file, size: file.size, lastModified: file.lastModified, mutated: false });
    return nextHandle++;
  };
  for (const ds of datasets.values()) {
    const sets = new Map(), n = ds.remote ? 0 : mod._gpsw_zone_files(ds.dsPtr); // set -> its tables, in the order of the data's files
    for (const file of n ? files : []) {
      const table = local(file), at = mod._gpsw_zone_file(ds.dsPtr, table, BigInt(file.size));
      const name = plainName(file.name.replace(/\.gpzt$/i, "").replace(/^.*\./, ""), 32) || "zones";
      if (at < 0) {
        releaseHandle(table);
        continue;
      }
      idle.delete(file.name);
      if (!sets.has(name)) sets.set(name, new Array(n).fill(0));
      releaseHandle(sets.get(name)[at]);
      sets.get(name)[at] = table;
    }
    for (const [name, tables] of sets) {
      const have = tables.filter(Boolean);
      if (have.length < n) errors.push(`zones ${name}: only ${have.length} of the ${n} files of ${ds.id} have a table here`);
      else if (openTables(ds, name, tables, tables.map((t) => handles.get(t).size)) !== 0) errors.push(`zones ${name}: ${lastError()}`);
      else {
        for (const old of ds.tables.get(name) || []) releaseHandle(old);
        ds.tables.set(name, tables);
        continue;
      }
      for (const t of have) releaseHandle(t);
    }
  }
  for (const name of idle) errors.push(`${name}: isn't a table of zones for a file that is open (gpstiles zones makes them)`);
  return errors;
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

/* ---- Requests ---- */

function textResp(status, msg, extraHeaders) {
  const headers = Object.assign(
    { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "no-store", "X-Content-Type-Options": "nosniff" },
    extraHeaders || {}
  );
  return { status, headers, body: enc.encode(`${status} ${msg}\n`).buffer };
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

// What gpsw_ask() (wasm/gpsw.c) says instead of an HTTP status.
const ASK_HOST = 0; // the request is about all datasets, or the program
const ASK_ZONES_FIRST = 1; // the set of zones whose name lastError() is isn't open

// Asks the reader, which knows the same requests as the web server and answers them with the same code (src/route.c, src/answer.c).
// ds: the dataset that the target names, if there is one of this name. -> null if only the worker can answer this
function ask(ds, method, target, { ifNoneMatch, scheme, host }, since) {
  const texts = [method, target, ifNoneMatch || "", scheme || "http", host || "localhost"];
  const call = () => withCStrings(texts, (...p) => mod._gpsw_ask(ds ? ds.dsPtr : 0, ...p));
  let status = call();
  if (status === ASK_ZONES_FIRST) {
    const name = lastError();
    if (!ds.remote) return textResp(404, `${partsOf(ds)[0]}.${name}.gpzt isn't there: gpstiles zones makes it`);
    const { body } = ask(ds, "GET", `/api/datasets/${ds.id}/zonal`, {}, since), set = JSON.parse(dec.decode(body)).zones.find((z) => z.name === name);
    if (!set) return textResp(404, `${partsOf(ds)[0]}.${name}.gpzt isn't there, or the data's sidecar doesn't say so: gpstiles zones makes it, then tools/site.py the sidecar`);
    openRemoteZones(ds, set);
    status = call();
    if (status === ASK_ZONES_FIRST) return textResp(500, "the zones aren't here yet"); // askRemote() asks again
  }
  if (status === ASK_HOST) return null;
  if (status >= 400) return textResp(status, lastError(), status === 405 ? { Allow: "GET, HEAD" } : {});
  const headers = {};
  for (const line of mod.UTF8ToString(mod._gpsw_head()).split("\r\n")) {
    const at = line.indexOf(": ");
    if (at > 0) headers[line.slice(0, at)] = line.slice(at + 2);
  }
  const body = readOutBytes().buffer, ms = performance.now() - since;
  if (headers["Server-Timing"] === "inline") {
    stats.inline304++;
    headers["Server-Timing"] = `inline;dur=${ms.toFixed(2)}`;
  } else if (headers["Server-Timing"]) headers["Server-Timing"] = formatServerTiming(ms);
  if (headers["Content-Type"] === "image/png") stats.pngEncodes++;
  if (headers["Content-Type"] === "application/vnd.gpstiles.counts") stats.countsEncodes++;
  return { status, headers, body };
}

// The names of a dataset's files with points.
function partsOf(ds) {
  if (ds.remote) return ds.remote.parts.map((f) => f.name);
  return (ds.consumedSegNames || [ds.filename.replace(/^.*[\\/]/, "")]).slice(0, mod._gpsw_zone_files(ds.dsPtr));
}

function handleHttp(req) {
  stats.requests++;
  const since = req.since || performance.now(), method = (req.method || "GET").toUpperCase(), { pathname } = req, target = pathname + (req.search || "");
  if (method.length + target.length + "  HTTP/1.1\r\n".length > 8192)
    return textResp(414, "request line too long");
  const ds = datasets.get((/^\/(?:api\/datasets|tiles)\/([^/]*)/.exec(pathname) || [])[1]);
  probeHandleAlive(ds); // if its files aren't there any more, the reader says so
  const answer = ask(ds, method, target, req, since) || aboutAll(pathname);
  if (method === "HEAD") answer.body = new ArrayBuffer(0);
  return answer;
}

// /api/datasets, /healthz and /metrics
function aboutAll(pathname) {
  const reply = (body, kept = "no-store", type = "application/json", status = 200) => ({ status, headers: { "Content-Type": type, "Cache-Control": kept }, body: enc.encode(body).buffer });
  if (pathname === "/healthz") {
    const list = [...datasets.values()].map((d) => {
      probeHandleAlive(d);
      return { id: d.id, status: ["ok", "corrupt", "mutated"][mod._gpsw_is_bad(d.dsPtr)] };
    });
    const well = list.every(({ status }) => status === "ok");
    return reply(JSON.stringify({ status: well ? "ok" : "degraded", engine: "wasm", datasets: list }) + "\n", "no-store", "application/json", well ? 200 : 503);
  }
  if (pathname === "/metrics") {
    const [used, capacity, hits, misses] = explained()?.cache || [0, 0, 0, 0];
    const lines = [
      ["process_resident_memory_bytes", "gauge", mod.HEAPU8.byteLength],
      ["tile_304_inline_total", "counter", stats.inline304],
      ["chunk_reads_total", "counter", stats.chunkReads],
      ["png_encodes_total", "counter", stats.pngEncodes],
      ["cache_used_bytes", "gauge", used],
      ["cache_capacity_bytes", "gauge", capacity],
      ["cache_hits_total", "counter", hits],
      ["cache_misses_total", "counter", misses],
    ];
    return reply(lines.map(([name, type, value]) => `# TYPE gpstiles_${name} ${type}\ngpstiles_${name} ${value}\n`).join(""), "no-store", "text/plain; version=0.0.4; charset=utf-8");
  }
  const items = [];
  for (const d of datasets.values()) {
    if (!probeHandleAlive(d)) return textResp(500, "mutated or corrupt dataset");
    if (mod._gpsw_info_json(d.dsPtr) !== 0) return textResp(500, lastError());
    const text = dec.decode(readOutBytes());
    items.push(d.remote ? `${text.slice(0, -1)},"remote":true}` : text);
  }
  return reply(`{"datasets":[${items.join(",")}]}\n`, "private, no-cache");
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
  const to = Math.min(off + len, file.size || Infinity); // a table's size isn't known before its start is here
  if (to <= off) return 0; // behind its end there is nothing, as on a disk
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
      let result, failed = null;
      run = now;
      mod._gpsw_remote_begin();
      try {
        result = question();
      } catch (e) {
        failed = e;
      } finally {
        run = null;
      }
      const missing = mod._gpsw_remote_missing(), damaged = mod._gpsw_remote_damaged();
      if (!missing && !damaged && !failed) return result;
      Object.assign(stats, counted); // as if this run hadn't been
      if (now.over)
        throw new RemoteError(422, large || `the answer lies in more than ${REMOTE_BUDGET >> 20} MB of the file on the server: ask about a smaller place or a shorter time`);
      if (round === REMOTE_ROUNDS) throw new RemoteError(500, "the question needs too many steps");
      Object.assign(me, { uses: now.uses, wants: now.wants });
      try {
        const reason = !missing && !damaged && failed;
        if (reason && now.wrong.size === 0) throw reason;
        for (const [piece, [file, from, to]] of now.wrong) {
          wrong.set(piece, (wrong.get(piece) || 0) + 1);
          if (wrong.get(piece) > REMOTE_REPAIRS) throw reason || new RemoteError(500, "changed or damaged on the server", "changed", file);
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
  const since = performance.now(), { url } = datasets.get(id).remote, zonal = req.pathname.endsWith("/zonal");
  let asked = datasets.get(id), bare = null; // bare: open without its sidecar, which can't be had
  const lacks = (ds) => zonal && !ds.remote.side && ds !== bare; // only the sidecar knows the names of the zones
  const repair = async (e) => {
    const ds = datasets.get(id);
    if (ds && ds.remote && lacks(ds)) {
      await findSidecar(id, ds);
      bare = ds;
    } else if (ds && ds === asked) await reopenRemote(id, ds, e); // else it was, for another question
    asked = datasets.get(id);
  };
  const question = () => {
    const ds = datasets.get(id); // meanwhile somebody may have opened another file of this name
    if (!ds || !ds.remote || ds.remote.url !== url) throw new RemoteError(404, "this dataset was closed");
    if (lacks(ds)) throw new RemoteError(500, "open without its sidecar", "none");
    return handleHttp({ ...req, since });
  };
  try {
    return await askRemote(question, { signal, repair });
  } catch (e) {
    if (!(e instanceof RemoteError)) throw e;
    const table = e.file && e.file.name.endsWith(".gpzt"); // about these it says what the server says
    if (table && e.kind === "none") return textResp(404, `${e.file.name} isn't there: gpstiles zones makes it`);
    return textResp(e.status, table && e.status === 404 ? `${e.file.name} ${e.reason}` : e.message);
  }
}

// Opens the tables of a set of zones, which lie beside the data's files, unless they are open. They are read like these: piece by piece, and in a
// run in which something is missing whoever asks goes on. Until a table is open, anything may have come in its place, such as a page to log in: then
// all of that is fetched again.
function openRemoteZones(ds, { name, zv }) {
  const { tables, remote } = ds;
  if (remote.open.has(name)) return;
  if (!tables.has(name)) {
    tables.set(name, remote.parts.map((part) => {
      const url = new URL(part.url);
      url.pathname += `.${name}.gpzt`;
      const file = net.open(url.href, remote.files);
      file.sure = false;
      file.tag = `${encodeURIComponent(file.url)}/${zv}-${ds.vTag}`;
      handles.set(nextHandle, { kind: "remote", file, size: 0, mutated: false });
      return nextHandle++;
    }));
  }
  const own = tables.get(name), rc = openTables(ds, name, own, null);
  if (mod._gpsw_remote_missing() || mod._gpsw_remote_damaged()) return;
  if (rc !== 0) {
    const handle = own[Number(mod._gpsw_out_u64(0))];
    gpsWrong(handle, 0n, 1n);
    throw new RemoteError(rc, lastError(), "changed", handles.get(handle).file);
  }
  for (const { file } of own.map((handle) => handles.get(handle))) {
    const size = new Uint8Array(8);
    file.copy(48, 56, size); // it says so itself
    file.size = Number(new DataView(size.buffer).getBigUint64(0, true));
    file.sure = true;
  }
  remote.open.add(name);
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

// The part of a sidecar that the reader needs at once, or null if there is none. must: an error if it can't be had.
async function sidecarRoot(side, must) {
  let start;
  try {
    start = await net.first(side, REMOTE_START, REMOTE_HEAD);
  } catch (e) {
    if (e instanceof RemoteError && !must) return null;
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

// Opens the data at `url`. sidecar: "" without, "all" with the one beside it, if it can be read, "must" only with it, "start" with what it says at its
// start: the histograms and the zones. Its pages are the index of the data, which the data have, too.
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
    const [head, root] = await Promise.all([net.first(data, several ? REMOTE_MANIFEST : REMOTE_HEAD, REMOTE_HEAD), side && sidecarRoot(side, sidecar === "must")]);
    await ensureWasm();
    if (!several && dec.decode(head.subarray(0, 8)) !== "GPSTILE2") throw new RemoteError(500, "isn't a .gpt2 file", "changed", data);
    if (head.length < REMOTE_HEAD) throw new RemoteError(500, "is too short to be a .gpt2 or .gpsm file", "changed", data);
    if (!several && !data.size) data.size = Number(new DataView(head.buffer).getBigUint64(328, true)); // the server hasn't told it
    const numbers = new Int32Array((several ? filesOf(data, head) : [data]).map(numberOf)), sideNumber = root && sidecar !== "start" ? numberOf(side) : -1;
    // With a sidecar this needs nothing more, but for points with values the list of their columns. Without its pages the reader goes through all of the files' indexes.
    const question = () => withCString(id, (idPtr) => withBytes(root || new Uint8Array(0), (p) => withBytes(head, (q) => withBytes(new Uint8Array(numbers.buffer), (n) =>
      mod._gpsw_open_remote(p, root ? root.length : 0, sideNumber, q, head.length, n, numbers.length, BigInt(data.size), idPtr)))));
    dsPtr = await askRemote(() => {
      const p = question();
      // Unless something isn't here yet, or came damaged: then the reader is asked again.
      if (!p && !mod._gpsw_remote_missing() && run.wrong.size === 0) throw new RemoteError(500, lastError(), "changed", data);
      return p;
    }, { large: `${data.name}: ${root ? "the names of its values have" : "its index has"} more than ${REMOTE_BUDGET >> 20} MB${root ? "" : ". That takes a sidecar beside it (tools/site.py makes one)"}` });
    if (mod._gpsw_info_json(dsPtr) !== 0) throw new Error(lastError());
    const infoObj = JSON.parse(dec.decode(readOutBytes())), parts = own.slice(0, mod._gpsw_zone_files(dsPtr)).map((h) => handles.get(h).file);
    if (!several) data.tag = `${encodeURIComponent(url)}/${infoObj.v}`;
    if (root) side.tag = `${encodeURIComponent(side.url)}/${new DataView(root.buffer).getUint32(508, true).toString(16)}`; // its header's CRC-32
    if (several) net.close(data);
    if (side && !root) net.close(side);
    return {
      id, filename: data.name, handle: own[0], segHandles: own.slice(1), dsPtr, persisted: false, opfsName: null, infoObj, vTag: infoObj.v || "", tables: new Map(),
      // index: where it is from. parts: the files with points. open: the names of the sets of zones whose tables are open. running: see once()
      remote: {
        url, side: root ? side : null, index: root ? `${sidecar === "start" ? "the data, " : ""}${side.tag}` : "", bytes: files.reduce((n, f) => n + f.size, 0),
        files, parts, open: new Set(), running: new Map(),
      },
    };
  } catch (e) {
    if (dsPtr) mod._gpsw_close(dsPtr);
    for (const h of own) releaseHandle(h);
    for (const f of files) net.close(f);
    throw e;
  }
}

// What comes may not fit together, because it is just being replaced, or be damaged on its way: tries again. The fifth time it is done without the
// sidecar: that only says where to look, and all it says is in the data as well, but for the names of the zones.
async function openRemoteEntry(url, id, sidecar = "all") {
  for (let n = 1; ; n++) {
    try {
      return await openRemoteOnce(url, id, n < 5 ? sidecar : "");
    } catch (e) {
      const again = e instanceof RemoteError && (e.kind === "changed" || (e.kind === "none" && e.file.url !== url));
      if (!again || n === 7) throw e;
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

// Does `work` for all questions that need `what` of a dataset at the same time, and again a second later at the earliest. -> what it returns, or its error
function once(ds, what, work) {
  const { running } = ds.remote;
  if (!running.has(what)) running.set(what, work().catch((e) => e).finally(() => setTimeout(() => running.delete(what), 1000)));
  return running.get(what);
}

// Puts an entry in the place of `ds`, or closes it if that isn't wanted, or something else is there by now.
function replace(id, ds, entry, wanted = true) {
  const take = wanted && datasets.get(id) === ds;
  if (take) datasets.set(id, entry);
  closeEntry(take ? ds : entry);
}

// The data or the sidecar were replaced, it seems, or something is damaged: opens dataset `ds` again, once for all questions that find that
// out. If it is the sidecar, or nobody knows what is wrong, and that is still the same one, then without its pages. Each question fails for its
// own `reason`, if that stays.
async function reopenRemote(id, ds, reason) {
  const { url, side, index } = ds.remote, elsewhere = side && reason.file && reason.file !== side; // what is wrong is in another file
  const where = !elsewhere ? "the sidecar" : reason.file.name.endsWith(".gpzt") ? "the zones" : "the data";
  const done = await once(ds, where, async () => {
    let entry = await openRemoteEntry(url, id);
    if (side && !elsewhere && entry.remote.index === side.tag) {
      closeEntry(entry);
      entry = await openRemoteEntry(url, id, "start");
    }
    const data = entry.vTag === ds.vTag, lost = data && elsewhere && !entry.remote.side; // lost: just now the sidecar can't be read either
    replace(id, ds, entry, !lost && !(data && entry.remote.index === index));
    return lost || datasets.get(id) !== ds; // lost: the question goes on with what it has
  });
  if (done instanceof Error) throw new RemoteError(500, `${reason.message}, and it can't be opened again: ${done.message}`);
  if (!done) throw reason; // what is wrong stays wrong: the other questions can go on
}

// `ds` was opened without its sidecar, because that wasn't there yet, belonged to other data or couldn't be read: looks for it again. An error only if
// the server doesn't say whether it is there.
async function findSidecar(id, ds) {
  const failed = await once(ds, "to find the sidecar", async () => {
    for (let n = 1; ; n++) {
      try {
        replace(id, ds, await openRemoteOnce(ds.remote.url, id, "must"));
        return null;
      } catch (e) {
        if (!(e instanceof RemoteError)) return e;
        if (e.kind !== "changed" || n === 4) return ["again", "silent"].includes(e.kind) ? e : null;
      }
    }
  });
  if (failed) throw failed;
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
    if (msg.type === "open-zones") {
      const errors = await runExclusive(() => openZoneFiles(msg.files));
      self.postMessage({ id: msg.id, ok: true, errors, datasets: listSummaries() });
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

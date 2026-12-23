/* gpstiles-counts.js: zero-dependency browser GPSCNT1 .counts decoder (docs/FORMAT.md §5),
 * bounded LRU + in-flight-deduped tile cache (0 refetches on palette switch/hover), client-side
 * color ramps, and 2-dataset category share composer for MapLibre GL JS & deck.gl examples (step 34). */
(function (global) {
  "use strict";

  const MAGIC = [0x47, 0x50, 0x53, 0x43, 0x4e, 0x54, 0x31, 0x00]; // "GPSCNT1\0"
  const HEADER_SIZE = 80;
  const MAX_RAW = 655360;
  const MAX_BODY = 1048576;
  const PIXELS = 65536;

  // Standard IEEE 802.3 CRC-32 table (matches zlib crc32()).
  const CRC_TABLE = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    CRC_TABLE[i] = c >>> 0;
  }
  function crc32(bytes, start, end) {
    let c = 0xffffffff;
    for (let i = start; i < end; i++) c = CRC_TABLE[(c ^ bytes[i]) & 0xff] ^ (c >>> 8);
    return (c ^ 0xffffffff) >>> 0;
  }

  // Precomputed 16-bit Morton -> row-major (py * 256 + px) lookup table.
  const MORTON_TO_RM = new Int32Array(PIXELS);
  for (let c = 0; c < PIXELS; c++) {
    let px = c & 0x5555;
    px = (px | (px >> 1)) & 0x3333;
    px = (px | (px >> 2)) & 0x0f0f;
    px = (px | (px >> 4)) & 0x00ff;
    let py = (c >> 1) & 0x5555;
    py = (py | (py >> 1)) & 0x3333;
    py = (py | (py >> 2)) & 0x0f0f;
    py = (py | (py >> 4)) & 0x00ff;
    MORTON_TO_RM[c] = py * 256 + px;
  }

  function validateHttpUrl(rawUrl, label, baseUrl) {
    let parsed;
    try {
      parsed = new URL(rawUrl, baseUrl || location.href);
    } catch (_) {
      throw new Error(`Invalid ${label || "URL"}: ${rawUrl}`);
    }
    if (parsed.protocol !== "http:" && parsed.protocol !== "https:") {
      throw new Error(`Disallowed ${label || "URL"} scheme: ${parsed.protocol}`);
    }
    return parsed.href;
  }

  function validateTileTemplate(rawUrl, label, baseUrl) {
    return validateHttpUrl(rawUrl, label, baseUrl).replace(/%7B(z|x|y)%7D/gi, "{$1}");
  }

  async function inflateZlibExact(bodyBytes, expectedLen) {
    if (typeof DecompressionStream === "undefined") {
      throw new Error("DecompressionStream('deflate') is required in this browser");
    }
    const ds = new DecompressionStream("deflate");
    const writer = ds.writable.getWriter();
    let writeErr = null;
    const writePromise = writer.write(bodyBytes).then(() => writer.close()).catch((err) => { writeErr = err; });
    const reader = ds.readable.getReader();
    const out = new Uint8Array(expectedLen);
    let offset = 0;
    let readFailed = false;
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        if (offset + value.byteLength > expectedLen) {
          const err = new Error("GPSCNT1 inflated length exceeds raw_len");
          readFailed = true;
          try { await reader.cancel(err); } catch (_) {}
          try { await writer.abort(err); } catch (_) {}
          throw err;
        }
        out.set(value, offset);
        offset += value.byteLength;
      }
    } catch (err) {
      readFailed = true;
      throw err;
    } finally {
      await writePromise;
    }
    if (!readFailed && writeErr) throw writeErr;
    if (offset !== expectedLen) {
      throw new Error(`GPSCNT1 inflated length ${offset} != raw_len ${expectedLen}`);
    }
    return out;
  }

  async function decodeCounts(input) {
    const u8 = ArrayBuffer.isView(input)
      ? new Uint8Array(input.buffer, input.byteOffset, input.byteLength)
      : new Uint8Array(input);
    if (u8.byteLength < HEADER_SIZE) throw new Error("GPSCNT1 truncated header");
    for (let i = 0; i < 8; i++) {
      if (u8[i] !== MAGIC[i]) throw new Error("GPSCNT1 bad magic");
    }
    const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
    const storedHcrc = dv.getUint32(76, true);
    if (crc32(u8, 0, 76) !== storedHcrc) throw new Error("GPSCNT1 header CRC-32 mismatch");

    const hdrSize = dv.getUint16(8, true);
    const cellOrder = u8[10];
    const codec = u8[11];
    const z = u8[12];
    const flags = u8[13];
    if (hdrSize !== HEADER_SIZE || cellOrder !== 1 || (codec !== 0 && codec !== 1) || z > 24 || (flags & ~1) !== 0) {
      throw new Error("GPSCNT1 invalid header metadata");
    }
    if (u8[14] !== 0 || u8[15] !== 0) throw new Error("GPSCNT1 non-zero reserved[14..15]");
    for (let i = 68; i < 76; i++) {
      if (u8[i] !== 0) throw new Error("GPSCNT1 non-zero reserved[68..75]");
    }

    const x = dv.getUint32(16, true);
    const y = dv.getUint32(20, true);
    if ((x >>> z) !== 0 || (y >>> z) !== 0) throw new Error("GPSCNT1 tile coords out of range");
    const t0 = dv.getBigInt64(24, true);
    const t1 = dv.getBigInt64(32, true);
    const hasTime = (flags & 1) !== 0;
    if (!hasTime && (t0 !== 0n || t1 !== 0n)) throw new Error("GPSCNT1 untimed non-zero t0/t1");
    if (hasTime && t0 > t1) throw new Error("GPSCNT1 invalid time range");

    const points = dv.getBigUint64(40, true);
    const maxCell = dv.getBigUint64(48, true);
    const rawLen = dv.getUint32(56, true);
    const rawCrc = dv.getUint32(60, true);
    const bodyLen = dv.getUint32(64, true);
    if (u8.byteLength !== HEADER_SIZE + bodyLen) throw new Error("GPSCNT1 length mismatch");
    if (rawLen < 3 || rawLen > MAX_RAW) throw new Error("GPSCNT1 raw_len out of bounds");
    const wantCodec = rawLen > 64 ? 1 : 0;
    if (codec !== wantCodec) throw new Error("GPSCNT1 non-deterministic codec");

    let raw;
    if (codec === 0) {
      if (bodyLen !== rawLen) throw new Error("GPSCNT1 raw body_len mismatch");
      raw = u8.subarray(HEADER_SIZE, HEADER_SIZE + bodyLen);
    } else {
      if (bodyLen === 0 || bodyLen > MAX_BODY) throw new Error("GPSCNT1 zlib body_len out of bounds");
      raw = await inflateZlibExact(u8.subarray(HEADER_SIZE, HEADER_SIZE + bodyLen), rawLen);
    }
    if (crc32(raw, 0, raw.byteLength) !== rawCrc) throw new Error("GPSCNT1 raw_crc32 mismatch");

    const grid = new BigUint64Array(PIXELS);
    let pos = 0;
    let cell = 0;
    let sum = 0n;
    let mx = 0n;
    let prevZrun = false;
    while (pos < raw.byteLength) {
      let b = raw[pos++];
      let tok;
      if (b < 0x80) {
        tok = BigInt(b);
      } else {
        tok = BigInt(b & 0x7f);
        let shift = 7n;
        let nb = 1;
        for (;;) {
          if (pos >= raw.byteLength || nb >= 10) throw new Error("GPSCNT1 bad LEB128");
          b = raw[pos++];
          nb++;
          if (nb === 10 && b > 1) throw new Error("GPSCNT1 LEB128 overflow");
          if (b === 0) throw new Error("GPSCNT1 non-canonical LEB128");
          tok |= BigInt(b & 0x7f) << shift;
          if (b < 0x80) break;
          shift += 7n;
        }
      }
      if (tok === 0n) throw new Error("GPSCNT1 forbidden zero token");
      if ((tok & 1n) !== 0n) {
        const zrun = Number(tok >> 1n);
        if (zrun <= 0 || prevZrun || zrun > PIXELS - cell) throw new Error("GPSCNT1 bad zero-run");
        cell += zrun;
        prevZrun = true;
      } else {
        const cnt = tok >> 1n;
        if (cnt === 0n || cell >= PIXELS) throw new Error("GPSCNT1 bad count token");
        grid[MORTON_TO_RM[cell]] = cnt;
        sum += cnt;
        if (cnt > mx) mx = cnt;
        cell++;
        prevZrun = false;
      }
    }
    if (cell !== PIXELS || sum !== points || mx !== maxCell) {
      throw new Error("GPSCNT1 cell/sum/max mismatch");
    }
    return { z, x, y, hasTime, t0, t1, points, maxCell, codec, rawLen, grid };
  }

  const RAMPS = {
    heat: (t) => [Math.round(255 * Math.min(1, t * 1.4)), Math.round(255 * Math.pow(t, 1.5)), Math.round(80 * t * t)],
    ice: (t) => [Math.round(30 + 170 * t * t), Math.round(140 + 115 * t), 255],
    viridis: (t) => [
      Math.round(68 + 185 * Math.pow(t, 1.6)),
      Math.round(1 + 228 * Math.pow(t, 0.75)),
      Math.round(84 + 90 * Math.sin(t * Math.PI)),
    ],
  };

  function colorizeCounts(grid, rampName, maxScale) {
    const ramp = RAMPS[rampName] || RAMPS.heat;
    const rgba = new Uint8ClampedArray(PIXELS * 4);
    const inv = 1 / Math.log1p(Math.max(1, Number(maxScale || 1)));
    for (let i = 0; i < PIXELS; i++) {
      const c = Number(grid[i]);
      if (c > 0) {
        const t = Math.min(1, Math.log1p(c) * inv);
        const [r, g, b] = ramp(t);
        const o = i * 4;
        rgba[o] = r;
        rgba[o + 1] = g;
        rgba[o + 2] = b;
        rgba[o + 3] = Math.round(110 + 145 * t);
      }
    }
    return new ImageData(rgba, 256, 256);
  }

  function composeShare(gridA, gridB, maxScale) {
    const rgba = new Uint8ClampedArray(PIXELS * 4);
    const inv = 1 / Math.log1p(Math.max(1, Number(maxScale || 1)));
    for (let i = 0; i < PIXELS; i++) {
      const a = Number(gridA[i]);
      const b = Number(gridB[i]);
      const n = a + b;
      if (n > 0) {
        const shareA = a / n; // 1.0 = red/coral (dataset A), 0.0 = cyan/blue (dataset B)
        const intensity = Math.min(1, Math.log1p(n) * inv);
        const o = i * 4;
        rgba[o] = Math.round(40 + 215 * shareA);
        rgba[o + 1] = Math.round(70 + 110 * (1 - Math.abs(shareA - 0.5) * 2));
        rgba[o + 2] = Math.round(40 + 215 * (1 - shareA));
        rgba[o + 3] = Math.round(115 + 140 * intensity);
      }
    }
    return new ImageData(rgba, 256, 256);
  }

  function countNonEmptyPixels(img) {
    if (!img || !img.data) return 0;
    let n = 0;
    for (let i = 3; i < img.data.length; i += 4) if (img.data[i] > 0) n++;
    return n;
  }

  // Keeps the decoded tiles used last, up to maxBytes: a decoded tile takes 512 KiB, so 64 MiB hold 128 tiles.
  class CountsTileCache {
    constructor(maxBytes = 64 * 1024 * 1024) {
      this.maxBytes = maxBytes;
      this.bytes = 0;
      this.map = new Map();
      this.pending = new Map();
      this.networkFetches = 0;
      this.cacheHits = 0;
    }
    key(url) { return url; }
    _drop(k) {
      const old = this.map.get(k);
      if (!old) return;
      this.bytes -= old.grid.byteLength;
      this.map.delete(k);
    }
    _touch(k, val) {
      this._drop(k);
      this.map.set(k, val);
      this.bytes += val.grid.byteLength;
      while (this.bytes > this.maxBytes) this._drop(this.map.keys().next().value);
    }
    async fetch(url, signal) {
      if (signal && signal.aborted) {
        throw new DOMException("Aborted", "AbortError");
      }
      const k = this.key(url);
      if (this.map.has(k)) {
        const hit = this.map.get(k);
        this._touch(k, hit);
        this.cacheHits++;
        return hit;
      }
      if (this.pending.has(k)) {
        this.cacheHits++;
        return this.pending.get(k);
      }
      this.networkFetches++;
      // Do not bind the first caller's AbortSignal to the shared in-flight Promise, or
      // cancelling one tile request would reject concurrent waiters for the same URL.
      const p = (async () => {
        const res = await fetch(url);
        if (!res.ok) throw new Error(`HTTP ${res.status} for ${url}`);
        const tile = await decodeCounts(await res.arrayBuffer());
        this._touch(k, tile);
        return tile;
      })();
      this.pending.set(k, p);
      try {
        return await p;
      } finally {
        this.pending.delete(k);
      }
    }
    peek(url) { return this.map.get(url) || null; }
    size() { return this.map.size; }
  }

  global.GpstilesCounts = {
    validateHttpUrl,
    validateTileTemplate,
    decodeCounts,
    colorizeCounts,
    composeShare,
    countNonEmptyPixels,
    CountsTileCache,
    RAMPS,
  };
})(window);

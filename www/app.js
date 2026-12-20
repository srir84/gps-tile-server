// app.js: the map page (www/index.html): datasets, double-buffered heat tiles, sparkline brush + play/pause,
// box-scoped histograms, Server-Timing diagnostics, live Engine Inspector (/metrics + /healthz), and Morton inspector.
"use strict";
if (performance && typeof performance.setResourceTimingBufferSize === "function") {
  try { performance.setResourceTimingBufferSize(2000); } catch {}
}

const state = {
  datasets: [], current: null, time: null, contrast: false, hist: null, boxHist: null,
  committedQ: "", committedWin: null, committedContrast: false,
};
const MAX_LAT = 85.05112877980659; // Web Mercator's edge (DESIGN §9.4)
const $ = (id) => document.getElementById(id);
const format = (n) => n.toLocaleString("en-US");

function fmtBytes(b) {
  if (!Number.isFinite(b) || b < 0) return "–";
  if (b >= 1024 ** 3) return `${(b / 1024 ** 3).toFixed(2)} GiB`;
  if (b >= 1024 ** 2) return `${(b / 1024 ** 2).toFixed(1)} MiB`;
  if (b >= 1024) return `${(b / 1024).toFixed(1)} KiB`;
  return `${b} B`;
}
function fmtMs(ms) {
  if (!Number.isFinite(ms)) return "";
  if (ms < 1) return `${ms.toFixed(2)} ms`;
  if (ms < 10) return `${ms.toFixed(1)} ms`;
  return `${Math.round(ms)} ms`;
}

// Parse W3C Server-Timing header emitted by src/server.c (`q;dur=0.41, reads;desc="0", hits;desc="4", ranks;desc="12"`).
function parseServerTiming(hdr) {
  if (!hdr) return null;
  let durMs = null, reads = null, hits = null, ranks = null, isInline = false;
  for (const part of hdr.split(",")) {
    const segs = part.trim().split(";").map((s) => s.trim());
    const name = segs[0];
    if (!name) continue;
    let dur = null, desc = null;
    for (let i = 1; i < segs.length; i++) {
      if (segs[i].startsWith("dur=")) dur = Number(segs[i].slice(4));
      else if (segs[i].startsWith("desc=")) desc = segs[i].slice(5).replace(/^"|"$/g, "");
    }
    if ((name === "q" || name === "inline") && Number.isFinite(dur)) { durMs = dur; isInline = name === "inline"; }
    else if (name === "reads" && desc !== null) reads = Number(desc);
    else if (name === "hits" && desc !== null) hits = Number(desc);
    else if (name === "ranks" && desc !== null) ranks = Number(desc);
  }
  if (durMs === null) return null;
  return { durMs, reads, hits, ranks, isInline };
}
function mergeServerTimings(list) {
  let durMs = 0, reads = 0, hits = 0, ranks = 0, hasSt = false;
  for (const st of list) {
    if (!st) continue;
    hasSt = true;
    durMs += st.durMs;
    if (Number.isFinite(st.reads)) reads += st.reads;
    if (Number.isFinite(st.hits)) hits += st.hits;
    if (Number.isFinite(st.ranks)) ranks += st.ranks;
  }
  return hasSt ? { durMs, reads, hits, ranks, isInline: false } : null;
}
function recordServerTiming(st) {
  if (!st) return;
  const el = $("eng-query");
  if (!el) return;
  const parts = [fmtMs(st.durMs)];
  if (st.isInline) parts.push("inline 304");
  else {
    if (Number.isFinite(st.reads)) parts.push(`${st.reads} rd`);
    if (Number.isFinite(st.hits)) parts.push(`${st.hits} hit`);
    if (Number.isFinite(st.ranks) && st.ranks > 0) parts.push(`${format(st.ranks)} WM rk`);
  }
  el.textContent = parts.join(" · ");
}

const map = L.map("map", { zoomControl: false, minZoom: 0, maxZoom: 24 });
L.control.zoom({ position: "bottomleft" }).addTo(map);
L.control.scale({ imperial: false, position: "bottomleft" }).addTo(map);
const base = L.tileLayer("https://tile.openstreetmap.org/{z}/{x}/{y}.png", {
  maxNativeZoom: 19, maxZoom: 24, className: "base-dark", zIndex: 1,
  attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors',
}).addTo(map);

// Tile URL builder: deterministic query order (?t0=&t1=&max=&v=). v1 .gpt omits `v` so bare URLs stay unchanged.
function effectiveMaxForZoom(z, win = timeFilter(), contrastOn = state.contrast, ds = state.current) {
  if (!ds) return null;
  const rawMax = ds.max_pixel[Math.min(z, 24)] || 1;
  if (!contrastOn || !win || !win.maxBucket || !Number.isSafeInteger(rawMax)) return null;
  const span = win.maxBucket + 1;
  const width = win.toIdx - win.fromIdx + 1;
  if (width >= span) return null;
  const scaled = Math.max(1, Math.round((rawMax * width) / span));
  return scaled !== rawMax ? scaled : null;
}
function tileQueryString(z, win = timeFilter(), contrastOn = state.contrast, ds = state.current, maxOv = undefined) {
  const parts = [];
  if (win) parts.push(`t0=${win.t0}`, `t1=${win.t1}`);
  const effMax = maxOv !== undefined ? maxOv : effectiveMaxForZoom(z, win, contrastOn, ds);
  if (effMax !== null) parts.push(`max=${effMax}`);
  if (ds && ds.v) parts.push(`v=${ds.v}`);
  return parts.length ? `?${parts.join("&")}` : "";
}
function tilePathFor(ds, z, x, y, qstr) {
  return `/tiles/${ds.id}/${z}/${x}/${y}.png${qstr}`;
}
function updateLegend(z, maxOv = undefined, ds = state.current) {
  if (!ds) return;
  const rawMax = ds.max_pixel[Math.min(z, 24)] || 1;
  const effMax = maxOv !== undefined ? maxOv : effectiveMaxForZoom(z, timeFilter(), state.contrast, ds);
  const max = effMax || rawMax;
  $("legend-max").textContent = format(max);
  $("legend-mid").textContent = max >= 100 ? format(Math.round(Math.sqrt(max))) : "";
}

// Stale-v detector: if a .gpt2 request carrying its advertised `v` gets `no-cache`, refresh /api/datasets with cooldown.
let metaRefreshInflight = false, lastMetaRefreshAt = 0, lastMetaRefreshV = "";
function maybeRefreshVersion(ds, resp) {
  if (!ds || !ds.v || metaRefreshInflight) return;
  const cc = resp.headers.get("Cache-Control") || "";
  if (cc.includes("immutable")) return;
  const now = performance.now();
  if (lastMetaRefreshV === ds.v && now - lastMetaRefreshAt < 5000) return;
  metaRefreshInflight = true;
  lastMetaRefreshAt = now;
  lastMetaRefreshV = ds.v;
  fetch("/api/datasets").then((r) => (r.ok ? r.json() : null)).then((doc) => {
    if (!doc || !Array.isArray(doc.datasets)) return;
    state.datasets = doc.datasets;
    const fresh = state.current && doc.datasets.find((d) => d.id === state.current.id);
    if (fresh && fresh.v !== state.current.v) {
      const curWin = timeFilter();
      const curHash = curWin || state.contrast
        ? { hasWindow: !!curWin, t0: curWin ? curWin.t0 : 0, t1: curWin ? curWin.t1 : 0, contrast: state.contrast }
        : null;
      invalidateScrub();
      state.current = fresh;
      $("points").textContent = format(fresh.points);
      updateStorageMeta(fresh);
      initTime(fresh, curHash);
      updateView();
      if (box && boxBounds) countBox(boxBounds);
      scheduleScrubFrame();
    }
  }).catch(() => {}).finally(() => { metaRefreshInflight = false; });
}

// Decode a PNG Blob into a detached <img>, revoking the temporary object URL as soon as decode settles.
function decodeBlobToImage(blob) {
  return new Promise((resolve, reject) => {
    const img = new Image();
    img.alt = "";
    const url = URL.createObjectURL(blob);
    const finish = (ok, err) => { URL.revokeObjectURL(url); if (ok) resolve(img); else reject(err); };
    img.onload = () => {
      if (typeof img.decode === "function") img.decode().then(() => finish(true), (e) => finish(false, e || new Error("image decode failed")));
      else finish(true);
    };
    img.onerror = () => finish(false, new Error("image decode failed"));
    img.src = url;
  });
}

// Detect whether a completed fetch was served from the browser HTTP cache (transferSize === 0, encodedBodySize > 0).
let resTimingCount = 0;
function prepResourceTiming(absUrl) {
  if (++resTimingCount > 1500 && typeof performance.clearResourceTimings === "function") {
    resTimingCount = 0;
    performance.clearResourceTimings();
  }
  return typeof performance.getEntriesByName === "function" ? performance.getEntriesByName(absUrl).length : 0;
}
function wasServedFromBrowserCache(absUrl, t0, prevN) {
  if (typeof performance.getEntriesByName !== "function") return false;
  const entries = performance.getEntriesByName(absUrl);
  if (entries.length === 0) return false;
  const last = entries[entries.length - 1];
  if (entries.length <= prevN && last.startTime < t0 - 5) return false;
  return last.transferSize === 0 && last.encodedBodySize > 0;
}

// Heat tiles are fetched so the page reads X-Points and can swap decoded images in-place without blanking.
const Heat = L.GridLayer.extend({
  createTile(coords, done) {
    const tile = document.createElement("div"), image = document.createElement("img");
    tile.className = "heat-tile";
    image.alt = "";
    tile.append(image);
    const ds = state.current, key = `${coords.z}/${coords.x}/${coords.y}`;
    const qstr = tileQueryString(coords.z);
    const path = tilePathFor(ds, coords.z, coords.x, coords.y, qstr);
    tile.dataset.tile = key;
    tile.dataset.q = "";
    tile.dataset.pendingQ = qstr;
    if ($("show-borders").checked) tile.classList.add("tile-border");
    tile.abort = new AbortController();
    const absUrl = new URL(path, location.origin).href;
    const prevResN = prepResourceTiming(absUrl);
    const t0 = performance.now();
    fetch(path, { signal: tile.abort.signal }).then(async (response) => {
      const points = Number(response.headers.get("X-Points") || 0);
      const st = parseServerTiming(response.headers.get("Server-Timing"));
      const elapsed = performance.now() - t0;
      logRequest(response.status, path, `${format(points)} pts`);
      $("error").style.display = "none";
      if (!response.ok) throw new Error(`${response.status}`);
      if ($("health-dot").classList.contains("bad")) refreshEngine();
      maybeRefreshVersion(ds, response);
      const blob = await response.blob();
      const fromCache = wasServedFromBrowserCache(absUrl, t0, prevResN);
      if (fromCache) {
        updateLatency(elapsed, "Last tile", "cache");
      } else if (st) {
        recordServerTiming(st);
        updateLatency(st.durMs, "Last tile", "srv");
      } else {
        updateLatency(elapsed, "Last tile", "");
      }
      const url = URL.createObjectURL(blob);
      image.onload = () => {
        URL.revokeObjectURL(url);
        if (tile.dataset.pendingQ === qstr) delete tile.dataset.pendingQ;
        if (tile.firstChild === image && !tile.dataset.q) {
          tile.dataset.q = qstr;
          tile.dataset.points = String(points);
          refreshMortonIfVisible(key);
        }
        done(null, tile);
        if (playing || scrub.pending) scheduleScrubFrame();
      };
      image.onerror = () => {
        URL.revokeObjectURL(url);
        if (tile.dataset.pendingQ === qstr) delete tile.dataset.pendingQ;
        done(new Error(`not an image: ${path}`), tile);
        if (playing || scrub.pending) scheduleScrubFrame();
      };
      image.src = url;
    }).catch((error) => {
      if (tile.dataset.pendingQ === qstr) delete tile.dataset.pendingQ;
      if (error.name !== "AbortError" && error instanceof TypeError) {
        logRequest("ERR", path, "failed");
        showError("Tile requests fail: is the server running?");
        $("health-dot").classList.remove("ok");
        $("health-dot").classList.add("bad");
        $("rss-pill").textContent = "offline";
      }
      done(error, tile);
      if (error.name !== "AbortError" && (playing || scrub.pending)) scheduleScrubFrame();
    });
    return tile;
  },
});
let heat = null;

function updateLatency(ms, label = "Last tile", src = "") {
  const el = $("latency"), lbl = $("latency-label"), srcEl = $("latency-src");
  if (!el || !Number.isFinite(ms)) return;
  if (lbl) lbl.textContent = label;
  el.textContent = ms < 10 ? `${ms.toFixed(1)} ms` : `${Math.round(ms)} ms`;
  if (srcEl) srcEl.textContent = src;
}

// One row of "Tile requests": pure DOM + textContent (strict CSP safe, zero innerHTML, exact text preserved for tests).
function logRequest(status, path, result) {
  const row = document.createElement("div");
  const sEl = document.createElement("span"), pEl = document.createElement("span"), rEl = document.createElement("span");
  sEl.className = status !== 200 ? "status bad" : "status";
  sEl.textContent = String(status);
  pEl.className = "path";
  pEl.textContent = `GET ${path}`;
  pEl.title = path;
  rEl.className = "pts";
  rEl.textContent = result;
  row.append(sEl, pEl, rEl);
  const list = $("requests");
  list.prepend(row);
  while (list.children.length > 9) list.lastChild.remove();
}

function pixelSize() {
  const meters = 156543.03392 * Math.cos((map.getCenter().lat * Math.PI) / 180) / 2 ** map.getZoom();
  return meters >= 1000 ? `${(meters / 1000).toFixed(1)} km` : meters >= 1 ? `${Math.round(meters)} m`
    : `${Math.round(meters * 100)} cm`;
}

function tilesOnScreen() {
  const z = map.getZoom(), bounds = map.getPixelBounds(), n = 2 ** z, keys = [];
  const min = bounds.min.divideBy(256).floor(), max = bounds.max.divideBy(256).ceil().subtract([1, 1]);
  for (let x = min.x; x <= max.x && x < min.x + n; x++)
    for (let y = Math.max(min.y, 0); y <= Math.min(max.y, n - 1); y++) keys.push(`${z}/${((x % n) + n) % n}/${y}`);
  return keys;
}

// URL hash persistence (#id/z/lat/lon[?t0=S&t1=S][&contrast=1][&box=w,s,e,n]): throttled during drag/play.
let hashTimer = null, lastHashAt = 0;
function buildAddress() {
  if (!state.current) return "";
  const z = map.getZoom(), center = map.getCenter().wrap();
  const digits = Math.max(9, Math.ceil(Math.log10((256 * 2 ** z) / 36)) + 4);
  let addr = `#${state.current.id}/${z}/${center.lat.toFixed(digits)}/${center.lng.toFixed(digits)}`;
  const f = playing ? state.committedWin : timeFilter();
  const contrastOn = playing ? state.committedContrast : state.contrast;
  const q = [];
  if (f) q.push(`t0=${f.t0}`, `t1=${f.t1}`);
  if (state.time && contrastOn) q.push("contrast=1");
  if (boxBounds) {
    const bs = boxesOf(boxBounds);
    if (bs.length === 1) q.push(`box=${bs[0]}`);
  }
  if (q.length) addr += `?${q.join("&")}`;
  return addr;
}
function writeAddress(immediate = false) {
  if (!state.current) return;
  const commit = () => {
    clearTimeout(hashTimer);
    hashTimer = null;
    const addr = buildAddress();
    if (!addr || location.hash === addr) return;
    lastHashAt = performance.now();
    try { history.replaceState(null, "", addr); } catch {}
  };
  if (immediate || performance.now() - lastHashAt >= 500) {
    commit();
  } else if (!hashTimer) {
    hashTimer = setTimeout(commit, 500 - (performance.now() - lastHashAt));
  }
}

function updateView() {
  if (!state.current) return;
  const z = map.getZoom();
  $("zoom").textContent = z;
  $("pixel").textContent = pixelSize();
  $("tiles").textContent = tilesOnScreen().length;
  countView();
  loadHistogram();
  updateLegend(z);
  writeAddress(true);
}

function showError(message) {
  $("error").style.display = "block";
  $("error").textContent = message;
}

// Count API geometry (DESIGN §9.2).
const WORLD = 2 ** 32;
const lonOfX = (x) => (x / WORLD) * 360 - 180;
const latOfY = (y) => (Math.atan(Math.sinh(Math.PI * (1 - (2 * y) / WORLD))) * 180) / Math.PI;
const bboxText = (w, s, e, n) => [w, s, e, n].map((v) => v.toFixed(9)).join(",");
const unitBox = (x0, y0, x1, y1) => bboxText(lonOfX(x0 + 0.5), latOfY(y1 + 0.5), lonOfX(x1 + 0.5), latOfY(y0 + 0.5));

function boxAreaKm2(bounds) {
  const clamp = (v) => Math.min(Math.max(v, -MAX_LAT), MAX_LAT);
  const s = clamp(bounds.getSouth()) * (Math.PI / 180);
  const n = clamp(bounds.getNorth()) * (Math.PI / 180);
  const dLon = Math.min(360, Math.abs(bounds.getEast() - bounds.getWest())) * (Math.PI / 180);
  return 6371.0088 * 6371.0088 * dLon * Math.abs(Math.sin(n) - Math.sin(s));
}
function fmtArea(km2) {
  if (km2 >= 100) return `${format(Math.round(km2))} km²`;
  if (km2 >= 1) return `${km2.toFixed(1)} km²`;
  if (km2 >= 0.01) return `${km2.toFixed(2)} km²`;
  return `${Math.round(km2 * 1e6)} m²`;
}

function viewBoxes() {
  const z = map.getZoom(), size = 2 ** (24 - z), across = 256 * 2 ** z, b = map.getPixelBounds();
  const top = Math.max(b.min.y, 0), bottom = Math.min(b.max.y, across) - 1;
  if (top > bottom) return [];
  const y0 = top * size, y1 = (bottom + 1) * size - 1, width = b.max.x - b.min.x;
  if (width >= across) return [unitBox(0, y0, WORLD - 1, y1)];
  const left = ((b.min.x % across) + across) % across, right = left + width - 1;
  if (right < across) return [unitBox(left * size, y0, (right + 1) * size - 1, y1)];
  return [unitBox(left * size, y0, WORLD - 1, y1), unitBox(0, y0, (right - across + 1) * size - 1, y1)];
}

function boxesOf(bounds) {
  if (bounds.getSouth() > MAX_LAT || bounds.getNorth() < -MAX_LAT) return [];
  const clampLat = (v) => Math.min(Math.max(v, -85.051128779), 85.051128779);
  const s = clampLat(bounds.getSouth()), n = clampLat(bounds.getNorth());
  let w = bounds.getWest(), e = bounds.getEast();
  if (e - w >= 360) return [bboxText(-180, s, 180, n)];
  const shift = Math.floor((w + 180) / 360) * 360;
  w -= shift; e -= shift;
  if (e <= 180) return [bboxText(w, s, e, n)];
  return [bboxText(w, s, 180, n), bboxText(-180, s, e - 360, n)];
}

// Double-buffered in-place 60 fps scrub engine: 1 staging frame in flight + 1 replaceable pending target.
let moving = false;
const scrub = { runId: 0, activeRun: 0, pending: false, epoch: 0, ctrl: null, lastLogAt: 0 };
function invalidateScrub() {
  scrub.epoch++;
  scrub.pending = false;
  scrub.activeRun = 0;
  if (scrub.ctrl) { scrub.ctrl.abort(); scrub.ctrl = null; }
}
function collectCurrentTiles(z) {
  if (!heat || !map.hasLayer(heat) || !heat._tiles) return [];
  const bounds = map.getPixelBounds(), n = 2 ** z;
  const minX = Math.floor(bounds.min.x / 256), maxX = Math.ceil(bounds.max.x / 256) - 1;
  const minY = Math.max(Math.floor(bounds.min.y / 256), 0), maxY = Math.min(Math.ceil(bounds.max.y / 256) - 1, n - 1);
  const out = [];
  for (const key of Object.keys(heat._tiles)) {
    const entry = heat._tiles[key];
    if (!entry || !entry.current || !entry.el || !entry.el.isConnected) continue;
    const c = entry.coords;
    if (c.z !== z || c.x < minX || c.x > maxX || c.y < minY || c.y > maxY) continue;
    out.push({ el: entry.el, tileKey: entry.el.dataset.tile });
  }
  return out;
}
function scheduleScrubFrame() {
  if (!state.current) return;
  if (!heat || !map.hasLayer(heat)) {
    updateLegend(map.getZoom());
    if (playing) onPlayFrameCommitted(false);
    return;
  }
  scrub.pending = true;
  if (scrub.activeRun === 0 && !moving) void runScrubFrame();
}
async function runScrubFrame() {
  if (scrub.activeRun !== 0 || moving || !state.current || !heat || !map.hasLayer(heat)) return;
  scrub.pending = false;
  const ds = state.current, z = map.getZoom(), win = timeFilter(), contrastOn = state.contrast;
  const maxOv = effectiveMaxForZoom(z, win, contrastOn, ds);
  const qstr = tileQueryString(z, win, contrastOn, ds, maxOv);
  const tiles = collectCurrentTiles(z);
  const need = tiles.filter((t) => t.el.dataset.q !== qstr && t.el.dataset.pendingQ !== qstr);
  const pendingSame = tiles.filter((t) => t.el.dataset.q !== qstr && t.el.dataset.pendingQ === qstr);
  if (need.length === 0) {
    if (pendingSame.length > 0) return;
    updateLegend(z, maxOv, ds);
    state.committedQ = qstr;
    state.committedWin = win;
    state.committedContrast = contrastOn;
    if (playing) writeAddress(false);
    window.dispatchEvent(new CustomEvent("gpstiles:frame", { detail: { q: qstr, tiles: tiles.length, fetched: 0, readyMs: 0, commitMs: 0 } }));
    onPlayFrameCommitted(false);
    if (scrub.pending && !moving && scrub.activeRun === 0) void runScrubFrame();
    return;
  }

  const myRun = ++scrub.runId;
  scrub.activeRun = myRun;
  const epoch = scrub.epoch;
  const frameStart = performance.now();
  const ctrl = new AbortController();
  scrub.ctrl = ctrl;

  // Deduplicate fetches across wrapped copies of the same tile coordinate.
  const byPath = new Map();
  for (const t of need) {
    const [tz, tx, ty] = t.tileKey.split("/");
    const path = tilePathFor(ds, Number(tz), Number(tx), Number(ty), qstr);
    if (!byPath.has(path)) byPath.set(path, []);
    byPath.get(path).push(t.el);
  }

  let committed = false;
  const checkCache = !playing && !brushDrag;
  try {
    let totalPts = 0, staleVersion = false, lastSt = null, liveCount = 0;
    const fetched = await Promise.all([...byPath.entries()].map(async ([path, els]) => {
      let absUrl = "", prevResN = 0, ft0 = 0;
      if (checkCache) {
        absUrl = new URL(path, location.origin).href;
        prevResN = prepResourceTiming(absUrl);
        ft0 = performance.now();
      }
      const resp = await fetch(path, { signal: ctrl.signal });
      if (!resp.ok) {
        const err = new Error(`${resp.status}`);
        err.httpStatus = resp.status;
        throw err;
      }
      if (ds.v && !(resp.headers.get("Cache-Control") || "").includes("immutable")) staleVersion = true;
      const pts = Number(resp.headers.get("X-Points") || 0);
      totalPts += pts;
      const st = checkCache ? parseServerTiming(resp.headers.get("Server-Timing")) : null;
      const blob = await resp.blob();
      if (checkCache) {
        const fromCache = wasServedFromBrowserCache(absUrl, ft0, prevResN);
        if (!fromCache) {
          liveCount++;
          if (st) lastSt = st;
        }
      } else {
        liveCount++;
      }
      const imgs = await Promise.all(els.map(() => decodeBlobToImage(blob)));
      return { path, els, imgs, pts };
    }));

    if (scrub.activeRun !== myRun || epoch !== scrub.epoch || state.current !== ds || map.getZoom() !== z || ctrl.signal.aborted) return;
    if (staleVersion) maybeRefreshVersion(ds, { headers: new Headers() });
    const readyMs = performance.now() - frameStart;

    await new Promise((resolve) => {
      requestAnimationFrame(() => {
        if (scrub.activeRun !== myRun || epoch !== scrub.epoch || state.current !== ds || map.getZoom() !== z || ctrl.signal.aborted) {
          resolve();
          return;
        }
        for (const item of fetched) {
          for (let i = 0; i < item.els.length; i++) {
            const el = item.els[i];
            if (!el.isConnected) continue;
            if (el.firstChild) el.replaceChild(item.imgs[i], el.firstChild);
            else el.append(item.imgs[i]);
            el.dataset.q = qstr;
            delete el.dataset.pendingQ;
            el.dataset.points = String(item.pts);
            el.classList.remove("stale");
            el.classList.add("leaflet-tile-loaded");
            el.style.opacity = "";
          }
        }
        $("error").style.display = "none";
        updateLegend(z, maxOv, ds);
        state.committedQ = qstr;
        state.committedWin = win;
        state.committedContrast = contrastOn;
        committed = true;
        refreshMortonIfVisible();
        if (playing) writeAddress(false);
        const now = performance.now();
        updateLatency(readyMs, "Scrub frame", liveCount === 0 ? "cache" : `${fetched.length}t`);
        if (lastSt && !playing) recordServerTiming(lastSt);
        if ((!playing && !brushDrag) || now - scrub.lastLogAt >= 200) {
          scrub.lastLogAt = now;
          logRequest(200, `/tiles/${ds.id}/${z}/* (${fetched.length})${qstr}`, `${format(totalPts)} pts`);
        }
        window.dispatchEvent(new CustomEvent("gpstiles:frame", {
          detail: { q: qstr, tiles: tiles.length, fetched: fetched.length, readyMs, commitMs: now - frameStart, t0: win ? win.t0 : null, t1: win ? win.t1 : null },
        }));
        resolve();
      });
    });
  } catch (error) {
    if (error.name !== "AbortError") {
      if (scrub.activeRun !== myRun || epoch !== scrub.epoch || ctrl.signal.aborted) return;
      ctrl.abort();
      stopPlay();
      showError(error.httpStatus ? `Tile error: HTTP ${error.httpStatus}`
        : error instanceof TypeError ? "Tile requests fail: is the server running?"
        : `Tile error: ${error.message || "decode failed"}`);
      for (const t of need) if (t.el.isConnected) t.el.classList.add("stale");
    }
  } finally {
    if (scrub.activeRun === myRun) {
      scrub.activeRun = 0;
      if (scrub.ctrl === ctrl) scrub.ctrl = null;
      if (committed && epoch === scrub.epoch) onPlayFrameCommitted(true);
      if (scrub.pending && !moving && epoch === scrub.epoch && scrub.activeRun === 0) void runScrubFrame();
    }
  }
}

// Time filter, sparkline histogram (viewport + box overlay + hover), brush scrubbing, stepping, and Play/Pause.
let timeTimer = null, boxDirty = false, countsDirty = false;
let playing = false, playWidth = 0, playStep = 1, playRaf = 0, playTimer = 0, playLoop = false;
const PLAY_SPEEDS = [
  { label: "Max", ms: 0 },
  { label: "12fps", ms: 83 },
  { label: "4fps", ms: 250 },
];
let playSpeedIdx = 0;
let histCtrl = null, histAsked = 0, boxHistCtrl = null, boxHistAsked = 0, sparkHoverBin = -1;

function formatUtc(sec) {
  if (!Number.isFinite(sec)) return "–";
  try {
    const d = new Date(sec * 1000);
    if (Number.isNaN(d.getTime())) return `${sec}s`;
    return d.toISOString().replace("T", " ").replace(".000Z", "Z");
  } catch { return `${sec}s`; }
}
function formatShortUtc(sec, showSec = false) {
  const s = formatUtc(sec);
  if (showSec) return s;
  return s.length >= 16 ? s.slice(0, 16) + "Z" : s;
}
function formatStep(step) {
  if (step % 86400 === 0) return `${step / 86400}d`;
  if (step % 3600 === 0) return `${step / 3600}h`;
  if (step % 60 === 0) return `${step / 60}m`;
  return `${step}s`;
}
function timeFilter() {
  const t = state.time;
  if (!t || (t.fromIdx === 0 && t.toIdx === t.maxBucket)) return null;
  return { t0: t.min + t.fromIdx * t.step, t1: t.min + t.toIdx * t.step, fromIdx: t.fromIdx, toIdx: t.toIdx, maxBucket: t.maxBucket };
}
function timeQuery(prefix) {
  const f = timeFilter();
  return f ? `${prefix}t0=${f.t0}&t1=${f.t1}` : "";
}
function syncBrush() {
  const t = state.time, el = $("time-brush");
  if (!t || !el) return;
  const span = t.maxBucket + 1;
  el.style.left = `${(t.fromIdx / span) * 100}%`;
  el.style.width = `${((t.toIdx - t.fromIdx + 1) / span) * 100}%`;
}
function defaultTimeMeta() {
  const t = state.time;
  if (!t) return "";
  const bits = t.bits ? ` · WM ${t.bits}b` : "";
  const scale = state.boxHist ? " · peak-scaled" : "";
  return `${format(t.maxBucket + 1)} bucket${t.maxBucket === 0 ? "" : "s"} · ${formatStep(t.step)} step${bits}${scale}`;
}
function syncTimeScope() {
  const el = $("time-scope");
  if (!el) return;
  const hasBox = !!state.boxHist;
  el.textContent = hasBox ? "BOX + VIEW" : "VIEW";
  el.classList.toggle("box-scope", hasBox);
  el.title = hasBox
    ? "Amber: box temporal shape; Teal: viewport shape (each normalized to its own peak)"
    : "Temporal distribution for points currently in viewport";
  if (sparkHoverBin < 0 && state.time) $("time-meta").textContent = defaultTimeMeta();
}
function drawHistBars(ctx, h, w, ht, dpr, fillStyle) {
  if (!h || !h.counts || h.counts.length === 0) return;
  const activeCount = Math.min(h.counts.length, h.active_bins || h.counts.length);
  const totalBuckets = h.max_bucket + 1;
  const rates = new Float64Array(activeCount);
  let maxRate = 0;
  for (let i = 0; i < activeCount; i++) {
    const b0 = i * h.bin_buckets, b1 = Math.min(h.max_bucket, (i + 1) * h.bin_buckets - 1);
    const widthB = Math.max(1, b1 - b0 + 1);
    const r = h.counts[i] / widthB;
    rates[i] = r;
    if (r > maxRate) maxRate = r;
  }
  if (maxRate <= 0) return;
  const padTop = Math.round(4 * dpr), usable = Math.max(1, ht - padTop);
  ctx.fillStyle = fillStyle;
  for (let i = 0; i < activeCount; i++) {
    if (rates[i] <= 0) continue;
    const b0 = i * h.bin_buckets, b1 = Math.min(h.max_bucket, (i + 1) * h.bin_buckets - 1);
    const x0 = (b0 / totalBuckets) * w;
    const x1 = ((b1 + 1) / totalBuckets) * w;
    const bh = Math.max(dpr, (rates[i] / maxRate) * usable);
    ctx.fillRect(x0, ht - bh, Math.max(dpr, x1 - x0 - (x1 - x0 > 2 * dpr ? 0.5 * dpr : 0)), bh);
  }
}
function drawSparkline() {
  const canvas = $("time-spark"), h = state.hist, bh = state.boxHist, t = state.time;
  if (!canvas) return;
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  const cssW = canvas.clientWidth || 232, cssH = canvas.clientHeight || 44;
  const w = Math.max(1, Math.round(cssW * dpr)), ht = Math.max(1, Math.round(cssH * dpr));
  if (canvas.width !== w || canvas.height !== ht) { canvas.width = w; canvas.height = ht; }
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  ctx.clearRect(0, 0, w, ht);
  if (!t) return;
  if (h) drawHistBars(ctx, h, w, ht, dpr, bh ? "rgba(79, 209, 181, 0.28)" : "rgba(79, 209, 181, 0.72)");
  if (bh) drawHistBars(ctx, bh, w, ht, dpr, "rgba(251, 191, 36, 0.90)");
  const active = bh || h;
  if (sparkHoverBin >= 0 && active && sparkHoverBin < (active.active_bins || active.counts.length)) {
    const totalBuckets = active.max_bucket + 1;
    const b0 = sparkHoverBin * active.bin_buckets;
    const b1 = Math.min(active.max_bucket, (sparkHoverBin + 1) * active.bin_buckets - 1);
    const x0 = (b0 / totalBuckets) * w, x1 = ((b1 + 1) / totalBuckets) * w;
    ctx.fillStyle = "rgba(255, 255, 255, 0.20)";
    ctx.fillRect(x0, 0, Math.max(dpr, x1 - x0), ht);
  }
}
function fetchMergedHistogram(boxes, signal) {
  const id = state.current.id;
  return Promise.all(boxes.map((bbox) =>
    fetch(`/api/datasets/${id}/histogram?bbox=${bbox}&bins=128`, { signal }).then(async (r) => {
      if (!r.ok) throw r.status;
      const st = parseServerTiming(r.headers.get("Server-Timing"));
      return { part: await r.json(), st };
    })
  )).then((items) => {
    const merged = { ...items[0].part, counts: items[0].part.counts.slice() };
    for (let p = 1; p < items.length; p++) {
      merged.total += items[p].part.total;
      for (let i = 0; i < merged.counts.length; i++) merged.counts[i] += items[p].part.counts[i] || 0;
    }
    const mergedSt = mergeServerTimings(items.map((it) => it.st));
    if (mergedSt) recordServerTiming(mergedSt);
    return merged;
  });
}
function updateSparkHoverText() {
  if (!state.time) return;
  const active = state.boxHist || state.hist;
  if (sparkHoverBin < 0 || !active || !active.bin_buckets) {
    $("time-meta").textContent = defaultTimeMeta();
    return;
  }
  const maxBin = (active.active_bins || active.counts.length) - 1;
  if (sparkHoverBin > maxBin) {
    sparkHoverBin = -1;
    $("time-meta").textContent = defaultTimeMeta();
    return;
  }
  const b0 = sparkHoverBin * active.bin_buckets, b1 = Math.min(active.max_bucket, (sparkHoverBin + 1) * active.bin_buckets - 1);
  const t0 = active.t_epoch + b0 * active.t_step;
  const t1 = active.t_epoch + (b1 + 1) * active.t_step;
  const showSec = active.bin_buckets * active.t_step < 60;
  const tag = state.boxHist ? " in box" : "";
  $("time-meta").textContent = `${format(active.counts[sparkHoverBin] || 0)} pts${tag} · ${formatShortUtc(t0, showSec)} – ${formatShortUtc(t1, showSec)}`;
}
function loadHistogram() {
  if (histCtrl) { histCtrl.abort(); histCtrl = null; }
  if (!state.current || !state.time) { state.hist = null; drawSparkline(); return; }
  const boxes = viewBoxes(), ask = ++histAsked;
  if (boxes.length === 0) { state.hist = null; drawSparkline(); return; }
  const ctrl = new AbortController();
  histCtrl = ctrl;
  fetchMergedHistogram(boxes, ctrl.signal).then((merged) => {
    if (ask !== histAsked) return;
    state.hist = merged;
    if (sparkHoverBin >= 0) updateSparkHoverText();
    drawSparkline();
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === histAsked) { state.hist = null; if (sparkHoverBin >= 0) updateSparkHoverText(); drawSparkline(); }
  });
}
function loadBoxHistogram(boxes) {
  if (boxHistCtrl) { boxHistCtrl.abort(); boxHistCtrl = null; }
  if (!state.current || !state.time || !boxes || boxes.length === 0) {
    state.boxHist = null;
    syncTimeScope();
    if (sparkHoverBin >= 0) updateSparkHoverText();
    drawSparkline();
    return;
  }
  const ask = ++boxHistAsked, ctrl = new AbortController();
  boxHistCtrl = ctrl;
  fetchMergedHistogram(boxes, ctrl.signal).then((merged) => {
    if (ask !== boxHistAsked) return;
    state.boxHist = merged;
    syncTimeScope();
    if (sparkHoverBin >= 0) updateSparkHoverText();
    drawSparkline();
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === boxHistAsked) { state.boxHist = null; syncTimeScope(); if (sparkHoverBin >= 0) updateSparkHoverText(); drawSparkline(); }
  });
}

function buildDurationPresets(t) {
  const host = $("time-durations");
  if (!host) return;
  host.replaceChildren();
  if (!t || t.maxBucket === 0 || t.step <= 0) { host.hidden = true; return; }
  const spanSec = (t.maxBucket + 1) * t.step;
  const candidates = [
    ["1h", 3600], ["6h", 21600], ["1d", 86400], ["7d", 604800], ["14d", 1209600], ["1y", 31536000], ["10y", 315360000],
  ];
  const picks = candidates.filter(([, sec]) => sec >= t.step && sec % t.step === 0 && sec * 2 <= spanSec).slice(-3);
  if (picks.length === 0) { host.hidden = true; return; }
  for (const [label, sec] of picks) {
    const b = document.createElement("button");
    b.type = "button";
    b.className = "tool tool-sm";
    b.dataset.dur = String(sec);
    b.textContent = label;
    host.append(b);
  }
  host.hidden = false;
}

function syncTimeUI() {
  const t = state.time;
  if (!t) return;
  $("time-from").value = String(t.fromIdx);
  $("time-to").value = String(t.toIdx);
  $("time-from-label").textContent = formatUtc(t.min + t.fromIdx * t.step);
  $("time-to-label").textContent = formatUtc(t.min + t.toIdx * t.step);
  const filtered = t.fromIdx > 0 || t.toIdx < t.maxBucket;
  $("time-reset").disabled = !filtered || t.maxBucket === 0;
  $("time-play").textContent = playing ? "Pause" : "Play";
  $("time-play").classList.toggle("on", playing);
  $("time-play").disabled = t.maxBucket === 0;
  $("time-prev").disabled = t.maxBucket === 0 || t.fromIdx === 0;
  $("time-next").disabled = t.maxBucket === 0 || t.toIdx >= t.maxBucket;
  $("time-speed").disabled = t.maxBucket === 0;
  $("time-speed").textContent = PLAY_SPEEDS[playSpeedIdx].label;
  $("time-loop").disabled = t.maxBucket === 0;
  $("time-loop").classList.toggle("on", playLoop);
  $("time-loop").setAttribute("aria-pressed", String(playLoop));
  $("time-contrast").checked = state.contrast;
  $("time-contrast").disabled = t.maxBucket === 0;
  syncBrush();
  const f25 = Math.floor(t.maxBucket / 4), l25 = Math.ceil((t.maxBucket * 3) / 4);
  for (const btn of $("time-presets").children) {
    const p = btn.dataset.preset;
    btn.classList.toggle("on", t.maxBucket > 0 && (
      (p === "all" && !filtered) ||
      (p === "first25" && t.fromIdx === 0 && t.toIdx === f25 && filtered) ||
      (p === "last25" && t.fromIdx === l25 && t.toIdx === t.maxBucket && filtered)));
  }
}
function applyTimeFilter(immediateHash = true) {
  clearTimeout(timeTimer);
  timeTimer = null;
  if (!state.current || !state.time) return;
  syncTimeUI();
  const changed = state.time.fromIdx !== state.time.appliedFrom || state.time.toIdx !== state.time.appliedTo ||
    state.contrast !== state.time.appliedContrast;
  if (!changed && !countsDirty) {
    if (boxDirty && box && boxBounds) countBox(boxBounds, false);
    return;
  }
  state.time.appliedFrom = state.time.fromIdx;
  state.time.appliedTo = state.time.toIdx;
  state.time.appliedContrast = state.contrast;
  if (changed) scheduleScrubFrame();
  countView();
  askHover();
  if (box && boxBounds) countBox(boxBounds, false);
  writeAddress(immediateHash);
}
function invalidateCounts() {
  countsDirty = true;
  if (viewCtrl) { viewCtrl.abort(); viewCtrl = null; }
  viewAsked++;
  forgetHover();
  if (box && boxBounds) {
    if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
    boxDirty = true;
    boxAsked++;
    lastExport = null;
    $("export").hidden = true;
    $("box-copy").hidden = true;
    $("export-time-wrap").hidden = true;
    syncBoxActions();
    $("box-count").textContent = "…";
    $("box-ms").textContent = "";
    $("box-stats").hidden = true;
    $("box-stats").textContent = "";
  }
}
function scheduleTimeFilter() {
  syncTimeUI();
  scheduleScrubFrame();
  invalidateCounts();
  clearTimeout(timeTimer);
  timeTimer = setTimeout(() => {
    timeTimer = null;
    if (!state.current || !state.time) return;
    state.time.appliedFrom = state.time.fromIdx;
    state.time.appliedTo = state.time.toIdx;
    state.time.appliedContrast = state.contrast;
    countView();
    askHover();
    if (box && boxBounds) countBox(boxBounds, false);
    writeAddress(false);
  }, 150);
}
function stopPlay(refresh = true) {
  if (!playing) return;
  playing = false;
  cancelAnimationFrame(playRaf);
  playRaf = 0;
  clearTimeout(playTimer);
  playTimer = 0;
  syncTimeUI();
  if (refresh && state.current) {
    countView();
    askHover();
    if (box && boxBounds) countBox(boxBounds, false);
    writeAddress(true);
  }
}
function advancePlayWindow() {
  const t = state.time;
  if (!playing || !t) return;
  if (t.toIdx >= t.maxBucket) {
    if (!playLoop) { stopPlay(true); return; }
    t.fromIdx = 0;
    t.toIdx = Math.min(t.maxBucket, playWidth);
  } else {
    const nextTo = Math.min(t.maxBucket, t.toIdx + playStep);
    t.toIdx = nextTo;
    t.fromIdx = Math.max(0, nextTo - playWidth);
  }
  t.appliedFrom = t.fromIdx;
  t.appliedTo = t.toIdx;
  invalidateCounts();
  syncTimeUI();
  scheduleScrubFrame();
}
function startPlay() {
  const t = state.time;
  if (!t || t.maxBucket === 0) return;
  clearTimeout(timeTimer);
  timeTimer = null;
  invalidateCounts();
  $("in-view").textContent = "…";
  $("in-view-ms").textContent = "";
  playing = true;
  if (t.fromIdx === 0 && t.toIdx === t.maxBucket) {
    playWidth = t.maxBucket >= 12 ? Math.max(1, Math.round(t.maxBucket / 12)) : 0;
    t.fromIdx = 0;
    t.toIdx = Math.min(t.maxBucket, playWidth);
  } else {
    playWidth = t.toIdx - t.fromIdx;
    if (t.toIdx >= t.maxBucket) { t.fromIdx = 0; t.toIdx = Math.min(t.maxBucket, playWidth); }
  }
  playStep = Math.max(1, Math.round((t.maxBucket - playWidth) / 60));
  t.appliedFrom = t.fromIdx;
  t.appliedTo = t.toIdx;
  syncTimeUI();
  scheduleScrubFrame();
}
function onPlayFrameCommitted(alreadyOnVsync = true) {
  if (!playing || !state.time) return;
  if (state.time.toIdx >= state.time.maxBucket && !playLoop) { stopPlay(true); return; }
  cancelAnimationFrame(playRaf);
  playRaf = 0;
  clearTimeout(playTimer);
  playTimer = 0;
  const paceMs = PLAY_SPEEDS[playSpeedIdx].ms;
  if (paceMs > 0) {
    playTimer = setTimeout(() => { playTimer = 0; advancePlayWindow(); }, paceMs);
  } else if (alreadyOnVsync) {
    advancePlayWindow();
  } else {
    playRaf = requestAnimationFrame(() => { playRaf = 0; advancePlayWindow(); });
  }
}
function stepWindow(dir) {
  const t = state.time;
  if (!t || t.maxBucket === 0) return;
  stopPlay(false);
  const w = t.toIdx - t.fromIdx;
  const delta = Math.max(1, Math.round((w + 1) / 4)) * dir;
  if (w >= t.maxBucket) {
    const nw = Math.max(0, Math.round(t.maxBucket / 12));
    t.fromIdx = dir > 0 ? 0 : Math.max(0, t.maxBucket - nw);
    t.toIdx = Math.min(t.maxBucket, t.fromIdx + nw);
  } else {
    const lo = Math.min(Math.max(0, t.fromIdx + delta), t.maxBucket - w);
    t.fromIdx = lo;
    t.toIdx = lo + w;
  }
  applyTimeFilter(true);
}

function initTime(dataset, hashTime = null) {
  stopPlay(false);
  brushDrag = null;
  sparkHoverBin = -1;
  clearTimeout(timeTimer);
  timeTimer = null;
  if (histCtrl) { histCtrl.abort(); histCtrl = null; }
  if (boxHistCtrl) { boxHistCtrl.abort(); boxHistCtrl = null; }
  histAsked++;
  boxHistAsked++;
  state.hist = null;
  state.boxHist = null;
  syncTimeScope();
  if (!dataset.time) {
    state.time = null;
    state.contrast = false;
    $("time-section").hidden = true;
    return;
  }
  const { min, max, step, bits } = dataset.time;
  const maxBucket = step > 0 ? Math.max(0, Math.round((max - min) / step)) : 0;
  let fromIdx = 0, toIdx = maxBucket;
  let contrastOn = !!(hashTime && hashTime.contrast && maxBucket > 0);
  if (hashTime && hashTime.hasWindow && maxBucket > 0) {
    const lo = hashTime.t0 <= min ? 0 : Math.ceil((hashTime.t0 - min) / step);
    const hi = Math.min(Math.floor((hashTime.t1 - min) / step), maxBucket);
    if (lo >= 0 && hi >= 0 && lo <= hi && lo <= maxBucket) { fromIdx = lo; toIdx = hi; }
  }
  state.contrast = contrastOn;
  state.time = {
    min, max, step, bits, maxBucket, fromIdx, toIdx,
    appliedFrom: fromIdx, appliedTo: toIdx, appliedContrast: contrastOn,
  };
  $("time-from").max = String(maxBucket);
  $("time-to").max = String(maxBucket);
  $("time-from").disabled = maxBucket === 0;
  $("time-to").disabled = maxBucket === 0;
  for (const btn of $("time-presets").children) btn.disabled = maxBucket === 0;
  buildDurationPresets(state.time);
  $("time-meta").textContent = defaultTimeMeta();
  syncTimeScope();
  $("time-section").hidden = false;
  syncTimeUI();
  drawSparkline();
}
function clampBucket(value) {
  const n = Math.round(Number(value));
  if (!Number.isFinite(n) || !state.time) return 0;
  return Math.min(Math.max(n, 0), state.time.maxBucket);
}

// Sparkline pointer brush + hover bin readout.
let brushDrag = null;
function sparkBucketAt(clientX) {
  const rect = $("time-spark-wrap").getBoundingClientRect();
  const frac = Math.min(Math.max((clientX - rect.left) / Math.max(1, rect.width), 0), 1);
  return Math.min(state.time.maxBucket, Math.floor(frac * (state.time.maxBucket + 1)));
}
$("time-spark-wrap").addEventListener("pointerdown", (e) => {
  const t = state.time;
  if (!t || t.maxBucket === 0 || e.button !== 0) return;
  stopPlay(false);
  const b = sparkBucketAt(e.clientX);
  const filtered = t.fromIdx > 0 || t.toIdx < t.maxBucket;
  const inside = filtered && b >= t.fromIdx && b <= t.toIdx;
  if (inside) {
    brushDrag = { mode: "move", offset: b - t.fromIdx, width: t.toIdx - t.fromIdx };
  } else {
    brushDrag = { mode: "create", anchor: b };
    t.fromIdx = b;
    t.toIdx = b;
    scheduleTimeFilter();
  }
  try { $("time-spark-wrap").setPointerCapture(e.pointerId); } catch {}
});
$("time-spark-wrap").addEventListener("pointermove", (e) => {
  const t = state.time;
  if (!t) return;
  const b = sparkBucketAt(e.clientX);
  if (brushDrag) {
    if (brushDrag.mode === "move") {
      const lo = Math.min(Math.max(b - brushDrag.offset, 0), t.maxBucket - brushDrag.width);
      if (lo === t.fromIdx && lo + brushDrag.width === t.toIdx) return;
      t.fromIdx = lo;
      t.toIdx = lo + brushDrag.width;
    } else {
      const lo = Math.min(brushDrag.anchor, b), hi = Math.max(brushDrag.anchor, b);
      if (lo === t.fromIdx && hi === t.toIdx) return;
      t.fromIdx = lo;
      t.toIdx = hi;
    }
    scheduleTimeFilter();
    return;
  }
  const active = state.boxHist || state.hist;
  if (!active || !active.bin_buckets) return;
  const idx = Math.min((active.active_bins || active.counts.length) - 1, Math.floor(b / active.bin_buckets));
  if (idx !== sparkHoverBin) {
    sparkHoverBin = idx;
    updateSparkHoverText();
    drawSparkline();
  }
});
$("time-spark-wrap").addEventListener("pointerleave", () => {
  if (sparkHoverBin >= 0) {
    sparkHoverBin = -1;
    $("time-meta").textContent = defaultTimeMeta();
    drawSparkline();
  }
});
function endBrushDrag(e) {
  if (!brushDrag) return;
  brushDrag = null;
  try { $("time-spark-wrap").releasePointerCapture(e.pointerId); } catch {}
  applyTimeFilter(true);
}
$("time-spark-wrap").addEventListener("pointerup", endBrushDrag);
$("time-spark-wrap").addEventListener("pointercancel", endBrushDrag);

$("time-play").addEventListener("click", () => { if (playing) stopPlay(); else startPlay(); });
$("time-prev").addEventListener("click", () => stepWindow(-1));
$("time-next").addEventListener("click", () => stepWindow(1));
$("time-speed").addEventListener("click", () => {
  playSpeedIdx = (playSpeedIdx + 1) % PLAY_SPEEDS.length;
  syncTimeUI();
});
$("time-loop").addEventListener("click", () => {
  playLoop = !playLoop;
  syncTimeUI();
});
$("time-contrast").addEventListener("change", (e) => {
  state.contrast = !!e.target.checked;
  applyTimeFilter(true);
});
$("time-from").addEventListener("input", (e) => {
  if (!state.time) return;
  stopPlay(false);
  state.time.fromIdx = clampBucket(e.target.value);
  if (state.time.fromIdx > state.time.toIdx) state.time.toIdx = state.time.fromIdx;
  scheduleTimeFilter();
});
$("time-to").addEventListener("input", (e) => {
  if (!state.time) return;
  stopPlay(false);
  state.time.toIdx = clampBucket(e.target.value);
  if (state.time.toIdx < state.time.fromIdx) state.time.fromIdx = state.time.toIdx;
  scheduleTimeFilter();
});
$("time-from").addEventListener("change", (e) => {
  if (!state.time) return;
  state.time.fromIdx = clampBucket(e.target.value);
  if (state.time.fromIdx > state.time.toIdx) state.time.toIdx = state.time.fromIdx;
  applyTimeFilter(true);
});
$("time-to").addEventListener("change", (e) => {
  if (!state.time) return;
  state.time.toIdx = clampBucket(e.target.value);
  if (state.time.toIdx < state.time.fromIdx) state.time.fromIdx = state.time.toIdx;
  applyTimeFilter(true);
});
$("time-reset").addEventListener("click", () => {
  if (!state.time) return;
  stopPlay(false);
  state.time.fromIdx = 0;
  state.time.toIdx = state.time.maxBucket;
  applyTimeFilter(true);
});
$("time-presets").addEventListener("click", (e) => {
  const btn = e.target.closest("button[data-preset]");
  if (!btn || !state.time || state.time.maxBucket === 0) return;
  stopPlay(false);
  const max = state.time.maxBucket, preset = btn.dataset.preset;
  if (preset === "all") { state.time.fromIdx = 0; state.time.toIdx = max; }
  else if (preset === "first25") { state.time.fromIdx = 0; state.time.toIdx = Math.floor(max / 4); }
  else if (preset === "last25") { state.time.fromIdx = Math.ceil((max * 3) / 4); state.time.toIdx = max; }
  applyTimeFilter(true);
});
$("time-durations").addEventListener("click", (e) => {
  const btn = e.target.closest("button[data-dur]");
  if (!btn || !state.time || state.time.maxBucket === 0) return;
  stopPlay(false);
  const t = state.time, durSec = Number(btn.dataset.dur);
  const w = Math.max(0, Math.min(t.maxBucket, Math.round(durSec / t.step) - 1));
  const lo = Math.min(t.fromIdx, t.maxBucket - w);
  t.fromIdx = Math.max(0, lo);
  t.toIdx = Math.min(t.maxBucket, t.fromIdx + w);
  applyTimeFilter(true);
});

// Count helpers returning exact count + merged Server-Timing, with independent AbortControllers per slot.
function countBoxes(boxes, tq = timeQuery("&"), signal = undefined) {
  const id = state.current.id;
  return Promise.all(boxes.map((bbox) => fetch(`/api/datasets/${id}/count?bbox=${bbox}${tq}`, { signal })
    .then(async (r) => {
      if (!r.ok) throw r.status;
      const st = parseServerTiming(r.headers.get("Server-Timing"));
      const answer = await r.json();
      return { count: answer.count, st };
    }))).then((items) => {
      let count = 0, durMs = 0, reads = 0, hits = 0, ranks = 0, hasSt = false;
      for (const it of items) {
        count += it.count;
        if (it.st) {
          hasSt = true;
          durMs += it.st.durMs;
          if (Number.isFinite(it.st.reads)) reads += it.st.reads;
          if (Number.isFinite(it.st.hits)) hits += it.st.hits;
          if (Number.isFinite(it.st.ranks)) ranks += it.st.ranks;
        }
      }
      const st = hasSt ? { durMs, reads, hits, ranks, isInline: false } : null;
      return { count, st };
    });
}

let viewAsked = 0, viewCtrl = null;
function countView() {
  countsDirty = false;
  if (viewCtrl) { viewCtrl.abort(); viewCtrl = null; }
  const ask = ++viewAsked, ctrl = new AbortController();
  viewCtrl = ctrl;
  countBoxes(viewBoxes(), timeQuery("&"), ctrl.signal)
    .then(({ count, st }) => {
      if (ask !== viewAsked) return;
      $("in-view").textContent = format(count);
      $("in-view-ms").textContent = st ? fmtMs(st.durMs) : "";
      if (st) recordServerTiming(st);
    })
    .catch((e) => {
      if (e && e.name === "AbortError") return;
      if (ask === viewAsked) { $("in-view").textContent = "–"; $("in-view-ms").textContent = ""; }
    });
}

let hoverTimer = null, hoverAsked = 0, hoverCtrl = null, mouseAt = null;
function pixelBox(layerPoint) {
  const z = map.getZoom(), size = 2 ** (24 - z), across = 256 * 2 ** z;
  const p = map.getPixelOrigin().add(layerPoint).floor();
  if (p.y < 0 || p.y >= across) return null;
  const x0 = (((p.x % across) + across) % across) * size, y0 = p.y * size;
  return unitBox(x0, y0, x0 + size - 1, y0 + size - 1);
}
function forgetHover() {
  clearTimeout(hoverTimer);
  if (hoverCtrl) { hoverCtrl.abort(); hoverCtrl = null; }
  hoverAsked++;
  $("hover").textContent = "–";
  $("hover-ms").textContent = "";
}
function askHover() {
  forgetHover();
  if (!mouseAt || drawing || !state.current) return;
  hoverTimer = setTimeout(() => {
    const ask = ++hoverAsked, bbox = pixelBox(map.containerPointToLayerPoint(mouseAt));
    if (!bbox) return;
    const ctrl = new AbortController();
    hoverCtrl = ctrl;
    countBoxes([bbox], timeQuery("&"), ctrl.signal)
      .then(({ count, st }) => {
        if (ask !== hoverAsked) return;
        $("hover").textContent = `${format(count)} point${count === 1 ? "" : "s"}`;
        $("hover-ms").textContent = st ? fmtMs(st.durMs) : "";
        if (st) recordServerTiming(st);
      })
      .catch((e) => {
        if (e && e.name === "AbortError") return;
        if (ask === hoverAsked) { $("hover").textContent = "–"; $("hover-ms").textContent = ""; }
      });
  }, 100);
}
let switching = false;
map.on("mousemove", (event) => { mouseAt = event.containerPoint; askHover(); });
map.on("mouseout", () => { mouseAt = null; forgetHover(); });
map.on("movestart", () => { moving = true; invalidateScrub(); forgetHover(); });
map.on("moveend", () => { moving = false; if (switching) return; updateView(); scheduleScrubFrame(); askHover(); });

// Box tool, live drag preview count, box-scoped histogram overlay, and CSV export.
let drawing = false, corner = null, box = null, boxBounds = null, pressedAt = null, justDrewBox = false;
let boxAsked = 0, boxCtrl = null, dragCtrl = null, lastDragCountAt = 0, lastExport = null;
function syncBoxActions() {
  $("box-actions").hidden = $("export").hidden && $("box-copy").hidden && $("box-clear").hidden;
}
function setDrawing(on) {
  drawing = on;
  corner = null;
  $("box-tool").classList.toggle("on", on);
  $("map").classList.toggle("drawing", on);
  if (on) map.dragging.disable(); else map.dragging.enable();
}
function clearBox(updateHash = false) {
  if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
  if (dragCtrl) { dragCtrl.abort(); dragCtrl = null; }
  if (boxHistCtrl) { boxHistCtrl.abort(); boxHistCtrl = null; }
  clearTimeout($("box-copy")._copyTimer);
  lastDragCountAt = 0;
  boxAsked++;
  boxHistAsked++;
  boxDirty = false;
  lastExport = null;
  state.boxHist = null;
  if (sparkHoverBin >= 0) {
    sparkHoverBin = -1;
    if (state.time) $("time-meta").textContent = defaultTimeMeta();
  }
  syncTimeScope();
  drawSparkline();
  if (box) map.removeLayer(box);
  box = null;
  boxBounds = null;
  $("box-count").textContent = "";
  $("box-ms").textContent = "";
  $("box-stats").hidden = true;
  $("box-stats").textContent = "";
  $("export").hidden = true;
  $("box-copy").hidden = true;
  $("box-copy").textContent = "Copy API";
  $("box-clear").hidden = true;
  $("export-time-wrap").hidden = true;
  syncBoxActions();
  $("box-text").textContent = "Drag on the map to count the points inside.";
  if (updateHash) writeAddress(true);
}
$("box-tool").addEventListener("click", () => setDrawing(!drawing));
$("box-clear").addEventListener("click", () => clearBox(true));
function stopDrawing() { if (corner) clearBox(true); setDrawing(false); }
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && drawing) { stopDrawing(); return; }
  if (e.metaKey || e.ctrlKey || e.altKey) return;
  const tag = document.activeElement && document.activeElement.tagName;
  if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || tag === "BUTTON" || tag === "A" || tag === "SUMMARY") return;
  if (e.code === "Space" || e.key === " ") {
    if (e.repeat) return;
    if (state.time && state.time.maxBucket > 0) {
      e.preventDefault();
      if (playing) stopPlay(); else startPlay();
    }
  } else if (e.key === "," && state.time && state.time.maxBucket > 0) {
    e.preventDefault();
    stepWindow(-1);
  } else if (e.key === "." && state.time && state.time.maxBucket > 0) {
    e.preventDefault();
    stepWindow(1);
  }
});
window.addEventListener("blur", () => { if (drawing) stopDrawing(); });
map.on("mousedown", (event) => {
  if (!drawing) return;
  L.DomEvent.preventDefault(event.originalEvent);
  clearBox(false);
  corner = event.latlng;
  pressedAt = event.containerPoint;
  box = L.rectangle(L.latLngBounds(corner, corner), { color: "#4fd1b5", weight: 1, fillOpacity: 0.08, interactive: false }).addTo(map);
});
window.addEventListener("mousemove", (e) => {
  if (!drawing || !corner) return;
  if ((e.buttons & 1) === 0) { stopDrawing(); return; }
  const b = L.latLngBounds(corner, map.mouseEventToLatLng(e));
  box.setBounds(b);
  const now = performance.now();
  if (now - lastDragCountAt >= 140 && state.current) {
    lastDragCountAt = now;
    const boxes = boxesOf(b);
    if (boxes.length === 0) {
      if (dragCtrl) { dragCtrl.abort(); dragCtrl = null; }
      $("box-count").textContent = "";
      $("box-ms").textContent = "";
    } else {
      if (dragCtrl) dragCtrl.abort();
      const ctrl = new AbortController();
      dragCtrl = ctrl;
      countBoxes(boxes, timeQuery("&"), ctrl.signal).then(({ count, st }) => {
        if (!drawing || dragCtrl !== ctrl) return;
        $("box-count").textContent = `${format(count)} point${count === 1 ? "" : "s"}`;
        $("box-ms").textContent = st ? fmtMs(st.durMs) : "";
      }).catch(() => {}).finally(() => { if (dragCtrl === ctrl) dragCtrl = null; });
    }
  }
});
window.addEventListener("mouseup", (e) => {
  if (!drawing || !corner) return;
  if (dragCtrl) { dragCtrl.abort(); dragCtrl = null; }
  if (map.mouseEventToContainerPoint(e).distanceTo(pressedAt) < 3) { clearBox(true); corner = null; return; }
  const bounds = L.latLngBounds(corner, map.mouseEventToLatLng(e));
  justDrewBox = true;
  setTimeout(() => { justDrewBox = false; }, 0);
  setDrawing(false);
  box.setBounds(bounds);
  boxBounds = bounds;
  countBox(bounds, true);
  writeAddress(true);
});
function countBox(bounds, refreshHist = true) {
  if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
  const boxes = boxesOf(bounds), ask = ++boxAsked, id = state.current.id, tq = timeQuery("&");
  const ctrl = new AbortController();
  boxCtrl = ctrl;
  boxDirty = false;
  lastExport = null;
  $("export").hidden = true;
  $("box-copy").hidden = true;
  $("box-clear").hidden = false;
  $("export-time-wrap").hidden = true;
  syncBoxActions();
  $("box-text").textContent = boxes.length === 0 ? "The box is outside the map."
    : boxes.map((b) => `Box ${b.split(",").map((v) => Number(v).toFixed(4)).join(", ")}`).join(" + ");
  $("box-count").textContent = "…";
  $("box-ms").textContent = "";
  if (refreshHist && state.time) loadBoxHistogram(boxes);
  countBoxes(boxes, tq, ctrl.signal)
    .then(({ count, st }) => {
      if (ask !== boxAsked) return;
      $("box-count").textContent = `${format(count)} point${count === 1 ? "" : "s"}`;
      $("box-ms").textContent = st ? fmtMs(st.durMs) : "";
      if (st) recordServerTiming(st);
      const km2 = boxAreaKm2(bounds);
      if (km2 > 0) {
        const dens = count / km2;
        const densStr = dens >= 100 ? format(Math.round(dens)) : dens >= 1 ? dens.toFixed(1) : dens.toFixed(2);
        const pct = state.current && state.current.points > 0 ? ` · ${((count / state.current.points) * 100).toFixed(count * 1000 < state.current.points ? 2 : 1)}%` : "";
        $("box-stats").textContent = `${fmtArea(km2)} · ${densStr} pts/km²${pct}`;
        $("box-stats").hidden = false;
      } else {
        $("box-stats").hidden = true;
      }
      exportLink(id, boxes, count, tq);
    })
    .catch((status) => {
      if (status && status.name === "AbortError") return;
      if (ask === boxAsked) {
        $("export").hidden = true;
        $("box-copy").hidden = true;
        $("box-stats").hidden = true;
        $("box-stats").textContent = "";
        syncBoxActions();
        $("box-count").textContent = `error ${status}`;
      }
    });
}

const MAX_EXPORT = 1000000;
function exportHref(id, bbox, rows, tq) {
  const it = state.time && $("export-time").checked ? "&include_time=1" : "";
  return `/api/datasets/${id}/export.csv?bbox=${bbox}&limit=${rows}${tq}${it}`;
}
function exportLink(id, boxes, n, tq) {
  const link = $("export"), copyBtn = $("box-copy"), rows = Math.min(n, MAX_EXPORT);
  lastExport = { id, boxes, n, tq };
  link.hidden = n === 0 || boxes.length !== 1;
  copyBtn.hidden = boxes.length !== 1;
  $("export-time-wrap").hidden = link.hidden || !state.time;
  syncBoxActions();
  if (boxes.length === 2) $("box-text").textContent += " · across the 180° line: draw one box on each side to export";
  if (boxes.length === 1) {
    const apiPath = n > 0 ? exportHref(id, boxes[0], rows, tq) : `/api/datasets/${id}/count?bbox=${boxes[0]}${tq}`;
    copyBtn.dataset.url = apiPath;
  }
  if (link.hidden) return;
  link.href = exportHref(id, boxes[0], rows, tq);
  link.textContent = n > rows ? `Export CSV (the first ${format(rows)} of ${format(n)} points, in file order)`
    : `Export CSV (${format(n)} row${n === 1 ? "" : "s"})`;
  link.title = n > rows ? "At most 1,000,000 rows, in Morton Z-order: the box's north-west part comes first. Draw smaller boxes for the rest."
    : "Streams chunked CSV in Morton Z-order (NW-first).";
}
$("export-time").addEventListener("change", () => {
  if (!lastExport || lastExport.boxes.length !== 1 || lastExport.n === 0) return;
  const rows = Math.min(lastExport.n, MAX_EXPORT);
  const href = exportHref(lastExport.id, lastExport.boxes[0], rows, lastExport.tq);
  $("export").href = href;
  $("box-copy").dataset.url = href;
});
function fallbackCopy(text) {
  const ta = document.createElement("textarea");
  ta.value = text;
  ta.className = "sr-copy";
  ta.setAttribute("readonly", "");
  document.body.appendChild(ta);
  ta.select();
  let ok = false;
  try { ok = document.execCommand("copy"); } catch {}
  ta.remove();
  return ok;
}
function copyWithFeedback(btn, text, origLabel) {
  const flash = (label) => {
    clearTimeout(btn._copyTimer);
    btn.textContent = label;
    btn._copyTimer = setTimeout(() => { btn.textContent = origLabel; }, 1500);
  };
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(
      () => flash("Copied!"),
      () => flash(fallbackCopy(text) ? "Copied!" : "Copy failed")
    );
  } else {
    flash(fallbackCopy(text) ? "Copied!" : "Copy failed");
  }
}
$("box-copy").addEventListener("click", () => {
  const path = $("box-copy").dataset.url;
  if (!path) return;
  copyWithFeedback($("box-copy"), new URL(path, location.origin).href, "Copy API");
});
$("copy-link").addEventListener("click", () => {
  writeAddress(true);
  copyWithFeedback($("copy-link"), location.href, "Copy link");
});
$("fit-view").addEventListener("click", () => {
  const d = state.current;
  if (!d) return;
  if (d.view) map.fitBounds([[d.view[1], d.view[0]], [d.view[3], d.view[2]]], { animate: false });
  else map.setView([0, 0], 1, { animate: false });
});

// ---- Live Engine Inspector (/metrics + /healthz), "Prove it" warm+304 benchmark, and Morton Z-order inspector ----
function parsePromMetrics(text) {
  const out = {
    rss: null, version: "", cacheUsed: 0, cacheCap: 0, cacheEntries: 0, cacheHits: 0, cacheMisses: 0,
    chunkReads: 0, pngEncodes: 0, inline304: 0, conns: 0,
    wApi: 0, wCnt: 0, wExp: 0, qApi: 0, qCnt: 0, qExp: 0, corrupt: 0, mutated: 0,
  };
  for (const raw of text.split("\n")) {
    const ln = raw.trim();
    if (!ln || ln[0] === "#") continue;
    const sp = ln.lastIndexOf(" ");
    if (sp < 0) continue;
    const k = ln.slice(0, sp), v = Number(ln.slice(sp + 1));
    if (!Number.isFinite(v)) continue;
    if (k === "gpstiles_process_resident_bytes") out.rss = v;
    else if (k.startsWith("gpstiles_build_info{")) {
      const m = k.match(/version="([^"]+)"/);
      if (m) out.version = m[1];
    } else if (k === "gpstiles_cache_used_bytes") out.cacheUsed = v;
    else if (k === "gpstiles_cache_capacity_bytes") out.cacheCap = v;
    else if (k === "gpstiles_cache_entries") out.cacheEntries = v;
    else if (k === "gpstiles_cache_hits_total") out.cacheHits = v;
    else if (k === "gpstiles_cache_misses_total") out.cacheMisses = v;
    else if (k === "gpstiles_chunk_reads_total") out.chunkReads = v;
    else if (k === "gpstiles_png_encodes_total") out.pngEncodes = v;
    else if (k === "gpstiles_tile_304_inline_total") out.inline304 = v;
    else if (k === "gpstiles_connections_active") out.conns = v;
    else if (k === 'gpstiles_workers_busy{pool="api"}') out.wApi = v;
    else if (k === 'gpstiles_workers_busy{pool="count"}') out.wCnt = v;
    else if (k === 'gpstiles_workers_busy{pool="export"}') out.wExp = v;
    else if (k === 'gpstiles_queue_depth{queue="api"}') out.qApi = v;
    else if (k === 'gpstiles_queue_depth{queue="count"}') out.qCnt = v;
    else if (k === 'gpstiles_queue_depth{queue="export"}') out.qExp = v;
    else if (k.startsWith("gpstiles_dataset_corrupt{")) out.corrupt += v;
    else if (k.startsWith("gpstiles_dataset_mutated{")) out.mutated += v;
  }
  return out;
}

let engineTimer = null, engineInflight = false, engineReady = false;
function fetchMetricsSnapshot(signal = undefined) {
  return fetch("/metrics", { cache: "no-store", signal })
    .then((r) => (r.ok ? r.text() : Promise.reject(r.status)))
    .then(parsePromMetrics);
}
function applyEngineStats(hz, m) {
  const ok = hz && hz.status === "ok" && m.corrupt === 0 && m.mutated === 0;
  const dot = $("health-dot");
  dot.classList.toggle("ok", ok);
  dot.classList.toggle("bad", !ok);
  const hasRss = Number.isFinite(m.rss) && m.rss > 0;
  const hasV1 = state.datasets.some((d) => d.format !== 2);
  const rssTxt = hasRss ? fmtBytes(m.rss) : (ok ? "ok" : "degraded");
  $("rss-pill").textContent = ok ? (hasRss ? `${rssTxt} RAM` : "ok") : "degraded";
  $("engine-pill").title = hasV1
    ? "Toggle live Engine Inspector (RSS includes v1 .gpt mmap pages; auto-refreshes when open)"
    : "Toggle live Engine Inspector (pure pread heap + CLOCK cache RSS; auto-refreshes when open)";
  const totCache = m.cacheHits + m.cacheMisses;
  const hitPct = totCache > 0 ? `${((m.cacheHits / totCache) * 100).toFixed(1)}%` : "–";
  $("engine-summary").textContent = `${ok ? "ok" : "degraded"} · ${rssTxt}${totCache > 0 ? ` · ${hitPct} hit` : ""}`;
  const ver = m.version ? `v${m.version} · ` : "";
  $("eng-health").textContent = `${ver}${ok ? "ok" : "degraded"} · ${rssTxt}`;
  $("eng-cache").textContent = m.cacheCap > 0
    ? `${fmtBytes(m.cacheUsed)} / ${fmtBytes(m.cacheCap)} (${format(m.cacheEntries)})`
    : "disabled";
  $("eng-hit").textContent = totCache > 0 ? `${hitPct} (${format(m.cacheHits)} / ${format(totCache)})` : "–";
  $("eng-io").textContent = `${format(m.chunkReads)} rd · ${format(m.pngEncodes)} png`;
  $("eng-304").textContent = format(m.inline304);
  const qSum = m.qApi + m.qCnt + m.qExp;
  $("eng-workers").textContent = `${m.wApi}/${m.wCnt}/${m.wExp}${qSum > 0 ? ` (q:${qSum})` : ""}`;
}
function refreshEngine() {
  if (engineInflight || state.datasets.length === 0) return;
  engineInflight = true;
  Promise.all([
    fetch("/healthz", { cache: "no-store" }).then((r) => r.json().catch(() => ({ status: r.ok ? "ok" : "degraded" }))),
    fetchMetricsSnapshot(),
  ]).then(([hz, m]) => {
    engineReady = true;
    applyEngineStats(hz, m);
  }).catch(() => {
    if ($("engine-details").open) {
      $("health-dot").classList.remove("ok");
      $("health-dot").classList.add("bad");
      $("rss-pill").textContent = "offline";
      $("eng-health").textContent = "unreachable";
    }
  }).finally(() => { engineInflight = false; });
}
function syncEnginePolling() {
  clearInterval(engineTimer);
  engineTimer = null;
  const open = $("engine-details").open;
  $("engine-pill").setAttribute("aria-expanded", String(open));
  if (open) {
    refreshEngine();
    engineTimer = setInterval(() => {
      if (!document.hidden && !playing && !brushDrag && $("engine-details").open) refreshEngine();
    }, 2000);
  }
}
$("engine-details").addEventListener("toggle", syncEnginePolling);
$("engine-pill").addEventListener("click", () => {
  const det = $("engine-details");
  const isMobile = window.innerWidth <= 700;
  if (isMobile && !$("side").classList.contains("open")) {
    $("side").classList.add("open");
    $("panel-toggle").setAttribute("aria-expanded", "true");
    $("panel-toggle").textContent = "Close";
    det.open = true;
  } else {
    det.open = !det.open;
  }
  if (det.open) det.scrollIntoView({ block: "end" });
});

// One-click "Prove it" benchmark: runs warm reload + conditional If-None-Match (inline 304) passes on visible tiles.
let benchBusy = false, benchCtrl = null, benchGen = 0;
function cancelBench() {
  benchGen++;
  if (benchCtrl) { benchCtrl.abort(); benchCtrl = null; }
  benchBusy = false;
  $("bench-btn").disabled = false;
}
$("bench-btn").addEventListener("click", async () => {
  if (benchBusy || !state.current) return;
  const wasPlaying = playing;
  stopPlay(false);
  const ds = state.current, z = map.getZoom(), qstr = tileQueryString(z);
  const keys = tilesOnScreen();
  if (keys.length === 0) {
    if (wasPlaying) { countView(); askHover(); if (box && boxBounds) countBox(boxBounds, false); writeAddress(true); }
    return;
  }
  const paths = keys.map((k) => {
    const [tz, tx, ty] = k.split("/");
    return tilePathFor(ds, Number(tz), Number(tx), Number(ty), qstr);
  });
  const gen = ++benchGen;
  const ctrl = new AbortController();
  benchCtrl = ctrl;
  benchBusy = true;
  $("bench-btn").disabled = true;
  $("bench-out").hidden = false;
  $("bench-out").textContent = `Running 2 passes on ${paths.length} visible tiles…`;
  const checkFetch = (p, cacheMode) => fetch(p, { cache: cacheMode, signal: ctrl.signal }).then((r) => {
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    return r.arrayBuffer();
  });
  try {
    const m0 = await fetchMetricsSnapshot(ctrl.signal);
    const t0 = performance.now();
    await Promise.all(paths.map((p) => checkFetch(p, "reload")));
    const warmMs = performance.now() - t0;
    const m1 = await fetchMetricsSnapshot(ctrl.signal);
    const t1 = performance.now();
    await Promise.all(paths.map((p) => checkFetch(p, "no-cache")));
    const revalMs = performance.now() - t1;
    const m2 = await fetchMetricsSnapshot(ctrl.signal);
    if (gen !== benchGen || state.current !== ds) return;
    const d1Reads = Math.max(0, m1.chunkReads - m0.chunkReads);
    const d1Pngs = Math.max(0, m1.pngEncodes - m0.pngEncodes);
    const d2Inline = Math.max(0, m2.inline304 - m1.inline304);
    const d2Reads = Math.max(0, m2.chunkReads - m1.chunkReads);
    const d2Pngs = Math.max(0, m2.pngEncodes - m1.pngEncodes);
    const pass2 = ds.format !== 2
      ? `Revalidate  (${paths.length}t): ${fmtMs(revalMs)} · v1 .gpt (worker 304)`
      : d2Inline > 0
        ? `Inline 304  (${paths.length}t): ${fmtMs(revalMs)} · +${d2Inline} 304 · +${d2Reads} rd · +${d2Pngs} png`
        : `Revalidate  (${paths.length}t): ${fmtMs(revalMs)} · +0 inline 304 (cache bypassed?) · +${d2Reads} rd · +${d2Pngs} png`;
    $("bench-out").textContent =
      `Warm reload (${paths.length}t): ${fmtMs(warmMs)} · +${d1Reads} rd · +${d1Pngs} png\n` +
      `${pass2}\n` +
      `Server-wide /metrics deltas across visible tiles.`;
    $("bench-out").scrollIntoView({ block: "nearest" });
    refreshEngine();
  } catch (err) {
    if (gen !== benchGen || (err && err.name === "AbortError")) return;
    $("bench-out").textContent = `Benchmark failed (${err && err.message ? err.message : "/metrics unreachable"}).`;
  } finally {
    if (benchCtrl === ctrl) benchCtrl = null;
    if (gen === benchGen) {
      benchBusy = false;
      $("bench-btn").disabled = false;
      if (wasPlaying && state.current === ds) {
        countView();
        askHover();
        if (box && boxBounds) countBox(boxBounds, false);
        writeAddress(true);
      }
    }
  }
});

// Pure BigInt 64-bit Morton Z-order interleave matching src/geo.c:geo_code(x, y).
function part1By1(n) {
  let x = BigInt(n >>> 0);
  x = (x | (x << 16n)) & 0x0000FFFF0000FFFFn;
  x = (x | (x << 8n)) & 0x00FF00FF00FF00FFn;
  x = (x | (x << 4n)) & 0x0F0F0F0F0F0F0F0Fn;
  x = (x | (x << 2n)) & 0x3333333333333333n;
  x = (x | (x << 1n)) & 0x5555555555555555n;
  return x;
}
function mortonRangeForTile(z, tx, ty) {
  const shift = BigInt(32 - z);
  const x0 = BigInt(tx) << shift, y0 = BigInt(ty) << shift;
  const lo = part1By1(Number(x0)) | (part1By1(Number(y0)) << 1n);
  const spanBits = BigInt(2 * (32 - z));
  const hi = spanBits >= 64n ? 0xFFFFFFFFFFFFFFFFn : lo | ((1n << spanBits) - 1n);
  return [lo.toString(16).padStart(16, "0"), hi.toString(16).padStart(16, "0")];
}
let mortonKey = null;
function clearMortonInspector() {
  mortonKey = null;
  document.querySelectorAll("#map .heat-tile.morton-sel").forEach((el) => el.classList.remove("morton-sel"));
  $("morton-out").hidden = true;
}
function inspectTileAt(z, tx, ty) {
  const key = `${z}/${tx}/${ty}`;
  mortonKey = key;
  document.querySelectorAll("#map .heat-tile.morton-sel").forEach((el) => el.classList.remove("morton-sel"));
  const els = document.querySelectorAll(`#map .heat-tile[data-tile="${key}"]`);
  els.forEach((el) => el.classList.add("morton-sel"));
  const firstEl = els[0];
  const [lo, hi] = mortonRangeForTile(z, tx, ty);
  const pts = firstEl && firstEl.dataset.points !== undefined ? ` · ${format(Number(firstEl.dataset.points))} pts` : "";
  const out = $("morton-out");
  out.textContent = `Morton Z-order tile ${key}${pts}\nKey slice [0x${lo}, 0x${hi}]`;
  out.hidden = false;
}
function refreshMortonIfVisible(onlyKey = null) {
  if (!mortonKey || $("morton-out").hidden) return;
  if (onlyKey && onlyKey !== mortonKey) return;
  const [z, tx, ty] = mortonKey.split("/").map(Number);
  if ([z, tx, ty].every(Number.isFinite)) inspectTileAt(z, tx, ty);
}
map.on("click", (e) => {
  if (drawing || justDrewBox || !$("show-borders").checked) return;
  const z = map.getZoom(), n = 2 ** z;
  const pt = map.project(e.latlng, z).divideBy(256).floor();
  const tx = ((pt.x % n) + n) % n, ty = Math.min(Math.max(pt.y, 0), n - 1);
  inspectTileAt(z, tx, ty);
});
map.on("zoomend", () => { if (!switching) clearMortonInspector(); });

function updateStorageMeta(d) {
  const sm = $("storage-meta"), row = $("eng-storage-row"), val = $("eng-storage");
  if (d && d.storage && d.storage.bytes > 0) {
    const bpp = d.points > 0 ? ` (${(d.storage.bytes / d.points).toFixed(1)} B/pt)` : "";
    sm.textContent = `· ${fmtBytes(d.storage.bytes)}${bpp}`;
    val.textContent = `${fmtBytes(d.storage.bytes)} · ${format(d.storage.superblocks)} SBs · ${format(d.storage.pyramid_tiles)} pyr`;
    row.hidden = false;
  } else {
    sm.textContent = "";
    row.hidden = true;
  }
}

// Show a dataset: restore optional hash time/contrast/box BEFORE emitting URL/counts so first fetches match.
function show(dataset, view, hashTime = null, hashBox = null) {
  invalidateScrub();
  cancelBench();
  clearTimeout(hashTimer);
  hashTimer = null;
  state.current = dataset;
  $("export-time").checked = false;
  clearMortonInspector();
  $("bench-out").hidden = true;
  $("bench-btn").textContent = dataset.format === 2 ? "Prove it (warm + 304)" : "Prove it (v1 reload)";
  initTime(dataset, hashTime);
  clearBox(false);
  setDrawing(false);
  forgetHover();
  $("file").textContent = `${dataset.id}.${dataset.format === 2 ? "gpt2" : "gpt"}`;
  $("points").textContent = format(dataset.points);
  updateStorageMeta(dataset);
  for (const button of $("switch").children) button.classList.toggle("on", button.dataset.id === dataset.id);
  if (heat) map.removeLayer(heat);
  const still = { animate: false };
  switching = true;
  try {
    if (view) map.setView([view.lat, view.lon], view.zoom, still);
    else if (dataset.view) map.fitBounds([[dataset.view[1], dataset.view[0]], [dataset.view[3], dataset.view[2]]], still);
    else map.setView([0, 0], 1, still);
  } finally {
    switching = false;
  }
  heat = new Heat({ maxZoom: 24, maxNativeZoom: 24, tileSize: 256, zIndex: 2, className: "heat-layer" });
  heat.on("tileunload", (e) => e.tile.abort.abort());
  if ($("show-heat").checked) heat.addTo(map);
  state.committedWin = timeFilter();
  state.committedContrast = state.contrast;
  state.committedQ = tileQueryString(map.getZoom());
  if (hashBox) {
    const b = L.latLngBounds([[hashBox[1], hashBox[0]], [hashBox[3], hashBox[2]]]);
    box = L.rectangle(b, { color: "#4fd1b5", weight: 1, fillOpacity: 0.08, interactive: false }).addTo(map);
    boxBounds = b;
  }
  updateView();
  if (boxBounds) countBox(boxBounds, true);
  askHover();
  if (engineReady) refreshEngine();
}

// Parse `#id/z/lat/lon[?t0=S&t1=S][&contrast=1][&box=w,s,e,n]` safely (split on `?` before `/`).
function parseHash() {
  const raw = location.hash.slice(1);
  const qIdx = raw.indexOf("?");
  const pathPart = qIdx >= 0 ? raw.slice(0, qIdx) : raw;
  const queryPart = qIdx >= 0 ? raw.slice(qIdx + 1) : "";
  const [id, zoom, lat, lon] = pathPart.split("/");
  const z = Number(zoom), y = Number(lat), x = Number(lon);
  let view = null;
  if (zoom !== undefined && [z, y, x].every(Number.isFinite)) {
    const clamp = (v, low, high) => Math.min(Math.max(v, low), high);
    view = { zoom: clamp(Math.round(z), 0, 24), lat: clamp(y, -MAX_LAT, MAX_LAT), lon: ((x + 180) % 360 + 360) % 360 - 180 };
  }
  let hashTime = null, hashBox = null;
  if (queryPart) {
    const p = new URLSearchParams(queryPart);
    const t0s = p.getAll("t0"), t1s = p.getAll("t1"), cs = p.getAll("contrast"), bs = p.getAll("box");
    const isInt = (s) => /^-?(0|[1-9][0-9]*)$/.test(s);
    let hasWindow = false, t0 = 0, t1 = 0;
    if (t0s.length === 1 && t1s.length === 1 && isInt(t0s[0]) && isInt(t1s[0])) {
      t0 = Number(t0s[0]);
      t1 = Number(t1s[0]);
      if (Number.isSafeInteger(t0) && Number.isSafeInteger(t1) && t0 <= t1) hasWindow = true;
    }
    const contrast = cs.length === 1 && cs[0] === "1";
    if (hasWindow || contrast) hashTime = { hasWindow, t0, t1, contrast };
    if (bs.length === 1) {
      const rawParts = bs[0].split(",");
      const parts = rawParts.map(Number);
      if (rawParts.length === 4 && rawParts.every((s) => s.trim() !== "") && parts.every(Number.isFinite) &&
          parts[0] >= -180 && parts[2] <= 180 && parts[0] <= parts[2] &&
          parts[1] >= -MAX_LAT && parts[3] <= MAX_LAT && parts[1] <= parts[3]) {
        hashBox = parts;
      }
    }
  }
  return { id, view, hashTime, hashBox };
}

function syncBaseLight() {
  const light = $("light-base").checked;
  const el = base.getContainer();
  if (el) el.classList.toggle("base-light", light);
  $("map").classList.toggle("heat-light", light);
}
$("show-heat").addEventListener("change", (e) => {
  if (e.target.checked) { heat.addTo(map); scheduleScrubFrame(); }
  else { invalidateScrub(); map.removeLayer(heat); if (playing) onPlayFrameCommitted(false); }
});
$("show-base").addEventListener("change", (e) => {
  if (e.target.checked) { base.addTo(map); syncBaseLight(); }
  else map.removeLayer(base);
});
$("light-base").addEventListener("change", syncBaseLight);
$("show-borders").addEventListener("change", (e) => {
  const on = e.target.checked;
  document.querySelectorAll("#map .heat-tile").forEach((t) => t.classList.toggle("tile-border", on));
  if (on && state.current) {
    const z = map.getZoom(), n = 2 ** z;
    const pt = map.project(map.getCenter(), z).divideBy(256).floor();
    inspectTileAt(z, ((pt.x % n) + n) % n, Math.min(Math.max(pt.y, 0), n - 1));
  } else {
    clearMortonInspector();
  }
});
$("panel-toggle").addEventListener("click", () => {
  const open = $("side").classList.toggle("open");
  $("panel-toggle").setAttribute("aria-expanded", String(open));
  $("panel-toggle").textContent = open ? "Close" : "Panel";
  if (!open) $("engine-details").open = false;
  if (open && state.time) drawSparkline();
});
window.addEventListener("resize", () => { if (state.time) drawSparkline(); });
window.addEventListener("hashchange", () => {
  const wanted = parseHash(), dataset = state.datasets.find((d) => d.id === wanted.id);
  if (dataset) show(dataset, wanted.view, wanted.hashTime, wanted.hashBox);
});

function start(datasets) {
  state.datasets = datasets;
  for (const d of datasets) {
    const button = document.createElement("button");
    button.dataset.id = d.id;
    button.textContent = d.id;
    if (d.time) button.classList.add("has-time");
    const sz = d.storage && d.storage.bytes ? ` · ${fmtBytes(d.storage.bytes)}` : "";
    const tm = d.time ? " · timed" : "";
    button.title = `${format(d.points)} points${sz}${tm}`;
    button.addEventListener("click", () => show(state.datasets.find((x) => x.id === d.id) || d, null, null, null));
    $("switch").append(button);
  }
  const wanted = parseHash();
  const first = datasets.find((d) => d.id === wanted.id) || datasets[0];
  if (!first) { showError("No datasets loaded."); return; }
  const same = first.id === wanted.id;
  show(first, same ? wanted.view : null, same ? wanted.hashTime : null, same ? wanted.hashBox : null);
  refreshEngine();
}
fetch("/api/datasets").then((r) => (r.ok ? r.json() : Promise.reject(new Error(`the server answered ${r.status}`))))
  .then(({ datasets }) => start(datasets), (error) => showError(`Can't load the dataset list: ${error.message}`));

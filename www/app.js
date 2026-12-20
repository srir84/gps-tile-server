// app.js: the map page (www/index.html): datasets, double-buffered heat tiles, sparkline brush + play/pause,
// window-width contrast, hover counts, the box tool, CSV export, and URL hash state (Steps 6-28).
"use strict";
const state = {
  datasets: [], current: null, time: null, contrast: false, hist: null,
  committedQ: "", committedWin: null, committedContrast: false,
};
const MAX_LAT = 85.05112877980659; // Web Mercator's edge (DESIGN §9.4)
const $ = (id) => document.getElementById(id);
const format = (n) => n.toLocaleString("en-US");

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
    if ($("show-borders").checked) tile.classList.add("tile-border");
    tile.abort = new AbortController();
    const t0 = performance.now();
    fetch(path, { signal: tile.abort.signal }).then(async (response) => {
      const points = Number(response.headers.get("X-Points") || 0);
      const elapsed = performance.now() - t0;
      logRequest(response.status, path, `${format(points)} pts`);
      if (response.ok) updateLatency(elapsed);
      $("error").style.display = "none";
      if (!response.ok) throw new Error(`${response.status}`);
      maybeRefreshVersion(ds, response);
      const url = URL.createObjectURL(await response.blob());
      image.onload = () => {
        URL.revokeObjectURL(url);
        if (!tile.dataset.q) tile.dataset.q = qstr;
        done(null, tile);
      };
      image.onerror = () => { URL.revokeObjectURL(url); done(new Error(`not an image: ${path}`), tile); };
      image.src = url;
    }).catch((error) => {
      if (error.name !== "AbortError" && error instanceof TypeError) {
        logRequest("ERR", path, "failed");
        showError("Tile requests fail: is the server running?");
      }
      done(error, tile);
    });
    return tile;
  },
});
let heat = null;

function updateLatency(ms) {
  const el = $("latency");
  if (!el || !Number.isFinite(ms)) return;
  el.textContent = ms < 10 ? `${ms.toFixed(1)} ms` : `${Math.round(ms)} ms`;
}

// One row of "Tile requests": pure DOM + textContent (strict CSP safe, zero innerHTML).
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

// URL hash persistence (#id/z/lat/lon[?t0=S&t1=S][&contrast=1]): throttled during drag/play, pixel-exact precision.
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
  const need = tiles.filter((t) => t.el.dataset.q !== qstr);
  if (need.length === 0) {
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
  try {
    let totalPts = 0, staleVersion = false;
    const fetched = await Promise.all([...byPath.entries()].map(async ([path, els]) => {
      const resp = await fetch(path, { signal: ctrl.signal });
      if (!resp.ok) {
        const err = new Error(`${resp.status}`);
        err.httpStatus = resp.status;
        throw err;
      }
      if (ds.v && !(resp.headers.get("Cache-Control") || "").includes("immutable")) staleVersion = true;
      totalPts += Number(resp.headers.get("X-Points") || 0);
      const blob = await resp.blob();
      const imgs = await Promise.all(els.map(() => decodeBlobToImage(blob)));
      return { path, els, imgs };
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
        if (playing) writeAddress(false);
        const now = performance.now();
        updateLatency(readyMs);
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

// Time filter, sparkline histogram, brush scrubbing, and Play/Pause.
let timeTimer = null, boxDirty = false, countsDirty = false, playing = false, playWidth = 0, playStep = 1, playRaf = 0;
let histCtrl = null, histAsked = 0;

function formatUtc(sec) {
  if (!Number.isFinite(sec)) return "–";
  try {
    const d = new Date(sec * 1000);
    if (Number.isNaN(d.getTime())) return `${sec}s`;
    return d.toISOString().replace("T", " ").replace(".000Z", "Z");
  } catch { return `${sec}s`; }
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
function drawSparkline() {
  const canvas = $("time-spark"), h = state.hist, t = state.time;
  if (!canvas) return;
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  const cssW = canvas.clientWidth || 232, cssH = canvas.clientHeight || 54;
  const w = Math.max(1, Math.round(cssW * dpr)), ht = Math.max(1, Math.round(cssH * dpr));
  if (canvas.width !== w || canvas.height !== ht) { canvas.width = w; canvas.height = ht; }
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  ctx.clearRect(0, 0, w, ht);
  if (!h || !t || !h.counts || h.counts.length === 0) return;
  const activeCount = Math.min(h.counts.length, h.active_bins || h.counts.length);
  const totalBuckets = h.max_bucket + 1;
  // Rate-normalize each bar (count / buckets_in_bin) so a partial last bin never looks artificially low.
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
  ctx.fillStyle = "rgba(79, 209, 181, 0.72)";
  for (let i = 0; i < activeCount; i++) {
    if (rates[i] <= 0) continue;
    const b0 = i * h.bin_buckets, b1 = Math.min(h.max_bucket, (i + 1) * h.bin_buckets - 1);
    const x0 = (b0 / totalBuckets) * w;
    const x1 = ((b1 + 1) / totalBuckets) * w;
    const bh = Math.max(dpr, (rates[i] / maxRate) * usable);
    ctx.fillRect(x0, ht - bh, Math.max(dpr, x1 - x0 - (x1 - x0 > 2 * dpr ? 0.5 * dpr : 0)), bh);
  }
}
function loadHistogram() {
  if (histCtrl) { histCtrl.abort(); histCtrl = null; }
  if (!state.current || !state.time) { state.hist = null; drawSparkline(); return; }
  const boxes = viewBoxes(), id = state.current.id, ask = ++histAsked;
  if (boxes.length === 0) { state.hist = null; drawSparkline(); return; }
  const ctrl = new AbortController();
  histCtrl = ctrl;
  Promise.all(boxes.map((bbox) =>
    fetch(`/api/datasets/${id}/histogram?bbox=${bbox}&bins=128`, { signal: ctrl.signal })
      .then((r) => (r.ok ? r.json() : Promise.reject(r.status)))
  )).then((parts) => {
    if (ask !== histAsked) return;
    const merged = { ...parts[0], counts: parts[0].counts.slice() };
    for (let p = 1; p < parts.length; p++) {
      merged.total += parts[p].total;
      for (let i = 0; i < merged.counts.length; i++) merged.counts[i] += parts[p].counts[i] || 0;
    }
    state.hist = merged;
    drawSparkline();
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === histAsked) { state.hist = null; drawSparkline(); }
  });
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
    if (boxDirty && box && boxBounds) countBox(boxBounds);
    return;
  }
  state.time.appliedFrom = state.time.fromIdx;
  state.time.appliedTo = state.time.toIdx;
  state.time.appliedContrast = state.contrast;
  if (changed) scheduleScrubFrame();
  countView();
  askHover();
  if (box && boxBounds) countBox(boxBounds);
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
    if (box && boxBounds) countBox(boxBounds);
    writeAddress(false);
  }, 150);
}
function stopPlay(refresh = true) {
  if (!playing) return;
  playing = false;
  cancelAnimationFrame(playRaf);
  playRaf = 0;
  syncTimeUI();
  if (refresh && state.current) {
    countView();
    askHover();
    if (box && boxBounds) countBox(boxBounds);
    writeAddress(true);
  }
}
function advancePlayWindow() {
  const t = state.time;
  if (!playing || !t) return;
  if (t.toIdx >= t.maxBucket) { stopPlay(true); return; }
  const nextTo = Math.min(t.maxBucket, t.toIdx + playStep);
  t.toIdx = nextTo;
  t.fromIdx = Math.max(0, nextTo - playWidth);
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
  if (state.time.toIdx >= state.time.maxBucket) { stopPlay(true); return; }
  cancelAnimationFrame(playRaf);
  playRaf = 0;
  if (alreadyOnVsync) {
    // Already aligned to the vsync that just swapped: start preparing the next frame immediately for true 60 fps!
    advancePlayWindow();
  } else {
    playRaf = requestAnimationFrame(() => { playRaf = 0; advancePlayWindow(); });
  }
}

function initTime(dataset, hashTime = null) {
  stopPlay(false);
  brushDrag = null;
  clearTimeout(timeTimer);
  timeTimer = null;
  state.hist = null;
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
    // Apply exact server bucket rule: lo = ceil((t0 - min)/step), hi = floor((t1 - min)/step).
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
  $("time-meta").textContent = `${format(maxBucket + 1)} bucket${maxBucket === 0 ? "" : "s"} · ${formatStep(step)} step`;
  $("time-section").hidden = false;
  syncTimeUI();
  drawSparkline();
}
function clampBucket(value) {
  const n = Math.round(Number(value));
  if (!Number.isFinite(n) || !state.time) return 0;
  return Math.min(Math.max(n, 0), state.time.maxBucket);
}

// Sparkline pointer brush (create new brush or drag existing window preserving width).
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
  if (!brushDrag || !t) return;
  const b = sparkBucketAt(e.clientX);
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

// Count helpers with independent AbortControllers per slot (view, hover, box) so stale counts cancel cleanly.
function countBoxes(boxes, tq = timeQuery("&"), signal = undefined) {
  const id = state.current.id;
  return Promise.all(boxes.map((bbox) => fetch(`/api/datasets/${id}/count?bbox=${bbox}${tq}`, { signal })
    .then((r) => (r.ok ? r.json() : Promise.reject(r.status))).then((answer) => answer.count)))
    .then((counts) => counts.reduce((a, b) => a + b, 0));
}

let viewAsked = 0, viewCtrl = null;
function countView() {
  countsDirty = false;
  if (viewCtrl) { viewCtrl.abort(); viewCtrl = null; }
  const ask = ++viewAsked, ctrl = new AbortController();
  viewCtrl = ctrl;
  countBoxes(viewBoxes(), timeQuery("&"), ctrl.signal)
    .then((n) => { if (ask === viewAsked) $("in-view").textContent = format(n); })
    .catch((e) => {
      if (e && e.name === "AbortError") return;
      if (ask === viewAsked) $("in-view").textContent = "–";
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
      .then((n) => { if (ask === hoverAsked) $("hover").textContent = `${format(n)} point${n === 1 ? "" : "s"}`; })
      .catch((e) => {
        if (e && e.name === "AbortError") return;
        if (ask === hoverAsked) $("hover").textContent = "–";
      });
  }, 100);
}
let switching = false;
map.on("mousemove", (event) => { mouseAt = event.containerPoint; askHover(); });
map.on("mouseout", () => { mouseAt = null; forgetHover(); });
map.on("movestart", () => { moving = true; invalidateScrub(); forgetHover(); });
map.on("moveend", () => { moving = false; if (switching) return; updateView(); scheduleScrubFrame(); askHover(); });

// Box tool & CSV export.
let drawing = false, corner = null, box = null, boxBounds = null, pressedAt = null;
let boxAsked = 0, boxCtrl = null, lastExport = null, copyTimer = null;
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
  clearTimeout(copyTimer);
  boxAsked++;
  boxDirty = false;
  lastExport = null;
  if (box) map.removeLayer(box);
  box = null;
  boxBounds = null;
  $("box-count").textContent = "";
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
  if ((e.code === "Space" || e.key === " ") && !e.metaKey && !e.ctrlKey && !e.altKey) {
    if (e.repeat) return;
    const tag = document.activeElement && document.activeElement.tagName;
    if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || tag === "BUTTON" || tag === "A") return;
    if (state.time && state.time.maxBucket > 0) {
      e.preventDefault();
      if (playing) stopPlay(); else startPlay();
    }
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
window.addEventListener("mousemove", (e) => { if (drawing && corner) box.setBounds(L.latLngBounds(corner, map.mouseEventToLatLng(e))); });
window.addEventListener("mouseup", (e) => {
  if (!drawing || !corner) return;
  if (map.mouseEventToContainerPoint(e).distanceTo(pressedAt) < 3) { clearBox(true); corner = null; return; }
  const bounds = L.latLngBounds(corner, map.mouseEventToLatLng(e));
  setDrawing(false);
  box.setBounds(bounds);
  boxBounds = bounds;
  countBox(bounds);
  writeAddress(true);
});
function countBox(bounds) {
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
  countBoxes(boxes, tq, ctrl.signal)
    .then((n) => {
      if (ask !== boxAsked) return;
      $("box-count").textContent = `${format(n)} point${n === 1 ? "" : "s"}`;
      exportLink(id, boxes, n, tq);
    })
    .catch((status) => {
      if (status && status.name === "AbortError") return;
      if (ask === boxAsked) { $("export").hidden = true; $("box-copy").hidden = true; syncBoxActions(); $("box-count").textContent = `error ${status}`; }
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
  link.title = n > rows ? "At most 1,000,000 rows, in the file's order: the box's north-west part comes first. Draw smaller boxes for the rest." : "";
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
$("box-copy").addEventListener("click", () => {
  const path = $("box-copy").dataset.url;
  if (!path) return;
  const full = new URL(path, location.origin).href;
  const flash = (label) => {
    clearTimeout(copyTimer);
    $("box-copy").textContent = label;
    copyTimer = setTimeout(() => { $("box-copy").textContent = "Copy API"; }, 1500);
  };
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(full).then(
      () => flash("Copied!"),
      () => flash(fallbackCopy(full) ? "Copied!" : "Copy failed")
    );
  } else {
    flash(fallbackCopy(full) ? "Copied!" : "Copy failed");
  }
});

// Show a dataset: restore optional hash time/contrast/box BEFORE emitting URL/counts so first fetches match.
function show(dataset, view, hashTime = null, hashBox = null) {
  invalidateScrub();
  clearTimeout(hashTimer);
  hashTimer = null;
  state.current = dataset;
  $("export-time").checked = false;
  initTime(dataset, hashTime);
  clearBox(false);
  setDrawing(false);
  forgetHover();
  $("file").textContent = `${dataset.id}.${dataset.format === 2 ? "gpt2" : "gpt"}`;
  $("points").textContent = format(dataset.points);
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
  heat = new Heat({ maxZoom: 24, maxNativeZoom: 24, tileSize: 256, zIndex: 2 });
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
  if (boxBounds) countBox(boxBounds);
  askHover();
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
  const el = base.getContainer();
  if (el) el.classList.toggle("base-light", $("light-base").checked);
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
  document.querySelectorAll("#map .heat-tile").forEach((t) => t.classList.toggle("tile-border", e.target.checked));
});
$("panel-toggle").addEventListener("click", () => {
  const open = $("side").classList.toggle("open");
  $("panel-toggle").setAttribute("aria-expanded", String(open));
  $("panel-toggle").textContent = open ? "Close" : "Panel";
  if (open && state.time) drawSparkline();
});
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
    button.title = `${format(d.points)} points`;
    button.addEventListener("click", () => show(state.datasets.find((x) => x.id === d.id) || d, null, null, null));
    $("switch").append(button);
  }
  const wanted = parseHash();
  const first = datasets.find((d) => d.id === wanted.id) || datasets[0];
  const same = first.id === wanted.id;
  show(first, same ? wanted.view : null, same ? wanted.hashTime : null, same ? wanted.hashBox : null);
}
fetch("/api/datasets").then((r) => (r.ok ? r.json() : Promise.reject(new Error(`the server answered ${r.status}`))))
  .then(({ datasets }) => start(datasets), (error) => showError(`Can't load the dataset list: ${error.message}`));

// app.js: gpstiles v2.3 map-first interactive analytics UI:
// human dataset cards, auto-discovered Hotspots & map rings, wide bottom Timeline Dock with Peak Finder,
// exact C diverging Time Diff (Compare A vs B), Area A vs Area B comparison, opacity & cursor tooltip,
// 60 fps double-buffered tile scrubbing, and collapsible Engine Inspector (/metrics + /healthz + Prove it).
"use strict";
if (performance && typeof performance.setResourceTimingBufferSize === "function") {
  try { performance.setResourceTimingBufferSize(2000); } catch {}
}

const state = {
  datasets: [], current: null, time: null, contrast: false, hist: null, boxHist: null,
  histMode: "shape", // "shape" (peak-normalized) | "abs" (shared absolute max)
  compare: null,     // null or { aFrom, aTo } (Window A; active brush is Window B)
  areaA: null,       // null or { bounds, boxes, rect, count, km2, dens }
  hotspots: [],      // last /hotspots response items
  peaks: [],         // top local maxima bins on current sparkline
  viewCount: null,   // last exact points-in-view integer
  heatOpacity: 0.9,
  committedQ: "", committedWin: null, committedContrast: false, committedCompare: null, tileError: false,
};
const MAX_LAT = 85.05112877980659; // Web Mercator's edge (DESIGN §9.4)
const $ = (id) => document.getElementById(id);
const format = (n) => n.toLocaleString("en-US");

function fmtCompact(n) {
  if (!Number.isFinite(n)) return "–";
  const a = Math.abs(n), s = n < 0 ? "-" : "";
  if (a >= 1e9) return `${s}${(a / 1e9).toFixed(2)}B`;
  if (a >= 1e6) return `${s}${(a / 1e6).toFixed(a >= 1e7 ? 1 : 2)}M`;
  if (a >= 1e3) return `${s}${(a / 1e3).toFixed(a >= 1e4 ? 0 : 1)}k`;
  return `${s}${Math.round(a)}`;
}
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
function fmtCoord(lat, lon, z = 6) {
  const ns = lat >= 0 ? "N" : "S", ew = lon >= 0 ? "E" : "W";
  const dec = z <= 7 ? 2 : z <= 11 ? 3 : z <= 15 ? 4 : 5;
  return `${Math.abs(lat).toFixed(dec)}°${ns}, ${Math.abs(lon).toFixed(dec)}°${ew}`;
}

// Friendly human titles & short button labels for known datasets + clean automatic humanizer for custom files.
const DATASET_CATALOG = {
  "ais-2023-timed": { title: "US Ships (AIS)", btn: "AIS 2023", unit: "ship positions (2023)" },
  "ais-2023": { title: "US Ships (AIS)", btn: "AIS 2023", unit: "ship positions (2023)" },
  "nyc-taxi-timed": { title: "NYC Taxis (2009–2011)", btn: "NYC Taxi", unit: "taxi pickups & dropoffs" },
  "nyc-taxi": { title: "NYC Taxis (2009–2011)", btn: "NYC Taxi", unit: "taxi pickups & dropoffs" },
  "opensky-2022-06-27-timed": { title: "Global Flights (OpenSky)", btn: "OpenSky", unit: "aircraft positions" },
  "opensky-2022-06-27": { title: "Global Flights (OpenSky)", btn: "OpenSky", unit: "aircraft positions" },
  "tdrive-timed": { title: "Beijing Taxis (T-Drive)", btn: "T-Drive", unit: "taxi GPS pings" },
  "tdrive": { title: "Beijing Taxis (T-Drive)", btn: "T-Drive", unit: "taxi GPS pings" },
  "earthquakes-timed": { title: "Global Earthquakes", btn: "Quakes", unit: "earthquakes since 1900" },
  "earthquakes": { title: "Global Earthquakes", btn: "Quakes", unit: "earthquakes since 1900" },
  "osm-gps": { title: "OpenStreetMap GPS", btn: "OSM 2.7B", unit: "public GPS trace points" },
  "porto": { title: "Porto Taxis", btn: "Porto", unit: "taxi trajectory points" },
  "geolife": { title: "GeoLife Trajectories", btn: "GeoLife", unit: "GPS trajectory points" },
  "uber-nyc-2014": { title: "Uber NYC (2014)", btn: "Uber NYC", unit: "Uber pickups" },
  "demo": { title: "Global Flights Demo", btn: "Demo", unit: "synthetic flight points" },
};
function datasetDisplay(d) {
  if (!d) return { title: "gpstiles", btn: "", unit: "GPS points" };
  if (DATASET_CATALOG[d.id]) return DATASET_CATALOG[d.id];
  const clean = d.id.replace(/[-_]+/g, " ").replace(/\btimed\b/i, "").trim();
  const title = clean ? clean.replace(/\b\w/g, (c) => c.toUpperCase()) : d.id;
  return { title, btn: d.id, unit: "GPS points" };
}

// Parse W3C Server-Timing header emitted by src/server.c.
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
let base = null; // the base map: none until /api/datasets names it
const ringLayer = L.layerGroup().addTo(map);

// Tile URL builder: deterministic default order (?t0=&t1=&max=&v=); diff adds &t0b=&t1b= right after t1.
function compareWindowA(cmp = state.compare) {
  const t = state.time;
  if (!t || !cmp) return null;
  return { t0: t.min + cmp.aFrom * t.step, t1: t.min + cmp.aTo * t.step, fromIdx: cmp.aFrom, toIdx: cmp.aTo };
}
function compareWindowB(cmp = state.compare, t = state.time) {
  if (!t || !cmp) return null;
  return { t0: t.min + t.fromIdx * t.step, t1: t.min + t.toIdx * t.step, fromIdx: t.fromIdx, toIdx: t.toIdx };
}
function effectiveMaxForZoom(z, win = timeFilter(), contrastOn = state.contrast, ds = state.current, cmp = state.compare) {
  if (!ds) return null;
  const rawMax = ds.max_pixel[Math.min(z, 24)] || 1;
  if (cmp) {
    const t = state.time;
    if (!t || !t.maxBucket || !Number.isSafeInteger(rawMax)) return null;
    const span = t.maxBucket + 1;
    const bFrom = win ? win.fromIdx : t.fromIdx, bTo = win ? win.toIdx : t.toIdx;
    const width = Math.max(bTo - bFrom + 1, cmp.aTo - cmp.aFrom + 1);
    const scaled = Math.max(1, Math.round((rawMax * width) / span));
    return scaled !== rawMax ? scaled : null;
  }
  if (!contrastOn || !win || !win.maxBucket || !Number.isSafeInteger(rawMax)) return null;
  const span = win.maxBucket + 1;
  const width = win.toIdx - win.fromIdx + 1;
  if (width >= span) return null;
  const scaled = Math.max(1, Math.round((rawMax * width) / span));
  return scaled !== rawMax ? scaled : null;
}
function tileQueryString(z, win = timeFilter(), contrastOn = state.contrast, ds = state.current, maxOv = undefined, cmp = state.compare) {
  const parts = [];
  if (cmp && state.time) {
    const wa = compareWindowA(cmp);
    const b0 = win ? win.t0 : state.time.min + state.time.fromIdx * state.time.step;
    const b1 = win ? win.t1 : state.time.min + state.time.toIdx * state.time.step;
    parts.push(`t0=${wa.t0}`, `t1=${wa.t1}`, `t0b=${b0}`, `t1b=${b1}`);
  } else if (win) {
    parts.push(`t0=${win.t0}`, `t1=${win.t1}`);
  }
  const effMax = maxOv !== undefined ? maxOv : effectiveMaxForZoom(z, win, contrastOn, ds, cmp);
  if (effMax !== null) parts.push(`max=${effMax}`);
  if (ds && ds.v) parts.push(`v=${ds.v}`);
  return parts.length ? `?${parts.join("&")}` : "";
}
function tilePathFor(ds, z, x, y, qstr) {
  return `/tiles/${ds.id}/${z}/${x}/${y}.png${qstr}`;
}
function updateLegend(z, maxOv = undefined, ds = state.current, cmp = state.committedCompare) {
  if (!ds) return;
  const rawMax = ds.max_pixel[Math.min(z, 24)] || 1;
  const effMax = maxOv !== undefined ? maxOv : effectiveMaxForZoom(z, timeFilter(), state.contrast, ds, cmp);
  const max = effMax || rawMax;
  const diffOn = !!cmp;
  document.body.classList.toggle("compare-map", diffOn);
  $("legend-bar").classList.toggle("diff-bar", diffOn);
  $("legend-title").textContent = diffOn ? "CHANGE (B − A PER PIXEL)" : "POINTS PER PIXEL";
  $("legend-note").textContent = diffOn
    ? "Blue = fewer · transparent = unchanged · Red/Yellow = surge."
    : "Log scale · identical across all tiles at this zoom.";
  if (diffOn) {
    $("legend-min").textContent = `-${fmtCompact(max)}`;
    $("legend-mid").textContent = "0";
    $("legend-max").textContent = `+${fmtCompact(max)}`;
  } else {
    $("legend-min").textContent = "1";
    $("legend-mid").textContent = max >= 100 ? format(Math.round(Math.sqrt(max))) : "";
    $("legend-max").textContent = format(max);
  }
}

// Counts and histograms ask for the version the page shows, so two numbers side by side are never from different data.
const pinned = (ds) => (ds.v ? `&snapshot=${ds.v}` : "");
// The data changed if such a request is refused (409), or a tile asked with its `v` comes back without "immutable".
// Then /api/datasets is read again, now and then at most, and everything is counted and drawn anew.
let metaRefreshInflight = false, lastMetaRefreshAt = -5000, lastMetaRefreshV = "", metaTimer = null;
function maybeRefreshVersion(ds, resp) {
  const moved = resp.status === 409;
  if (!ds || !ds.v || (moved && ds !== state.current)) return;
  if (!moved && (resp.headers.get("Cache-Control") || "").includes("immutable")) return;
  const now = performance.now(), wait = lastMetaRefreshAt + (moved ? 500 : lastMetaRefreshV === ds.v ? 5000 : 0) - now;
  const again = (ms) => { // after a 409 nothing else would count again
    if (!moved) return;
    clearTimeout(metaTimer);
    metaTimer = setTimeout(maybeRefreshVersion, ms, ds, resp);
  };
  if (metaRefreshInflight || wait > 0) { again(Math.max(wait, 200)); return; }
  metaRefreshInflight = true;
  lastMetaRefreshAt = now;
  lastMetaRefreshV = ds.v;
  fetch("/api/datasets").then((r) => r.json()).then((doc) => {
    state.datasets = doc.datasets;
    const fresh = state.current && doc.datasets.find((d) => d.id === state.current.id);
    if (fresh && (moved || fresh.v !== state.current.v)) {
      const curWin = timeFilter();
      let curHash = null;
      if (state.compare && state.time) {
        const wa = compareWindowA(), wb = compareWindowB();
        curHash = { hasDiff: true, hasWindow: true, t0: wa.t0, t1: wa.t1, t0b: wb.t0, t1b: wb.t1, contrast: state.contrast };
      } else if (curWin || state.contrast) {
        curHash = { hasWindow: !!curWin, t0: curWin ? curWin.t0 : 0, t1: curWin ? curWin.t1 : 0, contrast: state.contrast };
      }
      invalidateScrub();
      state.current = fresh;
      state.viewCount = null;
      $("points").textContent = format(fresh.points);
      updateStorageMeta(fresh);
      initTime(fresh, curHash);
      updateView(true);
      if (box && boxBounds) countBox(boxBounds, true);
      if (state.areaA) refreshAreaA();
      askHover();
      scheduleScrubFrame();
    }
  }).catch(() => again(2000)).finally(() => { metaRefreshInflight = false; });
}
// Whether `answers`, which shall make one picture or one list, are of two versions. Then they are asked for `again`, by when the new
// version is known. Only once for each version, though: a proxy may have changed the header that tells them apart.
const mixedIn = {};
function areMixed(what, ds, answers, again) {
  const others = ds.v ? answers.filter((r) => !(r.headers.get("Cache-Control") || "").includes("immutable")) : [];
  if (others.length > 0) maybeRefreshVersion(ds, others[0]);
  if (others.length === 0 || others.length === answers.length || mixedIn[what] === ds) return false;
  mixedIn[what] = ds;
  setTimeout(again, 300);
  return true;
}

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

// Detect whether a completed fetch was served from the browser HTTP cache (O(1) resource timing check).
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
      if (fromCache) updateLatency(elapsed, "Last tile", "cache");
      else if (st) { recordServerTiming(st); updateLatency(st.durMs, "Last tile", "srv"); }
      else updateLatency(elapsed, "Last tile", "");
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

// One row of "Tile requests": pure DOM + textContent (strict CSP safe, exact text preserved for tests).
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

// URL hash persistence (#id/z/lat/lon[?t0=S&t1=S][&contrast=1][&box=w,s,e,n | &poly=lon,lat,...]).
let hashTimer = null, lastHashAt = 0;
function buildAddress() {
  if (!state.current) return "";
  const z = map.getZoom(), center = map.getCenter().wrap();
  const digits = Math.max(9, Math.ceil(Math.log10((256 * 2 ** z) / 36)) + 4);
  let addr = `#${state.current.id}/${z}/${center.lat.toFixed(digits)}/${center.lng.toFixed(digits)}`;
  const f = playing ? state.committedWin : timeFilter();
  const contrastOn = playing ? state.committedContrast : state.contrast;
  const q = [];
  if (state.compare && state.time) {
    const wa = compareWindowA(), wb = compareWindowB();
    q.push(`t0=${wa.t0}`, `t1=${wa.t1}`, `t0b=${wb.t0}`, `t1b=${wb.t1}`);
  } else if (f) {
    q.push(`t0=${f.t0}`, `t1=${f.t1}`);
  }
  if (state.time && contrastOn) q.push("contrast=1");
  if (boxBounds) {
    const bb = boxesOf(boxBounds);
    if (bb.length === 1) q.push(bb[0].replace("bbox", "box"));
  }
  if (q.length) addr += `?${q.join("&")}`;
  return addr;
}
function commitAddress() {
  clearTimeout(hashTimer);
  hashTimer = null;
  const addr = buildAddress();
  if (!addr) return;
  lastHashAt = performance.now();
  history.replaceState(null, "", addr);
}
function writeAddress(immediate = true) {
  if (!state.current) return;
  if (immediate && !playing && !brushDrag) { commitAddress(); return; }
  const now = performance.now();
  if (now - lastHashAt >= 200) { commitAddress(); return; }
  if (!hashTimer) hashTimer = setTimeout(commitAddress, 200 - (now - lastHashAt));
}

function updateView(immediateHotspots = false) {
  const z = map.getZoom();
  $("zoom").textContent = String(z);
  $("pixel").textContent = pixelSize();
  $("tiles").textContent = String(tilesOnScreen().length);
  updateLegend(z, undefined, state.current, state.committedCompare);
  countView();
  loadHistogram();
  scheduleHotspots(immediateHotspots);
  writeAddress(true);
}
function showError(message) {
  $("error").textContent = message;
  $("error").style.display = "block";
}
// Count API geometry (DESIGN §9.2): exact integer pixel-bounds & world-unit centers.
const WORLD = 2 ** 32;
const lonOfX = (x) => (x / WORLD) * 360 - 180;
const latOfY = (y) => (Math.atan(Math.sinh(Math.PI * (1 - (2 * y) / WORLD))) * 180) / Math.PI;
// An area as the server reads it: "bbox=w,s,e,n", or "poly=lon,lat,..." for a drawn polygon.
const bboxText = (w, s, e, n) => `bbox=${[w, s, e, n].map((v) => v.toFixed(9)).join(",")}`;
const unitBox = (x0, y0, x1, y1) => bboxText(lonOfX(x0 + 0.5), latOfY(y1 + 0.5), lonOfX(x1 + 0.5), latOfY(y0 + 0.5));
// The selected area is its Leaflet bounds; a polygon's also carry .poly, its corners as "lon,lat,...".
function boxAreaKm2(bounds) {
  const R = 6371.0088;
  if (bounds.poly) {
    // The map's straight edges on the sphere: R² ∮ sin(lat) dlon, with the exact mean of sin(lat) along each edge.
    const v = bounds.poly.split(",").map((t) => (t * Math.PI) / 180);
    let sum = 0;
    for (let i = 0; i < v.length; i += 2) {
      const j = (i + 2) % v.length, a = v[i + 1], b = v[j + 1], m = (a + b) / 2, h = Math.sin((b - a) / 2);
      sum += (v[j] - v[i]) * (h ? Math.log1p((2 * Math.sin(m) * h) / Math.cos(b)) / (2 * Math.atanh(h / Math.cos(m))) : Math.sin(a));
    }
    return R * R * Math.abs(sum);
  }
  const clampLat = (v) => Math.min(Math.max(v, -MAX_LAT), MAX_LAT);
  const s = (clampLat(bounds.getSouth()) * Math.PI) / 180;
  const n = (clampLat(bounds.getNorth()) * Math.PI) / 180;
  const dLon = Math.min(360, Math.abs(bounds.getEast() - bounds.getWest())) * (Math.PI / 180);
  return Math.max(0, R * R * dLon * Math.abs(Math.sin(n) - Math.sin(s)));
}
function fmtArea(km2) {
  if (km2 >= 1e6) return `${(km2 / 1e6).toFixed(2)}M km²`;
  if (km2 >= 100) return `${format(Math.round(km2))} km²`;
  if (km2 >= 1) return `${km2.toFixed(1)} km²`;
  return `${(km2 * 1e6).toFixed(0)} m²`;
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
  if (bounds.poly) return [`poly=${bounds.poly}`];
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

function fmtCompactSpan(t0, t1, step = 60) {
  const showSec = step > 0 && step < 60;
  const s0 = formatShortUtc(t0, showSec), s1 = formatShortUtc(t1, showSec);
  const timePart = (s) => showSec ? s.slice(11, 19) : s.slice(11, 16);
  if (s0.slice(0, 10) === s1.slice(0, 10)) return `${s0.slice(5, 10)} ${timePart(s0)}–${timePart(s1)}Z`;
  if (Math.abs(t1 - t0) < 7 * 86400) return `${s0.slice(5, 10)} ${timePart(s0)}→${s1.slice(5, 10)} ${timePart(s1)}Z`;
  if (s0.slice(0, 4) === s1.slice(0, 4)) return `${s0.slice(5, 10)}–${s1.slice(5, 10)}`;
  return `${s0.slice(0, 10)}–${s1.slice(0, 10)}`;
}
// Plain-English live finding sentence on the top-left card.
function updateInsightLine() {
  const el = $("insight-line"), d = state.current;
  if (!el || !d) return;
  if (state.tileError && Boolean(state.compare) !== Boolean(state.committedCompare)) {
    el.textContent = "Map tiles failed to load — showing previous layer.";
    el.title = "";
    el.classList.add("diff-on");
    el.hidden = false;
    return;
  }
  if (state.compare && state.time) {
    const wa = compareWindowA(), wb = compareWindowB(), step = state.time.step;
    el.textContent = `Compare A (${fmtCompactSpan(wa.t0, wa.t1, step)}) → B (${fmtCompactSpan(wb.t0, wb.t1, step)}) · Red = surge, Blue = drop`;
    el.title = `Window A: ${formatUtc(wa.t0)} → ${formatUtc(wa.t1)}\nWindow B: ${formatUtc(wb.t0)} → ${formatUtc(wb.t1)}`;
    el.classList.add("diff-on");
    el.hidden = false;
    return;
  }
  el.classList.remove("diff-on");
  el.title = "";
  const parts = [];
  if (Number.isFinite(state.viewCount)) {
    const pct = d.points > 0 ? Math.min(100, (state.viewCount / d.points) * 100) : 0;
    const pctStr = pct >= 1 ? `${Math.round(pct)}%` : `${pct.toFixed(1)}%`;
    parts.push(`${fmtCompact(state.viewCount)} in view (${pctStr})`);
  }
  if (state.peaks.length > 0) {
    const pk = state.peaks[0];
    parts.push(`Peak ${formatShortUtc(pk.t0, pk.showSec)}`);
  }
  if (parts.length === 0) { el.hidden = true; return; }
  el.textContent = parts.join(" · ");
  el.hidden = false;
}

// Double-buffered in-place 60 fps scrub engine (kept 100% free of hotspot/peak/UI allocations).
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
    state.committedCompare = state.compare ? { ...state.compare } : null;
    updateLegend(map.getZoom(), undefined, state.current, state.committedCompare);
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
  const cmp = state.compare ? { ...state.compare } : null;
  const maxOv = effectiveMaxForZoom(z, win, contrastOn, ds, cmp);
  const qstr = tileQueryString(z, win, contrastOn, ds, maxOv, cmp);
  const tiles = collectCurrentTiles(z);
  const need = tiles.filter((t) => t.el.dataset.q !== qstr && t.el.dataset.pendingQ !== qstr);
  const pendingSame = tiles.filter((t) => t.el.dataset.q !== qstr && t.el.dataset.pendingQ === qstr);
  if (need.length === 0) {
    if (pendingSame.length > 0) return;
    state.tileError = false;
    state.committedQ = qstr;
    state.committedWin = win;
    state.committedContrast = contrastOn;
    state.committedCompare = cmp;
    updateLegend(z, maxOv, ds, cmp);
    updateInsightLine();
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
    let totalPts = 0, lastSt = null, liveCount = 0;
    const answers = [];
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
      answers.push(resp);
      const pts = Number(resp.headers.get("X-Points") || 0);
      totalPts += pts;
      const st = checkCache ? parseServerTiming(resp.headers.get("Server-Timing")) : null;
      const blob = await resp.blob();
      if (checkCache) {
        if (!wasServedFromBrowserCache(absUrl, ft0, prevResN)) {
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
    if (areMixed("frame", ds, answers, scheduleScrubFrame)) return;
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
        state.tileError = false;
        state.committedQ = qstr;
        state.committedWin = win;
        state.committedContrast = contrastOn;
        state.committedCompare = cmp;
        updateLegend(z, maxOv, ds, cmp);
        updateInsightLine();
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
      state.tileError = true;
      updateLegend(z, undefined, ds, state.committedCompare);
      updateInsightLine();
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

// ---- Wide Timeline Dock: sparkline (256 bins), Peak Finder, Compare (Time Diff), brush & playback ----
let timeTimer = null, boxDirty = false, countsDirty = false;
let playing = false, playWidth = 0, playStep = 1, playRaf = 0, playTimer = 0, playLoop = false;
const PLAY_SPEEDS = [{ label: "Max", ms: 0 }, { label: "12fps", ms: 83 }, { label: "4fps", ms: 250 }];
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
  if (state.compare && state.time) {
    const wb = compareWindowB();
    return `${prefix}t0=${wb.t0}&t1=${wb.t1}`;
  }
  const f = timeFilter();
  return f ? `${prefix}t0=${f.t0}&t1=${f.t1}` : "";
}
function syncBrush() {
  const t = state.time, el = $("time-brush"), elA = $("time-brush-a");
  if (!t || !el) return;
  const span = t.maxBucket + 1;
  el.style.left = `${(t.fromIdx / span) * 100}%`;
  el.style.width = `${((t.toIdx - t.fromIdx + 1) / span) * 100}%`;
  if (elA) {
    if (state.compare) {
      elA.hidden = false;
      elA.style.left = `${(state.compare.aFrom / span) * 100}%`;
      elA.style.width = `${((state.compare.aTo - state.compare.aFrom + 1) / span) * 100}%`;
    } else {
      elA.hidden = true;
    }
  }
}
function defaultTimeMeta() {
  const t = state.time;
  if (!t) return "";
  if (state.peaks.length > 0) {
    const pk = state.peaks[0];
    return `Peak: ${formatShortUtc(pk.t0, pk.showSec)} (${fmtCompact(pk.count)} pts)${state.boxHist ? ` · ${state.histMode}` : ""}`;
  }
  return `${format(t.maxBucket + 1)} intervals · ${formatStep(t.step)} step`;
}
function syncTimeScope() {
  const el = $("time-scope"), hm = $("time-hist-mode");
  if (!el) return;
  const hasBox = !!state.boxHist;
  const all = !!(state.current && state.current.remote), seen = all ? "all points" : "viewport"; // see loadHistogram()
  el.textContent = (hasBox ? "BOX + " : "") + (all ? "ALL" : "VIEW");
  el.classList.toggle("box-scope", hasBox);
  el.title = hasBox
    ? (state.histMode === "shape" ? `Amber: box shape; Teal: ${seen} shape (each scaled to its own peak)`
      : `Amber: box count; Teal: ${seen} count (shared absolute scale)`)
    : all ? "Temporal distribution of all points" : "Temporal distribution for points currently in viewport";
  if (hm) {
    hm.hidden = !hasBox;
    hm.textContent = state.histMode === "shape" ? "Shape" : "Abs";
  }
  if (sparkHoverBin < 0 && state.time) $("time-meta").textContent = defaultTimeMeta();
}

// The slider's steps that bin i of a histogram covers, first and last. Bins have round edges, so the first can start before
// the slider does and the last can end after it.
function binSteps(h, i) {
  const from = (h.t_epoch - state.time.min) / h.t_step + i * h.bin_buckets;
  return [Math.max(0, from), Math.min(state.time.maxBucket, from + h.bin_buckets - 1)];
}
// Points per step. A bin after the slider's end has none: the data grew, and the page is about to learn its new times.
function binRate(h, i) {
  const [b0, b1] = binSteps(h, i);
  return b1 < b0 ? 0 : (h.counts[i] || 0) / (b1 - b0 + 1);
}
// Identify top 3 spatially separated true local maxima on the active histogram (plateau-aware, rate-normalized for partial bins).
function computePeaks(h) {
  if (!h || !h.counts || h.counts.length === 0 || !state.time) return [];
  const activeCount = Math.min(h.counts.length, h.active_bins || h.counts.length);
  const rates = [];
  for (let i = 0; i < activeCount; i++) {
    const [b0, b1] = binSteps(h, i);
    rates.push({ i, b0, b1, count: h.counts[i] || 0, rate: binRate(h, i) });
  }
  const cands = [];
  for (let i = 0; i < activeCount; ) {
    if (rates[i].rate <= 0) { i++; continue; }
    let j = i;
    while (j + 1 < activeCount && rates[j + 1].rate === rates[i].rate) j++;
    const leftOk = i === 0 || rates[i].rate > rates[i - 1].rate;
    const rightOk = j === activeCount - 1 || rates[j].rate > rates[j + 1].rate;
    const strictlyHigherThanNeighbor = (i > 0 && rates[i].rate > rates[i - 1].rate) || (j < activeCount - 1 && rates[j].rate > rates[j + 1].rate);
    if (leftOk && rightOk && (strictlyHigherThanNeighbor || activeCount === 1)) {
      cands.push(rates[Math.floor((i + j) / 2)]);
    }
    i = j + 1;
  }
  if (cands.length === 0) {
    let best = null;
    for (const r of rates) if (r.rate > 0 && (!best || r.rate > best.rate)) best = r;
    if (best) cands.push(best);
  }
  cands.sort((a, b) => b.rate - a.rate || a.i - b.i);
  const used = new Uint8Array(activeCount);
  const sep = Math.max(2, Math.floor(activeCount / 10));
  const out = [];
  const showSec = h.bin_buckets * h.t_step < 60;
  for (const c of cands) {
    if (out.length >= 3) break;
    if (used[c.i]) continue;
    for (let j = Math.max(0, c.i - sep); j <= Math.min(activeCount - 1, c.i + sep); j++) used[j] = 1;
    out.push({
      bin: c.i, b0: c.b0, b1: c.b1, count: c.count,
      t0: state.time.min + c.b0 * h.t_step, t1: state.time.min + (c.b1 + 1) * h.t_step, showSec,
    });
  }
  return out;
}
function refreshPeaks() {
  const active = state.boxHist || state.hist;
  state.peaks = computePeaks(active);
  const btn = $("time-peak");
  if (btn) btn.disabled = !state.time || state.time.maxBucket === 0 || state.peaks.length === 0;
  if (sparkHoverBin < 0 && state.time) $("time-meta").textContent = defaultTimeMeta();
  updateInsightLine();
}

function histRates(h) {
  const activeCount = Math.min(h.counts.length, h.active_bins || h.counts.length);
  const rates = new Float64Array(activeCount);
  let maxRate = 0;
  for (let i = 0; i < activeCount; i++) {
    const r = binRate(h, i);
    rates[i] = r;
    if (r > maxRate) maxRate = r;
  }
  return { activeCount, rates, maxRate };
}
function drawHistBars(ctx, h, w, ht, dpr, fillStyle, sharedMax = 0) {
  if (!h || !h.counts || h.counts.length === 0) return;
  const { activeCount, rates, maxRate } = histRates(h);
  const denom = sharedMax > 0 ? sharedMax : maxRate;
  if (denom <= 0) return;
  const totalBuckets = state.time.maxBucket + 1;
  const padTop = Math.round(7 * dpr), usable = Math.max(1, ht - padTop);
  ctx.fillStyle = fillStyle;
  for (let i = 0; i < activeCount; i++) {
    if (rates[i] <= 0) continue;
    const [b0, b1] = binSteps(h, i);
    const x0 = (b0 / totalBuckets) * w, x1 = ((b1 + 1) / totalBuckets) * w;
    const bh = Math.max(dpr, Math.min(1, rates[i] / denom) * usable);
    ctx.fillRect(x0, ht - bh, Math.max(dpr, x1 - x0 - (x1 - x0 > 2 * dpr ? 0.5 * dpr : 0)), bh);
  }
}
function drawSparkline() {
  const canvas = $("time-spark"), h = state.hist, bh = state.boxHist, t = state.time;
  if (!canvas) return;
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  const cssW = canvas.clientWidth || 600, cssH = canvas.clientHeight || 42;
  const w = Math.max(1, Math.round(cssW * dpr)), ht = Math.max(1, Math.round(cssH * dpr));
  if (canvas.width !== w || canvas.height !== ht) { canvas.width = w; canvas.height = ht; }
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  ctx.clearRect(0, 0, w, ht);
  if (!t) return;
  let sharedMax = 0;
  if (bh && h && state.histMode === "abs") {
    sharedMax = Math.max(histRates(h).maxRate, histRates(bh).maxRate);
  }
  if (h) drawHistBars(ctx, h, w, ht, dpr, bh ? "rgba(79, 209, 181, 0.28)" : "rgba(79, 209, 181, 0.72)", sharedMax);
  if (bh) drawHistBars(ctx, bh, w, ht, dpr, "rgba(251, 191, 36, 0.92)", sharedMax);

  // Subtle peak triangles along top edge of sparkline.
  const active = bh || h;
  if (active && state.peaks.length > 0) {
    const totalBuckets = t.maxBucket + 1;
    ctx.fillStyle = bh ? "#fbbf24" : "#4fd1b5";
    for (let k = 0; k < state.peaks.length; k++) {
      const pk = state.peaks[k];
      const cx = (((pk.b0 + pk.b1 + 1) * 0.5) / totalBuckets) * w;
      const sz = (k === 0 ? 3.5 : 2.5) * dpr;
      ctx.beginPath();
      ctx.moveTo(cx, sz + dpr);
      ctx.lineTo(cx - sz, dpr);
      ctx.lineTo(cx + sz, dpr);
      ctx.closePath();
      ctx.fill();
    }
  }
  if (sparkHoverBin >= 0 && active && sparkHoverBin < (active.active_bins || active.counts.length)) {
    const totalBuckets = t.maxBucket + 1;
    const [b0, b1] = binSteps(active, sparkHoverBin);
    const x0 = (b0 / totalBuckets) * w, x1 = ((b1 + 1) / totalBuckets) * w;
    ctx.fillStyle = "rgba(255, 255, 255, 0.22)";
    ctx.fillRect(x0, 0, Math.max(dpr, x1 - x0), ht);
  }
}

function fetchMergedHistogram(boxes, signal) {
  const ds = state.current;
  const bins = window.innerWidth > 700 ? 256 : 128;
  return Promise.all(boxes.map((bbox) =>
    fetch(`/api/datasets/${ds.id}/histogram?${bbox}&bins=${bins}${pinned(ds)}`, { signal }).then(async (r) => {
      if (r.status === 409) maybeRefreshVersion(ds, r);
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
  if (sparkHoverBin > maxBin) { sparkHoverBin = -1; $("time-meta").textContent = defaultTimeMeta(); return; }
  const [b0, b1] = binSteps(active, sparkHoverBin);
  const t0 = state.time.min + b0 * active.t_step, t1 = state.time.min + (b1 + 1) * active.t_step;
  const showSec = active.bin_buckets * active.t_step < 60;
  const tag = state.boxHist ? " in box" : "";
  $("time-meta").textContent = `${format(active.counts[sparkHoverBin] || 0)} pts${tag} · ${formatShortUtc(t0, showSec)} – ${formatShortUtc(t1, showSec)}`;
}
function loadHistogram() {
  if (histCtrl) { histCtrl.abort(); histCtrl = null; }
  if (!state.current || !state.time) { state.hist = null; refreshPeaks(); drawSparkline(); return; }
  // Of files on a web server, the histogram of a view that moves would be a lot to fetch; that of all points comes with them.
  const boxes = state.current.remote ? [unitBox(0, 0, WORLD - 1, WORLD - 1)] : viewBoxes(), ask = ++histAsked;
  if (boxes.length === 0) { state.hist = null; refreshPeaks(); drawSparkline(); return; }
  const ctrl = new AbortController();
  histCtrl = ctrl;
  fetchMergedHistogram(boxes, ctrl.signal).then((merged) => {
    if (ask !== histAsked) return;
    state.hist = merged;
    refreshPeaks();
    if (sparkHoverBin >= 0) updateSparkHoverText();
    drawSparkline();
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === histAsked) { state.hist = null; refreshPeaks(); drawSparkline(); }
  });
}
function loadBoxHistogram(boxes) {
  if (boxHistCtrl) { boxHistCtrl.abort(); boxHistCtrl = null; }
  if (!state.current || !state.time || !boxes || boxes.length === 0) {
    state.boxHist = null;
    syncTimeScope();
    refreshPeaks();
    drawSparkline();
    return;
  }
  const ask = ++boxHistAsked, ctrl = new AbortController();
  boxHistCtrl = ctrl;
  fetchMergedHistogram(boxes, ctrl.signal).then((merged) => {
    if (ask !== boxHistAsked) return;
    state.boxHist = merged;
    syncTimeScope();
    refreshPeaks();
    if (sparkHoverBin >= 0) updateSparkHoverText();
    drawSparkline();
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === boxHistAsked) { state.boxHist = null; syncTimeScope(); refreshPeaks(); drawSparkline(); }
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

function syncCompareUI() {
  const on = !!(state.compare && state.time);
  $("time-section").classList.toggle("compare-on", on);
  $("time-compare").classList.toggle("on", on);
  $("time-compare").setAttribute("aria-pressed", String(on));
  $("compare-bar").hidden = !on;
  $("in-view-label").textContent = on ? "Points on screen (B)" : "Points on screen";
  if (on) {
    const wa = compareWindowA(), t = state.time, showSec = t.step < 60;
    const lbl = $("compare-a-lbl");
    lbl.textContent = `Baseline A: ${formatShortUtc(wa.t0, showSec)} → ${formatShortUtc(wa.t1, showSec)}`;
    lbl.title = `Window A: ${formatUtc(wa.t0)} → ${formatUtc(wa.t1)}`;
    const prevBtn = $("cmp-prev");
    const w = t.toIdx - t.fromIdx;
    prevBtn.disabled = t.fromIdx === 0;
    prevBtn.title = t.fromIdx === 0 ? "No earlier baseline before start of dataset"
      : t.fromIdx < w + 1 ? "Set Window A to preceding available period (shorter than B)"
      : "Set Window A to previous equal period";
  }
  $("hotspots-title").textContent = on ? "BIGGEST CHANGES" : "WHERE TO LOOK";
  updateInsightLine();
}
function enterCompareMode() {
  const t = state.time;
  if (!t || t.maxBucket < 1) return;
  stopPlay(false);
  let bFrom = t.fromIdx, bTo = t.toIdx;
  if (bFrom === 0 && bTo === t.maxBucket) {
    // Full span selected: contrast First 25% vs Last 25% (or First Half vs Second Half on short timelines).
    const q = t.maxBucket >= 7 ? Math.floor(t.maxBucket / 4) : Math.floor(t.maxBucket / 2);
    state.compare = { aFrom: 0, aTo: q };
    t.fromIdx = Math.max(q + 1, t.maxBucket - q);
    t.toIdx = t.maxBucket;
  } else if (bFrom > 0) {
    // Active window becomes B; Window A is the immediately preceding equal-duration period.
    const w = bTo - bFrom;
    const aTo = bFrom - 1;
    const aFrom = Math.max(0, aTo - w);
    state.compare = { aFrom, aTo };
  } else {
    // Active window starts at bucket 0: keep it as baseline A and advance Window B forward so A is always earlier than B.
    const w = bTo - bFrom;
    state.compare = { aFrom: bFrom, aTo: bTo };
    t.fromIdx = Math.min(t.maxBucket, bTo + 1);
    t.toIdx = Math.min(t.maxBucket, t.fromIdx + w);
  }
  syncCompareUI();
  applyTimeFilter(true, true);
}
function exitCompareMode(refresh = true) {
  if (!state.compare) return;
  state.compare = null;
  $("box-diff").hidden = true;
  syncCompareUI();
  if (refresh && state.current) applyTimeFilter(true, true);
}

function syncTimeUI() {
  const t = state.time;
  if (!t) return;
  const fromUtc = formatUtc(t.min + t.fromIdx * t.step);
  const toUtc = formatUtc(t.min + t.toIdx * t.step);
  $("time-from").value = String(t.fromIdx);
  $("time-to").value = String(t.toIdx);
  $("time-from").setAttribute("aria-valuetext", fromUtc);
  $("time-to").setAttribute("aria-valuetext", toUtc);
  $("time-from-label").textContent = fromUtc;
  $("time-to-label").textContent = toUtc;
  const filtered = t.fromIdx > 0 || t.toIdx < t.maxBucket;
  $("time-reset").disabled = (!filtered && !state.compare) || t.maxBucket === 0;
  $("time-compare").disabled = t.maxBucket < 1;
  $("time-play").textContent = playing ? "Pause" : "Play";
  $("time-play").classList.toggle("on", playing);
  $("time-play").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-prev").disabled = t.maxBucket === 0 || t.fromIdx === 0;
  $("time-next").disabled = t.maxBucket === 0 || t.toIdx >= t.maxBucket;
  $("time-speed").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-speed").textContent = PLAY_SPEEDS[playSpeedIdx].label;
  $("time-loop").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-loop").classList.toggle("on", playLoop);
  $("time-loop").setAttribute("aria-pressed", String(playLoop));
  $("time-contrast").checked = state.contrast;
  $("time-contrast").disabled = t.maxBucket === 0 || !!state.compare;
  syncBrush();
  if (!playing && state.compare) syncCompareUI();
  const f25 = Math.floor(t.maxBucket / 4), l25 = Math.ceil((t.maxBucket * 3) / 4);
  for (const btn of $("time-presets").children) {
    const p = btn.dataset.preset;
    btn.classList.toggle("on", !state.compare && t.maxBucket > 0 && (
      (p === "all" && !filtered) ||
      (p === "first25" && t.fromIdx === 0 && t.toIdx === f25 && filtered) ||
      (p === "last25" && t.fromIdx === l25 && t.toIdx === t.maxBucket && filtered)));
  }
}
function applyTimeFilter(immediateHash = true, forceRefresh = false) {
  clearTimeout(timeTimer);
  timeTimer = null;
  if (!state.current || !state.time) return;
  syncTimeUI();
  const changed = forceRefresh || state.time.fromIdx !== state.time.appliedFrom ||
    state.time.toIdx !== state.time.appliedTo || state.contrast !== state.time.appliedContrast;
  if (!changed && !countsDirty) {
    if (boxDirty && box && boxBounds) countBox(boxBounds, false);
    if (hotspotsDirty && !playing && !brushDrag) loadHotspots();
    return;
  }
  state.time.appliedFrom = state.time.fromIdx;
  state.time.appliedTo = state.time.toIdx;
  state.time.appliedContrast = state.contrast;
  if (changed) scheduleScrubFrame();
  countView();
  askHover();
  if (box && boxBounds) countBox(boxBounds, false);
  if (state.areaA) refreshAreaA();
  scheduleHotspots(true);
  writeAddress(immediateHash);
}
function invalidateCounts() {
  countsDirty = true;
  hotspotsDirty = true;
  if (viewCtrl) { viewCtrl.abort(); viewCtrl = null; }
  viewAsked++;
  forgetHover();
  if (state.areaA) {
    if (areaACtrl) { areaACtrl.abort(); areaACtrl = null; }
    areaAAsked++;
    state.areaA.count = null;
    state.areaA.status = "loading";
    state.areaA.winKey = areaWindowKey();
    renderAreaComparison();
  }
  if (box && boxBounds) {
    if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
    boxDirty = true;
    boxAsked++;
    lastExport = null;
    lastBoxCount = null;
    lastBoxWinKey = "";
    $("export").hidden = true;
    $("box-copy").hidden = true;
    $("box-pin-a").hidden = true;
    $("export-time-wrap").hidden = true;
    syncBoxActions();
    $("box-count").textContent = "…";
    $("box-ms").textContent = "";
    $("box-stats").hidden = true;
    $("box-stats").textContent = "";
    $("box-diff").hidden = true;
    renderAreaComparison();
  }
}
function scheduleTimeFilter() {
  syncTimeUI();
  if (!state.compare) scheduleScrubFrame();
  invalidateCounts();
  invalidateHotspots(false);
  clearTimeout(timeTimer);
  timeTimer = setTimeout(() => {
    timeTimer = null;
    if (!state.current || !state.time) return;
    state.time.appliedFrom = state.time.fromIdx;
    state.time.appliedTo = state.time.toIdx;
    state.time.appliedContrast = state.contrast;
    if (state.compare) scheduleScrubFrame();
    countView();
    askHover();
    if (box && boxBounds) countBox(boxBounds, false);
    if (state.areaA) refreshAreaA();
    scheduleHotspots(true);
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
    if (state.areaA) refreshAreaA();
    loadHotspots();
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
  if (!t || t.maxBucket === 0 || state.compare) return;
  clearTimeout(timeTimer);
  timeTimer = null;
  invalidateCounts();
  invalidateHotspots(false);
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
  if (paceMs > 0) playTimer = setTimeout(() => { playTimer = 0; advancePlayWindow(); }, paceMs);
  else if (alreadyOnVsync) advancePlayWindow();
  else playRaf = requestAnimationFrame(() => { playRaf = 0; advancePlayWindow(); });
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
  state.peaks = [];
  state.compare = null;
  syncTimeScope();
  if (!dataset.time) {
    state.time = null;
    state.contrast = false;
    $("time-section").hidden = true;
    syncCompareUI();
    return;
  }
  const { min, max, step, bits } = dataset.time;
  const maxBucket = step > 0 ? Math.max(0, Math.round((max - min) / step)) : 0;
  let fromIdx = 0, toIdx = maxBucket;
  let contrastOn = !!(hashTime && hashTime.contrast && maxBucket > 0);
  if (hashTime && hashTime.hasDiff && maxBucket > 0) {
    const aLo = hashTime.t0 <= min ? 0 : Math.ceil((hashTime.t0 - min) / step);
    const aHi = Math.min(Math.floor((hashTime.t1 - min) / step), maxBucket);
    const bLo = hashTime.t0b <= min ? 0 : Math.ceil((hashTime.t0b - min) / step);
    const bHi = Math.min(Math.floor((hashTime.t1b - min) / step), maxBucket);
    if (aLo >= 0 && aHi >= aLo && aLo <= maxBucket && bLo >= 0 && bHi >= bLo && bLo <= maxBucket) {
      state.compare = { aFrom: aLo, aTo: aHi };
      fromIdx = bLo;
      toIdx = bHi;
    } else if (aLo >= 0 && aHi >= aLo && aLo <= maxBucket) {
      fromIdx = aLo;
      toIdx = aHi;
    }
  } else if (hashTime && hashTime.hasWindow && maxBucket > 0) {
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
  syncCompareUI();
  syncTimeUI();
  drawSparkline();
}
function clampBucket(value) {
  const n = Math.round(Number(value));
  if (!Number.isFinite(n) || !state.time) return 0;
  return Math.min(Math.max(n, 0), state.time.maxBucket);
}

// Sparkline pointer brush + hover readout.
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
  const fromEpoch = b + (t.min - active.t_epoch) / active.t_step;
  const idx = Math.min((active.active_bins || active.counts.length) - 1, Math.floor(fromEpoch / active.bin_buckets));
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
  if (hotspotsDirty) loadHotspots();
}
$("time-spark-wrap").addEventListener("pointerup", endBrushDrag);
$("time-spark-wrap").addEventListener("pointercancel", endBrushDrag);

$("time-play").addEventListener("click", () => { if (playing) stopPlay(); else startPlay(); });
$("time-prev").addEventListener("click", () => stepWindow(-1));
$("time-next").addEventListener("click", () => stepWindow(1));
$("time-speed").addEventListener("click", () => { playSpeedIdx = (playSpeedIdx + 1) % PLAY_SPEEDS.length; syncTimeUI(); });
$("time-loop").addEventListener("click", () => { playLoop = !playLoop; syncTimeUI(); });
$("time-contrast").addEventListener("change", (e) => { state.contrast = !!e.target.checked; applyTimeFilter(true); });
$("time-hist-mode").addEventListener("click", () => {
  state.histMode = state.histMode === "shape" ? "abs" : "shape";
  syncTimeScope();
  drawSparkline();
});
$("time-peak").addEventListener("click", () => {
  const t = state.time;
  if (!t || state.peaks.length === 0) return;
  stopPlay(false);
  const pk = state.peaks[0];
  t.fromIdx = Math.max(0, pk.b0);
  t.toIdx = Math.min(t.maxBucket, pk.b1);
  applyTimeFilter(true);
});
$("time-compare").addEventListener("click", () => {
  if (state.compare) exitCompareMode(true);
  else enterCompareMode();
});
$("cmp-prev").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare || t.fromIdx === 0) return;
  const w = t.toIdx - t.fromIdx;
  const aTo = t.fromIdx - 1;
  const aFrom = Math.max(0, aTo - w);
  state.compare = { aFrom, aTo };
  syncCompareUI();
  applyTimeFilter(true, true);
});
$("cmp-swap").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare) return;
  const oldA = { ...state.compare };
  state.compare = { aFrom: t.fromIdx, aTo: t.toIdx };
  t.fromIdx = oldA.aFrom;
  t.toIdx = oldA.aTo;
  syncCompareUI();
  applyTimeFilter(true, true);
});
$("cmp-pin-a").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare) return;
  state.compare = { aFrom: t.fromIdx, aTo: t.toIdx };
  syncCompareUI();
  applyTimeFilter(true, true);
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
  const wasDiff = !!state.compare;
  state.compare = null;
  $("box-diff").hidden = true;
  state.time.fromIdx = 0;
  state.time.toIdx = state.time.maxBucket;
  if (wasDiff) syncCompareUI();
  applyTimeFilter(true, wasDiff);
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

// ---- Auto-discovered Hotspots & Biggest Changes (rings + ranked list) ----
let hsCtrl = null, hsAsked = 0, hsTimer = null, hotspotsDirty = false, ringMarkers = [];
function clearHotspotRings() {
  ringLayer.clearLayers();
  ringMarkers = [];
}
function invalidateHotspots(clearList = false) {
  clearTimeout(hsTimer);
  hsTimer = null;
  if (hsCtrl) { hsCtrl.abort(); hsCtrl = null; }
  hsAsked++;
  hotspotsDirty = true;
  clearHotspotRings();
  if (clearList) {
    state.hotspots = [];
    $("hotspots-list").replaceChildren();
  }
}
function scheduleHotspots(immediate = false) {
  hotspotsDirty = true;
  clearTimeout(hsTimer);
  hsTimer = null;
  if (playing || brushDrag) {
    if (hsCtrl) { hsCtrl.abort(); hsCtrl = null; }
    clearHotspotRings();
    return;
  }
  if (immediate) loadHotspots();
  else hsTimer = setTimeout(() => { hsTimer = null; loadHotspots(); }, 180);
}
function renderHotspotsMessage(msg) {
  const list = $("hotspots-list");
  list.replaceChildren();
  clearHotspotRings();
  state.hotspots = [];
  const el = document.createElement("div");
  el.className = "note";
  el.textContent = msg;
  list.append(el);
}
function renderHotspots(doc) {
  const list = $("hotspots-list");
  list.replaceChildren();
  clearHotspotRings();
  const isDiff = doc && doc.mode === "diff";
  const items = [];
  if (isDiff) {
    for (const h of (doc.surges || []).slice(0, 3)) items.push({ ...h, kind: "surge" });
    for (const h of (doc.drops || []).slice(0, 2)) items.push({ ...h, kind: "drop" });
  } else {
    for (const h of (doc && doc.hotspots) || []) items.push({ ...h, kind: "hot" });
  }
  state.hotspots = items;
  if (items.length === 0) {
    renderHotspotsMessage(isDiff ? "No activity changes in this view." : "No dense clusters in this view.");
    return;
  }
  const showRings = $("show-rings").checked;
  const z = map.getZoom(), centerLng = map.getCenter().lng;
  items.forEach((h, i) => {
    const dispLon = h.lon + Math.round((centerLng - h.lon) / 360) * 360;
    const coordLabel = fmtCoord(h.lat, h.lon, Math.max(z, h.zoom || z));
    const num = String(i + 1);
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = `hs-item${h.kind === "surge" ? " hs-surge" : h.kind === "drop" ? " hs-drop" : ""}`;
    const badge = document.createElement("span");
    badge.className = "hs-badge";
    badge.textContent = num;
    const name = document.createElement("span");
    name.className = "hs-name";
    name.textContent = coordLabel;
    const val = document.createElement("span");
    val.className = "hs-val";
    if (h.kind === "surge") val.textContent = `+${fmtCompact(h.delta)}`;
    else if (h.kind === "drop") val.textContent = fmtCompact(h.delta);
    else val.textContent = fmtCompact(h.count);
    btn.title = h.kind === "hot"
      ? `Fly to ${coordLabel} (${format(h.count)} pts in cluster)`
      : `Fly to ${coordLabel}: ${format(h.count_a)} → ${format(h.count_b)} (${h.delta >= 0 ? "+" : ""}${format(h.delta)})`;
    btn.append(badge, name, val);
    const fly = () => map.setView([h.lat, dispLon], Math.max(map.getZoom() + 1, h.zoom_suggest || 7), { animate: false });
    btn.addEventListener("click", fly);
    list.append(btn);

    if (showRings) {
      const icon = L.divIcon({
        className: "",
        html: `<div class="hs-ring${h.kind === "surge" ? " ring-surge" : h.kind === "drop" ? " ring-drop" : ""}">${num}</div>`,
        iconSize: [26, 26], iconAnchor: [13, 13],
      });
      const mk = L.marker([h.lat, dispLon], { icon, keyboard: false, interactive: false }).addTo(ringLayer);
      btn.addEventListener("mouseenter", () => { const el = mk.getElement(); if (el && el.firstChild) el.firstChild.classList.add("active"); });
      btn.addEventListener("mouseleave", () => { const el = mk.getElement(); if (el && el.firstChild) el.firstChild.classList.remove("active"); });
      ringMarkers.push({ mk, h, dispLon, fly });
    }
  });
}
function loadHotspots() {
  clearTimeout(hsTimer);
  hsTimer = null;
  if (hsCtrl) { hsCtrl.abort(); hsCtrl = null; }
  if (!state.current || playing || brushDrag) { hotspotsDirty = true; return; }
  const boxes = viewBoxes();
  if (boxes.length === 0) { hotspotsDirty = false; renderHotspots(null); return; }
  const ds = state.current, ask = ++hsAsked, ctrl = new AbortController();
  hsCtrl = ctrl;
  hotspotsDirty = false;
  const extra = ["k=5"];
  if (state.compare && state.time) {
    const wa = compareWindowA(), wb = compareWindowB();
    extra.push(`t0=${wa.t0}`, `t1=${wa.t1}`, `t0b=${wb.t0}`, `t1b=${wb.t1}`);
  } else {
    const f = timeFilter();
    if (f) extra.push(`t0=${f.t0}`, `t1=${f.t1}`);
  }
  if (ds.v) extra.push(`v=${ds.v}`);
  const suffix = extra.join("&"), answers = [];
  Promise.all(boxes.map((bbox) =>
    fetch(`/api/datasets/${ds.id}/hotspots?${bbox}&${suffix}`, { signal: ctrl.signal }).then((r) => {
      if (!r.ok) throw r.status;
      answers.push(r);
      return r.json();
    })
  )).then((docs) => {
    if (ask !== hsAsked || state.current !== ds || playing || brushDrag) return;
    if (areMixed("hotspots", ds, answers, () => { if (ask === hsAsked) loadHotspots(); })) return;
    if (docs.length === 1) { renderHotspots(docs[0]); return; }
    const merged = {
      id: ds.id, mode: docs[0].mode, eval_zoom: docs[0].eval_zoom,
      hotspots: docs.flatMap((d) => d.hotspots || []).sort((a, b) => b.count - a.count).slice(0, 5),
      surges: docs.flatMap((d) => d.surges || []).sort((a, b) => b.delta - a.delta).slice(0, 5),
      drops: docs.flatMap((d) => d.drops || []).sort((a, b) => a.delta - b.delta).slice(0, 5),
    };
    renderHotspots(merged);
  }).catch((e) => {
    if (e && e.name === "AbortError") return;
    if (ask === hsAsked && state.current === ds) renderHotspotsMessage("Hotspots unavailable.");
  });
}
$("show-rings").addEventListener("change", () => {
  if ($("show-rings").checked) loadHotspots();
  else clearHotspotRings();
});

// Coordinate jump form (pure local, zero external geocoder).
$("jump-input").addEventListener("input", () => $("jump-input").classList.remove("invalid"));
$("jump-form").addEventListener("submit", (e) => {
  e.preventDefault();
  const inp = $("jump-input"), raw = inp.value.trim();
  const m = raw.match(/^\s*(-?\d+(?:\.\d+)?)\s*[,\s]\s*(-?\d+(?:\.\d+)?)(?:\s*[,\s/]\s*(\d{1,2}))?\s*$/);
  if (!m) { inp.classList.add("invalid"); inp.select(); return; }
  const lat = Number(m[1]), lon = Number(m[2]), z = m[3] ? Math.min(24, Math.max(0, Number(m[3]))) : Math.max(map.getZoom(), 10);
  if (!Number.isFinite(lat) || !Number.isFinite(lon) || Math.abs(lat) > MAX_LAT || Math.abs(lon) > 180) {
    inp.classList.add("invalid");
    inp.select();
    return;
  }
  inp.classList.remove("invalid");
  map.setView([lat, lon], z, { animate: false });
});

// ---- Count helpers, View count, Hover & Floating Cursor Tooltip ----
function countBoxes(boxes, tq = timeQuery("&"), signal = undefined) {
  const ds = state.current;
  return Promise.all(boxes.map((bbox) => fetch(`/api/datasets/${ds.id}/count?${bbox}${tq}${pinned(ds)}`, { signal })
    .then(async (r) => {
      if (r.status === 409) maybeRefreshVersion(ds, r);
      if (!r.ok) throw { status: r.status, why: (await r.text()).trim() };
      const st = parseServerTiming(r.headers.get("Server-Timing"));
      const answer = await r.json();
      return { count: answer.count, st };
    }))).then((items) => {
      let count = 0;
      for (const it of items) count += it.count;
      return { count, st: mergeServerTimings(items.map((it) => it.st)) };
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
      state.viewCount = count;
      $("in-view").textContent = format(count);
      $("in-view-ms").textContent = st ? fmtMs(st.durMs) : "";
      if (st) recordServerTiming(st);
      updateInsightLine();
      updateBoxStats();
    })
    .catch((e) => {
      if (e && e.name === "AbortError") return;
      if (ask === viewAsked) { state.viewCount = null; $("in-view").textContent = "–"; $("in-view-ms").textContent = ""; }
    });
}

let hoverTimer = null, hoverAsked = 0, hoverCtrl = null, mouseAt = null, mouseClient = null;
function pixelBox(layerPoint) {
  const z = map.getZoom(), size = 2 ** (24 - z), across = 256 * 2 ** z;
  const p = map.getPixelOrigin().add(layerPoint).floor();
  if (p.y < 0 || p.y >= across) return null;
  const x0 = (((p.x % across) + across) % across) * size, y0 = p.y * size;
  return unitBox(x0, y0, x0 + size - 1, y0 + size - 1);
}
function hideMapTip() { $("map-tip").hidden = true; }
function positionMapTip(clientX, clientY) {
  const tip = $("map-tip");
  if (tip.hidden) return;
  tip.style.left = `${Math.min(window.innerWidth - 130, clientX + 14)}px`;
  tip.style.top = `${Math.max(8, clientY - 28)}px`;
}
function forgetHover() {
  clearTimeout(hoverTimer);
  if (hoverCtrl) { hoverCtrl.abort(); hoverCtrl = null; }
  hoverAsked++;
  $("hover").textContent = "–";
  $("hover-ms").textContent = "";
  hideMapTip();
}
function askHover() {
  forgetHover();
  if (!mouseAt || drawing || !state.current) return;
  hoverTimer = setTimeout(() => {
    const ask = ++hoverAsked, bbox = pixelBox(map.containerPointToLayerPoint(mouseAt));
    if (!bbox) return;
    const ctrl = new AbortController();
    hoverCtrl = ctrl;
    if (state.compare && state.time) {
      const wa = compareWindowA(), wb = compareWindowB();
      Promise.all([
        countBoxes([bbox], `&t0=${wa.t0}&t1=${wa.t1}`, ctrl.signal),
        countBoxes([bbox], `&t0=${wb.t0}&t1=${wb.t1}`, ctrl.signal),
      ]).then(([ra, rb]) => {
        if (ask !== hoverAsked) return;
        const d = rb.count - ra.count;
        const sign = d >= 0 ? "+" : "";
        const txt = `${format(ra.count)} → ${format(rb.count)} (${sign}${format(d)})`;
        const st = mergeServerTimings([ra.st, rb.st]);
        $("hover").textContent = txt;
        $("hover-ms").textContent = st ? fmtMs(st.durMs) : "";
        if (st) recordServerTiming(st);
        if ((ra.count > 0 || rb.count > 0) && mouseClient && !drawing) {
          $("map-tip").textContent = txt;
          $("map-tip").hidden = false;
          positionMapTip(mouseClient.x, mouseClient.y);
        } else {
          hideMapTip();
        }
      }).catch((e) => {
        if (e && e.name === "AbortError") return;
        if (ask === hoverAsked) { $("hover").textContent = "–"; $("hover-ms").textContent = ""; hideMapTip(); }
      });
      return;
    }
    countBoxes([bbox], timeQuery("&"), ctrl.signal)
      .then(({ count, st }) => {
        if (ask !== hoverAsked) return;
        const txt = `${format(count)} point${count === 1 ? "" : "s"}`;
        $("hover").textContent = txt;
        $("hover-ms").textContent = st ? fmtMs(st.durMs) : "";
        if (st) recordServerTiming(st);
        if (count > 0 && mouseClient && !drawing) {
          $("map-tip").textContent = txt;
          $("map-tip").hidden = false;
          positionMapTip(mouseClient.x, mouseClient.y);
        } else {
          hideMapTip();
        }
      })
      .catch((e) => {
        if (e && e.name === "AbortError") return;
        if (ask === hoverAsked) { $("hover").textContent = "–"; $("hover-ms").textContent = ""; hideMapTip(); }
      });
  }, 100);
}
let switching = false;
map.on("mousemove", (event) => {
  mouseAt = event.containerPoint;
  if (event.originalEvent) {
    mouseClient = { x: event.originalEvent.clientX, y: event.originalEvent.clientY };
    positionMapTip(mouseClient.x, mouseClient.y);
  }
  askHover();
});
map.on("mouseout", () => { mouseAt = null; mouseClient = null; forgetHover(); });
map.on("movestart", () => { moving = true; invalidateScrub(); forgetHover(); });
map.on("moveend", () => { moving = false; if (switching) return; updateView(); scheduleScrubFrame(); askHover(); });

// ---- Box tool, live drag count, Area A vs Area B comparison, and CSV export ----
let drawing = false, corner = null, box = null, boxBounds = null, pressedAt = null, justDrewBox = false, drawPointerId = null;
let boxAsked = 0, boxCtrl = null, dragCtrl = null, lastDragCountAt = 0, lastExport = null, lastBoxCount = null, lastBoxWinKey = "";
let areaACtrl = null, areaAAsked = 0;
let ring = null, ringClickedAt = 0; // the corners set so far while the polygon tool is on, and when the last click was

function areaWindowKey() {
  if (!state.current) return "";
  if (state.compare && state.time) {
    const wa = compareWindowA(), wb = compareWindowB();
    return `${state.current.id}|diff|${wa.t0}|${wa.t1}|${wb.t0}|${wb.t1}`;
  }
  const f = timeFilter();
  return `${state.current.id}|${f ? `${f.t0}|${f.t1}` : "all"}`;
}
function fmtDensity(d) {
  return d >= 100 ? format(Math.round(d)) : d >= 1 ? d.toFixed(1) : d >= 0.01 ? d.toFixed(2) : d > 0 ? d.toPrecision(2) : "0";
}
function updateBoxStats() {
  if (!boxBounds || lastBoxCount === null) return;
  const km2 = boxAreaKm2(boxBounds);
  if (km2 <= 0) { $("box-stats").hidden = true; return; }
  const densStr = fmtDensity(lastBoxCount / km2);
  let pctStr = "";
  const inViewport = map.getBounds().contains(boxBounds);
  if (inViewport && state.viewCount && state.viewCount > 0 && lastBoxCount <= state.viewCount) {
    pctStr = ` · ${((lastBoxCount / state.viewCount) * 100).toFixed(1)}% of view`;
  } else if (state.current && state.current.points > 0) {
    pctStr = ` · ${((lastBoxCount / state.current.points) * 100).toFixed(lastBoxCount * 1000 < state.current.points ? 2 : 1)}% of all`;
  }
  $("box-stats").textContent = `${fmtArea(km2)} · ${densStr} pts/km²${pctStr}`;
  $("box-stats").hidden = false;
}
function syncBoxActions() {
  $("box-actions").hidden = $("export").hidden && $("box-copy").hidden && $("box-clear").hidden && $("box-pin-a").hidden;
}
function setDrawing(on, poly = false) {
  drawing = on;
  ring = on && poly ? [] : null;
  corner = null;
  drawPointerId = null;
  $("box-tool").classList.toggle("on", on && !poly);
  $("poly-tool").classList.toggle("on", !!ring);
  $("poly-tool").setAttribute("aria-pressed", !!ring);
  $("poly-hint").hidden = !ring;
  $("box-text").hidden = !!ring;
  $("map").classList.toggle("drawing", on);
  if (on) hideMapTip();
  // A polygon is clicked, not dragged: the map still moves, and a double click must not zoom.
  if (on && !poly) map.dragging.disable(); else map.dragging.enable();
  if (ring) { map.doubleClickZoom.disable(); ringChanged(); } else map.doubleClickZoom.enable();
}
function toolClicked(poly) {
  const on = !drawing || !ring === poly;
  stopDrawing();
  if (on) setDrawing(true, poly);
}
function clearAreaA() {
  if (areaACtrl) { areaACtrl.abort(); areaACtrl = null; }
  areaAAsked++;
  if (state.areaA && state.areaA.rect) map.removeLayer(state.areaA.rect);
  state.areaA = null;
  $("ab-card").hidden = true;
  $("ab-body").textContent = "";
}
function renderAreaComparison() {
  const a = state.areaA;
  if (!a) { $("ab-card").hidden = true; return; }
  $("ab-card").hidden = false;
  const curKey = areaWindowKey();
  if (a.status === "loading" || a.winKey !== curKey) {
    $("ab-body").textContent = `A: updating… · ${fmtArea(a.km2)}`;
    return;
  }
  if (a.status === "error" || a.count === null) {
    $("ab-body").textContent = `Area A count unavailable for this window.`;
    return;
  }
  const aDens = a.km2 > 0 ? a.count / a.km2 : 0;
  if (!boxBounds) {
    $("ab-body").textContent = `Area A: ${format(a.count)} pts · ${fmtArea(a.km2)} · ${fmtDensity(aDens)}/km²\nDraw a second box to compare as Area B.`;
    return;
  }
  if (lastBoxCount === null || lastBoxWinKey !== curKey) {
    $("ab-body").textContent = `A: ${format(a.count)} pts · ${fmtArea(a.km2)} · ${fmtDensity(aDens)}/km²\nB: ${lastBoxWinKey === null ? "no count" : "updating…"}`;
    return;
  }
  const bKm2 = boxAreaKm2(boxBounds), bCount = lastBoxCount, bDens = bKm2 > 0 ? bCount / bKm2 : 0;
  let summary = "Area A and Area B both have 0 points in this window.";
  if (aDens > 0 && bDens > 0) {
    const ratio = aDens >= bDens ? aDens / bDens : bDens / aDens;
    const winner = aDens >= bDens ? "Area A" : "Area B";
    summary = ratio < 1.03 ? "Area A and Area B have nearly equal density."
      : `${winner} has ${ratio >= 10 ? Math.round(ratio) : ratio.toFixed(1)}× higher density.`;
  } else if (a.count !== bCount) {
    summary = a.count > bCount ? "Only Area A has points in this window." : "Only Area B has points in this window.";
  }
  $("ab-body").textContent =
    `A: ${format(a.count)} pts · ${fmtArea(a.km2)} · ${fmtDensity(aDens)}/km²\n` +
    `B: ${format(bCount)} pts · ${fmtArea(bKm2)} · ${fmtDensity(bDens)}/km²\n` +
    summary;
}
function refreshAreaA() {
  const a = state.areaA;
  if (!a || !state.current) return;
  if (areaACtrl) { areaACtrl.abort(); areaACtrl = null; }
  const key = areaWindowKey(), ask = ++areaAAsked, ctrl = new AbortController();
  areaACtrl = ctrl;
  a.count = null;
  a.status = "loading";
  a.winKey = key;
  renderAreaComparison();
  countBoxes(a.boxes, timeQuery("&"), ctrl.signal).then(({ count }) => {
    if (ask !== areaAAsked || !state.areaA || key !== areaWindowKey()) return;
    state.areaA.count = count;
    state.areaA.status = "ok";
    state.areaA.winKey = key;
    renderAreaComparison();
  }).catch((e) => {
    if (e && (e.name === "AbortError" || e.status === 409)) return;
    if (ask === areaAAsked && state.areaA) {
      state.areaA.count = null;
      state.areaA.status = "error";
      state.areaA.winKey = key;
      renderAreaComparison();
    }
  });
}
function clearBox(updateHash = false) {
  if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
  if (dragCtrl) { dragCtrl.abort(); dragCtrl = null; }
  if (boxHistCtrl) { boxHistCtrl.abort(); boxHistCtrl = null; }
  clearTimeout($("box-copy")._copyTimer);
  lastDragCountAt = 0;
  lastBoxCount = null;
  lastBoxWinKey = "";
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
  refreshPeaks();
  drawSparkline();
  if (box) map.removeLayer(box);
  box = null;
  boxBounds = null;
  $("box-count").textContent = "";
  $("box-ms").textContent = "";
  $("box-diff").hidden = true;
  $("box-stats").hidden = true;
  $("box-stats").textContent = "";
  $("export").hidden = true;
  $("box-pin-a").hidden = true;
  $("box-copy").hidden = true;
  $("box-copy").textContent = "Copy API";
  $("box-clear").hidden = true;
  $("export-time-wrap").hidden = true;
  syncBoxActions();
  $("box-text").textContent = "Drag on the map to measure or export an area.";
  renderAreaComparison();
  if (updateHash) writeAddress(true);
}
$("box-tool").addEventListener("click", () => toolClicked(false));
$("poly-tool").addEventListener("click", () => toolClicked(true));
$("box-clear").addEventListener("click", () => clearBox(true));
$("ab-clear").addEventListener("click", clearAreaA);
$("box-pin-a").addEventListener("click", () => {
  if (!boxBounds || lastBoxCount === null || lastBoxWinKey !== areaWindowKey()) return;
  clearAreaA();
  // The drawn shape itself becomes Area A, whatever its shape.
  state.areaA = {
    bounds: boxBounds, boxes: boxesOf(boxBounds), rect: box.setStyle({ color: "#fbbf24", weight: 2, dashArray: "5 4", fillOpacity: 0.08 }),
    count: lastBoxCount, km2: boxAreaKm2(boxBounds), status: "ok", winKey: lastBoxWinKey,
  };
  box = null;
  clearBox(true);
});
function stopDrawing() { if (box && !boxBounds) clearBox(true); setDrawing(false); } // a half-drawn shape goes
// ---- Polygon tool: each click sets a corner; the first corner, a double click or Enter finishes ----
const polyLayer = (corners) => L.polygon(corners, { color: "#4fd1b5", weight: 1.5, fillOpacity: 0.09, interactive: false }).addTo(map);
// The world repeats sideways: the turn that brings something at this longitude next to the middle of the map.
const turnTo = (lng) => Math.round((map.getCenter().lng - lng) / 360) * 360;
function selectPoly(text, turn) {
  const v = text.split(","), corners = [];
  for (let i = 0; i < v.length; i += 2) corners.push([+v[i + 1], +v[i]]);
  if (turn === undefined) turn = turnTo(L.latLngBounds(corners).getCenter().lng);
  box = polyLayer(corners.map(([lat, lng]) => [lat, lng + turn]));
  boxBounds = box.getBounds();
  boxBounds.poly = text;
}
function ringChanged() {
  if (box && !boxBounds) box.setLatLngs(ring);
  $("poly-hint").textContent = ring.length < 3 ? `Click the map to set corner ${ring.length + 1}. Backspace removes one, Escape cancels.`
    : "Click the first corner, double-click or press Enter to finish.";
}
function finishPoly() {
  if (ring.length < 3) return;
  // Every corner moves by the same number of turns, so the shape stays whole.
  const lons = ring.map((p) => p.lng), shift = Math.floor((Math.min(...lons) + 180) / 360) * 360;
  if (Math.max(...lons) - shift > 180) { $("poly-hint").textContent = "Draw one polygon on each side of the 180° line."; return; }
  const text = ring.map((p) => `${(p.lng - shift).toFixed(6)},${p.lat.toFixed(6)}`).join(",");
  map.removeLayer(box);
  setDrawing(false);
  // The clicks of a double click that are still to come must not reach the map.
  map.doubleClickZoom.disable();
  justDrewBox = true;
  setTimeout(() => { justDrewBox = false; if (!ring) map.doubleClickZoom.enable(); }, 400);
  selectPoly(text, shift);
  countBox(boxBounds, true);
  writeAddress(true);
}
function ringClick(e) {
  const near = (p, px) => p && map.latLngToContainerPoint(p).distanceTo(e.containerPoint) < px;
  if (ring.length > 63 || (ring.length > 2 && near(ring[0], 10))) { finishPoly(); return; }
  // The second click of a double click sets no corner, nor does one on the very same spot.
  const now = performance.now(), quick = now - ringClickedAt < 500;
  ringClickedAt = now;
  if (near(ring[ring.length - 1], quick || e.originalEvent.detail > 1 ? 10 : 1)) return;
  if (!ring.length) { clearBox(false); box = polyLayer([]); }
  // 85.0511: the map's edge, and still inside it when written with six decimals.
  ring.push(L.latLng(Math.min(Math.max(e.latlng.lat, -85.0511), 85.0511), e.latlng.lng));
  ringChanged();
  if (ring.length > 63) finishPoly(); // the server takes 64 corners at most
}
map.on("mousemove", (e) => { if (ring && ring.length) box.setLatLngs([...ring, e.latlng]); });
map.on("dblclick", () => { if (ring) finishPoly(); });
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    if (!$("guide-modal").hidden) { closeGuide(); return; }
    if (drawing) { stopDrawing(); return; }
  }
  if (!$("guide-modal").hidden && e.key === "Tab") {
    const focusables = [...$("guide-modal").querySelectorAll("button:not([disabled]), a[href], input:not([disabled]), [tabindex]:not([tabindex='-1'])")];
    if (focusables.length > 0) {
      const first = focusables[0], last = focusables[focusables.length - 1];
      if (e.shiftKey && document.activeElement === first) { e.preventDefault(); last.focus(); }
      else if (!e.shiftKey && document.activeElement === last) { e.preventDefault(); first.focus(); }
    }
    return;
  }
  if (!$("guide-modal").hidden || e.metaKey || e.ctrlKey || e.altKey) return;
  const activeEl = document.activeElement;
  const tag = activeEl && activeEl.tagName;
  if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || (activeEl && activeEl.isContentEditable)) return;
  if (e.key === "," && state.time && state.time.maxBucket > 0) {
    e.preventDefault();
    stepWindow(-1);
    return;
  }
  if (e.key === "." && state.time && state.time.maxBucket > 0) {
    e.preventDefault();
    stepWindow(1);
    return;
  }
  if (tag === "BUTTON" || tag === "A" || tag === "SUMMARY") return;
  if (ring && e.key === "Enter") finishPoly();
  else if (ring && e.key === "Backspace" && ring.pop()) ringChanged();
  if (e.code === "Space" || e.key === " ") {
    if (e.repeat) return;
    if (state.time && state.time.maxBucket > 0 && !state.compare) {
      e.preventDefault();
      if (playing) stopPlay(); else startPlay();
    }
  }
});
window.addEventListener("blur", () => { if (drawing && !ring) stopDrawing(); });
const mapEl = map.getContainer();
mapEl.addEventListener("pointerdown", (e) => {
  if (!drawing || ring) return;
  if (e.pointerType === "mouse" && e.button !== 0) return;
  e.preventDefault();
  drawPointerId = e.pointerId;
  try { mapEl.setPointerCapture(e.pointerId); } catch {}
  clearBox(false);
  corner = map.mouseEventToLatLng(e);
  pressedAt = map.mouseEventToContainerPoint(e);
  box = L.rectangle(L.latLngBounds(corner, corner), { color: "#4fd1b5", weight: 1.5, fillOpacity: 0.09, interactive: false }).addTo(map);
});
mapEl.addEventListener("pointermove", (e) => {
  if (!drawing || !corner || e.pointerId !== drawPointerId) return;
  if (e.pointerType === "mouse" && (e.buttons & 1) === 0) { stopDrawing(); return; }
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
function finishBoxPointer(e, canceled = false) {
  if (!drawing || !corner || e.pointerId !== drawPointerId) return;
  try { mapEl.releasePointerCapture(e.pointerId); } catch {}
  drawPointerId = null;
  if (dragCtrl) { dragCtrl.abort(); dragCtrl = null; }
  if (canceled || map.mouseEventToContainerPoint(e).distanceTo(pressedAt) < 3) { clearBox(true); corner = null; return; }
  const bounds = L.latLngBounds(corner, map.mouseEventToLatLng(e));
  justDrewBox = true;
  setTimeout(() => { justDrewBox = false; }, 0);
  setDrawing(false);
  box.setBounds(bounds);
  boxBounds = bounds;
  countBox(bounds, true);
  writeAddress(true);
}
mapEl.addEventListener("pointerup", (e) => finishBoxPointer(e, false));
mapEl.addEventListener("pointercancel", (e) => finishBoxPointer(e, true));
function countBox(bounds, refreshHist = true) {
  if (boxCtrl) { boxCtrl.abort(); boxCtrl = null; }
  const boxes = boxesOf(bounds), ask = ++boxAsked, id = state.current.id, tq = timeQuery("&"), winKey = areaWindowKey();
  const ctrl = new AbortController();
  boxCtrl = ctrl;
  boxDirty = false;
  lastExport = null;
  lastBoxCount = null;
  lastBoxWinKey = "";
  $("export").hidden = true;
  $("box-pin-a").hidden = true;
  $("box-copy").hidden = true;
  $("box-clear").hidden = false;
  $("export-time-wrap").hidden = true;
  syncBoxActions();
  $("box-text").textContent = boxes.length === 0 ? "The box is outside the map."
    : bounds.poly ? `Polygon of ${bounds.poly.split(",").length / 2} corners`
    : boxes.map((b) => `Box ${b.slice(5).split(",").map((v) => Number(v).toFixed(4)).join(", ")}`).join(" + ");
  $("box-count").textContent = "…";
  $("box-ms").textContent = "";
  $("box-diff").hidden = true;
  $("box-stats").hidden = true;
  if (refreshHist && state.time) loadBoxHistogram(boxes);

  const reqB = countBoxes(boxes, tq, ctrl.signal);
  const reqA = state.compare && state.time
    ? countBoxes(boxes, `&t0=${compareWindowA().t0}&t1=${compareWindowA().t1}`, ctrl.signal)
    : Promise.resolve(null);

  Promise.all([reqB, reqA])
    .then(([{ count, st }, resA]) => {
      if (ask !== boxAsked) return;
      lastBoxCount = count;
      lastBoxWinKey = winKey;
      $("box-count").textContent = `${format(count)} point${count === 1 ? "" : "s"}`;
      $("box-ms").textContent = st ? fmtMs(st.durMs) : "";
      if (st) recordServerTiming(st);
      if (resA !== null) {
        const delta = count - resA.count;
        const sign = delta >= 0 ? "+" : "";
        const pct = resA.count > 0 ? ` (${sign}${((delta / resA.count) * 100).toFixed(1)}%)` : "";
        $("box-diff").textContent = `A → B: ${format(resA.count)} → ${format(count)} (${sign}${format(delta)}${pct})`;
        $("box-diff").hidden = false;
      } else {
        $("box-diff").hidden = true;
      }
      updateBoxStats();
      $("box-pin-a").hidden = boxes.length === 0;
      exportLink(id, boxes, count, tq);
      renderAreaComparison();
    })
    .catch((status) => {
      if (status && (status.name === "AbortError" || status.status === 409)) return; // 409: counted again in a moment
      if (ask === boxAsked) {
        lastBoxCount = null;
        lastBoxWinKey = null; // no count will come
        $("export").hidden = true;
        $("box-pin-a").hidden = true;
        $("box-copy").hidden = true;
        $("box-stats").hidden = true;
        $("box-stats").textContent = "";
        $("box-diff").hidden = true;
        syncBoxActions();
        $("box-count").textContent = status.status ? `error ${status.status}` : "unavailable";
        if (bounds.poly && status.why) $("box-text").textContent = status.why; // the server says what is wrong with the polygon
        renderAreaComparison();
      }
    });
}

const maxRows = (boxes) => (boxes[0] && boxes[0].startsWith("poly") ? 65536 : 1000000); // the server's limits
// Without a version, and with the server's limit instead of the count: it gives the rows there are when it is clicked.
function exportHref(id, boxes, tq) {
  const it = state.time && $("export-time").checked ? "&include_time=1" : "";
  return `/api/datasets/${id}/export.csv?${boxes[0]}&limit=${maxRows(boxes)}${tq}${it}`;
}
function exportLink(id, boxes, n, tq) {
  const link = $("export"), copyBtn = $("box-copy"), rows = Math.min(n, maxRows(boxes));
  lastExport = { id, boxes, n, tq };
  link.hidden = n === 0 || boxes.length !== 1;
  copyBtn.hidden = boxes.length !== 1 || !!window.pageAddress; // in the browser reader no one else can ask at such an address
  $("export-time-wrap").hidden = link.hidden || !state.time;
  syncBoxActions();
  if (boxes.length === 2) $("box-text").textContent += " · across the 180° line: draw one box on each side to export";
  if (boxes.length === 1) {
    const apiPath = n > 0 ? exportHref(id, boxes, tq) : `/api/datasets/${id}/count?${boxes[0]}${tq}`;
    copyBtn.dataset.url = apiPath;
  }
  if (link.hidden) return;
  link.href = exportHref(id, boxes, tq);
  const wTag = state.compare ? "B, " : "";
  link.textContent = n > rows ? `Export CSV (${wTag}the first ${format(rows)} of ${format(n)} points, in file order)`
    : `Export CSV (${wTag}${format(n)} row${n === 1 ? "" : "s"})`;
  link.title = n > rows ? `At most ${format(rows)} rows, in Morton Z-order: the north-west part comes first. Draw smaller areas for the rest.`
    : "Streams chunked CSV in Morton Z-order (NW-first).";
}
$("export-time").addEventListener("change", () => {
  if (!lastExport || lastExport.boxes.length !== 1 || lastExport.n === 0) return;
  const href = exportHref(lastExport.id, lastExport.boxes, lastExport.tq);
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
    navigator.clipboard.writeText(text).then(() => flash("Copied!"), () => flash(fallbackCopy(text) ? "Copied!" : "Copy failed"));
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
  copyWithFeedback($("copy-link"), (window.pageAddress || location).href, "Copy link"); // the browser reader has its own
});
$("fit-view").addEventListener("click", () => {
  const d = state.current;
  if (!d) return;
  if (d.view) map.fitBounds([[d.view[1], d.view[0]], [d.view[3], d.view[2]]], { animate: false });
  else map.setView([0, 0], 1, { animate: false });
});

// Guide / "Use my data" modal with full keyboard focus trapping & background inertness.
let guidePrevFocus = null;
const MODAL_BG_IDS = ["map", "title", "time-section", "side", "panel-toggle"];
function setGuideBgInert(on) {
  for (const id of MODAL_BG_IDS) {
    const el = $(id);
    if (el) el.inert = on;
  }
}
function openGuide() {
  guidePrevFocus = document.activeElement;
  const totPts = state.datasets.reduce((s, d) => s + (d.points || 0), 0);
  const totBytes = state.datasets.reduce((s, d) => s + ((d.storage && d.storage.bytes) || 0), 0);
  const ram = $("rss-pill").textContent;
  const scale = totBytes > 0
    ? `Currently serving ${fmtCompact(totPts)} points across ${state.datasets.length} dataset${state.datasets.length === 1 ? "" : "s"} (${fmtBytes(totBytes)} on disk) in ${ram}.`
    : `Currently serving ${fmtCompact(totPts)} points in ${ram} — single C binary, zero database cluster.`;
  $("guide-scale").textContent = scale;
  setGuideBgInert(true);
  $("guide-modal").hidden = false;
  $("guide-btn").setAttribute("aria-expanded", "true");
  $("guide-close").focus();
}
function closeGuide() {
  $("guide-modal").hidden = true;
  setGuideBgInert(false);
  $("guide-btn").setAttribute("aria-expanded", "false");
  const target = guidePrevFocus && typeof guidePrevFocus.focus === "function" ? guidePrevFocus : $("guide-btn");
  guidePrevFocus = null;
  target.focus();
}
$("guide-btn").addEventListener("click", () => { if ($("guide-modal").hidden) openGuide(); else closeGuide(); });
$("guide-close").addEventListener("click", closeGuide);
$("guide-modal").addEventListener("click", (e) => { if (e.target === $("guide-modal")) closeGuide(); });
$("guide-copy").addEventListener("click", () => copyWithFeedback($("guide-copy"), $("guide-snippet").textContent, "Copy commands"));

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
    ? "Toggle Engine Inspector & dev telemetry (RSS includes v1 .gpt mmap pages)"
    : "Toggle Engine Inspector & dev telemetry (pure pread heap + CLOCK cache RSS)";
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
  const open = $("engine-details").open && document.body.classList.contains("dev");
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
  const turnOn = !document.body.classList.contains("dev") || (isMobile && !$("side").classList.contains("open"));
  document.body.classList.toggle("dev", turnOn);
  if (isMobile && turnOn) {
    $("side").classList.add("open");
    $("panel-toggle").setAttribute("aria-expanded", "true");
    $("panel-toggle").textContent = "Close";
  }
  det.open = turnOn;
  syncEnginePolling();
  if (turnOn) det.scrollIntoView({ block: "end" });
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
  if (ring) { ringClick(e); return; }
  if (drawing || justDrewBox) return;
  if ($("show-rings").checked && ringMarkers.length > 0 && !$("show-borders").checked) {
    for (const item of ringMarkers) {
      const pt = map.latLngToContainerPoint([item.h.lat, item.dispLon]);
      if (pt.distanceTo(e.containerPoint) <= 15) { item.fly(); return; }
    }
  }
  if (!$("show-borders").checked) return;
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

// Show a dataset: restore optional hash time/diff/contrast/box BEFORE emitting URL/counts so first fetches match.
function show(dataset, view, hashTime = null, hashBox = null) { // hashBox: [w, s, e, n], or a polygon's "lon,lat,..."
  invalidateScrub();
  cancelBench();
  clearTimeout(hashTimer);
  hashTimer = null;
  state.current = dataset;
  state.viewCount = null;
  state.tileError = false;
  $("export-time").checked = false;
  clearMortonInspector();
  invalidateHotspots(true);
  clearAreaA();
  $("bench-out").hidden = true;
  $("bench-btn").textContent = dataset.format === 2 ? "Prove it (warm + 304)" : "Prove it (v1 reload)";
  initTime(dataset, hashTime);
  clearBox(false);
  setDrawing(false);
  forgetHover();
  const disp = datasetDisplay(dataset);
  $("dataset-title").textContent = disp.title;
  $("file").textContent = `${dataset.id}.${dataset.format === 2 ? "gpt2" : "gpt"}`;
  $("points").textContent = format(dataset.points);
  $("dataset-sub").textContent = disp.unit;
  updateStorageMeta(dataset);
  updateInsightLine();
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
  heat = new Heat({ maxZoom: 24, maxNativeZoom: 24, tileSize: 256, zIndex: 2, className: "heat-layer", opacity: state.heatOpacity });
  heat.on("tileunload", (e) => e.tile.abort.abort());
  if ($("show-heat").checked) heat.addTo(map);
  state.committedWin = timeFilter();
  state.committedContrast = state.contrast;
  state.committedCompare = state.compare ? { ...state.compare } : null;
  state.committedQ = tileQueryString(map.getZoom(), state.committedWin, state.committedContrast, dataset, undefined, state.committedCompare);
  if (typeof hashBox === "string") selectPoly(hashBox);
  else if (hashBox) {
    const turn = turnTo((hashBox[0] + hashBox[2]) / 2), b = L.latLngBounds([[hashBox[1], hashBox[0] + turn], [hashBox[3], hashBox[2] + turn]]);
    box = L.rectangle(b, { color: "#4fd1b5", weight: 1.5, fillOpacity: 0.09, interactive: false }).addTo(map);
    boxBounds = b;
  }
  updateView(true);
  if (boxBounds) countBox(boxBounds, true);
  askHover();
  if (engineReady) refreshEngine();
}

// Parse `#id/z/lat/lon[?t0=S&t1=S[&t0b=S&t1b=S]][&contrast=1][&box=w,s,e,n | &poly=lon,lat,...]` safely.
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
    const t0s = p.getAll("t0"), t1s = p.getAll("t1"), t0bs = p.getAll("t0b"), t1bs = p.getAll("t1b");
    const cs = p.getAll("contrast"), bs = p.getAll("box");
    const isInt = (s) => /^-?(0|[1-9][0-9]*)$/.test(s);
    let hasWindow = false, hasDiff = false, t0 = 0, t1 = 0, t0b = 0, t1b = 0;
    if (t0s.length === 1 && t1s.length === 1 && isInt(t0s[0]) && isInt(t1s[0])) {
      t0 = Number(t0s[0]); t1 = Number(t1s[0]);
      if (Number.isSafeInteger(t0) && Number.isSafeInteger(t1) && t0 <= t1) hasWindow = true;
    }
    if (hasWindow && t0bs.length === 1 && t1bs.length === 1 && isInt(t0bs[0]) && isInt(t1bs[0])) {
      t0b = Number(t0bs[0]); t1b = Number(t1bs[0]);
      if (Number.isSafeInteger(t0b) && Number.isSafeInteger(t1b) && t0b <= t1b) hasDiff = true;
    }
    const contrast = cs.length === 1 && cs[0] === "1";
    if (hasWindow || contrast) hashTime = { hasWindow, hasDiff, t0, t1, t0b, t1b, contrast };
    if (bs.length === 1) {
      const rawParts = bs[0].split(",");
      const parts = rawParts.map(Number);
      if (rawParts.length === 4 && rawParts.every((s) => s.trim() !== "") && parts.every(Number.isFinite) &&
          parts[0] >= -180 && parts[2] <= 180 && parts[0] <= parts[2] &&
          parts[1] >= -MAX_LAT && parts[3] <= MAX_LAT && parts[1] <= parts[3]) {
        hashBox = parts;
      }
    }
    // A polygon: plain numbers on the map. The server judges the rest, and its message is shown.
    const ps = p.getAll("poly");
    if (ps.length === 1 && !bs.length && /^(-?\d+(\.\d+)?,){5,}-?\d+(\.\d+)?$/.test(ps[0]) &&
        ps[0].split(",").every((t, i, all) => all.length % 2 === 0 && Math.abs(t) <= (i % 2 ? MAX_LAT : 180))) {
      hashBox = ps[0];
    }
  }
  return { id, view, hashTime, hashBox };
}

function syncBaseLight() {
  const light = $("light-base").checked;
  const el = base && base.getContainer();
  if (el) el.classList.toggle("base-light", light);
  $("map").classList.toggle("heat-light", light);
}
$("show-heat").addEventListener("change", (e) => {
  if (e.target.checked) { heat.addTo(map); heat.setOpacity(state.heatOpacity); scheduleScrubFrame(); }
  else { invalidateScrub(); map.removeLayer(heat); if (playing) onPlayFrameCommitted(false); }
});
$("show-base").addEventListener("change", (e) => {
  if (!base) return;
  if (e.target.checked) { base.addTo(map); syncBaseLight(); }
  else map.removeLayer(base);
});
$("light-base").addEventListener("change", syncBaseLight);
$("heat-opacity").addEventListener("input", (e) => {
  const pct = Math.min(100, Math.max(25, Number(e.target.value) || 90));
  state.heatOpacity = pct / 100;
  $("heat-opacity-val").textContent = `${pct}%`;
  if (heat) heat.setOpacity(state.heatOpacity);
});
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
  if (!open) { $("engine-details").open = false; document.body.classList.remove("dev"); syncEnginePolling(); }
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
    const disp = datasetDisplay(d);
    const button = document.createElement("button");
    button.dataset.id = d.id;
    button.textContent = disp.btn;
    if (d.time) button.classList.add("has-time");
    const sz = d.storage && d.storage.bytes ? ` · ${fmtBytes(d.storage.bytes)}` : "";
    const tm = d.time ? " · timed" : "";
    button.title = `${disp.title} (${format(d.points)} ${disp.unit}${sz}${tm})`;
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
  .then(({ datasets, basemap: bm }) => {
    // serve --basemap: absent means OpenStreetMap, null none at all. The credit is text, so Leaflet gets it escaped.
    if (bm === null) $("show-base").parentElement.style.display = $("light-base").parentElement.style.display = "none";
    else {
      base = L.tileLayer(bm ? bm.url : "https://tile.openstreetmap.org/{z}/{x}/{y}.png", {
        maxNativeZoom: 19, maxZoom: 24, className: "base-dark", zIndex: 1,
        attribution: bm ? bm.credit.replace(/&/g, "&amp;").replace(/</g, "&lt;")
          : '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors',
      }).addTo(map);
    }
    start(datasets);
  }, (error) => showError(`Can't load the dataset list: ${error.message}`));

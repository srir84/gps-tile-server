// app.js: gpstiles v2.3 map-first interactive analytics UI:
// human dataset cards, auto-discovered Hotspots & map rings, wide bottom Timeline Dock with Peak Finder,
// exact C diverging Time Diff (Compare A vs B), Area A vs Area B comparison, opacity & cursor tooltip,
// 60 fps tile scrubbing, and collapsible Engine Inspector (/metrics + /healthz + Prove it).
// The map is painted here, from the exact number of points of each pixel or each zone: hovering, the points on the screen, other colors
// and the difference of two times need no request.
"use strict";
if (performance && typeof performance.setResourceTimingBufferSize === "function") {
  try { performance.setResourceTimingBufferSize(2000); } catch {}
}

const state = {
  datasets: [], current: null, time: null, contrast: false, hist: null, boxHist: null,
  histMode: "shape", // "shape" (peak-normalized) | "abs" (shared absolute max)
  compare: null,     // null or Window A, as from windowOf() (active brush is Window B)
  areaA: null,       // null or { bounds, boxes, rect, count, km2, dens }
  hotspots: [],      // last /hotspots response items
  peaks: [],         // top local maxima bins on current sparkline
  viewCount: null,   // last exact points-in-view integer
  heatOpacity: 0.9,
  committedQ: "", committedWin: null, committedContrast: false, committedCompare: null, // what the map shows
  behind: "", // or why the map doesn't show the time that is set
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
map.createPane("zones");
let base = null; // the base map: none until /api/datasets names it
const ringLayer = L.layerGroup().addTo(map);

// A window lasts from the first second of its first step to the last second of its last one. But where the points' seconds are known, a link's window may
// begin and end at any second: that is t.linked, for as long as the sliders stay where the link put them.
function windowOf(fromIdx, toIdx, t = state.time) {
  return t.linked && t.linked.fromIdx === fromIdx && t.linked.toIdx === toIdx ? t.linked
    : { t0: t.min + fromIdx * t.step, t1: t.min + (toIdx + 1) * t.step - 1, fromIdx, toIdx };
}
// Another window than the link's: that one is gone for good, also if the sliders come back to its steps.
function forgetLinked(t = state.time) {
  if (t.linked !== windowOf(t.fromIdx, t.toIdx)) t.linked = null;
}
const byTheSecond = () => state.time.step < 60 || [state.time.linked, state.compare].some((w) => w && w.linked); // short times name seconds, too
function compareWindowA(cmp = state.compare) {
  return state.time && cmp;
}
function compareWindowB(cmp = state.compare, t = state.time) {
  return t && cmp ? windowOf(t.fromIdx, t.toIdx, t) : null;
}
// The queries of a tile's numbers: "?t0=&t1=&v=", or to compare two of them: first that of window B, then that of A.
function tileQueries(win = timeFilter(), cmp = state.compare, ds = state.current) {
  const one = (w) => {
    const parts = w ? [`t0=${w.t0}`, `t1=${w.t1}`] : [];
    if (ds.v) parts.push(`v=${ds.v}`);
    return parts.length ? `?${parts.join("&")}` : "";
  };
  return cmp && state.time ? [one(win), one(compareWindowA(cmp))] : [one(win)];
}
const tilePath = (ds, key, query) => (key === "zones" // see "Zones" below
  ? `/api/datasets/${ds.id}/zonal?${zones.query}&${query.slice(1).replace("v=", "snapshot=")}` : `/tiles/${ds.id}/${key}.counts${query}`);

// ---- Painting: numbers of points become colors. What the page's address says of it: &palette=NAME&top=PERCENT&least=POINTS ----
const PALETTES = { // from few points to many, evenly spaced on a log scale; the first one is the server's own (src/render.c)
  heat: [0x8c2981, 0xb73779, 0xde4968, 0xfe9f6d, 0xfcfdbf], viridis: [0x414487, 0x2a788e, 0x22a884, 0x7ad151, 0xfde725],
  ice: [0x1e5a9c, 0x2f8fd0, 0x62c3e8, 0xb3e6f5, 0xffffff], ink: [0xf2a65a, 0xe4572e, 0xb3202a, 0x6f1030, 0x2b0a1e],
};
const FEWER = [0x1d4ed8, 0x38bdf8, 0xe0f2fe], MORE = [0xb91c1c, 0xf97316, 0xfef08a];
const paint = { palette: "heat", top: 1, least: 1 };
// Up to and from how many points the color is the darkest and the brightest. For a pixel 1, and the most there are at this zoom. With
// "Scale", and to compare, the share of that for the length of the window. The slider under the legend lowers the upper one.
function scaleFor(z, win, contrastOn, cmp) {
  const t = state.time, w = win || { fromIdx: 0, toIdx: t && t.maxBucket };
  let most = zonesFilled() ? zones.top : state.current.max_pixel[Math.min(z, 24)] || 1;
  if (t && (cmp || (contrastOn && win))) {
    const all = t.maxBucket + 1, end = t.min + all * t.step;
    const steps = (one) => (one.linked ? Math.max((Math.min(one.t1 + 1, end) - Math.max(one.t0, t.min)) / t.step, 0) : one.toIdx - one.fromIdx + 1);
    const width = Math.max(steps(w), cmp ? steps(cmp) : 0);
    if (width < all) most = (most * width) / all;
  }
  if (zonesFilled()) return [most / zones.span, (most / zones.span) * zones.span ** paint.top];
  return [1, Math.round(Math.max(1, Math.round(most)) ** paint.top)];
}
const topFor = (...of) => scaleFor(...of)[1];
const committedScale = () => scaleFor(map.getZoom(), state.committedWin, state.committedContrast, state.committedCompare);
const committedTop = () => committedScale()[1];
const shareOf = (n, top, low = 1) => (top > low ? Math.min(Math.log(n / low) / Math.log(top / low), 1) : 1); // where between the two a number is
function updateLegend() {
  if (!state.current) return;
  const [low, top] = committedScale(), diffOn = !!state.committedCompare, least = Math.min(Math.max(paint.least, low), top);
  const from = least < top ? Math.min(shareOf(least, top, low), 0.9999) : 0.9999; // where on the palette the bar begins
  const filled = zonesFilled(), per = filled ? (zones.perKm2 ? "KM²" : "ZONE") : "PIXEL", show = filled ? fmtDensity : format;
  document.body.classList.toggle("compare-map", diffOn);
  $("legend-bar").classList.toggle("diff-bar", diffOn);
  $("palette").disabled = diffOn;
  $("legend-bar").style.background = diffOn ? ""
    : `linear-gradient(90deg, ${PALETTES[paint.palette].map((c, i) => `#${c.toString(16).padStart(6, "0")} ${(100 * (i / 4 - from)) / (1 - from)}%`).join(", ")})`;
  $("legend-title").textContent = diffOn ? `CHANGE (B − A PER ${per})` : `POINTS PER ${per}`;
  $("legend-note").textContent = (paint.least > 1 ? `Hidden: ${diffOn ? "changes under" : "fewer than"} ${format(paint.least)}. ` : "") + (diffOn
    ? `Blue = fewer · transparent = unchanged${paint.least > 1 ? " or hidden" : ""} · Red/Yellow = surge.`
    : filled ? "Log scale · the same at every zoom." : "Log scale · identical across all tiles at this zoom.");
  $("legend-min").textContent = diffOn ? `-${fmtCompact(top)}` : (low < least || !filled ? "" : "≤ ") + show(least);
  $("legend-mid").textContent = diffOn ? "0" : top >= 100 * least ? show(filled ? Math.sqrt(top * least) : Math.round(Math.sqrt(top * least))) : "";
  $("legend-max").textContent = diffOn ? `+${fmtCompact(top)}` : show(top);
  for (const [id, n] of [["paint-least", paint.least], ["paint-top", top]]) {
    $(`${id}-val`).textContent = fmtCompact(n);
    $(id).setAttribute("aria-valuetext", `${show(n)} points`);
  }
}

// Numbers up to 4,095 have their place in a table of colors. For the graphics card it goes on: with one of 256 places for each doubling
// up to 2^32 (the upper bits of the number as a 32-bit float), or for changes with their 32 shades; `edges` says from which change on
// the next one begins. The table's second half is for a decrease.
const FINE = 4096, SLOTS = 9216, SKIP = 31488, colors = new Uint32Array(2 * SLOTS), edges = new Uint32Array(31);
const asFloat = new Float32Array(1), asBits = new Uint32Array(asFloat.buffer);
let colorsFor = "", colorFor; // (a number, whether it is a decrease) -> its color
const HALF_UP = 1e-9, nearest = (v) => Math.round(v + HALF_UP); // as in src/render.h
function colorOf(stops, t) { // as in src/render.c; a pixel's bytes are red, green, blue, 255
  const at = t * (stops.length - 1), i = Math.min(Math.floor(at), stops.length - 2);
  let color = 255;
  for (let shift = 0; shift < 24; shift += 8) {
    const a = (stops[i] >> shift) & 255, b = (stops[i + 1] >> shift) & 255;
    color = color * 256 + nearest(a + (b - a) * (at - i));
  }
  return color;
}
function mixColors(top, diff) {
  const shade = (n) => nearest(shareOf(n, top) * 31);
  colorFor = (n, less) => (diff ? colorOf(less ? FEWER : MORE, shade(n) / 31) : colorOf(PALETTES[paint.palette], shareOf(n, top)));
  for (let i = 1; i < (gl ? SLOTS : FINE); i++) {
    asBits[0] = ((i + SKIP) << 15) + 16384; // the middle of the numbers with this place
    const n = i < FINE ? i : diff ? top ** ((i - FINE) / 31) : asFloat[0];
    colors[i] = colorFor(n);
    if (diff) colors[SLOTS + i] = colorFor(n, true);
  }
  edges.fill(0);
  for (let k = 0; diff && gl && k < 31; k++) {
    let n = Math.max(Math.floor(top ** ((k + 0.5 - HALF_UP) / 31)) - 2, 1);
    while (n < 2 ** 32 - 1 && shade(n) <= k) n++;
    edges[k] = Math.min(n, 2 ** 32 - 1);
  }
}
const VERTEX = `#version 300 es
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1); }`; // one triangle over it all
const FRAGMENT = `#version 300 es
precision highp float; precision highp int; precision highp usampler2D;
uniform usampler2D now, before; uniform highp sampler2D colors; uniform uint least, edges[31]; out vec4 color;
void main() {
  ivec2 at = ivec2(gl_FragCoord.x, 256. - gl_FragCoord.y);
  uint b = texelFetch(now, at, 0).r, a = texelFetch(before, at, 0).r, n = b > a ? b - a : a - b;
  uint i = n;
  if (n >= ${FINE}u) {
    i = edges[0] > 0u ? ${FINE}u : min((floatBitsToUint(float(n)) >> 15) - ${SKIP}u, ${SLOTS - 1}u);
    for (int k = 0; k < 31 && edges[0] > 0u; k++) if (n >= edges[k]) i++;
  }
  if (b < a) i += ${SLOTS}u;
  color = n < least ? vec4(0) : texelFetch(colors, ivec2(i & 1023u, i >> 10), 0);
}`;
let gl; // the graphics card's painter: undefined before the first tile, null if there is none
function startPainter() {
  const canvas = document.createElement("canvas");
  canvas.width = canvas.height = 256;
  gl = canvas.getContext("webgl2", { antialias: false, depth: false, failIfMajorPerformanceCaveat: true });
  if (!gl) return;
  // Some browsers offer one all the same that the processor computes. The loop is faster.
  const info = gl.getParameter(gl.RENDERER) === "WebKit WebGL" && gl.getExtension("WEBGL_debug_renderer_info");
  if (/swiftshader|llvmpipe|softpipe|software|basic render/i.test(gl.getParameter(info ? info.UNMASKED_RENDERER_WEBGL : gl.RENDERER))) { gl = null; return; }
  const program = gl.createProgram();
  for (const [type, source] of [[gl.VERTEX_SHADER, VERTEX], [gl.FRAGMENT_SHADER, FRAGMENT]]) {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    gl.attachShader(program, shader);
  }
  gl.linkProgram(program);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) { gl = null; return; }
  gl.useProgram(program);
  gl.least = gl.getUniformLocation(program, "least");
  gl.edges = gl.getUniformLocation(program, "edges");
  ["now", "before", "colors"].forEach((name, i) => {
    gl.uniform1i(gl.getUniformLocation(program, name), i);
    gl.activeTexture(gl.TEXTURE0 + i);
    gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
  });
  canvas.addEventListener("webglcontextlost", () => { // the computer slept, or its driver was restarted: once more from the start
    gl = undefined;
    colorsFor = "";
    for (const { el } of Object.values(heat._tiles)) el.look = "";
    repaint();
  });
}
const NOTHING = new Uint8Array(1);
function toCard(unit, numbers) {
  const [inside, type] = { 1: ["R8UI", "UNSIGNED_BYTE"], 2: ["R16UI", "UNSIGNED_SHORT"], 4: ["R32UI", "UNSIGNED_INT"] }[numbers.BYTES_PER_ELEMENT];
  const side = numbers.length > 1 ? 256 : 1;
  gl.activeTexture(gl.TEXTURE0 + unit);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl[inside], side, side, 0, gl.RED_INTEGER, gl[type], numbers);
}
let picture = null;
function paintTile(el) {
  const [now, before] = el.parts.map((part) => part.counts), to = el.firstChild.getContext("2d");
  if (gl && el.parts.every((part) => part.max < 2 ** 32 - 1)) {
    toCard(0, now);
    toCard(1, before || NOTHING);
    gl.uniform1ui(gl.least, paint.least);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    to.globalCompositeOperation = "copy";
    to.drawImage(gl.canvas, 0, 0);
    return;
  }
  picture = picture || new ImageData(256, 256);
  const pixels = new Uint32Array(picture.data.buffer);
  for (let i = 0; i < pixels.length; i++) {
    const change = before ? now[i] - before[i] : now[i], n = Math.abs(change);
    pixels[i] = n < paint.least ? 0 : n < FINE ? colors[change < 0 ? SLOTS + n : n] : colorFor(n, change < 0);
  }
  to.putImageData(picture, 0, 0);
}
// Paints those of the tiles whose numbers or colors are new.
function draw(tiles, top, diff) {
  const wanted = `${top} ${diff} ${paint.palette}`, look = `${wanted} ${paint.least}`;
  for (const el of tiles) {
    if (!el.parts || el.look === look) continue;
    if (gl === undefined) startPainter();
    if (colorsFor !== wanted) {
      colorsFor = wanted;
      mixColors(top, diff);
      if (gl) {
        gl.activeTexture(gl.TEXTURE2);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1024, 2 * SLOTS / 1024, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(colors.buffer));
        gl.uniform1uiv(gl.edges, edges);
      }
    }
    paintTile(el);
    el.look = look;
    el.classList.remove("failed");
  }
}
const heatOn = () => !!heat && map.hasLayer(heat);
const heatTiles = () => (heatOn() ? heat._tiles : {});
// The tiles with the numbers that the map shows, also those a little outside of the screen.
const shownTiles = () => Object.values(heatTiles()).filter((t) => t.current && t.el.parts && t.el.dataset.q === state.committedQ).map((t) => t.el);
let repainting = 0;
function repaint() { // in other colors
  repainting = repainting || requestAnimationFrame(() => {
    repainting = 0;
    if (!state.current) return;
    paintMap();
    updateLegend();
  });
}
function paintMap() {
  draw(shownTiles(), committedTop(), !!state.committedCompare);
  if (zones) { zones._redraw(); listZones(); }
}
const leastAt = (i) => [1, 2, 3, 5][i % 4] * 10 ** (i >> 2); // 1, 2, 3, 5, 10, 20 ...
function readPaint() {
  paint.palette = $("palette").value;
  paint.top = $("paint-top").value / 100;
  paint.least = leastAt(Number($("paint-least").value));
}
function setPaint(asked) { // what the address says; whatever makes no sense there is as if it weren't there
  const number = (name, other) => (/^\d{1,9}$/.test(asked.get(name)) ? Number(asked.get(name)) : other);
  $("palette").value = asked.get("palette");
  if ($("palette").selectedIndex < 0) $("palette").selectedIndex = 0;
  $("paint-top").value = number("top", 100);
  let i = 0;
  while (i < $("paint-least").max && leastAt(i + 1) <= number("least", 1)) i++;
  $("paint-least").value = i;
  readPaint();
}
for (const id of ["palette", "paint-top", "paint-least"]) {
  $(id).addEventListener("input", () => { readPaint(); repaint(); writeAddress(false); });
}

// ---- Versions: a dataset may get new data while the page is open ----
// Counts and histograms ask for the version that the page shows, and are refused (409) if the server has another one by now.
const pinned = (ds) => (ds.v ? `&snapshot=${ds.v}` : "");
// Tiles and hotspots say of which version they are. What is of another one isn't shown: /api/datasets is read again, twice a second at
// most. If there is a new version, everything is counted and drawn anew, and whoever waits here gets an AbortError.
let checking = null, checkedAt = -500, refusals = 0; // refusals in a row, although the list names the version that was asked for
async function sameVersion(ds, refused) {
  checking = checking || (async () => {
    await new Promise((resolve) => setTimeout(resolve, checkedAt + 500 - performance.now()));
    checkedAt = performance.now();
    return (await (await fetch("/api/datasets")).json()).datasets;
  })().finally(() => { checking = null; });
  const list = await checking, fresh = list.find((d) => d.id === ds.id);
  if (state.current === ds) {
    state.datasets = list;
    if (fresh && fresh.v !== ds.v) refusals = 0;
    if (fresh && (fresh.v !== ds.v || (refused && refusals++ < 5))) showVersion(fresh);
  }
  if (state.current !== ds) throw new DOMException("another version", "AbortError");
}
const TWO_VERSIONS = "the server gives out two versions of this data";
function recount(ds) { // after a 409: nothing else would ask again
  if (state.current !== ds) return;
  sameVersion(ds, true).then(() => showError(TWO_VERSIONS), (e) => { if (e.name !== "AbortError") setTimeout(recount, 2000, ds); });
}
async function fetchOf(ds, path, signal) { // an answer of the version that the page shows
  let v;
  for (let tries = 6; tries; tries--) {
    const response = await fetch(path, { signal }), { headers } = response;
    // Only an answer of the version in its address may be kept for ever: so one from an older program's time, which doesn't name it, is right.
    v = headers.get("X-Snapshot") || (/immutable/.test(headers.get("Cache-Control")) ? ds.v : undefined);
    if (!response.ok || v === ds.v) return response;
    await sameVersion(ds);
  }
  throw new Error(v ? TWO_VERSIONS : "the answers don't say of which version of the data they are");
}
function showVersion(fresh) {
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
  $("points").textContent = format(fresh.points);
  titleButtons();
  updateStorageMeta(fresh);
  initTime(fresh, curHash);
  const wanted = wantedZones();
  if (wanted.name) void findZones(fresh, wanted);
  updateView(true);
  if (box && boxBounds) countBox(boxBounds, true);
  if (state.areaA) refreshAreaA();
  askHover();
  scheduleScrubFrame();
}

// ---- Tiles: www/unpack.js unpacks them, and the last 32 MiB of them stay here ----
const KEEP_BYTES = 32 << 20, kept = new Map(); // address -> tile, the one used last at the end
let keptBytes = 0;
const unpackAt = new URL("unpack.js", document.currentScript.src), unpackers = []; // two of {worker, jobs}
let lastUnpacked = 0, patience = 60000; // ms for a tile, from the request to its numbers
function unpacker(i) {
  if (unpackers[i]) return unpackers[i];
  const worker = new Worker(unpackAt), jobs = new Map();
  worker.onmessage = ({ data: { id, tile, error } }) => {
    const [done, failed] = jobs.get(id);
    jobs.delete(id);
    if (tile) done(tile); else failed(new Error(error));
  };
  worker.onerror = () => { // it can't be started, has ended or doesn't answer: the next tile tries it with another one
    delete unpackers[i];
    worker.terminate();
    for (const [, failed] of jobs.values()) failed(new Error("unpack.js doesn't run"));
  };
  return (unpackers[i] = { worker, jobs });
}
try { unpacker(0); unpacker(1); } catch {} // now, so that they are ready for the first tiles
const unpack = (file, path, signal) => new Promise((done, failed) => {
  const id = ++lastUnpacked, { worker, jobs } = unpacker(id % 2);
  jobs.set(id, [done, failed]);
  signal.addEventListener("abort", () => { if (jobs.has(id) && signal.reason.name === "TimeoutError") worker.onerror(); });
  worker.postMessage({ id, file, path }, [file]);
});
async function fetchNumbers(ds, path, signal, told) {
  const url = new URL(path, location.origin).href, seen = told ? prepResourceTiming(url) : 0, asked = performance.now();
  const response = await fetchOf(ds, path, signal);
  if (!response.ok) {
    if (told) logRequest(response.status, path, "");
    if (response.status === 409) await sameVersion(ds, true); // only zones are asked for by version
    throw new Error(`HTTP ${response.status}`);
  }
  const tile = path.startsWith("/api/") ? numbersOfZones(await response.json()) : await unpack(await response.arrayBuffer(), path, signal);
  const { headers } = response;
  Object.assign(tile, { path, headers });
  if (told) told(tile, path, performance.now() - asked, wasServedFromBrowserCache(url, asked, seen));
  if (ds.v && !kept.has(path)) {
    kept.set(path, tile);
    keptBytes += tile.counts.byteLength;
    for (const [old, { counts }] of kept) {
      if (keptBytes <= KEEP_BYTES) break;
      kept.delete(old);
      keptBytes -= counts.byteLength;
    }
  }
  return tile;
}
// The numbers of a tile: {counts, points, max, path, headers}. Who asks for the same tile at the same time shares one request; it ends when
// nobody waits for it any more. `told` hears of the request, if it is a new one.
const coming = new Map(); // address -> {tile, users, over, stop}
function numbersOf(ds, path, signal, told) {
  const tile = kept.get(path);
  if (tile) { // now it's the one used last
    kept.delete(path);
    kept.set(path, tile);
    return tile;
  }
  let job = coming.get(path);
  if (!job) {
    const stop = new AbortController();
    const late = setTimeout(() => stop.abort(new DOMException("no answer for too long", "TimeoutError")), patience);
    const over = () => { clearTimeout(late); if (coming.get(path) === job) coming.delete(path); };
    // Safari's fetch() fails with an AbortError whatever the reason is, and Firefox's in the middle of an answer.
    const tile = fetchNumbers(ds, path, stop.signal, told).catch((e) => {
      throw stop.signal.aborted && e.name === "AbortError" ? stop.signal.reason : e;
    });
    job = { users: 0, over, stop, tile };
    coming.set(path, job);
    job.tile.then(over, over);
  }
  job.users++;
  return new Promise((done, failed) => {
    job.tile.then(done, failed);
    signal.addEventListener("abort", () => {
      failed(signal.reason);
      if (--job.users === 0) { job.over(); job.stop.abort(); }
    }, { once: true });
  });
}
function fillTile(el, q, parts) {
  el.abort.abort(); // if its own request is still under way, a frame was faster
  el.parts = parts;
  el.look = "";
  el.dataset.q = q;
  delete el.dataset.pendingQ;
  el.dataset.points = String(parts[0].points);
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

const Heat = L.GridLayer.extend({
  _getTiledPixelBounds(center) { // Leaflet rounds down here but not for the map, whose last pixels then have no tile now and then
    return map._animatingZoom || map.getZoom() !== this._tileZoom ? L.GridLayer.prototype._getTiledPixelBounds.call(this, center) : map.getPixelBounds();
  },
  createTile(coords, done) {
    const tile = document.createElement("div"), canvas = document.createElement("canvas");
    tile.className = "heat-tile";
    canvas.width = canvas.height = 256;
    canvas.addEventListener("contextrestored", () => { tile.look = ""; repaint(); }); // the browser has lost its picture
    tile.append(canvas);
    // A new tile is of the time that the map shows, even if another one is set by now: that comes with a frame, for all tiles at once.
    const ds = state.current, key = `${coords.z}/${coords.x}/${coords.y}`;
    const queries = tileQueries(state.committedWin, state.committedCompare), q = queries.join(" ");
    tile.dataset.tile = key;
    tile.dataset.q = "";
    tile.dataset.pendingQ = q;
    if ($("show-borders").checked) tile.classList.add("tile-border");
    tile.abort = new AbortController();
    // Leaflet hears of a tile once, and only if it still has it. It fades a tile in, but not one that comes with a frame.
    tile.ready = (error, atOnce) => {
      const mine = Object.values(this._tiles).find((t) => t.el === tile);
      if (mine && !mine.loaded) done(error, tile);
      if (mine && atOnce) { mine.loaded = 1; tile.style.opacity = ""; }
    };
    const told = (numbers, path, ms, fromCache) => {
      const st = parseServerTiming(numbers.headers.get("Server-Timing"));
      logRequest(200, path, `${format(numbers.points)} pts`);
      if ($("health-dot").classList.contains("bad")) refreshEngine();
      if (fromCache) updateLatency(ms, "Last tile", "cache");
      else if (st) { recordServerTiming(st); updateLatency(st.durMs, "Last tile", "srv"); }
      else updateLatency(ms, "Last tile", "");
    };
    Promise.all(queries.map((query) => numbersOf(ds, tilePath(ds, key, query), tile.abort.signal, told))).then((parts) => {
      if (tile.dataset.pendingQ !== q) return;
      fillTile(tile, q, parts);
      if (q === state.committedQ) draw([tile], topFor(coords.z, state.committedWin, state.committedContrast, state.committedCompare), !!state.committedCompare);
      hideError();
      refreshMortonIfVisible(key);
      tile.ready();
    }, (error) => {
      if (tile.dataset.pendingQ !== q || error.name === "AbortError") return;
      delete tile.dataset.pendingQ;
      tile.classList.add("failed"); // it must not look like a place without points
      if (error instanceof TypeError) {
        logRequest("ERR", tilePath(ds, key, queries[0]), "failed");
        $("health-dot").classList.remove("ok");
        $("health-dot").classList.add("bad");
        $("rss-pill").textContent = "offline";
      }
      showTileError(error);
      tile.ready(error);
    });
    return tile;
  },
});
const showTileError = (error) =>
  showError(error instanceof TypeError ? "Tile requests fail: is the server running?" : `Tile error: ${error.message}`);
let heat = null;

// ---- Zones: areas out of a .gpzone file, such as a city's districts, whose points `gpstiles zones` has counted for each step of time. For
// the timeline's frames they are one more tile, that has a number for each zone instead of each pixel. Under the heat map only their
// borders are drawn. ----
let zones = null, zoneSets = [], zonesAsked = 0; // the set that is shown, those there are, and how often one was asked for
let zonesComing = null; // what openZones() is to open, until it has
const wantedZones = () => zonesComing || (zones ? zones.wanted() : {});
const zonesFilled = () => !!zones && !heatOn();
const numbersOfZones = ({ points, counts }) => ({ points: points[0], counts: Float64Array.from(counts, (zone) => zone.points[0]) });
function readZones(file) { // docs/FORMAT.md §8: names, then corners in units of a 2^32nd of the world, each as the way from the one before
  const bytes = new Uint8Array(file), text = new TextDecoder();
  let at = 64, x = 0, y = 0;
  const next = () => {
    let n = 0, scale = 1, byte;
    do { byte = bytes[at++]; n += (byte % 128) * scale; scale *= 128; } while (byte > 127);
    return n;
  };
  const way = () => { const n = next(); return n % 2 ? -(n + 1) / 2 : n / 2; };
  const word = () => { const size = next(); at += size; return text.decode(bytes.subarray(at - size, at)); };
  const many = (make) => Array.from({ length: next() }, make);
  const list = Array.from({ length: new DataView(file).getUint32(12, true) }, (_, i) => ({
    i, id: word(), name: word(),
    size: 0, // twice what its rings enclose on the map
    get km2() { return (this.measured ??= areaKm2(this.polygons)); }, // seldom needed, and takes a while for many corners
  }));
  for (const zone of list) {
    const box = (zone.box = [WORLD, WORLD, 0, 0]);
    zone.name = zone.name || zone.id;
    zone.polygons = many(() => many(() => {
      const ring = new Float64Array(2 * next());
      let size = 0;
      for (let i = 0; i < ring.length; i += 2) {
        ring[i] = x += way();
        ring[i + 1] = y += way();
        if (i) size += (ring[i - 2] - ring[0]) * (y - ring[1]) - (x - ring[0]) * (ring[i - 1] - ring[1]);
        box[0] = Math.min(box[0], x);
        box[1] = Math.min(box[1], y);
        box[2] = Math.max(box[2], x);
        box[3] = Math.max(box[3], y);
      }
      zone.size += Math.abs(size);
      return ring;
    }));
  }
  return list;
}
function within(rings, x, y) {
  let odd = false;
  for (const ring of rings) {
    for (let i = 0, j = ring.length - 2; i < ring.length; j = i, i += 2) {
      const y0 = ring[i + 1], y1 = ring[j + 1];
      if (y0 > y !== y1 > y && x < ((ring[j] - ring[i]) * (y - y0)) / (y1 - y0) + ring[i]) odd = !odd;
    }
  }
  return odd;
}
const Zones = L.Canvas.extend({ // one picture a little larger than the map; L.Canvas keeps it in its place
  options: { pane: "zones" },
  getEvents() {
    return { ...L.Canvas.prototype.getEvents.call(this), move: () => { // before the picture ends
      const min = map.containerPointToLayerPoint([0, 0]), view = L.bounds(min, min.add(map.getSize()));
      if (!map._animatingZoom && !this._bounds.contains(view)) this._update();
    } };
  },
  _update() {
    if (map._animatingZoom && this._bounds) return; // as in L.Canvas: meanwhile it is the picture before that gets larger or smaller
    this.scale = 2 ** (map.getZoom() - 24);
    this.origin = map.getPixelOrigin();
    this.seen = null;
    L.Canvas.prototype._update.call(this);
  },
  see() { // the polygons in the picture, large zones first; in each copy of the world that is there
    const { scale, origin } = this, { min, max } = this._bounds, across = WORLD * scale, seen = [];
    for (const zone of this.order) {
      const [x0, y0, x1, y1] = zone.box.map((v) => v * scale);
      if (y1 < origin.y + min.y || y0 > origin.y + max.y) continue;
      const last = Math.floor((origin.x + max.x - x0) / across);
      for (let turn = Math.ceil((origin.x + min.x - x1) / across); turn <= last; turn++) {
        // Canvases count in 32-bit floats: what reaches far beyond the picture is cut.
        const near = Math.max(x1 - x0, y1 - y0) > 2 ** 20 && L.bounds(min.subtract([99, 99]), max.add([99, 99]));
        for (const rings of zone.polygons) seen.push({ zone, path: this.path(rings, origin.x - turn * across, origin.y, near) });
      }
    }
    return seen;
  },
  path(rings, left, top, near) {
    const path = new Path2D();
    for (const ring of rings) {
      let points = [], p = { x: Infinity, y: 0 };
      for (let i = 0; i < ring.length; i += 2) { // without the corners that lie on the same spot
        const x = ring[i] * this.scale - left, y = ring[i + 1] * this.scale - top;
        if (Math.abs(x - p.x) >= 0.5 || Math.abs(y - p.y) >= 0.5) points.push((p = { x, y }));
      }
      if (near) points = L.PolyUtil.clipPolygon(points, near);
      points.forEach(({ x, y }, i) => (i ? path.lineTo(x, y) : path.moveTo(x, y)));
      if (points.length) path.closePath();
    }
    return path;
  },
  _draw() {
    const ctx = this._ctx, colors = this.colors();
    this.seen = this.seen || this.see();
    ctx.lineJoin = "round";
    ctx.strokeStyle = "#94a3b8"; // zones without a color
    for (const { zone, path } of this.seen) {
      ctx.fillStyle = colors[zone.i];
      if (colors[zone.i]) ctx.fill(path, "evenodd"); else ctx.stroke(path);
    }
    ctx.strokeStyle = "#0e1117b0";
    for (const { zone, path } of this.seen) if (colors[zone.i]) ctx.stroke(path);
    ctx.lineWidth = 2.5;
    ctx.strokeStyle = "#fff";
    for (const { zone, path } of this.seen) if (zone === this.hot) ctx.stroke(path);
    ctx.lineWidth = 1;
  },
  point(zone) { // its border stands out
    if (zone === this.hot) return;
    this.hot = zone;
    this._redraw();
  },
  numbers() { return this.el.dataset.q === state.committedQ ? this.el.parts.map((part) => part.counts) : null; },
  value(zone, n) { return this.perKm2 ? n / (zone.km2 || Infinity) : n; },
  colors() {
    const numbers = this.numbers(), [low, top] = committedScale();
    if (heatOn() || !numbers) return [];
    const [now, before] = numbers;
    return this.list.map((zone, i) => {
      const n = this.value(zone, before ? now[i] - before[i] : now[i]), share = Math.max(shareOf(Math.abs(n), top, low), 0);
      if (!n || Math.abs(n) < paint.least) return "";
      const color = before ? colorOf(n < 0 ? FEWER : MORE, nearest(share * 31) / 31) : colorOf(PALETTES[paint.palette], share);
      return `rgb(${color & 255} ${(color >> 8) & 255} ${(color >> 16) & 255})`;
    });
  },
  // The brightest is the zone with the most points of all times; the darkest are the tenth with the fewest, or a 10,000th of the most.
  measure() {
    const values = this.list.map((zone, i) => this.value(zone, this.all[i])).filter((v) => v > 0).sort((a, b) => a - b);
    this.top = values.length ? values[values.length - 1] : 1;
    this.span = values.length ? Math.min(Math.max(this.top / values[Math.floor(values.length / 10)], 10), 1e4) : 10;
  },
  at(point) { // the zone at this point of the map; the smallest one, if there are several
    const p = map.getPixelOrigin().add(map.containerPointToLayerPoint(point)), size = 2 ** (24 - map.getZoom());
    const x = (((p.x * size) % WORLD) + WORLD) % WORLD, y = p.y * size;
    return this.order.findLast(({ box, polygons }) => x >= box[0] && y >= box[1] && x <= box[2] && y <= box[3] &&
      polygons.some((rings) => within(rings, x, y)));
  },
  wanted() {
    const [zone, areaA] = [boxBounds, state.areaA && state.areaA.bounds].map((bounds) => bounds && bounds.zone && bounds.zone.id);
    return { name: this.name, zone, areaA, heat: heatOn(), perKm2: this.perKm2 };
  },
});
function closeZones() {
  if (!zones) return;
  invalidateScrub();
  if (state.areaA && state.areaA.bounds.zone) clearAreaA();
  if (boxBounds && boxBounds.zone) clearBox();
  map.removeLayer(zones);
  zones.el.remove();
  zones = null;
  hideMapTip();
  titleHotspots();
}
// Looks which sets of zones there are, and opens the one that is wanted, if any: {name, zone, areaA, heat, perKm2}.
async function findZones(ds, wanted) {
  const ask = ++zonesAsked;
  closeZones();
  zonesComing = wanted;
  zoneSets = [];
  $("zones-row").hidden = true;
  try {
    const answer = ds.v && await fetch(`/api/datasets/${ds.id}/zonal`, { signal: AbortSignal.timeout(patience) });
    if (answer && answer.ok) ({ zones: zoneSets } = await answer.json());
  } catch {} // the map does without
  if (ask !== zonesAsked) return;
  $("zones").replaceChildren(new Option("None", ""), ...zoneSets.map(({ name, count }) => new Option(`${name} (${format(count)})`, name)));
  $("zones-row").hidden = !zoneSets.length;
  if (wanted.name) return openZones(ds, wanted);
  zonesComing = null;
}
async function openZones(ds, wanted) {
  const ask = ++zonesAsked, set = zoneSets.find(({ name }) => name === wanted.name), signal = AbortSignal.timeout(patience);
  zonesComing = wanted;
  $("zones").value = set ? set.name : "";
  let next = null;
  try {
    if (set) {
      const query = `zones=${set.name}&zv=${set.zv}`, version = `${ds.v} ${set.zv}`;
      if (wanted.refused === version) throw new Error(TWO_VERSIONS);
      const answer = await fetchOf(ds, `/api/datasets/${ds.id}/zonal?${query}&format=gpzone${pinned(ds)}`, signal);
      if (answer.status === 409) { // the data or the zones are others since the list was made: showVersion() asks for a new one
        wanted.refused = version;
        await sameVersion(ds, true);
      }
      if (!answer.ok) throw new Error(`HTTP ${answer.status}`);
      const list = readZones(await answer.arrayBuffer());
      const all = await numbersOf(ds, `/api/datasets/${ds.id}/zonal?${query}&snapshot=${ds.v}`, signal);
      next = Object.assign(new Zones(), { name: set.name, query, list, all: all.counts, perKm2: !!wanted.perKm2 });
    }
  } catch (error) {
    if (ask === zonesAsked) showError(`Can't load the zones: ${signal.aborted ? "no answer for too long" : error.message}`);
  }
  if (ask !== zonesAsked) return;
  zonesComing = null;
  closeZones();
  invalidateHotspots(true); // the list is for one or the other
  const cut = next && state.time && (state.time.linked || state.compare?.linked); // zones are counted by whole steps
  if (cut) {
    state.time.linked = null;
    if (state.compare) state.compare = windowOf(state.compare.fromIdx, state.compare.toIdx);
  }
  if (next) {
    const el = document.createElement("div");
    map.getPane("zones").append(el);
    for (const zone of next.list) zone.area = `${next.query}&zone=${encodeURIComponent(zone.id)}`;
    Object.assign(el, { abort: new AbortController(), ready() {} });
    Object.assign(next, { el, order: [...next.list].sort((a, b) => b.size - a.size) });
    next.measure();
    zones = next;
    zones.addTo(map);
    if (cut) applyTimeFilter(true, true);
    $("zones-km2").checked = zones.perKm2;
  } else $("zones").value = "";
  setHeat(!zones || !!wanted.heat);
  titleHotspots();
  const [areaA, zone] = [wanted.areaA, wanted.zone].map((id) => zones && zones.list.find((one) => one.id === id && one.polygons.length)); // one without an area is nowhere
  if (areaA) {
    pinAreaA(...drawZone(areaA));
    refreshAreaA();
  }
  if (zone) selectZone(zone); else writeAddress(true);
  if (!zones) loadHotspots();
}
function drawZone(zone, at) { // [its bounds, its shape on the map]; at: the longitude on the map at which it was clicked
  const places = zone.polygons.map((rings) => rings.map((ring) => Array.from({ length: ring.length / 2 }, (_, i) => [latOfY(ring[2 * i + 1]), lonOfX(ring[2 * i])])));
  if (at === undefined) at = places[0][0][0][1] + turnTo(places[0][0][0][1]);
  // Each part in the copy of the world where it is nearest: a zone across the 180° line stays in one piece.
  for (const [ring, ...holes] of places) {
    const turn = 360 * Math.round((at - ring[0][1]) / 360);
    for (const place of [ring, ...holes].flat()) place[1] += turn;
  }
  const shape = L.polygon(places, { color: "#4fd1b5", weight: 2.5, fill: false, interactive: false }).addTo(map);
  return [Object.assign(shape.getBounds(), { zone }), shape];
}
function selectZone(zone, at) {
  clearBox();
  [boxBounds, box] = drawZone(zone, at);
  countBox(boxBounds, true);
  writeAddress(true);
}
const changeText = (now, before) => `${format(before)} → ${format(now)} (${now >= before ? "+" : ""}${format(now - before)})`;
function zoneText(zone) { // "Midtown Center: 25,012,332 points", or null if its numbers aren't here
  const numbers = zones.numbers();
  if (!numbers) return null;
  const [now, before] = numbers.map((counts) => counts[zone.i]);
  return `${zone.name}: ${before === undefined ? `${format(now)} point${now === 1 ? "" : "s"}` : changeText(now, before)}` +
    (zones.perKm2 && before === undefined ? ` · ${fmtDensity(zones.value(zone, now))}/km²` : "");
}
function titleHotspots() {
  document.body.classList.toggle("zones-on", !!zones);
  $("hotspots-title").textContent = state.compare && state.time ? "BIGGEST CHANGES" : zones ? "BUSIEST ZONES" : "WHERE TO LOOK";
}
// The zones with the most points, or with the biggest changes, instead of the hotspots. The rows stay, so that one can click them while it plays.
function listZones() {
  const list = $("hotspots-list"), numbers = zones.numbers();
  if (!numbers) return;
  const [now, before] = numbers, value = (zone) => zones.value(zone, now[zone.i] - (before ? before[zone.i] : 0));
  const first = zones.list.filter((zone) => value(zone)).sort((a, b) => Math.abs(value(b)) - Math.abs(value(a)) || a.i - b.i).slice(0, 20);
  list.classList.remove("old");
  while (list.children.length > first.length || (list.firstChild && !list.firstChild.children.length)) list.lastChild.remove();
  while (list.children.length < first.length) {
    const row = document.createElement("button");
    row.type = "button";
    row.append(...["hs-badge", "hs-name", "hs-val"].map((name) => Object.assign(document.createElement("span"), { className: name })));
    row.addEventListener("click", () => {
      map._onZoomTransitionEnd(); // see goTo()
      selectZone(row.zone);
      if (!map.getBounds().contains(boxBounds)) map.fitBounds(boxBounds, { animate: false });
    });
    row.addEventListener("mouseenter", () => zones && zones.point(row.zone));
    row.addEventListener("mouseleave", () => zones && zones.point(null));
    list.append(row);
  }
  first.forEach((zone, i) => {
    const row = list.children[i], v = value(zone), [badge, name, val] = row.children;
    row.zone = zone;
    row.className = `hs-item${!before ? "" : v > 0 ? " hs-surge" : " hs-drop"}`;
    row.title = zoneText(zone);
    badge.textContent = i + 1;
    name.textContent = zone.name;
    val.textContent = `${before && v > 0 ? "+" : ""}${zones.perKm2 ? (v < 0 ? "-" : "") + fmtDensity(Math.abs(v)) : fmtCompact(v)}`;
  });
  $("zones-csv").href = `${tilePath(state.current, "zones", state.committedQ.split(" ")[0])}&format=csv`;
  $("zones-csv").title = `All zones with the points of ${before ? "Window B" : "the time that is shown"}`;
}
$("zones").addEventListener("input", () => void openZones(state.current, { name: $("zones").value, perKm2: $("zones-km2").checked }));
$("zones-km2").addEventListener("input", (e) => {
  if (zonesComing) zonesComing.perKm2 = e.target.checked;
  if (!zones) return;
  zones.perKm2 = e.target.checked;
  zones.measure();
  repaint();
  askHover();
  writeAddress(true);
});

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

// URL hash persistence (#id/z/lat/lon[?t0=S&t1=S][&contrast=1][&box=w,s,e,n | &poly=lon,lat,...][&palette=NAME][&top=P][&least=N]).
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
    if (boxBounds.zone) q.push(`zone=${encodeURIComponent(boxBounds.zone.id)}`);
    else if (bb.length === 1) q.push(bb[0].replace("bbox", "box"));
  }
  if (zones) q.push(`zones=${zones.name}${heatOn() ? "&heat=1" : ""}${zones.perKm2 ? "&km2=1" : ""}`);
  if (paint.palette !== "heat") q.push(`palette=${paint.palette}`);
  if (paint.top < 1) q.push(`top=${Math.round(paint.top * 100)}`);
  if (paint.least > 1) q.push(`least=${paint.least}`);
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
  updateLegend();
  countView();
  loadHistogram();
  scheduleHotspots(immediateHotspots);
  writeAddress(true);
}
function showError(message) {
  $("error").textContent = message;
  $("error").style.display = "block";
}
function hideError() { // not as long as a tile is missing on the map
  if (!document.querySelector("#map .failed")) $("error").style.display = "none";
}
// Count API geometry (DESIGN §9.2): exact integer pixel-bounds & world-unit centers.
const WORLD = 2 ** 32;
const lonOfX = (x) => (x / WORLD) * 360 - 180;
const latOfY = (y) => (Math.atan(Math.sinh(Math.PI * (1 - (2 * y) / WORLD))) * 180) / Math.PI;
// An area as the server reads it: "bbox=w,s,e,n", "poly=lon,lat,..." for a drawn polygon, or "zones=set&zv=version&zone=id".
const bboxText = (w, s, e, n) => `bbox=${[w, s, e, n].map((v) => v.toFixed(9)).join(",")}`;
const unitBox = (x0, y0, x1, y1) => bboxText(lonOfX(x0 + 0.5), latOfY(y1 + 0.5), lonOfX(x1 + 0.5), latOfY(y0 + 0.5));
const pathOf = (ds, area, what, tq = "") => `/api/datasets/${ds.id}/${area.startsWith("zones=") ? "zonal" : what}?${area}${tq}`;
// The selected area is its Leaflet bounds; a polygon's also carry .poly, its corners as "lon,lat,...", and a zone's .zone.
const R = 6371.0088; // the earth's mean radius in km
// How many km² of the earth these polygons cover together. Each is a list of rings [x, y, x, y, ...], and inside is what an odd number of its
// edges encloses. Rows from north to south are added up, each as wide as the polygons are in its middle. A row ends at each corner (at 4,096 of
// them, if there are more) and at 256 lines besides, or more the farther north and south it goes: because the earth is round, and because edges
// may cross. Even with many crossings the sum is off by less than a thousandth, and without any by a few millionths.
function areaKm2(polygons) {
  const n = polygons.flat().reduce((sum, ring) => sum + ring.length / 2, 0), order = Uint32Array.from({ length: n }, (_, i) => i);
  const [top, bottom, left, slope, owner, heights, at] = Array.from({ length: 7 }, () => new Float64Array(n)), odd = new Uint8Array(polygons.length);
  let e = 0; // the edges
  polygons.forEach((rings, polygon) => rings.forEach((ring) => {
    for (let i = 0, j = ring.length - 2; i < ring.length; j = i, i += 2, e++) {
      const a = ring[i + 1] < ring[j + 1] ? i : j, b = i + j - a;
      top[e] = ring[a + 1];
      bottom[e] = ring[b + 1];
      left[e] = ring[a];
      slope[e] = (ring[b] - ring[a]) / (ring[b + 1] - ring[a + 1] || 1);
      owner[e] = polygon;
      heights[e] = ring[i + 1];
    }
  }));
  order.sort((a, b) => top[a] - top[b]);
  heights.sort();
  const tall = heights[n - 1] - heights[0], some = Math.ceil(n / 4096), more = 256 * Math.ceil(1 + (tall * 2 * Math.PI) / WORLD);
  const rows = Float64Array.from([...heights.filter((_, i) => i % some === 0), ...Array.from({ length: n && more }, (_, i) => heights[0] + (tall * (i + 1)) / more)]).sort();
  let open = [], next = 0, sum = 0; // open: the edges that go through the middle of the row
  for (let i = 1; i < rows.length; i++) {
    const middle = (rows[i - 1] + rows[i]) / 2, up = Math.PI * (1 - (2 * middle) / WORLD), half = (Math.PI * (rows[i] - rows[i - 1])) / WORLD;
    if (!half) continue;
    open = open.filter((edge) => bottom[edge] > middle);
    for (; next < n && top[order[next]] <= middle; next++) if (bottom[order[next]] > middle) open.push(order[next]);
    for (const edge of open) at[edge] = left[edge] + slope[edge] * (middle - top[edge]);
    open.sort((a, b) => at[a] - at[b]);
    let covered = 0, inside = 0, before = 0; // inside: in how many polygons
    for (const edge of open) {
      if (inside) covered += at[edge] - before;
      before = at[edge];
      inside += (odd[owner[edge]] ^= 1) ? 1 : -1;
    }
    sum += (covered * Math.sinh(2 * half)) / Math.cosh(up + half) / Math.cosh(up - half); // the last three: how much the sine of the latitude changes
  }
  return (sum * R * R * 2 * Math.PI) / WORLD;
}
function boxAreaKm2(bounds) {
  if (bounds.zone) return bounds.zone.km2;
  if (bounds.poly) {
    return areaKm2([[bounds.poly.split(",").map((t, i) => (i % 2 ? (1 - Math.asinh(Math.tan((t * Math.PI) / 180)) / Math.PI) / 2 : t / 360 + 0.5) * WORLD)]]);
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
  if (km2 >= 0.1) return `${km2.toFixed(2)} km²`;
  return `${(km2 * 1e6).toFixed(0)} m²`;
}
function pixelsOnScreen() { // whole ones: after a drag the map may lie between two
  const min = map.getPixelBounds().min.round();
  return L.bounds(min, min.add(map.getSize()));
}
function viewBoxes() {
  const z = map.getZoom(), size = 2 ** (24 - z), across = 256 * 2 ** z, b = pixelsOnScreen();
  const top = Math.max(b.min.y, 0), bottom = Math.min(b.max.y, across) - 1;
  if (top > bottom) return [];
  const y0 = top * size, y1 = (bottom + 1) * size - 1, width = b.max.x - b.min.x;
  if (width >= across) return [unitBox(0, y0, WORLD - 1, y1)];
  const left = ((b.min.x % across) + across) % across, right = left + width - 1;
  if (right < across) return [unitBox(left * size, y0, (right + 1) * size - 1, y1)];
  return [unitBox(left * size, y0, WORLD - 1, y1), unitBox(0, y0, (right - across + 1) * size - 1, y1)];
}
function boxesOf(bounds) {
  if (bounds.zone) return [bounds.zone.area];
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

function fmtCompactSpan({ t0, t1 }) {
  const showSec = byTheSecond();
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
  if (state.behind) {
    el.textContent = state.behind;
    el.title = "";
    el.classList.add("diff-on");
    el.hidden = false;
    return;
  }
  if (state.compare && state.time) {
    const wa = compareWindowA(), wb = compareWindowB();
    el.textContent = `Compare A (${fmtCompactSpan(wa)}) → B (${fmtCompactSpan(wb)}) · Red = surge, Blue = drop`;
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
  el.textContent = parts.join(" · ") || "…";
  el.hidden = false;
}

// The timeline's frames: all tiles on the screen are fetched and unpacked for the time that is set, then painted at once. 60 of them a
// second. So the map always shows one time, state.committedQ, and one version of the data.
let moving = false;
const scrub = { run: null, q: "", since: 0, pending: false, timer: null, lastLogAt: 0 };
function invalidateScrub() {
  clearTimeout(scrub.timer);
  if (scrub.run) scrub.run.abort();
  scrub.run = null;
  scrub.pending = false;
}
const upToDate = () => tileQueries().join(" ") === state.committedQ;
function setBehind(why) { // then the map is pale, and what is counted comes from the server
  if (state.behind === why) return;
  state.behind = why;
  $("insight-line").setAttribute("aria-live", why ? "polite" : "off");
  $("map").classList.toggle("behind", !!why);
  updateInsightLine();
}
let behindTimer = 0;
function watchBehind(committed) { // the map may be behind the controls for a second, then it says so
  if (committed || upToDate()) {
    clearTimeout(behindTimer);
    behindTimer = 0;
    setBehind("");
  }
  if (behindTimer || upToDate()) return;
  behindTimer = setTimeout(() => {
    behindTimer = 0;
    if (upToDate()) return;
    if (playing) { $("insight-line").textContent = "Loading…"; return; } // then the controls show the map's own time
    setBehind("Loading… the pale map is still the one before.");
    if (!viewCtrl) noViewCount("…");
    askView();
    askHover();
  }, 1000);
}
function collectCurrentTiles(z) {
  if (!heatOn()) return [];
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
function whatIsShown(z) {
  const all = collectCurrentTiles(z);
  if (zones) all.push({ el: zones.el, tileKey: "zones" });
  return all;
}
function scheduleScrubFrame() {
  if (!state.current) return;
  const nothing = !heatOn() && !zones;
  if (nothing) commitWindow(timeFilter(), state.contrast, state.compare && { ...state.compare });
  watchBehind();
  if (nothing) {
    if (playing) noViewCount("…"); // the server isn't asked for each step
    updateLegend();
    onPlayFrameCommitted(false);
    return;
  }
  scrub.pending = true;
  if (moving) return;
  if (!scrub.run) { void runScrubFrame(); return; }
  // The frame that is under way is shown first, unless it takes more than a second or only waits for the last tiles of the time before.
  clearTimeout(scrub.timer);
  scrub.timer = setTimeout(() => {
    if (scrub.q !== tileQueries().join(" ")) { invalidateScrub(); scheduleScrubFrame(); }
  }, scrub.q === state.committedQ ? 0 : scrub.since + 1000 - performance.now());
}
// What the map shows from now on: the numbers of this window, or of two.
function commitWindow(win, contrastOn, cmp) {
  state.committedQ = tileQueries(win, cmp).join(" ");
  state.committedWin = win;
  state.committedContrast = contrastOn;
  state.committedCompare = cmp;
  if (playing) syncTimeUI();
}
async function runScrubFrame() {
  clearTimeout(scrub.timer);
  scrub.pending = false;
  const ds = state.current, z = map.getZoom(), win = timeFilter(), contrastOn = state.contrast;
  const cmp = state.compare && { ...state.compare }, queries = tileQueries(win, cmp), q = queries.join(" ");
  const tiles = whatIsShown(z), missing = ({ el }) => !el.parts || el.dataset.q !== q, need = tiles.filter(missing);
  const run = new AbortController(), { signal } = run, start = performance.now();
  Object.assign(scrub, { run, q, since: start });
  let committed = false, fetched = 0, asked = 0, readyMs = 0, lastSt = null;
  const told = playing || brushDrag ? undefined : (numbers) => { lastSt = parseServerTiming(numbers.headers.get("Server-Timing")); };
  try {
    if (need.length) {
      const all = await Promise.all(need.map(({ el, tileKey }) => Promise.all(queries.map((query) => {
        const path = tilePath(ds, tileKey, query), here = (el.parts || []).find((part) => part.path === path);
        if (!here && !kept.has(path)) asked++;
        return here || numbersOf(ds, path, signal, told);
      }))));
      readyMs = performance.now() - start;
      if (signal.aborted) return;
      await new Promise((resolve, reject) => { requestAnimationFrame(resolve); signal.onabort = reject; }); // a hidden page has no frames
      need.forEach((tile, i) => { if (missing(tile)) { fetched++; fillTile(tile.el, q, all[i]); } });
    }
    committed = true;
    commitWindow(win, contrastOn, cmp);
    // Tiles beside the screen that are of another time go: moving the map would show them.
    for (const [key, { el }] of Object.entries(heatTiles())) if (el.dataset.q !== q && el.dataset.pendingQ !== q) heat._removeTile(key);
    paintMap();
    for (const { el } of need) el.ready(undefined, true);
    updateLegend();
    hideError();
    watchBehind(true);
    if (!addUpView() && playing && !heatOn()) noViewCount("…"); // the server isn't asked for each step
    askHover();
    if (playing) writeAddress(false);
    window.dispatchEvent(new CustomEvent("gpstiles:frame", { detail: { q, tiles: tiles.length, fetched, readyMs,
      commitMs: performance.now() - start, t0: win ? win.t0 : null, t1: win ? win.t1 : null } }));
    if (!fetched) return;
    refreshMortonIfVisible();
    updateLatency(readyMs, "Scrub frame", asked === 0 ? "cache" : `${asked}t`);
    if (lastSt) recordServerTiming(lastSt);
    const now = performance.now();
    if ((!playing && !brushDrag) || now - scrub.lastLogAt >= 200) {
      scrub.lastLogAt = now;
      const points = new Map(need.map(({ el, tileKey }) => [tileKey, el.parts[0].points])); // the world may be on the screen more than once
      if (points.has("zones")) logRequest(200, tilePath(ds, "zones", queries[0]), `${format(points.get("zones"))} pts`);
      if (points.delete("zones")) fetched--;
      if (fetched) logRequest(200, `/tiles/${ds.id}/${z}/* (${fetched})${q}`, `${format([...points.values()].reduce((a, b) => a + b, 0))} pts`);
    }
  } catch (error) {
    if (signal.aborted) return;
    run.abort();
    stopPlay();
    setBehind(upToDate() ? "" : "Tiles failed to load. Move the pale map, which is still the one before, to try again.");
    // A tile that waits for the frame isn't painted, and must not look like a place without points.
    for (const { el } of whatIsShown(z)) if (el.dataset.q !== state.committedQ) el.classList.add("failed");
    showTileError(error);
    countView();
    askHover();
  } finally {
    if (scrub.run === run) {
      scrub.run = null;
      if (committed) onPlayFrameCommitted(fetched > 0);
      if (scrub.pending && !moving && !scrub.run) void runScrubFrame();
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
  if (!t || (!t.linked && t.fromIdx === 0 && t.toIdx === t.maxBucket)) return null;
  return { ...windowOf(t.fromIdx, t.toIdx), maxBucket: t.maxBucket };
}
function timeQuery(prefix) {
  if (state.compare && state.time) {
    const wb = compareWindowB();
    return `${prefix}t0=${wb.t0}&t1=${wb.t1}`;
  }
  const f = timeFilter();
  return f ? `${prefix}t0=${f.t0}&t1=${f.t1}` : "";
}
function syncBrush(fromIdx, toIdx) {
  const t = state.time, el = $("time-brush"), elA = $("time-brush-a");
  if (!t || !el) return;
  const span = t.maxBucket + 1;
  el.style.left = `${(fromIdx / span) * 100}%`;
  el.style.width = `${((toIdx - fromIdx + 1) / span) * 100}%`;
  if (elA) {
    if (state.compare) {
      elA.hidden = false;
      elA.style.left = `${(state.compare.fromIdx / span) * 100}%`;
      elA.style.width = `${((state.compare.toIdx - state.compare.fromIdx + 1) / span) * 100}%`;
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
  el.textContent = (!hasBox ? "" : boxBounds && boxBounds.zone ? "ZONE + " : "BOX + ") + (all ? "ALL" : "VIEW");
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
      t0: state.time.min + c.b0 * h.t_step, showSec,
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
  const ask = async (path) => {
    const r = await fetch(path + pinned(ds), { signal });
    if (r.status === 409) recount(ds);
    if (!r.ok) throw r.status;
    return { part: await r.json(), st: parseServerTiming(r.headers.get("Server-Timing")) };
  };
  return Promise.all(boxes.map(async (area) => {
    const histogram = (of) => ask(pathOf(ds, of, "histogram", `&bins=${bins}`));
    if (!area.startsWith("zones=")) return histogram(area);
    // A zone's bins are to be those of the other histograms, which are the same for every area.
    const shape = state.hist || (await histogram(unitBox(0, 0, 0, 0))).part, { t_epoch: t0, bin_seconds: every } = shape;
    const { part, st } = await ask(pathOf(ds, area, "", `&t0=${t0}&t1=${t0 + shape.counts.length * every - 1}&every=${every}`));
    const counts = part.counts[0].points;
    return { part: { ...shape, counts, total: counts.reduce((a, b) => a + b, 0) }, st };
  })).then((items) => {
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
  const t0 = state.time.min + b0 * active.t_step, t1 = state.time.min + (b1 + 1) * active.t_step - 1;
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
    const wa = compareWindowA(), t = state.time, showSec = byTheSecond();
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
  titleHotspots();
  updateInsightLine();
}
function enterCompareMode() {
  const t = state.time;
  if (!t || t.maxBucket < 1) return;
  stopPlay(false);
  t.linked = null; // as many whole steps in both windows
  let bFrom = t.fromIdx, bTo = t.toIdx;
  if (bFrom === 0 && bTo === t.maxBucket) {
    // Full span selected: contrast First 25% vs Last 25% (or First Half vs Second Half on short timelines).
    const q = t.maxBucket >= 7 ? Math.floor(t.maxBucket / 4) : Math.floor(t.maxBucket / 2);
    state.compare = windowOf(0, q);
    t.fromIdx = Math.max(q + 1, t.maxBucket - q);
    t.toIdx = t.maxBucket;
  } else if (bFrom > 0) {
    // Active window becomes B; Window A is the immediately preceding equal-duration period.
    const w = bTo - bFrom;
    state.compare = windowOf(Math.max(0, bFrom - 1 - w), bFrom - 1);
  } else {
    // Active window starts at bucket 0: keep it as baseline A and advance Window B forward so A is always earlier than B.
    const w = bTo - bFrom;
    state.compare = windowOf(bFrom, bTo);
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
  // While it plays, the next window is set before the map shows it.
  const { fromIdx, toIdx } = playing ? state.committedWin || { fromIdx: 0, toIdx: t.maxBucket } : t;
  const { t0, t1, linked } = windowOf(fromIdx, toIdx), fromUtc = formatUtc(t0), toUtc = formatUtc(t1);
  $("time-from").value = String(fromIdx);
  $("time-to").value = String(toIdx);
  $("time-from").setAttribute("aria-valuetext", fromUtc);
  $("time-to").setAttribute("aria-valuetext", toUtc);
  $("time-from-label").textContent = fromUtc;
  $("time-to-label").textContent = toUtc;
  const filtered = !!linked || fromIdx > 0 || toIdx < t.maxBucket;
  $("time-reset").disabled = !filtered && !state.compare;
  $("time-compare").disabled = t.maxBucket < 1 && !state.compare;
  $("time-play").textContent = playing ? "Pause" : "Play";
  $("time-play").classList.toggle("on", playing);
  $("time-play").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-prev").disabled = t.maxBucket === 0 || fromIdx === 0;
  $("time-next").disabled = t.maxBucket === 0 || toIdx >= t.maxBucket;
  $("time-speed").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-speed").textContent = PLAY_SPEEDS[playSpeedIdx].label;
  $("time-loop").disabled = t.maxBucket === 0 || !!state.compare;
  $("time-loop").classList.toggle("on", playLoop);
  $("time-loop").setAttribute("aria-pressed", String(playLoop));
  $("time-contrast").checked = state.contrast;
  $("time-contrast").disabled = t.maxBucket === 0 || !!state.compare;
  syncBrush(fromIdx, toIdx);
  if (!playing && state.compare) syncCompareUI();
  const f25 = Math.floor(t.maxBucket / 4), l25 = Math.ceil((t.maxBucket * 3) / 4);
  for (const btn of $("time-presets").children) {
    const p = btn.dataset.preset;
    btn.classList.toggle("on", !state.compare && t.maxBucket > 0 && (
      (p === "all" && !filtered) ||
      (p === "first25" && fromIdx === 0 && toIdx === f25 && filtered && !linked) ||
      (p === "last25" && fromIdx === l25 && toIdx === t.maxBucket && filtered && !linked)));
  }
}
function applyTimeFilter(immediateHash = true, forceRefresh = false) {
  clearTimeout(timeTimer);
  timeTimer = null;
  if (!state.current || !state.time) return;
  forgetLinked();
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
  if (forceRefresh) invalidateScrub(); // no frame of one time any more if two are compared, or the other way round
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
  forgetView();
  if (!mouseAt || !numbersUnder(mouseAt)) forgetHover();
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
  forgetLinked();
  syncTimeUI();
  if (state.compare) watchBehind(); else scheduleScrubFrame();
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
  scheduleScrubFrame(); // the time that is written there changes with the picture
}
function startPlay() {
  const t = state.time;
  if (!t || t.maxBucket === 0 || state.compare) return;
  clearTimeout(timeTimer);
  timeTimer = null;
  invalidateCounts();
  invalidateHotspots(false);
  playing = true;
  t.linked = null;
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
  if (!playing || !state.time || !upToDate()) return; // a frame of before Play was pressed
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
// Shows the window that a button stands for.
function pick(fromIdx, toIdx, force = false) {
  const t = state.time, wasLinked = !!t.linked;
  stopPlay(false);
  Object.assign(t, { fromIdx, toIdx, linked: null });
  applyTimeFilter(true, force || wasLinked);
}
function stepWindow(dir) {
  const t = state.time;
  if (!t || t.maxBucket === 0) return;
  const w = t.toIdx - t.fromIdx;
  const delta = Math.max(1, Math.round((w + 1) / 4)) * dir;
  if (w >= t.maxBucket) {
    const nw = Math.max(0, Math.round(t.maxBucket / 12)), lo = dir > 0 ? 0 : Math.max(0, t.maxBucket - nw);
    pick(lo, Math.min(t.maxBucket, lo + nw));
  } else {
    const lo = Math.min(Math.max(0, t.fromIdx + delta), t.maxBucket - w);
    pick(lo, lo + w);
  }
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
  // Data that knows each point's second begins and ends anywhere in a step: grid is where its first step begins.
  const { max, step, bits, grid } = dataset.time, min = grid ?? dataset.time.min;
  const maxBucket = step > 0 ? Math.max(0, Math.floor((max - min) / step)) : 0;
  const contrastOn = !!(hashTime && hashTime.contrast && maxBucket > 0);
  state.contrast = contrastOn;
  state.time = { min, max, step, bits, maxBucket, linked: null };
  // The steps of a link's window. If the points' seconds aren't known, a step belongs to it that begins in it; if none does, the one around it is shown.
  // If they are known, the window stays as it is. (Zones are counted by whole steps: openZones() widens it when they are there.)
  const asked = (t0, t1) => {
    const at = (t, round) => Math.min(Math.max(round((t - min) / step), 0), maxBucket);
    const toIdx = at(t1, Math.floor), fromIdx = Math.min(at(t0, grid === undefined ? Math.ceil : Math.floor), toIdx), whole = windowOf(fromIdx, toIdx);
    const same = t1 >= dataset.time.min && t0 <= max && (t0 <= whole.t0 || t0 <= dataset.time.min) && (t1 >= whole.t1 || t1 >= max);
    return grid === undefined || same ? whole : { t0, t1, fromIdx, toIdx, linked: true };
  };
  let shown = windowOf(0, maxBucket);
  if (hashTime && hashTime.hasDiff && (maxBucket > 0 || grid !== undefined)) { // of data in one step, two parts of it
    state.compare = asked(hashTime.t0, hashTime.t1);
    shown = asked(hashTime.t0b, hashTime.t1b);
  } else if (hashTime && hashTime.hasWindow) shown = asked(hashTime.t0, hashTime.t1);
  const { fromIdx, toIdx } = shown;
  Object.assign(state.time, { fromIdx, toIdx, linked: shown.linked ? shown : null, appliedFrom: fromIdx, appliedTo: toIdx, appliedContrast: contrastOn });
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
  const pk = state.peaks[0];
  pick(Math.max(0, pk.b0), Math.min(t.maxBucket, pk.b1));
});
$("time-compare").addEventListener("click", () => {
  if (state.compare) exitCompareMode(true);
  else enterCompareMode();
});
$("cmp-prev").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare || t.fromIdx === 0) return;
  const w = t.toIdx - t.fromIdx;
  t.linked = null;
  state.compare = windowOf(Math.max(0, t.fromIdx - 1 - w), t.fromIdx - 1);
  syncCompareUI();
  applyTimeFilter(true, true);
});
$("cmp-swap").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare) return;
  const oldA = state.compare;
  state.compare = windowOf(t.fromIdx, t.toIdx);
  t.linked = oldA.linked ? oldA : null;
  t.fromIdx = oldA.fromIdx;
  t.toIdx = oldA.toIdx;
  syncCompareUI();
  applyTimeFilter(true, true);
});
$("cmp-pin-a").addEventListener("click", () => {
  const t = state.time;
  if (!t || !state.compare) return;
  state.compare = windowOf(t.fromIdx, t.toIdx);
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
  const wasDiff = !!state.compare;
  state.compare = null;
  $("box-diff").hidden = true;
  if (wasDiff) syncCompareUI();
  pick(0, state.time.maxBucket, wasDiff);
});
$("time-presets").addEventListener("click", (e) => {
  const btn = e.target.closest("button[data-preset]");
  if (!btn || !state.time || state.time.maxBucket === 0) return;
  const max = state.time.maxBucket;
  pick(...{ all: [0, max], first25: [0, Math.floor(max / 4)], last25: [Math.ceil((max * 3) / 4), max] }[btn.dataset.preset]);
});
$("time-durations").addEventListener("click", (e) => {
  const btn = e.target.closest("button[data-dur]");
  if (!btn || !state.time || state.time.maxBucket === 0) return;
  const t = state.time, durSec = Number(btn.dataset.dur);
  const w = Math.max(0, Math.min(t.maxBucket, Math.round(durSec / t.step) - 1));
  const lo = Math.max(0, Math.min(t.fromIdx, t.maxBucket - w));
  pick(lo, Math.min(t.maxBucket, lo + w));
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
  if (zones && !clearList) return;
  $("hotspots-list").classList.add("old");
  if (clearList) {
    state.hotspots = [];
    $("hotspots-list").replaceChildren();
  }
}
function scheduleHotspots(immediate = false) {
  if (zones) return; // see listZones()
  hotspotsDirty = true;
  $("hotspots-list").classList.add("old");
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
  list.classList.remove("old");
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
  list.classList.remove("old");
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
    const fly = () => goTo(h.lat, dispLon, Math.max(map.getZoom() + 1, h.zoom_suggest || 7));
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
  if (!state.current || zones || playing || brushDrag) { hotspotsDirty = !zones; return; }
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
  const suffix = extra.join("&");
  Promise.all(boxes.map((bbox) =>
    fetchOf(ds, `/api/datasets/${ds.id}/hotspots?${bbox}&${suffix}`, ctrl.signal).then((r) => {
      if (!r.ok) throw r.status;
      return r.json();
    })
  )).then((docs) => {
    if (ask !== hsAsked || state.current !== ds || playing || brushDrag) return; // (opening zones asks anew, too)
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

function goTo(lat, lon, zoom) { // at once, also in the middle of a zoom, when Leaflet ignores it
  map._onZoomTransitionEnd();
  map.setView([lat, lon], zoom, { animate: false });
}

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
  goTo(lat, lon, z);
});

// ---- Count helpers, View count, Hover & Floating Cursor Tooltip ----
function countBoxes(boxes, tq = timeQuery("&"), signal = undefined) {
  const ds = state.current;
  return Promise.all(boxes.map((area) => fetch(pathOf(ds, area, "count", tq) + pinned(ds), { signal })
    .then(async (r) => {
      if (r.status === 409) recount(ds);
      if (!r.ok) throw { status: r.status, why: (await r.text()).trim() };
      const st = parseServerTiming(r.headers.get("Server-Timing"));
      const answer = await r.json();
      refusals = 0;
      return { count: "count" in answer ? answer.count : answer.counts[0].points[0], st };
    }))).then((items) => {
      let count = 0;
      for (const it of items) count += it.count;
      return { count, st: mergeServerTimings(items.map((it) => it.st)) };
    });
}

// The points on the screen, from the pixels of the tiles that the map shows: the same number that the server counts. undefined: some
// tiles are still coming; null: there is one that can't be had.
function sumOnScreen() {
  const z = map.getZoom(), b = pixelsOnScreen(), across = 256 * 2 ** z;
  const top = Math.max(b.min.y, 0), bottom = Math.min(b.max.y, across), left = b.min.x, right = Math.min(b.max.x, left + across);
  let sum = 0, coming = false;
  if (!heatOn() || state.behind) return null;
  for (let y = Math.floor(top / 256); y * 256 < bottom; y++) {
    for (let x = Math.floor(left / 256); x * 256 < right; x++) {
      const tile = heat._tiles[`${x}:${y}:${z}`], el = tile && tile.el;
      if (el && !el.parts && el.dataset.pendingQ === undefined) return null;
      if (!el || !el.parts || el.dataset.q !== state.committedQ) { coming = true; continue; }
      const { points, counts } = el.parts[0], x0 = Math.max(left - x * 256, 0), x1 = Math.min(right - x * 256, 256);
      const y0 = Math.max(top - y * 256, 0), y1 = Math.min(bottom - y * 256, 256);
      if (points === 0 || (x1 - x0) * (y1 - y0) === 65536) sum += points;
      else for (let row = y0 * 256; row < y1 * 256; row += 256) for (let i = row + x0; i < row + x1; i++) sum += counts[i];
    }
  }
  return coming ? undefined : sum;
}
let viewAsked = 0, viewCtrl = null, viewTimer = null;
function forgetView() {
  clearTimeout(viewTimer);
  if (viewCtrl) { viewCtrl.abort(); viewCtrl = null; }
  viewAsked++;
  state.viewCount = null;
  if (state.behind) noViewCount("…"); // beside a pale map, the number before would be that of neither time
}
function showViewCount(count, ms) {
  state.viewCount = count;
  $("in-view").textContent = format(count);
  $("in-view-ms").textContent = ms;
  updateInsightLine();
  updateBoxStats();
}
function addUpView() {
  const t0 = performance.now(), sum = sumOnScreen();
  if (!Number.isFinite(sum)) return false;
  if (upToDate()) forgetView();
  showViewCount(sum, fmtMs(performance.now() - t0));
  return true;
}
function noViewCount(text) {
  $("in-view").textContent = text;
  $("in-view-ms").textContent = "";
  updateInsightLine();
}
// The server is asked only if the tiles can't tell, or if they take more than a second. Then the map shows that it is behind, too.
function countView() {
  countsDirty = false;
  forgetView();
  if (upToDate() && addUpView()) return;
  if (sumOnScreen() === null) { askView(); return; }
  viewTimer = setTimeout(() => {
    noViewCount("…");
    viewTimer = setTimeout(() => { askView(); askHover(); }, 850);
  }, 150);
}
function askView() {
  if (viewCtrl) return; // the answer is on its way, or here
  clearTimeout(viewTimer);
  const ask = viewAsked, ctrl = new AbortController();
  viewCtrl = ctrl;
  countBoxes(viewBoxes(), timeQuery("&"), ctrl.signal)
    .then(({ count, st }) => {
      if (ask !== viewAsked) return;
      if (st) recordServerTiming(st);
      showViewCount(count, st ? fmtMs(st.durMs) : "");
    })
    .catch((e) => {
      if (e && e.name === "AbortError") return;
      if (ask === viewAsked) noViewCount(e.status === 409 && refusals < 5 ? "…" : "–"); // 409: counted again in a moment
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
  tip.style.left = `${Math.max(Math.min(window.innerWidth - tip.offsetWidth - 8, clientX + 14), 0)}px`;
  tip.style.top = `${Math.max(8, clientY - 28)}px`;
}
function forgetHover() {
  stopHover();
  $("hover").textContent = "–";
  $("hover-ms").textContent = "";
  hideMapTip();
}
function stopHover() {
  clearTimeout(hoverTimer);
  if (hoverCtrl) { hoverCtrl.abort(); hoverCtrl = null; }
  hoverAsked++;
}
// The numbers of the pixel under the mouse in the tile that is shown there, or those of the zone, [now] or [now, before]; null if there is none.
function numbersUnder(point) {
  const zone = zonesFilled() && !state.behind && zones.numbers() && zones.at(point);
  if (zone) return zones.numbers().map((counts) => counts[zone.i]);
  if (!heatOn() || state.behind) return null;
  const p = map.getPixelOrigin().add(map.containerPointToLayerPoint(point)).floor(), x = Math.floor(p.x / 256), y = Math.floor(p.y / 256);
  const tile = heat._tiles[`${x}:${y}:${map.getZoom()}`];
  return tile && tile.el.parts && tile.el.dataset.q === state.committedQ ? tile.el.parts.map((part) => part.counts[(p.y - y * 256) * 256 + p.x - x * 256]) : null;
}
function showHover([now, before], ms) {
  const txt = before === undefined ? `${format(now)} point${now === 1 ? "" : "s"}` : changeText(now, before);
  const zone = zones && mouseAt && zones.at(mouseAt), named = zone && !state.behind && zoneText(zone);
  $("hover").textContent = txt;
  $("hover-ms").textContent = ms;
  if ((!now && !before && !zone) || !mouseClient || drawing) { hideMapTip(); return; }
  $("map-tip").textContent = !zone ? txt : zonesFilled() ? named || `${zone.name}: ${txt}` : `${txt}\n${named || zone.name}`;
  $("map-tip").hidden = false;
  positionMapTip(mouseClient.x, mouseClient.y);
}
function askHover() {
  const known = mouseAt && !drawing && !moving && state.current && numbersUnder(mouseAt);
  if (zones) zones.point(mouseAt && !drawing && !moving ? zones.at(mouseAt) : null);
  if (known) { stopHover(); showHover(known, ""); return; }
  forgetHover();
  if (!mouseAt || drawing || moving || !state.current) return;
  hoverTimer = setTimeout(() => {
    const ask = ++hoverAsked, zone = zonesFilled() && zones.at(mouseAt);
    const bbox = zonesFilled() ? zone && zone.area : pixelBox(map.containerPointToLayerPoint(mouseAt));
    if (!bbox) return;
    const ctrl = new AbortController(), wa = compareWindowA();
    hoverCtrl = ctrl;
    const windows = wa ? [timeQuery("&"), `&t0=${wa.t0}&t1=${wa.t1}`] : [timeQuery("&")];
    Promise.all(windows.map((w) => countBoxes([bbox], w, ctrl.signal))).then((answers) => {
      if (ask !== hoverAsked) return;
      const st = mergeServerTimings(answers.map((a) => a.st));
      if (st) recordServerTiming(st);
      showHover(answers.map((a) => a.count), st ? fmtMs(st.durMs) : "");
    }).catch((e) => { if ((!e || e.name !== "AbortError") && ask === hoverAsked) forgetHover(); });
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
map.on("movestart move", () => { // only "move" if the window gets another size
  if (moving) return;
  moving = true;
  invalidateScrub();
  forgetHover();
});
let sizeSeen = map.getSize(), resized = 0;
map.on("moveend", () => {
  moving = false;
  sizeSeen = map.getSize();
  if (switching) return;
  updateView();
  queueMicrotask(scheduleScrubFrame); // when Leaflet, too, has heard of it: then all new tiles are there
  askHover();
});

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
  if (inViewport && upToDate() && state.viewCount > 0 && lastBoxCount <= state.viewCount) {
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
function pinAreaA(bounds, shape, count = null, winKey = "") {
  clearAreaA();
  const rect = shape.setStyle({ color: "#fbbf24", weight: 2, dashArray: "5 4", fillOpacity: 0.08 });
  state.areaA = { bounds, boxes: boxesOf(bounds), rect, count, km2: boxAreaKm2(bounds), status: "ok", winKey };
}
const areaLine = (label, { zone }, count, km2) =>
  `${label}: ${zone ? `${zone.name} · ` : ""}${format(count)} pts · ${fmtArea(km2)} · ${fmtDensity(km2 > 0 ? count / km2 : 0)}/km²\n`;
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
    $("ab-body").textContent = `${areaLine("Area A", a.bounds, a.count, a.km2)}${a.bounds.zone ? "Click another zone" : "Draw a second box"} to compare as Area B.`;
    return;
  }
  if (lastBoxCount === null || lastBoxWinKey !== curKey) {
    $("ab-body").textContent = `${areaLine("A", a.bounds, a.count, a.km2)}B: ${lastBoxWinKey === null ? "no count" : "updating…"}`;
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
  $("ab-body").textContent = areaLine("A", a.bounds, a.count, a.km2) + areaLine("B", boxBounds, bCount, bKm2) + summary;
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
  pinAreaA(boxBounds, box, lastBoxCount, lastBoxWinKey); // the drawn shape itself becomes Area A, whatever its shape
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
    : bounds.zone ? `${bounds.zone.name} · zone ${bounds.zone.id}`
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
      if (status && (status.name === "AbortError" || (status.status === 409 && refusals < 5))) return; // 409: counted again in a moment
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
  link.hidden = n === 0 || boxes.length !== 1 || boxes[0].startsWith("zones=");
  copyBtn.hidden = boxes.length !== 1 || !!window.pageAddress; // in the browser reader no one else can ask at such an address
  $("export-time-wrap").hidden = link.hidden || !state.time;
  syncBoxActions();
  if (boxes.length === 2) $("box-text").textContent += " · across the 180° line: draw one box on each side to export";
  if (boxes.length === 1) {
    copyBtn.dataset.url = link.hidden ? pathOf({ id }, boxes[0].replace(/&zv=\w+/, ""), "count", tq) : exportHref(id, boxes, tq);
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
    chunkReads: 0, inline304: 0, conns: 0,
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
  $("eng-io").textContent = format(m.chunkReads);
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
  const ds = state.current, [query] = tileQueries();
  const keys = tilesOnScreen();
  if (keys.length === 0) {
    if (wasPlaying) { countView(); askHover(); if (box && boxBounds) countBox(boxBounds, false); writeAddress(true); }
    return;
  }
  const paths = keys.map((key) => tilePath(ds, key, query));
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
    const d2Inline = Math.max(0, m2.inline304 - m1.inline304);
    const d2Reads = Math.max(0, m2.chunkReads - m1.chunkReads);
    const pass2 = ds.format !== 2
      ? `Revalidate  (${paths.length}t): ${fmtMs(revalMs)} · v1 .gpt (worker 304)`
      : d2Inline > 0
        ? `Inline 304  (${paths.length}t): ${fmtMs(revalMs)} · +${d2Inline} 304 · +${d2Reads} rd`
        : `Revalidate  (${paths.length}t): ${fmtMs(revalMs)} · +0 inline 304 (cache bypassed?) · +${d2Reads} rd`;
    $("bench-out").textContent =
      `Warm reload (${paths.length}t): ${fmtMs(warmMs)} · +${d1Reads} rd\n` +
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
  if (!$("show-borders").checked) {
    const zone = zones && zones.at(e.containerPoint);
    if (zone) selectZone(zone, e.latlng.lng); else if (boxBounds && boxBounds.zone) clearBox(true);
    return;
  }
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
function show(dataset, view, hashTime = null, hashBox = null, wanted = wantedZones()) { // hashBox: [w, s, e, n], or a polygon's "lon,lat,..."
  invalidateScrub();
  if (wanted.name || wantedZones().name) $("show-heat").checked = !wanted.name || !!wanted.heat;
  void findZones(dataset, { ...wanted, areaA: null });
  cancelBench();
  clearTimeout(hashTimer);
  hashTimer = null;
  state.current = dataset;
  forgetView();
  noViewCount("…");
  $("export-time").checked = false;
  clearMortonInspector();
  invalidateHotspots(true);
  clearAreaA();
  $("bench-out").hidden = true;
  $("bench-btn").textContent = dataset.format === 2 ? "Prove it (warm + 304)" : "Prove it (v1 reload)";
  initTime(dataset, hashTime);
  commitWindow(timeFilter(), state.contrast, state.compare && { ...state.compare });
  setBehind("");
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
    map._onZoomTransitionEnd(); // Leaflet ignores what is asked of it in the middle of a zoom
    if (view) map.setView([view.lat, view.lon], view.zoom, still);
    else if (dataset.view) map.fitBounds([[dataset.view[1], dataset.view[0]], [dataset.view[3], dataset.view[2]]], still);
    else map.setView([0, 0], 1, still);
  } finally {
    switching = false;
  }
  heat = new Heat({ maxZoom: 24, maxNativeZoom: 24, tileSize: 256, zIndex: 2, className: "heat-layer", opacity: state.heatOpacity });
  heat.on("tileunload", (e) => e.tile.abort.abort());
  heat.on("load", () => { if (!addUpView()) countView(); askHover(); });
  if ($("show-heat").checked) heat.addTo(map);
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
  const p = new URLSearchParams(queryPart);
  if (queryPart) {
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
  return { id, view, hashTime, hashBox, query: p, zones: { name: p.get("zones"), zone: p.get("zone"), heat: p.has("heat"), perKm2: p.has("km2") } };
}

function syncBase() {
  if (!base) return;
  if ($("show-base").checked) base.addTo(map); else map.removeLayer(base);
  const el = base.getContainer();
  if (el) el.classList.toggle("base-light", $("light-base").checked);
}
function setHeat(on) {
  $("show-heat").checked = on;
  if (!heat) return;
  if (on) { heat.addTo(map); heat.setOpacity(state.heatOpacity); } else { invalidateScrub(); map.removeLayer(heat); }
  scheduleScrubFrame();
}
$("show-heat").addEventListener("change", (e) => { setHeat(e.target.checked); if (zones) writeAddress(true); });
$("show-base").addEventListener("change", syncBase);
$("light-base").addEventListener("change", syncBase);
function syncOpacity() {
  const pct = Math.min(100, Math.max(25, Number($("heat-opacity").value) || 90));
  state.heatOpacity = pct / 100;
  $("heat-opacity-val").textContent = `${pct}%`;
  if (heat) heat.setOpacity(state.heatOpacity);
  map.getPane("zones").style.opacity = state.heatOpacity;
}
$("heat-opacity").addEventListener("input", syncOpacity);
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
// On a phone the panel lies over the map: one can look through it while one of its sliders moves.
for (const kind of ["input", "change", "pointerup", "pointercancel"]) {
  $("side").addEventListener(kind, (e) => $("side").classList.toggle("through", kind === "input" && e.target.type === "range"));
}
window.addEventListener("resize", () => {
  if (state.time) drawSparkline();
  clearTimeout(resized); // Leaflet tells of it only if the middle moves by a whole pixel, 200 ms later
  resized = setTimeout(() => { if (!sizeSeen.equals(map.getSize())) map.fire("moveend"); }, 300);
});
window.addEventListener("hashchange", () => {
  const wanted = parseHash(), dataset = state.datasets.find((d) => d.id === wanted.id);
  setPaint(wanted.query);
  repaint();
  if (dataset) show(dataset, wanted.view, wanted.hashTime, wanted.hashBox, wanted.zones);
});

function titleButtons() {
  for (const button of $("switch").children) {
    const d = state.datasets.find((x) => x.id === button.dataset.id);
    if (!d) continue;
    const { title, unit } = datasetDisplay(d), size = d.storage && d.storage.bytes ? ` · ${fmtBytes(d.storage.bytes)}` : "";
    button.title = `${title} (${format(d.points)} ${unit}${size}${d.time ? " · timed" : ""})`;
  }
}
function start(datasets) {
  state.datasets = datasets;
  for (const d of datasets) {
    const disp = datasetDisplay(d);
    const button = document.createElement("button");
    button.dataset.id = d.id;
    button.textContent = disp.btn;
    if (d.time) button.classList.add("has-time");
    button.addEventListener("click", () => show(state.datasets.find((x) => x.id === d.id) || d, null, null, null));
    $("switch").append(button);
  }
  titleButtons();
  const wanted = parseHash();
  const first = datasets.find((d) => d.id === wanted.id) || datasets[0];
  if (!first) { showError("No datasets loaded."); return; }
  const same = first.id === wanted.id;
  setPaint(wanted.query);
  show(first, same ? wanted.view : null, same ? wanted.hashTime : null, same ? wanted.hashBox : null, same ? wanted.zones : {});
  refreshEngine();
}
if (!window.DecompressionStream) showError("This browser is too old for this map. Chrome 103, Firefox 113 and Safari 16.4 can show it.");
else fetch("/api/datasets").then((r) => (r.ok ? r.json() : Promise.reject(new Error(`the server answered ${r.status}`))))
  .then(({ datasets, basemap: bm }) => {
    // serve --basemap: absent means OpenStreetMap, null none at all. The credit is text, so Leaflet gets it escaped.
    if (bm === null) $("show-base").parentElement.style.display = $("light-base").parentElement.style.display = "none";
    else {
      base = L.tileLayer(bm ? bm.url : "https://tile.openstreetmap.org/{z}/{x}/{y}.png", {
        maxNativeZoom: 19, maxZoom: 24, className: "base-dark", zIndex: 1,
        attribution: bm ? bm.credit.replace(/&/g, "&amp;").replace(/</g, "&lt;")
          : '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors',
      });
    }
    start(datasets);
    syncBase(); // Firefox keeps the controls as they were before the page was loaded again
    syncOpacity();
  }, (error) => showError(`Can't load the dataset list: ${error.message}`));

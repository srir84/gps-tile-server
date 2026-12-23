/* sw.js: multi-tab-safe Service Worker bridging same-origin /api/*, /tiles/*, /healthz,
 * /metrics from the www/ map UI to each tab's dedicated gpstiles WASM Worker (step 36). The
 * page may lie in any folder of a web server (step 45): of a client that it controls, a service
 * worker gets all requests, whatever their paths are. */
"use strict";

const FOLDER = new URL("./", self.location).pathname;

// Per-tab worker port table so multiple open tabs on the same origin never clobber each other.
const tabPorts = new Map();     // tabId -> { port, pending: Map<id, {resolve,reject}>, shellClientId }
const clientToTab = new Map();  // clientId (parent shell OR child map.html iframe) -> tabId
const needPortLocks = new Map(); // key ("all" or tabId) -> Promise
let nextReqId = 1;

function rejectPending(entry, reason) {
  if (!entry) return;
  for (const [, p] of entry.pending) {
    p.reject(new Error(reason));
  }
  entry.pending.clear();
}

function detachTab(tabId, reason) {
  const entry = tabPorts.get(tabId);
  if (!entry) return;
  tabPorts.delete(tabId);
  rejectPending(entry, reason);
  try { entry.port.close(); } catch {}
}

function attachPort(tabId, shellClientId, port) {
  const prev = tabPorts.get(tabId);
  if (prev) {
    rejectPending(prev, "worker port replaced");
    try { prev.port.close(); } catch {}
  }
  const entry = { port, pending: new Map(), shellClientId: shellClientId || null };
  tabPorts.set(tabId, entry);
  if (shellClientId) clientToTab.set(shellClientId, tabId);
  port.onmessage = (ev) => {
    const msg = ev.data || {};
    const p = entry.pending.get(msg.id);
    if (!p) return;
    if (msg.busy) {
      p.wait(); // it is still reading from the server that has the data
      return;
    }
    entry.pending.delete(msg.id);
    p.resolve(msg);
  };
  port.onmessageerror = () => {
    detachTab(tabId, "worker port message error");
  };
  port.start();
}

async function gcClients() {
  try {
    const live = await self.clients.matchAll({ type: "window", includeUncontrolled: true });
    const liveIds = new Set(live.map((c) => c.id));
    for (const cid of [...clientToTab.keys()]) {
      if (!liveIds.has(cid)) clientToTab.delete(cid);
    }
    for (const [tid, entry] of [...tabPorts.entries()]) {
      if (entry.shellClientId && !liveIds.has(entry.shellClientId)) {
        detachTab(tid, "tab closed");
      }
    }
  } catch {}
}

self.addEventListener("install", (ev) => {
  ev.waitUntil(self.skipWaiting());
});

self.addEventListener("activate", (ev) => {
  ev.waitUntil(self.clients.claim());
});

self.addEventListener("message", (ev) => {
  const data = ev.data || {};
  if (data.type === "attach-port" && ev.ports && ev.ports[0]) {
    const tabId = typeof data.tabId === "string" && data.tabId ? data.tabId : "default";
    const shellClientId = ev.source && ev.source.id ? ev.source.id : null;
    attachPort(tabId, shellClientId, ev.ports[0]);
    const finish = () => {
      if (ev.ports[1]) {
        ev.ports[1].postMessage({ ok: true, tabId });
        try { ev.ports[1].close(); } catch {}
      } else if (ev.source) {
        ev.source.postMessage({ type: "port-ready", tabId });
      }
    };
    ev.waitUntil(self.clients.claim().catch(() => {}).then(gcClients).then(finish));
  } else if (data.type === "detach-tab" && typeof data.tabId === "string") {
    detachTab(data.tabId, "tab unloaded");
  }
});

// The tab that a page is in: "" if it is a page of ours, but hasn't said its tab since this service worker started, null if it is
// another one. Where this folder is all of a web site, that may have pages of its own, and its own /api/... and /tiles/...
async function tabOfClient(clientId) {
  if (clientToTab.has(clientId)) return clientToTab.get(clientId);
  const client = clientId ? await self.clients.get(clientId).catch(() => null) : null;
  if (!client) return null;
  const { pathname, searchParams } = new URL(client.url);
  const page = pathname.startsWith(FOLDER) ? pathname.slice(FOLDER.length).replace(/\.html$/, "") : null; // some hosts take the ".html" off
  if (!["", "index", "map"].includes(page)) return null;
  const tab = page === "map" && searchParams.get("tab") || "";
  if (tab) clientToTab.set(clientId, tab);
  return tab;
}

async function ensureTabEntry(clientId, tabId) {
  if (tabId && tabPorts.has(tabId)) {
    return { tabId, entry: tabPorts.get(tabId) };
  }
  const lockKey = tabId || "all";
  if (!needPortLocks.has(lockKey)) {
    const p = (async () => {
      const clients = await self.clients.matchAll({ type: "window", includeUncontrolled: true });
      for (const c of clients) {
        if (!tabId || clientToTab.get(c.id) === tabId || !clientToTab.has(c.id)) {
          c.postMessage({ type: "need-port", tabId: tabId || null });
        }
      }
      const deadline = Date.now() + 3000;
      while (Date.now() < deadline) {
        const resolved = tabId || clientToTab.get(clientId);
        if (resolved && tabPorts.has(resolved)) return;
        await new Promise((r) => setTimeout(r, 25));
      }
    })().finally(() => {
      needPortLocks.delete(lockKey);
    });
    needPortLocks.set(lockKey, p);
  }
  await needPortLocks.get(lockKey);
  tabId = tabId || clientToTab.get(clientId);
  if (tabId && tabPorts.has(tabId)) {
    return { tabId, entry: tabPorts.get(tabId) };
  }
  return null;
}

// What a request asks the reader for: {pathname, search}, as the native server knows them, or null. The map asks for these paths
// wherever this folder is, also if that has such a path itself. Links in the map lead to LINK (wasm/index.html), or else no service
// worker would get the click, or another one, and nobody would know the tab: that is said there, too.
const API = /^\/(?:api\/datasets(?:\/[\w-]+(?:\/[\w.-]+)?)?|tiles\/[^/]+\/[^/]+\/[^/]+\/[^/]+|healthz|metrics)$/;
const LINK = `${FOLDER}gpstiles-answer`;
const OWN = /^(?:leaflet\/)?[\w.-]+\.(?:js|css|html|json|wasm)$/; // the files of the pages, in this folder
function questionOf(url) {
  if (url.origin !== self.location.origin) return null;
  const tab = url.pathname === LINK && url.searchParams.get("tab"), { pathname, search } = tab ? new URL(url.searchParams.get("to"), url.origin) : url;
  if (!tab && pathname.startsWith(FOLDER) && OWN.test(pathname.slice(FOLDER.length))) return null;
  return API.test(pathname) ? { pathname, search, tab } : null;
}

async function handleApiFetch(request, clientId, { pathname, search, tab }) {
  const url = new URL(request.url);
  tab = tab || await tabOfClient(clientId);
  if (tab === null) return fetch(request);
  const method = request.method.toUpperCase();
  if (method !== "GET" && method !== "HEAD") {
    return new Response("405 method not allowed\n", {
      status: 405,
      headers: {
        "Content-Type": "text/plain; charset=utf-8",
        Allow: "GET, HEAD",
        "Cache-Control": "no-store",
        "X-Content-Type-Options": "nosniff",
      },
    });
  }
  const target = await ensureTabEntry(clientId, tab);
  if (!target) {
    return new Response("503 wasm engine not attached\n", {
      status: 503,
      headers: {
        "Content-Type": "text/plain; charset=utf-8",
        "Cache-Control": "no-store",
        "X-Content-Type-Options": "nosniff",
      },
    });
  }
  const { tabId, entry } = target;
  const id = nextReqId++;
  const inm = request.headers.get("If-None-Match") || "";
  const respMsg = await new Promise((resolve, reject) => {
    let timer = 0;
    const wait = () => {
      clearTimeout(timer);
      timer = setTimeout(() => {
        entry.pending.delete(id);
        // Clear dead port so subsequent fetches immediately trigger need-port recovery.
        if (tabPorts.get(tabId) === entry) detachTab(tabId, "worker timeout");
        reject(new Error("worker timeout"));
      }, 30000);
    };
    wait();
    entry.pending.set(id, {
      wait,
      resolve: (m) => { clearTimeout(timer); resolve(m); },
      reject: (e) => { clearTimeout(timer); reject(e); },
    });
    try {
      entry.port.postMessage({
        type: "http",
        id,
        method,
        pathname,
        search,
        scheme: url.protocol.replace(":", ""),
        host: url.host,
        ifNoneMatch: inm,
        ask: request.headers.get("X-Ask") || "", // the page's number for it, to stop it
      });
    } catch (err) {
      clearTimeout(timer);
      entry.pending.delete(id);
      if (tabPorts.get(tabId) === entry) detachTab(tabId, "worker port closed");
      reject(err);
    }
  }).catch((err) => ({
    status: 500,
    headers: {
      "Content-Type": "text/plain; charset=utf-8",
      "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff",
    },
    body: new TextEncoder().encode(`500 ${err.message}\n`).buffer,
  }));

  const headers = new Headers(respMsg.headers || {});
  if (!headers.has("X-Content-Type-Options")) {
    headers.set("X-Content-Type-Options", "nosniff");
  }
  const body = method === "HEAD" || respMsg.status === 304 ? null : (respMsg.body || new ArrayBuffer(0));
  return new Response(body, { status: respMsg.status || 500, headers });
}

self.addEventListener("fetch", (ev) => {
  const url = new URL(ev.request.url);
  // Associate child map.html iframe's resultingClientId with its parent shell's tabId.
  if (url.origin === self.location.origin && url.pathname === `${FOLDER}map.html`) {
    const tab = url.searchParams.get("tab");
    if (tab && ev.resultingClientId) {
      clientToTab.set(ev.resultingClientId, tab);
    }
    return;
  }
  // The worker that reads the data asks for parts of files, and whoever uploaded them may call a folder "tiles".
  const question = ev.request.headers.has("Range") ? null : questionOf(url);
  if (question) ev.respondWith(handleApiFetch(ev.request, ev.clientId, question));
});

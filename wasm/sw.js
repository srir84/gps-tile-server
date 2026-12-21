/* sw.js: multi-tab-safe Service Worker bridging same-origin /api/*, /tiles/*, /healthz,
 * /metrics from the unmodified www/ map UI (served at origin root /) to each tab's
 * dedicated gpstiles WASM Worker (step 36). */
"use strict";

// Per-tab worker port table so multiple open tabs on the same origin never clobber each other.
const tabPorts = new Map();     // tabId -> { port, pending: Map<id, {resolve,reject}>, shellClientId }
const clientToTab = new Map();  // clientId (parent shell OR child map.html iframe) -> tabId
const needPortLocks = new Map(); // key ("all" or tabId) -> Promise
let latestTabId = null;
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
  if (latestTabId === tabId) {
    const keys = [...tabPorts.keys()];
    latestTabId = keys.length ? keys[keys.length - 1] : null;
  }
}

function attachPort(tabId, shellClientId, port) {
  const prev = tabPorts.get(tabId);
  if (prev) {
    rejectPending(prev, "worker port replaced");
    try { prev.port.close(); } catch {}
  }
  const entry = { port, pending: new Map(), shellClientId: shellClientId || null };
  tabPorts.set(tabId, entry);
  latestTabId = tabId;
  if (shellClientId) clientToTab.set(shellClientId, tabId);
  port.onmessage = (ev) => {
    const msg = ev.data || {};
    const p = entry.pending.get(msg.id);
    if (!p) return;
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

async function resolveTabIdForClient(clientId) {
  if (clientId && clientToTab.has(clientId)) return clientToTab.get(clientId);
  if (clientId && self.clients && typeof self.clients.get === "function") {
    try {
      const cl = await self.clients.get(clientId);
      if (cl && cl.url) {
        const u = new URL(cl.url);
        const tab = u.searchParams.get("tab");
        if (tab) {
          clientToTab.set(clientId, tab);
          return tab;
        }
      }
    } catch {}
  }
  // Never cross-route an unknown client to another tab when multiple tabs are attached.
  return tabPorts.size === 1 ? latestTabId : null;
}

async function ensureTabEntry(clientId) {
  let tabId = await resolveTabIdForClient(clientId);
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
        const resolved = (clientId && clientToTab.get(clientId)) || tabId || (tabPorts.size === 1 ? latestTabId : null);
        if (resolved && tabPorts.has(resolved)) return;
        await new Promise((r) => setTimeout(r, 25));
      }
    })().finally(() => {
      needPortLocks.delete(lockKey);
    });
    needPortLocks.set(lockKey, p);
  }
  await needPortLocks.get(lockKey);
  tabId = await resolveTabIdForClient(clientId);
  if (tabId && tabPorts.has(tabId)) {
    return { tabId, entry: tabPorts.get(tabId) };
  }
  return null;
}

function shouldIntercept(url) {
  if (url.origin !== self.location.origin) return false;
  const p = url.pathname;
  return (
    p === "/api/datasets" ||
    p.startsWith("/api/datasets/") ||
    p.startsWith("/tiles/") ||
    p === "/healthz" ||
    p === "/metrics"
  );
}

async function handleApiFetch(request, clientId) {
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
  const target = await ensureTabEntry(clientId);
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
  const url = new URL(request.url);
  const id = nextReqId++;
  const inm = request.headers.get("If-None-Match") || "";
  const respMsg = await new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      entry.pending.delete(id);
      // Clear dead port so subsequent fetches immediately trigger need-port recovery.
      if (tabPorts.get(tabId) === entry) detachTab(tabId, "worker timeout");
      reject(new Error("worker timeout"));
    }, 30000);
    entry.pending.set(id, {
      resolve: (m) => { clearTimeout(timer); resolve(m); },
      reject: (e) => { clearTimeout(timer); reject(e); },
    });
    try {
      entry.port.postMessage({
        type: "http",
        id,
        method,
        pathname: url.pathname,
        search: url.search,
        scheme: url.protocol.replace(":", ""),
        host: url.host,
        ifNoneMatch: inm,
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
  if (url.origin === self.location.origin && url.pathname === "/map.html") {
    const tab = url.searchParams.get("tab");
    if (tab && ev.resultingClientId) {
      clientToTab.set(ev.resultingClientId, tab);
    }
    return;
  }
  if (!shouldIntercept(url)) return;
  ev.respondWith(handleApiFetch(ev.request, ev.clientId));
});

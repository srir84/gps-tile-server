#!/usr/bin/env node
// ask.mjs: asks the browser reader (wasm/worker.js with wasm/dist/gpstiles.wasm) questions without a browser, for step-42.sh.
// node ask.mjs FILE... : opens each .gpt, .gpt2 or .gpsm (with the segments beside it), then answers URL paths, one per line
// of its input, with one line of JSON each: {"status", "headers", "body"}, the body as Latin-1. A line with several paths and
// spaces between them: all are asked at once, and the line of JSON is a list.
// Step 45: a FILE may be the address of a .gpt2 or .gpsm on a web server. Then the answers also say {"ms", "bytes", "requests"}:
// how long it took, and what was fetched so far. In place of a path, "+URL" opens one more, "-ID" closes one, "~300/tiles/..."
// asks, but doesn't want the answer any more after 300 milliseconds, and "^300" before any of these waits so long first.
// GPSTILES_LIMITS='{"REMOTE_KEEP": 1}': with another limit than usual, in MB (REMOTE_SILENCE, REMOTE_LOOK: in milliseconds). Then the
// answers also say how many bytes are in "memory", the "most" that were there or on their way, and how many questions are "open".
// With REMOTE_STORE among them there is a store for pieces, like a browser's: of 40 it loses two, spoils two, can't read two, and is
// silent once, and it has no room for one of 200 more. Then the answers also say what the "store" gave, and how many bytes are "kept"
// there. GPSTILES_STORE=FILE: a store without faults, which is in this file for the next visit, or, with "spoiled:" before the
// name, one of whose pieces each has a wrong byte.
"use strict";

import fs from "node:fs";
import path from "node:path";
import readline from "node:readline";
import v8 from "node:v8";
import vm from "node:vm";
import { createRequire } from "node:module";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");

// What the worker needs of a browser: files that are read in slices, and messages.
class DiskFile {
  constructor(name) {
    this.fd = fs.openSync(name, "r");
    const { size, mtimeMs } = fs.fstatSync(this.fd);
    Object.assign(this, { name: path.basename(name), size, lastModified: mtimeMs });
  }
  slice(from, to) {
    return { file: this, from, to };
  }
}
globalThis.FileReaderSync = class {
  readAsArrayBuffer(part) {
    const { file, from, to } = part.file ? part : { file: part, from: 0, to: part.size };
    const bytes = new Uint8Array(to - from);
    let n = 0;
    for (let got = 1; got > 0 && n < bytes.length; n += got) got = fs.readSync(file.fd, bytes, n, bytes.length - n, from + n);
    return bytes.buffer.slice(0, n);
  }
};
globalThis.createGpstiles = createRequire(import.meta.url)(path.join(ROOT, "wasm/dist/gpstiles.js"));
const answers = new Map(); // the number of a message -> who waits for the worker's answer
const traffic = { bytes: 0, requests: 0 };
let most = 0;
globalThis.self = {
  postMessage: (m) => {
    if (m.type === "traffic") {
      Object.assign(traffic, { bytes: m.bytes, requests: m.requests });
      most = Math.max(most, net.held());
    }
    else if (answers.has(m.id) && m.type !== "progress") answers.get(m.id)(m);
  },
  location: { href: "http://127.0.0.1/parts/of/a/site/" }, // the store's keys begin like that, too
};
const limits = JSON.parse(process.env.GPSTILES_LIMITS || "{}");
const [, spoil, visits] = /^(spoiled:)?(.*)$/.exec(process.env.GPSTILES_STORE || "");
const store = { right: 0, wrong: 0, gone: 0, unreadable: 0, silent: 0, full: 0, "put again": 0 };
const kept = visits && fs.existsSync(visits) ? v8.deserialize(fs.readFileSync(visits)) : new Map(); // address -> bytes
if (limits.REMOTE_STORE) {
  const spoiled = new Set();
  let puts = 0, looks = 0, refused = "";
  if (spoil) for (const [url, bytes] of kept) spoiled.add(url), bytes[bytes.length >> 1] ^= 64;
  self.caches = { open: async () => ({
    keys: async () => [...kept.keys()].map((url) => ({ url })),
    put: async (url, r) => {
      if (url === refused) store["put again"]++;
      refused = "";
      if (++puts % 200 === 99 && !visits) {
        refused = url;
        store.full++;
        throw new Error("QuotaExceededError");
      }
      kept.set(url, new Uint8Array(await r.arrayBuffer()));
      spoiled.delete(url);
    },
    delete: async (url) => kept.delete(url),
    match: async (url) => {
      const n = visits ? 0 : ++looks % 40;
      if (n % 20 === 19) kept.delete(url);
      const bytes = kept.get(url);
      if (n % 20 === 14 && bytes) {
        store.unreadable++;
        return new Response(new ReadableStream({ start: (c) => c.error(new Error("NotReadableError")) }));
      }
      if (n === 4 && bytes) {
        store.silent++;
        return new Promise(() => {});
      }
      if (n % 20 === 9 && bytes) {
        bytes[(looks * 7919) % bytes.length] ^= 64; // and so it stays
        spoiled.add(url);
      }
      store[!bytes ? "gone" : spoiled.has(url) ? "wrong" : "right"]++;
      return bytes && new Response(bytes);
    },
  }) };
}
const sources = ["remote.js", "worker.js"].map((name) => [name, fs.readFileSync(path.join(ROOT, "wasm", name), "utf8")]);
for (const [name, mb] of Object.entries(limits)) {
  const at = new RegExp(`(const ${name} = )\\d+( << 20)?;`), source = sources.find(([, text]) => at.test(text));
  if (!source) throw new Error(`there is no limit ${name}`);
  source[1] = source[1].replace(at, (_, start, unit) => `${start}${Math.round(mb * (unit ? 1 << 20 : 1))};`);
}
for (const [filename, text] of sources) vm.runInThisContext(text, { filename });
/* global net */
const memory = () => [...net.files].reduce((n, f) => f.parts.reduce((m, p) => m + p.bytes.length, n), 0);
const state = () => ({ ...traffic, ...(process.env.GPSTILES_LIMITS ? { memory: memory(), most, open: vm.runInThisContext("asking.size") } : {}),
  ...(limits.REMOTE_STORE ? { store: { ...store }, kept: [...kept.values()].reduce((n, bytes) => n + bytes.length, 0) } : {}) });

const onServer = (name) => /^https?:/.test(name);
let numbers = 0;

// Says something to the worker, as the page does. -> its answer
function tell(message) {
  const id = ++numbers;
  return new Promise((resolve) => {
    answers.set(id, resolve);
    void self.onmessage({ data: { ...message, id } });
  }).finally(() => answers.delete(id));
}

// The tables of zones that lie beside a file on the disk are opened, too.
async function open(name) {
  const folder = path.dirname(name), beside = (end) => fs.readdirSync(folder).filter((n) => n.endsWith(end)).map((n) => new DiskFile(path.join(folder, n)));
  const said = await tell(onServer(name)
    ? { type: "open-urls", urls: [name] }
    : name.endsWith(".gpsm")
    ? { type: "open-manifest", manifestFile: new DiskFile(name), segmentFiles: beside(".gpt2") }
    : { type: "open-file", file: new DiskFile(name) });
  if (!onServer(name) && said.ok) await tell({ type: "open-zones", files: beside(".gpzt") });
  return said;
}

for (const name of process.argv.slice(2)) {
  const { ok, error, errors = [] } = await open(name);
  if (!ok || errors.length > 0) throw new Error(`${name}: ${error || errors[0]}`);
}

// The worker's port, as the service worker uses it.
const port = {}, waiting = new Map();
port.postMessage = (m) => {
  if (m.busy) return;
  waiting.get(m.id)(m);
  waiting.delete(m.id);
};
port.close = port.start = () => {};
globalThis.attachSwPort(port);

async function ask(it) {
  const [, wait, what] = /^(?:\^(\d+))?(.*)$/.exec(it);
  if (wait) await new Promise((go) => setTimeout(go, Number(wait)));
  const start = performance.now();
  if (/^[+-]/.test(what)) {
    const said = await (what[0] === "+" ? open(what.slice(1)) : tell({ type: "remove", datasetId: what.slice(1) }));
    return { ...said, ms: performance.now() - start, ...state() };
  }
  const [, patience, pathname, search] = /^(?:~(\d+))?([^?]*)(.*)$/.exec(what), id = ++numbers;
  const answered = new Promise((resolve) => waiting.set(id, resolve));
  void port.onmessage({ data: { type: "http", id, method: "GET", pathname, search, scheme: "http", host: "127.0.0.1", ifNoneMatch: "", ask: String(id) } });
  if (patience) setTimeout(() => void self.onmessage({ data: { type: "cancel", ask: String(id) } }), Number(patience));
  const { status, headers, body } = await answered;
  return { status, headers, body: Buffer.from(body).toString("latin1"), ms: performance.now() - start, ...state() };
}

for await (const line of readline.createInterface({ input: process.stdin })) {
  const said = await Promise.all(line.split(" ").map(ask));
  console.log(JSON.stringify(line.includes(" ") ? said : said[0]));
}
if (visits) fs.writeFileSync(visits, v8.serialize(kept));

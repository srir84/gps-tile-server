#!/usr/bin/env node
// ask.mjs: asks the browser reader (wasm/worker.js with wasm/dist/gpstiles.wasm) questions without a browser, for step-42.sh.
// node ask.mjs FILE... : opens each .gpt, .gpt2 or .gpsm (with the segments beside it), then answers URL paths, one per line
// of its input, with one line of JSON each: {"status", "headers", "body"}, the body as Latin-1.
"use strict";

import fs from "node:fs";
import path from "node:path";
import readline from "node:readline";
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
let answer;
globalThis.self = { postMessage: (m) => { if (m.type !== "progress") answer = m; } };
vm.runInThisContext(fs.readFileSync(path.join(ROOT, "wasm/worker.js"), "utf8"), { filename: "worker.js" });

for (const name of process.argv.slice(2)) {
  const folder = path.dirname(name);
  await self.onmessage({ data: name.endsWith(".gpsm")
    ? { type: "open-manifest", manifestFile: new DiskFile(name),
        segmentFiles: fs.readdirSync(folder).filter((n) => n.endsWith(".gpt2")).map((n) => new DiskFile(path.join(folder, n))) }
    : { type: "open-file", file: new DiskFile(name) } });
  if (!answer.ok) throw new Error(`${name}: ${answer.error}`);
}

for await (const line of readline.createInterface({ input: process.stdin })) {
  const at = line.indexOf("?");
  const [pathname, search] = at < 0 ? [line, ""] : [line.slice(0, at), line.slice(at)];
  const { status, headers, body } = globalThis.handleHttp({ pathname, search });
  console.log(JSON.stringify({ status, headers, body: Buffer.from(body).toString("latin1") }));
}

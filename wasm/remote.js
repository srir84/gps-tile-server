/* remote.js: files that lie on a web server, for worker.js (step 45). It keeps the pieces that were fetched, and fetches the ones
 * that a question misses with HTTP Range requests: what is close together in one, and nothing twice. Whether the bytes are the
 * right ones isn't decided here: the reader checks each piece against its CRC-32. That is why no ETags are compared, either. */
"use strict";

const REMOTE_KEEP = 128 << 20; // bytes in memory: beyond that, the pieces that weren't used for longest go
const REMOTE_MOST = 256 << 20; // bytes in memory and on their way: beyond that, only the oldest question gets more
const REMOTE_STORE = 256 << 20; // bytes that stay for the next visit: beyond that, the oldest go
const REMOTE_PIECE = 1 << 20; // bytes of one entry there: a question that needs a little of it doesn't bring much more into memory
const REMOTE_GAP = 16 << 10; // pieces that are closer together come in one request...
const REMOTE_REQUESTS = 48; // ...and if there would be more than that at once, so do ones that are further apart
const REMOTE_WASTE = 2.5; // but no more than so many times the bytes that are needed
const REMOTE_AT_ONCE = 100; // requests on their way at the same time: browsers refuse them when there are thousands
const REMOTE_WHOLE = 64 << 20; // what all files of a dataset may have together on a server that sends no parts
const REMOTE_SILENCE = 20000; // milliseconds: a request is given up if it takes longer to be answered, or then for the next REMOTE_LITTLE bytes
const REMOTE_LITTLE = 1024;
const REMOTE_LOOK = 2000; // milliseconds that the browser's store may take for one piece: then it is fetched
// How often something may go wrong, by the kind of its RemoteError, until it isn't tried again: "again": the server is busy, or the
// connection broke. "silent": nothing comes. "changed": the file isn't the one that was opened. "unable": it seems that the server
// can't do what is needed. All together: as often as "again". Others: once.
const REMOTE_TRIES = { again: 5, silent: 3, changed: 3, unable: 3 };

class RemoteError extends Error {
  // status: of the answer to the question that needed the piece. kind: see REMOTE_TRIES, or "none": there is no such file.
  // file: which one it is about
  constructor(status, message, kind, file) {
    super(file ? `${file.name}: ${message}` : message);
    Object.assign(this, { status, kind, file, reason: message });
  }
}

// "a%20b" as "a b". A % that stands for itself stays.
function decoded(text) {
  try {
    return decodeURIComponent(text);
  } catch {
    return text;
  }
}

class RemoteFile {
  // dataset: all of its files, of which this will be one
  constructor(url, dataset) {
    this.url = url;
    this.host = new URL(url).host;
    this.name = decoded(new URL(url).pathname.split("/").pop()) || url;
    this.size = 0; // not known yet
    this.sure = true; // false: nobody has checked yet whether what comes is this file at all
    this.dataset = dataset;
    this.whole = false; // the server has sent all of it when it was asked for a part
    this.all = null; // while that is on its way, for the other requests to the file: {come, stop}, a promise and what ends it
    this.parts = []; // {from, to, bytes, used}: sorted, and none overlaps another
    this.coming = []; // {from, to, part, users, stop, done}: requests on their way
    this.tag = ""; // its address and version, for the store
    this.closed = false;
  }

  // The number of the last part that starts at `off` or before, or -1.
  before(off) {
    let lo = 0, hi = this.parts.length;
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (this.parts[mid].from <= off) lo = mid + 1;
      else hi = mid;
    }
    return lo - 1;
  }

  // Whether all of from..to is here. If it is, `run`, one of a question, uses its parts.
  has(from, to, run) {
    const first = this.before(from);
    if (first < 0) return false;
    for (let i = first, at = from; at < to; i++) {
      const p = this.parts[i];
      if (!p || p.from > at || p.to <= at) return false;
      at = p.to;
    }
    for (let i = first; i < this.parts.length && this.parts[i].from < to; i++) {
      this.parts[i].used = run.number;
      run.uses.add(this.parts[i]);
    }
    return true;
  }

  // The parts that have something of from..to.
  within(from, to) {
    const out = [];
    for (let i = Math.max(0, this.before(from)); i < this.parts.length && this.parts[i].from < to; i++) if (this.parts[i].to > from) out.push(this.parts[i]);
    return out;
  }

  // What isn't here of from..to, as [from, to] pairs.
  lacking(from, to) {
    return without(this.within(from, to), from, to);
  }

  // Copies from..to, all of which is here.
  copy(from, to, target) {
    for (const p of this.within(from, to)) {
      const a = Math.max(from, p.from);
      target.set(p.bytes.subarray(a - p.from, Math.min(to, p.to) - p.from), a - from);
    }
  }

  add(from, bytes, used) {
    for (const [a, b] of this.lacking(from, from + bytes.length)) {
      const part = b - a === bytes.length ? bytes : bytes.slice(a - from, b - from);
      this.parts.splice(this.before(a) + 1, 0, { from: a, to: b, bytes: part, used });
    }
  }

  // Takes from..to out of the parts.
  cut(from, to) {
    for (const p of this.within(from, to)) {
      const rest = without([{ from, to }], p.from, p.to).map(([a, b]) => ({ from: a, to: b, bytes: p.bytes.slice(a - p.from, b - p.from), used: p.used }));
      this.parts.splice(this.parts.indexOf(p), 1, ...rest);
    }
  }

  stop(request) {
    const i = this.coming.indexOf(request);
    if (i < 0) return; // it has come
    this.coming.splice(i, 1);
    request.stop.abort();
  }
}

// What was fetched stays in the browser's Cache Storage for the next visit, and the reader checks it then like anything else.
// The browsers' own cache is no help: when several parts of a file are asked for at once, Chrome's fetches some of them two or
// three times and then keeps none (seen with 150), and others never keep parts. A key has the file's whole address in it: what one
// server sent is never taken for another one's.
class RemoteStore {
  constructor() {
    this.parts = new Map(); // key -> {key, tag, from, to}: the oldest first
    this.tags = new Map(); // tag -> Set of the same
    this.total = 0;
    this.written = 0; // bytes, since it was counted what is there
    this.cache = null; // without one, nothing is kept
    this.ready = soon(500, this.open());
  }

  async open() {
    if (!self.caches) return;
    this.cache = await self.caches.open("gpstiles-parts");
    await this.count();
  }

  // Other tabs write, too.
  async count() {
    const keys = await this.cache.keys();
    this.parts.clear();
    this.tags.clear();
    this.total = this.written = 0;
    for (const { url } of keys) this.note(url);
  }

  note(key) {
    const [, tag, from, to] = /\/parts\/([^/]+\/[^/]+)\/(\d+)-(\d+)$/.exec(key) || []; // this page's folder may be called "parts", too
    if (!tag) this.cache.delete(key).catch(() => {});
    if (!tag || this.parts.has(key)) return;
    const part = { key, tag, from: Number(from), to: Number(to) };
    this.parts.set(key, part);
    if (!this.tags.has(tag)) this.tags.set(tag, new Set());
    this.tags.get(tag).add(part);
    this.total += to - from;
  }

  // The parts that have something of from..to.
  of(tag, from, to) {
    return [...this.tags.get(tag) || []].filter((p) => p.from < to && p.to > from);
  }

  // The bytes of a part, or null if the browser has dropped it, or can't read it.
  async read(part) {
    const bytes = await soon(REMOTE_LOOK, this.cache.match(part.key).then((r) => r.arrayBuffer()));
    if (bytes && bytes.byteLength === part.to - part.from) return new Uint8Array(bytes);
    this.drop([part]);
    return null;
  }

  async put(tag, from, bytes) {
    if (!this.cache || !tag) return;
    const to = from + bytes.length, pieces = new Map(); // key -> bytes
    for (let at = from; at < to; at += REMOTE_PIECE) {
      const piece = bytes.subarray(at - from, at - from + REMOTE_PIECE);
      pieces.set(new URL(`parts/${tag}/${at}-${at + piece.length}`, self.location.href).href, piece);
    }
    this.drop(this.of(tag, from, to).filter((p) => p.from >= from && p.to <= to && !pieces.has(p.key))); // older, and not needed any more
    try {
      for (const [key, piece] of pieces) {
        await this.cache.put(key, new Response(piece)).catch(async () => { // no room
          await this.shrink(this.total / 2);
          await this.cache.put(key, new Response(piece));
        });
        this.note(key);
        this.written += piece.length;
        if (this.written > REMOTE_STORE / 4) await this.count();
        if (this.total > REMOTE_STORE) await this.shrink(REMOTE_STORE);
      }
    } catch { /* then it is fetched again the next time */ }
  }

  // Drops the oldest parts, until all others together have no more than `most` bytes.
  shrink(most) {
    const old = [];
    let total = this.total;
    for (const p of this.parts.values()) {
      if (total <= most) break;
      total -= p.to - p.from;
      old.push(p);
    }
    return this.drop(old);
  }

  drop(parts) {
    for (const { key } of parts) {
      const p = this.parts.get(key); // it may have been counted again meanwhile
      if (!p) continue;
      this.parts.delete(key);
      this.tags.get(p.tag).delete(p);
      this.total -= p.to - p.from;
    }
    return Promise.all(parts.map((p) => this.cache.delete(p.key).catch(() => {})));
  }
}

class RemoteNet {
  // onTraffic(bytes, requests) is called whenever something came.
  constructor(fetcher, onTraffic) {
    this.fetcher = fetcher;
    this.onTraffic = onTraffic || (() => {});
    this.store = new RemoteStore();
    this.files = new Set();
    this.queue = []; // [file, from, to] of the questions of the last few milliseconds: the tiles of a view ask for the same places
    this.queued = new Map(); // the same, each place once
    this.sending = null;
    this.batch = 0; // counts how often requests were sent
    this.sent = new Set(); // requests that aren't through yet: {host, batch, heard}
    this.turns = []; // wakes those that wait because there are REMOTE_AT_ONCE of them
    this.partial = new Set(); // hosts that send parts of files
    this.bytes = 0;
    this.requests = 0;
    this.run = 0; // counts the runs of the reader
  }

  open(url, dataset) {
    const file = new RemoteFile(url, dataset);
    dataset.push(file);
    this.files.add(file);
    return file;
  }

  close(file) {
    this.files.delete(file);
    file.closed = true;
    for (const c of [...file.coming]) file.stop(c);
    if (file.all) file.all.stop();
    file.parts = [];
  }

  // from..to came, and is wrong: forgets it. While a file isn't sure, that goes for all of it, and for its size.
  doubt(file, from, to) {
    if (!file.sure) {
      [from, to] = [0, Infinity];
      file.size = 0;
      file.whole = false;
    }
    file.cut(from, to);
    this.store.drop(this.store.of(file.tag, from, to));
  }

  // The first n bytes of a file, or all of it if it has fewer. A server may send less than it is asked for, and doesn't always say
  // how long the file is: only if it ends before `least` that is worth another question.
  async first(file, n, least) {
    let end = 0;
    for (let from = -1; from < end && end < least; ) {
      from = end;
      await this.start(file, from, n, null).done.catch((e) => { if (from === 0) throw e; });
      for (const p of file.parts) if (p.from === end) end = p.to;
    }
    const bytes = new Uint8Array(Math.min(n, end));
    file.copy(0, bytes.length, bytes);
    return bytes;
  }

  // Resolves when all of wants ([file, from, to]) are here; rejects with a RemoteError if some can't be fetched.
  async bring(wants, signal) {
    for (let rest = wants, turns = 1; rest.length > 0; turns++) { // two or three are enough
      if (turns > 100) throw new RemoteError(500, "some of it doesn't come, and nothing says why", "", rest[0][0]);
      await this.bringSome(rest, signal);
      rest = rest.filter(([file, from, to]) => file.lacking(from, file.size ? Math.min(to, file.size) : to).length > 0);
    }
  }

  async bringSome(wants, signal) {
    for (const want of wants) {
      const [file, from, to] = want;
      this.queue.push(want);
      this.queued.set(`${from} ${to} ${file.url}`, want);
    }
    if (!this.sending) {
      this.sending = this.store.ready.then(() => new Promise((resolve) => {
        const first = performance.now();
        const wait = (n) => setTimeout(() => {
          // Others that are asked at the same time come a little later.
          if (this.queue.length > n && performance.now() - first < 20) wait(this.queue.length);
          else resolve(this.send());
        }, 3);
        wait(this.queue.length);
      }));
    }
    await this.sending;
    const needed = new Map(); // request -> its file
    for (const [file, from, to] of wants) {
      if (file.closed) throw new RemoteError(500, "closed", "changed", file);
      const coming = file.coming.filter((c) => c.from < to && c.to > from);
      // None, and yet it isn't here: then send() waits for the file's first request.
      for (const c of coming.length > 0 || file.lacking(from, to).length === 0 ? coming : file.coming) needed.set(c, file);
    }
    for (const c of needed.keys()) c.users++;
    let stopped = null;
    try {
      const all = Promise.all([...needed.keys()].map((c) => c.done));
      await (signal ? Promise.race([new Promise((_, no) => { // the first of the two, so that it counts even if there is nothing to wait for
        stopped = () => no(new RemoteError(499, "nobody waits for the answer any more"));
        if (signal.aborted) stopped();
        else signal.addEventListener("abort", stopped);
      }), all]) : all);
    } finally {
      if (stopped) signal.removeEventListener("abort", stopped);
      // Nobody needs these now, if they haven't come. The last first: they still wait for a connection.
      for (const [c, file] of [...needed].reverse()) if (--c.users === 0) file.stop(c);
    }
  }

  // One request for what lies close together.
  send() {
    this.batch++;
    this.sending = null;
    this.queued.clear();
    const byFile = new Map();
    for (const [file, from, to] of this.queue.splice(0)) {
      if (file.closed) continue;
      if (!byFile.has(file)) byFile.set(file, []);
      byFile.get(file).push([from, to]);
    }
    for (const [file, list] of byFile) {
      const rest = [];
      for (const [a, b] of merged(list, 0).flatMap(([from, to]) => file.lacking(from, to))) {
        for (const [from, to] of without(file.coming, a, b)) {
          const kept = this.store.of(file.tag, from, to);
          for (const part of kept) this.start(file, part.from, part.to, part);
          rest.push(...without(kept, from, to));
        }
      }
      byFile.set(file, file.whole && rest.length > 0 ? [[0, file.size]] : rest);
    }
    const joined = (gap) => [...byFile].flatMap(([file, list]) => merged(list, gap).map(([from, to]) => [file, from, to]));
    const total = (list) => list.reduce((n, [, from, to]) => n + to - from, 0);
    const needed = total(joined(0));
    let requests = joined(REMOTE_GAP);
    for (let gap = 2 * REMOTE_GAP; requests.length > REMOTE_REQUESTS && gap <= 1 << 20; gap *= 2) {
      const fewer = joined(gap);
      if (total(fewer) > REMOTE_WASTE * needed) break;
      requests = fewer;
    }
    for (const [file, from, to] of requests) {
      // A first request finds out whether the server sends parts. Until then bring() has to ask for the others again.
      if (this.partial.has(file.host) || file.coming.every((c) => c.part)) this.start(file, from, to, null);
    }
  }

  start(file, from, to, part) {
    const c = { from, to, part, users: 0, stop: new AbortController() };
    c.done = this.load(file, c);
    c.done.catch(() => {}); // whoever needs it is told in bring()
    file.coming.push(c);
    return c;
  }

  async load(file, c) {
    try {
      if (!c.part) {
        await this.fetchRange(file, c.from, c.to, c.stop.signal);
      } else { // if the store has lost it, bring() asks again
        const kept = await this.store.read(c.part);
        if (kept && !file.closed) file.add(c.from, kept, this.run);
      }
    } catch (e) {
      throw file.closed ? new RemoteError(500, "closed", "changed", file) : e;
    } finally {
      const i = file.coming.indexOf(c);
      if (i >= 0) file.coming.splice(i, 1);
    }
  }

  // Gets from..to of a file, or what there is of it. A server may send less at a time than it is asked for.
  async fetchRange(file, from, to, signal) {
    for (let n = 0, stops = 0; from < to && !(file.size && from >= file.size) && !(signal && signal.aborted); n++) {
      if (n === 100 || stops === REMOTE_TRIES.silent) throw new RemoteError(502, "the server sends only crumbs of what it is asked for", "", file);
      const { at, bytes, silent, broken, whole, all } = await this.again(() => this.fetchOnce(file, from, to, signal), signal);
      if (file.closed) return;
      if (!bytes) { // the server sends no parts, and another request has got all of the file, or will have it soon
        if (all) await all.come;
        await new Promise((go) => setTimeout(go)); // now it is among the file's parts
        if (file.lacking(from, Math.min(to, file.size || to)).length === 0) return;
        continue;
      }
      stops = silent ? stops + 1 : 0;
      if (whole) file.parts = []; // some of them may be from an earlier visit, and wrong
      file.add(at, bytes, this.run);
      this.store.put(file.tag, at, bytes);
      from = at + bytes.length;
      if (!file.size && !broken) return; // it seems that the file ends here
    }
  }

  // Does it, and again when that can help.
  async again(work, signal) {
    const left = { ...REMOTE_TRIES };
    for (let tries = 1; ; tries++) {
      try {
        return await work();
      } catch (e) {
        if (!(--left[e.kind] > 0) || tries === REMOTE_TRIES.again || (signal && signal.aborted)) throw e;
        await new Promise((ok) => setTimeout(ok, 150 * 3 ** (tries - 1) * (0.5 + Math.random())));
        if (signal && signal.aborted) throw e;
      }
    }
  }

  // One request: {at, bytes, whole, broken, silent}. That is more than was asked for if the server sends whole files only, and may be
  // less: when the connection broke, also because next to nothing more came (silent). {all}: another one has got the whole file, or
  // will when all.come resolves.
  async fetchOnce(file, from, to, signal) {
    const me = { host: file.host, batch: this.batch, heard: 0 };
    while (this.sent.size >= REMOTE_AT_ONCE) await new Promise((go) => this.turns.push(go));
    me.heard = performance.now();
    const stop = new AbortController(), end = () => stop.abort();
    let answered = false, silent = false, little = 0, through = null;
    // Nobody waits for the answer any more. But a whole file is of use for all that is asked next, and others may wait for it.
    const leave = () => { if (!through) end(); };
    this.requests++;
    const hear = (n) => {
      little += n;
      if (little < REMOTE_LITTLE) return;
      little = 0;
      // A browser opens only some connections to a host, and a server may send one answer after the other: so the requests that were
      // sent with this one, or later, may just wait for their turn. An older one doesn't.
      for (const r of this.sent) if (r.host === me.host && r.batch >= me.batch) r.heard = performance.now();
    };
    const watch = setInterval(() => {
      if (performance.now() - me.heard < REMOTE_SILENCE) return;
      silent = true;
      end();
    }, REMOTE_SILENCE / 20);
    if (signal) signal.addEventListener("abort", leave);
    if (signal && signal.aborted) end();
    this.sent.add(me);
    try {
      // The data's own server gets the page's cookies, so a map can lie behind a login. Others get none. For the cache see RemoteStore.
      const r = await this.fetcher(file.url, { cache: "no-store", credentials: "same-origin", headers: { Range: `bytes=${from}-${to - 1}` }, signal: stop.signal });
      answered = true;
      hear(REMOTE_LITTLE);
      if (r.status === 200) {
        if (file.all || (file.whole && file.lacking(from, Math.min(to, file.size)).length === 0)) return { all: file.all };
        file.all = { come: new Promise((ok) => (through = ok)), stop: end };
      }
      return Object.assign(await this.read(file, from, to, r, hear), { silent });
    } catch (e) {
      if (e instanceof RemoteError) throw e;
      if (silent) throw new RemoteError(504, "the server doesn't answer", "silent", file);
      throw new RemoteError(503, answered ? "the connection broke" : "the server can't be reached, or doesn't let this page read the file (CORS)", "again", file);
    } finally {
      clearInterval(watch);
      if (through) {
        file.all = null;
        through();
      }
      this.sent.delete(me);
      if (this.turns.length > 0) this.turns.shift()();
      if (signal) signal.removeEventListener("abort", leave);
      end(); // what nobody has read of the answer needn't come
    }
  }

  async read(file, from, to, r, hear) {
    const no = (status, why, kind) => new RemoteError(status, why, kind, file);
    const other = () => { // than before. Which of the two is wrong?
      if (!file.sure) this.doubt(file);
      return no(500, "changed on the server", "changed");
    };
    if (r.status === 429 || r.status >= 500) throw no(503, `the server answered ${r.status}`, "again");
    if (r.status === 416 && from === 0) throw no(500, "there is nothing in it", "changed");
    if (r.status === 412 || r.status === 416) throw other();
    if (r.status !== 200 && r.status !== 206) throw no(502, `the server answered ${r.status}`, [403, 404, 410].includes(r.status) ? "none" : "");
    const whole = r.status === 200, noParts = "this web server can't send parts of a file (HTTP Range requests)";
    const others = () => file.dataset.reduce((n, f) => n + (f === file ? 0 : f.size), 0);
    if (whole && others() + Math.max(file.size, Number(r.headers.get("Content-Length") || 0)) > REMOTE_WHOLE) throw no(502, noParts, "unable");
    // Of another server a page doesn't always get to see this header, and it doesn't always say the file's size.
    const said = /^bytes (\d+)-\d+\/(\d+|\*)$/.exec(r.headers.get("Content-Range") || ""), size = said ? Number(said[2]) || 0 : 0;
    if (!whole && size && file.size && size !== file.size) throw other();
    if (!whole && said && Number(said[1]) !== from) throw no(502, "the server sent another part than it was asked for", "again");
    const { bytes, broken } = await upTo(whole ? REMOTE_WHOLE - others() : to - from, r.body, hear);
    if (broken && (whole || bytes.length === 0)) throw broken; // else what came is a beginning
    if (!bytes) throw whole ? no(502, noParts, "unable") : no(502, "the server sent more than it was asked for", "unable");
    if (whole && others() + bytes.length > REMOTE_WHOLE) throw no(502, noParts, "unable"); // another file came meanwhile
    this.bytes += bytes.length;
    this.onTraffic(this.bytes, this.requests);
    if (whole && file.size && bytes.length !== file.size) throw other();
    if (bytes.length === 0) throw no(503, "the server sent nothing", "again");
    file.whole = whole;
    if (whole) file.size = bytes.length;
    else this.partial.add(file.host);
    if (size) file.size = size;
    return { at: whole ? 0 : from, bytes, whole, broken: Boolean(broken) };
  }

  // How many bytes may come if these are asked for: with what lies between them, or whole files from a server that sends no parts.
  most(wants) {
    const whole = new Set();
    let pieces = 0, bytes = 0;
    for (const [file, from, to] of wants) {
      if (file.whole) whole.add(file);
      else pieces++, bytes += to - from;
    }
    return [...whole].reduce((n, f) => n + f.size, Math.max(REMOTE_WASTE * bytes, bytes + REMOTE_GAP * pieces));
  }

  // The bytes in memory, those on their way there, and those that will be asked for in a moment.
  held() {
    let n = this.most(this.queued.values());
    for (const file of this.files) {
      for (const p of [...file.parts, ...file.coming]) n += p.to - p.from;
      if (file.all) n += file.size;
    }
    return n;
  }

  // Forgets the pieces that weren't used for longest, but none that one of `questions` used in its last run or waits for.
  trim(questions) {
    let total = 0;
    for (const file of this.files) for (const p of file.parts) total += p.to - p.from;
    if (total <= REMOTE_KEEP) return;
    const needed = new Set();
    for (const { uses, wants } of questions) {
      for (const p of uses) needed.add(p);
      for (const [file, from, to] of wants) for (const p of file.within(from, to)) needed.add(p);
    }
    const old = [...this.files].flatMap((f) => f.parts).filter((p) => !needed.has(p)).sort((a, b) => a.used - b.used);
    for (const p of old) {
      if (total <= 0.75 * REMOTE_KEEP) break;
      total -= p.to - p.from;
      p.bytes = null;
    }
    for (const file of this.files) file.parts = file.parts.filter((p) => p.bytes);
  }
}

// What `work` resolves to, or null if it fails or takes longer than so many milliseconds.
function soon(ms, work) {
  return Promise.race([work.catch(() => null), new Promise((ok) => setTimeout(ok, ms, null))]);
}

// All that comes, as {bytes}: null if that is more than `most`, since a server doesn't have to say how much it sends. broken: the
// error that ended it. heard(n): n bytes came
async function upTo(most, body, heard) {
  const pieces = [], reader = body && body.getReader();
  let n = 0, broken = null;
  try {
    for (let next = reader ? await reader.read() : { done: true }; !next.done; next = await reader.read()) {
      heard(next.value.length);
      n += next.value.length;
      if (n > most) return { bytes: null };
      pieces.push(next.value);
    }
  } catch (e) {
    broken = e;
  }
  const bytes = pieces.length === 1 ? pieces[0] : new Uint8Array(n);
  n = 0;
  for (const p of pieces.length === 1 ? [] : pieces) {
    bytes.set(p, n);
    n += p.length;
  }
  return { bytes, broken };
}

// [from, to] pairs, sorted, with those joined that are no more than `gap` apart.
function merged(list, gap) {
  const out = [];
  for (const [from, to] of [...list].sort((a, b) => a[0] - b[0])) {
    const last = out[out.length - 1];
    if (last && from <= last[1] + gap) last[1] = Math.max(last[1], to);
    else out.push([from, to]);
  }
  return out;
}

// from..to without the pieces ({from, to}), as [from, to] pairs.
function without(pieces, from, to) {
  let out = from < to ? [[from, to]] : [];
  for (const c of pieces)
    out = out.flatMap(([a, b]) => (c.to <= a || c.from >= b ? [[a, b]] : [[a, c.from], [c.to, b]].filter(([x, y]) => x < y)));
  return out;
}

// unpack.js: a worker of the map page (www/app.js). It checks a tile's .counts file (docs/FORMAT.md §5), and that it is the one that was
// asked for, and turns it into one number for each of its 256 x 256 pixels, row by row, in the smallest type of array that they fit into.
"use strict";
const PIXELS = 65536;
const rowByRow = new Uint16Array(PIXELS); // the file's order (Morton) -> row by row
for (let i = 0; i < PIXELS; i++)
  for (let b = 0; b < 8; b++) rowByRow[i] |= (((i >> (2 * b)) & 1) << b) | (((i >> (2 * b + 1)) & 1) << (b + 8));
const step = Uint32Array.from({ length: 256 }, (_, n) => {
  for (let k = 0; k < 8; k++) n = n & 1 ? 0xedb88320 ^ (n >>> 1) : n >>> 1;
  return n;
});
function crc32(bytes) {
  let c = -1;
  for (let i = 0; i < bytes.length; i++) c = step[(c ^ bytes[i]) & 255] ^ (c >>> 8);
  return ~c >>> 0;
}

async function unpack(file, path) {
  const head = new DataView(file), u32 = (at) => head.getUint32(at, true), wide = (at) => head.getBigInt64(at, true);
  const mustBe = (right) => { if (!right) throw new Error("a damaged tile"); };
  mustBe(file.byteLength > 80 && u32(76) === crc32(new Uint8Array(file, 0, 76)));
  const z = head.getUint8(12), timed = head.getUint8(13), size = u32(56);
  const points = Number(head.getBigUint64(40, true)), max = Number(head.getBigUint64(48, true));
  mustBe(head.getBigInt64(0) === 0x475053434e543100n && u32(8) === (size > 64 ? 0x1010050 : 0x10050) && u32(12) === z + 256 * timed);
  const place = `/${z}/${u32(16)}/${u32(20)}.counts`, time = `?t0=${wide(24)}&t1=${wide(32)}&`;
  mustBe(!wide(68) && `${path}&`.includes(timed ? place + time : place) && timed == path.includes("t0=") && (timed || time === "?t0=0&t1=0&"));
  if (points > Number.MAX_SAFE_INTEGER) throw new Error("more points than a browser can count");
  let raw = new Uint8Array(file, 80);
  mustBe(raw.length === u32(64) && raw.length <= 2 ** 20 && size <= 655360);
  if (size > 64) {
    const unzipped = new Blob([raw]).stream().pipeThrough(new DecompressionStream("deflate")).getReader();
    raw = new Uint8Array(size);
    for (let at = 0, part; !(part = await unzipped.read()).done; at += part.value.length) {
      mustBe(at + part.value.length <= size);
      raw.set(part.value, at);
    }
  }
  mustBe(raw.length === size && crc32(raw) === u32(60));

  const counts = new (max < 256 ? Uint8Array : max < 65536 ? Uint16Array : max < 2 ** 32 ? Uint32Array : Float64Array)(PIXELS);
  let pixel = 0, sum = 0, most = 0, gap = false;
  for (let at = 0; at < size; ) {
    let byte = raw[at++], n = byte & 127; // seven bits in each byte, the lowest first; 128: more to come
    const empty = byte & 1; // read here, since a number beyond 2^53 loses its last bit
    for (let scale = 128; byte > 127; scale *= 128) {
      byte = raw[at++];
      n += (byte & 127) * scale;
    }
    mustBe(byte && n !== 1 && !(empty && gap)); // no 0, no zeros at a number's end, no empty gap, no two in a row
    gap = empty;
    if (gap) pixel += (n - 1) / 2; // that many pixels without points
    else {
      n /= 2;
      sum += counts[rowByRow[pixel++]] = n;
      if (n > most) most = n;
    }
  }
  mustBe(pixel === PIXELS && sum === points && most === max);
  return { counts, points, max };
}

onmessage = ({ data: { id, file, path } }) => unpack(file, path).then(
  (tile) => postMessage({ id, tile }, [tile.counts.buffer]),
  (e) => postMessage({ id, error: e.message }));

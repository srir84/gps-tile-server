// unpack.js: a worker of the map page (www/app.js). It checks a tile's .counts file (docs/FORMAT.md §5), and that it is the one that was
// asked for, and turns it into one number for each of its 256 x 256 pixels, row by row, in the smallest type of array that they fit into. If the
// address asks for a column's numbers (of=), a second array has what they add up to in each pixel, in units of the column's last decimal; and
// `weight` is what all these sums add up to without their signs: from 2^53 on some of them may be rounded.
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
  const timed = path.includes("t0="), summed = /[?&]of=/.test(path);
  const z = head.getUint8(12), decimals = head.getUint8(14), size = u32(56), base = wide(68), room = summed ? 2 : 1;
  const points = Number(head.getBigUint64(40, true)), max = Number(head.getBigUint64(48, true));
  mustBe(head.getBigInt64(0) === 0x475053434e543100n && u32(8) === (size > 64 ? 0x1010050 : 0x10050) && u32(12) === z + 256 * timed + 512 * summed + 65536 * decimals);
  mustBe(summed ? decimals < 10 && base <= 2n ** 62n && base >= -(2n ** 62n) : !decimals && !base);
  const place = `/${z}/${u32(16)}/${u32(20)}.counts`, time = `?t0=${wide(24)}&t1=${wide(32)}&`;
  mustBe(`${path}&`.includes(timed ? place + time : place) && (timed || time === "?t0=0&t1=0&"));
  if (!Number.isSafeInteger(points)) throw new Error("more points than a browser can count");
  let raw = new Uint8Array(file, 80);
  mustBe(raw.length === u32(64) && raw.length <= room * 2 ** 20 && size <= room * 655360);
  if (size > 64) {
    const unzipped = new Blob([raw]).stream().pipeThrough(new DecompressionStream("deflate")).getReader();
    let at = 0;
    raw = new Uint8Array(size);
    for (let part; !(part = await unzipped.read()).done; at += part.value.length) {
      mustBe(at + part.value.length <= size);
      raw.set(part.value, at);
    }
    mustBe(at === size);
  }
  mustBe(raw.length === size && crc32(raw) === u32(60));

  const counts = new (max < 256 ? Uint8Array : max < 65536 ? Uint16Array : max < 2 ** 32 ? Uint32Array : Float64Array)(PIXELS);
  let at = 0, pixel = 0, sum = 0, most = 0, gap = 0;
  while (pixel < PIXELS) {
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
  if (!summed) {
    mustBe(at === size);
    return { counts, points, max };
  }

  // Each of a pixel's points has a number from 0 to 4294967294 above the base. The file has what these add up to, for pixels with points.
  const start = Number(base);
  let sums = new Float64Array(PIXELS), small = true, weight = 0;
  for (let c = 0; c < PIXELS; c++) {
    const n = counts[rowByRow[c]], from = at;
    if (!n) continue;
    let byte = raw[at++], above = byte & 127;
    for (let scale = 128; byte > 127; scale *= 128) {
      byte = raw[at++];
      above += (byte & 127) * scale;
    }
    mustBe((byte || at === from + 1) && at - from <= 10 && (at - from < 10 || byte === 1)); // here 0 is a number, and 64 bits are the most
    let all = start * n + above;
    if (Math.abs(start) * n + above <= Number.MAX_SAFE_INTEGER) mustBe(above <= n * 4294967294);
    else { // on the way there a browser's usual numbers would lose the last digits
      let exact = 0n;
      for (let k = at; k-- > from; ) exact = exact * 128n + BigInt(raw[k] & 127);
      mustBe(exact <= BigInt(n) * 4294967294n);
      all = Number(BigInt(n) * base + exact);
    }
    sums[rowByRow[c]] = all;
    weight += Math.abs(all);
    small = small && all === (all | 0);
  }
  mustBe(at === size);
  if (small) sums = new Int32Array(sums);
  return { counts, points, max, sums, weight, decimals };
}

onmessage = ({ data: { id, file, path } }) => unpack(file, path).then(
  (tile) => postMessage({ id, tile }, tile.sums ? [tile.counts.buffer, tile.sums.buffer] : [tile.counts.buffer]),
  (e) => postMessage({ id, error: e.message }));

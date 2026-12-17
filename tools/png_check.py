"""png_check.py: exits 0 only if the file is a complete 256 x 256 heat-map tile (8-bit indexed PLTE+tRNS
with transparent index 0, or 8-bit RGBA): valid PNG signature, every chunk's CRC, exactly one IHDR first,
consecutive IDATs, IEND last, no unknown critical chunks, valid PLTE/tRNS ordering and bounds for indexed
tiles, and image data inflating to 256 filtered rows. Used by deploy and release smoke tests.
Usage: python3 -I png_check.py FILE"""
import struct
import sys
import zlib

KNOWN_CRITICAL = {b"IHDR", b"PLTE", b"IDAT", b"IEND"}

data = open(sys.argv[1], "rb").read()
assert data[:8] == b"\x89PNG\r\n\x1a\n"
i, chunks, idat = 8, [], b""
while i < len(data):
    assert i + 12 <= len(data)
    n, kind = struct.unpack(">I4s", data[i:i + 8])
    assert i + 12 + n <= len(data)
    body = data[i + 8:i + 8 + n]
    assert struct.unpack(">I", data[i + 8 + n:i + 12 + n])[0] == zlib.crc32(kind + body)
    if kind[0] < 96:  # critical chunk (uppercase first byte)
        assert kind in KNOWN_CRITICAL, f"unknown critical chunk {kind!r}"
    chunks.append((kind, body))
    if kind == b"IDAT":
        idat += body
    i += 12 + n
assert chunks and chunks[0][0] == b"IHDR" and chunks[-1][0] == b"IEND"
assert sum(1 for k, _ in chunks if k == b"IHDR") == 1
assert sum(1 for k, _ in chunks if k == b"IEND") == 1
idat_pos = [idx for idx, (k, _) in enumerate(chunks) if k == b"IDAT"]
assert idat_pos and idat_pos == list(range(idat_pos[0], idat_pos[-1] + 1)), "IDAT chunks must be consecutive"
w, h, depth, ctype, comp, filt, interlace = struct.unpack(">IIBBBBB", chunks[0][1])
assert (w, h, depth, comp, filt, interlace) == (256, 256, 8, 0, 0, 0)
raw = zlib.decompress(idat)
plte = [idx for idx, (k, _) in enumerate(chunks) if k == b"PLTE"]
trns = [idx for idx, (k, _) in enumerate(chunks) if k == b"tRNS"]
if ctype == 6:
    assert not trns, "RGBA tile must not contain tRNS"
    if plte:
        assert len(plte) == 1 and plte[0] < idat_pos[0], "RGBA suggested PLTE must appear once before IDAT"
        plte_body = chunks[plte[0]][1]
        assert 3 <= len(plte_body) <= 768 and len(plte_body) % 3 == 0, "invalid RGBA suggested PLTE length"
    assert len(raw) == 256 * 1025
    for r in range(256):
        assert raw[r * 1025] <= 4, f"invalid RGBA row filter {raw[r * 1025]} at row {r}"
elif ctype == 3:
    assert len(plte) == 1 and plte[0] < idat_pos[0]
    plte_body = chunks[plte[0]][1]
    assert 3 <= len(plte_body) <= 768 and len(plte_body) % 3 == 0
    nentries = len(plte_body) // 3
    # Heat-map tiles reserve index 0 as transparent via an exact 1-byte tRNS=[0] chunk.
    assert len(trns) == 1 and plte[0] < trns[0] < idat_pos[0]
    trns_body = chunks[trns[0]][1]
    assert trns_body == b"\x00", f"indexed heat tile requires exact 1-byte tRNS=[0], got {trns_body!r}"
    assert len(raw) == 256 * 257
    for r in range(256):
        row = raw[r * 257:(r + 1) * 257]
        assert row[0] == 0 and max(row[1:]) < nentries
else:
    raise AssertionError(f"unsupported PNG color type {ctype}")

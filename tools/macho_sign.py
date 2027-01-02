"""macho_sign.py PROGRAM: signs a macOS program for arm64 anew (ad hoc, as the linker does), with a checksum for each 16 KiB instead of 4 KiB.
These processors load so much at a time, so that is enough, as in Apple's own programs, and 3 KB smaller (tools/release.sh).
`codesign --pagesize 16384` does the same, but that of macOS 15 leaves 18,000 bytes empty for a certificate's signature."""
import hashlib
import os
import struct
import sys

PAGE_BITS = 14
PAGE = 1 << PAGE_BITS


def signed(program, name):
    """The program's bytes with another signature in place of its own."""
    kind, processor, _, _, commands = struct.unpack_from("<5I", program)
    if (kind, processor) != (0xFEEDFACF, 0x0100000C):
        raise ValueError("not a macOS program for arm64")
    at, segment, where = 32, {}, None
    for _ in range(commands):
        command, size = struct.unpack_from("<2I", program, at)
        if command == 0x19:
            segment[program[at + 8:at + 24].rstrip(b"\0")] = at
        elif command == 0x1D:
            where = at
        at += size
    if where is None or b"__TEXT" not in segment or b"__LINKEDIT" not in segment:
        raise ValueError("it has no signature")
    begin, size = struct.unpack_from("<2I", program, where + 8)
    if begin + size != len(program):
        raise ValueError("its signature isn't its last part")
    text, last = (struct.unpack_from("<4Q", program, segment[s] + 24) for s in (b"__TEXT", b"__LINKEDIT"))  # address, room, offset, size

    # Everything in a signature stands with its highest byte first: a frame around one part, and this is the part.
    pages, name = (begin + PAGE - 1) // PAGE, name.encode() + b"\0"
    sums = 88 + len(name)
    about = struct.pack(">9I4B4I4Q", 0xFADE0C02, sums + 32 * pages, 0x20400, 0x20002,  # ad hoc, and made by a linker
                        sums, 88, 0, pages, begin, 32, 2, 0, PAGE_BITS, 0, 0, 0, 0, 0,  # SHA-256
                        text[2], text[3], 1) + name  # a program's own code
    frame = struct.pack(">5I", 0xFADE0CC0, 20 + sums + 32 * pages, 1, 0, 20)
    room = (20 + sums + 32 * pages + 15) // 16 * 16

    program = bytearray(program[:begin])  # its first page is part of what the checksums are about
    struct.pack_into("<I", program, where + 12, room)
    size = begin + room - last[2]
    struct.pack_into("<4Q", program, segment[b"__LINKEDIT"] + 24, last[0], (size + PAGE - 1) // PAGE * PAGE, last[2], size)
    checksums = b"".join(hashlib.sha256(program[a:a + PAGE]).digest() for a in range(0, begin, PAGE))
    return bytes(program) + (frame + about + checksums).ljust(room, b"\0")


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: macho_sign.py PROGRAM")
    try:
        with open(sys.argv[1], "r+b") as f:
            new = signed(f.read(), os.path.basename(sys.argv[1]))
            f.seek(0)
            f.write(new)
            f.truncate()
    except (OSError, ValueError, struct.error) as e:
        sys.exit(f"macho_sign.py: {sys.argv[1]}: {e}")


if __name__ == "__main__":
    main()

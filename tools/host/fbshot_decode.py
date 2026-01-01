#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Decode a debug-core fbshot picture (fmt=rgb565-rle, openboot/src/dbg/dbg_fbshot.h) into a PNG.

usage: fbshot_decode.py <file.rle> <w> <h> <crc32> <out.png>

The crc32 is the one the monitor's reply carries (zlib.crc32 of the file). A file that does not match it,
or that does not hold exactly w*h pixels, is refused and no PNG is written. Standard library only.
"""
import struct
import sys
import zlib


def unrle(data):
    """The RGB565 pixels of the stream: control byte < 0x80 is c+1 literals, >= 0x80 a run of c-0x80+2."""
    px, i = [], 0
    while i < len(data):
        c = data[i]
        i += 1
        if c < 0x80:
            n = c + 1
            if i + 2 * n > len(data):
                raise ValueError("a literal record runs past the end of the file")
            px.extend(struct.unpack_from("<%dH" % n, data, i))
            i += 2 * n
        else:
            if i + 2 > len(data):
                raise ValueError("a run record runs past the end of the file")
            px.extend([struct.unpack_from("<H", data, i)[0]] * (c - 0x80 + 2))
            i += 2
    return px


def rgb888(v):
    r, g, b = v >> 11, v >> 5 & 0x3F, v & 0x1F
    return bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))


def png(w, h, px):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    table = {v: rgb888(v) for v in set(px)}
    raw = b"".join(b"\0" + b"".join(table[v] for v in px[y * w:(y + 1) * w]) for y in range(h))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main(argv):
    if len(argv) != 6:
        print(__doc__, file=sys.stderr)
        return 2
    src, w, h, want, dst = argv[1], int(argv[2]), int(argv[3]), int(argv[4], 0), argv[5]
    data = open(src, "rb").read()
    got = zlib.crc32(data)
    if got != want:
        print("fbshot_decode: crc32 0x%08x of %d bytes does not match the reply's 0x%08x" % (got, len(data), want),
              file=sys.stderr)
        return 2
    try:
        px = unrle(data)
    except ValueError as e:
        print("fbshot_decode: %s" % e, file=sys.stderr)
        return 2
    if len(px) != w * h:
        print("fbshot_decode: the file holds %d pixels, %dx%d is %d" % (len(px), w, h, w * h), file=sys.stderr)
        return 2
    open(dst, "wb").write(png(w, h, px))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

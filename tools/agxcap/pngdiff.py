#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""pngdiff.py: region diff of two PNGs (pure Python, no numpy / PIL), for deskshot.sh.

usage:
  pngdiff.py A.png B.png [--grid CxR] [--thresh N] [--scale] [--heat OUT.png] [--min-pct P]
  pngdiff.py --info A.png
  pngdiff.py --crop A.png X Y W H OUT.png

Both pictures are compared on the common size (B is nearest-neighbour scaled to A when --scale and the sizes differ; else the sizes must match).
A pixel differs when any channel differs by more than --thresh (default 24). The picture is cut into a CxR grid (default 8x6); one line per cell with
the share of differing pixels and the mean colour of each side; cells above --min-pct (default 5) are listed as "DIFF". --heat writes the diff mask as a PNG.
Exit 0 always when it ran (a diff is a finding, not an error); 1 usage / bad file.
"""
import struct, sys, zlib


def read_png(path):
    d = open(path, 'rb').read()
    if d[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('%s: not a PNG' % path)
    p = 8; idat = []; ihdr = None
    while p < len(d):
        n, t = struct.unpack('>I4s', d[p:p + 8])
        c = d[p + 8:p + 8 + n]; p += 12 + n
        if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', c)
        elif t == b'IDAT': idat.append(c)
    w, h, bd, ct, _, _, il = ihdr
    if bd != 8 or ct not in (2, 6) or il:
        raise ValueError('%s: only 8-bit RGB/RGBA non-interlaced PNGs (got depth %d type %d interlace %d)' % (path, bd, ct, il))
    ch = 3 if ct == 2 else 4
    raw = zlib.decompress(b''.join(idat)); st = w * ch
    out = bytearray(w * h * 4); prev = bytearray(st); q = 0
    for y in range(h):
        f = raw[q]; row = bytearray(raw[q + 1:q + 1 + st]); q += 1 + st
        if f == 1:
            for i in range(ch, st): row[i] = (row[i] + row[i - ch]) & 255
        elif f == 2:
            for i in range(st): row[i] = (row[i] + prev[i]) & 255
        elif f == 3:
            for i in range(st): row[i] = (row[i] + (((row[i - ch] if i >= ch else 0) + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(st):
                a = row[i - ch] if i >= ch else 0; b = prev[i]; c = prev[i - ch] if i >= ch else 0
                pa = abs(b - c); pb = abs(a - c); pc = abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 255
        elif f != 0:
            raise ValueError('bad filter %d' % f)
        if ch == 4: out[y * w * 4:(y + 1) * w * 4] = row
        else:
            o = out[y * w * 4:(y + 1) * w * 4]
            o[0::4] = row[0::3]; o[1::4] = row[1::3]; o[2::4] = row[2::3]; o[3::4] = b'\xff' * w
            out[y * w * 4:(y + 1) * w * 4] = o
        prev = row
    return bytes(out), w, h


def write_png(path, rgba, w, h):
    raw = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    def chunk(t, x): return struct.pack('>I', len(x)) + t + x + struct.pack('>I', zlib.crc32(t + x) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def scale_to(img, w, h, W, H):
    out = bytearray(W * H * 4)
    for y in range(H):
        sy = y * h // H
        for x in range(W):
            sx = x * w // W
            out[(y * W + x) * 4:(y * W + x) * 4 + 4] = img[(sy * w + sx) * 4:(sy * w + sx) * 4 + 4]
    return bytes(out)


def diff(a, b, w, h, grid, thresh, minpct, heat):
    gc, gr = grid
    cells = [[0, 0, [0, 0, 0], [0, 0, 0]] for _ in range(gc * gr)]  # diffcount, n, sumA, sumB
    mask = bytearray(w * h * 4) if heat else None
    for y in range(h):
        cy = y * gr // h; ra = a[y * w * 4:(y + 1) * w * 4]; rb = b[y * w * 4:(y + 1) * w * 4]
        if ra == rb:
            for cx in range(gc):
                x0 = cx * w // gc; x1 = (cx + 1) * w // gc; c = cells[cy * gc + cx]
                c[1] += x1 - x0
                for k in range(3):
                    s = sum(ra[x0 * 4 + k:x1 * 4:4])
                    c[2][k] += s; c[3][k] += s
            if mask:
                for x in range(w): mask[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes((ra[x * 4] >> 2, ra[x * 4 + 1] >> 2, ra[x * 4 + 2] >> 2, 255))
            continue
        for x in range(w):
            i = x * 4; c = cells[cy * gc + x * gc // w]; c[1] += 1
            d = 0
            for k in range(3):
                c[2][k] += ra[i + k]; c[3][k] += rb[i + k]
                v = ra[i + k] - rb[i + k]
                if v < 0: v = -v
                if v > d: d = v
            if d > thresh:
                c[0] += 1
                if mask: mask[(y * w + x) * 4:(y * w + x) * 4 + 4] = b'\xff\x00\x00\xff'
            elif mask: mask[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes((ra[i] >> 2, ra[i + 1] >> 2, ra[i + 2] >> 2, 255))
    return cells, mask


def main(argv):
    if len(argv) >= 2 and argv[0] == '--info':
        img, w, h = read_png(argv[1]); print('%s: %dx%d' % (argv[1], w, h)); return 0
    if len(argv) == 7 and argv[0] == '--crop':
        img, w, h = read_png(argv[1]); x, y, cw, ch = map(int, argv[2:6]); out = bytearray()
        for r in range(y, min(h, y + ch)): out += img[(r * w + x) * 4:(r * w + min(w, x + cw)) * 4]
        write_png(argv[6], bytes(out), min(cw, w - x), min(ch, h - y)); return 0
    args = []; grid = (8, 6); thresh = 24; scale = False; heat = None; minpct = 5.0; i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--grid': c, r = argv[i + 1].lower().split('x'); grid = (int(c), int(r)); i += 2
        elif a == '--thresh': thresh = int(argv[i + 1]); i += 2
        elif a == '--heat': heat = argv[i + 1]; i += 2
        elif a == '--min-pct': minpct = float(argv[i + 1]); i += 2
        elif a == '--scale': scale = True; i += 1
        else: args.append(a); i += 1
    if len(args) != 2:
        print(__doc__.strip(), file=sys.stderr); return 1
    try:
        a, wa, ha = read_png(args[0]); b, wb, hb = read_png(args[1])
    except (ValueError, OSError) as e:
        print('pngdiff: %s' % e, file=sys.stderr); return 1
    if (wa, ha) != (wb, hb):
        if not scale:
            print('pngdiff: sizes differ (%dx%d vs %dx%d); use --scale' % (wa, ha, wb, hb), file=sys.stderr); return 1
        b = scale_to(b, wb, hb, wa, ha)
    cells, mask = diff(a, b, wa, ha, grid, thresh, minpct, heat)
    tot = sum(c[0] for c in cells); n = sum(c[1] for c in cells)
    print('pngdiff: %s vs %s, %dx%d, thresh %d, %.2f%% of pixels differ' % (args[0], args[1], wa, ha, thresh, 100.0 * tot / n))
    gc, gr = grid
    for cy in range(gr):
        for cx in range(gc):
            c = cells[cy * gc + cx]; pct = 100.0 * c[0] / c[1] if c[1] else 0
            ma = [v // max(1, c[1]) for v in c[2]]; mb = [v // max(1, c[1]) for v in c[3]]
            x0 = cx * wa // gc; y0 = cy * ha // gr; x1 = (cx + 1) * wa // gc; y1 = (cy + 1) * ha // gr
            print('cell %d,%d  x %d-%d y %d-%d  diff %5.1f%%  meanA %3d,%3d,%3d  meanB %3d,%3d,%3d%s' % (cx, cy, x0, x1, y0, y1, pct, *ma, *mb, '  DIFF' if pct > minpct else ''))
    if heat: write_png(heat, bytes(mask), wa, ha); print('heat map: %s' % heat)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

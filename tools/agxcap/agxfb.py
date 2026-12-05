#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxfb.py: host decoder / encoder for the lossless compressed texture and render-target storage of the Apple M5 Pro GPU (AGX G17X).

Turns a compressed texture (data plane + tag plane, as macOS writes it) into a plain linear image and back. Format notes:
(the project tree). Summary of what the code assumes:

  geometry   16x16-pixel tiles of 8 subtiles, 8x4 pixels each; subtile k = Morton pixels 32k..32k+31 of the tile.
             Data plane = Mesa's GPU-tiled layout: 64x64-pixel tiles for 4 B/px (128x128 1 B, 128x64 2 B, 64x32 8 B, 32x32 16 B),
             row-major, Morton (x in the even bits) inside; smaller textures use the power-of-two Morton layout. A 16x16 tile is
             256*bpp contiguous bytes at the Morton offset of its top-left pixel. Textures under 16 px on a side are not compressed.
  tag plane  right after the data plane (rounded to 128; a mipmapped texture: after the full chain to 1x1). One tag byte per
             subtile, 8 per tile, tiles in Morton order over the power-of-two tile grid (Mesa index_metadata). 16 B/px: 16x8
             metadata tiles of 8 bytes, bytes 0..3 used. Record size: 4/8 B/px tag + 1; 16 B/px (tag + 1) * 2; 1 B/px (tag & 0x1f) + 1,
             2 B/px (tag & 0x3f) + 1 (the top 3 / 2 tag bits are the record's first header bits). size 0 (tag 0) = empty subtile,
             size == bpp = solid (one pixel), size == 32 * bpp = raw (Morton pixels), anything else = compressed (decode_rec()).
  records    packed back to back from the tile start in subtile order (16 B/px: subtiles 4..7 from the second 2 KiB half).
  plain      a texture whose allocation has in-word 11 bit 34 clear has no tag plane: every pixel at Layout.px_off.

usage:
  agxfb.py decode --storage FILE [--tags FILE] -W 64 -H 64 --format rgba8 [-o out.png|out.raw]
  agxfb.py encode --image FILE.raw -W 64 -H 64 --format rgba8 -o storage.bin     (solid where possible, raw otherwise)
  agxfb.py scene SCENEDIR [-o out.png] [--texture NAME]                           (decode a capture's post-pass target)
  agxfb.py verify SCENEDIR...                                                      (decode vs the CPU-read reference image)
  agxfb.py fromlog console.log -o out.png                                          (monitor dump -> PNG, see fromlog())
"""
import argparse, collections, glob, os, re, struct, sys, zlib

# ---------------------------------------------------------------- formats ----------------------------------------------------------------
# MTLPixelFormat code -> (name, bytes per pixel, codec layout or None). Codec layout = per channel (bits, mode-field bits, width-field bits,
# group-code bits), channels in memory order from bit 0. None = compressed records of this format are not decoded (rendered as MARK).
C8x4 = ((8, 5, 3, 2),) * 4
C16x4 = ((16, 5, 4, 2),) * 4
FORMATS = {
    10: ('r8', 1, ((8, 4, 3, 2),)), 23: ('r16u', 2, ((16, 4, 4, 2),)), 25: ('r16f', 2, ((16, 4, 4, 2),)),
    30: ('rg8', 2, ((8, 5, 3, 2),) * 2), 55: ('r32f', 4, ((32, 5, 5, 4),)), 65: ('rg16f', 4, ((16, 5, 4, 2),) * 2),
    70: ('rgba8', 4, C8x4), 71: ('srgba8', 4, C8x4), 80: ('bgra8', 4, C8x4),
    90: ('rgb10a2', 4, ((10, 5, 4, 2),) * 3 + ((2, 4, 1, 2),)), 92: ('rg11b10f', 4, None), 93: ('rgb9e5', 4, None),
    53: ('r32u', 4, ((32, 5, 5, 4),)), 54: ('r32s', 4, ((32, 5, 5, 4),)), 103: ('rg32u', 8, ((32, 5, 5, 4),) * 2), 104: ('rg32s', 8, ((32, 5, 5, 4),) * 2),
    123: ('rgba32u', 16, ((32, 5, 5, 4),) * 4), 124: ('rgba32s', 16, ((32, 5, 5, 4),) * 4),
    110: ('rgba16u', 8, C16x4), 115: ('rgba16f', 8, C16x4), 125: ('rgba32f', 16, ((32, 5, 5, 4),) * 4), 252: ('depth32f', 4, ((32, 5, 5, 4),)), 253: ('stencil8', 1, ((8, 4, 3, 2),)),
}
TAG_SPARE = {1: 3, 2: 2}                                     # 1 and 2 B/px: the first 3 / 2 header bits of a record live in the tag's top bits
BYNAME = {v[0]: (k,) + v for k, v in FORMATS.items()}
TILE = {1: (128, 128), 2: (128, 64), 4: (64, 64), 8: (64, 32), 16: (32, 32)}
SOLID = {1: 0x60, 2: 0x01, 4: 0x03, 8: 0x07, 16: 0x07}  # solid-colour tag per bpp
RAW = {1: 0x1f, 2: 0x3f, 4: 0x7f, 8: 0xff, 16: 0xff}    # raw (uncompressed) tag per bpp; also the driver's pre-fill
MARK = {1: b'\xff', 2: b'\x00\xf8', 4: b'\xff\x00\xff\xff', 8: b'\x00\x3c\x00\x00\x00\x3c\x00\x3c', 16: b'\x00\x00\x80\x3f' * 4}


def npot(v):
    p = 1
    while p < v: p *= 2
    return p


def interleave(x, y):
    r = 0
    for i in range(16): r |= ((x >> i) & 1) << (2 * i) | ((y >> i) & 1) << (2 * i + 1)
    return r


def deinterleave(i):
    x = y = 0
    for b in range(16):
        x |= ((i >> (2 * b)) & 1) << b
        y |= ((i >> (2 * b + 1)) & 1) << b
    return x, y


POS32 = [deinterleave(i) for i in range(32)]
POS256 = [deinterleave(i) for i in range(256)]               # subtile pixel index -> (x, y) inside the 8x4 subtile


class Layout:
    """storage geometry of one 2-D level-0 surface (Mesa ail rules; checked against the capture's allocation sizes)"""
    def __init__(s, w, h, bpp, samples=1, levels=1):
        s.w0, s.h0, s.bpp, s.samples = w, h, bpp, samples
        if samples == 4: w, h = w * 2, h * 2                # samples are stored as a stretched surface (2x2 per pixel)
        elif samples == 2: h = h * 2
        s.w, s.h = w, h
        tw, th = TILE[bpp]
        if w >= tw and h >= th:
            s.tw, s.th, s.awidth = tw, th, (w + tw - 1) // tw * tw
            s.data = s.awidth * ((h + th - 1) // th) * th * bpp
        else:
            pw, ph = npot(w), npot(h)
            s.tw = s.th = min(pw, ph)
            s.awidth, s.data = pw, pw * ph * bpp
        s.data = (s.data + 127) // 128 * 128
        if levels > 1:                                     # H (2 textures): a mipmapped texture allocates the full chain to 1x1 before the tag plane
            lw, lh = w, h
            while lw > 1 or lh > 1:
                lw, lh = max(1, lw // 2), max(1, lh // 2)
                s.data += Layout(lw, lh, bpp).data if (lw >= 16 or lh >= 16) else (npot(lw) * npot(lh) * bpp + 127) // 128 * 128
        s.tagb = 2 if bpp == 16 else 1                       # 16 B/px: 16 tag bytes per tile (two halves of 8, 4 used each)
        s.mw, s.mh = npot(max(w, 16)) // 16, npot(max(h, 16)) // 16
        if bpp == 16: s.mh *= 2                              # 16 B/px: metadata tiles are 16x8 (8 tag bytes, 4 used)
        s.meta = (s.mw * s.mh * 8 + 127) // 128 * 128
        s.ntx, s.nty = (w + 15) // 16, (h + 15) // 16

    def px_off(s, x, y):
        mx, my = s.tw - 1, s.th - 1
        return ((y & ~my) * s.awidth + (x & ~mx) * s.th + interleave(x & mx, y & my)) * s.bpp

    def meta_index(s, tx, ty):
        W, H = s.mw, s.mh
        major = tx if W > H else ty
        ib = (min(W, H) - 1).bit_length()
        m = (1 << ib) - 1
        return interleave(tx & m, ty & m) + ((major & ~m) << ib)

    def tags(s, tagplane, tx, ty):
        if s.bpp == 16:                                      # two 16x8 metadata tiles, 4 tag bytes each (bytes 4..7 unused)
            a, b = s.meta_index(tx, 2 * ty) * 8, s.meta_index(tx, 2 * ty + 1) * 8
            return list(tagplane[a:a + 4]) + list(tagplane[b:b + 4])
        o = s.meta_index(tx, ty) * 8
        return list(tagplane[o:o + 8])


def rec_size(bpp, tag):
    if tag == 0: return 0                    # empty subtile (wholly outside the image, never written): no record
    if bpp == 1: return (tag & 0x1f) + 1
    if bpp == 2: return (tag & 0x3f) + 1
    if bpp == 16: return (tag + 1) * 2                    # 16 B/px: tag counts 2-byte units (solid 0x07 = 16 B, raw 0xff = 512 B)
    return tag + 1


def is_solid(bpp, tag):
    return (bpp == 1 and tag == 0x60) or rec_size(bpp, tag) == bpp


# ---------------------------------------------------------------- codec (4 B/px, four 8-bit channels) ----------------------------------------------------------------
SLOT_DPCM = [7, 1, 2, 3, 4, 5, 6, 0] + list(range(8, 32))   # coded slot -> pixel: the anchor (3,1) is slot 0, pixel 0 takes slot 7


def _pred(i):
    """DPCM predictor of pixel i: its neighbour one step toward the anchor (3,1) along the dominant axis (diagonal when |dx| == |dy|)"""
    x, y = POS32[i]
    dx, dy = x - 3, y - 1
    sx = (dx > 0) - (dx < 0) if abs(dx) >= abs(dy) else 0
    sy = (dy > 0) - (dy < 0) if abs(dy) >= abs(dx) else 0
    return POS32.index((x - sx, y - sy))


PRED = [None if i == 7 else _pred(i) for i in range(32)]


class Bits:
    def __init__(s, b, pos=0): s.b, s.p = b, pos

    def get(s, n):
        v = 0
        for i in range(n):
            q = s.p + i
            if (q >> 3) < len(s.b): v |= ((s.b[q >> 3] >> (q & 7)) & 1) << i
        s.p += n
        return v


def _sx(v, n):
    return v - (1 << n) if n and v >> (n - 1) else v


def decode_rec(rec, tag, layout, bpp):
    """compressed 8x4 subtile record -> 32 pixels (bytes, subtile pixel order). Raises ValueError if the record runs past its end.
    Bit stream LSB first. For 1 and 2 B/px the first TAG_SPARE bits of the stream are the tag's top bits, the rest is the record.
    header: mode field m_c for every channel, then width field r_c for every channel (residual width w_c = r_c + 1)
      m bit0  DPCM: anchor = pixel 7 = (3,1); each pixel is predicted from its neighbour one step toward the anchor along the
              dominant axis (diagonal when |dx| == |dy|). bit0 clear: flat, anchor = pixel 0, every pixel predicted by the anchor
      m bit1  (with bit0) constant channel: every pixel = anchor, no residuals
      m bit2  group codes present: 4 codes per channel (pixel groups 8g..8g+7 of the coded order); group width = max(0, w - code)
      m bit3  bias present: signed w-bit value per channel, subtracted from the residuals of groups whose code is 0
      m bit4  (mode fields of 5 bits) the channel holds value - channel 1; channel 1 is added back (mod 2^bits) after decoding
    then the anchor pixel (every channel, its own bit count), the code fields (channel order), the biases (channel order), then the
    residuals of coded slots 1..31, channels interleaved per slot. DPCM order: slot 0 = pixel 7 (anchor), slots 1..6 = pixels 1..6,
    slot 7 = pixel 0, slots 8..31 = pixels 8..31; flat order: slot s = pixel s. Values wrap modulo 2^bits."""
    nch = len(layout)
    spare = TAG_SPARE.get(bpp, 0)
    pre = tag >> (8 - spare) if spare else 0
    br = Bits(rec, 0)
    q = [0]
    def get(n):
        v = 0
        for i in range(n):
            if q[0] < spare: v |= ((pre >> q[0]) & 1) << i; q[0] += 1
            else: v |= br.get(1) << i
        return v
    m = [get(l[1]) for l in layout]
    w = [get(l[2]) + 1 for l in layout]
    anchor = [get(l[0]) for l in layout]
    codes = [[0, 0, 0, 0] for _ in range(nch)]
    for c in range(nch):
        if m[c] & 4:
            cb = layout[c][3]
            v = get(4 * cb)
            codes[c] = [(v >> (cb * g)) & ((1 << cb) - 1) for g in range(4)]
    bias = [_sx(get(w[c]), w[c]) if m[c] & 8 else 0 for c in range(nch)]
    const = [(m[c] & 3) == 3 for c in range(nch)]
    res = [[0] * nch for _ in range(32)]
    for s in range(1, 32):
        g = s >> 3
        for c in range(nch):
            if const[c]: continue
            wg = max(0, w[c] - codes[c][g])
            v = _sx(get(wg), wg)
            if codes[c][g] == 0: v -= bias[c]
            res[SLOT_DPCM[s] if m[c] & 1 else s][c] = v
    if (br.p + 7) // 8 > len(rec): raise ValueError('record overrun')
    out = [[0] * nch for _ in range(32)]
    for c in range(nch):
        M = (1 << layout[c][0]) - 1
        val = [None] * 32
        val[7 if m[c] & 1 else 0] = anchor[c]
        def pv(i):
            if val[i] is None:
                if const[c]: val[i] = anchor[c]
                elif m[c] & 1: val[i] = (pv(PRED[i]) + res[i][c]) & M
                else: val[i] = (anchor[c] + res[i][c]) & M
            return val[i]
        for i in range(32): out[i][c] = pv(i)
    if nch > 1:
        for c in range(nch):
            if c != 1 and layout[c][1] > 4 and m[c] & 16:
                M = (1 << layout[c][0]) - 1
                for i in range(32): out[i][c] = (out[i][c] + out[i][1]) & M
    px = []
    for o in out:
        v, sh = 0, 0
        for c in range(nch): v |= o[c] << sh; sh += layout[c][0]
        px.append(v.to_bytes(bpp, 'little'))
    return px


# ---------------------------------------------------------------- surface decode / encode ----------------------------------------------------------------
def decode(storage, w, h, fmt, samples=1, tagplane=None, stats=None, levels=1, compressed=True):
    """storage (data plane, optionally followed by the tag plane) -> linear image bytes (rows of w*bpp), counts in stats.
    compressed=False: plain twiddled storage without a tag plane (every pixel at Layout.px_off)"""
    code, name, bpp, codec = BYNAME[fmt] if isinstance(fmt, str) else (fmt,) + FORMATS[fmt]
    L = Layout(w, h, bpp, samples, levels)
    if not compressed:
        img = bytearray(L.w * L.h * bpp)
        for y in range(L.h):
            for x in range(L.w):
                q, p = (y * L.w + x) * bpp, L.px_off(x, y)
                img[q:q + bpp] = storage[p:p + bpp]
        if stats is not None: stats['plain'] += 1
        return bytes(img), L
    if tagplane is None: tagplane = storage[L.data:L.data + L.meta]
    st = stats if stats is not None else collections.Counter()
    npx = 32 if bpp != 16 else 32
    img = bytearray(L.w * L.h * bpp)
    for ty in range(L.nty):
        for tx in range(L.ntx):
            tags = L.tags(tagplane, tx, ty)
            base = L.px_off(tx * 16, ty * 16)
            o = 0
            for k, tg in enumerate(tags):
                if bpp == 16 and k == 4: base, o = base + 2048, 0      # 16 B/px: subtiles 4..7 are packed from the second 2 KiB half
                size = rec_size(bpp, tg)
                rec = storage[base + o:base + o + size]
                o += size
                if size == 0: kind, px = 'empty', [bytes(bpp)] * npx
                elif size == npx * bpp: kind, px = 'raw', [rec[i * bpp:(i + 1) * bpp] for i in range(npx)]
                elif is_solid(bpp, tg): kind, px = 'solid', [rec[:bpp]] * npx
                elif codec:
                    try: kind, px = 'comp', decode_rec(rec, tg, codec, bpp)
                    except ValueError: kind, px = 'unknown', [MARK[bpp]] * npx
                else: kind, px = 'unknown', [MARK[bpp]] * npx
                st[kind] += 1
                st['tag %02x' % tg] += 1
                for i in range(npx):
                    sx, sy = POS256[k * npx + i]                  # pixel of the 16x16 tile (subtile k = Morton pixels 32k..32k+31)
                    X, Y = tx * 16 + sx, ty * 16 + sy
                    if X < L.w and Y < L.h:
                        q = (Y * L.w + X) * bpp
                        img[q:q + bpp] = px[i]
    return bytes(img), L


def encode(img, w, h, fmt, samples=1):
    """linear image -> storage (data plane + tag plane): solid subtiles where all 32 pixels are equal, raw otherwise"""
    code, name, bpp, codec = BYNAME[fmt] if isinstance(fmt, str) else (fmt,) + FORMATS[fmt]
    L = Layout(w, h, bpp, samples)
    data = bytearray(L.data)
    tags = bytearray([RAW[bpp]]) * L.meta                  # the driver's pre-fill: every tag 'raw'
    for ty in range(L.nty):
        for tx in range(L.ntx):
            base = L.px_off(tx * 16, ty * 16)
            o = 0
            mi = L.meta_index(tx, ty) * 8
            for k in range(8):
                if bpp == 16 and k == 4: base, o = base + 2048, 0
                px = []
                for i in range(32):
                    sx, sy = POS256[k * 32 + i]
                    X, Y = min(tx * 16 + sx, L.w - 1), min(ty * 16 + sy, L.h - 1)
                    px.append(img[(Y * L.w + X) * bpp:(Y * L.w + X + 1) * bpp])
                if len(set(px)) == 1:
                    tg, rec = SOLID[bpp], px[0]
                else:
                    tg, rec = RAW[bpp], b''.join(px)
                data[base + o:base + o + len(rec)] = rec
                o += len(rec)
                if bpp == 16: tags[L.meta_index(tx, 2 * ty + (k >> 2)) * 8 + (k & 3)] = tg
                else: tags[mi + k] = tg
    return bytes(data) + bytes(tags)


# ---------------------------------------------------------------- PNG ----------------------------------------------------------------
def to_rgba8(img, w, h, fmt):
    """linear image in its own format -> RGBA8 for viewing (floats clamped to 0..1, one-channel formats as grey)"""
    name = fmt if isinstance(fmt, str) else FORMATS[fmt][0]
    bpp = BYNAME[name][2]
    def f8(v): return max(0, min(255, int(round(v * 255)))) if v == v else 0
    out = bytearray(w * h * 4)
    for i in range(w * h):
        p = img[i * bpp:(i + 1) * bpp]
        if name in ('rgba8', 'srgba8'): q = p
        elif name == 'bgra8': q = bytes([p[2], p[1], p[0], p[3]])
        elif name in ('r32f', 'depth32f'): g = f8(struct.unpack('<f', p)[0]); q = bytes([g, g, g, 255])
        elif name == 'r16f': g = f8(struct.unpack('<e', p)[0]); q = bytes([g, g, g, 255])
        elif name == 'rg16f': q = bytes([f8(v) for v in struct.unpack('<2e', p)] + [0, 255])
        elif name == 'rgba16f': q = bytes([f8(v) for v in struct.unpack('<4e', p)])
        elif name == 'rgba32f': q = bytes([f8(v) for v in struct.unpack('<4f', p)])
        elif name == 'rgba16u': q = bytes([min(255, v) for v in struct.unpack('<4H', p)])
        elif bpp == 1: q = bytes([p[0], p[0], p[0], 255])
        else: q = bytes([p[0], p[1] if bpp > 1 else 0, p[2] if bpp > 2 else 0, 255])
        out[i * 4:i * 4 + 4] = q
    return bytes(out)


def write_png(path, rgba, w, h):
    raw = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


# ---------------------------------------------------------------- captures (obcap scene directories) ----------------------------------------------------------------
def _cap():
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from extract_render import Cap
    return Cap


def post_dump(d):
    lab = {}
    for l in open(os.path.join(d, 'calls.log')):
        m = re.match(r'DUMP (d\d+) (\S+)', l)
        if m: lab[m.group(1)] = m.group(2)
    for k in sorted(lab):
        if lab[k].startswith('after'): return k
    return None


def scene_textures(d):
    """(name, w, h, fmt, samples, gpu va, Cap) for the 2-D textures of a scene whose storage is in the post-pass dump. The texture
    allocation is the sel9 call with in-word 11 >> 12 in {0x600888, 0x602888}; w/h/depth in in-word 1, bytes per pixel in byte 3 of
    in-word 2, log2 samples in bits 44..47. Names come from the TEXTURE lines of stdout.txt, matched in creation order."""
    dd = post_dump(d)
    if not dd: return []
    c = _cap()(d, (dd,))
    lines = re.findall(r'TEXTURE (\S+) (\d+)x(\d+) fmt=(\d+) samples=(\d+)', open(os.path.join(d, 'stdout.txt')).read())
    allocs = sorted([a for a in c.allocs + c.subs if len(a[4]) > 12 and (a[4][11] >> 12) & ~0x402000 == 0x200888], key=lambda a: a[3])
    out, used = [], set()
    for a in allocs:
        iw = a[4]
        w, h, dep = iw[1] & 0xffff, (iw[1] >> 16) & 0xffff, iw[1] >> 32
        bpp, samples = (iw[2] >> 24) & 0xff, 1 << ((iw[2] >> 44) & 0xf)
        comp = bool((iw[11] >> 34) & 1)                       # in-word 11 bit 34: compressed (tag plane after the data)
        for j, (nm, lw, lh, lf, ls) in enumerate(lines):
            if j in used or int(lw) != w or int(lh) != h or int(ls) != samples: continue
            if int(lf) in FORMATS and FORMATS[int(lf)][1] == bpp and dep == 1:
                used.add(j)
                out.append((nm, w, h, int(lf), samples, a[0], c, max(1, (iw[2] >> 8) & 0xf), comp))
                break
    return out


def reference(d, name, fmt=None):
    if fmt == 253: name = 'stencil'                       # the stencil-only target is named 'depth' in the scenes
    for f in ('rt-%s.bin' % name, 'tx-%s.bin' % name, 'texture-%s-level0.bin' % name):
        p = os.path.join(d, f)
        if os.path.exists(p): return open(p, 'rb').read()
    if name == 'depth' and os.path.exists(os.path.join(d, 'rt-depth.bin')): return open(os.path.join(d, 'rt-depth.bin'), 'rb').read()
    return None


def decode_scene(d, name=None):
    res = []
    for nm, w, h, fmt, smp, gpu, c, lv, comp in scene_textures(d):
        if name and nm != name: continue
        L = Layout(w, h, FORMATS[fmt][1], smp, lv)
        need = L.data + (L.meta if comp else 0)
        st = c.gread(gpu, need)
        if st is None or len(st) < need: continue
        stats = collections.Counter()
        img, L = decode(st, w, h, fmt, smp, stats=stats, levels=lv, compressed=comp)
        res.append((nm, w, h, fmt, smp, img, L, stats))
    return res


def verify(dirs, out_dir=None):
    rows = []
    for d in dirs:
        sc = os.path.basename(d.rstrip('/'))
        try: decs = decode_scene(d)
        except Exception as e:
            rows.append((sc, '-', '-', '-', 'error %s' % e, '-', '-')); continue
        for nm, w, h, fmt, smp, img, L, st in decs:
            ref = reference(d, nm, fmt)
            fname, bpp = FORMATS[fmt][0], FORMATS[fmt][1]
            if smp != 1 or ref is None or len(ref) < w * h * bpp:
                continue
            bad = sum(1 for i in range(w * h) if img[i * bpp:(i + 1) * bpp] != ref[i * bpp:(i + 1) * bpp])
            rows.append((sc, nm, '%dx%d' % (w, h), fname, bad, st['unknown'], 'uncompressed' if st['plain'] else '%d/%d/%d' % (st['solid'], st['raw'], st['comp'])))
            if out_dir:
                write_png(os.path.join(out_dir, '%s-%s.png' % (sc, nm)), to_rgba8(img, w, h, fmt), w, h)
    return rows


# ---------------------------------------------------------------- monitor log -> PNG ----------------------------------------------------------------
def parse_log(text):
    """records of the EL2 monitor's `agxfw render 14` dumps (OpenBoot win/gpu/agxkmd/core/agx_fbc_view.h documents the lines; each is prefixed `agxfw fbc `):
      planes W H FMT COMPRESSED DATA_BYTES TAG_BYTES   starts a record (the decoded target: size, format name, 1 = compressed, plane sizes)
      legend C RRGGBBAA COUNT                          colour class of the ASCII dump ('#' = every colour beyond the table)
      window X0 Y0 W H                                 the ASCII window;   row Y CHARS = one row of it
      tags OFF HEX / data OFF HEX                      the raw planes, 32 bytes per line (offsets in hex)
    Several dumps in one log give several records."""
    recs, cur = [], None
    for line in text.splitlines():
        m = re.search(r'agxfw fbc (planes|legend|window|row|tags|data) ?(.*)', line)
        if not m: continue
        kind, rest = m.group(1), m.group(2).rstrip('\r\n')
        if kind == 'planes':
            f = rest.split()
            cur = dict(w=int(f[0]), h=int(f[1]), fmt=f[2], comp=int(f[3]), data_bytes=int(f[4]), tag_bytes=int(f[5]), legend={}, rows={}, window=None, tags={}, data={})
            recs.append(cur)
        elif cur is None: continue
        elif kind == 'legend':
            f = rest.split()
            if f[1] != 'other': cur['legend'][f[0]] = bytes.fromhex(f[1])
        elif kind == 'window': cur['window'] = tuple(int(v) for v in rest.split())
        elif kind == 'row':
            y, _, chars = rest.partition(' ')
            cur['rows'][int(y)] = chars
        else:
            off, _, hx = rest.partition(' ')
            cur[kind][int(off, 16)] = bytes.fromhex(hx.strip())
    return recs


def fromlog(path, out):
    """console.log -> PNG: every record is written as OUT (planes decoded with decode(), when the log carries the whole data plane and, for a compressed target, the tag
    plane) and OUT-ascii (the ASCII-art window painted with its legend). Further records get -2, -3, ... before the extension. Returns the list of files written."""
    recs = parse_log(open(path, errors='replace').read())
    base, ext = os.path.splitext(out)
    written = []
    for n, r in enumerate(recs, 1):
        tag = '' if n == 1 else '-%d' % n
        def plane(d, size):
            if not d: return None
            b = bytearray(size)
            got = 0
            for o, v in d.items():
                b[o:o + len(v)] = v[:max(0, size - o)]
                got += len(v)
            return bytes(b) if got >= size else None
        data = plane(r['data'], r['data_bytes'])
        tags = plane(r['tags'], r['tag_bytes']) if r['comp'] else b''
        if data is not None and tags is not None and r['fmt'] in BYNAME:
            img, L = decode(data + tags, r['w'], r['h'], r['fmt'], tagplane=tags or None, compressed=bool(r['comp']))
            p = base + tag + ext
            write_png(p, to_rgba8(img, r['w'], r['h'], r['fmt']), r['w'], r['h'])
            written.append(p)
        if r['rows'] and r['window']:
            x0, y0, cw, ch = r['window']
            rgba = bytearray(cw * ch * 4)
            for y in range(ch):
                row = r['rows'].get(y0 + y)
                for x in range(cw):
                    c = row[x] if row and x < len(row) else '#'
                    rgba[(y * cw + x) * 4:(y * cw + x) * 4 + 4] = r['legend'].get(c, b'\xff\x00\xff\xff')
            p = base + tag + '-ascii' + ext
            write_png(p, bytes(rgba), cw, ch)
            written.append(p)
    return written


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sp = ap.add_subparsers(dest='cmd', required=True)
    a = sp.add_parser('decode'); a.add_argument('--storage', required=True); a.add_argument('--tags'); a.add_argument('-W', type=int, required=True)
    a.add_argument('-H', type=int, required=True); a.add_argument('--format', default='rgba8'); a.add_argument('--samples', type=int, default=1); a.add_argument('-o')
    e = sp.add_parser('encode'); e.add_argument('--image', required=True); e.add_argument('-W', type=int, required=True); e.add_argument('-H', type=int, required=True)
    e.add_argument('--format', default='rgba8'); e.add_argument('-o', required=True)
    s = sp.add_parser('scene'); s.add_argument('dir'); s.add_argument('--texture'); s.add_argument('-o')
    v = sp.add_parser('verify'); v.add_argument('dirs', nargs='+'); v.add_argument('--png-dir')
    g = sp.add_parser('fromlog'); g.add_argument('log'); g.add_argument('-o', required=True)
    A = ap.parse_args()
    if A.cmd == 'decode':
        st = open(A.storage, 'rb').read()
        tp = open(A.tags, 'rb').read() if A.tags else None
        stats = collections.Counter()
        img, L = decode(st, A.W, A.H, A.format, A.samples, tp, stats)
        print('%dx%d %s: %d solid, %d raw, %d compressed, %d unknown subtiles' % (L.w, L.h, A.format, stats['solid'], stats['raw'], stats['comp'], stats['unknown']))
        if A.o: (write_png(A.o, to_rgba8(img, L.w, L.h, A.format), L.w, L.h) if A.o.endswith('.png') else open(A.o, 'wb').write(img))
    elif A.cmd == 'encode':
        open(A.o, 'wb').write(encode(open(A.image, 'rb').read(), A.W, A.H, A.format))
    elif A.cmd == 'fromlog':
        files = fromlog(A.log, A.o)
        print('%d image(s): %s' % (len(files), ' '.join(files)) if files else 'no `agxfw fbc` dump with planes and rows found in %s' % A.log)
        if not files: sys.exit(1)
    elif A.cmd == 'scene':
        for nm, w, h, fmt, smp, img, L, st in decode_scene(A.dir, A.texture):
            print('%s %dx%d %s samples %d: %s' % (nm, w, h, FORMATS[fmt][0], smp, ' '.join('%s %d' % kv for kv in sorted(st.items()) if not kv[0].startswith('tag'))))
            if A.o: write_png(A.o if A.texture else A.o.replace('.png', '-%s.png' % nm), to_rgba8(img, L.w, L.h, fmt), L.w, L.h)
    else:
        rows = verify(A.dirs, A.png_dir)
        print('%-30s %-8s %-10s %-8s %10s %8s  %s' % ('scene', 'texture', 'size', 'format', 'mismatch', 'unknown', 'solid/raw/comp'))
        for r in rows: print('%-30s %-8s %-10s %-8s %10s %8s  %s' % r)


if __name__ == '__main__':
    main()

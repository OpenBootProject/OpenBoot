# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Result images of the reference rasteriser.

Image  = pixels of one render target in the target's format (decoded values, `to_bytes()` = memory bytes of the format, row major, no padding: the layout of the capture program's
         CPU read-back files rt-color0.bin / rt-depth.bin / rt-stencil.bin) + a per-pixel confidence class + a per-pixel "undefined" flag.

Confidence classes (`conf`, one byte per pixel):
  EXACT  0   the value does not depend on the sub-pixel arithmetic of a rasteriser: background, pixels whose centre is more than one pixel away from every edge of every primitive that
             touches the neighbourhood, with all of their fragments' depth / stencil decisions clear-cut.  A hardware pixel of this class must match exactly (see REFRAST.md for the
             interpolation / filtering caveats below).
  EDGE   1   within one pixel of a primitive edge (covered or not), a line or point pixel, an MSAA pixel with partial coverage, an alpha-to-coverage pixel, a pixel whose depth test compared
             values closer than 1e-5 without being equal.
  APPROX 2   interior pixel whose value goes through arithmetic the public rules do not pin down bit for bit: filtered texture samples (weights, lod), derivatives.
`undef` = 1: the pixel's content is undefined by the description (DontCare load never overwritten, DontCare store): do not compare.
"""
import struct
import zlib

from . import pixfmt

EXACT, EDGE, APPROX = 0, 1, 2
CLASS_NAMES = {EXACT: 'exact', EDGE: 'edge', APPROX: 'approx'}


class Image:
    def __init__(self, name, kind, fmt, width, height, px, conf=None, undef=None, resolved=True, samples=1, info=''):
        self.name, self.kind, self.fmt, self.width, self.height = name, kind, fmt, width, height
        self.px = px
        n = width * height
        self.conf = conf if conf is not None else bytearray(n)
        self.undef = undef if undef is not None else bytearray(n)
        self.resolved = resolved       # False: a multisample surface stored without resolve (px = the box-filter resolve, for information only)
        self.samples = samples
        self.info = info

    def __repr__(self):
        return 'Image(%s %s %dx%d)' % (self.name, self.fmt, self.width, self.height)

    # ------------------------------------------------------------------ bytes
    def to_bytes(self):
        if self.kind == 'color':
            fm = pixfmt.FORMATS[self.fmt]
            enc = {p: fm.encode(p) for p in dict.fromkeys(self.px)}       # distinct values only (a cleared 8M pixel target has one)
            if len(enc) == 1:
                return next(iter(enc.values())) * len(self.px)
            return b''.join(map(enc.__getitem__, self.px))
        if self.kind == 'depth':
            return pixfmt.depth_bytes(self.fmt, self.px)
        return bytes(self.px)               # stencil8: 1 byte per pixel

    def bpp(self):
        if self.kind == 'color':
            return pixfmt.FORMATS[self.fmt].bpp
        if self.kind == 'depth':
            return 2 if self.fmt == 'depth16_unorm' else 4
        return 1

    def pixel_bytes(self, x, y):
        bpp = self.bpp()
        o = (y * self.width + x) * bpp
        return self.to_bytes()[o:o + bpp]

    def mask_bytes(self):
        """one byte per pixel: 0 exact, 1 edge, 2 approx, 3 undefined (do not compare)"""
        if not any(self.undef):
            return bytes(self.conf)
        return bytes(3 if u else c for c, u in zip(self.conf, self.undef))

    # ------------------------------------------------------------------ files
    def to_rgba8_file(self, path):
        """write the image as the monitor's pixel-verdict file (`agxfw render 17`): b'AGXRGB01' + <6I {1, w, h, 0, 0x20, crc32(pixels)} + the pixel bytes, 4 bytes per pixel, memory order
        of the target format (the same bytes `fbc.decode` returns for a 4-byte target and the same header `pack.py --exp-from-codec` writes; pack.py has this inline in main(), there is
        no function to import).  Only 4-byte colour formats; the confidence mask is written next to it as <path>.mask by `to_mask_file`."""
        if self.kind != 'color' or pixfmt.FORMATS[self.fmt].bpp != 4:
            raise ValueError('AGXRGB01 holds 4-byte pixels; %s is %s' % (self.name, self.fmt))
        img = self.to_bytes()
        with open(path, 'wb') as f:
            f.write(b'AGXRGB01' + struct.pack('<6I', 1, self.width, self.height, 0, 0x20, zlib.crc32(img) & 0xffffffff) + img)
        return path

    def to_mask_file(self, path):
        with open(path, 'wb') as f:
            f.write(b'AGXMSK01' + struct.pack('<3I', self.width, self.height, 0) + self.mask_bytes())
        return path

    def counts(self):
        """{'exact': n, 'edge': n, 'approx': n, 'undef': n}"""
        m = self.mask_bytes()
        return {'exact': m.count(0), 'edge': m.count(1), 'approx': m.count(2), 'undef': m.count(3)}


def compose(base, over, mask):
    """a new Image: pixels of `over` where mask (a function (x, y) -> bool or a set of (x, y)) is true, else those of `base`; confidence EDGE on the boundary of the region (helper for
    building expected images of scenes made from independently rendered regions, e.g. one image per scissor rectangle)"""
    if (base.width, base.height, base.fmt) != (over.width, over.height, over.fmt):
        raise ValueError('compose: images differ in size or format')
    inside = mask if callable(mask) else (lambda x, y, s=set(mask): (x, y) in s)
    w, h = base.width, base.height
    px, conf, undef = list(base.px), bytearray(base.conf), bytearray(base.undef)
    sel = bytearray(w * h)
    for y in range(h):
        for x in range(w):
            if inside(x, y):
                sel[y * w + x] = 1
    for y in range(h):
        for x in range(w):
            i = y * w + x
            if sel[i]:
                px[i], conf[i], undef[i] = over.px[i], over.conf[i], over.undef[i]
            edge = any(0 <= x + dx < w and 0 <= y + dy < h and sel[(y + dy) * w + x + dx] != sel[i] for dx in (-1, 0, 1) for dy in (-1, 0, 1))
            if edge:
                conf[i] = max(conf[i], EDGE)
    return Image(base.name, base.kind, base.fmt, w, h, px, conf, undef)

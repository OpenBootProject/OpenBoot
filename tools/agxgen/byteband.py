#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen: what the reference picture predicts for the monitor's byte counts of a set whose .exp is our codec's encoding (task m5c).

The monitor's line `data words N: E = expected, P still pre-pass, O other; tag bytes T: TE = expected, TP still pre-pass, TO other` compares the replayed target with the .exp.  The .exp of every
generated set is fbc.encode of the reference picture: a subtile (8 x 4 pixels, one tag byte) is `solid` (tag 03, one pixel) when its 32 pixels are equal and `raw` (tag 7f, 32 pixels) otherwise.
The GPU writes `solid` for a uniform subtile too, a COMPRESSED record (shorter, tag = size - 1; the 248x248 run: 121 compressed, 0 raw) for a non-uniform one, and tag 0 (empty, no record) for a
subtile wholly outside the image.  Records of a 16 x 16 tile are packed one after another, so from the first subtile whose record differs in size every later record of the tile moves: words differ
from there to the end of the tile's records, and the words the shorter records leave behind keep the pre-pass value (`still pre-pass`).  Words past the end of the .exp's records are `dead` (not
counted by the monitor).

Per target this module derives from the picture and its confidence mask:
  deviating subtiles  non-uniform in the picture, wholly outside the image (hardware: tag 0), or uniform but with a non-exact pixel (the hardware may find it non-uniform)
  tags_likely         non-uniform subtiles + outside subtiles  (every non-uniform subtile compressed, none written raw)
  tags_max            all deviating subtiles                    (a tag byte that can differ at all)
  words_max           per tile with a deviating subtile: the words from its first deviating subtile's record to the end of the tile's records in the .exp
A hardware count above tags_max or words_max contradicts the picture.
"""
import re

try:
    from . import fbc
except ImportError:
    import fbc

HW_RE = re.compile(r'^\+?agxfw render tri: (\w+) target (\d+) (\w+) (\d+)x(\d+) fmt (\d+): data words (\d+): (\d+) = expected, (\d+) still pre-pass, (\d+) other; '
                   r'tag bytes (\d+): (\d+) = expected, (\d+) still pre-pass, (\d+) other; (PASS|FAIL)')


BPP = {250: 2}           # MTLPixelFormat depth16Unorm: the 2-byte layout (fbc.FORMATS has it as r16un = 20)


def parse_hw(paths):
    """{(set, target index): dict(...)}; the last line of a (set, target) in the given logs wins"""
    out = {}
    for p in paths:
        with open(p, errors='replace') as f:
            for ln in f:
                m = HW_RE.match(ln)
                if m:
                    g = m.groups()
                    out[(g[0], int(g[1]))] = dict(name=g[2], w=int(g[3]), h=int(g[4]), fmt=int(g[5]), words=int(g[6]), eq=int(g[7]), pre=int(g[8]), other=int(g[9]), tags=int(g[10]),
                                                  teq=int(g[11]), tpre=int(g[12]), tother=int(g[13]), verdict=g[14])
    return out


def band(target, mask=None):
    """target = container.Target of the set's .exp, mask = per-pixel confidence of its image (None: every pixel exact).
    -> dict(subtiles, solid, nonuniform, outside, uncertain, tags_likely, tags_max, words_max, data_words, tag_bytes)"""
    bpp = BPP.get(target.fmt) or fbc.FORMATS[target.fmt][1]
    L = fbc.Layout(target.w, target.h, bpp, target.samples)
    tagplane = bytes(target.post[L.data:L.data + L.meta])
    solid = nonuni = outside = unc = 0
    words_max = 0
    for ty in range(L.nty):
        for tx in range(L.ntx):
            o, first = 0, None
            for k, t in enumerate(L.tags(tagplane, tx, ty)):
                size = fbc.rec_size(bpp, t)
                pix = [(tx * 16 + fbc.POS256[k * 32 + i][0], ty * 16 + fbc.POS256[k * 32 + i][1]) for i in range(32)]
                pix = [(x, y) for x, y in pix if x < L.w and y < L.h]
                dev = True
                if not pix:
                    outside += 1
                elif not fbc.is_solid(bpp, t) and size:
                    nonuni += 1
                elif fbc.is_solid(bpp, t):
                    solid += 1
                    dev = mask is not None and any(mask[y * L.w + x] != 0 for x, y in pix)
                    unc += dev
                else:
                    dev = False
                if dev and first is None:
                    first = o
                o += size
            if first is not None:
                words_max += (o - first + 3) // 4
    sub = L.ntx * L.nty * 8
    return dict(subtiles=sub, solid=solid, nonuniform=nonuni, outside=outside, uncertain=unc, tags_likely=nonuni + outside, tags_max=nonuni + outside + unc, words_max=words_max)

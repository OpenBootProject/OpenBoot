#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected-pixel files of ub_v2_0 at another render-target size (task agx-rtsize): .rgba (AGXRGB01), .mask (AGXMSK01) and, up to 512 per side, .exp (AGXEXP02, pixels flag).

    PYTHONDONTWRITEBYTECODE=1 python3 -B bridge_v2_size_exp.py OUTDIR NAME WIDTH HEIGHT [AGXGEN_REPO] [--check64 DIR_OF_ub_v2_0_FILES]

The container ub_v2_0 draws the m2 pair's triangle, clip space (-0.4,-0.4) (0.4,-0.4) (0,0.4), solid (255,128,0,255), clear (0,0,0,255), viewport = the whole target (the generator's
viewport rule: sx = w / 2, sy = -h / 2, tx = w / 2, ty = h / 2).  The coverage is COMPUTED here (the 64x64 files of ub_tri0 are a capture, there is none for other sizes):
  class 2 (approx, +-2 codes: 0.5 * 255 rounds either way)  pixel centre inside the triangle and further than EDGE_BAND pixels from every edge line
  class 0 (exact, clear)                                     pixel centre outside and further than EDGE_BAND from every edge line, or outside the triangle's bounding box + EDGE_BAND
  class 1 (edge, not required)                               within EDGE_BAND of an edge line (inside the bounding box + band)
EDGE_BAND = 1.0 pixel: the half diagonal of a pixel is 0.71, the captured band of ub_tri0 at 64x64 is +-0.9 (156 pixels).  --check64 compares the 64x64 result with the committed ub_v2_0 files
(every required pixel of mine must be required and equal there is NOT demanded: the hardware band may be narrower; what is demanded is that no pixel is class 0 / 2 here and the opposite colour
there).  Above 512 per side the monitor's pixel verdict refuses the target (picture decoder limit), so no .exp is written: the .rgba / .mask are for the host comparison of a dump."""
import os
import struct
import sys
import zlib

EDGE_BAND = 1.0
args = [a for a in sys.argv[1:] if not a.startswith('--')]
out, name, W, H = args[0], args[1], int(args[2]), int(args[3])
repo = args[4] if len(args) > 4 else '~/the generator tree'
check = sys.argv[sys.argv.index('--check64') + 1] if '--check64' in sys.argv else None
sys.path.insert(0, repo)
sys.dont_write_bytecode = True
from tools.agxgen import container as C, fbc   # noqa: E402

CLEAR = bytes([0, 0, 0, 255])
ORANGE = bytes([255, 128, 0, 255])
tri = [(-0.4, -0.4), (0.4, -0.4), (0.0, 0.4)]
pts = [((x + 1.0) * W / 2.0, (1.0 - y) * H / 2.0) for x, y in tri]     # screen space, y down


def edge_fn(a, b, p):
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


area = edge_fn(pts[0], pts[1], pts[2])
sign = 1.0 if area > 0 else -1.0
lens = [((pts[(i + 1) % 3][0] - pts[i][0]) ** 2 + (pts[(i + 1) % 3][1] - pts[i][1]) ** 2) ** 0.5 for i in range(3)]
x0, x1 = min(p[0] for p in pts) - EDGE_BAND, max(p[0] for p in pts) + EDGE_BAND
y0, y1 = min(p[1] for p in pts) - EDGE_BAND, max(p[1] for p in pts) + EDGE_BAND
px, mk = bytearray(), bytearray()
for y in range(H):
    for x in range(W):
        p = (x + 0.5, y + 0.5)
        if not (x0 <= p[0] <= x1 and y0 <= p[1] <= y1):
            px += CLEAR; mk.append(0); continue
        d = [sign * edge_fn(pts[i], pts[(i + 1) % 3], p) / lens[i] for i in range(3)]     # signed distance, > 0 inside
        if min(d) > EDGE_BAND:
            px += ORANGE; mk.append(2)
        elif min(d) < -EDGE_BAND:
            px += CLEAR; mk.append(0)
        else:
            px += CLEAR; mk.append(1)
ncol = mk.count(2)
print('%s %dx%d: interior (class 2) %d, edge band (class 1) %d, exact clear (class 0) %d' % (name, W, H, ncol, mk.count(1), mk.count(0)))
if check and W == 64 and H == 64:
    rgba = open(check + '/ub_v2_0.rgba', 'rb').read()[0x20:]
    m = open(check + '/ub_v2_0.mask', 'rb').read()[20:]
    bad = 0
    for i in range(W * H):
        if mk[i] == 1 or m[i] == 1:
            continue                                                       # not required on either side
        if px[4 * i:4 * i + 4] != rgba[4 * i:4 * i + 4]:
            bad += 1
    print('check64: required pixels of both masks that differ: %d (of %d)' % (bad, W * H))
    assert bad == 0
os.makedirs(out, exist_ok=True)
open('%s/%s.rgba' % (out, name), 'wb').write(b'AGXRGB01' + struct.pack('<6I', 1, W, H, 0, 0x20, zlib.crc32(bytes(px)) & 0xffffffff) + bytes(px))
open('%s/%s.mask' % (out, name), 'wb').write(b'AGXMSK01' + struct.pack('<3I', W, H, 0) + bytes(mk))
if W <= 512 and H <= 512:
    enc = fbc.encode(bytes(px), W, H, 70)
    d, t, a = (lambda L: (L[0], L[1], L[2]))(__import__('tools.agxgen.formats', fromlist=['x']).rt_layout('rgba8_unorm', W, H))
    assert len(enc) == d + t
    post = enc + bytes(a - len(enc))
    tg = C.Target(0x10000080000, post, W, H, 70, 1, [(d, t, 0x7f)], 0, 'color0')
    eb = bytearray(C.Expected([tg]).to_bytes())
    struct.pack_into('<I', eb, 0x18, 1)                    # AGX_EXP2_H_PIXELS: `render 12` decides by the pixel verdict
    open('%s/%s.exp' % (out, name), 'wb').write(bytes(eb))
    print('%s.exp written (post %d bytes, pre-pass run tag plane %d bytes at 0x%x)' % (name, a, t, d))
else:
    print('no .exp: above 512 per side the monitor refuses the pixel verdict and the byte verdict (AGXEXP03) needs exact edge bytes')

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected-pixel files of ub_v2_4 (task agx-depth): .rgba (AGXRGB01), .mask (AGXMSK01), .exp (AGXEXP02, pixels flag), 64x64.

    PYTHONDONTWRITEBYTECODE=1 python3 -B bridge_v2_depth_exp.py OUTDIR [NAME] [AGXGEN_REPO]

ub_v2_4 draws two solid triangles with a depth32_float target cleared to 1.0, DepthEnable, DepthFunc LESS, write on, ONE Draw(6): vertices 0..2 = the NEAR triangle (z 0.4, green), 3..5 = the FAR
triangle (z 0.8, red).  The far one is drawn second: without the depth test it would cover the near one in the overlap, with it the nearer triangle wins there.  The vertex shader (m2_tri_vs)
maps the buffer's (x / z, y / z, z, 1) to clip (x, y, z, 1): NDC xy as below, viewport = the whole target (sx = w / 2, sy = -h / 2, tx = w / 2, ty = h / 2), depth range 0..1.
The geometry is the same as tests/agxumd_host/test_bridge_v2.c depth_tris[] and d3d12tri.cpp --depth (keep the three equal).  Classes as bridge_v2_size_exp.py:
  class 2 (approx +-2)  pixel centre inside a triangle by more than EDGE_BAND pixels and not covered by a nearer triangle's band
  class 0 (exact)       outside both by more than EDGE_BAND (the clear colour)
  class 1 (edge)        within EDGE_BAND of an edge line that decides the pixel (not required)
Colour of a pixel: near triangle inside -> green (0,255,0,255); else far triangle inside -> red (255,0,0,255); else the clear (0,0,0,255)."""
import os
import struct
import sys
import zlib

EDGE_BAND = 1.0
args = [a for a in sys.argv[1:] if not a.startswith('--')]
out = args[0]
name = args[1] if len(args) > 1 else 'ub_v2_4'
repo = args[2] if len(args) > 2 else '~/the generator tree'
sys.path.insert(0, repo)
sys.dont_write_bytecode = True
from tools.agxgen import container as C, fbc   # noqa: E402
W = H = 64

CLEAR = bytes([0, 0, 0, 255])
NEAR = bytes([0, 255, 0, 255])
FAR = bytes([255, 0, 0, 255])
tris = {'near': [(-0.4, -0.5), (0.9, -0.5), (0.25, 0.6)], 'far': [(-0.8, -0.7), (0.8, -0.7), (0.0, 0.8)]}   # NDC


def screen(t):
    return [((x + 1.0) * W / 2.0, (1.0 - y) * H / 2.0) for x, y in t]


def edge_fn(a, b, p):
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


def dist(pts, p):
    """signed distance in pixels to the three edge lines, > 0 inside: the minimum"""
    area = edge_fn(pts[0], pts[1], pts[2])
    sign = 1.0 if area > 0 else -1.0
    best = 1e30
    for i in range(3):
        a, b = pts[i], pts[(i + 1) % 3]
        ln = ((b[0] - a[0]) ** 2 + (b[1] - a[1]) ** 2) ** 0.5
        best = min(best, sign * edge_fn(a, b, p) / ln)
    return best


P = {k: screen(v) for k, v in tris.items()}
px, mk = bytearray(), bytearray()
for y in range(H):
    for x in range(W):
        p = (x + 0.5, y + 0.5)
        dn, df = dist(P['near'], p), dist(P['far'], p)
        if dn > EDGE_BAND:
            px += NEAR; mk.append(2)                           # the near triangle covers the pixel whatever the far one does
        elif dn >= -EDGE_BAND:
            px += CLEAR; mk.append(1)                          # on the near triangle's edge
        elif df > EDGE_BAND:
            px += FAR; mk.append(2)
        elif df >= -EDGE_BAND:
            px += CLEAR; mk.append(1)
        else:
            px += CLEAR; mk.append(0)
# independent check: the same picture from a depth buffer (clear 1.0, LESS, write), the triangles drawn in the order of the vertex buffer (near first, far second), pixel centres
zb = [1.0] * (W * H)
ref = [CLEAR] * (W * H)
for key, z, col in (('near', 0.4, NEAR), ('far', 0.8, FAR)):
    for y in range(H):
        for x in range(W):
            if dist(P[key], (x + 0.5, y + 0.5)) > 0 and z < zb[y * W + x]:
                zb[y * W + x] = z
                ref[y * W + x] = col
bad = sum(1 for i in range(W * H) if mk[i] != 1 and ref[i] != px[4 * i:4 * i + 4])
assert bad == 0, 'the depth-buffer reference disagrees with the classes at %d required pixels' % bad
ov = sum(1 for y in range(H) for x in range(W) if dist(P['near'], (x + .5, y + .5)) > EDGE_BAND and dist(P['far'], (x + .5, y + .5)) > EDGE_BAND)
print('%s %dx%d: near interior %d (of which in the overlap with the far triangle: %d), far-only interior %d, edge band %d, exact clear %d' % (
    name, W, H, sum(1 for i in range(W * H) if px[4 * i:4 * i + 4] == NEAR and mk[i] == 2), ov,
    sum(1 for i in range(W * H) if px[4 * i:4 * i + 4] == FAR and mk[i] == 2), mk.count(1), mk.count(0)))
assert ov > 100                                                # the overlap is the point of the test
os.makedirs(out, exist_ok=True)
open('%s/%s.rgba' % (out, name), 'wb').write(b'AGXRGB01' + struct.pack('<6I', 1, W, H, 0, 0x20, zlib.crc32(bytes(px)) & 0xffffffff) + bytes(px))
open('%s/%s.mask' % (out, name), 'wb').write(b'AGXMSK01' + struct.pack('<3I', W, H, 0) + bytes(mk))
enc = fbc.encode(bytes(px), W, H, 70)
d, t, a = (lambda L: (L[0], L[1], L[2]))(__import__('tools.agxgen.formats', fromlist=['x']).rt_layout('rgba8_unorm', W, H))
assert len(enc) == d + t
post = enc + bytes(a - len(enc))
tg = C.Target(0x10000080000, post, W, H, 70, 1, [(d, t, 0x7f)], 0, 'color0')
eb = bytearray(C.Expected([tg]).to_bytes())
struct.pack_into('<I', eb, 0x18, 1)                           # AGX_EXP2_H_PIXELS: `render 12` decides by the pixel verdict
open('%s/%s.exp' % (out, name), 'wb').write(bytes(eb))
print('%s.exp written (post %d bytes, pre-pass run tag plane %d bytes at 0x%x)' % (name, a, t, d))

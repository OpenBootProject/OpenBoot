#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected-pixel files of ub_v2_5 (task agx-tex): .rgba (AGXRGB01), .mask (AGXMSK01), .exp (AGXEXP02, pixels flag), 64x64.

    PYTHONDONTWRITEBYTECODE=1 python3 -B bridge_v2_tex_exp.py OUTDIR [NAME] [AGXGEN_REPO]

ub_v2_5 draws the quad NDC x, y in [-0.75, 0.75] (two triangles, one Draw(6), z 0.5) with a 4x4 RGBA8 checkerboard texture (cell (x + y) even = white (255,255,255,255), odd = blue (0,0,255,255)),
POINT filter, CLAMP, tint (colour output of vs_cbuffer) white, identity mvp.  uv = ((x + 0.75) / 1.5, (0.75 - y) / 1.5): v = 0 at the TOP row of the picture (D3D12).  Viewport = the whole target.
Pixel (c, r) centre (c + 0.5, r + 0.5) inside the quad (8 <= c, r <= 55): texel = (floor((c + 0.5 - 8) / 12), floor((r + 0.5 - 8) / 12)).  The cell borders lie on pixel borders (never on a centre).
Geometry equals tests/agxumd_host/test_bridge_v2.c make_quad_vertices and d3d12tri.cpp --tex (keep the three equal).  Classes as bridge_v2_depth_exp.py:
  class 2 (approx +-2)  pixel centre inside the quad, not on the diagonal's pixels, not in the 1-pixel ring at the quad's border
  class 0 (exact)       the clear colour (0,0,0,255), more than 1 pixel outside the quad
  class 1 (edge)        the 1-pixel ring around the quad's border and the pixels the shared diagonal passes (not required)"""
import os
import struct
import sys
import zlib

EDGE_BAND = 1.0
args = [a for a in sys.argv[1:] if not a.startswith('--')]
out = args[0]
name = args[1] if len(args) > 1 else 'ub_v2_5'
repo = args[2] if len(args) > 2 else '~/the generator tree'
sys.path.insert(0, repo)
sys.dont_write_bytecode = True
from tools.agxgen import container as C, fbc   # noqa: E402
W = H = 64

CLEAR = bytes([0, 0, 0, 255])
NEAR = bytes([0, 255, 0, 255])
FAR = bytes([255, 0, 0, 255])
CLEAR = bytes([0, 0, 0, 255])
NEAR = bytes([0, 255, 0, 255])
FAR = bytes([255, 0, 0, 255])
CLEAR = bytes([0, 0, 0, 255])
WHITE = bytes([255, 255, 255, 255])
BLUE = bytes([0, 0, 255, 255])
LO, HI, CELL = 8, 56, 12                                       # the quad in pixels, one texel = 12 pixels
px, mk = bytearray(), bytearray()
for r in range(H):
    for c in range(W):
        inside = LO <= c < HI and LO <= r < HI
        ring = (LO - 1 <= c <= HI and LO - 1 <= r <= HI) and not (LO < c < HI - 1 and LO < r < HI - 1)
        diag = inside and abs((c - LO) - (HI - 1 - r)) <= 0     # the shared edge of the two triangles runs from (-0.75, -0.75) to (0.75, 0.75): bottom-left to top-right on screen
        if inside:
            tx, ty = int((c + 0.5 - LO) // CELL), int((r + 0.5 - LO) // CELL)
            px += BLUE if (tx + ty) & 1 else WHITE
            mk.append(1 if (ring or diag) else 2)
        else:
            px += CLEAR
            mk.append(1 if ring else 0)
print('%s %dx%d: required interior %d, edge band %d, exact clear %d' % (name, W, H, mk.count(2), mk.count(1), mk.count(0)))
assert mk.count(2) > 1500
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

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected-pixel files (.exp AGXEXP02, .rgba AGXRGB01, .mask AGXMSK01) of the bridge containers ub_v2_0 .. ub_v2_3 (generator v2 hardware list, M2-PREP "Generator v2" / "Integration").

    PYTHONDONTWRITEBYTECODE=1 python3 -B bridge_v2_exp.py OUTDIR [BASE_DIR] [AGXGEN_REPO]

BASE_DIR holds the files of ub_tri0 (default ./scratch/h-artifacts/render): its image has the geometry of the triangle (clip (-0.4,-0.4) (0.4,-0.4) (0,0.4), apex up, 64x64, clear 0 0 0 1) and its
mask has the rasteriser's edge pixels (class 1: not required).  Every ub_v2 container draws that triangle, so the coverage is taken from there; only the colours are computed here:
  ub_v2_0, ub_v2_1  solid (255, 128, 0, 255): the m2 pair (colour table B G R A = 0 0.5 1 1, the pixel shader swizzles .bgra)
  ub_v2_2           tint (1, 0.5, 0, 1) * white texel = (255, 128, 0, 255)
  ub_v2_3           texel * tint (1, 0.5, 0.5, 1); uv = ((x + 0.4) / 0.8, (0.4 - y) / 0.8) in clip space, the pixel centre decides the texel (nearest, 2x2):
                    top left red (255,0,0,255), top right green (0,128,0,255), bottom left blue (0,0,128,255), bottom right white (255,128,128,255)
Mask classes (agx_fbv_compare_mask): 0 exact, 1 edge (not required), 2 approx (within 2 codes, because 0.5 * 255 = 127.5 may round either way), 3 undefined.
The .exp is the one of ub_tri0 with colour target 0 replaced by the codec encoding (tools/agxgen fbc.encode) of the image: the same target descriptor (VA 0x10000080000, tag-plane run) and the pixels-only header flag.
The agxgen repository is only imported (container.py, fbc.py); nothing in it is modified."""
import os
import struct
import sys
import zlib

out = sys.argv[1]
base = sys.argv[2] if len(sys.argv) > 2 else './scratch/h-artifacts/render'
repo = sys.argv[3] if len(sys.argv) > 3 else '~/the generator tree'
sys.path.insert(0, repo)
sys.dont_write_bytecode = True
from tools.agxgen import container as C, fbc   # noqa: E402

W = H = 64
rgba = open(base + '/ub_tri0.rgba', 'rb').read()
assert rgba[:8] == b'AGXRGB01'
ref = rgba[0x20:0x20 + W * H * 4]
mask0 = open(base + '/ub_tri0.mask', 'rb').read()
assert mask0[:8] == b'AGXMSK01' and len(mask0) == 20 + W * H
edge = mask0[20:]
exp0 = C.Expected.read(base + '/ub_tri0.exp', strict=False)
t0 = exp0.targets[0]
assert (t0.w, t0.h, t0.fmt, t0.name) == (W, H, 70, 'color0')
CLEAR = bytes([0, 0, 0, 255])
covered = [ref[4 * i:4 * i + 4] != CLEAR and edge[i] == 0 for i in range(W * H)]


def tex_colour(x, y):
    xn = (x + 0.5) / 32.0 - 1.0
    yn = 1.0 - (y + 0.5) / 32.0
    u, v = (xn + 0.4) / 0.8, (0.4 - yn) / 0.8
    col, row = int(u >= 0.5), int(v >= 0.5)
    return [[(255, 0, 0), (0, 128, 0)], [(0, 0, 128), (255, 128, 128)]][row][col]


def make(kind):
    px, mk = bytearray(), bytearray()
    for i in range(W * H):
        x, y = i % W, i // W
        if edge[i]:
            px += ref[4 * i:4 * i + 4] if False else CLEAR
            mk.append(1)
        elif not covered[i]:
            px += CLEAR
            mk.append(0)
        elif kind == 3:
            r, g, b = tex_colour(x, y)
            px += bytes([r, g, b, 255])
            mk.append(2 if 128 in (r, g, b) else 0)
        else:
            px += bytes([255, 128, 0, 255])
            mk.append(2)
    return bytes(px), bytes(mk)


def write(name, px, mk):
    open('%s/%s.rgba' % (out, name), 'wb').write(b'AGXRGB01' + struct.pack('<6I', 1, W, H, 0, 0x20, zlib.crc32(px) & 0xffffffff) + px)
    open('%s/%s.mask' % (out, name), 'wb').write(b'AGXMSK01' + struct.pack('<3I', W, H, 0) + mk)
    enc = fbc.encode(px, W, H, 70)
    post = enc + bytes(len(t0.post) - len(enc))
    assert len(enc) <= len(t0.post)
    t = C.Target(t0.gpu, post, W, H, 70, 1, t0.runs, t0.flags, 'color0')
    eb = bytearray(C.Expected([t]).to_bytes())
    struct.pack_into('<I', eb, 0x18, 1)                   # header flag bit 0 = AGX_EXP2_H_PIXELS: `render 12` decides by the pixel verdict (as ub_tri0.exp; tools/agxtri/exp_flags.py --pixels)
    open('%s/%s.exp' % (out, name), 'wb').write(bytes(eb))
    npx = sum(1 for i in range(W * H) if mk[i] != 1 and px[4 * i:4 * i + 4] != CLEAR)
    print('%s: %d coloured pixels, mask classes %s' % (name, npx, {c: mk.count(c) for c in set(mk)}))


os.makedirs(out, exist_ok=True)
for n, kind in (('ub_v2_0', 0), ('ub_v2_1', 1), ('ub_v2_2', 2), ('ub_v2_3', 3)):
    write(n, *make(kind))

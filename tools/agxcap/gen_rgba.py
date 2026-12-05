#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected-image files (AGXRGB01) for `agxfw render 17` (openboot/src/agx_fbc_cmd.h), from the capture's CPU-read reference of the render target.

  gen_rgba.py --scene SCENEDIR --out FILE [--texture color0]      one file
  gen_rgba.py --sets SCENEROOT... --out-dir DIR                    the replay sets: r2_t0 -> tri_t0, r2_t_2tri -> tri_2tri, r2_t_2pso_fs -> tri_2pso, r2_clrsz_64x64, r_clear

The reference is the scene's rt-<texture>.bin (what the CPU read back after the pass: linear rows, RGBA8, the same data agxfb.py verify compares against). The file
layout is documented in win/gpu/agxkmd/core/agx_fbc_view.h: 0x20-byte header (magic, version 1, w, h, format 0 = RGBA8, data offset 0x20, zlib crc32 of the pixels) then w*h*4 bytes.
Only RGBA8 (fmt 70) targets are written. The files stay next to the captures (./scratch/...); agxreplay-stage.sh copies <name>.rgba beside the .rpl / .exp."""
import argparse, os, re, struct, sys, zlib

SETS = {'r2_t0': 'tri_t0', 'r2_t_2tri': 'tri_2tri', 'r2_t_2pso_fs': 'tri_2pso', 'r2_clrsz_64x64': 'r2_clrsz_64x64', 'r_clear': 'r_clear'}


def make(w, h, px):
    assert len(px) == w * h * 4
    return b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(px) & 0xffffffff) + px


def scene_image(d, tex='color0'):
    txt = open(os.path.join(d, 'stdout.txt')).read()
    m = re.search(r'TEXTURE %s (\d+)x(\d+) fmt=(\d+) samples=(\d+)' % re.escape(tex), txt)
    if not m: raise SystemExit('%s: no TEXTURE %s line in stdout.txt' % (d, tex))
    w, h, fmt, smp = map(int, m.groups())
    if fmt != 70 or smp != 1: raise SystemExit('%s: %s is format %d samples %d, only RGBA8 (70) single-sample is written' % (d, tex, fmt, smp))
    ref = open(os.path.join(d, 'rt-%s.bin' % tex), 'rb').read()
    if len(ref) < w * h * 4: raise SystemExit('%s: reference holds %d bytes, %dx%d RGBA8 needs %d' % (d, len(ref), w, h, w * h * 4))
    return w, h, ref[:w * h * 4]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--scene'); ap.add_argument('--out'); ap.add_argument('--texture', default='color0')
    ap.add_argument('--sets', nargs='+'); ap.add_argument('--out-dir')
    A = ap.parse_args()
    if A.scene:
        w, h, px = scene_image(A.scene, A.texture)
        open(A.out, 'wb').write(make(w, h, px))
        print('%s: %dx%d -> %s' % (A.scene, w, h, A.out))
    for root in A.sets or []:
        for sc, name in SETS.items():
            d = os.path.join(root, sc)
            if not os.path.isdir(d): continue
            w, h, px = scene_image(d)
            out = os.path.join(A.out_dir, name + '.rgba')
            open(out, 'wb').write(make(w, h, px))
            print('%s: %dx%d -> %s (%d bytes)' % (sc, w, h, out, 0x20 + len(px)))


if __name__ == '__main__':
    main()

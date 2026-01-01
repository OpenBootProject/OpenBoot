# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The six COMBINATION scenes (refrast/combos/*.json, no capture exists): every one is rendered by the rasteriser and checked against pixel values computed by hand
from the geometry (comments give the derivation)."""
import glob
import json
import os
import struct
import sys
import zlib

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import scenedesc                                       # noqa: E402
from tools.agxgen.refrast import render, EXACT, EDGE, APPROX             # noqa: E402
from tools.agxgen.refrast.combos import make_combos                      # noqa: E402

CDIR = os.path.dirname(os.path.abspath(make_combos.__file__))
NAMES = ['combo_depth_blend_2draw', 'combo_scissor_cull_viewport', 'combo_stencil_mask_then_draw', 'combo_msaa4_depth', 'combo_mrt_writemask', 'combo_bias_equal']


def run(name):
    return render(scenedesc.load(os.path.join(CDIR, name + '.json')))


def at(img, x, y):
    return tuple(img.pixel_bytes(x, y))


def cls(img, x, y):
    return img.conf[y * img.width + x]


def f32at(img, x, y):
    return struct.unpack('<f', img.pixel_bytes(x, y))[0]


def test_six_combos_exist_and_validate():
    assert sorted(os.path.basename(p)[:-5] for p in glob.glob(os.path.join(CDIR, 'combo_*.json'))) == sorted(NAMES)
    for n in NAMES:
        assert scenedesc.load(os.path.join(CDIR, n + '.json')).name == n


def test_generated_files_are_unchanged():
    for name, d in make_combos.combos().items():
        assert json.loads(open(os.path.join(CDIR, name + '.json')).read()) == json.loads(json.dumps(d)), name


def test_depth_test_plus_blend_two_draws():
    # A (z 0.3, green, a 0.5) first: corners (6.4,57.6) (44.8,57.6) (25.6,6.4); B (z 0.7, red, a 0.5) second: (19.2,51.2) (57.6,51.2) (38.4,6.4); depth less, write on.
    # src_alpha / one_minus_src_alpha: 0.5 * colour + 0.5 * clear (0,0,0,1) -> 127.5 -> 128; alpha factors one / zero -> 0.5 -> 128
    r = run('combo_depth_blend_2draw')
    c, d = r['color0'], r['depth']
    assert at(c, 12, 54) == (0, 128, 0, 128) and cls(c, 12, 54) == EXACT          # only A covers
    assert at(c, 30, 40) == (0, 128, 0, 128) and cls(c, 30, 40) == EXACT          # both cover, B (0.7) fails the depth test against A (0.3): A's blend stays
    assert at(c, 50, 45) == (128, 0, 0, 128) and cls(c, 50, 45) == EXACT          # only B covers: blended over the clear colour
    assert at(c, 2, 2) == (0, 0, 0, 255)
    assert abs(f32at(d, 30, 40) - 0.3) < 1e-7 and abs(f32at(d, 50, 45) - 0.7) < 1e-7 and f32at(d, 2, 2) == 1.0


def test_scissor_cull_viewport():
    # viewport (8,8,48,48) maps NDC (-0.9,-0.9) (0.9,-0.9) (0,0.9) to the red triangle (10.4,53.6) (53.6,53.6) (32,10.4): counter-clockwise on screen = front (front_face ccw) -> drawn;
    # the blue triangle (same corners, reverse order) is back-facing -> culled, otherwise (32,32) would be blue.  Scissor (16,16)-(48,48): outside it nothing is drawn.
    c = run('combo_scissor_cull_viewport')['color0']
    assert at(c, 32, 32) == (255, 0, 0, 255) and cls(c, 32, 32) == EXACT       # triangle spans x 21.2 .. 42.8 at y = 32
    assert at(c, 14, 47) == (0, 0, 0, 255)              # inside the triangle (left edge x = 13.7 at y = 47) but left of the scissor (x < 16)
    assert at(c, 32, 49) == (0, 0, 0, 255)              # inside the triangle, below the scissor (y >= 48)
    assert at(c, 46, 18) == (0, 0, 0, 255)              # inside the scissor, outside the triangle (spans x 28.2 .. 35.8 at y = 18)
    assert at(c, 20, 20) == (0, 0, 0, 255) and at(c, 4, 4) == (0, 0, 0, 255)


def test_stencil_mask_then_draw():
    # draw 1: triangle (12.8,51.2) (51.2,51.2) (32,12.8), stencil replace 1, no colour write; draw 2: a covering cyan triangle, stencil compare equal 1
    r = run('combo_stencil_mask_then_draw')
    c, s = r['color0'], r['stencil']
    assert at(c, 32, 40) == (0, 255, 255, 255) and cls(c, 32, 40) == EXACT
    assert at(c, 5, 5) == (0, 0, 0, 255) and at(c, 32, 8) == (0, 0, 0, 255) and at(c, 60, 60) == (0, 0, 0, 255)
    assert s.pixel_bytes(32, 40) == b'\x01' and s.pixel_bytes(5, 5) == b'\x00'


def test_msaa4_depth_resolve():
    # near red A (z 0.3) over far blue B (z 0.7), 4 samples, resolve: interior pixels are pure; a pixel on A's right edge mixes red and blue samples (edge class)
    r = run('combo_msaa4_depth')
    c = r['color0']
    assert at(c, 12, 54) == (255, 0, 0, 255) and at(c, 30, 40) == (255, 0, 0, 255)         # A only; A in front of B
    assert at(c, 50, 45) == (0, 0, 255, 255) and cls(c, 50, 45) == EXACT                    # B only
    assert at(c, 2, 2) == (0, 0, 0, 255)
    e = at(c, 38, 40)                                                                       # A's right edge x = 38.2 at y = 40
    assert cls(c, 38, 40) == EDGE and 0 < e[0] < 255 and e[0] + e[2] in (254, 255, 256) and e[1] == 0
    assert r['depth'].counts()['undef'] == 64 * 64                                          # depth store action is DontCare


def test_mrt_with_write_masks():
    # fs_mrt: colour 0 = col = (0.9, 0.3, 0.1, 0.5), colour 1 = col.gbra = (0.3, 0.1, 0.9, 0.5); clear (0.2, 0.4, 0.6, 0.8) = (51, 102, 153, 204).
    # target 0 mask rb: r = 0.9f * 255 = 229.49999 -> 229, b = 0.1f * 255 = 25.5000004 -> 26, g and a keep the clear (102, 204); target 1 mask a: a = 0.5 -> 128
    r = run('combo_mrt_writemask')
    assert at(r['color0'], 32, 40) == (229, 102, 26, 204) and at(r['color1'], 32, 40) == (51, 102, 153, 128)
    assert cls(r['color0'], 32, 40) == EXACT
    assert at(r['color0'], 2, 2) == (51, 102, 153, 204) == at(r['color1'], 2, 2)


def test_depth_bias_with_equal_compare():
    # a tilted triangle z 0.3 / 0.5 / 0.7: draw 1 writes biased depth, draw 2 (same bias) compares equal and passes -> green; draw 3 (no bias) compares equal and fails -> never blue.
    # depth at (32.5, 40.5): plane z = 0.50215; bias = 1000 * 2^-24 + 2 * 0.005859 = 0.011777 -> 0.51392 (the bias formula is H, accuracy 2e-4)
    r = run('combo_bias_equal')
    c, d = r['color0'], r['depth']
    assert at(c, 32, 40) == (0, 255, 0, 255)
    assert abs(f32at(d, 32, 40) - 0.51392) < 2e-4
    assert at(c, 2, 2) == (0, 0, 0, 255) and f32at(d, 2, 2) == 1.0
    assert cls(d, 32, 40) == APPROX                       # a sloped plane: the hardware's plane arithmetic is not ours bit for bit


def test_rgba_file_roundtrip_and_mask(tmp_path):
    img = run('combo_scissor_cull_viewport')['color0']
    p = img.to_rgba8_file(str(tmp_path / 'x.rgba'))
    b = open(p, 'rb').read()
    assert b[:8] == b'AGXRGB01'
    ver, w, h, z, flags, crc = struct.unpack('<6I', b[8:32])
    assert (ver, w, h, z, flags) == (1, 64, 64, 0, 0x20) and crc == zlib.crc32(b[32:]) & 0xffffffff and len(b) == 32 + 64 * 64 * 4
    assert b[32:] == img.to_bytes()
    m = open(img.to_mask_file(str(tmp_path / 'x.mask')), 'rb').read()
    assert m[:8] == b'AGXMSK01' and len(m) == 20 + 4096 and m[20:].count(1) == img.counts()['edge']


def test_compose_marks_the_seam_as_edge():
    from tools.agxgen.refrast import compose
    a, b = run('combo_scissor_cull_viewport')['color0'], run('combo_mrt_writemask')['color0']
    m = compose(a, b, lambda x, y: x >= 32)
    assert at(m, 40, 5) == at(b, 40, 5) and at(m, 5, 5) == at(a, 5, 5)
    assert m.conf[5 * 64 + 31] == EDGE and m.conf[5 * 64 + 32] == EDGE and m.conf[5 * 64 + 10] == EXACT

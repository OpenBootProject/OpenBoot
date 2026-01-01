# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4 combination tests: the generated descriptions, their build (zero overrides), the generator-side checks, and the expected images at hand-checked pixels.

Every pixel below is derived by hand from the geometry (comments give the arithmetic).  Screen mapping used throughout (viewport x0, y0, w, h):  sx = x0 + (nx + 1) / 2 * w,
sy = y0 + (1 - ny) / 2 * h; the depth written is znear + z * (zfar - znear); a pixel is addressed by its integer coordinates, its centre is (x + 0.5, y + 0.5).
Blend arithmetic: out = src * a + dst * (1 - a) per channel on the 8-bit stored value (rounded to nearest after each blended fragment); alpha out = src alpha.
"""
import json
import os
import struct
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import blobstore, container as C, fbc, scenedesc                      # noqa: E402
from tools.agxgen.m4 import checks, footprint, make, probe, run as M4RUN                # noqa: E402
from tools.agxgen.refrast import render                                                   # noqa: E402

from corpus import needs_data                                                             # noqa: E402

AB = [n for n, c in make.COMBOS.items() if c.tier in ('A', 'B')]
TIER_C_ALL = [n for n, c in make.COMBOS.items() if c.tier == 'C']
JOIN_ONLY = ['c07_depth_cmp3', 'c08_bias_equal3', 'c13_strip_depth']          # buildable since M3f: draw count and primitive kind are no longer part of the context / pipeline keys
TIER_C = [n for n in TIER_C_ALL if n not in JOIN_ONLY]
_R = {}


def rendered(name):
    if name not in _R:
        _R[name] = render(scenedesc.from_dict(make.description(name)))
    return _R[name]


def px(name, target, x, y):
    return rendered(name)[target].pixel_bytes(x, y)


def f32(b):
    return struct.unpack('<f', b)[0]


def depth_is(name, x, y, want):
    assert f32(px(name, 'depth', x, y)) == pytest.approx(want, abs=1e-6), (name, x, y)


def col(name, x, y, want, target='color0'):
    got = px(name, target, x, y).hex()
    assert got == want, (name, target, x, y, got, want)


def exact(name, target, x, y):
    im = rendered(name)[target]
    assert im.conf[y * im.width + x] == 0, (name, target, x, y, 'not exact class')


# ---------------------------------------------------------------- the files
def test_forty_three_descriptions_in_three_tiers():
    tiers = {t: [n for n, c in make.COMBOS.items() if c.tier == t] for t in 'ABC'}
    assert len(tiers['A']) == 16 and len(tiers['B']) == 14 and len(tiers['C']) == 13


def test_description_files_are_what_the_generator_writes():
    for name in make.COMBOS:
        with open(os.path.join(make.OUT, name + '.json')) as f:
            assert f.read() == make.dumps(make.description(name)), name


@pytest.mark.parametrize('name', list(make.COMBOS))
def test_description_validates_and_states_what_is_new(name):
    d = make.description(name)
    scenedesc.from_dict(d)
    assert d['provenance']['why'] and d['provenance']['captured_pass'].startswith('none')
    assert d['notes'][0].startswith('M4 combination')


def test_every_base_is_a_captured_scene_and_a_generated_one_for_tier_ab():
    gen = set(probe.generated_scenes())
    for n, c in make.COMBOS.items():
        assert os.path.exists(os.path.join(probe.SCENES, c.base + '.json')), n
        if c.tier != 'C':
            assert c.base in gen and (c.nearest or c.base) in gen, n


# ---------------------------------------------------------------- build, checks
@needs_data
@pytest.mark.parametrize('name', AB)
def test_tier_ab_builds_with_zero_overrides_from_a_generated_donor(name):
    d, b = checks.build_combo(name)
    assert b.overrides_applied == []
    assert b.donor in set(probe.generated_scenes())


@needs_data
@pytest.mark.parametrize('name', TIER_C)
def test_tier_c_is_refused_by_the_builder(name):
    from tools.agxgen import build as B
    with pytest.raises(B.NotSupported):
        checks.build_combo(name)


@needs_data
@pytest.mark.parametrize('name', JOIN_ONLY)
def test_the_three_join_only_combinations_are_built_since_m3f(name):
    """c07 / c08 / c13 had every part in the store but no donor with their draw count / primitive kind; those are no program keys (compose.py): built from r_dep_d32's items, no join"""
    d, b = checks.build_combo(name)
    assert b.donor == 'r_dep_d32' and b.composition.replaced is False


@needs_data
@pytest.mark.parametrize('name', AB)
def test_check_a_only_the_footprint_of_the_changed_properties_differs(name):
    a = checks.check_a(name)
    assert a['unexplained'] == [], a
    assert a['n_fields'] > 0


@needs_data
@pytest.mark.parametrize('name', AB)
def test_check_b_shifted_round_trip(name):
    ok, diff = checks.check_b(name)
    assert ok, diff


def test_footprints_come_from_captured_pairs_where_a_pair_exists():
    fp = footprint.load()
    assert fp['raster.cull']['captured_npairs'] >= 10 and fp['raster.scissor']['captured_npairs'] >= 10
    assert fp['raster.cull']['captured_groups'] == ['stream[].record.cull.cull_back', 'stream[].record.cull.cull_front', 'stream[].record.cull.front_face_ccw']
    assert fp['draw.instances']['captured_npairs'] == 0 and 'stream[].part[].instances' in fp['draw.instances']['builder_groups']


# ---------------------------------------------------------------- expected images at hand-checked pixels
# A01: viewport (6,10,40,36, z 0.25..0.75): sx = 6 + 20 (nx + 1), sy = 10 + 18 (1 - ny), scissor x 5..41, y 9..37, back cull with ccw front.
#   A (green, ccw = front, z 0.2 -> 0.25 + 0.2 * 0.5 = 0.35), B1 (red, front, z 0.6 -> 0.55), B2 (blue, clockwise = back, culled, z 0.05 -> 0.275).
def test_a01():
    n = 'a01_depth_zrange_cull_scissor'
    # (40,35): centre (40.5,35.5) -> ndc (0.725, -0.4167): inside B1 (left edge x -0.395, right edge 0.821 at that y), outside A (right edge 0.658) -> red, depth 0.55
    col(n, 40, 35, 'ff0000ff'); depth_is(n, 40, 35, 0.55); exact(n, 'color0', 40, 35)
    # (26,28): ndc (0.025, -0.028): inside A and B1 (B2 culled); A drawn first at 0.35, B1 (0.55) fails depth less -> green, 0.35
    col(n, 26, 28, '00ff00ff'); depth_is(n, 26, 28, 0.35)
    # (26,19): ndc (0.025, 0.472): inside A and inside the culled B2 (z 0.275 would win), outside B1 -> green 0.35 (blue would mean the cull failed)
    col(n, 26, 19, '00ff00ff'); depth_is(n, 26, 19, 0.35)
    # (26,41): sy 41.5 > scissor bottom 38: inside A (|x| < 0.825 at ny -0.75) but outside the scissor -> clear colour, depth 1
    col(n, 26, 41, '000000ff'); depth_is(n, 26, 41, 1.0)


# A02: r_depth_bias with the bias on draw 0.  draw 0 green z 0.5, depth compare always + write, bias constant -1e6 * 2^-24 = -0.0596046 -> written depth 0.4403954;
#   draw 1 red, z 0.5 compare less without write, no bias: 0.5 < 0.4404 fails where draw 0 covers.
def test_a02():
    n = 'a02_bias_swapped_draws'
    col(n, 32, 41, '00ff00ff'); depth_is(n, 32, 41, 0.5 - 1e6 * 2.0 ** -24)                     # inside both triangles: green, biased depth
    col(n, 14, 50, '00ff00ff'); depth_is(n, 14, 50, 0.5 - 1e6 * 2.0 ** -24)                     # green only
    col(n, 50, 46, 'ff0000ff'); depth_is(n, 50, 46, 1.0)                                         # red only: passes less against the clear depth 1.0, writes nothing
    col(n, 10, 10, '000000ff'); depth_is(n, 10, 10, 1.0)


# A03: depth cleared to 0.0.  draw 0 red z 0.3 greater_equal + write (0.3 >= 0.0 passes), draw 1 green z 0.3 not_equal + write (equal to the 0.3 written by draw 0 fails)
def test_a03():
    n = 'a03_depth_ge_ne_clear0'
    col(n, 14, 48, 'ff0000ff'); depth_is(n, 14, 48, 0.3)                                         # red only
    col(n, 30, 40, 'ff0000ff'); depth_is(n, 30, 40, 0.3)                                         # both: green is equal (0.3 == 0.3) -> not_equal fails -> red stays
    col(n, 50, 44, '00ff00ff'); depth_is(n, 50, 44, 0.3)                                         # green only: 0.3 != 0.0 passes
    col(n, 5, 5, '000000ff'); depth_is(n, 5, 5, 0.0)                                             # clear depth 0.0


# A04: depth cleared to 0.5.  draw 0 red z 0.1 compare never (nothing), draw 1 green z 0.5 less_equal (0.5 <= 0.5 passes)
def test_a04():
    n = 'a04_depth_never_lequal'
    col(n, 14, 48, '000000ff'); depth_is(n, 14, 48, 0.5)                                         # red only, compare never: not drawn, depth unchanged
    col(n, 30, 40, '00ff00ff'); depth_is(n, 30, 40, 0.5)                                         # both: red never drawn; green passes with equality
    col(n, 50, 44, '00ff00ff')
    depth_is(n, 5, 5, 0.5)                                                                       # background keeps the clear depth


# A05: stencil clear 0x0a.  draw 0 replace, ref 0x35, write mask 0xf0: (0x0a & 0x0f) | (0x35 & 0xf0) = 0x3a.  draw 1 equal with read mask 0xf0, ref 0x3f: 0x3f & 0xf0 = 0x30 == 0x3a & 0xf0,
#   increment_wrap with write mask 0x0f: (0x3a & 0xf0) | ((0x3a + 1) & 0x0f) = 0x3b.  Outside draw 0: 0x0a & 0xf0 = 0 != 0x30 -> draw 1 fails there.
def test_a05():
    n = 'a05_stencil_ref_masks'
    col(n, 14, 48, 'ff0000ff'); assert px(n, 'stencil', 14, 48).hex() == '3a'                    # draw 0 only
    col(n, 30, 40, '00ff00ff'); assert px(n, 'stencil', 30, 40).hex() == '3b'                    # both: green passes the masked equal test and increments the low nibble
    col(n, 50, 44, '11223344'); assert px(n, 'stencil', 50, 44).hex() == '0a'                    # draw 1 only: fails the stencil test, colour and stencil untouched
    assert px(n, 'stencil', 5, 5).hex() == '0a'
    depth_is(n, 30, 40, 1.0)                                                                     # depth write is off in both draws


# A06: stencil8 cleared to 0xfe, viewport (4,4,56,52), scissor (10,6,40,40) -> x 10..49, y 6..45; both draws increment_wrap.
def test_a06():
    n = 'a06_s8_wrap_scissor'
    col(n, 20, 43, 'ff0000ff'); assert px(n, 'stencil', 20, 43).hex() == 'ff'                    # red only: 0xfe + 1
    col(n, 30, 36, '00ff00ff'); assert px(n, 'stencil', 30, 36).hex() == '00'                    # both: 0xfe + 1 + 1 wraps to 0x00
    assert px(n, 'stencil', 45, 40).hex() == 'ff'                                                # green only
    col(n, 20, 47, '11223344'); assert px(n, 'stencil', 20, 47).hex() == 'fe'                    # inside the red triangle (margin 3.3 px) but below the scissor (y 47 > 45): untouched


# A07: clears (0.33, 0.66, 0.11, 0.99) = (84.15, 168.3, 28.05, 252.45) -> 54 a8 1c fc, depth 0.3, stencil 0x5a.  red z 0.2 < 0.3 passes (stencil invert 0x5a -> 0xa5), green z 0.4 < 0.3 fails
def test_a07():
    n = 'a07_clear_values_cds'
    col(n, 14, 48, 'ff0000ff'); depth_is(n, 14, 48, 0.2); assert px(n, 'stencil', 14, 48).hex() == 'a5'
    col(n, 40, 40, '54a81cfc'); depth_is(n, 40, 40, 0.3); assert px(n, 'stencil', 40, 40).hex() == '5a'    # green only, hidden by the cleared depth
    col(n, 30, 40, 'ff0000ff'); depth_is(n, 30, 40, 0.2)                                         # both: red wins, green fails the depth test
    col(n, 5, 5, '54a81cfc'); depth_is(n, 5, 5, 0.3)


# A08: depth16, viewport (0,8,64,48, z 0.1..0.9): red z 0.3 -> 0.1 + 0.3 * 0.8 = 0.34 -> round(0.34 * 65535) = 22282 = 0x570a; green z 0.1 -> 0.18 -> 11796.3 -> 11796 = 0x2e14; scissor x 8..51, y 12..47
def test_a08():
    n = 'a08_d16_zrange_scissor'
    col(n, 14, 40, 'ff0000ff'); assert px(n, 'depth', 14, 40).hex() == '0a57'
    col(n, 30, 36, '00ff00ff'); assert px(n, 'depth', 30, 36).hex() == '142e'                    # both: green is nearer
    col(n, 5, 45, '000000ff'); assert px(n, 'depth', 5, 45).hex() == 'ffff'                      # x 5 < 8: outside the scissor
    col(n, 40, 50, '000000ff'); assert px(n, 'depth', 40, 50).hex() == 'ffff'                    # y 50 > 47: outside the scissor (inside the red triangle)


# A09: depth only, viewport z 0.2..0.6: red z 0.5 -> 0.4, green z 0.25 -> 0.3, blue back-facing and culled (z 0 -> 0.2), scissor x 6..55, y 6..57, cull back / ccw front
def test_a09():
    n = 'a09_depthonly_zrange_cull'
    assert 'color0' not in rendered(n)
    depth_is(n, 30, 20, 0.3)                                                                     # green over red
    depth_is(n, 30, 52, 0.4)                                                                     # red only
    depth_is(n, 12, 30, 1.0)                                                                     # inside the culled blue triangle (margin 1.5): clear depth
    depth_is(n, 4, 30, 1.0)


# A10: 33 + 33 triangles; draw 0 red z 0.6, draw 1 green z 0.3 shifted by (0.1, -0.08): 66 primitives
def test_a10():
    n = 'a10_many_tris_depth'
    col(n, 3, 10, 'ff0000ff'); depth_is(n, 3, 10, 0.6)                                           # inside red triangle 0 (centre -0.83, 0.75, half width 0.14) -> sx 3 .. 8
    col(n, 10, 13, '00ff00ff'); depth_is(n, 10, 13, 0.3)                                         # inside the shifted green twin only
    col(n, 30, 45, '00ff00ff'); depth_is(n, 30, 45, 0.3)
    col(n, 2, 60, '000000ff'); depth_is(n, 2, 60, 1.0)
    assert make.description(n)['draws'][0]['vertex_count'] // 3 + make.description(n)['draws'][1]['vertex_count'] // 3 == 66


# A11: vs_inst, 4 instances: x = f0 * 0.4 + (iid - 1) * 0.6, y = f1 * 0.4, colour factor (1 - 0.4 iid, 0.4 iid, 0.5, 1); viewport (2,6,60,52); scissor x 9..49, y 11..47
def test_a11():
    n = 'a11_inst_scissor_viewport'
    # instance 0, pixel (14,34): centre (14.5, 34.5) -> ndc ((14.5 - 2) / 30 - 1, 1 - (34.5 - 6) / 26) = (-0.5833, -0.0962); vertices (-0.92,-0.32) red, (-0.28,-0.32) green, (-0.6,0.32) blue;
    # barycentric weights from the screen coordinates: v0 (4.4, 40.32), v1 (23.6, 40.32), v2 (14, 23.68): w2 = (40.32 - 34.5) / 16.64 = 0.3498, w0 = ..., colour = w0 * (1,0,0) + w1 * (0,1,0) + w2 * (0,0,1) times (1, 0, 0.5)
    x, y = 14, 34
    sx = [2 + 30 * (v + 1) for v in (-0.92, -0.28, -0.6)]
    sy = [6 + 26 * (1 - v) for v in (-0.32, -0.32, 0.32)]
    px_, py_ = x + 0.5, y + 0.5
    det = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
    w0 = ((sy[1] - sy[2]) * (px_ - sx[2]) + (sx[2] - sx[1]) * (py_ - sy[2])) / det
    w1 = ((sy[2] - sy[0]) * (px_ - sx[2]) + (sx[0] - sx[2]) * (py_ - sy[2])) / det
    w2 = 1 - w0 - w1
    want = (round(w0 * 255), round(w1 * 0 * 255), round(w2 * 0.5 * 255), 255)                  # r = w0 * 1.0, g = w1 * 0.0 (instance 0: 0.4 * 0), b = w2 * 0.5
    got = tuple(px(n, 'color0', x, y))
    assert all(abs(a - b) <= 1 for a, b in zip(got, want)), (got, want)
    col(n, 5, 5, '000000ff')
    col(n, 52, 34, '000000ff')                                                                   # inside instance 2 (x 40 .. 60) but x 52 > 49: outside the scissor
    col(n, 14, 44, '000000ff')                                                                   # below the instances


# A12: strip v0..v5 = (-0.9,-0.7) (-0.9,0) (-0.4,-0.7) (-0.4,0) (-0.7,0.6) (-0.1,0.8): triangles (v0 v1 v2) and (v2 v1 v3) are clockwise -> culled (front is ccw),
#   (v2 v3 v4) and (v4 v3 v5) are counter-clockwise.  The cull removes the whole left block x -0.9..-0.4, y -0.7..0.
def test_a12():
    n = 'a12_strip_cull'
    col(n, 9, 41, '000000ff')            # ndc (-0.70, -0.28): inside the culled first triangles, outside the kept ones
    col(n, 10, 30, '000000ff')           # ndc (-0.68, 0.06)
    x, y = 19, 17                        # centre (19.5, 17.5) -> ndc (-0.3906, 0.4531): inside (v4 v3 v5) = cyan (-0.7,0.6), yellow (-0.4,0), magenta (-0.1,0.8)
    sx = [32 * (1 + v) for v in (-0.7, -0.4, -0.1)]
    sy = [32 * (1 - v) for v in (0.6, 0.0, 0.8)]
    p = (x + 0.5, y + 0.5)
    det = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
    w0 = ((sy[1] - sy[2]) * (p[0] - sx[2]) + (sx[2] - sx[1]) * (p[1] - sy[2])) / det
    w1 = ((sy[2] - sy[0]) * (p[0] - sx[2]) + (sx[0] - sx[2]) * (p[1] - sy[2])) / det
    w2 = 1 - w0 - w1
    want = [round(255 * (w0 * 0 + w1 * 1 + w2 * 1)), round(255 * (w0 * 1 + w1 * 1 + w2 * 0)), round(255 * (w0 * 1 + w1 * 0 + w2 * 1))]
    got = list(px(n, 'color0', x, y)[:3])
    assert all(abs(a - b) <= 1 for a, b in zip(got, want)), (got, want)
    assert w0 > 0 and w1 > 0 and w2 > 0


# A13: vertices 0, 1 junk (0.99, 0.99) / (0.98, 0.98); 2..5 the red quad (-0.8,-0.8) (0.2,-0.8) (0.2,0.7) (-0.8,0.7); indices [3 3 | 0 1 2 0 2 3] with first index 2 (byte offset 4), base vertex 2:
#   the draw reads indices 0 1 2 0 2 3 + 2 = vertices 2 3 4 2 4 5 = the quad.  Quad on screen x 6.4 .. 38.4, y 9.6 .. 57.6; scissor x 8..47, y 8..51.
def test_a13():
    n = 'a13_idx_first_base'
    col(n, 20, 30, 'ff0000ff')
    col(n, 7, 30, '11223344')            # inside the quad, left of the scissor
    col(n, 20, 54, '11223344')           # inside the quad, below the scissor (y 54 > 51)
    col(n, 40, 30, '11223344')           # right of the quad


# A14: vs_indirect: arguments (6 indices, 2 instances, first index 2, base vertex 1): indices [0 1 2 0 2 3] + 1 = vertices 1 2 3 1 3 4 = the quad (-0.7..0.7) red, green, blue, yellow corners;
#   vs_inst: x = f0 * 0.4 + (iid - 1) * 0.6, y = f1 * 0.4: instance 0 spans x -0.88 .. -0.32, instance 1 x -0.28 .. 0.28 (both y -0.28 .. 0.28); scissor x 6..53, y 10..49
def test_a14():
    n = 'a14_indirect_idx_first_base_inst'
    col(n, 30, 15, '000000ff')           # above both instances
    for x in (10, 40):                   # one pixel row through the middle of both instances: covered
        assert px(n, 'color0', x, 36) != bytes.fromhex('000000ff')
    exact(n, 'color0', 10, 36); exact(n, 'color0', 20, 36)
    assert px(n, 'color0', 10, 36) != px(n, 'color0', 20, 36)                                    # the two instances carry different tints (colour factor 1 - 0.4 iid, 0.4 iid)


# A15: 100 x 70 target, viewport = whole target, scissor (13,7,71,53) -> x 13..83, y 7..59; clear (0.33,0.66,0.11,1) -> 54 a8 1c ff; triangle (-0.9,-0.8) (0.9,-0.8) (0,0.9)
def test_a15():
    n = 'a15_odd_size_scissor'
    assert (rendered(n)['color0'].width, rendered(n)['color0'].height) == (100, 70)
    col(n, 50, 30, 'ff0000ff')
    col(n, 15, 58, 'ff0000ff')           # ndc (-0.6, -0.671): half width 0.832 -> inside, x 15 >= 13
    col(n, 11, 58, '54a81cff')           # inside the triangle (left edge x 8.4) but x 11 < 13
    col(n, 50, 61, '54a81cff')           # inside the triangle but y 61 > 59
    col(n, 5, 5, '54a81cff')


# A16: wireframe, scissor (8,8,44,40) -> x 8..51, y 8..47, cull back / ccw front: the first triangle (ccw) is drawn as three lines, the second (cw) is culled with its lines
def test_a16():
    n = 'a16_wire_scissor_cull'
    col(n, 30, 30, '000000ff')           # interior of the wire triangle: not filled
    col(n, 44, 27, '000000ff')           # on an edge of the culled triangle (0.1,-0.3)-(0.7,0.6): nothing drawn
    im = rendered(n)['color0']
    assert im.conf[30 * 64 + 17] == 1 and px(n, 'color0', 17, 30).hex() == 'ff0000ff'              # the left edge (-0.8,-0.7)-(-0.1,0.8) passes ndc (-0.45, 0.05) = pixel (17.6, 30.4): line pixel, edge class


# ---------------------------------------------------------------- tier B
# B01: clear (84, 168, 28, 255), blend src_alpha / one_minus_src_alpha, rgb: out = a * src + (1 - a) * dst, alpha: src alpha * 1; red a 0.4, green a 0.4, blue a 0.4 (culled), white a 0.2
def test_b01():
    n = 'b01_blend_alpha_overlap'
    col(n, 20, 40, '98651166')           # red only: R 0.4 * 255 + 0.6 * 84 = 152.4 -> 0x98, G 0.6 * 168 = 100.8 -> 0x65 (101), B 0.6 * 28 = 16.8 -> 0x11, A 0.4 -> 102 = 0x66; blue (culled) would add 102 to B
    col(n, 40, 30, '32cb1166')           # green only: R 0.6 * 84 = 50.4 -> 0x32, G 102 + 100.8 = 202.8 -> 0xcb, B 16.8 -> 0x11
    # (30,44): red, green, white in that order, each rounded to 8 bits: red (152, 101, 17); green R 0.6 * 152 = 91.2 -> 91, G 102 + 0.6 * 101 = 162.6 -> 163, B 0.6 * 17 = 10.2 -> 10;
    # white a 0.2: R 51 + 0.8 * 91 = 123.8 -> 124 (0x7c)?  The stored pass: see assertion below (computed with the same arithmetic)
    c = [84, 168, 28]
    for rgb, a in (((255, 0, 0), 0.4), ((0, 255, 0), 0.4), ((255, 255, 255), 0.2)):
        c = [int(round(a * s + (1 - a) * d)) for s, d in zip(rgb, c)]
    got = list(px(n, 'color0', 30, 44)[:3])
    assert got == c, (got, c)
    assert px(n, 'color0', 30, 44)[3] == 51                                                      # alpha of the last fragment: 0.2 * 255
    col(n, 5, 5, '54a81cff')


# B02: rgba16f clear (0.25, 0.5, 0.125, 1); red a 0.5 over it: (0.5 + 0.125, 0.25, 0.0625, 0.5) = (0x3900, 0x3400, 0x2c00, 0x3800); green a 0.25: (0.1875, 0.625, 0.09375, 0.25)
def test_b02():
    n = 'b02_blend_f16_overlap'
    col(n, 18, 40, '00390034002c0038')
    col(n, 44, 34, '00320039002e0034')
    col(n, 30, 44, '80370037002a0034')   # both: red first, then green a 0.25 over (0.625, 0.25, 0.0625): (0.46875, 0.4375, 0.046875, 0.25)
    col(n, 5, 5, '003400380030003c')     # clear: (0.25, 0.5, 0.125, 1) as halves


# B03: blend colour (0.25, 0.5, 0.75, 0.5); factors blend_color / one_minus_blend_color: out = bc * src + (1 - bc) * dst; clear (51, 102, 153, 204)
def test_b03():
    n = 'b03_blend_const_viewport'
    # first triangle (0.8, 0.5, 0): R 0.25 * 204 + 0.75 * 51 = 89.25 -> 89 (0x59)... in unit values: 0.25 * 0.8 + 0.75 * 0.2 = 0.35 -> 89.25 -> 0x59; G 0.5 * 0.5 + 0.5 * 0.4 = 0.45 -> 114.75 -> 0x73;
    # B 0.75 * 0 + 0.25 * 0.6 = 0.15 -> 38.25 -> 0x26; A: src alpha one -> 1.0
    col(n, 14, 40, '597326ff')
    # second triangle (0, 0.5, 1): R 0.75 * 0.2 = 0.15 -> 38.25 -> 0x26; G 0.5 * 0.5 + 0.5 * 0.4 = 0.45 -> 0x73; B 0.75 + 0.25 * 0.6 = 0.9 -> 229.5 ... see below
    c = (51, 102, 153)
    got = list(px(n, 'color0', 40, 34)[:3])
    want = [int(round(255 * (b * s + (1 - b) * d / 255.0))) for b, s, d in zip((0.25, 0.5, 0.75), (0.0, 0.5, 1.0), c)]
    assert all(abs(a - w) <= 1 for a, w in zip(got, want)), (got, want)
    # both: the second blends over the quantised first (89, 115, 38): R 0.75 * 89 = 66.75 -> 67, G 0.5 * 127.5 + 0.5 * 115 = 121.25 -> 121, B 0.75 * 255 + 0.25 * 38 = 200.75 -> 201
    got = list(px(n, 'color0', 30, 38)[:3])
    assert all(abs(a - w) <= 1 for a, w in zip(got, (67, 121, 201))), got
    col(n, 5, 5, '336699cc')


# B04: MSAA 4x, resolve, viewport (4,6,56,52), scissor (8,10,44,40), cull back / ccw; red, green, blue (culled): interior pixels resolve to the colour itself
def test_b04():
    n = 'b04_msaa4_scissor_vp_cull'
    col(n, 40, 36, '00ff00ff'); exact(n, 'color0', 40, 36)       # green only (margin 9.9 px)
    col(n, 30, 30, '00ff00ff')           # red then green overlap -> green
    col(n, 25, 22, 'ff0000ff')           # red and the culled blue triangle (margin 3.9 px): red
    col(n, 5, 5, '11223344')


# B05: MSAA 8x resolve, clear (0.33,0.66,0.11,1) -> 54 a8 1c ff; red, green, blue overlapping, drawn in that order
def test_b05():
    n = 'b05_msaa8_overlap_clear'
    col(n, 14, 46, 'ff0000ff')           # red only (margin 5.9)
    col(n, 52, 52, '0000ffff')           # blue only (green's edge is 1.3 px away)
    col(n, 5, 5, '54a81cff')


# B06: MSAA 2x resolve, scissor (7,5,45,51) -> x 7..51, y 5..55; triangle (-0.9,-0.9) (0.8,-0.7) (-0.1,0.9) red
def test_b06():
    n = 'b06_msaa2_scissor_inst'
    col(n, 30, 30, 'ff0000ff'); col(n, 12, 50, 'ff0000ff')
    col(n, 53, 50, '11223344')           # inside the triangle (margin 1.7 px) but x 53 > 51
    col(n, 5, 5, '11223344')


# B07: four targets; fs_mrt writes colour, colour.gbra, (0, 0, 0.25, 1) and (0.1, 0.2, 0.3, 0.4); viewport (4,4,56,56), scissor (8,6,44,46), cull back / ccw; red, blue (culled), green
def test_b07():
    n = 'b07_mrt4_scissor_vp_cull'
    for k, want in enumerate(['ff0000ff', '0000ffff', '000040ff', '1a334d66']):                 # red only: gbra of (1,0,0,1) is (0,0,1,1)
        col(n, 20, 40, want, 'color%d' % k)
    for k, want in enumerate(['00ff00ff', 'ff0000ff', '000040ff', '1a334d66']):                 # green over the (culled) blue triangle: gbra of (0,1,0,1) is (1,0,0,1)
        col(n, 40, 30, want, 'color%d' % k)
    for k in range(4):
        col(n, 5, 5, '54a81cff', 'color%d' % k)


# B08: bgra8 memory order B G R A: red-orange (1, 0.25, 0) -> 00 40 ff ff; clear (84, 168, 28) -> 1c a8 54 ff; the blue triangle is culled (pixel (44,17), margin 1.4 px, would be 'ff0000ff' in memory)
def test_b08():
    n = 'b08_bgra8_scissor_cull_clear'
    col(n, 30, 35, '0040ffff')
    col(n, 44, 17, '1ca854ff')
    col(n, 50, 20, '1ca854ff')


# B09: rgb10a2 packed R | G << 10 | B << 20 | A << 30: (0.3, 0.6, 0.9, 1) -> 307, 614, 921, 3 = 0xf9999933; (0.9, 0.1, 0.2, 1) -> 921, 102, 205, 3 = 0xccd19b99
def test_b09():
    n = 'b09_rgb10a2_scissor_clear'
    assert struct.unpack('<I', px(n, 'color0', 18, 42))[0] == 307 | 614 << 10 | 921 << 20 | 3 << 30
    assert struct.unpack('<I', px(n, 'color0', 30, 38))[0] == 921 | 102 << 10 | 205 << 20 | 3 << 30        # second triangle on top
    assert struct.unpack('<I', px(n, 'color0', 5, 5))[0] == 338 | 675 << 10 | 123 << 20 | 3 << 30           # clear (0.33, 0.66, 0.12, 1) x 1023 = 337.59, 675.18, 122.76


# B10: sRGB8: the captured clear (black) and one pixel of the encoder-dependent (approx class) interior; only the background is exact
def test_b10():
    n = 'b10_srgb_scissor_cull'
    col(n, 50, 20, '000000ff'); exact(n, 'color0', 50, 20)
    assert rendered(n)['color0'].conf[35 * 64 + 30] == 2                                         # the interior goes through the sRGB encoder: approx class


# B13: MSAA 4x + depth32f, viewport (4,6,56,52, z 0.2..0.8): z 0.5 -> 0.2 + 0.5 * 0.6 = 0.5; draw 0 red (less, writes 0.5), draw 1 green less_equal (0.5 <= 0.5 passes), blue back-facing (culled, z 0 -> 0.2)
def test_b13():
    n = 'b13_msaa4_depth_cull_zrange'
    col(n, 40, 36, '00ff00ff'); exact(n, 'color0', 40, 36)       # green only
    col(n, 30, 30, '00ff00ff')           # red and green: the equal depth passes less_equal -> green
    col(n, 25, 22, 'ff0000ff')           # red and the culled blue triangle (margin 3.9 px, z 0.2 would win)
    col(n, 5, 5, '11223344')
    assert rendered(n)['depth'].resolved is False                # the multisample depth is stored but has no read-back: the colour result is the verdict


# B14: fragment depth output 0.4 (fs_depthout), depth cleared to 0.0: draw 0 greater (0.4 > 0.0 passes, writes 0.4), draw 1 greater_equal (0.4 >= 0.4 passes in the overlap, 0.4 >= 0 outside)
def test_b14():
    n = 'b14_depthout_ge_clear0'
    col(n, 14, 48, 'ff0000ff'); depth_is(n, 14, 48, 0.4)
    col(n, 30, 40, '00ff00ff'); depth_is(n, 30, 40, 0.4)         # overlap: the second draw passes with equality and overwrites
    col(n, 50, 44, '00ff00ff'); depth_is(n, 50, 44, 0.4)
    col(n, 5, 5, '000000ff'); depth_is(n, 5, 5, 0.0)


def _texel8(x, y, level=0):
    return ((0x10 * x + 1) & 0xff, (0x10 * y + 2) & 0xff, (0x40 + level * 0x30 + (x ^ y)) & 0xff, 255)


# B12: rgba8 texture 16x16 (texel8: r = 0x10 x + 1, g = 0x10 y + 2, b = 0x40 + (x ^ y)), nearest, repeat; quad u 0..3 v 2..0 over ndc -0.8 .. 0.8; viewport (2,2,60,60)
def test_b12():
    n = 'b12_tex_rgba8_repeat_cull'
    for x, y in ((20, 20), (38, 32), (13, 41), (22, 38)):
        nx, ny = (x + 0.5 - 2) / 60 * 2 - 1, 1 - (y + 0.5 - 2) / 60 * 2
        u, v = (nx + 0.8) / 1.6 * 3, (0.8 - ny) / 1.6 * 2
        tx, ty = int(u * 16) % 16, int(v * 16) % 16
        assert 0.1 < (u * 16) % 1 < 0.9 and 0.1 < (v * 16) % 1 < 0.9, (x, y)
        assert tuple(px(n, 'color0', x, y)) == _texel8(tx, ty), (x, y, tx, ty)


def _hash32(x):
    x ^= x >> 16
    x = (x * 0x7feb352d) & 0xffffffff
    x ^= x >> 15
    x = (x * 0x846ca68b) & 0xffffffff
    x ^= x >> 16
    return x


def _bc1_texel(tx, ty):
    k = (ty // 4) * 4 + tx // 4
    sel = (_hash32(k) >> (2 * ((ty % 4) * 4 + tx % 4))) & 3
    return [(255, 0, 0, 255), (0, 0, 255, 255), (171, 0, 84, 255), (84, 0, 171, 255)][sel]        # c0 = 0xf800, c1 = 0x001f; 4-colour mode weights 21 / 64 and 43 / 64 (REFRAST.md OBS 8)


# B11: BC1 16x16 texture (4 x 4 blocks), nearest, mirror_repeat, uv 0 .. 2.5, viewport (4,4,56,56): u = (nx + 0.9) / 1.8 * 2.5, v = (0.8 - ny) / 1.6 * 2.5; mirror: the coordinate folds at 16 texels
def test_b11():
    n = 'b11_tex_bc1_mirror_nearest'
    done = 0
    for x in range(10, 50, 5):
        for y in range(10, 50, 6):
            nx, ny = (x + 0.5 - 4) / 56 * 2 - 1, 1 - (y + 0.5 - 4) / 56 * 2
            u, v = (nx + 0.9) / 1.8 * 2.5, (0.8 - ny) / 1.6 * 2.5

            def fold(c):
                t = (c * 16) % 32
                return int(t) if t < 16 else int(32 - t)
            if not (0.15 < (u * 16) % 1 < 0.85 and 0.15 < (v * 16) % 1 < 0.85):
                continue
            want = _bc1_texel(min(fold(u), 15), min(fold(v), 15))
            got = tuple(px(n, 'color0', x, y))
            assert all(abs(a - b) <= 2 for a, b in zip(got, want)), (x, y, got, want)
            done += 1
    assert done >= 6


# ---------------------------------------------------------------- the expected images as written into a set
@needs_data
@pytest.mark.parametrize('name', AB)
def test_post_image_decodes_to_the_rendered_pixels(name):
    """the codec-encoded expectation decodes (fbc.decode) to the refrast pixels: the plane placement and the encoder are consistent"""
    d, b = checks.build_combo(name)
    imgs = rendered(name)
    post = M4RUN.post_images(b, imgs)
    posts = post if isinstance(post, dict) else {b.rt['role']: post}
    if b.rt is not None:
        w, h = b.rt['width'], b.rt['height']
        im, L = fbc.decode(posts[b.rt['role']][:b.rt['data'] + b.rt['tag']], w, h, scenedesc.FORMATS[b.rt['format']])
        assert im == imgs['color0'].to_bytes()
    if b.depth_rt is not None:
        from tools.agxgen import formats
        t = b.plan.desc.targets
        z = formats.zls_layout(b.plan.zattach.format, b.depth_rt['width'], b.depth_rt['height'])
        pl = posts[b.depth_rt['role']]
        if t.depth is not None and t.depth.format == 'depth32_float' or (t.depth is not None and t.depth.format == 'depth32_float_stencil8'):
            im, L = fbc.decode(pl[:z[0] + z[1]], b.depth_rt['width'], b.depth_rt['height'], 252)
            assert im == imgs['depth'].to_bytes()
        if t.stencil is not None:
            so = z[2] if not (b.depth_rt['subrange'] and t.depth is None) else 0
            im, L = fbc.decode(pl[so:so + z[3] + z[4]], b.depth_rt['width'], b.depth_rt['height'], 253)
            assert im == imgs['stencil'].to_bytes()


@needs_data
@pytest.mark.parametrize('scene', ['r_dep_d32', 'r3_st_inc_store', 'r3_st_s8_store', 'r3_d32s8_only', 'r3_d32_only'])
def test_plane_placement_equals_the_captures(scene):
    """the depth / stencil planes of a post image sit where the capture's after-pass dump has them: the capture's planes decode (exact-class pixels) to the refrast image"""
    from tools.agxgen import formats, pack, scenecache
    d = probe.scene_dict(scene)
    b = checks.build_dict(d)
    imgs = render(scenedesc.from_dict(d))
    cap = pack.post_image(os.path.join(scenecache.ROOTS['3'], scene), b)
    t = b.plan.desc.targets
    dr = b.depth_rt
    z = formats.zls_layout(b.plan.zattach.format, dr['width'], dr['height'])
    pl = cap[dr['role']]
    mine = M4RUN.post_images(b, imgs)[dr['role']]
    assert len(mine) == len(pl)
    for img_key, fmtc, off, n in (('depth', 252, 0, z[0] + z[1]), ('stencil', 253, z[2] if not (dr['subrange'] and t.depth is None) else 0, z[3] + z[4])):
        if img_key == 'depth' and t.depth is None or img_key == 'stencil' and t.stencil is None:
            continue
        got, L = fbc.decode(pl[off:off + n], dr['width'], dr['height'], fmtc)
        im = imgs[img_key]
        bpp = im.bpp()
        raw = im.to_bytes()
        m = im.mask_bytes()
        assert all(got[i * bpp:(i + 1) * bpp] == raw[i * bpp:(i + 1) * bpp] for i in range(im.width * im.height) if m[i] == 0)


# ---------------------------------------------------------------- the monitor's RGBA8 view
def test_rgba_view_follows_agx_fbc_to_rgba8():
    v = M4RUN.rgba_view
    assert v('rgba8_unorm', bytes([1, 2, 3, 4]), 1, 1) == bytes([1, 2, 3, 4])
    assert v('bgra8_unorm', bytes([1, 2, 3, 4]), 1, 1) == bytes([3, 2, 1, 4])
    assert v('r8_unorm', bytes([9]), 1, 1) == bytes([9, 9, 9, 255])
    assert v('rgb10a2_unorm', bytes([1, 2, 3, 4]), 1, 1) == bytes([1, 2, 3, 255])
    assert v('rgba16_float', struct.pack('<4H', 0x3800, 0x3c00, 0, 0x4000), 1, 1) == bytes([128, 255, 0, 255])     # 0.5 -> round(127.5) = 128, 1.0 -> 255, 0 -> 0, 2.0 -> 255
    assert v('rgba32_float', struct.pack('<4f', 0.25, 0.5, 1.5, -1.0), 1, 1) == bytes([64, 128, 255, 0])
    assert v('depth32_float', struct.pack('<f', 0.3), 1, 1) == bytes([77, 77, 77, 255])                          # 0.3 * 255 = 76.5 -> 77 (half up on the exact float value 0.30000001)
    assert v('depth16_unorm', bytes(2), 1, 1) is None                                                           # no format of the monitor's list: byte verdict only


def test_rgba_file_header(tmp_path):
    view = bytes(range(16))
    p = str(tmp_path / 'x.rgba')
    M4RUN.rgba_file(p, view, 2, 2)
    b = open(p, 'rb').read()
    assert b[:8] == b'AGXRGB01' and struct.unpack_from('<6I', b, 8)[:5] == (1, 2, 2, 0, 0x20) and b[0x20:] == view

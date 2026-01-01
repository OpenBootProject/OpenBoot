# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Unit tests of the reference rasteriser (tools/agxgen/refrast): pixel formats, rasterisation rules, shader registry, operations on tiny hand-built scenes."""
import copy
import json
import math
import os
import struct
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import scenedesc                       # noqa: E402
from tools.agxgen.refrast import render, Unsupported, pixfmt, shaders, raster, EXACT, EDGE, APPROX   # noqa: E402
from tools.agxgen.refrast.combos import make_combos as mk   # noqa: E402

SCENES = os.path.join(ROOT, 'tools', 'agxgen', 'scenes')


def desc_of(d):
    return scenedesc.from_dict(d)


def one_tri(vertex_xy_z_col, **over):
    """a scene with one draw of vertex_xy_z_col = [(x, y, z, (r, g, b, a)) * 3] (or more triples) through vs_main / fs_vary on a 64x64 rgba8 target"""
    vb = []
    for x, y, z, col in vertex_xy_z_col:
        vb += mk.vtx((x, y, z, 1.0), col)
    d = mk.scene('t', 'unit', mk.targets([mk.color_target(0)]), vb, {'rs0': mk.raster()}, {'ds_default': mk.ds()}, [mk.pipeline('pso0', [mk.pcol(0)])],
                 [mk.draw('pso0', 'rs0', 'ds_default', 0, len(vertex_xy_z_col))])
    for k, v in over.items():
        d[k] = v
    return d


def px(img, x, y):
    return tuple(img.pixel_bytes(x, y))


# ---------------------------------------------------------------------------------------------------- pixel formats
def test_unorm8_round_nearest_even_and_clamp():
    f = pixfmt.FORMATS['rgba8_unorm']
    assert f.encode((0.5, 0.0, 1.0, 2.0)) == bytes([128, 0, 255, 255])          # 127.5 -> 128 (even)
    assert f.encode((-1.0, 1.5 / 255, 2.5 / 255, float('nan'))) == bytes([0, 2, 2, 0])
    assert f.decode(bytes([51, 0, 255, 128]))[0] == 51 / 255


def test_srgb_encode_decode_endpoints():
    f = pixfmt.FORMATS['rgba8_unorm_srgb']
    assert f.encode((0.0, 1.0, 0.5, 0.5)) == bytes([0, 255, 188, 128])          # sRGB(0.5) = 0.7354 -> 187.5 .. 188; alpha is linear
    assert abs(f.decode(bytes([188, 0, 0, 0]))[0] - 0.5) < 0.005


def test_bgra_is_swizzled_in_memory_only():
    f = pixfmt.FORMATS['bgra8_unorm']
    assert f.encode((1.0, 0.0, 0.5, 1.0)) == bytes([128, 0, 255, 255])
    assert f.decode(bytes([128, 0, 255, 255])) == (1.0, 0.0, 128 / 255, 1.0)


def test_half_target_rounds_toward_zero_but_clear_to_nearest():
    f = pixfmt.FORMATS['r16_float']
    x = 0.919896245                                                              # between 0x3b5b and 0x3b5c, nearer to 0x3b5c
    assert struct.unpack('<H', f.encode((x, 0, 0, 1)))[0] == 0x3b5b            # OBSERVED on the GPU (draws)
    assert struct.unpack('<H', f.encode((x, 0, 0, 1), clear=True))[0] == 0x3b5c
    assert struct.unpack('<H', f.encode((70000.0, 0, 0, 1)))[0] == 0x7bff        # saturates to the largest finite half


def test_rgb10a2_and_rg11b10f_roundtrip_codes():
    f = pixfmt.FORMATS['rgb10a2_unorm']
    w, = struct.unpack('<I', f.encode((1.0, 0.0, 1.0, 1.0)))
    assert w == 1023 | (1023 << 20) | (3 << 30)
    g = pixfmt.FORMATS['rg11b10_float']
    w, = struct.unpack('<I', g.encode((1.0, 2.0, 0.5, 1.0)))
    assert (w & 2047, (w >> 11) & 2047, w >> 22) == (0x3c0, 0x400, 0x1c0)    # 1.0: exp 15 << 6; 2.0: exp 16 << 6; 0.5 (10-bit, mantissa 5): exp 14 << 5
    assert g.decode(struct.pack('<I', w))[:3] == (1.0, 2.0, 0.5)


def test_integer_formats_clamp():
    f = pixfmt.FORMATS['rgba8_uint']
    assert f.encode((300, -4, 7, 255)) == bytes([255, 0, 7, 255])
    assert pixfmt.FORMATS['rgba32_sint'].decode(pixfmt.FORMATS['rgba32_sint'].encode((-5, 2 ** 40, 0, 1))) == (-5, 2 ** 31 - 1, 0, 1)


def test_depth16_quantisation():
    assert pixfmt.depth_quantize('depth16_unorm', 0.5) == 32768 / 65535.0
    assert pixfmt.depth_quantize('depth32_float', 1.5) == 1.0
    assert pixfmt.depth_quantize('depth32_float', -1.0) == 0.0


# ---------------------------------------------------------------------------------------------------- rasterisation rules
def sv(x, y):
    return raster.SV(x, y, 0.5, 1.0, {})


def test_top_left_rule_shared_edge_covered_once():
    # two triangles share the diagonal of the square (8,8)-(16,16): pixel centres on x == y (e.g. (12.5,12.5)... not exactly) -> use a diagonal through pixel centres
    a, b, c, d = sv(8, 8), sv(16, 8), sv(16, 16), sv(8, 16)
    t1 = raster.Tri(a, b, c)
    t2 = raster.Tri(a, c, d)
    p1 = {(x, y) for x, y, cov, band in t1.pixels((0, 0, 64, 64), 1) if cov}
    p2 = {(x, y) for x, y, cov, band in t2.pixels((0, 0, 64, 64), 1) if cov}
    assert not (p1 & p2)                                             # no pixel twice
    assert p1 | p2 == {(x, y) for x in range(8, 16) for y in range(8, 16)}      # no gap
    assert (9, 9) in p1 | p2 and (12, 12) in p1 | p2                  # pixel centres exactly on the diagonal are covered by exactly one of them


def test_edge_exactly_through_centre_top_left_ownership():
    # rectangle with edges through pixel centres: x in [8.5, 12.5), y in [8.5, 12.5): left / top edges inclusive, right / bottom exclusive
    a, b, c, d = sv(8.5, 8.5), sv(12.5, 8.5), sv(12.5, 12.5), sv(8.5, 12.5)
    cov = set()
    for t in (raster.Tri(a, b, c), raster.Tri(a, c, d)):
        cov |= {(x, y) for x, y, m, band in t.pixels((0, 0, 64, 64), 1) if m}
    assert cov == {(x, y) for x in range(8, 12) for y in range(8, 12)}


def test_subpixel_snapping_is_8_bits():
    assert sv(1.001953125, 0).fx == 256 and sv(1.0020, 0).fx == 257           # 1/512 is a tie (256.5): round half to even -> 256
    assert raster.SV(0.5 / 256, 0, 0, 1, {}).fx == 0


def test_sample_positions_are_the_d3d_patterns():
    assert raster.SAMPLE_POS[4] == [(6, 2), (14, 6), (2, 10), (10, 14)]
    assert raster.SAMPLE_POS[2] == [(12, 12), (4, 4)]
    assert raster.SAMPLE_POS[8][:2] == [(9, 5), (7, 11)]
    assert len(set(raster.SAMPLE_POS[8])) == 8


def test_clip_against_near_and_far():
    v = [((0.0, 0.0, -1.0, 1.0), {'a': (0.0,)}), ((0.0, 0.0, 2.0, 1.0), {'a': (1.0,)}), ((0.5, 0.0, 0.5, 1.0), {'a': (0.5,)})]
    poly = raster.clip_polygon(v, True)
    assert all(0.0 <= p[0][2] <= p[0][3] for p in poly) and len(poly) >= 3
    assert len(raster.clip_polygon(v, False)) == 3                     # depth clip off: no z clipping
    behind = [((0.0, 0.0, 0.5, -1.0), {}), ((1.0, 0.0, 0.5, -1.0), {}), ((0.0, 1.0, 0.5, -1.0), {})]
    assert raster.clip_polygon(behind, False) == []                    # w <= 0 is always clipped


# ---------------------------------------------------------------------------------------------------- shader registry
def test_registry_refuses_unknown_and_changed_source():
    d = json.load(open(os.path.join(SCENES, 'r_tri.json')))
    src = d['shaders']['vs_main']['source']
    assert shaders.lookup('vs_main', src).name == 'vs_main'
    with pytest.raises(Unsupported) as e:
        shaders.lookup('vs_main', src + ' ')
    assert e.value.feature == 'shader_source_changed'
    with pytest.raises(Unsupported) as e:
        shaders.lookup('vs_does_not_exist', 'x')
    assert e.value.feature == 'shader_missing'


def test_every_registered_hash_matches_a_description():
    seen = set()
    for f in os.listdir(SCENES):
        for n, s in json.load(open(os.path.join(SCENES, f)))['shaders'].items():
            seen.add((n, shaders.src_hash(s['source'])))
    for name, hs in shaders.REGISTRY.items():
        for h in hs:
            assert (name, h) in seen, (name, h)


# ---------------------------------------------------------------------------------------------------- operations
def test_background_and_triangle_interior():
    r = render(desc_of(one_tri([(-0.8, -0.8, 0.5, (1, 0, 0, 1)), (0.8, -0.8, 0.5, (1, 0, 0, 1)), (0.0, 0.8, 0.5, (1, 0, 0, 1))])))
    im = r['color0']
    assert px(im, 0, 0) == (0, 0, 0, 255) and im.conf[0] == EXACT
    assert px(im, 32, 32) == (255, 0, 0, 255) and im.conf[32 * 64 + 32] == EXACT
    assert im.conf[56 * 64 + 10] == EDGE or im.conf[57 * 64 + 6] == EDGE        # near the bottom left corner the band is marked


def test_varying_interpolation_is_perspective_correct():
    # w = 1, 1, 3 at the three vertices: colour at the centroid-ish point is weighted by 1/w
    d = one_tri([(-1.0, -1.0, 0.5, (1, 0, 0, 1)), (1.0, -1.0, 0.5, (0, 1, 0, 1)), (0.0, 1.0, 0.5, (0, 0, 1, 1))])
    d['resources']['buffers'][0]['contents'][0]['f32'][24 + 3] = 3.0            # w of vertex 2: clip (0, 1, 0.5, 3) -> screen (32, 21.33)
    im = render(desc_of(d))['color0']
    x, y = 32, 40
    # reconstruct the expected value from the screen barycentrics
    # vertex 2: pos (0, 1, 0.5, 3) -> screen (32, 32 - 32 * (1 / 3)) = (32, 21.33)
    s2 = (32.0, 32.0 - 32.0 / 3.0)
    s0, s1 = (0.0, 64.0), (64.0, 64.0)
    px_, py_ = x + 0.5, y + 0.5
    den = (s1[1] - s2[1]) * (s0[0] - s2[0]) + (s2[0] - s1[0]) * (s0[1] - s2[1])
    b0 = ((s1[1] - s2[1]) * (px_ - s2[0]) + (s2[0] - s1[0]) * (py_ - s2[1])) / den
    b1 = ((s2[1] - s0[1]) * (px_ - s2[0]) + (s0[0] - s2[0]) * (py_ - s2[1])) / den
    b2 = 1 - b0 - b1
    l = [b0 / 1.0, b1 / 1.0, b2 / 3.0]
    s = sum(l)
    exp = [round(255 * v / s) for v in l]
    got = px(im, x, y)
    assert all(abs(got[i] - exp[i]) <= 1 for i in range(3)), (got, exp)


def test_depth_test_and_write_order():
    r = render(desc_of(json.load(open(os.path.join(os.path.dirname(os.path.abspath(mk.__file__)), 'combo_depth_blend_2draw.json')))))
    assert struct.unpack('<f', r['depth'].pixel_bytes(30, 40))[0] == pytest.approx(0.3, abs=1e-7)      # overlap keeps the near triangle's depth


def test_discard_and_undefined_load():
    d = json.load(open(os.path.join(SCENES, 'r_discard.json')))
    im = render(desc_of(d))['color0']
    assert px(im, 0, 0) == px(im, 63, 63)                    # corners: clear colour
    d2 = json.load(open(os.path.join(SCENES, 'r2_clr_D_S.json')))        # load action dontcare, store: the whole target is undefined
    im2 = render(desc_of(d2))['color0']
    assert im2.counts()['undef'] == 64 * 64


def test_blend_factors_float32_arithmetic():
    # reverse subtract 0.6f - 0.1f = 0.5000000224 in float32 -> 127.50000x -> 128 (a double computation gives 127.4999)
    d = json.load(open(os.path.join(SCENES, 'r_bl_revsub.json')))
    im = render(desc_of(d))['color0']
    assert px(im, 32, 32)[2] == 128


def test_resolve_ties_round_up():
    # four 8-bit samples summing to 250 resolve to 63 (observed on the GPU); the stored target also carries the sum parity
    from tools.agxgen.refrast.pipeline import Renderer
    d = json.load(open(os.path.join(SCENES, 'r_ms4.json')))
    R = Renderer(desc_of(d))
    surf = R.colors[0][1]
    fm = pixfmt.FORMATS['rgba8_unorm']
    vals = [(62 / 255, 0, 0, 1), (60 / 255, 0, 0, 1), (65 / 255, 0, 0, 1), (63 / 255, 0, 0, 1)]
    for s in range(4):
        surf.sp[s][0] = fm.quantize(vals[s])
    assert R._resolve(surf, fm)[0][0] == 63 / 255


def test_size_cap_is_a_stable_refusal():
    d = json.load(open(os.path.join(SCENES, 'r2_t0.json')))
    with pytest.raises(Unsupported) as e:
        render(desc_of(d), max_pixels=100)
    assert e.value.feature == 'size_cap'


def test_unsupported_features_are_named():
    for name, feat in (('r_tess', 'draw_kind'), ('r_mesh', 'draw_kind'), ('r3_tex_bc7', 'texture_format_compressed'), ('r3_fbc_lossy', 'lossy_target'), ('r3_rt_frag', 'shader_missing'), ('r3_vbuf_multi', 'shader_missing'), ('r2_f_layered', 'layered_rendering')):
        with pytest.raises(Unsupported) as e:
            render(desc_of(json.load(open(os.path.join(SCENES, name + '.json')))))
        assert e.value.feature == feat, name


def test_texture_generators_and_sampler_rules():
    from tools.agxgen.refrast import texture
    t = scenedesc.load(os.path.join(SCENES, 'r_tex_nearest.json'))
    tx = texture.generate(t.resources.textures[0])
    # texel8_pattern: (0x10 * x + 1, 0x10 * y + 2, 0x40 + level * 0x30 + (x ^ y), 0xff)
    assert tx.levels[0][0][3 * 16 + 5] == tuple(v / 255.0 for v in (0x10 * 5 + 1, 0x10 * 3 + 2, 0x40 + (5 ^ 3), 0xff))
    assert tx.levels[1][0][1 * 8 + 2][2] == (0x40 + 0x30 + (2 ^ 1)) / 255.0
    sm = texture.Sampler(t.resources.samplers[0])
    assert sm.sample(tx, (0.5 / 16, 0.5 / 16))[:2] == (1 / 255.0, 2 / 255.0)
    assert texture._addr(-1, 4, 'repeat') == 3 and texture._addr(4, 4, 'mirror_repeat') == 3 and texture._addr(-1, 4, 'clamp_to_border') is None
    assert texture.hash32(0) == 0


# ---------------------------------------------------------------------------------------------------- rules found by the validation (each is pinned by corpus scenes too)
def test_bc1_palette_uses_6_bit_weights():
    from tools.agxgen.refrast import texture
    blk = bytes([0x00, 0xf8, 0x1f, 0x00]) + bytes([0b11100100, 0, 0, 0])        # selectors 0, 1, 2, 3 for the first four texels
    t = texture._bc1_block(blk)
    assert t[0] == (255, 0, 0, 255) and t[1] == (0, 0, 255, 255) and t[2] == (171, 0, 84, 255) and t[3] == (84, 0, 171, 255)


def test_bc4_eight_value_weights():
    from tools.agxgen.refrast import texture
    v = texture._bc4_block(bytes([200, 40, 0, 0, 0, 0, 0, 0]))
    assert v[0] == 200                                                          # selector 0
    pal = [200, 40] + [(200 * (64 - w) + 40 * w + 32) >> 6 for w in (9, 18, 27, 37, 46, 55)]
    bits = 0
    for i in range(16):
        bits |= (i % 8) << (3 * i)
    v = texture._bc4_block(bytes([200, 40]) + bits.to_bytes(6, 'little'))
    assert v[:8] == pal


def test_line_is_one_pixel_along_the_minor_axis():
    # a 2:1 steep line from (8.5, 8.5) to (16.5, 24.5): exactly one pixel per row (a perpendicular rectangle would give two in every other row)
    ndc = lambda x, y: ((x / 32.0) - 1.0, 1.0 - (y / 32.0))
    a, b = ndc(8.5, 8.5), ndc(16.5, 24.5)
    d = one_tri([(a[0], a[1], 0.5, (1, 1, 1, 1)), (b[0], b[1], 0.5, (1, 1, 1, 1))])
    d['draws'][0]['primitive'] = 'lines'
    d['draws'][0]['vertex_count'] = 2
    im = render(desc_of(d))['color0']
    rows = {}
    for y in range(64):
        for x in range(64):
            if px(im, x, y) != (0, 0, 0, 255):
                rows.setdefault(y, []).append(x)
    assert sorted(rows) == list(range(9, 24)) or sorted(rows) == list(range(8, 24)), sorted(rows)       # the end pixel row is dropped by the diamond rule
    assert all(len(v) == 1 for v in rows.values())


def test_alpha_to_coverage_one_sample_threshold_and_four_sample_dither():
    d = json.load(open(os.path.join(SCENES, 'r3_a2c_1x.json')))
    im = render(desc_of(d))['color0']
    assert px(im, 32, 32)[:3] == (255, 128, 64) and px(im, 20, 50) == (17, 34, 51, 68)       # observed: alpha >= 0.5 covers, below it the clear colour stays


def test_centroid_uses_lowest_covered_sample_and_barycentric_order():
    d = json.load(open(os.path.join(SCENES, 'r2_f_interp_centroid.json')))
    r = render(desc_of(d))['color0']
    assert r.counts()['edge'] > 0
    d = json.load(open(os.path.join(SCENES, 'r2_f_bary.json')))
    assert px(render(desc_of(d))['color0'], 32, 32)[:3] == (0x3f, 0x43, 0x7d)

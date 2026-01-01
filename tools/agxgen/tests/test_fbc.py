# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""fbc.py: the framebuffer codec copied from agxfb.py: round trip on the corpus-3 colour targets and the driver's pre-fill."""
import json
import os

import pytest

import fbc
import scenecache
import scenedesc
from corpus import needs_data, scene3

HERE = os.path.dirname(os.path.abspath(__file__))
MTL = scenedesc.FORMATS


def _targets():
    out = []
    root = os.path.join(os.path.dirname(HERE), 'scenes')
    for fn in sorted(os.listdir(root)):
        if not fn.endswith('.json'):
            continue
        d = json.load(open(os.path.join(root, fn)))
        col = d['targets']['color']
        if len(col) == 1 and col[0]['samples'] == 1 and col[0]['format'] in ('rgba8_unorm', 'bgra8_unorm', 'rgba16_float', 'r32_float', 'rg8_unorm', 'r8_unorm') \
                and col[0]['width'] * col[0]['height'] <= 128 * 128 and col[0]['width'] >= 16 and col[0]['height'] >= 16 and col[0]['texture']['mip_levels'] == 1 \
                and col[0]['texture']['type'] == '2d' and d['draws'] is not None and col[0]['level'] == 0:
            out.append((d['name'], col[0]['format'], col[0]['width'], col[0]['height']))
    return out


@needs_data
@pytest.mark.parametrize('name,fmt,w,h', _targets())
def test_round_trip_of_a_captured_colour_target(name, fmt, w, h):
    s = scene3(name)
    a = [x for x in s.allocs if x.role == 'RT0']
    if not a or s.read_after(a[0].gpu, a[0].size) is None:
        pytest.skip('no render target dump')
    post = s.read_after(a[0].gpu, a[0].size)
    code = MTL[fmt]
    img, L = fbc.decode(post, w, h, code)
    st = fbc.encode(img, w, h, code)
    assert fbc.decode(st, w, h, code)[0] == img                 # the re-encoded storage decodes to the same picture (solid / raw records)


@needs_data
def test_prefill_is_the_before_pass_image_of_r2_t0():
    s = scene3('r2_t0')
    a = [x for x in s.allocs if x.role == 'RT0'][0]
    pre = s.read(a.gpu, a.size)
    d, t = fbc.prefill(64, 64, 70)
    assert pre[:len(d) + len(t)] == d + t and not any(pre[len(d) + len(t):])


@needs_data
def test_replace_colour_predicts_the_other_scene_at_pixel_level():
    """r2_t0 and r_tri draw the same triangle over another clear colour: swapping the background of the r2_t0 image gives the r_tri image pixel for pixel
    (the GPU's compressed edge records differ in bytes: only solid and raw records are written back)"""
    def rt(n):
        s = scene3(n)
        a = [x for x in s.allocs if x.role == 'RT0'][0]
        return s.read_after(a.gpu, a.size)
    p0, p1 = rt('r2_t0'), rt('r_tri')
    swapped = fbc.replace_colour(p0, 64, 64, 70, bytes([17, 34, 51, 68]), bytes([0, 0, 0, 255]))
    assert fbc.decode(swapped, 64, 64, 70)[0] == fbc.decode(p1, 64, 64, 70)[0]
    assert swapped != p1                                         # bytes differ at the compressed subtiles

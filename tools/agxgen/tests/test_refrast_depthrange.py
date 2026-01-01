# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Depth range in float32 (task m5c, depthfail-report.md section 3): with a viewport depth range 0.25..0.75 the vertex depths 0.4f and 0.7f land exactly halfway between two float32
values; the device gives ONE constant (round to nearest even: 0x3ee66666 / 0x3f19999a), the reference used to interpolate in double and break the tie per pixel (0x3ee66667 / 0x3f199999)."""
import collections
import os
import struct
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import scenedesc                       # noqa: E402
from tools.agxgen.m4b import make                        # noqa: E402
from tools.agxgen.refrast import render                  # noqa: E402
from tools.agxgen.refrast.raster import to_screen        # noqa: E402
from tools.agxgen.refrast.pipeline import f32            # noqa: E402


class VP:
    x = y = 0.0
    w = h = 64.0
    znear, zfar = 0.25, 0.75


def test_to_screen_depth_is_a_float32_with_ties_to_even():
    z04, z07 = f32(0.4), f32(0.7)
    assert struct.pack('<f', to_screen((0.0, 0.0, z04, 1.0), {}, VP).z).hex() == '6666e63e'          # 0x3ee66666
    assert struct.pack('<f', to_screen((0.0, 0.0, z07, 1.0), {}, VP).z).hex() == '9a99193f'          # 0x3f19999a
    # an ordinary value is still the nearest float32 of the double result
    z = f32(0.3)
    assert to_screen((0.0, 0.0, z, 1.0), {}, VP).z == f32(0.25 + 0.5 * z)


def test_g09_has_no_one_ulp_neighbour_values():
    img = render(scenedesc.from_dict(make.description('g09_depthonly_96x80_three_draws')))['depth']
    words = collections.Counter(struct.unpack('<I', b)[0] for b in (img.pixel_bytes(x, y) for y in range(img.height) for x in range(img.width)))
    assert 0x3ee66667 not in words and 0x3f199999 not in words
    assert words[0x3ee66666] > 0 and words[0x3f19999a] > 0
    # exact-class pixels carry only the constants of the three draws
    m = img.mask_bytes()
    ex = collections.Counter(struct.unpack('<I', img.pixel_bytes(x, y))[0] for y in range(img.height) for x in range(img.width) if m[y * img.width + x] == 0)
    assert len(ex) <= 4, ex

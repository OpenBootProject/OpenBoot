# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GENMIPS (AGX_GG_GENMIPS, win/gpu/agxumd/genmips/genmips_box_cs.hlsl): the box-filter kernel of the UMD's D3D11 GenerateMips.  It must compile with agx3c as an ordinary compute shader (t0 = texture
element 0, u0 = image element 1, b0 = slot 3, numthreads 8 8 1, texture + image descriptor pairs), the embedded header must be the dxc output of the source, and the tap arithmetic of the source
(a bilinear tap at (x + 0.5) * src / dst - 0.5 on clamped Loads) must be the 2 x 2 box for a source of twice the size.  Needs AGX3CC and dxc (DXC); the arithmetic test needs neither."""
import math
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
UMD = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd')
SRC = os.path.join(UMD, 'genmips', 'genmips_box_cs.hlsl')
HDR = os.path.join(UMD, 'agxumd_genmips_cs.h')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6t2-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
need_tools = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def dxil(d):
    out = os.path.join(d, 'k.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', '-Od', SRC, '-Fo', out], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return out


@need_tools
def test_the_embedded_header_is_the_dxc_output_of_the_source():
    with tempfile.TemporaryDirectory() as d:
        want = open(dxil(d), 'rb').read()
    got = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', open(HDR).read().split('= {', 1)[1]))
    assert got == want


@need_tools
@pytest.mark.parametrize('gg', ['0x607f93d3d', '0x1607f93d3d'])
def test_the_kernel_compiles_with_the_texture_and_image_slots(gg):
    with tempfile.TemporaryDirectory() as d:
        r = subprocess.run([AGX3CC, '--stage', 'cs', '--compact-slots', '--gg', gg, '-o', d, '--name', 'box', dxil(d)], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr
        out = r.stdout
    assert 'local_size 8 8 1' in out
    assert 'binding cls 3 space 0 reg 0 slot 0' in out          # t0: texture element 0
    assert 'binding cls 4 space 0 reg 0 slot 1' in out          # u0: image element 1 (Apple's cs_box pair: texture(0) read, texture(1) write)
    assert 'binding cls 2 space 0 reg 0 slot 3' in out          # b0


def tap(src, sw, dw, x):
    """the kernel's coordinates along one axis: (index a, index b, weight of b) for destination texel x"""
    pos = (x + 0.5) * sw / dw - 0.5
    fl = math.floor(pos)
    return max(0, min(sw - 1, int(fl))), max(0, min(sw - 1, int(fl) + 1)), pos - fl


@pytest.mark.parametrize('sw', [2, 4, 32, 64, 1024])
def test_a_source_of_twice_the_size_is_the_two_by_two_box(sw):
    for x in range(sw // 2):
        a, b, f = tap(None, sw, sw // 2, x)
        assert (a, b, f) == (2 * x, 2 * x + 1, 0.5)


def test_an_odd_source_is_apples_linear_tap_and_stays_inside_the_level():
    for sw, dw in ((48, 24), (40, 20), (24, 12), (5, 2), (3, 1), (1, 1), (6, 3), (7, 3)):
        for x in range(dw):
            a, b, f = tap(None, sw, dw, x)
            assert 0 <= a < sw and 0 <= b < sw and 0.0 <= f < 1.0

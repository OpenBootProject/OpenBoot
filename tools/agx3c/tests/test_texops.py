# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""TEXOPS (AGX3C_GG_TEXOPS = 1 << 35): pixel-shader size queries read the texture state (load_ubo of AGX3_PS_TSTATE_UBO -> the device load U0/8 + 32 * t + 4 * word), gather with a constant offset in
a pixel program (the oracle rows capg/tests/capg_rows_texops.tsv taught the native texture encoder its templates), gather4_po register offsets (a coordinate shift, no offset left on the gather), cube
SampleCmp / SampleCmpLevelZero (Apple: reference copied to U<w+2>, face pack in U<w+3>, op15581 control 0x2c10 / 0x2d10; tests/data/texops/oracle/*.dis).  With the bit clear every shader here is refused as
in package 187.  Needs AGX3CC and dxc (DXC); SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'texops')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-texops-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
BASE = 0x3400d3d
TEXOPS = 1 << 35
SHADERS = ['rinfo2d', 'rinfo3d', 'rinfoca', 'sinfo', 'gpo', 'goff', 'ccube']


def compile_ps(name, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def ops(lines, op):
    return [[x.strip() for x in ln.split(None, 1)[1].split(',')] for ln in lines if ln.startswith('op%d ' % op)]


@pytest.mark.parametrize('name', SHADERS)
def test_refused_without_the_bit_compiled_with_it(name):
    rc, out, lines = compile_ps(name, BASE | TEXOPS)
    assert rc == 0, out
    assert 'code_size' in out and lines


def tstate_loads(lines):
    """byte offsets of the 32-bit device loads from the texture-state array pair U0/8"""
    return sorted(int(a[7][1:], 16) for a in ops(lines, 13555) if a[3] == 'U0/8')


def test_size_query_reads_words_0_1_5_of_its_texture():
    _, _, lines = compile_ps('rinfo2d', BASE | TEXOPS)      # t1, the only declared texture: the dense state array (TSDENSE, unconditional since GGRETIRE7) puts it at rank 0 = +0x0; 2-D needs no depth word
    assert tstate_loads(lines) == [0x0, 0x4, 0x14]
    assert not any(re.match(r'op(15677|15581|15693|16445) ', ln) for ln in lines)


def test_size_query_3d_reads_the_depth_word():
    _, _, lines = compile_ps('rinfo3d', BASE | TEXOPS)
    assert tstate_loads(lines) == [0x0, 0x4, 0xc, 0x14]


def test_sample_count_reads_type_and_sample_code():
    _, _, lines = compile_ps('sinfo', BASE | TEXOPS)
    assert {0x0, 0x4} <= set(tstate_loads(lines))


def test_gather_po_shifts_the_coordinate_and_drops_the_offset():
    _, _, lines = compile_ps('gpo', BASE | TEXOPS)
    g = ops(lines, 15677)
    assert len(g) == 1 and g[0][2] == '#0x1e824' and g[0][4] == '#0x0'
    assert tstate_loads(lines) == [0x0, 0x4, 0x14]


def oracle(name, op):
    return ops([ln.split(None, 2)[2].split(';')[0].strip() for ln in open(os.path.join(DATA, 'oracle', name + '.dis')) if re.match(r'^[0-9a-f]{4}\s+\d+\s+op', ln)], op)


def test_pixel_gather_offset_is_apples_form():
    _, _, lines = compile_ps('goff', BASE | TEXOPS)
    g, a = ops(lines, 15677), oracle('g_off11', 15677)
    assert len(g) == 1 and len(a) == 1
    assert (g[0][2], g[0][4], g[0][-2].split('/')[1]) == (a[0][2], a[0][4], a[0][-2].split('/')[1]) == ('#0x1e825', '#0x11', '8')


def test_cube_compare_level_zero_is_apples_sequence():
    _, _, lines = compile_ps('ccube', BASE | TEXOPS)
    for op in (15581, 14741):
        g, a = ops(lines, op), oracle('cube_cmp_lz', op)
        assert len(g) == len(a) == 1
        assert g[0][2:4] == a[0][2:4] if op == 15581 else g[0][3] == a[0][3] == '#0xa'
    w = int(re.match(r'U(\d+)/16', ops(lines, 15581)[0][-2]).group(1))
    assert ['U%d/4' % (w + 2)] == [x[0] for x in ops(lines, 612) if x[0] == 'U%d/4' % (w + 2)]     # the reference, as Apple's `copy U2/4`
    assert ops(lines, 14741)[0][0] == 'U%d/4' % (w + 3)

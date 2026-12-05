# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""TEXFORMS2 (bits TEXFORMS2 TXFOFFS BIASX LODQ GRADWIN TSDENSE, TEXFORMS2.md): the 8 vkd3d texture-form cases of the D3D11 corpus (CORPUS-TRIAGE 2.4).  Every form here is refused with the bit clear (the same text as
before) and compiled with it; the instruction words are Apple's (M1 oracle rows tools/agx3c/capg/tests/capg_rows_texforms2.tsv, TEXFORMS2-DECODE-data/dis/*.dis).  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'texforms2')
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-texforms2-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
BASE = 0x44000f01d01e00      # AGX_GG_DEFAULT of trunk 79e9230cf (package 207); bits by NAME below (hazard 68)


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit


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


# (shader, bit, the instruction, its control word, window)
FORMS = [
    ('goffz', 'TEXFORMS2', 15677, '#0x11e825', 'U0/8'),
    ('ldoff', 'TXFOFFS', 16445, None, None),
    ('b3d', 'BIASX', 15677, '#0x21e98c', 'U0/16'),
    ('b3dk', 'BIASX', 15677, '#0x21e88c', 'U0/16'),
    ('bcube', 'BIASX', 15677, '#0x21e990', 'U0/16'),
    ('lodc', 'LODQ', 15581, '#0x1000000002804', 'U0/8'),
    ('lod3d', 'LODQ', 15581, '#0x100000000280c', 'U0/16'),
    ('lodcube', 'LODQ', 15581, '#0x1000000002810', 'U0/16'),
    ('gradcb', 'GRADWIN', 15677, '#0x21ea84', 'U8/32'),
]


@pytest.mark.parametrize('name,b,op,ctl,win', FORMS)
def test_refused_without_the_bit_compiled_with_it(name, b, op, ctl, win):
    rc0, out0, _ = compile_ps(name, BASE)
    assert rc0 != 0 and 'unsupported' in out0, out0
    rc, out, lines = compile_ps(name, BASE | bit(b))
    assert rc == 0, out
    t = ops(lines, op)
    assert t
    if ctl:
        assert t[-1][2] == ctl and t[-1][-2] == win


def test_constant_bias_is_bias_times_64_in_operand_3():
    _, _, lines = compile_ps('b3dk', BASE | bit('BIASX'))
    assert ops(lines, 15677)[0][3] == '#0xa0'                      # oracle b3d_k: 2.5 * 64


def test_cube_bias_is_the_face_and_bias_half_pack():
    _, _, lines = compile_ps('bcube', BASE | bit('BIASX'))
    assert [x[3] for x in ops(lines, 14745)] == ['#0x2040a']        # oracle bcube_v: op14745 face | bias half


def test_unclamped_lod_is_its_own_instruction():
    _, _, lines = compile_ps('lod2d', BASE | bit('LODQ'))
    assert [x[2] for x in ops(lines, 15581)] == ['#0x1000000002804', '#0x1000000004804']


def test_load_offset_is_an_added_coordinate():
    _, _, lines = compile_ps('ldoff', BASE | bit('TXFOFFS'))
    assert len(ops(lines, 16445)) == 1 and not any('offset' in ln for ln in lines)


def test_state_words_of_t1_alone_are_element_0():
    def offs(gg):
        _, _, lines = compile_ps('tsdense', gg)
        return sorted(int(a[7][1:], 16) for a in ops(lines, 13555) if a[3] == 'U0/8')
    assert offs(BASE) == [0x20, 0x24, 0x34]                       # the D3D register 1 reads element 1 of a one-element array
    assert offs(BASE | bit('TSDENSE')) == [0x0, 0x4, 0x14]        # the dense rank: element 0


def test_load_offset_is_added_before_the_bounds_test():
    """texture-load-offset on hardware (tf2b): the pixel front end's Load bounds test (TEXFIX) saw the coordinate WITHOUT the offset (offset (-2, 0) at x = 3 read 0): the add must come first"""
    def seq(gg):
        rc, out, lines = compile_ps('ldneg', gg)
        assert rc == 0, out
        return [ln.split()[0] for ln in lines if ln.startswith('op')]
    on, off = seq(BASE | bit('TXFOFFS')), seq(BASE | bit('TXFOFFS'))
    plain = [ln for ln in compile_ps('ldnone', BASE)[2] if ln.startswith('op')]
    withoff = [ln for ln in compile_ps('ldneg', BASE | bit('TXFOFFS'))[2] if ln.startswith('op')]
    add = [i for i, ln in enumerate(withoff) if ln.startswith('op12591 ')]
    cmp_ = [i for i, ln in enumerate(withoff) if ln.startswith('op12297 ')]
    assert len(withoff) == len(plain) + 1 and add and cmp_ and add[0] < cmp_[0]

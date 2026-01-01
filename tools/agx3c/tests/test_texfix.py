# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""TEXFIX (AGX3C_GG_TEXFIX = 1 << 39): Wine test_texture's pixel shaders (tests/data/texfix/*.dxil: the DXBC arrays of d3d11.c through dxilconv's ConvertInDriver, conv.sh) against Apple's G17X code of
the same HLSL (tests/data/texfix/oracle/*.dis, the oracle's HLSL route; bvary.dis = capg/oracle-texfix/bvary.metal, a per-pixel SampleBias):
  * SampleBias with a register bias: Apple's per-pixel form op15677 control 0x21e984 over a /16 window whose word 3 is pack(f16(bias), #0x102); the old form (op15693 0x21e884, half operand U<w+3>/2)
    read the LOW half of that pack, so the bias was lost (Wine rows 44-51);
  * with TEXOPS: Load reads 0 outside the view (a level >= levels, a coordinate >= the level size; the select after op16445), the 2-D array layer is clamp(round_ne(z), 0, layers - 1) from state word 3.
With the bit clear every listing equals the one without it.  Needs AGX3CC (native compiler); SKIPs without it."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'texfix')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-texfix-build/native/agx3cc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc (native compiler) not available')
BASE = 0x3f93d3d
TEXOPS = 1 << 35
TEXFIX = 1 << 39
SHADERS = ['ps_ld', 'ps_ld_sint8', 'ps_ld_uint8', 'ps_sample', 'ps_sample_b', 'ps_sample_l', 'ps_sample_2d_array']


def compile_ps(name, gg):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', name, os.path.join(DATA, name + '.dxil')], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    code = os.path.join(d, name + '.code.bin')
    return (r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else [],
            open(code, 'rb').read() if r.returncode == 0 and os.path.exists(code) else b'')


def ops(lines, op):
    return [[x.strip() for x in ln.split(None, 1)[1].split(',')] for ln in lines if ln.startswith('op%d ' % op)]


def oracle(name, op):
    """operand lists of `op` in program 1 (the fragment function) of the oracle listing"""
    out, prog = [], None
    for ln in open(os.path.join(DATA, 'oracle', name + '.dis')):
        if ln.startswith('== program'):
            prog = int(ln.split()[2])
            continue
        m = re.match(r'^[0-9a-f]{4}\s+\d+\s+op(\d+)\s+([^;]*)', ln)
        if prog == 1 and m and int(m.group(1)) == op:
            out.append([x.strip() for x in m.group(2).split(',')])
    return out


@pytest.mark.parametrize('name', SHADERS)
@pytest.mark.parametrize('gg', [BASE, BASE | TEXOPS])
def test_without_the_bit_nothing_changes_and_with_it_everything_compiles(name, gg):
    rc0, out0, l0, c0 = compile_ps(name, gg)
    rc1, out1, l1, c1 = compile_ps(name, gg | TEXFIX)
    if name in ('ps_sample', 'ps_sample_l'):          # no bias, no Load, no array: TEXFIX does not touch them
        assert (rc0, l0, c0) == (rc1, l1, c1)
    if gg & TEXOPS:
        assert rc1 == 0, out1


def test_register_bias_takes_apples_per_pixel_form():
    rc, out, lines, _ = compile_ps('ps_sample_b', BASE | TEXFIX)
    assert rc == 0, out
    assert not ops(lines, 15693)
    s = ops(lines, 15677)
    assert len(s) == 1 and s[0][2] == '#0x21e984' and s[0][-2] == 'U0/16'
    a = oracle('bvary', 15677)
    assert a and all(x[2] == '#0x21e984' and x[-2].endswith('/16') for x in a)               # Apple: the same control and window for every per-pixel bias
    p = ops(lines, 14741)
    assert len(p) == 1 and p[0][0] == 'U3/4' and p[0][3] == '#0x102'                         # word 3 of the window = pack(f16(bias), #0x102), as Apple's U3 / U7 / U11
    assert all(x[3] == '#0x102' for x in oracle('bvary', 14741))
    assert ops(lines, 1038)                                                                   # the f32 -> f16 conversion of the bias


def test_load_reads_zero_outside_the_view():
    rc, out, lines, _ = compile_ps('ps_ld', BASE | TEXOPS | TEXFIX)
    assert rc == 0, out
    ld = ops(lines, 16445)
    assert len(ld) == 1 and ld[0][2] == oracle('ps_ld', 16445)[0][2] == '#0x80000001ea04'       # Apple's Load at a register level
    assert [x[3] for x in ops(lines, 14741)] == ['#0x103'] == [x[3] for x in oracle('ps_ld', 14741)]
    i = next(k for k, ln in enumerate(lines) if ln.startswith('op16445 '))
    sel = [ln for ln in lines[i + 1:] if ln.startswith('op12290 ')]
    assert len(sel) >= 4                                                                      # one select per channel after the fetch


def test_array_layer_is_clamped_to_the_view_from_state_word_3():
    rc, out, lines, _ = compile_ps('ps_sample_2d_array', BASE | TEXOPS | TEXFIX)
    assert rc == 0, out
    def tstate(ls):
        return sorted(int(a[7][1:], 16) for a in ops(ls, 13555) if a[3] == 'U0/8')
    assert 0xc in tstate(lines)                                                                # depth_m1 (the layers) of t0

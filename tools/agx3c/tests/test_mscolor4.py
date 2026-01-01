# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSCOLOR4 (MSCOLOR4.md): blending at multisample, from Apple's compiler on the M1 oracle (tests/data/mscolor4/oracle/*.dis, Metal blend states of a varying-source fragment function at rasterSampleCount 1 and 4).
Built behind bit 49 (BLENDAPL): the multisample blend that reads no destination channel (the plain 4x program with the source arithmetic).  The per-colour-group wrapper of a destination-reading blend is MSCOLOR5 (test_mscolor5.py); here its limits are named.  The oracle facts of the wrapper are pinned here as data.  Needs AGX3CC and dxc for the compile tests; the data tests need neither."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'mscolor4')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-mscolor5-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = 0x3f93d3d
BLENDAPL = 1 << 49
S4 = 4 << 24
need_cc = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
DST_READING = ('alpha', 'add', 'pre', 'sub', 'rsub', 'min', 'max', 'mul', 'bc', 'sat', 'inv', 'dstc')
NO_DST = ('oneonly', 'zero')


def compile_ps(flags, gg, *extra):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, 't_blv.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, 't_blv.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    cmd = [AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', 't_blv', '--pk-flags', hex(flags)] + list(extra) + [dx]
    r = subprocess.run(cmd, capture_output=True, text=True)
    lst = os.path.join(d, 't_blv.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def oracle(case):
    """the fragment program (program 1) of an oracle case as 'opN operands' lines"""
    out, prog = [], -1
    for ln in open(os.path.join(DATA, 'oracle', case + '.dis')):
        m = re.match(r'== program (\d+)', ln)
        if m:
            prog = int(m.group(1))
            continue
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ (op\d+ .*?)\s*;', ln)
        if prog == 1 and m:
            out.append(m.group(1).strip())
    return out


def ids(lines, *want):
    return [x.split()[0] for x in lines if not want or x.split()[0] in want]


def ops(lines, *want):
    return [x for x in lines if x.split()[0] in want]


def shape(line):
    op, rest = line.split(' ', 1)
    return op + ' ' + re.sub(r'#0x[0-9a-f]*(10|00|40|60)0*0*\b', '#W', re.sub(r'R\d+', 'R', rest))


@pytest.mark.parametrize('mode', DST_READING)
def test_the_four_sample_blend_is_a_group_wrapper_with_the_factors_hoisted(mode):
    a = oracle('v_%s_s4' % mode)
    one = oracle('v_%s_s1' % mode)
    assert ids(a).count('op14753') == 1 and ids(a).count('op14981') == 1                       # one coverage read, one split
    assert ids(a).count('op603') == ids(a).count('op482') == 7 and ids(a).count('op13973') == 8   # one scope + jump per group after the first, a coverage store per group
    first = ids(a).index('op603')
    for fac in (('op3248',) if mode == 'sat' else ('op1028', 'op3248')):                       # the factor arithmetic is not repeated in the groups (SRC_ALPHA_SAT's factor reads the destination alpha: its op1028 is per group)
        assert ids(a).count(fac) == ids(a[:first]).count(fac) == ids(one).count(fac), fac
    arith = {'op2212', 'op1020', 'op10605'} & set(ids(one)) or {'op3312'} & set(ids(one))      # the destination stage: the last ALU op of each channel (op3312 only when it is the only one: mul)
    assert arith and arith <= set(ids(a[first:]))                                              # the 1x destination stage is what each group repeats


@pytest.mark.parametrize('mode', NO_DST)
def test_a_blend_without_destination_read_has_no_group_wrapper(mode):
    a = oracle('v_%s_s4' % mode)
    assert not ops(a, 'op603', 'op482', 'op14753', 'op13001')
    assert ids(a).count('op13973') == (0 if mode == 'zero' else 1) and not ops(a, 'op13971')                               # the one coverage store (oneonly: the plain 4x program; zero: no colour at all is not asserted)


def test_wrapper_group_shape_is_the_one_sample_shape():
    a, one = oracle('v_alpha_s4'), oracle('v_alpha_s1')
    grp = a[a.index(ops(a, 'op603')[0]):]
    assert [shape(x) for x in ops(one, 'op10246')][0] in [shape(x) for x in ops(grp, 'op10246')]
    assert len(ops(a, 'op2212')) == 4 * 8 and len(ops(one, 'op2212')) == 4                     # 8 groups x 4 channels against one set at 1x


@need_cc
def test_bit_clear_keeps_the_multisample_blend_refusal():
    rc, out, _ = compile_ps(S4, BASE, '--blend', 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha')
    assert rc != 0 and 'MSCOLOR2' in out and 'MSCOLOR4' not in out
    rc, out, _ = compile_ps(S4, BASE, '--blend', 'add,src_alpha,zero,add,src_alpha,zero')
    assert rc != 0 and 'MSCOLOR2' in out


@need_cc
def test_destination_reading_blend_at_two_samples_names_the_wrapper_limits_with_the_bit():
    rc, out, _ = compile_ps(2 << 24, BASE | BLENDAPL, '--blend', 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha')      # MSCOLOR5 built the 4x wrapper; the oracle has no 2x one
    assert rc != 0 and 'MSCOLOR5' in out and 'wrapper' in out


@need_cc
def test_blend_without_destination_read_at_4x_is_the_oracle_program_with_the_bit():
    rc, out, lines = compile_ps(S4, BASE | BLENDAPL, '--blend', 'add,src_alpha,zero,add,src_alpha,zero')
    assert rc == 0, out
    a = oracle('x_srcz_s4')
    keep = ('op14981', 'op14764', 'op13973', 'op14763', 'op10246')
    assert ids(lines, *keep) == ids(a, *keep)
    assert [shape(x) for x in ops(lines, 'op13973', 'op14764', 'op14763')] == [shape(x) for x in ops(a, 'op13973', 'op14764', 'op14763')]
    assert not ops(lines, 'op12999', 'op13001', 'op603')                                       # no tile read, no scope
    rc, out, one = compile_ps(0, BASE | BLENDAPL, '--blend', 'add,src_alpha,zero,add,src_alpha,zero')
    assert rc == 0 and not ops(one, 'op14981', 'op13973')                                      # one sample: untouched by the bit

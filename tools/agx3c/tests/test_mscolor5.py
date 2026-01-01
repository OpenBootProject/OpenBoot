# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSCOLOR5 (MSCOLOR5.md): Apple's 4x blend that reads the destination, built behind bit 49 (BLENDAPL): eight colour groups, seven nested op603 / op482 scopes pushed #1, pops #2 #2 #2 #1,
the source terms computed once.  Oracle: tests/data/mscolor4/oracle/v_*_s4.dis (M1, Apple's compiler for G17X).  The instruction forms are byte-exact (capg_rows_mscolor5.tsv); the program as a whole is
not (our source stage and register numbers differ from Apple's), so the tests pin the structure.  Needs AGX3CC and dxc."""
import os
import re
import sys

import pytest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_mscolor4 import BASE, BLENDAPL, S4, compile_ps, ids, need_cc, oracle, ops  # noqa: E402

MODES = {
    'alpha': 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha', 'add': 'add,one,one,add,one,one', 'pre': 'add,one,inv_src_alpha,add,one,inv_src_alpha',
    'sub': 'subtract,src_alpha,one,subtract,one,one', 'rsub': 'reverse_subtract,src_alpha,one,reverse_subtract,one,one', 'min': 'min,one,one,min,one,one',
    'max': 'max,one,one,max,one,one', 'mul': 'add,dest_color,zero,add,dest_alpha,zero', 'bc': 'add,blend_factor,inv_blend_factor,add,src_alpha,inv_src_alpha',
    'sat': 'add,src_alpha_sat,one,add,one,one', 'inv': 'add,inv_src_alpha,src_alpha,add,inv_src_alpha,src_alpha', 'dstc': 'add,zero,src_color,add,zero,src_alpha',
}
WRAP = ('op14753', 'op13001', 'op17195', 'op454', 'op456', 'op603', 'op482', 'op13973', 'op10246', 'op14433', 'op11172', 'op597')


def build(mode):
    rc, out, lines = compile_ps(S4, BASE | BLENDAPL, '--blend', MODES[mode])
    assert rc == 0, out
    return lines


@need_cc
@pytest.mark.parametrize('mode', sorted(MODES))
def test_wrapper_has_the_oracles_scopes_pops_and_stores(mode):
    a, o = build(mode), oracle('v_%s_s4' % mode)
    for op in ('op14753', 'op603', 'op482', 'op13973', 'op13001', 'op17195', 'op454', 'op456', 'op597', 'op11172'):
        assert ids(a).count(op) == ids(o).count(op), (mode, op)
    pops = [x.split(', ')[-1] for x in ops(a, 'op597')]
    assert pops == ['#0x2', '#0x2', '#0x2', '#0x1']                                       # seven #1 scopes closed two at a time, the odd outermost one last
    assert all(x.endswith('#0x1') for x in ops(a, 'op603') if 'FLAG0' in x)
    assert ids(a).count('op14433') == ids(o).count('op14433') and ids(a).count('op10246') == ids(o).count('op10246')


@need_cc
@pytest.mark.parametrize('mode', sorted(MODES))
def test_skip_jumps_land_in_front_of_the_pop_that_closes_their_scope(mode):
    a = build(mode)
    # every op482 target label is defined, directly in front of an op597; scopes 1 / 2..3 / 4..5 / 6..7 share the labels of the last three pops and the first
    jumps = [re.search(r'@(\w+)', x).group(1) for x in ops(a, 'op482')]
    assert len(jumps) == 7 and len(set(jumps)) == 4
    counts = sorted(jumps.count(j) for j in set(jumps))
    assert counts == [1, 2, 2, 2]
    for j in set(jumps):
        k = [n for n, x in enumerate(a) if x == j + ':']
        assert k and a[k[0] + 1].startswith('op597'), j


@need_cc
@pytest.mark.parametrize('mode', sorted(MODES))
def test_the_destination_independent_arithmetic_is_not_repeated(mode):
    """the interpolation multiplies and the source-term / factor arithmetic exist as often as in Apple's program (once before the first group); the SRC_ALPHA_SAT factor reads the destination, so
    its op1028 is per group in both; bc: we read the blend constant with a load + op1028 where Apple's preamble has it in a uniform"""
    a, o = build(mode), oracle('v_%s_s4' % mode)
    for op in ('op3248', 'op3120') + (('op1028',) if mode != 'bc' else ()):
        assert ids(a).count(op) == ids(o).count(op), (mode, op)
    assert sum(ids(a).count(x) for x in ('op2212', 'op1020', 'op10605', 'op3312')) >= 8 * 3      # the destination stage is per group


@need_cc
def test_group_selectors_follow_the_split_halves():
    a = build('alpha')
    assert ids(a).count('op454') == 4 and ids(a).count('op17195') == 4            # byte 0 and byte 1 of each of the four halves (two groups each), the first group's mask included
    assert [x.split()[0] for x in a if x.startswith(('op14753', 'op13001'))][:2] == ['op14753', 'op13001']


@need_cc
def test_last_store_is_after_the_pops_with_the_released_pixel_order():
    a = build('alpha')
    tail = [x.split()[0] for x in a[-8:]]
    assert tail[-4:] == ['op456', 'op13973', 'op14763', 'op706'] or tail[-3:] == ['op456', 'op13973', 'op14763']
    assert [x.split()[0] for x in a].index('op597') < [x.split()[0] for x in a].index('op10246', [x.split()[0] for x in a].index('op597'))      # the last pack follows the pops


@need_cc
def test_bit_clear_still_refuses_and_one_sample_is_untouched():
    rc, out, _ = compile_ps(S4, BASE, '--blend', MODES['alpha'])
    assert rc != 0 and 'MSCOLOR2' in out
    rc0, out0, one = compile_ps(0, BASE, '--blend', MODES['alpha'])
    rc1, out1, one_bit = compile_ps(0, BASE | BLENDAPL, '--blend', MODES['alpha'])
    assert rc0 == rc1 == 0 and one == one_bit and not ops(one, 'op603', 'op13001')


@need_cc
def test_shapes_without_an_oracle_stay_refused_with_the_bit():
    rc, out, _ = compile_ps(2 << 24, BASE | BLENDAPL, '--blend', MODES['alpha'])
    assert rc != 0 and 'MSCOLOR5' in out


@need_cc
@pytest.mark.parametrize('mode', ['alpha', 'max', 'add'])
def test_first_group_selector_carries_the_oracles_flag_0x80000000(mode):
    """MSBLSEL0 (MSAADEC203): oracle v_*_s4 and capture g8_ms4_blend: the first op454 of the wrapper (the group-0 selector) has #0x80000000 in its second field, the later selectors #0x0.
    Hardware (hwtry-lane msblend, package 203): without it three of four samples of the first group are written (msblend 2 / 13); with it 13 / 13."""
    a = [x for x in build(mode) if x.startswith('op454')]
    o = [x for x in oracle('v_%s_s4' % ('alpha' if mode == 'alpha' else mode)) if x.startswith('op454')]
    assert len(a) == 4 and a[0].split(',')[1].strip() == '#0x80000000' and all(x.split(',')[1].strip() == '#0x0' for x in a[1:]), a
    assert o[0].split(',')[1].strip() == '#0x80000000' and all(x.split(',')[1].strip() == '#0x0' for x in o[1:4]), o

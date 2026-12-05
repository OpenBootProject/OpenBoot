# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ZCMPREF (AGX3C_GG_ZCMPREF, gg_bits.tsv by name): the 2-D SampleCmp / SampleCmpLevelZero / GatherCmp of a pixel shader stage the f32 reference as `copy U<w+2>/4 <- ref` (the third word of the
window), with no op14741 #0xa pack into word 3.  Apple (M1 oracle listings of the same HLSL, ./scratch/h-artifacts/m2/zval2/oracle/o_cmp.dis o_cmplz.dis o_gc.dis; captures g8_dgather_cmp program 3 @0084,
g8_dcube_cmp program 1 @0144): `op612 U2/4 <- ref`, then op15581 ... #0x2c04 (SampleCmp, 10 bytes) / #0x2d04 (SampleCmpLevelZero, 8 bytes) / op15677 ... #0x1ec24 (GatherCmp) with the 16-byte window U0/16.
Hardware: gather_c 27 -> 0, depth_stencil_sampling 24 -> 4 (zval2 run ht1129T063340).  With the bit clear the output is the old one (pack).  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import re as _re

import pytest

from test_texops import compile_ps, BASE, pytestmark  # noqa: F401  (the same tools, the same SKIP)

TSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
ZCMPREF = 1 << int(re.search(r'^(\d+)\tZCMPREF\t', open(TSV).read(), re.M).group(1))      # the allocator's number (R20: by name)

# name -> (op, control word) of the oracle instruction
FORMS = {'scmp': (15581, '#0x2c04'), 'scmplz': (15581, '#0x2d04'), 'gcmp': (15677, '#0x1ec24')}


def ops(lines, op):
    return [[x.strip() for x in ln.split(None, 1)[1].split(',')] for ln in lines if ln.startswith('op%d ' % op)]


@pytest.mark.parametrize('name', sorted(FORMS))
def test_reference_is_the_third_window_word_like_apple(name):
    op, ctl = FORMS[name]
    rc, out, lines = compile_ps(name, BASE | ZCMPREF)
    assert rc == 0, out
    t = ops(lines, op)
    assert len(t) == 1 and t[0][2] == ctl                         # the same instruction and control word as Apple's
    assert t[0][5] == 'U0/8' and t[0][8] == 'U2/8' and t[0][11] == 'U0/16'      # the window of four words
    w = int(_re.match(r'U(\d+)/16', t[0][11]).group(1))
    assert [x[0] for x in ops(lines, 612) if x[0] == 'U%d/4' % (w + 2)] == ['U%d/4' % (w + 2)]      # copy U2/4 <- ref
    assert not [x for x in ops(lines, 14741) if x[3] == '#0xa']                                    # no pack of the reference into word 3


@pytest.mark.parametrize('name', sorted(FORMS))
def test_without_the_bit_the_reference_is_packed(name):
    rc, out, lines = compile_ps(name, BASE)
    assert rc == 0, out
    assert [x for x in ops(lines, 14741) if x[3] == '#0xa']
    assert not [x for x in ops(lines, 612) if x[0] == 'U2/4']

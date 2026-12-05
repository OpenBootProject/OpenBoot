# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ZARRPACK (retired by GGRETIRE5, unconditional): an array SampleCmp / SampleCmpLevelZero with a register layer takes Apple's form (M5 capture g10_darr_32_m2 programs 2 / 3, oracle fs_reg / fs_reg_imp):
`op14741 U3/4 #0x4 <- the u16 layer` and the 2-D `op15581 ... #0x80002d04 / #0x80002c04` with the 16-byte window; not op15597 #0x40002d04 with a scratch half operand U48/2, which the hardware does not honour
(sample_c_lz: layers >= 1 read layer 0; ZVAL4-DECODE.md, hwtry ht1129T134112 FAIL 12 -> PASS 0 with ZCUBESRV).  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re

import pytest

from test_texops import compile_ps, BASE, pytestmark  # noqa: F401  (the same tools, the same SKIP)

TSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit      # the allocator's number (R20: by name)


def ops(lines, op):
    return [[x.strip() for x in ln.split(None, 1)[1].split(',')] for ln in lines if ln.startswith('op%d ' % op)]


ARR_HLSL = 'parr'      # tests/data/texops/parr.hlsl: Texture2DArray t; SampleCmpLevelZero(s, float3(x, y, layer), ref) with the layer and the reference from a constant buffer


def test_layer_is_the_window_word_like_apple():
    rc, out, lines = compile_ps(ARR_HLSL, BASE | bit('ZCMPREF'))
    assert rc == 0, out
    t = ops(lines, 15581)
    assert len(t) == 1 and t[0][2] == '#0x80002d04' and t[0][5] == 'U0/8' and t[0][8] == 'U2/8' and t[0][11] == 'U0/16'
    assert not ops(lines, 15597)                                                       # no half-operand form
    w = int(re.match(r'U(\d+)/16', t[0][11]).group(1))
    assert [x for x in ops(lines, 14741) if x[0] == 'U%d/4' % (w + 3) and x[3] == '#0x4']      # the u16 layer packed into word 3
    assert not [x for x in ops(lines, 612) if x[0].startswith('U48/')]                  # no scratch uniform staging

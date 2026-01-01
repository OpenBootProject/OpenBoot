# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""G3FA (G3DEC I8, AGX_GG_MRT8): the several-target epilogue of 5 / 6 / 8 targets against Apple's own G17X code of the oracle probes mrt5 / mrt6 / mrt8 (8 x rgba8) and mrt8f (8 x rgba16f)
(tests/data/g3fa/*.dis; the .metal / .hlsl are the probe sources; the byte level of every oracle row is capg/tests/capg_rows_g3fa.tsv).  Compared: the pack instructions (id + mode), the stores (id, mask,
tile offset) and the pixel-order waits / releases; registers differ.

Needs AGX3CC=/path/to/agx3cc (make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc); SKIPs without it."""
import os

import pytest

from test_gg3r import AGX3CC, ours, skeleton

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'g3fa')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc (native compiler) not built')
MRT8_GG = ['--gg', '0x10000']          # AGX3C_GG_MRT8


def oracle(name):
    return skeleton(open(os.path.join(DATA, name + '.dis')).read().splitlines(), False)


def keyargs(fmts):
    a = ['--mixed-rt']
    for i, f in enumerate(fmts):
        a += ['--rt', '%d=%s' % (i, f)]
    return a


@pytest.mark.parametrize('n', [5, 6, 8])
def test_equal_rgba8_targets(n):
    """5 / 6 / 8 targets of one rgba8 format (the non-mixed epilogue): stores at tile offsets 4 t, waits #0xc / #0xc0 / #0x30 / #0x20c as Apple's"""
    want = oracle('mrt%d' % n)
    got, err = ours(os.path.join(DATA, 'mrt%d_ps.cso' % n), ['--rt-format', 'rgba8_unorm'] + sum((['--rt', '%d=rgba8_unorm' % t] for t in range(n)), []))      # PSGAP (retired, always on) keeps only the bound targets: bind all n like the UMD's key
    assert got is not None, err
    assert got[0] == want[0]
    assert got[1] == want[1], 'stores: ours %r\noracle %r' % (got[1], want[1])
    assert got[2] == want[2]


@pytest.mark.parametrize('n', [5, 6, 8])
def test_equal_rgba8_targets_with_the_mixed_flag(n):
    want = oracle('mrt%d' % n)
    got, err = ours(os.path.join(DATA, 'mrt%d_ps.cso' % n), keyargs(['rgba8_unorm'] * n))
    assert got is not None, err
    assert got[0] == want[0] and got[1] == want[1] and got[2] == want[2]


def test_eight_rgba16f_targets():
    """g3_f16x8: the mixed epilogue for equal wide targets, tile offsets 8 t (op13987 mask 0xf1), with AGX3C_GG_MRT8"""
    want = oracle('mrt8f')
    got, err = ours(os.path.join(DATA, 'mrt8_ps.cso'), MRT8_GG + keyargs(['rgba16_float'] * 8))
    assert got is not None, err
    assert got[0] == want[0]
    assert got[1] == want[1], 'stores: ours %r\noracle %r' % (got[1], want[1])
    assert got[2] == want[2]



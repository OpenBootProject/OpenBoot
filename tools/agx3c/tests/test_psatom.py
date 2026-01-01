# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6-W2 (PSATOM, unconditional since GGRETIRE2, G7DECB P3): image atomics in a pixel shader.  Apple's programs: the M1 oracle (G17X) compiles of Metal 3.1 `texture2d<int, access::read_write>::atomic_fetch_add`
(tests/data/psuav/oracle/psatom_late.dis = program of v0.metal; psatom_early.txt = [[early_fragment_tests]] + RGBA8 target + D32); the byte rows are capg/tests/capg_rows_psatom.tsv.
Needs AGX3CC and dxc; SKIPs without them."""
import os
import re

import pytest

from test_psuav import AGX3CC, BASE, DXC, PSUAV, compile_ps
from test_capimpl5 import ops, strip_tokens

HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def oracle_ops(fn):
    out = []
    for ln in open(os.path.join(HERE, 'data', 'psuav', 'oracle', fn)):
        m = re.match(r'\s*[0-9a-f]+\s+(?:\d+\s+)?(op\d+ .*?)\s*(?:;.*)?$', ln)
        if m:
            out.append(m.group(1).strip())
    return out


def shape(line):
    """operands of an op16257 / op10918 line without the destination, the token flag words and the register numbers"""
    f = [x.strip() for x in line.split(' ', 1)[1].split(',')]
    return [re.sub(r'R\d+(_R\d+)?', 'R', x) for i, x in enumerate(f) if i not in (0, 1, len(f) - 1)]


def test_late_form_is_apples_core():
    rc, out, lines = compile_ps('t_pstexaa_ps', BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_img_form 4' in out
    a = [x for x in oracle_ops('psatom_late.dis') if x.startswith(('op16257 ', 'op10918 '))]
    ours = [x for x in lines if x.startswith(('op16257 ', 'op10918 '))]
    assert [shape(x) for x in ours] == [shape(x) for x in a[:2]]       # U2/8 table, U6/4 handle, U4/8 samplers, window U0/8; the add on the pair
    assert [x for x in ours if x.startswith('op10918')][0].split(',')[1].strip() == '#0x20040200'
    # the staged coordinates sit at U0 / U1 and the pixwait is in front
    i = [x.split()[0] for x in lines]
    assert i.index('op14764') < i.index('op16257')
    assert [x for x in lines if x.startswith('op612 U0/4')] and [x for x in lines if x.startswith('op612 U1/4')]


def test_early_form_is_apples_core():
    rc, out, lines = compile_ps('t_pstexae_ps', BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_img_form 5' in out                                       # EARLY | ATOMIC
    a = [x for x in oracle_ops('psatom_early.txt') if x.startswith(('op16257 ', 'op10918 ', 'op14347 '))]
    ours = [x for x in lines if x.startswith(('op16257 ', 'op10918 '))]
    assert [shape(x) for x in ours] == [shape(x) for x in a if not x.startswith('op14347')]    # U0/8 table, U4/4 handle, U2/8 samplers
    cov = [x for x in lines if x.startswith('op14347')][0].split(',')[1].strip()
    assert cov == 'U2/4' == [x for x in a if x.startswith('op14347')][0].split(',')[1].strip()    # the coverage word at the samplers' cell


def test_compare_exchange_stays_refused():
    rc, out, _ = compile_ps('t_pstexa_ps', BASE | PSUAV)
    assert rc != 0 and 'atomic' in out.lower()

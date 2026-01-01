# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""G7IMPLB2 (PSUAVF, G7IMPLB2.md): the fragment RW-texture window forms of the g7 captures.
Apple's programs are tests/data/psuav/oracle/g7_*.dis (capture pipelines.metallib through capg/dismetallib.py).  PSUAVF is unconditional since GGRETIRE2 (the CAPIMPL5 form with U2 / U4 / U6 pairs is gone):
early-test program = U0 read, U2 write, U4 samplers; write-only program = U0 block, U2 write, U4 samplers.  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re

import pytest

from test_psuav import AGX3CC, BASE, DXC, PSUAV, compile_ps
from test_capimpl5 import ops, strip_tokens

HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def cap(case):
    """program 1 of a g7 capture as 'opN operands' lines"""
    out, prog = [], -1
    for ln in open(os.path.join(HERE, 'data', 'psuav', 'oracle', 'g7_' + case + '.dis')):
        m = re.match(r'== program (\d+)', ln)
        if m:
            prog = int(m.group(1))
            continue
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ (op\d+ .*?)\s*;', ln)
        if prog == 1 and m:
            out.append(m.group(1))
    return out


def tail(line, n):
    f = [x.strip() for x in line.split(' ', 1)[1].split(',')]
    return f[n:]


def test_early_program_has_no_depthout_pair():
    rc, out, lines = compile_ps('t_pstexe_ps', BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_img_form 9' in out                                                         # AGX3_PSF_EARLY | AGX3_PSF_PLAIN
    a = cap('psuav_r32s_early')
    r, c = ops(lines, 'op16349')[0], ops(a, 'op16349')[0]
    assert tail(r, 5)[:-1] == ['U0/8', '#0x0', '#0x0', 'U4/8', '#0x0', '#0x1', 'U0/8'] == tail(c, 5)[:-1]     # U0 read, U4 samplers, window U0/8
    assert tail(ops(lines, 'op11840')[0], 2)[0] == tail(ops(a, 'op11840')[0], 2)[0] == 'U2/8'                  # U2 write states
    assert [x for x in lines if x.startswith('op14347')][0].split(',')[1].strip() == 'U4/4' == [x for x in a if x.startswith('op14347')][0].split(',')[1].strip()   # the coverage word at the samplers' cell


def test_write_only_program_has_no_read_pair():
    rc, out, lines = compile_ps('t_pstexw_ps', BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_img_form 10' in out                                                        # AGX3_PSF_WONLY | AGX3_PSF_PLAIN
    a = cap('psuav_uavonly')
    assert [strip_tokens(x) for x in ops(lines, 'op11840')] == [strip_tokens(x) for x in ops(a, 'op11840')]    # U2/8 write states, window U0/32: Apple's store
    assert [strip_tokens(x) for x in ops(lines, 'op622')] == [strip_tokens(x) for x in ops(a, 'op622')]        # the late frame at U8/8


def test_late_read_form_is_unchanged_and_reads_at_u0_without_a_cbv():
    rc, out, lines = compile_ps('t_pstexl_ps', BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_img_form 8' in out
    a = cap('psuav_r32u_ld')
    assert tail(ops(lines, 'op16349')[0], 5)[:-1] == tail(ops(a, 'op16349')[0], 5)[:-1]    # U2 read, U6 samplers, window U0/8 (no CBV in the program)


def test_atomic_form_is_reported_but_still_refused():
    rc, out, _ = compile_ps('t_pstexa_ps', BASE | PSUAV)
    assert rc != 0 and 'atomic' in out.lower()

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CAPIMPL5 (AGX3C_GG_PSUAV = 1 << 32, CAPIMPL5.md): pixel RW textures.  t_pstex_ps.hlsl is the HLSL of gapkit fs_pst (the g4_psuav_tex capture = the M1 oracle's compile, data/psuav/oracle/fs_pst.dis).
With the bit clear it is refused as before; with it the window is Apple's (U2/8 read states, U4/8 write states, U6/8 samplers, CBV b0 at U8/8) and the image instructions carry Apple's operands.
Needs AGX3CC and dxc (DXC); SKIPs without them."""
import os
import re

import pytest

from test_psuav import AGX3CC, BASE, DXC, PSUAV, bindings, compile_ps, oracle

HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
ROWS = os.path.join(HERE, '..', 'capg', 'tests', 'capg_rows_pstex.tsv')


def ops(lines, op):
    return [x for x in lines if x.startswith(op + ' ')]


def strip_tokens(line):
    """an op11840 / op622 line without its wait (first) and token operands: the scheduling fields, not the form"""
    f = [x.strip() for x in line.split(' ', 1)[1].split(',')]
    return [x for i, x in enumerate(f) if i != 0 and not re.fullmatch(r'#0x[0-9a-f]*0010', x)]


def row_texts():
    return {(r.split('\t')[0], r.split('\t')[1]) for r in open(ROWS) if not r.startswith('#') and r.strip()}


def test_apples_window_and_operands():
    rc, out, lines = compile_ps('t_pstex_ps', BASE | PSUAV)
    assert rc == 0, out
    a = oracle('fs_pst')
    assert 'ps_img 2' in out and bindings(out) == [(4, 0, 0), (4, 1, 1)]       # u0 / u1 = elements 0 / 1 (Apple's texture(0) / texture(1))
    assert [x.split(',', 1)[1] for x in ops(lines, 'op16445')] == [x.split(',', 1)[1] for x in ops(a, 'op16445')]   # the read: U2/8 element 1, Load sampler U6/8 element 1, U8/8 (the result registers are ours)
    assert ops(lines, 'op11840')[1] == ops(a, 'op11840')[1]                      # the float store: U4/8 element 1, window U8/32
    assert [strip_tokens(x) for x in ops(lines, 'op11840')] == [strip_tokens(x) for x in ops(a, 'op11840')]
    assert [strip_tokens(x) for x in ops(lines, 'op622')] == [strip_tokens(x) for x in ops(a, 'op622')]   # the late frame behind the two store windows: U16/8
    rows = row_texts()
    for x in ops(lines, 'op11840')[1:]:
        op, rest = x.split(' ', 1)
        assert (op[2:], rest.replace(' ', '')) in rows                           # byte-exact: the capture's row (capg test_capg_bytes encodes it to Apple's bytes)
    assert any(x.startswith('op13582 ') and 'U8/8' in x for x in lines)          # CBV b0 moved to U8/8
    assert 'op466' not in [x.split()[0] for x in lines]                          # no fences in front of the read (raster order; Apple has none)
    i = [x.split()[0] for x in lines]
    assert i.index('op14764') < i.index('op11840')                               # pixwait #1 #0x200 in front of the first image instruction


def test_uav_buffer_and_cbv_cells_move_up():
    rc, out, lines = compile_ps('t_pstexb_ps', BASE | PSUAV)
    assert rc == 0, out
    assert (1, 1, 3) in bindings(out) and (4, 0, 0) in bindings(out)            # u1 buffer: cell 1 = slot 3 (U6/8); RW texture u0: element 0 (the write-only window form of PSUAVF, unconditional since GGRETIRE2: no read pair)
    assert any(x.startswith('op17333 ') and 'U6/8' in x for x in lines)
    assert any(x.startswith('op13582 ') and 'U8/8' in x for x in lines)          # CBV b1 = cell 2 = U8/8
    assert ops(lines, 'op622')[0].split(',')[1].strip() == 'U8/8'                # one store window: the frame at U8/8 (oracle fs_texwu)


def test_srv_texture_with_rw_textures_is_refused():
    rc, out, _ = compile_ps('t_pstexs_ps', BASE | PSUAV)
    assert rc != 0 and 'SRV texture or sampler together with RW textures' in out


def test_buffer_pairs_sit_where_apples_do():
    """oracle fs_pstcb (data/psuav/oracle/pst5.metal): Apple puts buffer(0) (a constant buffer read with a dynamic index) at U8/8 and buffer(1) (a device buffer) at U10/8, behind the four
    descriptor pairs, and stores through U10/8 after it staged the second image window over U10 / U11.  Ours: CBV b0 = cell 2 = U8/8, the UAV buffer u2 the next free cell = U10/8."""
    a = oracle('fs_pstcb')
    assert all('U8/8' in x for x in ops(a, 'op13582')) and any('U10/8' in x for x in ops(a, 'op17333'))
    rc, out, lines = compile_ps('t_pstexcb_ps', BASE | PSUAV)
    assert rc == 0, out
    assert (1, 2, 5) in bindings(out)
    assert ops(lines, 'op13582') and all('U8/8' in x for x in ops(lines, 'op13582'))
    assert ops(lines, 'op17333') and all('U10/8' in x for x in ops(lines, 'op17333'))
    assert [strip_tokens(x) for x in ops(lines, 'op11840')] == [strip_tokens(x) for x in ops(a, 'op11840')]

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PSIMGSZ (AGX3C_GG_PSIMGSZ, UAV.md / UAV-DECODE.md section 2): GetDimensions of a pixel RW texture is Apple's arithmetic on the words of the texture's READ state (no driver table):
width_m1 = ((w1:w0) >> 28) & 0x7fff, height_m1 = (w1 >> 11) & 0x7fff, size = max((m1 + 1) >> first_level, 1) with first_level = w5 bits 12..15 only when w1 bit 28 (multi-level) is set.
Needs AGX3CC and dxc (DXC); SKIPs without them.  Bit clear: still refused (byte-identical to the trunk)."""
import os
import re

import pytest

from test_psuav import AGX3CC, BASE, DXC, PSUAV, compile_ps

pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
PSIMGSZ = 1 << 34
SHADERS = ['t_pssz_f_ps', 't_pssz_u_ps', 't_pssz_w_ps']


def size_from_state(w0, w1, w5):
    """the arithmetic of the program's preamble (UAV-DECODE section 2.1), the oracle's fs_dimrw"""
    wm1 = (((w1 << 32) | w0) >> 28) & 0x7fff
    hm1 = (w1 >> 11) & 0x7fff
    first = (w5 >> 12) & 15 if w1 & (1 << 28) else 0
    return max((wm1 + 1) >> first, 1), max((hm1 + 1) >> first, 1)


def test_formula_on_the_captured_read_state():
    assert size_from_state(0xf9684862, 0x2001f803, 0) == (64, 64)           # g7_psuav_r32u_ld read state (64 x 64 R32Uint)
    assert size_from_state(0x30000000, 0x800, 0) == (4, 2)                  # width_m1 = 3 (w0 bits 28..31), height_m1 = 1 (w1 bit 11), no multi-level flag


@pytest.mark.parametrize('name', SHADERS)
def test_refused_without_the_bit(name):
    rc, out, _ = compile_ps(name, BASE | PSUAV)
    assert rc != 0 and 'image_deref_size' in out


@pytest.mark.parametrize('name', SHADERS)
def test_compiled_with_the_bit_reads_the_read_state_array(name):
    rc, out, lines = compile_ps(name, BASE | PSUAV | PSIMGSZ)
    assert rc == 0, out
    assert 'binding cls 4 space 0 reg 0' in out                              # u0 = RW texture element 0
    loads = [x for x in lines if x.startswith('op13555 ') and 'U2/8' in x]
    offs = {x.split(',')[-2].strip() for x in loads}
    assert {'#0x0', '#0x4', '#0x14'} <= offs                                 # w0, w1 and w5 of element 0 (lddev from the read-state pair U2/8, late form)
    assert any(x.startswith('op17165 ') and x.rstrip().endswith('#0xb, #0x20') for x in lines)   # height_m1 = bfe(w1, 11, 15)


def test_write_only_program_with_a_size_query_keeps_the_read_state_array():
    """UAV-DECODE 2.1 point 2: a write-only program that queries the size still reads a READ-layout state, so it must not take the write-only form (ps_cs_uav_binding)"""
    rc, out, _ = compile_ps('t_pssz_w_ps', BASE | PSUAV | PSIMGSZ)
    assert rc == 0, out
    assert re.search(r'ps_img_form (\d+)', out) and int(re.search(r'ps_img_form (\d+)', out).group(1)) & 2 == 0     # AGX3_PSF_WONLY clear
    assert int(re.search(r'ps_img_form (\d+)', out).group(1)) & 8                                                   # AGX3_PSF_PLAIN

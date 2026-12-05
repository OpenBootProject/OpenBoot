# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""UAV2 (PSIMGRO, PSBUFSZ; UAV2-DECODE 2.5 and finding 5).
PSIMGRO: a pixel RW texture that is never stored to is compiled as an ordinary texture (Apple's own form for a read-only RW texture, oracle fs_2d_ro): texture pair U0/8, sampler pair U2/8, no
RW-texture window (no ps_img), reported as binding class 11 (reg = the u register, slot = the t register it took).  A shader that also stores keeps the window (ps_cs_uav_binding).
PSBUFSZ: GetDimensions of a raw / structured / typed buffer in a pixel shader reads a size table in a free pixel CBV cell (binding class 12 = the cell, class 13 = one entry, reg = key: t<n> = n,
u<n> = 16 + n); with the bit clear the query is refused as before.  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

from test_psuav import AGX3CC, BASE as BASE0, DXC, DATA

HERE = os.path.dirname(os.path.abspath(__file__))
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit


PSIMGRO, PSBUFSZ, PSIMGSZ = (bit(n) for n in ('PSIMGRO', 'PSBUFSZ', 'PSIMGSZ'))
BASE = BASE0 | (1 << 32) | (1 << 34)      # PSUAV + the twin bits agx3_ir.h keeps by hand (PSUAVF / PSATOM are unconditional since GGRETIRE2) (PSIMGSZ's compiler copy is bit 34, see UAV2.md)


def compile_ps(name, gg, fmt='r32_float'):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--rt-format', fmt, '--io-by-semantic', '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def test_twin_defines_match_the_registry():
    ir = open(os.path.join(HERE, '..', 'be', 'agx3_ir.h')).read()
    for name in ('PSIMGRO', 'PSBUFSZ'):
        m = re.search(r'#define AGX3_GG_%s \(1ull << (\d+)\)' % name, ir)
        assert m and (1 << int(m.group(1))) == bit(name), name


def test_read_only_rw_texture_is_an_ordinary_texture_with_the_bit():
    rc, out, lines = compile_ps('t_psro_ps', BASE | PSIMGRO)
    assert rc == 0, out
    assert 'binding cls 11 space 0 reg 0 slot 0' in out and 'binding cls 4' not in out and 'ps_img ' not in out
    ld = [x for x in lines if x.startswith('op16349 ')]
    assert len(ld) == 1 and 'U0/8' in ld[0] and 'U2/8' in ld[0]                  # texture pair U0/8, sampler pair U2/8 (the SRV form, oracle fs_2d_ro)
    assert not [x for x in lines if x.startswith('op13555 ') and 'U2/8' in x]    # no read-state loads from the late window


def test_without_the_bit_the_rw_texture_keeps_its_window():
    rc, out, lines = compile_ps('t_psro_ps', BASE)
    assert rc == 0, out
    assert 'binding cls 4 space 0 reg 0 slot 0' in out and 'binding cls 11' not in out


def test_a_shader_that_stores_keeps_the_window_even_with_the_bit():
    rc, out, _ = compile_ps('t_pssz_w_ps', BASE | PSIMGRO)
    assert rc == 0, out
    assert 'binding cls 4 space 0 reg 0 slot 0' in out and 'binding cls 11' not in out


@pytest.mark.parametrize('name,key', [('t_bsz_raw_ps', 17), ('t_bsz_struct_ps', 17), ('t_bsz_utyped_ps', 17), ('t_bsz_srvtyped_ps', 0)])
def test_buffer_size_queries(name, key):
    rc, out, _ = compile_ps(name, BASE, 'rgba32_uint')
    assert rc != 0 and ('get_ssbo_size' in out or 'image_deref_size' in out or 'buffer' in out)      # refused without the bit
    rc, out, lines = compile_ps(name, BASE | PSBUFSZ, 'rgba32_uint')
    assert rc == 0, out
    cell = re.search(r'binding cls 12 space 0 reg (\d+) slot (\d+)', out)
    assert cell and int(cell.group(2)) == 2 + int(cell.group(1))
    assert re.search(r'binding cls 13 space 0 reg %d slot 0' % key, out)
    assert 'binding cls 4' not in out and 'binding cls 3' not in out

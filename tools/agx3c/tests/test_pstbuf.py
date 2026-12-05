# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PSTBUF (UAVCS P1) must leave the typed SRV buffers (Buffer<T>) of a pixel shader alone, whatever their register.
Regression (test_high_resource_count, 2026-11-30): Buffer<float> buf[50] at t50..t99 was refused by the PSTBUF lowering ("pixel typed buffer 50: no register (PSTBUF serves t0..t15 and u0..u7)"),
and a txf of t64..t71 would have been taken for the RWBuffer u0..u7.  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

from test_psuav import AGX3CC, DXC, DATA

HERE = os.path.dirname(os.path.abspath(__file__))
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit


PSUAV, PSTBUF = 1 << 32, bit('PSTBUF')      # PSUAV is a hand twin bit (agx3_ir.h), not in the registry


def compile_ps(name, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def test_typed_srv_buffers_compile_with_the_bit_and_alike():
    rc0, out0 = compile_ps('t_pstbuf_hires_ps', PSUAV)
    rc1, out1 = compile_ps('t_pstbuf_hires_ps', PSUAV | PSTBUF)
    assert rc0 == 0, out0
    assert rc1 == 0, out1
    assert 'no register' not in out1

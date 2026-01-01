# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5W1 host tests (under AGX3C_GG_CSATOM, in the default mask): (1) a memory / atomic instruction that reads one register in two source operands gets no #0x10 on either read
(dispatch_indirect: InterlockedAdd(x, 1) had index and data both R0 with #0x10, the data read returned 0); (2) compare-exchange pairs are (new, compare) like Apple's k_atomret_dyn / ktab g3_atom_cmpx.
Needs agx3cc (AGX3CC, built from this tree) and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-s5-w1-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CSATOM = 1 << 25
BASE = 0x3d62cf37fd3fbd
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')

SAME = """RWStructuredBuffer<uint> s : register(u0);
[numthreads(4,1,1)] void main(uint3 t : SV_DispatchThreadID) { InterlockedAdd(s[1], 1); }
"""
CMPX = """RWStructuredBuffer<uint> s : register(u0);
RWByteAddressBuffer b : register(u1);
[numthreads(4,1,1)] void main(uint3 t : SV_DispatchThreadID) { uint o; InterlockedCompareExchange(s[1], 3, 9, o); b.Store(t.x * 4, o); }
"""


def build(src, gg):
    d = tempfile.mkdtemp()
    h = os.path.join(d, 'k.hlsl')
    open(h, 'w').write(src)
    dx = os.path.join(d, 'k.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', '-Fo', dx, h], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'cs', '--gg', hex(gg), '--listing', '-o', d, '--name', 'k', dx], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    return open(os.path.join(d, 'k.s')).read().splitlines()


def test_atomic_index_and_data_are_not_one_register():
    lines = build(SAME, BASE)
    a = [l for l in lines if l.startswith('op10914')]
    assert len(a) == 1
    f = [x.strip() for x in a[0].split(' ', 1)[1].split(',')]
    assert f[4] != f[8], a[0]                      # S5W1: peephole CSE does not merge the index 1 and the data 1 into one register


def test_compare_exchange_pair_is_new_then_compare():
    lines = build(CMPX, BASE)
    # R<a> = 9 (new), R<a+1> = 3 (compare): the two movs into the pair read the constants in that order
    consts, dst = {}, {}
    for l in lines:
        m = re.match(r'op12715 (R\d+), #0x0, #(0x[0-9a-f]+)', l)
        if m:
            consts[m.group(1)] = int(m.group(2), 16)
        m = re.match(r'op11079 (R\d+), #0x0, #0x0, (R\d+),', l)
        if m and m.group(2) in consts:
            dst[m.group(1)] = consts[m.group(2)]
        if l.startswith('op10963'):
            break
        cx = [l for l in lines if l.startswith('op10963')][0]
    pair = re.search(r'(R\d+)_(R\d+)', cx)
    assert dst[pair.group(1)] == 9 and dst[pair.group(2)] == 3, (cx, dst)

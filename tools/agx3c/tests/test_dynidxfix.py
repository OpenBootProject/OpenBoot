# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""DYNIDXFIX: with the DYNIDX bit a pixel shader that indexes a constant local table (Texture2DMS::GetSamplePosition: dxil-spirv's 16-entry vec2 table, indexed by the sample count) is still compiled.
The bit's if-else-tree lowering used to run nir_lower_vars_to_ssa over the table's constant_initializer (an assertion in a checked build; in the UMD the program was then refused with 'a depth output
with the fs_tex template', Wine test_standard_pattern CRASH 10 -> 11).  The program with the bit must be the same as without it.  Needs agx3cc (a build of this tree) and dxc; SKIPs without.
  AGX3CC=<agx3cc> GG_DEFAULT=<AGX_GG_DEFAULT of the tree, default below> pytest test_dynidxfix.py"""
import os
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'smalls')
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-dynidxfix-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = int(os.environ.get('GG_DEFAULT', '0x44000f01d01e00'), 0)
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def bit(name):
    for ln in open(TSV):
        f = ln.rstrip('\n').split('\t')
        if len(f) > 1 and f[1] == name and f[0].isdigit():
            return 1 << int(f[0])
    return 0      # a retired bit (GGRETIRE7): unconditional, no mask bit


def compile_ps(gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, 'sp.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, 'samplepos_ps.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', 'sp', dx], capture_output=True, text=True)
    lst = os.path.join(d, 'sp.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read() if os.path.exists(lst) else ''


def test_sample_position_table_compiles_with_dynidx_and_is_unchanged():
    rc0, out0, lst0 = compile_ps(BASE)
    assert rc0 == 0, out0
    rc1, out1, lst1 = compile_ps(BASE | bit('DYNIDX'))
    assert rc1 == 0, out1
    assert lst1 == lst0

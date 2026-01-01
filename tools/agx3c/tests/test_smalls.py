# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""SMALLS (AGX3C_GG_SMALLS = 1 << 52, SMALLS.md): GetSamplePosition of a Texture2DMS.  dxil-spirv indexes a 16-entry vec2 constant table (D3D's standard pattern, entry N - 1 + i) with the
sample count of the TEXOPS texture-state read; the compiler lowers the dynamic table load to a select chain.  With the bit clear the shader is refused as before.  Needs AGX3CC and dxc; SKIPs without."""
import os
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'smalls')
AGX3CC = os.environ.get('AGX3CC_SMALLS', os.environ.get('AGX3CC', './scratch/agx-smalls-build/native/agx3cc'))
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = 0x3f93d3d
TEXOPS = 1 << 35
SMALLS = 1 << 52
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def compile_ps(name, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read() if os.path.exists(lst) else ''


def test_the_sample_position_table_is_lowered_with_the_bit():
    rc, out, lst = compile_ps('samplepos_ps', BASE | TEXOPS | SMALLS)
    assert rc == 0, out
    # D3D's standard 4x pattern (-2,-6) (6,-2) (-6,2) (2,6) / 16 and the 8x entries ... are immediates of the select chain
    for f in ('0xbe000000', '0xbec00000', '0x3ec00000', '0x3e000000'):
        assert f in lst



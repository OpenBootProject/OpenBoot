# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSRAST: Apple's 4x [[sample_mask]] pass (r3_ms4_smask) takes the discard program's pipeline words (FR2 PunchThrough + flag_26, the pixel ESL's 0x97 end and 0x27 word) where r3_ms4_sr (plain colour)
has the opaque ones (MSRAST.md).  agx3c reports the sample-mask frame as ps_zero_word; agx3cc prints `ps_zero_word 1` for a sample-mask key only.  Needs AGX3CC (a build of this tree) and dxc; SKIPs without them."""
import os
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'mscolor')
AGX3CC = os.environ.get('AGX3CC_MSRAST', os.environ.get('AGX3CC', './scratch/agx-mscolor-build/native/agx3cc'))
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = 0x3f93d3d
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
S4 = 4 << 24
SMASK = 0x8 | 0x3 << 16          # the D3D mask 3 of a 4x pipeline (Wine's multisample_resolve: OMSetBlendState(.., 3))


def compile_ps(name, flags):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    cmd = [AGX3CC, '--pk-flags', hex(flags), '--stage', 'ps', '--gg', hex(BASE), '--io-by-semantic', '-o', d, '--name', name, dx]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    return r.stdout


def test_a_partial_sample_mask_is_a_discard_program():
    assert 'ps_zero_word 1' in compile_ps('t_col_ps', S4 | SMASK)


def test_plain_multisample_and_one_sample_programs_are_not():
    assert 'ps_zero_word' not in compile_ps('t_col_ps', S4)
    assert 'ps_zero_word' not in compile_ps('t_col_ps', 0)

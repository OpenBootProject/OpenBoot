# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSAA5: (F1) S1SAMPID lowers SV_SampleIndex to 0 only at 1x: the lowering runs at the pipeline key (agx3_compile_shader_key), where the sample count is known; in the fragment front end
agx3_opts.ms is 0 for every pipeline and the pass folded the index to 0 at 4x too (HW: all four samples got sample 0's colour).  At 4x load_sample_id stays refused (MSLOOP4 is the loop).
(G-B) SMPLUT: GetRenderTargetSampleCount / GetRenderTargetSamplePosition read dxil-spirv's spec constant 0 (the pipeline sample count): constant index LUT loads fold, the count is passed.
Needs AGX3CC (a build of this tree) and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'msaa5')
AGX3CC = os.environ.get('AGX3CC_MSAA5', os.environ.get('AGX3CC', './scratch/agx-msaa5-build/native/agx3cc'))
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
S4 = 4 << 24
S1SAMPID = 1 << 3
SMPLUT = 1 << 9


def compile_ps(name, flags, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--pk-flags', hex(flags), '--stage', 'ps', '--gg', hex(gg), '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def test_sample_index_is_folded_at_1x_only():
    rc, out = compile_ps('idx', 0, S1SAMPID)
    assert rc == 0, out
    rc, out = compile_ps('idx', S4, S1SAMPID)
    assert rc != 0 and 'load_sample_id' in out, out
    rc, out = compile_ps('idx', 0, 0)
    assert rc != 0 and 'load_sample_id' in out, out


def test_rt_sample_count_follows_the_pipeline():
    rc1, o1 = compile_ps('cnt_col', 0, SMPLUT)
    rc4, o4 = compile_ps('cnt_col', S4, SMPLUT)
    assert rc1 == 0 and rc4 == 0, o1 + o4
    assert o1 != o4


def test_constant_index_sample_position_compiles_with_the_bit_only():
    rc, out = compile_ps('pos_col', 0, 0)
    assert rc != 0 and 'texture / sampler / buffer variable' in out, out
    rc, out = compile_ps('pos_col', 0, SMPLUT)
    assert rc == 0, out

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CULLRD (vkd3d clip-cull-distance-1, CLIPMAT-DECODE.md 2): a pixel shader that READS SV_CullDistance as a value (explicit CULL_DIST0 input, slot 19).  Without the key field (cullval_loc 0) the
compiler refuses "fragment input at varying slot 19"; with it (agx3cc --cullval 24, both stages) the read is the vertex stage's raw smooth value varying at location 24 + (slot - 19), component kept.
Needs AGX3CC=/path/to/agx3cc and glslangValidator; SKIPs without them."""
import os
import shutil
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-cullrd-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
DATA = os.path.join(HERE, 'data', 'gg4c')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not GLSLANG, reason='agx3cc (native compiler) or glslangValidator not available')

PS = '#version 450\nlayout(location = 0) out vec4 c;\nin float gl_CullDistance[4];\nvoid main() { c = vec4(gl_CullDistance[0], gl_CullDistance[2], gl_CullDistance[3], 1.0); }\n'


def compile_ps(extra):
    d = tempfile.mkdtemp()
    open(os.path.join(d, 't.frag'), 'w').write(PS)
    r = subprocess.run([GLSLANG, '-V', os.path.join(d, 't.frag'), '-o', os.path.join(d, 't.spv')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
    r = subprocess.run([AGX3CC, '--spirv', '--stage', 'ps', '--pclip', '0,4,20,22'] + extra + ['--listing', '--name', 't', '-o', d, os.path.join(d, 't.spv')], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def test_ps_explicit_cull_read_is_refused_without_the_key_field():
    rc, out = compile_ps([])
    assert rc != 0 and 'fragment input at varying slot 19' in out


def test_ps_explicit_cull_read_takes_the_raw_value_varying():
    rc, out = compile_ps(['--cullval', '24'])
    assert rc == 0, out
    # the three components read (cullA.x, cullA.z, the fourth) are user varyings at location 24 components 0, 2, 3
    for comp in (0, 2, 3):
        assert 'location 24 component %d' % comp in out


def test_vs_with_the_raw_value_export_compiles():
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'vs', '--io-by-semantic', '--gg', '0x400000', '--vgen', '24', '--vattr', '0,0,4,0', '--vvary', '22.0', '--vvary', '24.0', '--cullval', '24', '--vclip', '2,2,20,22',
                        '--listing', '--name', 'v', '-o', d, os.path.join(DATA, 'combined_clip_cull.vs.cso')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr

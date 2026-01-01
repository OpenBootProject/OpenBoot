# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CLIPMAT / MRT4U (CLIPMAT-DECODE.md 1, capture g13_mrt4_unwritten3): a four-target pipeline whose pixel shader writes the first three targets only (vkd3d matrix-semantics, mixed
RGBA32F + 3 x R32F).  Apple's program (oracle mrt4.metal) has three plain stores and none for the unwritten trailing target 3; the tile offsets of the written targets stay 0 / 0x10 / 0x14.
Without the MRT4U bit the compiler refuses; a gap (target 1 unwritten) with more than three targets stays refused.

Needs AGX3CC=/path/to/agx3cc and glslangValidator; SKIPs without them."""
import os
import re
import shutil
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-clipmat-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not GLSLANG, reason='agx3cc (native compiler) or glslangValidator not available')

HEAD = '#version 450\nlayout(location = 0) in vec4 col;\n'
RT = ['--mixed-rt', '--rt', '0=rgba32_float', '--rt', '1=r32_float', '--rt', '2=r32_float', '--rt', '3=r32_float']


def mrt4u_bit():
    h = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../native/agx3c.h')
    m = re.search(r'#define AGX3C_GG_MRT4U\s+\(1ull << (\d+)\)', open(h).read())
    assert m
    return 1 << int(m.group(1))


def compile_ps(outs, gg):
    d = tempfile.mkdtemp()
    src = HEAD + ''.join('layout(location = %d) out vec4 c%d;\n' % (i, i) for i in outs) + 'void main() { ' + ''.join('c%d = col * %d.0; ' % (i, i + 1) for i in outs) + '}\n'
    open(os.path.join(d, 't.frag'), 'w').write(src)
    r = subprocess.run([GLSLANG, '-V', os.path.join(d, 't.frag'), '-o', os.path.join(d, 't.spv')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
    r = subprocess.run([AGX3CC, '--spirv', '--stage', 'ps', '--gg', hex(gg), '--listing', '--name', 't', '-o', d] + RT + [os.path.join(d, 't.spv')], capture_output=True, text=True)
    lst = os.path.join(d, 't.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read() if r.returncode == 0 else ''


def test_trailing_unwritten_target_is_refused_without_the_bit():
    rc, err, _ = compile_ps([0, 1, 2], 0)
    assert rc != 0 and 'SV_Target3' in err


def test_trailing_unwritten_target_compiles_with_three_stores_at_the_tile_offsets():
    rc, err, lst = compile_ps([0, 1, 2], mrt4u_bit())
    assert rc == 0, err
    assert re.findall(r'op13995 R\d+, #0x10, #0x12, #(0x[0-9a-f]+)', lst) == ['0x14', '0x10'], lst   # r32f targets 2 and 1; target 0 is the rgba32f store, target 3 has none
    assert len(re.findall(r'\bop1(?:3963|3971|3987|3995|4003|4019)\b', lst)) == 3, lst


def test_a_gap_with_more_than_three_targets_stays_refused():
    rc, err, _ = compile_ps([0, 2, 3], mrt4u_bit())
    assert rc != 0 and 'unwritten' in err

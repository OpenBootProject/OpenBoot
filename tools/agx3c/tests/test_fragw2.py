# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""FRAGW2 (FRAGW2-DECODE.md, capture g13_fragpos_zw): a pixel program that reads gl_FragCoord.z (the ZPOS noperspective varying) and gl_FragCoord.w.  Without the FRAGW bit both read cf0
(`op2559 #0x60, #0` for z and `#0x20, #0` for w: z is the only table entry, w = 1 / z).  With the bit W stays cf0 and the z varying starts at cf1: z = `op2559 #0x60, #1`.

Needs AGX3CC=/path/to/agx3cc and glslangValidator; SKIPs without them."""
import os
import re
import shutil
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-fragw2-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not GLSLANG, reason='agx3cc (native compiler) or glslangValidator not available')

SRC = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(gl_FragCoord.z, 1.0 / gl_FragCoord.w, 0.0, 1.0); }\n'
SRC_Z = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0); }\n'


def fragw_bit():
    h = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../native/agx3c.h')
    m = re.search(r'#define AGX3C_GG_FRAGW\s+\(1ull << (\d+)\)', open(h).read())
    assert m
    return 1 << int(m.group(1))


def listing(src, gg):
    d = tempfile.mkdtemp()
    open(os.path.join(d, 't.frag'), 'w').write(src)
    r = subprocess.run([GLSLANG, '-V', os.path.join(d, 't.frag'), '-o', os.path.join(d, 't.spv')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
    r = subprocess.run([AGX3CC, '--spirv', '--stage', 'ps', '--gg', hex(gg), '--listing', '--name', 't', '-o', d, os.path.join(d, 't.spv')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    return open(os.path.join(d, 't.s')).read()


def test_default_reads_z_and_w_from_cf0():
    lst = listing(SRC, 0)
    assert re.findall(r'op2559 R\d+, #0x(60|20), #0x(\d+)', lst) == [('60', '0'), ('20', '0')], lst


def test_with_the_bit_w_is_cf0_and_the_z_varying_is_cf1():
    lst = listing(SRC, fragw_bit())
    assert re.findall(r'op2559 R\d+, #0x(60|20), #0x(\d+)', lst) == [('60', '1'), ('20', '0')], lst


def test_a_program_that_reads_only_z_is_unchanged_by_the_bit():
    assert listing(SRC_Z, fragw_bit()) == listing(SRC_Z, 0)

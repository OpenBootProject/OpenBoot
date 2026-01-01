# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 GLSL compute front end: glslangValidator -> SPIR-V -> spirv_to_nir -> stage-1 pipeline -> back end -> strict interpreter, against the NIR evaluator (kernels/glsl/, tools/agx3c/glsl.py).
14 shaders compile and match (mirrors of k02 k03 k04 k05 k07 k08 k09 k10 k11, kernel arguments by push constant, a 2-D dispatch); the others are refused with a one-line message.
A shader is either compiled and equal to the evaluator, or refused: never wrong, never a crash."""
import shutil
from pathlib import Path

import pytest

from test_s1_common import agx3c_bin  # noqa: F401
from tools.agx3c import fuzz7, glsl

D = Path(__file__).resolve().parent.parent / 'kernels' / 'glsl'
OUT = './scratch/agx3c-scratch-s7/pytest/glsl'
pytestmark = pytest.mark.skipif(shutil.which('glslangValidator') is None, reason='glslangValidator not installed')
REFUSED = {                      # shader -> text the one-line refusal must contain
    'h13_bools.comp': 'ior of a boolean and an integer',
    'u01_sin.comp': 'fsin',
    'u02_nested.comp': 'loop nested in a loop',
    'u03_double.comp': '64 bits',
    'u04_shared.comp': 'not lowered to memory operations',
    'u05_atomic.comp': 'atomic with a result',
    'u06_bitcount.comp': 'bit_count',
    'u07_int64.comp': '64 bits',
    'u08_localarray.comp': 'not lowered to memory operations',
    'u09_fdiv.comp': 'fsqrt',
    'u10_barrier_only.comp': 'barrier',
}
COMPILES = ['h%02d' % i for i in list(range(1, 13)) + [14, 15, 16]]       # h12_minmax: compiles since the coverage pass (imin / imax / umin / umax = compare + select)


@pytest.mark.parametrize('name', COMPILES)
def test_shader_compiles_and_equals_the_evaluator(agx3c_bin, name):
    p = [x for x in D.glob(name + '_*.comp')][0]
    st, msg, n = glsl.compile_glsl(str(p), OUT)
    assert st == 'ok', (st, msg)
    assert fuzz7.check_one('%s/%s.json' % (OUT, n)) is None


@pytest.mark.parametrize('name', sorted(REFUSED))
def test_unsupported_shader_is_refused_cleanly(agx3c_bin, name):
    st, msg, n = glsl.compile_glsl(str(D / name), OUT)
    assert st == 'refused', (st, msg)
    assert msg.startswith('unsupported: ') and REFUSED[name] in msg and '\n' not in msg


def test_inventory(agx3c_bin):
    names = {p.name for p in D.glob('*.comp')}
    compiled = {p.name for c in COMPILES for p in D.glob(c + '_*.comp')}
    assert names == compiled | set(REFUSED) | {'h17_skip.comp'} and len(compiled) >= 10          # h17_skip: tests/test_s7_skip.py
    print('\nGLSL: %d shaders compile and match the evaluator, %d are refused with a clean message' % (len(compiled), len(REFUSED)))

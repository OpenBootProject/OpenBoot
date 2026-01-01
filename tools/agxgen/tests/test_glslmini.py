# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""glslmini: the GLSL-subset evaluator that gives the s1 sets their expected colours from the compiler's own source text."""
import pytest

import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')))
from tools.agxgen import glslmini as G  # noqa: E402

HEAD = '#version 450\nlayout(location=0) in vec4 col;\nlayout(location=0) out vec4 c;\n'


def run(body, col=(0.25, 0.5, 0.75, 1.0), pre=''):
    return G.Program(HEAD + pre + 'void main() { ' + body + ' }').run({'col': col})['c']


def test_passthrough_and_swizzle():
    assert run('c = col;') == (0.25, 0.5, 0.75, 1.0)
    assert run('c = col.bgra;') == (0.75, 0.5, 0.25, 1.0)
    assert run('c = vec4(col.zy, col.x, 1.0);') == (0.75, 0.5, 0.25, 1.0)


def test_arithmetic_float32_and_broadcast():
    assert run('c = col * 0.5 + vec4(0.25);') == (0.375, 0.5, 0.625, 0.75)
    assert run('c = vec4(1.0) - col;') == (0.75, 0.5, 0.25, 0.0)
    assert run('c = vec4(0.1 + 0.2);')[0] == pytest.approx(0.3, abs=1e-7)
    import struct
    assert struct.pack('<f', run('c = vec4(0.1);')[0]) == struct.pack('<f', 0.1)


def test_assignment_swizzle_and_compound():
    assert run('vec4 t = col; t.xz = t.zx; t.y += 0.25; c = t;') == (0.75, 0.75, 0.25, 1.0)
    assert run('float s = 0.0; for (int i = 0; i < 4; i++) { s += col.x; } c = vec4(s);') == (1.0, 1.0, 1.0, 1.0)


def test_branches_and_calls():
    assert run('if (col.x > 0.5) { c = vec4(1.0); } else { c = vec4(0.0, 0.0, 0.0, 1.0); }') == (0.0, 0.0, 0.0, 1.0)
    got = run('c = vec4(min(col.x, 0.1), max(col.y, 0.9), clamp(col.z, 0.0, 0.5), abs(-1.0));')
    assert got == (pytest.approx(0.1, abs=1e-7), pytest.approx(0.9, abs=1e-7), 0.5, 1.0)
    assert run('c = col.x > 0.1 ? col : col.bgra;') == (0.25, 0.5, 0.75, 1.0)


@pytest.mark.parametrize('body', ['c = texture(s, vec2(0.0));', 'while (true) { }', 'discard;', 'c = col.xq;', 'c = foo(col);'])
def test_refuses_what_it_does_not_know(body):
    with pytest.raises(G.Unsupported):
        run(body)


def test_uniform_refused_with_question_id():
    with pytest.raises(G.Unsupported) as e:
        G.Program('uniform vec4 u; out vec4 c; void main() { c = u; }')
    assert 'Q24.2' in str(e.value)

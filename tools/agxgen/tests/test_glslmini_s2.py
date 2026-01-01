# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""glslmini extensions for the s2 sets (float-compare margin, discard, bit operations, texture callback, driver-loaded uniforms, vertex built-ins).
The defaults stay as s1 left them: discard / texture / uniform are refused unless the caller names the feature (tests/test_glslmini.py keeps passing)."""
import os
import sys

import pytest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')))
from tools.agxgen import glslmini as G  # noqa: E402

HEAD = '#version 450\nlayout(location=0) in vec4 col;\nlayout(location=0) out vec4 c;\n'


def prog(body, pre='', features=()):
    return G.Program(HEAD + pre + 'void main() { ' + body + ' }', features=features)


def test_default_still_refuses_discard_texture_uniform():
    for body, pre in (('discard;', ''), ('c = texture(t, vec2(0.0));', 'uniform sampler2D t;\n'), ('c = u;', 'uniform vec4 u;\n')):
        with pytest.raises(G.Unsupported):
            prog(body, pre)


def test_compare_gap_is_recorded_and_margin_decides():
    p = prog('c = (col.x > col.y) ? vec4(1.0) : vec4(0.0);')
    p.run({'col': (0.5, 0.25, 0.0, 1.0)})
    assert p.min_gap == pytest.approx(0.25)
    assert not p.near_compare()
    p.run({'col': (0.5, 0.5 - 2 ** -14, 0.0, 1.0)})
    assert p.near_compare()                                     # inside 2^-12
    p.run({'col': (0.5, 0.5 - 2 ** -10, 0.0, 1.0)})
    assert not p.near_compare()
    assert p.run({'col': (0.5, 0.5, 0.0, 1.0)})['c'] == (0.0, 0.0, 0.0, 0.0)    # equal inputs: strict > is false
    assert p.near_compare() and p.min_gap == 0.0


def test_integer_compares_do_not_count():
    p = prog('int i = 3; if (i > 2) { c = col; }')
    p.run({'col': (0.5, 0.25, 0.0, 1.0)})
    assert p.min_gap == float('inf') and not p.near_compare()


def test_bit_operations_and_uint_constructor():
    p = prog('uint a = uint(col.x * 255.0); uint b = uint(col.y * 255.0); c = vec4(float((a ^ b) & 8u), float(a | b), float(a >> 1u), float(a << 2u));')
    got = p.run({'col': (12.0 / 255, 10.0 / 255, 0, 1)})['c']
    assert got == (float((12 ^ 10) & 8), float(12 | 10), 6.0, 48.0)


def test_discard_requires_the_feature_and_sets_the_flag():
    src = 'if (((uint(gl_FragCoord.x) ^ uint(gl_FragCoord.y)) & 8u) != 0u) discard; c = col;'
    p = prog(src, features=('discard',))
    out = p.run({'col': (1, 2, 3, 4), 'gl_FragCoord': (8.5, 0.5, 0.5, 1.0)})
    assert p.discarded and out['c'] == (0.0, 0.0, 0.0, 0.0)
    out = p.run({'col': (1, 2, 3, 4), 'gl_FragCoord': (3.5, 1.5, 0.5, 1.0)})
    assert not p.discarded and out['c'] == (1.0, 2.0, 3.0, 4.0)


def test_texture_calls_the_callback_with_the_coordinate():
    seen = []

    def sample(coord):
        seen.append(coord)
        return (0.25, 0.5, 0.75, 1.0)
    p = G.Program('#version 450\nlayout(location=0) in vec2 uv;\nlayout(binding=0) uniform sampler2D t;\nlayout(location=0) out vec4 c;\nvoid main() { c = texture(t, uv).bgra * 0.5; }\n', features=('texture',))
    assert p.samplers == ['t']
    assert p.run({'uv': (0.5, 0.25)}, sample=sample)['c'] == (0.375, 0.25, 0.125, 0.5)
    assert seen == [(0.5, 0.25)]


def test_driver_uniforms_come_from_the_caller():
    p = G.Program('uniform vec4 u; out vec4 c; void main() { c = u * 2.0; }', features=('uniform',))
    assert p.uniforms == {'u': 4}
    assert p.run({}, uniforms={'u': (0.25, 0.5, 0.0, 1.0)})['c'] == (0.5, 1.0, 0.0, 2.0)
    with pytest.raises(G.Unsupported):
        p.run({})


def test_several_outputs_by_location():
    p = G.Program('layout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c0;\nlayout(location = 1) out vec4 c1;\nvoid main() { c0 = col.bgra; c1 = vec4(0.25, 0.5, 0.75, 1.0); }\n')
    assert p.output_locations == {'c0': 0, 'c1': 1}
    r = p.run({'col': (1, 2, 3, 4)})
    assert r['c0'] == (3.0, 2.0, 1.0, 4.0) and r['c1'] == (0.25, 0.5, 0.75, 1.0)


def test_vertex_builtins():
    p = G.Program('layout(location = 0) in vec4 pos;\nlayout(location = 0) out vec4 col;\nvoid main() { gl_Position = vec4(pos.xy * 0.5, pos.z, 1.0); col = vec4(float(gl_VertexIndex)); }\n', features=('vertex',))
    r = p.run({'pos': (0.5, -0.5, 0.25, 1.0), 'gl_VertexIndex': 2})
    assert r['gl_Position'] == (0.25, -0.25, 0.25, 1.0) and r['col'] == (2.0, 2.0, 2.0, 2.0)


def test_vertex_storage_buffer_tail():
    src = ('layout(std430, binding = 0) readonly buffer VB { vec4 data[]; } vb;\nlayout(location = 0) in vec4 pos;\nlayout(location = 0) out vec4 vcol;\n'
           'void main() { vec4 m = vb.data[9]; vec4 t = vb.data[10]; gl_Position = vec4(m.x * pos.x + m.z * pos.y + t.x, m.y * pos.x + m.w * pos.y + t.y, pos.z, pos.w); vcol = pos; }\n')
    p = G.Program(src, features=('vertex',))
    assert p.buffers == {'vb': ('data', 4)}
    r = p.run({'pos': (0.5, 0.5, 0.5, 1.0)}, buffers={'vb': lambda i: {9: (1.0, 0.0, 0.0, 1.0), 10: (0.25, 0.5, 0.0, 0.0)}[i]})
    assert r['gl_Position'] == (0.75, 1.0, 0.5, 1.0)
    with pytest.raises(G.Unsupported):
        G.Program(src)                                               # storage buffers only with the vertex feature


def test_mix_with_a_bool_selects():
    p = prog('c = vec4(mix(0.25, col.x, col.x > 0.5), mix(0.25, col.y, col.y > 0.5), 0.0, 1.0);')
    assert p.run({'col': (0.75, 0.25, 0, 1)})['c'] == (0.75, 0.25, 0.0, 1.0)

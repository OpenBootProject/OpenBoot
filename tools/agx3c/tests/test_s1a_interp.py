# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S1a / S1b1 / S1c: the fragment-stage model of the interpreter (interp/frag.py) and the expected-colour check against the plain-Python GLSL evaluator (frag/glsl_eval.py).

For every compiled test program: interpreter colour (before the pack: the four floats; after: the packed rgba8 word) on a grid of varying values equals the evaluation of the GLSL source.
The interpreter is the oracle of OUR instructions' semantics, refrast of the generator is the independent oracle for the pictures (tools/agxgen, not here).
"""
import json
import re

import pytest

from test_s1a_common import ALL, CAP, GLSL, agx3c_bin, compiled, frag_bin, listing_of, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import check as CH
from tools.agx3c.frag import glsl_eval as G
from tools.agx3c.interp import frag as FR
from tools.agx3c.interp import fp
from tools.agx3c.interp.errors import Unsupported


def prog(lines):
    from tools.agx3c.interp import textasm
    return textasm.load(list(lines))


# ---------------------------------------------------------------- semantics of the ids, on the CAPTURED programs (no compiler involved)
def captured(item):
    return CAP.snapshot()['programs'][item]['listing']


def test_captured_constant_programs_give_the_colour_of_their_metal_source():
    for item, want in (('code/691bc61bec028d0a', (255, 128, 64, 255)), ('code/6126c706587cdf67', (64, 128, 255, 255))):    # fs_min (1, .5, .25, 1), fs_min2 (.25, .5, 1, 1)
        m = FR.run(captured(item), [3, 4], [5, 6])
        assert [FR.unpack_rgba8(c) for c in m.colour] == [want, want]
        assert m.order == ['pixwait1', 'pixwait2', 'lstcol', 'pixrel']


def test_captured_fs_vary_is_the_identity_on_powers_of_two_w():
    vals = [(0.25, 0.5, 0.75, 1.0), (1.0, 0.0, 0.3, 0.6), (0.9, 0.1, 0.5, 0.2)]
    iws = [1.0, 0.5, 4.0]
    coef = {n + 1: [fp.f2b(G.f32(v[n] * w)) for v, w in zip(vals, iws)] for n in range(4)}
    m = FR.run(captured('code/e903c53751da5bb3'), [0, 1, 2], [0, 0, 0], [fp.f2b(w) for w in iws], coef)
    for i, v in enumerate(vals):
        assert FR.unpack_rgba8(m.colour[i]) == tuple(G.unorm8(G.f32(x)) for x in v)
    assert not m.violations


def test_captured_fs_pos_and_fs_front():
    m = FR.run(captured('code/b350b6bfe17f3b02'), [0, 63, 100], [0, 32, 5])
    for i, (x, y) in enumerate([(0, 0), (63, 32), (100, 5)]):
        assert FR.unpack_rgba8(m.colour[i]) == (G.unorm8((x + 0.5) / 64), G.unorm8((y + 0.5) / 64), 64, 255)
    m = FR.run(captured('code/4af078dad9100bc9'), [0, 1], [0, 0], backface=[0, 1])
    assert [FR.unpack_rgba8(c) for c in m.colour] == [(0, 255, 0, 255), (255, 0, 0, 255)]


def test_unorm8_rounding_is_nearest_even_with_clamp():
    f = lambda x: FR.unorm8(fp.f2b(x))      # noqa: E731
    assert [f(-1.0), f(0.0), f(1.0), f(2.0), f(float('nan'))] == [0, 0, 255, 255, 0]
    assert f(0.5) == 128 and f(0.25) == 64 and f(0.75) == 191     # 127.5 -> 128 (even), 63.75 -> 64, 191.25 -> 191
    assert f(0.5 / 255 * 1.0) == 0 or f(0.5 / 255 * 1.0) == 1       # a tie at 0.5 rounds to even (0) in exact arithmetic, f32 rounding may tip it
    assert f(1.5 / 255) in (1, 2)


def test_only_the_five_proven_codes_have_a_value():
    assert FR.CODES == {0x00: 0.0, 0x10: 0.25, 0x20: 0.5, 0x28: 0.75, 0x30: 1.0}
    with pytest.raises(Unsupported, match='E21.2'):
        FR.run(['op10256 R0L, #0x40, #0x4, #0x18, #0x20', 'op10256 R0H, #0x0, #0x4, #0x10, #0x30', 'op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc',
                'op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0x20c', 'op706 #0x0'], [0], [0])


def test_unsupported_forms_raise_instead_of_guessing():
    base = ['op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc', 'op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0x20c', 'op706 #0x0']
    with pytest.raises(Unsupported, match='mode'):
        FR.run(['op10256 R0L, #0x40, #0x5, #0x30, #0x20'] + base, [0], [0])           # snorm8 mode: no proven shape
    with pytest.raises(Unsupported, match='write mask'):
        FR.run(['op10256 R0L, #0x40, #0x4, #0x30, #0x20', 'op10256 R0H, #0x0, #0x4, #0x10, #0x30', 'op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc',
                'op13971 R0, #0x10, #0x30, #0x0, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0x20c', 'op706 #0x0'], [0], [0])


# ---------------------------------------------------------------- the compiled programs against the GLSL source
pytestmark_compiled = [needs_bb, needs_glslang]


@pytest.mark.parametrize('name', sorted(ALL))
@needs_bb
@needs_glslang
def test_interpreter_colour_equals_the_glsl_evaluation(frag_bin, name):
    m = compiled(name)
    src = (GLSL / (name + '.frag')).read_text()
    exact = name in ('fs_min', 'fs_const', 'fs_min2', 'fs_layer', 't0_const', 'const_other', 'fs_vary', 'vary_swizzle', 'fs_front', 'fs_pos', 'branch')
    lo, hi = (0.0, 1.0)
    r = CH.check(src, listing_of(m), m, nsamples=96, tol=0 if exact else 1, lo=lo, hi=hi)
    assert r['count'] == 0, r['mismatches']
    assert r['worst_byte_diff'] <= (0 if exact else 1)


@needs_bb
@needs_glslang
def test_out_of_range_varyings_clamp_like_the_source(frag_bin):
    m = compiled('vary_half')
    src = (GLSL / 'vary_half.frag').read_text()
    r = CH.check(src, listing_of(m), m, nsamples=64, tol=1, lo=-1.0, hi=3.0)
    assert r['count'] == 0, r['mismatches']


@needs_bb
@needs_glslang
def test_branch_and_loop_run_with_diverging_lanes(frag_bin):
    """a pixel group where lanes take both arms (branch) and every lane runs the loop: the same colour as the source for each pixel"""
    for name in ('branch', 'loop'):
        m = compiled(name)
        r = CH.check((GLSL / (name + '.frag')).read_text(), listing_of(m), m, nsamples=96, tol=1)
        assert r['count'] == 0, (name, r['mismatches'])
    assert re.search(r'op602', open(compiled('branch')['files']['listing']).read()) and re.search(r'op478', open(compiled('loop')['files']['listing']).read())

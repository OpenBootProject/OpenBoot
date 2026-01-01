# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1 linkage rules, each one a rule with a corpus test: ldshdr size class, outputs_word from the uvst count, code record layout and 0x40 padding, refusals of the blocked features."""
import json
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))

from tools.agxgen import blobstore, glslmini, s1  # noqa: E402

need_store = pytest.mark.skipif(not os.path.isdir(blobstore.PAYLOAD_DIR), reason='blob store payloads absent')


def _bb():
    from tools.agx3c.asm import blackbox as BB
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)
    return BB


# ---------------------------------------------------------------- rule ldshdr_size_class
@need_store
def test_rule_ldshdr_size_class_every_site_of_the_store():
    """byte 2 of the ldshdr instruction = 0x40 | class << 3, class = min(3, size / 128 - 1): every site of the blob store (169 of 169 today; the design counted 166 before the rb sets)"""
    st = blobstore.Store().load()
    n = exceptions = 0
    classes = set()
    for name, m in st.items.items():
        if m['family'] != 'esl':
            continue
        b = st.payload(name)
        for off, kind, role, target, item, io in m['sites']:
            if kind != 'shdr' or not item or not item.startswith('code/'):
                continue
            n += 1
            size = len(st.payload(item))
            classes.add(size // 128 - 1 if size // 128 - 1 < 3 else 3)
            if b[off + 2] != 0x40 | min(3, size // 128 - 1) << 3:
                exceptions += 1
    assert n >= 166 and exceptions == 0, (n, exceptions)
    assert classes == {0, 1, 2, 3}                      # every class of the scale is exercised by the corpus


def test_rule_ldshdr_size_class_is_the_function_substitute_fragment_uses():
    assert [s1.class_byte(n) for n in (0x80, 0xc0, 0x100, 0x140, 0x180, 0x1c0, 0x200, 0x5fc0)] == [0x40, 0x40, 0x48, 0x48, 0x50, 0x50, 0x58, 0x58]


# ---------------------------------------------------------------- rule code_record (layout + 0x40 padding)
@need_store
def test_rule_code_record_reproduces_every_captured_fragment_and_vertex_record():
    """+0 u16 size, +0x40 preamble block, +0x80 main program, zeros to a multiple of 0x40: code_record(split_record(rec)) == rec for every ldshdr-reached record at +0x80 except the
    four records with stale bytes after `end` (r2_t_2pso_*)"""
    st = blobstore.Store().load()
    recs = set()
    for name, m in st.items.items():
        if m['family'] == 'esl':
            recs |= {item for off, kind, role, target, item, io in m['sites'] if kind == 'shdr' and item and item.startswith('code/') and io == s1.MAIN_OFF}
    ok, stale = 0, []
    for item in sorted(recs):
        rec = st.payload(item)
        assert len(rec) % s1.REC_GRAN == 0 and len(rec) >= 0x80
        try:
            pre, main = s1.split_record(rec)
        except AssertionError:
            stale.append(item)
            continue
        assert s1.code_record(main, pre) == rec, item
        assert not any(rec[s1.MAIN_OFF + len(main):])              # padding: zeros up to the record size
        assert len(rec) - (s1.MAIN_OFF + len(main)) < s1.REC_GRAN   # and no more than one granule of it
        ok += 1
    assert ok >= 90 and len(stale) <= 4, (ok, stale)


# ---------------------------------------------------------------- rule outputs_word
def test_outputs_word_function():
    assert [s1.outputs_word(n) for n in (4, 6, 8, 36)] == [0x404, 0x606, 0x808, 0x2424]
    assert s1.uvst_count('0 op1 R0\n6 op17766 x\n10 op17766 y\n16 <undecodable>\n20 op706 #0x0\n24 op17766 z\n') == 2


@need_store
def test_rule_outputs_word_from_the_uvst_count_of_every_pipeline():
    """vertex launch outputs_word = n | n << 8 with n = uvst before the first end of the vertex program: 227 of 227 pipelines (25 distinct vertex records)"""
    BB = _bb()
    st = blobstore.Store().load()
    cache = {}
    n = 0
    for fn in sorted(os.listdir(blobstore.MANIFEST_DIR + '/scenes')):
        sc = json.load(open(os.path.join(blobstore.MANIFEST_DIR, 'scenes', fn)))
        for p in sc['pipelines']:
            if not p.get('vs_code'):
                continue
            name = sc['items'][p['vs_code']]['name']
            if name not in cache:
                rec = st.payload(name)
                main = rec[s1.MAIN_OFF:].rstrip(b'\0') + b'\0\0\0'
                main += b'\0' * (len(main) % 2)
                cache[name] = s1.uvst_count(BB._run(['dis', main.hex()]))
            assert p['vertex_launch']['outputs_word'] == s1.outputs_word(cache[name]), (fn, name)
            n += 1
    assert n >= 227


# ---------------------------------------------------------------- refusals of the blocked features
def _desc(fs_source, bindings=()):
    return {'pipelines': [{'fs': 'f'}], 'shaders': {'f': {'source': fs_source}}, 'draws': [{'bindings': list(bindings)}]}


@pytest.mark.parametrize('src,feature,qid', [
    ('fragment float4 f(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }', 'texture', 'E21.1'),
    ('struct O { float4 c [[color(0)]]; float d [[depth(any)]]; }; fragment O f() { O o; return o; }', 'depth output', 'E21.1'),
    ('fragment float4 f(VOut in [[stage_in]]) { if (in.col.x > 0.5) discard_fragment(); return in.col; }', 'discard', 'E21.1'),
    ('fragment float4 f(const device float4 *u [[buffer(0)]]) { return u[0]; }', 'fragment uniform buffer', 'Q24.2'),
])
def test_blocked_features_are_refused_with_their_question_ids(src, feature, qid):
    with pytest.raises(s1.Blocked) as e:
        s1.check_supported(_desc(src))
    assert feature in str(e.value) and qid in str(e.value)


def test_fragment_buffer_binding_is_refused_even_without_a_source_marker():
    with pytest.raises(s1.Blocked) as e:
        s1.check_supported(_desc('fragment float4 f() { return float4(1); }', [{'stage': 'fragment', 'kind': 'buffer'}]))
    assert 'Q24.2' in str(e.value)


def test_plain_varying_and_constant_fragments_are_accepted():
    s1.check_supported(_desc('fragment float4 f(VOut in [[stage_in]]) { return in.col.bgra; }'))
    s1.check_supported(_desc('fragment float4 f() { return float4(1.0f, 0.5f, 0.25f, 1.0f); }'))


def test_vertex_code_is_refused():
    with pytest.raises(s1.Blocked) as e:
        s1.refuse('vertex code')
    assert 'E21.1' in str(e.value) and 'Q24.1' in str(e.value)


@need_store
def test_substitute_fragment_refuses_a_blocked_base_scene():
    st = s1.OverlayStore(blobstore.Store().load())
    d = json.load(open(os.path.join(blobstore.SCENES_DIR, 'r_discard.json')))
    with pytest.raises(s1.Blocked) as e:
        s1.substitute_fragment(st, 'r_discard', 'x', d, b'\0' * 0x1c0)
    assert 'E21.1' in str(e.value)
    d = json.load(open(os.path.join(blobstore.SCENES_DIR, 'r_tex_nearest.json')))
    with pytest.raises(s1.Blocked):
        s1.substitute_fragment(st, 'r_tex_nearest', 'x', d, b'\0' * 0x140)


@pytest.mark.parametrize('glsl,qid', [
    ('out vec4 c; void main() { c = texture(s, vec2(0.0)); }', 'E21.1'),
    ('out vec4 c; void main() { discard; }', 'E21.1'),
    ('out vec4 c; void main() { gl_FragDepth = 0.5; c = vec4(1.0); }', 'E21.1'),
    ('uniform vec4 u; out vec4 c; void main() { c = u; }', 'Q24.2'),
])
def test_glsl_evaluator_refuses_with_question_ids(glsl, qid):
    with pytest.raises(glslmini.Unsupported) as e:
        glslmini.Program(glsl).run({})
    assert qid in str(e.value)

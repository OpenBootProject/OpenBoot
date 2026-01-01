# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S2-4 texture and S2-5 discard (templates from captured blocks), the products table (S2-6 pair included): the s2 design, docs/FRAGMENT.md section 10."""
import json
import re

import pytest

from test_s2a_common import CAP, GLSL, SCRATCH, agx3c_bin, frag_bin, listing_lines, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import s2products as S
from tools.agx3c.frag import tmpl as T
from tools.agx3c.frag import vertex as V

pytestmark = [needs_bb, needs_glslang]
_cache = {}


def frag(name):
    if name not in _cache:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        _cache[name] = C.compile_fragment(str(GLSL / (name + '.frag')), 'rgba8_unorm', str(SCRATCH / 'tmpl' / name), name=name)
    return _cache[name]


def lines(m):
    return [l.split(';')[0].strip() for l in open(m['files']['listing']).read().splitlines() if l.split(';')[0].strip()]


# ---------------------------------------------------------------- texture
def test_texture_ctl_re_emits_the_captured_record_byte_for_byte(frag_bin):
    m = frag('tex_ctl')
    rec = open(m['files']['record'], 'rb').read()
    assert m['byte_exact_vs_capture'] == {'capture': T.TEX_ITEM, 'program_equal': True, 'record_equal': True}
    if CAP.available():
        assert rec == CAP.payload(T.TEX_ITEM)
    assert m['byte_sources']['capture_verbatim_instructions'] == 2 and m['byte_sources']['blackbox_instructions'] == 6 and m['byte_sources']['template_instructions'] == 6
    assert [v['text'][:12] for v in m['verbatim']] == ['op3280 U0/4,', 'op3280 U1/4,'] and all('E21.1' in v['reason'] for v in m['verbatim'])


def test_sample_text_of_the_knowledge_db_assembles_to_the_captured_bytes():
    sn = CAP.snapshot()['programs'][T.TEX_ITEM]
    main = bytes.fromhex(sn['main'])
    assert BB.tool_asm(T.SMP_TEXT + '\n') == main[62:84]
    assert BB.tool_dis(main[62:84])[0].op is None            # E21.5: dis cannot decode it (why the text comes from the knowledge DB)


def test_texture_own_code_follows_the_sample_with_the_wait_and_checks_against_the_glsl_evaluator(frag_bin):
    for name in ('tex_bgra_half', 'tex_mix'):
        m = frag(name)
        ls = lines(m)
        i = [k for k, l in enumerate(ls) if l.startswith('op15677')][0]
        # the template is the captured prefix, unchanged
        cap = [l.split(';')[0].strip() for l in CAP.snapshot()['programs'][T.TEX_ITEM]['listing'][:7]]
        assert ls[:7] == cap and ls[7] == T.SMP_TEXT
        # the first reader of the sample result waits for the sample's token 1 (bit 24)
        first = next(l for l in ls[i + 1:] if re.search(r'\bR[0-3]\b', l))
        assert int(first.split(',')[1].strip()[1:], 0) & 0x1000000
        assert m['host_check']['mismatches'] == 0 and m['host_check']['values'] == 96
        assert ls[-4:] == ['op14764 #0x0, #0x2, #0xc', ls[-3], 'op14763 #0x0, #0x20c', 'op706 #0x0'] and ls.count('op14764 #0x0, #0x1, #0x200') == 1
        assert not any(l.startswith(('op612', 'op3280')) for l in ls[i + 1:])        # the compiler writes no uniform destination
    assert frag('tex_mix')['varyings'] == [{'slot': 1, 'location': 0, 'component': 0}, {'slot': 2, 'location': 0, 'component': 1}]


def test_texture_json_lists_texture_sampler_formats_and_byte_sources(frag_bin):
    m = frag('tex_bgra_half')
    t = m['textures'][0]
    assert t['binding'] == 0 and t['dimension'] == '2d' and 'bc1' in t['formats_with_hardware_precedent'] and 'rgba8_unorm' in t['formats_with_hardware_precedent']
    assert m['samplers'] == [{'binding': 0, 'combined_with_texture': 0}] and m['sample_result_registers'] == [0, 1, 2, 3]
    assert m['kind'] == 'texture' and m['base_capture'] == T.TEX_ITEM
    srcs = {r['byte_source'] for r in m['precedent']['per_instruction']}
    assert srcs == {'template', 'capture-verbatim', 'blackbox'}


def test_write_after_sample_waits_too(frag_bin):
    """tex_mix loads a constant into R3 (the sample's alpha register, never read): the ldimm must wait for the sample, or the sample would overwrite it"""
    ls = lines(frag('tex_mix'))
    k = [i for i, l in enumerate(ls) if l.startswith('op15677')][0]
    assert ls[k + 1].startswith('op12715 R3') and int(ls[k + 1].split(',')[1].strip()[1:], 0) & 0x1000000


@pytest.mark.parametrize('name,why', [('tex_uv2_refused', 'E23.1'), ('tex_vary_refused', 'E23.1')])
def test_texture_refusals(frag_bin, name, why, tmp_path):
    with pytest.raises(C.Refused, match=why):
        C.compile_fragment(str(GLSL / (name + '.frag')), 'rgba8_unorm', str(tmp_path), name=name)
    assert not list(tmp_path.glob('*'))


def test_other_texture_instructions_and_formats_are_refused(frag_bin, tmp_path):
    p = tmp_path / 'lod.frag'
    p.write_text('#version 450\nlayout(location = 0) in vec2 uv;\nlayout(binding = 0) uniform sampler2D tex;\nlayout(location = 0) out vec4 c;\nvoid main() { c = textureLod(tex, uv, 1.0); }\n')
    with pytest.raises(C.Refused, match='texture'):
        C.compile_fragment(str(p), 'rgba8_unorm', str(tmp_path / 'o'), name='lod')
    with pytest.raises(C.Refused, match='render target format'):
        C.compile_fragment(str(GLSL / 'tex_ctl.frag'), 'rgba16f', str(tmp_path / 'o'), name='x')


def test_texture_without_the_template_flag_stays_refused_in_the_back_end(frag_bin, tmp_path):
    import subprocess
    import os
    spv = tmp_path / 't.spv'
    subprocess.run([C.GLSLANG, '-V', '--target-env', 'vulkan1.1', '-S', 'frag', str(GLSL / 'tex_ctl.frag'), '-o', str(spv)], check=True, capture_output=True)
    r = subprocess.run([C.agx3c_bin(), 'fragment', str(spv), '--rt-format', 'rgba8_unorm'], capture_output=True, text=True)
    assert r.returncode == 1 and 'E21.1' in r.stderr


def test_texture_host_check_has_teeth(frag_bin):
    from tools.agx3c.frag import check as CH
    m = frag('tex_bgra_half')
    info = {'varyings': m['varyings'], 'uniforms': []}
    src = open(str(GLSL / 'tex_bgra_half.frag')).read()
    assert CH.check(src, lines(m), info, texfn=T.default_texfn)['count'] == 0
    ls = lines(m)
    bad = [re.sub(r'^(op10246 R\dL, #0x0, #0x4,) (R\d), (#0x10), (R\d), (#0x10)$', r'\1 \4, \3, \2, \5', l) for l in ls]
    assert bad != ls and CH.check(src, bad, info, texfn=T.default_texfn)['count'] > 0


# ---------------------------------------------------------------- discard
def test_discard_ctl_re_emits_the_captured_record_byte_for_byte(frag_bin):
    m = frag('discard_ctl')
    rec = open(m['files']['record'], 'rb').read()
    assert m['byte_exact_vs_capture'] == {'capture': T.DISCARD_ITEM, 'program_equal': True, 'record_equal': True}
    if CAP.available():
        assert rec == CAP.payload(T.DISCARD_ITEM)
    assert m['byte_sources']['capture_verbatim_instructions'] == 1 and m['verbatim'][0]['text'].startswith('op612 U0/4')
    assert m['discard']['bit'] == 2 and m['schedule']['adopted_from_capture'] == T.DISCARD_ITEM + ' (tail)'


def test_discard_own_bit_test_changes_one_immediate_and_nothing_else(frag_bin):
    a, b = lines(frag('discard_ctl')), lines(frag('discard_bit3'))
    diff = [(x, y) for x, y in zip(a, b) if x != y]
    assert len(a) == len(b) and diff == [('op17195 R0L, #0x20, #0x0, R0L, #0x10, #0x2, #0x20', 'op17195 R0L, #0x20, #0x0, R0L, #0x10, #0x3, #0x20')]
    m = frag('discard_bit3')
    assert m['discard']['bit'] == 3 and m['byte_sources']['template_patched_instructions'] == 1
    assert any('& 8u' in u or '8u' in u for u in m['unproven']) and any('E23.6' in u for u in m['unproven'])
    # the verbatim coverage copy is still the capture's
    assert bytes.fromhex(m['verbatim'][0]['bytes']) == bytes.fromhex(CAP.snapshot()['programs'][T.DISCARD_ITEM]['main'])[m['verbatim'][0]['main_offset']:][:m['verbatim'][0]['length']]


def test_discard_refusals(frag_bin, tmp_path):
    with pytest.raises(C.Refused, match='E23.6'):
        C.compile_fragment(str(GLSL / 'discard_cond_refused.frag'), 'rgba8_unorm', str(tmp_path), name='x')
    p = tmp_path / 'two.frag'
    p.write_text('#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c;\nvoid main() { if ((((uint(gl_FragCoord.x)) ^ (uint(gl_FragCoord.y))) & 6u) != 0u) discard; c = col; }\n')
    with pytest.raises(C.Refused, match='single bit'):
        C.compile_fragment(str(p), 'rgba8_unorm', str(tmp_path / 'o'), name='two')
    assert not list((tmp_path / 'o').glob('*')) if (tmp_path / 'o').exists() else True


def test_discard_stays_refused_in_the_plain_back_end(frag_bin, tmp_path):
    import subprocess
    spv = tmp_path / 'd.spv'
    subprocess.run([C.GLSLANG, '-V', '--target-env', 'vulkan1.1', '-S', 'frag', str(GLSL / 'discard_ctl.frag'), '-o', str(spv)], check=True, capture_output=True)
    r = subprocess.run([C.agx3c_bin(), 'fragment', str(spv), '--rt-format', 'rgba8_unorm'], capture_output=True, text=True)
    assert r.returncode == 1 and 'discard' in r.stderr


# ---------------------------------------------------------------- the products table
def test_products_table_builds_and_every_row_is_consistent(frag_bin):
    out = SCRATCH / 'products'
    rows = S.build(str(out))
    assert set(rows) == {d[0] for d in S.PRODUCTS}
    refused = {n for n, r in rows.items() if r['status'] == 'refused'}
    assert refused == {'fcmp_le_refused', 'fcmp_eq_refused', 'mrt2_own', 'vs_ubo_refused', 'tex_uv2_refused', 'tex_vary_refused', 'discard_cond_refused'}
    for d in S.PRODUCTS:
        if d[5]:
            assert rows[d[0]]['cites'] == d[5]
    exact = {n for n, r in rows.items() if r['status'] == 'ok' and r['byte_exact_vs_capture'] and r['byte_exact_vs_capture']['record_equal']}
    assert exact == {'mrt4_ctl', 'vs_tri_ctl', 'vs_uv_ctl', 'vs_col_ctl', 'vs_coluv_ctl', 'tex_ctl', 'discard_ctl'}
    for n, r in rows.items():
        if r['status'] != 'ok':
            continue
        bs = r['byte_sources']
        assert bs['capture_verbatim_instructions'] == len(r.get('verbatim') or []) if r['stage'] == 'vertex' else True
        rec = open(r['files']['record'], 'rb').read()
        j = json.load(open(r['files']['json']))
        assert len(rec) == r['record_size'] == j['record_size'] and 'unproven' in j and j['precedent']['instructions'] == j['ninstr'] or r['stage'] == 'fragment'
        assert all('byte_source' in x for x in j['precedent']['per_instruction'])
    pj = json.load(open(out / 'products.json')) if (out / 'products.json').exists() else None
    assert pj is None or set(pj) <= set(rows)
    assert rows['pair_vs']['pair'] == rows['pair_fs']['pair']
    # the verbatim rule: only the vertex copies, the texture staging and the coverage copy are verbatim
    ids = set()
    for n, r in rows.items():
        for v in (r.get('verbatim') or []):
            ids.add(v['text'].split()[0])
    assert ids <= {'op612', 'op3280'}

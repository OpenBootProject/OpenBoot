# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S2-3 (vertex stage) and S2-6 (the both-ours pair), the s2 design: the body is compiler output between a fetch template and a captured output block (docs/VERTEX.md)."""
import json
import re
from pathlib import Path

import pytest

from test_s2a_common import CAP, GLSL, SCRATCH, agx3c_bin, frag_bin, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import s2products as S
from tools.agx3c.frag import tier as TIER
from tools.agx3c.frag import vcaptures as VC
from tools.agx3c.frag import vertex as V

pytestmark = [needs_bb, needs_glslang]
SPIKE = Path(__file__).parent / 'data' / 's2_vs_spike_own.vs.s'
_cache = {}


def vert(name, **kw):
    key = (name, tuple(sorted(kw.items())))
    if key not in _cache:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        _cache[key] = V.compile_vertex(str(GLSL / (name + '.vert')), str(SCRATCH / 'vertex' / name), name=name, **kw)
    return _cache[key]


def text_lines(meta):
    return [l.split(';')[0].strip() for l in open(meta['files']['listing']).read().splitlines() if l.split(';')[0].strip()]


CTL = {'vs_tri_ctl': 'code/8fa00e6ba853a9fe', 'vs_uv_ctl': 'code/dba086f48e3cc0ae', 'vs_col_ctl': 'code/c090d9489102e05c', 'vs_coluv_ctl': 'code/4e5e44df53aa4cdc'}


def test_vertex_snapshot_has_the_captured_programs_and_their_dis_is_current():
    snap = VC.snapshot()['programs']
    assert len(snap) == 24 and set(CTL.values()) <= set(snap)
    for item in CTL.values():
        main = bytes.fromhex(snap[item]['main'])
        assert [x.text for x in BB.tool_dis(main)] == [l.split('  ;')[0].strip() for l in snap[item]['listing']], 'snapshot is stale: python3 -m tools.agx3c.frag.vcaptures'


def test_vertex_precedent_db_is_the_snapshot():
    assert json.dumps(TIER.build_vertex_db(), sort_keys=True) == json.dumps(TIER.load_vertex_db(), sort_keys=True), 'tests/data/vertex_precedent_db.json is stale: python3 -m tools.agx3c.frag.tier build'


@pytest.mark.parametrize('name', sorted(CTL))
def test_identity_vertex_shaders_re_emit_the_captured_record_byte_for_byte(frag_bin, name):
    m = vert(name)
    item = CTL[name]
    assert m['base_capture'] == item
    rec = open(m['files']['record'], 'rb').read()
    assert rec == bytes.fromhex(VC.snapshot()['programs'][item]['record'])
    if CAP.available():
        assert rec == CAP.payload(item)
    assert m['byte_exact_vs_capture'] == {'capture': item, 'program_equal': True, 'record_equal': True}
    bs = V.base(item)
    nverb = sum(1 for i in bs.ins if i.op == 612)
    assert m['byte_sources']['capture_verbatim_instructions'] == nverb == len(m['verbatim'])
    assert m['byte_sources']['template_instructions'] == len(bs.fetch) and m['ninstr'] == len(bs.ins)
    assert m['outputs'] == len(bs.uvst) and m['outputs_word'] == m['outputs'] | m['outputs'] << 8      # outputs_word = n | n << 8 (227 of 227 captured launches)


def test_the_spike_listing_is_reproduced_from_glsl(frag_bin):
    m = vert('vs_tri_scale')
    want = [l.split(';')[0].strip() for l in open(SPIKE).read().splitlines() if l.split(';')[0].strip()]
    assert text_lines(m) == want
    # the black box bytes of the own program: 98 -> 116 bytes, record size unchanged
    assert m['main_size'] == 116 and m['record_size'] == 0x100 and not m['record_size_differs_from_base']
    assert m['byte_sources']['capture_verbatim_instructions'] == 4 and m['byte_sources']['blackbox_instructions'] == 7
    assert m['wait_bits_added'] == [{'body_index': 0, 'token': 8}]


def test_verbatim_instructions_are_exactly_the_captured_copies(frag_bin):
    for name in ('vs_tri_scale', 'vs_col_swap', 'vs_col_mat2'):
        m = vert(name)
        cap = V.base(m['base_capture'])
        rec = open(m['files']['record'], 'rb').read()
        for v in m['verbatim']:
            assert v['text'].startswith('op612 U') and v['capture_item'] == m['base_capture']
            assert bytes.fromhex(v['bytes']) == cap.main[v['main_offset']:v['main_offset'] + v['length']]
            assert rec[v['program_offset']:v['program_offset'] + v['length']] == bytes.fromhex(v['bytes'])
            assert 'E21.1' in v['reason'] and v['record_offset'] == v['main_offset'] + 0x80
        # the whole output block is the capture's, byte for byte
        main = rec[0x80:0x80 + m['main_size']]
        assert main[-(len(cap.main) - cap.block_off):] == cap.main[cap.block_off:]
        # nothing else is verbatim: no other row says capture-verbatim
        assert {r['byte_source'] for r in m['precedent']['per_instruction']} <= {'template', 'blackbox', 'capture-verbatim'}
        assert sum(1 for r in m['precedent']['per_instruction'] if r['byte_source'] == 'capture-verbatim') == len(m['verbatim'])


def test_listing_marks_every_byte_source(frag_bin):
    ls = open(vert('vs_col_swap')['files']['listing']).read().splitlines()
    assert sum('CAPTURE-VERBATIM' in l for l in ls) == 8 and sum(l.endswith('; template') for l in ls) == 4


def test_swapped_varyings_use_the_register_swap_and_the_interpreter_agrees(frag_bin):
    m = vert('vs_col_swap')
    body = [l for l in text_lines(m) if not l.startswith(('op14980', 'op11721', 'op13588', 'op612', 'op17766', 'op706'))]
    assert len(body) == 3 and all(l.startswith('op606') for l in body), body            # a swap through one temporary: 3 copies (op606, 4 bytes each)
    assert m['host_check']['mismatches'] == 0 and m['host_check']['values'] >= 900
    assert m['moves_as_op606'] == 3
    mu = vert('vs_coluv_swap')
    assert mu['host_check']['mismatches'] == 0 and mu['base_capture'] == 'code/4e5e44df53aa4cdc'


def test_matrix_from_the_buffer_tail(frag_bin):
    m = vert('vs_col_mat2')
    assert m['host_check']['mismatches'] == 0 and m['buffer_slots'] == 1
    assert m['record_size_differs_from_base'] and m['record_size'] == 0x1c0 and m['base_record_size'] == 0x140
    assert any('Q27.2' in u for u in m['unproven']) and any('Q24.4' in u for u in m['unproven'])
    assert sum(1 for l in text_lines(m) if l.startswith('op13582')) == 2                 # two 16-byte loads: elements 9 and 10 (bytes 0x90, 0xa0)
    assert 'storage-buffer element' in m['layout']['buffer_binding_0']


# ---------------------------------------------------------------- validator rules have teeth
def _compose(name='vs_tri_scale'):
    m = vert(name)
    bs = V.base(m['base_capture'])
    lines = text_lines(m)
    nf, nb = len(bs.fetch), len(lines) - len(bs.ins)
    body = [V.parse_text(l) for l in lines[nf:nf + nb]]
    return bs, body


def test_validator_rejects_a_changed_verbatim_copy(frag_bin):
    bs, body = _compose()
    main, rows = V.compose(bs, body)
    rec, _ = V.vertex_record(bs, main)
    assert V.validate(bs, body, rows, main, rec) == []
    k = [i for i, r in enumerate(rows) if r['source'] == 'capture-verbatim'][0]
    bad = bytearray(rows[k]['bytes'])
    bad[2] ^= 0x20                                     # a token bit
    rows[k]['bytes'] = bytes(bad)
    main2 = b''.join(r['bytes'] for r in rows)
    assert any(f.startswith('verbatim') for f in V.validate(bs, body, rows, main2, rec))


def test_validator_rejects_a_u_destination_in_the_body(frag_bin):
    bs, body = _compose()
    body = body + [(612, ('U9/4', '#0x0', '#0x100000', 'R0', '#0x10'))]
    main, rows = V.compose(bs, body)
    rec, _ = V.vertex_record(bs, main)
    assert any(f.startswith('noU') for f in V.validate(bs, body, rows, main, rec))


def test_validator_rejects_a_missing_fetch_wait(frag_bin):
    bs, body = _compose()
    op, toks = body[0]
    toks = list(toks)
    toks[1] = '#0x20'                                  # drop the wait bit of the first reader of the fetched quad
    body[0] = (op, tuple(toks))
    main, rows = V.compose(bs, body)
    rec, _ = V.vertex_record(bs, main)
    assert any(f.startswith('waits') for f in V.validate(bs, body, rows, main, rec))


def test_host_check_has_teeth(frag_bin):
    m = vert('vs_tri_scale')
    bs = V.base(m['base_capture'])
    lines = text_lines(m)
    src = open(str(GLSL / 'vs_tri_scale.vert')).read()
    assert V.host_check(src, lines, bs)['count'] == 0
    bad = [l.replace('op3312 R1, #0x20, R1, #0x10, R2, #0x0', 'op3312 R1, #0x20, R1, #0x10, R3, #0x0') for l in lines]
    assert bad != lines and V.host_check(src, bad, bs)['count'] > 0


def test_waits_on_writes_of_pending_load_registers(frag_bin):
    bs = V.base('code/8fa00e6ba853a9fe')
    body = [(574, ('R1', '#0x0'))]                      # writes R1 while the fetch of R0..R3 is in flight: it must carry the wait
    assert V.add_fetch_waits(body, bs) == [(0, 8)]
    assert int(body[0][1][1][1:], 0) & 0x80000000


# ---------------------------------------------------------------- refusals
def test_uniform_buffer_binding_is_refused_with_q27_1(frag_bin, tmp_path):
    with pytest.raises(C.Refused, match='Q27.1'):
        V.compile_vertex(str(GLSL / 'vs_ubo_refused.vert'), str(tmp_path), name='x')
    assert not list(tmp_path.glob('*'))


def _src(tmp_path, text, name='t'):
    p = tmp_path / (name + '.vert')
    p.write_text(text)
    return str(p)


def test_attribute_the_base_does_not_fetch_is_refused(frag_bin, tmp_path):
    src = _src(tmp_path, '#version 450\nlayout(location = 0) in vec4 pos;\nlayout(location = 1) in vec4 col;\nvoid main() { gl_Position = pos + col; }\n')
    with pytest.raises(C.Refused, match='not fetched by the base'):
        V.compile_vertex(src, str(tmp_path / 'o'), name='t')


def test_unwritten_or_unexported_outputs_are_refused(frag_bin, tmp_path):
    with pytest.raises(C.Refused, match='undefined|does not write it'):
        V.compile_vertex(_src(tmp_path, '#version 450\nlayout(location = 0) in vec4 pos;\nlayout(location = 0) out vec4 v;\nvoid main() { gl_Position = pos; }\n', 'a'), str(tmp_path / 'o'), name='a')
    with pytest.raises(C.Refused, match='varying location'):
        V.compile_vertex(_src(tmp_path, '#version 450\nlayout(location = 0) in vec4 pos;\nlayout(location = 3) out vec4 v;\nvoid main() { gl_Position = pos; v = pos; }\n', 'b'), str(tmp_path / 'o'), name='b')
    with pytest.raises(C.Refused, match='control flow'):
        V.compile_vertex(_src(tmp_path, '#version 450\nlayout(location = 0) in vec4 pos;\nvoid main() { if (floatBitsToInt(pos.x) > 0) gl_Position = pos; else gl_Position = -pos; }\n', 'c'), str(tmp_path / 'o'), name='c')


def test_point_size_is_refused(frag_bin, tmp_path):     # gaps item 1: gl_VertexIndex is lowered now (SR_VERTEXID, tests/test_gaps_vertex_id.py); point size still has no output slot
    with pytest.raises(C.Refused, match='vertex output slot|vertex intrinsic'):
        V.compile_vertex(_src(tmp_path, '#version 450\nlayout(location = 0) in vec4 pos;\nvoid main() { gl_Position = pos; gl_PointSize = 4.0; }\n', 'd'), str(tmp_path / 'o'), name='d')


def test_vertex_compile_has_no_uniform_destination_instruction_from_the_compiler(frag_bin):
    for name in ('vs_tri_scale', 'vs_col_swap', 'vs_col_mat2', 'vs_coluv_swap'):
        m = vert(name)
        assert all(r['text'].split()[0] != 'op612' or r['byte_source'] == 'capture-verbatim' for r in m['precedent']['per_instruction'])


# ---------------------------------------------------------------- S2-6 the pair
def test_pair_is_compatible_and_documented_in_both_jsons(frag_bin):
    out = SCRATCH / 'pair'
    rows = {}
    for d in (S.PAIR_VERTEX, [x for x in S.TEXTURE_PRODUCTS if x[0] == 'pair_fs'][0]):
        rows[d[0]] = S.build_fragment(str(out), d) if d[1] == 'fragment' else V.build_product(str(out), d)
    S.build_pair(str(out), rows)
    vj, fj = json.load(open(rows['pair_vs']['files']['json'])), json.load(open(rows['pair_fs']['files']['json']))
    assert S.check_pair(vj, fj) == [] and vj['pair'] == fj['pair']
    assert [v['fragment_slot'] for v in vj['pair']['varyings']] == [1, 2, 3, 4] and [v['vertex_output_index'] for v in vj['pair']['varyings']] == [4, 5, 6, 7]
    assert vj['base_capture'] == 'code/c090d9489102e05c' and fj['source_sha256']
    # an incompatible fragment is detected
    fj2 = dict(fj, varyings=fj['varyings'][:3])
    assert S.check_pair(vj, fj2)

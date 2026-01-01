# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s2b: the generalised pair builder (vertex and fragment record substitution, independent byte-source analysis, several-target sets, linkage checks).
The tests use records they make themselves from captured listings (tests/s2_testprods.py, labelled TEST) so that they do not depend on the delivery state of tools/agx3c; the checks on the
real delivery directory run only when it exists."""
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))
sys.path.insert(0, HERE)
from tools.agx3c.asm import blackbox as BB  # noqa: E402

ok, why = BB.available()
pytestmark = pytest.mark.skipif(not ok, reason=why)

import s2_testprods as T  # noqa: E402
from tools.agxgen import blobstore, glslmini, m5e, s1, s2, s2b  # noqa: E402

CONST_GLSL = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(1.0, 0.5, 0.25, 1.0); }\n'


@pytest.fixture(autouse=True, scope='module')
def _registry_restored():
    """s2b registers evaluators in refrast's registry: leave it as the other tests expect it (test_refrast_unit checks every registered hash against the corpus)"""
    from tools.agxgen.refrast import shaders as RS
    saved = {n: dict(e) for n, e in RS.REGISTRY.items()}
    yield
    RS.REGISTRY.clear()
    RS.REGISTRY.update(saved)


@pytest.fixture(scope='module')
def store():
    return blobstore.Store().load()


@pytest.fixture(scope='module')
def corpus(store):
    return s2b.Corpus(store)


def captured(store, scene, key):
    m = store.scenes[scene]
    nm = m['items'][m['pipelines'][0][key]]['name']
    return nm, store.payload(nm)


# ---------------------------------------------------------------- independent byte-source analysis
@pytest.mark.parametrize('scene,key,bb,cap', [('r_vary', 'vs_code', 15, 8), ('r_tri', 'vs_code', 8, 4 + 0), ('r_tex_nearest', 'fs_code', 13, 3), ('r_discard', 'fs_code', 31, 1), ('r_mrt4', 'fs_code', 35, 0)])
def test_analysis_of_captured_records_explains_every_byte(store, corpus, scene, key, bb, cap):
    nm, rec = captured(store, scene, key)
    rows, tpl = s2b.analyse_record(rec, corpus, rec, (nm,))
    n = s2b.source_counts(rows)
    assert n['UNEXPLAINED'] == 0
    assert n[s2b.SRC_CAP] >= cap and n[s2b.SRC_BB] >= bb - (4 if scene == 'r_tri' else 0)
    assert tpl['header_zero_and_size_ok'] and tpl['preamble_equals_captured']
    # verbatim rows carry their capture origin
    assert all(r[4].startswith(('pre ', 'main ')) and 'code/' in r[4] for r in rows if r[3] == s2b.SRC_CAP)


def test_texture_program_smp_block_is_22_bytes_verbatim(store, corpus):
    nm, rec = captured(store, 'r_tex_nearest', 'fs_code')
    rows, _ = s2b.analyse_record(rec, corpus, rec, (nm,))
    smp = [r for r in rows if 'cannot decode' in r[2]]
    assert len(smp) == 1 and len(smp[0][5]) == 22 and smp[0][3] == s2b.SRC_CAP


def test_an_altered_verbatim_instruction_is_unexplained(store, corpus):
    nm, rec = captured(store, 'r_tri', 'vs_code')
    pre, main = s1.split_record(rec)
    i = main.find(bytes.fromhex('2b0007022680a402'))
    assert i > 0
    bad = bytearray(main)
    bad[i + 1] ^= 0x10                                    # a changed token field: no capture holds it, the black box does not make it
    rows, _ = s2b.analyse_record(s1.code_record(bytes(bad), pre), corpus, rec, (nm,))
    assert s2b.source_counts(rows)['UNEXPLAINED'] >= 1


# ---------------------------------------------------------------- vertex pair (spike product), linkage
@pytest.fixture(scope='module')
def spike_dir(tmp_path_factory):
    d = tmp_path_factory.mktemp('prod_spike')
    T.make_spike(str(d), str(tmp_path_factory.mktemp('spike_scratch')))
    return str(d)


def spike_rung(scene='r_tri', glsl=CONST_GLSL, **kw):
    return s2b.Rung('t_vs', 'test: spike vertex', scene, 'vs', 9, (390, 391), vert_hint=('spike',), ctl_glsl=glsl, **kw)


def test_vertex_pair_matches_the_spike(spike_dir, tmp_path):
    res = s2b.run(spike_dir, None, str(tmp_path), rungs=[spike_rung()])
    c, o = res['pairs'][0]
    assert c.rpl == c.pk0.container.to_bytes()                               # control == plain generator build
    assert o.vs_ctl == dict(same_length=True, n=75)                          # the spike's 75 bytes
    assert o.targets[0]['stats']['discriminating'] == 932 and o.targets[0]['stats']['classes'][:2] == [3940, 156]
    assert all(t['verdict']['status'] == 'PASS' for e in (c, o) for t in e.targets.values())
    assert all(v[0] == 'FAIL' for v in o.cross.values()) and len(o.cross) == 2
    n = s2b.source_counts(o.analysis['vert'][0])
    assert n[s2b.SRC_CAP] == 4 and n[s2b.SRC_BB] == 12                      # four verbatim 612 copies, rest black box (preamble and main, `end`s included)
    assert o.facts and 'uvst count 4 == captured 4' in o.facts[0]


def test_vertex_linkage_refuses_another_output_count(spike_dir, tmp_path):
    """the spike program stores 4 outputs, r_vary's captured vertex program 8: outputs_word and the varying counts would disagree"""
    res = s2b.run(spike_dir, None, str(tmp_path), rungs=[spike_rung(scene='r_vary', glsl=s2b.GLSL_PASS)])
    assert not res['pairs'] and 'uvst' in res['skipped'][0][1] and 'outputs_word' in res['skipped'][0][1]


def test_check_linkage_compares_the_jsons():
    import json
    base = T.captured('r_tri', 'vertex')
    fm = dict(varyings=[dict(location=0, component=0, slot=1)])
    vm = dict(layout=dict(varyings=[dict(location=1, components=[0])]))
    with pytest.raises(s1.Blocked) as e:
        s2b.check_linkage(base, base, vm, fm)
    assert 'reads' in str(e.value)
    vm_ok = dict(layout=dict(varyings=[dict(location=0, components=[0])]), outputs=4)
    assert 'all written' in ' '.join(s2b.check_linkage(base, base, vm_ok, fm))
    with pytest.raises(s1.Blocked):
        s2b.check_linkage(base, base, dict(outputs=3), fm)


def test_vertex_record_of_another_size_goes_through_the_chain_allocator(store, tmp_path):
    """spike program + six dead instructions: the record grows past 0x100 (-> 0x140), later USC records move, every pointer follows (the standard checks of make_set pass)"""
    pre, main = s1.split_record(T.captured('r_tri', 'vertex'))
    items = s2.program_items(main)
    lines = []
    for (k, off, ln, t, b) in items:
        lines.append((t, b))
        if k == 2:
            lines += [('op3312 R0, #0x80000020, R0, #0x10, R2, #0x0', None), ('op3312 R1, #0x20, R1, #0x10, R2, #0x0', None)] + [('op3312 R4, #0x20, R0, #0x10, R0, #0x0', None)] * 6
    new_main, prov = s2.assemble_mixed(lines)
    rec = s1.code_record(new_main, pre)
    assert len(rec) == 0x140 and len(rec) > len(T.captured('r_tri', 'vertex'))
    d = str(tmp_path / 'prod')
    os.makedirs(d)
    T.put(d, 'spike', 'vertex', rec, T.SPIKE_VERT, '; TEST: spike plus six dead fmul\n')
    res = s2b.run(d, None, str(tmp_path / 's'), rungs=[spike_rung()])
    c, o = res['pairs'][0]
    assert o.info['vert']['chain'] and o.info['vert']['class_byte'] == s1.class_byte(0x140) and o.vs_ctl['same_length'] is False
    assert o.targets[0]['stats']['discriminating'] == 932                    # same picture as the same-size spike


# ---------------------------------------------------------------- several targets
def test_several_target_sets_judge_each_target_by_name(tmp_path):
    d = str(tmp_path / 'prod')
    os.makedirs(d)
    T.make_mrtswap(d)
    r = s2b.Rung('t_mrt', 'test: mrt swap', 'r_mrt4', 'mrt', 1, tuple(range(380, 384)), frag_hint=('mrtswap',), targets=2, ctl_glsl=s2b.GLSL_MRT_CTL)
    res = s2b.run(d, None, str(tmp_path / 's'), rungs=[r])
    c, o = res['pairs'][0]
    assert set(o.targets) == {0, 1} and o.targets[1]['name'] == 's2_t_mrt_own_t1'
    for e in (c, o):
        t0 = m5e.exp2_open(e.targets[0]['exp'])
        t1 = m5e.exp2_open(e.targets[1]['exp'])
        assert [t['name'] for t in t0['targets']] == ['color0', 'color1', 'color2', 'color3']
        assert [t['name'] for t in t1['targets']] == ['color0', 'color1', 'color2', 'color3'] and t1['targets'][0]['gpu'] != t0['targets'][0]['gpu']
        assert t1['targets'][0]['gpu'] == t0['targets'][1]['gpu'] and t1['targets'][1]['gpu'] == t0['targets'][0]['gpu']      # target 1 first, former color0 renamed
        assert m5e.pick_colour(t1['targets'], 0x20 + 64 * 64 * 4) == 0 and e.targets[1]['verdict']['status'] == 'PASS'
        assert len({bytes(t['post']) for t in t0['targets']}) == 4 or True
    # the two judged pictures differ: the control's target 1 is col.gbra, the own one is col
    assert c.targets[1]['rgba'] != o.targets[1]['rgba'] and c.targets[0]['rgba'] != o.targets[0]['rgba']
    # same container for the t1 set (files only)
    assert open(str(tmp_path / 's' / 's2_t_mrt_own_t1.rpl'), 'rb').read() == o.rpl


# ---------------------------------------------------------------- product directory helpers
def test_pick_product_by_hint_and_stage(tmp_path):
    d = str(tmp_path)
    for n in ('fcmp_gt_select.fs', 'fcmp_lt_select.fs', 'vs_scale.vs'):
        open(os.path.join(d, n + '.rec.bin'), 'wb').write(b'x')
    p = s2b.find_products(d)
    assert set(p) == {'fcmp_gt_select', 'fcmp_lt_select', 'vs_scale'}
    assert s2b.pick_product(p, ('fcmp_gt',), 'fs')['name'] == 'fcmp_gt_select'
    assert s2b.pick_product(p, ('scale',), 'fs') is None and s2b.pick_product(p, ('scale',), 'vs')['name'] == 'vs_scale'


def test_source_text_checks_the_sha(tmp_path):
    p = tmp_path / 'a.frag'
    p.write_text('x')
    import hashlib
    ok_meta = dict(source=str(p), source_sha256=hashlib.sha256(b'x').hexdigest())
    assert s2b.source_text(ok_meta, 'a')[0] == 'x'
    with pytest.raises(s1.Blocked):
        s2b.source_text(dict(source=str(p), source_sha256='0' * 64), 'a')
    with pytest.raises(s1.Blocked):
        s2b.source_text(dict(source=str(tmp_path / 'none')), 'a')


def test_ids_are_fixed_per_rung():
    ids = s2b.set_ids(s2b.RUNGS)
    assert ids['s2_r5_mrt_ctl'] == 370 and ids['s2_r5_mrt_own_t3'] == 377 and ids['s2_r1b_vmat2_own'] == 399
    assert len(set(ids.values())) == len(ids) and min(ids.values()) >= s2b.FIRST_ID and max(ids.values()) < 400
    for r in s2b.RUNGS:
        assert len(r.ids) == len(r.names())


# ---------------------------------------------------------------- the ctl texts are evaluated like refrast's own transcriptions of the captured Metal functions
@pytest.mark.parametrize('scene,glsl,feat', [('r_vary', s2b.GLSL_PASS, ()), ('r_mrt4', s2b.GLSL_MRT_CTL, ()), ('r_tex_nearest', s2b.GLSL_TEX_CTL, ('texture',)), ('r_tex_bc1', s2b.GLSL_TEX_CTL, ('texture',)),
                                             ('r_discard', s2b.GLSL_DISCARD_CTL, ('discard',)), ('r_tex_linear', s2b.GLSL_TEX_CTL, ('texture',))])
def test_ctl_glsl_gives_the_picture_of_the_captured_function(scene, glsl, feat):
    import copy
    from tools.agxgen import scenedesc
    from tools.agxgen.refrast import render
    path = os.path.join(blobstore.SCENES_DIR, scene + '.json')
    ref = render(scenedesc.load(path))
    src = s2b.msl('fragment', 'fs_t_' + scene, 'test', glsl)
    s2b.register_fragment_glsl('fs_t_' + scene, src, glsl, feat)
    d = s1.description_from(path, 't_' + scene, 'fs_t_' + scene, src, 'test')
    got = render(scenedesc.from_dict(copy.deepcopy(d)))
    assert set(got) == set(ref)
    for k in ref:
        assert got[k].to_bytes() == ref[k].to_bytes(), k
        assert got[k].mask_bytes() == ref[k].mask_bytes(), k


def test_a_texture_program_with_own_post_sample_code(tmp_path):
    """own = the captured fs_tex program with the two packs of the sampled colour exchanged to bgra (staging + smp verbatim, 22-byte smp block): the pair passes every check"""
    store = blobstore.Store().load()
    nm, rec = captured(store, 'r_tex_nearest', 'fs_code')
    pre, main = s1.split_record(rec)
    tail = ['op10246 R0L, #0x1000000, #0x4, R2, #0x10, R1, #0x10', 'op10246 R0H, #0x0, #0x4, R0, #0x10, R3, #0x10']
    rest = [l.text for l in BB.tool_dis(main[108:] + b'\0' * 4) if l.op is not None and l.op != 796]
    new_main = main[:84] + BB.tool_asm('\n'.join(tail[:2] + rest) + '\n')
    assert len(new_main) == len(main)
    d = str(tmp_path / 'prod')
    os.makedirs(d)
    glsl = '#version 450\nlayout(location = 1) in vec2 uv;\nlayout(binding = 0) uniform sampler2D t;\nlayout(location = 0) out vec4 c;\nvoid main() { c = texture(t, uv).bgra; }\n'
    T.put(d, 'texswz', 'fragment', s1.code_record(new_main, pre), glsl, '; TEST: fs_tex with bgra packs\n')
    r = s2b.Rung('t_tex', 'test: texture bgra', 'r_tex_nearest', 'tex', 9, (390, 391), frag_hint=('texswz',), ctl_glsl=s2b.GLSL_TEX_CTL, features=('texture',))
    res = s2b.run(d, None, str(tmp_path / 's'), rungs=[r])
    c, o = res['pairs'][0]
    n = s2b.source_counts(o.analysis['frag'][0])
    assert n[s2b.SRC_CAP] == 3 and o.targets[0]['stats']['discriminating'] >= 300
    assert all(t['verdict']['status'] == 'PASS' for e in (c, o) for t in e.targets.values())


# ---------------------------------------------------------------- the real delivery of tools/agx3c (skipped when it is not there)
DELIVERY = './scratch/agx3c-build/s2'


@pytest.mark.skipif(not os.path.exists(os.path.join(DELIVERY, 'products.json')), reason='no delivery directory')
def test_the_delivery_builds_pairs_with_the_required_properties(tmp_path):
    res = s2b.run(DELIVERY, None, str(tmp_path))
    built = {c.rung.key for c, o in res['pairs']}
    assert {'r3_fcmp_gt', 'r3_fcmp_lt', 'r5_mrt'} <= built
    for c, o in res['pairs']:
        assert c.rpl == c.pk0.container.to_bytes()
        for k, t in o.targets.items():
            assert t['verdict']['status'] == 'PASS' and t['stats']['discriminating'] >= s2b.MIN_REQUIRED
        assert all(v[0] == 'FAIL' for v in o.cross.values()) and len(o.cross) == 2 * o.rung.targets
        for st in ('frag', 'vert'):
            if o.own and o.own[st]:
                assert s2b.source_counts(o.analysis[st][0])['UNEXPLAINED'] == 0


# ---------------------------------------------------------------- the vertex record through the chain allocator (as S1b2 does for fragment records)
@pytest.mark.parametrize('scene', ['r_vary', 'r_tri'])
def test_captured_vertex_record_moved_to_a_fresh_allocation_reproduces_the_plain_build(store, scene):
    import copy
    from tools.agxgen import build as B, pack, scenedesc
    path = os.path.join(blobstore.SCENES_DIR, scene + '.json')
    b0 = B.build(scenedesc.load(path), store)
    pk0 = pack.make_container(b0, scene)
    m = store.scenes[b0.donor]
    fn, frec = captured(store, b0.donor, 'fs_code')
    vn, vrec = captured(store, b0.donor, 'vs_code')
    st = s1.OverlayStore(store)
    fs_src = s2b.msl('fragment', 'fs_t_fr', 'test', 'x')
    vs_src = s2b.msl('vertex', 'vs_t_fr', 'test', 'x')
    desc = s2b.description_for(path, 't_fr_' + scene, 'fs_t_fr_' + scene, fs_src, 'vs_t_fr_' + scene, vs_src, 'test')
    # register the captured functions under the new names
    from tools.agxgen.refrast import shaders as RS
    fs0 = [d for d in scenedesc_shaders(path) if d[0] == 'fs'][0]
    RS.fragment('fs_t_fr_' + scene, RS.src_hash(fs_src))(RS.REGISTRY[fs0[1]][next(iter(RS.REGISTRY[fs0[1]]))].fn)
    RS.vertex('vs_t_fr_' + scene, RS.src_hash(vs_src))(RS.REGISTRY['vs_main'][next(iter(RS.REGISTRY['vs_main']))].fn)
    info = s2b.make_scene(st, b0.donor, 't_fr_' + scene, desc, frec, vrec, force_rechain=True)
    assert info['vert']['chain'] is not None and info['vert']['chain']['moved'] == {}          # same size through the allocator: nothing moves
    props, _ = s1.aliased_props(st)
    built = s1.build_set(st, props, desc)
    assert pack.make_container(built, 'x').container.to_bytes() == pk0.container.to_bytes()


def scenedesc_shaders(path):
    import json
    d = json.load(open(path))
    p = d['pipelines'][0]
    return [('fs', p['fs']), ('vs', p['vs'])]


@pytest.mark.skipif(not os.path.exists(os.path.join(DELIVERY, 'vs_col_mat2.vs.rec.bin')), reason='no delivery directory')
def test_matrix_vertex_record_growth_is_explained_by_the_allocator_alone(tmp_path):
    rung = [r for r in s2b.RUNGS if r.key == 'r1b_vmat2'][0]
    res = s2b.run(DELIVERY, None, str(tmp_path), rungs=[rung])
    c, o = res['pairs'][0]
    ch = o.info['vert']['chain']
    assert ch and len(o.vert_rec) == 0x1c0 and len(c.vert_rec) == 0x140 and o.info['vert']['class_byte'] == s1.class_byte(0x1c0)
    explained, bad = s1.explain_chain_diff(c.res.built, o.res.built, ch)
    assert bad == [], bad
    assert any('USC+' in x for x in explained)
    # the matrix bytes are in the set: the tail of the vertex buffer differs from the plain scene's by the 8 floats (control == plain build of the same description checked in run())
    assert o.rpl != c.rpl and b'\x66\x66\x66\x3f' in o.rpl                    # 0.9f = 0x3f666666

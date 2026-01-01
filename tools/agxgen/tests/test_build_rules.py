# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The evidence of the builder's rules, recomputed over corpus 3 (rules.py states the numbers; this test keeps them honest), and the program-property table."""
import json
import os

import pytest

import progprops
import rules
import scenedesc
from corpus import needs_data
from passes import all_passes

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(os.path.dirname(HERE), 'scenes')


def _desc(name):
    return json.load(open(os.path.join(SCENES, name + '.json')))


def _class_a():
    out = []
    for name, s, r, p in all_passes():
        d = _desc(name)
        t = d['targets']
        if len(t['color']) == 1 and not t['depth'] and not t['stencil'] and t['color'][0]['samples'] == 1 and d['draws']:
            out.append((name, p))
    return out


# field -> number of the 166 one-target draw scenes where it equals the rule constant (exceptions are the "needs a rule" list of m2-report.md)
CLASS_A_HOLDS = {'ptc_gtp_reload': 164, 'ptc_frg_reload': 166, 'user4b_a738_flag': 166, 'tile_bg_marker': 166, 'tile_bg_program_flag': 140, 'tile_program_flag': 166,
                 'unk_6ac': 165, 'flag_63c_b8': 166, 'flag_63c_b9': 165, 'pass_flag_7d8_b0': 163, 'zls_pass_654': 166, 'tile_width': 166, 'tile_height': 166, 'msaa_mode': 166,
                 'process_tiles': 163, 'depth_clear_value': 166, 'layer_count': 165}
EXCEPTIONS = {'tile_bg_program_flag': 26}        # constants of the class that vary: the builder emits the class constant; they need a rule (QUESTIONS Q10)


@needs_data
def test_pass_class_constants_hold_over_the_one_target_draw_scenes():
    a = _class_a()
    assert len(a) == 166
    for k, v in rules.USER_DRAW_PASS.items():
        n = sum(1 for _, p in a if getattr(p.submit.user, k) == v)
        assert n == CLASS_A_HOLDS[k], (k, n)
    for k, v in rules.SUBMIT_HEADER.items():
        assert sum(1 for _, p in a if getattr(p.submit.header, k) == v) >= 163, k
    for k, v in rules.TRAILER_ENTRY.items():
        assert sum(1 for _, p in a if getattr(p.submit.entries[0], k) == v) == 166, k
    for k, n in EXCEPTIONS.items():
        assert len(a) - CLASS_A_HOLDS[k] == n


@needs_data
def test_fragment_control_of_a_pass_without_attachments():
    n = bad = 0
    for name, s, r, p in all_passes():
        d = _desc(name)
        t = d['targets']
        if t['depth'] or t['stencil'] or not d['draws']:
            continue
        prs = [b.record for b in p.stream.blocks if b.kind == 'ppp' and type(b.record).__name__ == 'PppFr']
        if not prs or d['draws'][0]['depth_stencil'] not in d['depth_stencil_states']:
            continue
        fr = prs[0]
        n += 1
        ok = (fr.fragment_control.stencil_test_enable and fr.front_face.depth_function == 'Always' and fr.front_face.depth_write_disable and fr.back_face.depth_function == 'Always'
              and fr.front_stencil.compare == 'Always')
        bad += not ok
    assert (n, bad) == (184, 0)


@needs_data
def test_viewport_transform_over_the_single_viewport_scenes():
    n = 0
    for name, s, r, p in all_passes():
        d = _desc(name)
        if len(d['draws']) != 1 or d['draws'][0]['kind'] != 'draw':
            continue
        rs = d['raster_states'][d['draws'][0]['raster']]
        recs = [b.record for b in p.stream.blocks if type(b.record).__name__ == 'PppViewport']
        if len(rs['viewports']) != 1 or len(recs) != 1:
            continue
        v = rs['viewports'][0]
        vp = recs[0].viewport
        assert (vp.translate_x, vp.scale_x, vp.translate_y, vp.scale_y) == (v['x'] + v['w'] / 2, v['w'] / 2, v['y'] + v['h'] / 2, -v['h'] / 2), name
        assert vp.translate_z == v['znear'] and abs(vp.scale_z - (v['zfar'] - v['znear'])) < 1e-6, name
        n += 1
    assert n >= 150


@needs_data
def test_program_property_table_is_the_census_of_corpus_3():
    man = {}
    sd = os.path.join(os.path.dirname(HERE), 'blobs', 'scenes')
    for fn in os.listdir(sd):
        m = json.load(open(os.path.join(sd, fn)))
        man[m['scene']] = m
    rows = [(name, p.submit.user) for name, s, r, p in all_passes() if name in man]
    fresh = progprops.extract(rows, man)
    stored = json.load(open(progprops.PROPS_PATH))
    assert fresh == stored


def test_program_property_lookup_and_missing_key():
    pr = progprops.Props()
    st = json.load(open(progprops.PROPS_PATH))
    assert set(st) == set(progprops.GROUPS)
    with pytest.raises(progprops.NeedsProp):
        pr.get('uma3d', ('esl/nonexistent', None))
    assert [v['conflicts'] for g in st.values() for v in g.values() if v['conflicts']] != []      # the conflicts are recorded, not hidden


def test_every_rule_tag_of_the_builder_has_a_table_entry():
    import re
    src = open(os.path.join(os.path.dirname(HERE), 'build.py')).read()
    used = set(re.findall(r"rule:([a-z_0-9]+)", src))
    assert used <= set(rules.RULES), used - set(rules.RULES)
    assert all(v[0] in 'PHC' and v[1] and v[2] for v in rules.RULES.values())


# ---------------------------------------------------------------- Q10 / Q11 / Q12 answers
def _all_descs():
    for name, s, r, p in all_passes():
        yield name, s, r, p, scenedesc.load(os.path.join(SCENES, name + '.json'))


@needs_data
def test_f247_rule_over_all_scenes_lists_its_exceptions():
    """hardware fact: byte +0x247 = (primitives of the direct draws < 63 and no mesh / tess / indirect) else 0; a pass without draws: the sum of its TA clear launch counts < 63"""
    import buildclear

    def f247(d):
        if d.draws:
            return rules.f247_flag(d)
        try:
            return rules.f247_flag(d, launches=buildclear.ClearPlan(d).launches)          # a pass without draws: the sum of its TA clear launch counts (one rule, fix pass 1)
        except Exception:
            return None
    bad = {name: r.user[0x247] for name, s, r, p, d in _all_descs() if f247(d) is not None and r.user[0x247] != f247(d)}
    assert bad == {}                                     # one rule (sum of the clear launch counts < 63): the former rgba32f exception is explained by the launch counts


@needs_data
def test_flag_bytes_0x645_to_0x64e_over_all_scenes_list_their_exceptions():
    """hardware fact: the words at +0x644 / +0x64c are flag bytes"""
    exc = {k: [] for k in ('645', '646', '64d', '64e')}
    n = 0
    for name, s, r, p, d in _all_descs():
        u = r.user
        n += 1
        for k, off, fn in (('645', 0x645, rules.flag_645), ('646', 0x646, rules.flag_646), ('64d', 0x64d, rules.flag_64d), ('64e', 0x64e, rules.flag_64e)):
            if u[off] != fn(d):
                exc[k].append(name)
        assert not any(u[0x640:0x645]) and not any(u[0x647:0x64d]) and not u[0x64f], name        # nothing else lives in the +0x640 words
    assert n == 271
    assert exc == {'645': [], '646': ['r2_clrsz_1x1'], '64d': [], '64e': []}, exc
    assert sum(1 for name, s, r, p, d in _all_descs() if r.user[0x645]) == 5
    assert sum(1 for name, s, r, p, d in _all_descs() if r.user[0x646]) == 38


@needs_data
def test_no_relocation_site_at_user_0x640_to_0x64f():
    from build import build
    from test_build_m2 import desc_of, store
    import decode
    b = build(desc_of('r2_t0'), store())
    img = decode.encode_pass(b.pass_, b.addr_map())
    lo = 0xc8 + 0x640
    assert not [s for s in img.sites if s.where == 'command' and lo <= s.offset < lo + 0x10]
    import pack
    pk = pack.make_container(b, 'x')
    assert not [x for x in pk.container.relocs if x.seg == -1 and 0x640 <= x.off < 0x650]


@needs_data
def test_pass_program_key_census_lists_what_it_does_not_predict():
    """Q12: key = (samples, per-target format / load / store / resolve, an earlier RENDER pass wrote the target, draws); depth / stencil-only passes are their own group"""
    import blobstore
    st = blobstore.Store().load()
    c = blobstore.program_key_census(st)
    assert {k: sorted(b[0] for b in v[1]) for k, v in c.items()} == {
        'background_args': ['r3_rt_frag', 'r3_rt_slice1', 'r3_tess_gpu_factors'],          # r2_clrsz_1x1 was a mispredicted exception until M3e: the key now knows the uncompressed 1x1 target
        'partial_background': ['r3_rt_3d2', 'r3_rt_cube3', 'r3_rt_frag', 'r3_rt_slice1', 'r3_tess_gpu_factors'],
        'eot_a': ['r3_d32_only', 'r3_rt_3d2', 'r3_rt_frag', 'r3_tess_gpu_factors'],
        'eot_b': [],
        'partial_eot_a': [],
        'partial_eot_b': ['r3_d32_only', 'r3_rt_3d2', 'r3_rt_frag', 'r3_tess_gpu_factors']}


def test_earlier_render_pass_counts_render_prefills_only():
    import blobstore
    assert blobstore.earlier_render_pass({'setup': [{'kind': 'prefill_pass'}]})
    assert not blobstore.earlier_render_pass({'setup': [{'kind': 'compute_pass'}, {'kind': 'acceleration_structure_build'}]})
    assert not blobstore.earlier_render_pass({'setup': []})

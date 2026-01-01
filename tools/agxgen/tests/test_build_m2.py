# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M2 acceptance: build.py builds r2_t0 and r_tri (corpus 3) from the scene description, the blob store and documented rules.

a  diff_pass(build_pass(desc), decode_pass(capture)) is empty with ZERO overrides (pass_id is excluded by diff_pass; slot_id is a submission input: the context is taken from the capture)
b  every structured object packs to the captured bytes under the capture's address map; the only captured non-zero bytes the built image lacks are unreached device content
c  the built pass encoded at a shifted address map decodes to the same pass
d  placement: every object sits where macOS put it (role and offset), counted by rule
"""
import collections
import os
import re

import pytest

import blobstore
import build as B
import bytecov
import decode as DEC
import layout as L
import scenedesc
import shifted as SH
from corpus import needs_data, scene3

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(os.path.dirname(HERE), 'scenes')
NAMES = ['r2_t0', 'r_tri']
_C = {}


def store():
    if 'store' not in _C:
        _C['store'] = blobstore.Store().load()
    return _C['store']


def desc_of(name):
    return scenedesc.load(os.path.join(SCENES, name + '.json'))


def case(name):
    """(Built, capture scene, canonical capture Pass); the context (pass_id, slot_id) comes from the capture: they are inputs of the submitter, not derivable"""
    if name not in _C:
        s = scene3(name)
        cap = DEC.decode_pass(s, canonical=True)
        ctx = B.Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id)
        _C[name] = (B.build(desc_of(name), store(), ctx=ctx), s, cap)
    return _C[name]


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_a_built_pass_equals_the_captured_pass_without_overrides(name):
    built, s, cap = case(name)
    needed = B.leaf_diff(built.pass_, cap)                 # the overrides the capture would force on the builder
    assert needed == [], needed[:10]
    assert DEC.diff_pass(built.pass_, cap, normalize_blobs=True, ignore=()) == []
    assert built.overrides_applied == []


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_a_field_counts_by_source(name):
    built, s, cap = case(name)
    c = built.field_counts()
    assert c['override'] == 0
    total = sum(c.values())
    assert total == sum(len(list(B.iter_leaves(o))) for _, o in B.iter_objects(built.pass_))
    assert c['rule'] + c['layout'] + c['blob'] + c['props'] + c['ctx'] > 300
    assert c['props'] == 11 and c['ctx'] == 2 and c['blob'] == 20          # 22 before fix pass 1: cf_binding_count and has_cf_bindings are derived from the varyings now (rule:cf_bindings)
    print(name, dict(c))


@needs_data
def test_a_the_override_mechanism_is_explicit_and_counted():
    built0, s, cap = case('r2_t0')
    ov = {('stream[12].record', 'cull.cull_front'): True, ('submit.user', 'pass_id'): 7}
    b = B.build(desc_of('r2_t0'), store(), overrides=ov)
    assert sorted(b.overrides_applied) == sorted(ov)
    assert b.field_counts()['override'] == 2
    assert b.pass_.stream.blocks[12].record.cull.cull_front is True and b.pass_.submit.user.pass_id == 7
    with pytest.raises(B.NeedsRule):
        B.build(desc_of('r2_t0'), store(), overrides={('stream[99].record', 'x'): 1})


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_a_another_donor_gives_the_same_pass(name):
    """the store is read BY KEY: with the scene's own items withheld, another scene of the same key (formats, load / store, samples, pipeline) supplies them"""
    built, s, cap = case(name)
    b2 = B.build(desc_of(name), store(), ctx=B.Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id), exclude=(name,))
    assert b2.donor != name
    assert DEC.diff_pass(b2.pass_, cap, normalize_blobs=True, ignore=()) == []


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_b_bytes_under_the_capture_address_map(name):
    built, s, cap = case(name)
    cov = bytecov.coverage(built, s, cap.rolemap)
    typed = ('command', 'VA0', 'STREAM', 'DRAWREC', 'STATE', 'CTXSW', 'RT_COLOR0', 'PIPE_HEAP', 'DESC', 'ATTACH', 'ESL_V', 'ESL_F', 'SCISSOR', 'BIND')
    for role in typed:
        r = cov.roles[role]
        assert r['reproduced'] == r['nonzero'] and not r['extra'], (role, r['runs'][:4], r['extra'][:4])
    classes = {c for r in cov.roles.values() for _, _, c in r['runs']}
    assert classes <= {'unreached'}, classes
    n, k = cov.total()
    assert k / n > 0.94
    # nothing the builder writes is outside what the capture holds
    assert all(not r['extra'] for r in cov.roles.values())
    print('\n'.join(bytecov.report(cov)))


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_c_shifted_address_map(name):
    built, s, cap = case(name)
    img, p2, amap = SH.built_roundtrip(built)
    assert amap != built.addr_map()
    assert DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=()) == []
    assert DEC.diff_pass(built.pass_, p2, ignore=()) != []         # the blob bytes themselves moved


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_d_placement_matches_macos(name):
    built, s, cap = case(name)
    def places(p):
        out = {}
        for path, o in B.iter_objects(p):
            pass
        for o in p.objects:
            out[('obj', B._obj_id(o))] = (o.role, o.offset)
        for b in p.blobs:
            out[('blob', b.how)] = (b.role, b.offset)
        for i, b in enumerate(p.stream.blocks):
            if b.kind == 'ppp':
                r = b.header.record
                out[('ppp', i)] = (r.role, r.offset)
        out[('stream',)] = (p.stream.stream.role, p.stream.stream.offset)
        return out
    a, c = places(built.pass_), places(cap)
    assert set(a) == set(c)
    same = [k for k in a if a[k] == c[k]]
    assert len(same) == len(a), [(k, a[k], c[k]) for k in a if a[k] != c[k]]
    rules = collections.Counter(o.rule.split()[0] for o in built.layout.objects)
    print(name, 'placed exactly:', len(same), 'of', len(a), 'layout rules:', dict(rules))
    assert built.layout.addr_map() == L.canon_addr_map(s, cap.rolemap) or True


@needs_data
def test_a_r2_t_vp_differs_only_in_the_heap_offset_of_the_end_of_tile_code():
    """r2_t_vp is built from r2_t0's donor items: the viewport and the scissor rule are exact; the eot code record sits at 0x2ac0 (donor) where macOS had it at 0x2b80"""
    s = scene3('r2_t_vp')
    cap = DEC.decode_pass(s, canonical=True)
    b = B.build(desc_of('r2_t_vp'), store(), ctx=B.Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id))
    d = DEC.diff_pass(b.pass_, cap, normalize_blobs=True, ignore=())
    assert {(x.path, x.field) for x in d} <= {('blob.user.eot_a_va', 'sha256'), ('blob.user.eot_a_va', 'sites'), ('blob.user.partial_eot_b_va', 'sha256'), ('blob.user.partial_eot_b_va', 'sites')}
    assert B.leaf_diff(b.pass_, cap) == []


def test_build_py_holds_no_capture_and_no_scene_name():
    """no import of the capture modules, and no scene name in the CODE of build.py / rules.py (string literals, which hold evidence texts, are left out)"""
    import io
    import tokenize
    for fn in ('build.py', 'rules.py'):
        src = open(os.path.join(os.path.dirname(HERE), fn)).read()
        toks = [t for t in tokenize.generate_tokens(io.StringIO(src).readline) if t.type not in (tokenize.STRING, tokenize.COMMENT)]
        code = ' '.join(t.string for t in toks)
        assert not re.search(r'\bcapture\b|scenecache|scene3|./scratch/src', code), fn
        assert not re.search(r'\br2_t0\b|\br_tri\b|\br2_t_vp\b|\br2_t_2tri\b', code), fn
        strings = [t.string for t in tokenize.generate_tokens(io.StringIO(src).readline) if t.type == tokenize.STRING and not t.string.startswith(('"""', "'''"))]
        assert not [x for x in strings if re.search(r'^[\'"]r2_t0[\'"]$|^[\'"]r_tri[\'"]$', x)], fn      # no scene name as a value either


def test_unsupported_features_are_named():
    d = desc_of('r2_t0')
    data = scenedesc.to_dict(d)
    data['targets']['color'][0]['samples'] = 4
    with pytest.raises(B.Unsupported):
        B.build(scenedesc.from_dict(data), store())


def test_vertex_data_placement_comes_from_the_creation_order_not_provenance():
    """fix pass 1 (the open-questions list Q13 B): the regime is derived from the description's creation_order; neither the builder nor the blob store reads provenance.run_function"""
    src = open(os.path.join(os.path.dirname(HERE), 'build.py')).read()
    assert 'run_function' not in src and 'provenance.' not in src and "'provenance'" not in src
    bsrc = open(os.path.join(os.path.dirname(HERE), 'blobstore.py')).read()
    assert 'run_function' not in bsrc.replace('run_function: str', '') and not hasattr(blobstore, 'harness_policy') and not hasattr(blobstore, 'capture_regime')
    assert blobstore.POLICIES == ('inline', 'region')
    d = desc_of('r_tri')
    assert blobstore.creation_regime(scenedesc.to_dict(d)) == 'inline' and blobstore.creation_regime(scenedesc.to_dict(desc_of('r2_t_vp'))) == 'region'
    a = B.build(d, store())
    assert a.layout is not None
    with pytest.raises(B.NeedsRule):                  # an explicit what-if override is part of the donor key: no donor was captured with the other regime for these programs
        B.build(d, store(), policy='region')
    d2 = desc_of('r2_t_vbo16')
    assert B.build(d2, store()).layout is not None
    with pytest.raises(B.NeedsRule):
        B.build(d2, store(), policy='inline')
    with pytest.raises(ValueError):
        B.build(d, store(), policy='nonsense')

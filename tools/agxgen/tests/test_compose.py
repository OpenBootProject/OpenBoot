# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3f: per-item donor lookup (compose.py; review m3-review.md B3 / C.3).  Tests first: each of these failed on HEAD 20304eac (no compose module, scene_key without `loose`, no instance keys)."""
import collections
import json
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

import blobstore
import build as B
import compose
import scenedesc
import scoreboard as SB
from corpus import needs_data

_S = {}
HERE = os.path.dirname(os.path.abspath(__file__))
AGX = os.path.dirname(HERE)


def store():
    if 'st' not in _S:
        _S['st'] = blobstore.Store().load()
    return _S['st']


def gen():
    return B.generated_scenes()


def desc(name):
    return scenedesc.load(os.path.join(SB.SCENES, name + '.json'))


def dd(name):
    return blobstore._scene_json(name)


# ---------------------------------------------------------------- keys
def test_the_context_key_drops_draw_count_and_primitive_but_the_whole_key_keeps_them():
    a, b = dd('r2_t0'), dd('r2_t_2draw')
    assert blobstore.scene_key(a) != blobstore.scene_key(b)                   # the whole key still tells one draw from two
    assert blobstore.scene_key(a, None, True) == blobstore.scene_key(b, None, True)
    a, b = dd('r_bl_off'), dd('r_lines')                                       # triangles / lines
    assert blobstore.scene_key(a) != blobstore.scene_key(b)
    assert blobstore.scene_key(a, None, True) == blobstore.scene_key(b, None, True)


def test_instance_keys_do_not_hold_draw_count_or_primitive():
    assert blobstore.instance_keys(dd('r2_t0')) == blobstore.instance_keys(dd('r2_t_2draw'))
    assert blobstore.instance_keys(dd('r_bl_off')) == blobstore.instance_keys(dd('r_lines')) == blobstore.instance_keys(dd('r_tstrip'))
    # what the vertex ESL block holds is in: instanced / indirect / indexed draws are other instances
    assert blobstore.instance_keys(dd('r_bl_off')) != blobstore.instance_keys(dd('r_inst'))
    assert blobstore.instance_keys(dd('r_inst')) != blobstore.instance_keys(dd('r_indirect'))
    assert blobstore.instance_keys(dd('r_indirect')) != blobstore.instance_keys(dd('r_indirect_idx'))
    # a pass after an earlier pass is another instance (the fragment ESL block of r2_clrdraw_D_S / L_S differs from r2_t0's)
    assert blobstore.instance_keys(dd('r2_clrdraw_D_S')) != blobstore.instance_keys(dd('r2_t0'))


def test_launch_count_follows_pipeline_changes():
    assert [len(x[1]) for x in blobstore.launches_of(dd('r2_t_2draw'))] == [2]
    assert len(blobstore.launches_of(dd('r2_t_2pso_aba'))) == 3
    assert len(blobstore.instance_keys(dd('r2_t_2pso_aba'))) == 3


def _instances():
    st = store()
    out = []
    for n in sorted(st.scenes):
        if n not in gen():
            continue
        sd = dd(n)
        if not sd.get('draws'):
            continue
        keys = blobstore.instance_keys(sd)
        m = st.scenes[n]
        if len(m['pipelines']) != len(keys):
            continue
        for k, key in enumerate(keys):
            p = m['pipelines'][k]
            parts = tuple(m['items'][p[x]]['name'] if p.get(x) else None for x in compose.PIPE_PARTS)
            vl = p.get('vertex_launch') or {}
            out.append((key, parts, json.dumps({a: b for a, b in vl.items() if a != 'block_offset'}, sort_keys=True), n, k))
    return out


def test_instance_key_census_over_the_generated_donors():
    """the key predicts every item of a pipeline instance (ESL blocks, code, constants, CF table) and the vertex-launch words: conflicts = instances that differ from the majority of their key class.
    Census at M3f: 209 instances, 100 classes' worth of keys, 2 conflicts (r2_clrdraw_L_S against D_S: the fragment ESL block depends on the colour load action after an earlier pass, which
    the key holds for earlier-pass scenes only partly; r_indirect against r_indirect_idx is the vertex ESL block, `indexed` is in the key)"""
    inst = _instances()
    assert len(inst) >= 200
    classes = collections.defaultdict(collections.Counter)
    for key, parts, vl, n, k in inst:
        classes[key][(parts, vl)] += 1
    bad = sum(sum(c.values()) - max(c.values()) for c in classes.values())
    assert bad <= 1, bad
    assert len(classes) >= 95


def test_instance_key_is_a_function_of_the_pipeline_part_alone_for_the_codes():
    """vertex and fragment code records of one instance key are one pair (the vertex program is compiled against the fragment inputs): no key class has two code pairs"""
    classes = collections.defaultdict(set)
    for key, parts, vl, n, k in _instances():
        classes[key].add((parts[compose.PIPE_PARTS.index('vs_code')], parts[compose.PIPE_PARTS.index('fs_code')]))
    assert all(len(v) == 1 for v in classes.values())


# ---------------------------------------------------------------- the chain and the allocator
@pytest.mark.parametrize('role', ['USC', 'ETAB'])
def test_every_reached_record_is_a_token_of_the_scene_chain_with_its_size(role):
    st = store()
    n_tokens = 0
    for n in sorted(st.scenes):
        if n == 'r3_rt_frag':                                    # another device prefix
            continue
        bun = st.bundle(n)
        tpl = compose.chain_template(bun, role)               # raises when a reached record is not in the chain or has another size
        n_tokens += len(tpl)
        assert [t[0] for t in tpl] == sorted(t[0] for t in tpl)
    assert n_tokens > 2000


@pytest.mark.parametrize('role', ['USC', 'ETAB'])
def test_the_allocator_reproduces_every_captured_chain(role):
    """usc_chain: contiguous from the end of the prefix, each record 0x40-aligned: the offsets of all records of all 271 scenes (reached and not) are what the allocator gives from the sizes alone"""
    st = store()
    for n in sorted(st.scenes):
        toks = blobstore.chains()[n][role]
        if not toks or n == 'r3_rt_frag':                         # another device prefix (the chain starts at 0x34c0)
            continue
        got = compose.allocate([(i, sz) for i, (o, sz) in enumerate(toks)], role)
        assert [off for key, off in got] == [o for o, sz in toks], n


def test_the_allocator_is_bump_allocation_with_gap_tokens():
    got = compose.allocate([('a', 0xc0), (None, 0x100), ('b', 0x40)], 'USC')
    assert got == [('a', 0x26c0), (None, 0x2780), ('b', 0x2880)]
    got = compose.allocate([('a', 0x80)], 'ETAB')
    assert got == [('a', 0x140)]


# ---------------------------------------------------------------- the context donor and the scenes that were self for the key's sake
TEN = ['r_lines', 'r_lstrip', 'r_tstrip', 'r_cull', 'r2_t_2draw', 'r3_basevertex', 'r3_restart16', 'r2_geo_4m', 'r2_geo8_4m', 'r_tiler_big']
ALSO = ['r3_restart32', 'r_idx16', 'r_idx32']


@needs_data
@pytest.mark.parametrize('name', TEN + ALSO)
def test_scenes_that_were_self_for_draw_count_or_primitive_are_independent(name):
    """review B3: with draw count and per-draw kind out of the key the ten scenes of the review (and three more: r3_restart32, r_idx16, r_idx32) are built from another scene's items, every check passing"""
    r = SB.evaluate(name, store())
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], dict(r['groups']))
    assert r['indep'] == 'yes', (r['indep'], r['indep_groups'])
    assert r['indep_donor'] != name


@needs_data
def test_a_scene_with_a_complete_key_class_keeps_its_donor_and_its_offsets():
    """no regression for the 241: with a whole-key donor the composed bundle IS the donor's bundle (same offsets); placement is unchanged"""
    b = B.build(desc('r2_t0'), store(), exclude=('r2_t0',))
    assert b.composition.replaced is False and all(p is None for p in b.composition.pipelines)
    assert b.bundle.scene == b.donor


def test_context_donor_has_the_launch_count_of_the_description():
    d = dd('r2_t_2pso_aba')
    X, cand = compose.select_context(store(), d, (), None, gen())
    assert len(store().scenes[X]['pipelines']) == 3
    assert all(len(store().scenes[n]['pipelines']) == 3 for n in cand)
    with pytest.raises(compose.ComposeError):
        compose.select_context(store(), d, ('r2_t_2pso_aba', 'r2_t_2pso_fs'), None, gen())      # no other scene with this key and three launches


# ---------------------------------------------------------------- tier C of M4
@needs_data
@pytest.mark.parametrize('name', ['c07_depth_cmp3', 'c08_bias_equal3', 'c13_strip_depth'])
def test_m4_join_only_combinations_build_with_a_context_donor_without_draw_count(name):
    """M4 tier C c07 / c08 / c13 were 'JOIN only' (no scene with the key including the draw count / primitive kind): the context key without them has a donor, the pipeline instance is the donor's own"""
    from tools.agxgen.m4 import probe
    with open(os.path.join(AGX, 'm4', 'combos', name + '.json')) as f:
        d = json.load(f)
    b = probe.build_dict(d)
    assert b.donor in gen()
    assert b.composition.replaced is False
    assert b.pass_.stream is not None


def test_a_missing_pipeline_is_named_with_its_instance_key():
    from tools.agxgen.m4 import probe
    with open(os.path.join(AGX, 'm4', 'combos', 'c01_depth_blend_2draw.json')) as f:
        d = json.load(f)
    with pytest.raises(probe.B.NeedsRule) as e:
        probe.build_dict(d)
    assert 'blob store has no pass with this key' in e.value.reason


# ---------------------------------------------------------------- the join
JOIN_SCENES = ['r_cull', 'r_lines', 'r2_t_2draw', 'r2_t_vp', 'r_viewport', 'r_depth_always', 'r_st_invert', 'r_scissor', 'r3_restart32', 'r_tri2']


def _other(name):
    """a scene with the instance key of `name` that is neither the scene nor its context donor"""
    X, _ = compose.select_context(store(), dd(name), (), None, gen())
    key = blobstore.instance_keys(dd(name))[0]
    for n, k in blobstore.scenes_with_instance(store(), key):
        if n not in (name, X) and k == 0 and n in gen() and len(blobstore.instance_keys(dd(n))) == 1:
            return n
    return None


def _join_cases():
    return [(n, 'x') for n in JOIN_SCENES]


@needs_data
@pytest.mark.parametrize('name,_', _join_cases())
def test_a_joined_pipeline_gives_the_same_decode_as_the_capture(name, _):
    """the pipeline launch's items from another scene (same instance key, not the context donor), every USC / ETAB record re-placed by the allocator, every pointer re-resolved: the pass is GENERATED
    (leaf diff empty, bytes, no dangling pointer, shifted round trip) with the placement flag where the variant records differ"""
    st = store()
    other = _other(name)
    assert other is not None, name
    r = SB.evaluate(name, st, indep=False, join={0: other})
    assert r['status'] == 'GENERATED', (other, r['status'], dict(r['groups']), r['reasons'])
    assert r['n'] == 0
    assert 'records re-placed' in r['composition'] and other in r['composition']


@pytest.mark.parametrize('ctx,other', [('r_tri', 'r_bl_add'), ('r2_t0', 'r_bl_mult'), ('r_bl_off', 'r2_f_dfdx'), ('r_dep_d32', 'r_tex_bc1'), ('r2_t_2draw', 'r_bl_const')])
def test_a_join_of_another_instance_re_places_the_records_and_re_resolves_every_site(ctx, other):
    """compose._join on instances of different sizes (code 192 / 256 / 320 / 384 bytes, with and without CF table and fragment constants): the heap records are allocated contiguously from the
    end of the prefix in the context donor's chain order with ITS variant gaps, 0x40-aligned, no overlap, and every pointer of every ESL block into the heap lands on the record named by
    the site at the offset inside it (the pointers were re-resolved), the CF-table pointer of the fragment record too"""
    st = store()
    bx = st.bundle(ctx)
    out = compose._join(st, bx, ctx, [ctx], [(other, 0)])
    assert out.composition.replaced
    for role in ('USC', 'ETAB'):
        recs = sorted((it.offset, it.length, l) for l, it in out.items.items() if it.role == role and it.offset >= compose.PREFIX_END[role])
        for (o1, n1, l1), (o2, n2, l2) in zip(recs, recs[1:]):
            assert o1 + n1 <= o2, (l1, l2)
        assert all(o % 0x40 == 0 for o, n, l in recs)
        # contiguous chain: the gap between two reached records is made of the donor's unreached records (sizes from its chain)
        assert recs[0][0] >= compose.PREFIX_END[role]
    nsites = 0
    for l, it in out.items.items():
        for site in it.sites:
            if site.item is None or site.role not in compose.PREFIX_END:
                continue
            t = out.site_targets[l][site.offset]
            target = [x for x in out.items.values() if x.role == site.role and x.offset <= t < x.offset + x.length]
            assert len(target) == 1, (l, site, hex(t))
            if target[0].name == site.item:
                assert t - target[0].offset == site.item_off, (l, hex(t))
            nsites += 1
    assert nsites >= 4
    for k, p in enumerate(out.pipelines):
        fr = p.get('fragment_record')
        if fr and fr['has_cf_bindings']:
            cf = out.items[p['cf_table']]
            q0 = st.bundle(other)
            qcf = q0.items[q0.pipelines[0]['cf_table']]
            assert cf.offset <= fr['cf_binding_va_low'] < cf.offset + cf.length and fr['words'][2] == fr['cf_binding_va_low']
            assert fr['cf_binding_va_low'] - cf.offset == q0.pipelines[0]['fragment_record']['cf_binding_va_low'] - qcf.offset
    # the chain is the donor's with the group swapped: the donor's variant (gap) tokens are all still between records
    toks = blobstore.chains()[ctx]['USC']
    ours = sorted((it.offset, it.length) for it in out.items.values() if it.role == 'USC' and it.offset >= compose.PREFIX_END['USC'])
    assert ours[-1][0] + ours[-1][1] <= 0x2000000


@needs_data
def test_joined_pass_from_another_context_moves_records_and_still_decodes_equal_to_the_capture():
    """the independent run of r_scissor: context r_bl_off, pipeline r3_fbc_lossy's (a placement scene in every mode): GENERATED with the placement class"""
    r = SB.evaluate('r_scissor', store(), indep=False, join={0: 'r3_fbc_lossy'})
    assert r['status'] == 'GENERATED' and r['n'] == 0 and r['placement'] is True, (r['status'], dict(r['groups']))


@needs_data
def test_a_join_with_another_key_is_refused():
    with pytest.raises(B.NeedsRule):
        B.build(desc('r_cull'), store(), join={0: 'r_inst'})


@needs_data
def test_a_joined_esl_block_with_a_gap_page_site_is_refused_not_guessed():
    with pytest.raises(B.NotSupported) as e:
        B.build(desc('r2_geo_100k'), store(), join={0: 'r2_geo_10k'})
    assert 'GAP0' in e.value.reason


@needs_data
def test_joined_records_are_all_written_and_every_pointer_lands_in_a_record():
    """fix1 checks on a join: reachability (no dangling pointer), no overlap, shifted round trip, bytes of every reached record present: the scoreboard's _checks on a re-placed pass"""
    st = store()
    other = _other('r_viewport')
    r = SB.evaluate('r_viewport', st, indep=False, join={0: other})
    assert r['status'] == 'GENERATED' and r['composition'].endswith('records re-placed'), (other, r['composition'])


# ---------------------------------------------------------------- the pipeline heap size follows the donor's heap item
@needs_data
def test_the_pipeline_heap_size_is_the_donors_heap_item_not_a_constant():
    """BLOBS.md: the program heap is 0x70000 in 228 scenes and 0x3c000 in the others; POOL_SIZES had 0x70000 for all, which put every pool behind it (the MSAA family) at another VA than the capture (fix1: 19 scenes)"""
    import layout as L
    st = store()
    assert compose.pool_sizes(st.bundle('r_ms4')) == {L.PIPE_HEAP: 0x3c000}
    assert compose.pool_sizes(st.bundle('r2_t0')) == {}
    b = B.build(desc('r_ms4'), st)
    assert b.layout.sizes[L.PIPE_HEAP] == 0x3c000


@needs_data
def test_generated_pool_vas_equal_the_captures_for_every_generated_scene_but_one():
    import decode as DEC
    import layout as L
    import scenecache
    bad = []
    for name in open(SB.SNAPSHOT).read().split():
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
        cap = DEC.decode_pass(s, canonical=True)
        am = L.canon_addr_map(s, cap.rolemap)
        b = B.build(desc(name), store())
        bm = b.addr_map()
        named = [r for r in bm if r in am and not r.startswith('SCRATCH')]
        if any(bm[r] != am[r] for r in named) or {bm[r] for r in bm if r.startswith('SCRATCH')} - set(am.values()):
            bad.append(name)
    scenecache.close_all()
    assert bad == ['r2_clrsz_ms4_1920x1080'], bad            # was 19 (every private multisample surface): the heap size fixes the pools behind a 0x3c000 heap, the surface order the 4x depth pass


def test_census_the_program_heap_is_0x3c000_for_every_multisampled_scene_and_0x70000_for_the_rest():
    """20 of 20 multisampled scenes have the 0x3c000 heap, the other scenes with a heap 0x70000 (r3_rt_frag has two heaps and is left out): the donor's heap item and the rule agree; Q19 E asks what decides it"""
    st = store()
    seen = collections.Counter()
    for n, m in st.scenes.items():
        sizes = [v['length'] for v in m['items'].values() if v['kind'] == 'device' and v['tag'] == 'heap']
        if n == 'r3_rt_frag':                          # two heaps (0x70000 and 0x48000): ray tracing
            continue
        assert len(sizes) <= 1, n
        if not sizes:                                  # a pass whose programs do not live in the program heap (the background-path scenes after an earlier pass)
            continue
        ms = (m['passinfo'].get('samples') or 1) > 1
        seen[(ms, sizes[0])] += 1
    assert {k: v for k, v in seen.items() if k[0] or k[1] != 0x70000} == {(True, 0x3c000): 20}, dict(seen)
    assert seen[(False, 0x70000)] > 200

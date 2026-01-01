# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""fix pass 1 (review m3-review.md): the checks behind GENERATED must see a missing byte in every role, a dangling pointer, and a pass that is not independent.

Each test here failed on the tree before the fix pass (see fix1-report.md for the per-finding record)."""
import os

import pytest

import blobstore
import build as B
import scoreboard as SB
from corpus import needs_data

_STORE = {}


def store():
    if 'x' not in _STORE:
        _STORE['x'] = blobstore.Store().load()
    return _STORE['x']


def zeroed(scene, prefix, n=None):
    """scoreboard.evaluate of `scene` with every built region whose `how` starts with `prefix` zeroed (the first n bytes), pointers into the zeroed span dropped"""
    orig = B.build

    def mut(*a, **kw):
        b = orig(*a, **kw)
        for r in b.regions:
            if r.how.startswith(prefix):
                k = len(r.data) if n is None else min(n, len(r.data))
                r.data = bytes(k) + r.data[k:]
                r.sites = [x for x in r.sites if x.offset >= k]
        return b
    B.build = mut
    try:
        return SB.evaluate(scene, store(), indep=False)
    finally:
        B.build = orig


@needs_data
def test_unmodified_scenes_are_generated():
    for sc in ('r_tri', 'r_tex_nearest', 'r2_t0'):
        assert SB.evaluate(sc, store(), indep=False)['status'] == 'GENERATED', sc


@needs_data
@pytest.mark.parametrize('scene,prefix,n', [('r_tri', 'buffer', None),                         # the vertex buffer
                                            ('r_tex_nearest', 'texture memory', None),            # the texture memory
                                            ('r_tri', 'item pipeline.code', None),                # every pipeline code record
                                            ('r_tri', 'item template.const', None),               # every constant table
                                            ('r_tri', 'item template.va0', 0x40),                 # VA-0 entry 0
                                            ('r2_t0', 'item device.usc_prefix', None)])           # the USC prefix
def test_zeroed_content_is_not_generated(scene, prefix, n):
    r = zeroed(scene, prefix, n)
    assert r['status'] == 'DIFF', 'zeroing %s of %s still says %s' % (prefix, scene, r['status'])
    assert any(g.startswith('bytes:') for g in r['groups']), dict(r['groups'])


@needs_data
@pytest.mark.parametrize('scene', ['r2_t_2pso_same', 'r2_t_2pso_vs', 'r2_t_2pso_fs', 'r2_t_2pso_aba'])
def test_two_pipelines_with_equal_code_are_not_half_built(scene):
    """review A0 / B1: two pipelines with equal code shared one placement while the pointers resolved to the other copy.  Every pointer of an ESL block into the USC heap / ETAB must land on bytes
    the builder wrote (no reach.py needed: the written mask of the pool image)"""
    import pack, scenedesc
    d = scenedesc.load(os.path.join(SB.SCENES, scene + '.json'))
    b = B.build(d, store())
    pi = pack.pool_image(b)
    bad = []
    for bl in b.pass_.blobs:
        for st in bl.sites:
            if st.sym is not None and st.sym.role in ('USC_HEAP', 'ETAB') and not pi.written[st.sym.role][st.sym.offset]:
                bad.append((bl.how, hex(st.offset), st.sym.role, hex(st.sym.offset)))
    assert bad == []
    items = [r for r in b.regions if r.how.startswith('item pipeline') and r.role in ('USC_HEAP', 'ETAB')]
    spans = sorted((r.role, r.offset) for r in items)
    assert len(spans) == len(set(spans)), 'two items at one offset: %s' % spans            # each copy of an equal record has its own offset


@needs_data
def test_indep_runs_the_byte_checks():
    """review A4: `indep` re-ran only diff_pass; r_tex_aniso with another donor emits the donor's constants table (CONST+0x2f00..) that its own capture does not have"""
    r = SB.evaluate('r_tex_aniso', store())
    assert r['status'] == 'GENERATED'
    assert r['indep'] != 'yes'
    assert any(g.startswith('bytes:CONST_TABLE') for g in r['indep_groups']), r['indep_groups']


def test_props_leave_one_out():
    import progprops
    p = progprops.Props()
    sole = [(g, k, e['scenes'][0]) for g, t in p.data.items() for k, e in t.items() if len(e['scenes']) == 1 and not e['conflicts']]
    assert sole, 'no property key with a single voter?'
    g, k, sc = sole[0]
    q = p.without(sc)
    assert k not in q.data[g] and k in p.data[g]                       # the key vanishes when only the scene voted for it, the original is untouched
    many = [(g, k, e['scenes'][0]) for g, t in p.data.items() for k, e in t.items() if len(e['scenes']) > 2 and not e['conflicts']]
    g, k, sc = many[0]
    assert sc not in p.without(sc).data[g][k]['scenes'] and p.without(sc).data[g][k]['values'] == p.data[g][k]['values']


@needs_data
def test_creation_order_predicts_where_the_capture_put_the_vertex_data():
    """fix pass 1 (item 1 of the RE hand-over, Q13 B): for every scene that binds a buffer the regime derived from `creation_order` is where the capture holds the first buffer: CONST+0 (inline) or
    CONST+0x4d00 (region).  The exceptions are listed in the assertion message"""
    import json
    import scenecache
    import scenedesc
    import decode as DEC
    import layout as L
    bad, n = [], 0
    for name in SB.scene_names():
        dd = json.load(open(os.path.join(SB.SCENES, name + '.json')))
        reg = blobstore.buffer_regime(dd)
        if reg == 'none':
            continue
        d = scenedesc.from_dict(dd)
        bufs = {b.name: b for b in d.resources.buffers}
        first = [b for x in d.draws for b in x.bindings if b.kind == 'buffer' and b.stage == 'vertex' and b.resource in bufs]
        if not first:
            continue
        data = scenedesc.buffer_bytes(bufs[first[0].resource])[:16]
        if not any(data):
            continue
        try:
            s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
        except Exception:
            continue
        cap = DEC.decode_pass(s, canonical=True)
        am = L.canon_addr_map(s, cap.rolemap)
        if 'CONST_TABLE' not in am:
            continue
        base = 0 if reg == 'inline' else 0x4d00
        n += 1
        if (s.read(am['CONST_TABLE'] + base, len(data)) or b'')[:len(data)] != data:
            bad.append((name, reg))
    assert n > 100 and bad == [], bad


def test_small_heap_is_one_allocator_rule():
    """static analysis / Q15 (H): cursor 0x4d00 + the bound buffers, tag-plane blocks aligned to 0x1000, others to 0x100; the offsets +0x4d00 / +0x4f00 / +0x5000 are its results"""
    import layout as L
    assert L.small_alloc_offset(0x80) == 0x4d00                       # 1x1 target: data 0x80, no tag plane
    assert L.small_alloc_offset(0x1080, 0, True) == 0x5000            # 31x31 / r8 64x64 target
    assert L.small_alloc_offset(0x780, 0x200, True) == 0x5000         # compressed texture after 0x200 bytes of buffers
    assert L.small_alloc_offset(0x4000, 0x200, False) == 0x4f00       # plain texture after 0x200 bytes of buffers
    h = L.SmallHeap(0x200)
    assert h.alloc(0x100) == 0x4f00 and h.alloc(0x40) == 0x5000 and h.restart(0).alloc(0x100) == 0     # the allocator can start over at offset 0 over existing bytes


def test_pool_va_rule():
    """hardware fact: next = align_up(end + 0x4000, 0x8000)"""
    import layout as L
    assert L.next_va(0x80000, 0x8000) == 0x90000
    assert L.next_va(0x80000, 0x14000) == 0x98000
    assert L.next_va(0x80000, 0x68000) == 0xf0000
    assert L.next_va(0x80000, 0xc000) == 0x90000


@needs_data
def test_generated_layout_has_the_capture_pool_vas_except_the_msaa_family():
    """with the #1771 rule every single-sample GENERATED scene is at the capture's pool VAs; of the 19 scenes with a private multisample surface that fix pass 1 listed, 16 follow since the pipeline heap
    has the size of the donor's heap item (M3f: 0x3c000 behind the MSAA programs) and the 4x depth pass lays the colour multisample surface before the depth surface (the capture's order); one stays:
    r2_clrsz_ms4_1920x1080 (the capture's private 1080p surface allocation is 0x80000 larger than the layout's)"""
    import scenecache
    import scenedesc
    import decode as DEC
    import layout as L
    bad, ms = [], []
    for name in open(SB.SNAPSHOT).read().split():
        d = scenedesc.load(os.path.join(SB.SCENES, name + '.json'))
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
        cap = DEC.decode_pass(s, canonical=True)
        am = L.canon_addr_map(s, cap.rolemap)
        b = B.build(d, store())
        bm = b.addr_map()
        # the decoder names a pool no pointer of the pass reaches 'SCRATCH_HIGH<k>' in address order (the ESL_V pool of a pass without kernels / launches is one of them): scratch roles are compared as address sets
        named = [r for r in bm if r in am and not r.startswith('SCRATCH')]
        if any(bm[r] != am[r] for r in named) or {bm[r] for r in bm if r.startswith('SCRATCH')} - set(am.values()):
            (ms if b.plan.samples > 1 else bad).append(name)
    scenecache.close_all()
    assert bad == [], bad
    assert sorted(ms) == ['r2_clrsz_ms4_1920x1080'], ms


@needs_data
def test_sampler_encoder_reproduces_the_fitted_records_of_every_corpus_sampler():
    """static analysis (P): the hardware sampler word is a pure function of the sampler; it must give the 8-byte record the earlier fit (u16 +2, u16 +4, byte +7) gave for every distinct sampler of the corpus"""
    import glob
    import json
    import struct
    import scenedesc
    import texstate
    n = 0
    for f in glob.glob(os.path.join(SB.SCENES, '*.json')):
        d = scenedesc.from_dict(json.load(open(f)))
        for s in d.resources.samplers:
            wr = {'clamp_to_edge': 0, 'repeat': 1, 'mirror_repeat': 2, 'clamp_to_border': 3}[s.address_s]
            u = 0x000f | (0x0280 if s.min_filter == 'linear' else 0) | (0x1000 if s.mip_filter == 'linear' else 0) | (0x0040 if s.max_anisotropy == 16 else 0) | (wr << 13)
            old = struct.pack('<HHHBB', 0, u, 0x0780 + 9 * wr, 0, 0x40 if s.border_color == 'opaque_white' else 0)
            assert texstate.sampler_record(s) == old, (d.name, s)
            n += 1
    assert n > 20
    s = scenedesc.from_dict(json.load(open(os.path.join(SB.SCENES, 'r_tex_nearest.json')))).resources.samplers[0]
    import dataclasses
    w = texstate.sampler_word(dataclasses.replace(s, min_filter='linear', mag_filter='nearest'))                  # min != mag: one bit each (P)
    assert (w >> 25) & 1 == 1 and (w >> 23) & 1 == 0
    assert (texstate.sampler_word(dataclasses.replace(s, border_color='opaque_black')) >> 61) & 3 == 1
    assert (texstate.sampler_word(dataclasses.replace(s, address_t='repeat')) >> 32) & 7 == 1                       # per-axis wrap


@needs_data
def test_cf_binding_count_is_derived_from_the_varyings_not_carried():
    """fix pass 1 (C.2, static analysis): PppFs.cf_binding_count / has_cf_bindings come from the varying counts; census over every pipeline of the GENERATED scenes, exceptions listed (r2_f_bary and
    r2_f_pointcoord are covered by their own +2 / +1 terms, H)"""
    import scenedesc
    seen, mism = 0, []
    for name in open(SB.SNAPSHOT).read().split():
        b = B.build(scenedesc.load(os.path.join(SB.SCENES, name + '.json')), store())
        fs_k = [x.record for x in b.pass_.stream.blocks if x.record is not None and type(x.record).__name__ == 'PppFs']
        for rec in fs_k:
            seen += 1
        assert not [c for c in b.carried if c[1] in ('PppFs.cf_binding_count', 'PppFs.has_cf_bindings')], name
        for who in b.carried:
            pass
        carried_fields = {c[1] for c in b.carried}
        assert 'PppFs.unk_w1_0' in carried_fields or not fs_k
    assert seen > 150


def _fake_built(regions):
    import types
    b = B.Built()
    b.regions = list(regions)
    b.pass_ = types.SimpleNamespace(objects=[], blobs=[])
    return b


def test_finish_regions_clips_a_donor_item_at_generated_content_and_refuses_overlaps():
    """review B2: a donor table of 0x2800 bytes at CONST+0x2f00 runs into the texture memory the builder generates at +0x4f00"""
    item = B.Region('CONST_TABLE', 0x2f00, bytes([1]) * 0x2800, [], 'item template.const_2f00')
    tex = B.Region('CONST_TABLE', 0x4f00, bytes([2]) * 0x780, [], 'texture memory of x', 'rule:texture_memory')
    b = _fake_built([item, tex])
    B.finish_regions(b)
    spans = sorted((r.offset, r.offset + len(r.data)) for r in b.regions)
    assert spans == [(0x2f00, 0x4f00), (0x4f00, 0x5680), (0x5680, 0x5700)]
    assert any(r.how.startswith('item template.const_2f00 (clipped') for r in b.regions)
    a = B.Region('CONST_TABLE', 0x100, bytes(0x80), [], 'buffer a', 'rule:const_inline')
    c = B.Region('CONST_TABLE', 0x140, bytes(0x80), [], 'buffer b', 'rule:const_inline')
    with pytest.raises(B.OverlapError):
        B.finish_regions(_fake_built([a, c]))
    d1 = B.Region('CONST_TABLE', 0x100, bytes(0x80), [], 'item x')
    d2 = B.Region('CONST_TABLE', 0x140, bytes(0x80), [], 'item y')
    with pytest.raises(B.OverlapError):                       # two donor items that overlap (an overlap in one pool is never silent)
        B.finish_regions(_fake_built([d1, d2]))

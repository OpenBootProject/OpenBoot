# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""fix pass 1 (review A2 / B4): a comparison that did not run is NOT COMPARED, a set with a dangling pointer is not written, unmatched segments / sites are listed and gated"""
import os

import pytest

import blobstore
import build as B
import cmpset
import container as C
import gensets
from corpus import needs_data

_S = {}


def store():
    if 'x' not in _S:
        _S['x'] = blobstore.Store().load()
    return _S['x']


def idx():
    return {gensets.gen_name(p): (p, sc, t) for p, sc, t in gensets.proven_index()}


def test_a_comparison_that_did_not_run_is_not_zero():
    r = gensets.new_row('gen_x', 'x', 'g12_x', 'x')
    assert r['wrong'] is None and r['omitted'] is None and r['compared'] == 'NOT COMPARED'
    assert any('NOT COMPARED' in w for w in gensets._hold_reasons(r))
    r.update(compared='yes', wrong=0, omitted=0)
    assert gensets._hold_reasons(r) == []
    r['sites_unexplained'] = [('proven_only', (1, 2, 'sh4', 3, 4))]
    assert any('relocation sites' in w for w in gensets._hold_reasons(r))
    r['sites_unexplained'] = []
    r['unmatched_proven_nonzero'] = [(3, '0x1000', '0x1000', 5)]
    assert any('no counterpart' in w for w in gensets._hold_reasons(r))


@needs_data
@pytest.mark.parametrize('name', ['gen_cs33', 'gen_cs31', 'gen_cs255'])
def test_ta_clear_sets_are_compared_not_defaulted(name):
    """m3b wrote 'wrong 0 / omitted 0' for these three although the comparison never ran (segment lists of different length)"""
    p, sc, t = idx()[name]
    r = gensets.one(sc, p, t, store(), '/nonexistent', write=False)
    assert r['compared'] == 'yes', r['compared_why']
    assert r['wrong'] == 0 and r['omitted'] == 0
    assert r['hold'] == [], r['hold']


@needs_data
def test_a_set_with_a_dangling_pointer_is_not_written(tmp_path):
    p, sc, t = idx()['gen_rtri']
    orig = B.build

    calls = []

    def broken(*a, **kw):
        b = orig(*a, **kw)
        calls.append(1)
        if len(calls) == 1:                                   # the scoreboard run inside one() sees the intact pass; the set builder's own pass is the broken one
            return b
        b.regions = [r for r in b.regions if not r.how.startswith('item pipeline.code_2780')]      # the vertex code record is gone, the launch still points at it
        return b
    B.build = broken
    try:
        r = gensets.one(sc, p, t, store(), str(tmp_path))
    finally:
        B.build = orig
    assert r['dangling'] and r['files'] == [] and r['hold']
    assert os.listdir(str(tmp_path)) == []


def _seg(gpu, size, kind, body=b''):
    return C.Segment(gpu, size, kind, 0, 0, body, size, 'x')


def test_role_pairs_aligns_around_an_extra_generated_segment():
    """the VA-0 table of a TA clear has no counterpart in the proven set; a greedy scan paired it with the 0x10000-byte scissor pool and lost the rest"""
    g = C.Container(bytes(2512), [_seg(0, 0x10000, 0, b'\1' * 16), _seg(0x18000, 0x8000, 0, b'\2' * 16), _seg(0x28000, 0x10000, 0, b'\3' * 16)], [])
    p = C.Container(bytes(2512), [_seg(0x18000, 0x8000, 0, b'\2' * 16), _seg(0x30000, 0x10000, 0, b'\3' * 16)], [])
    um = {}
    pairs, anchors = cmpset.role_pairs(g, ['VA0', 'STREAM', 'SCISSOR'], p, allow_extra=True, unmatched=um)
    assert pairs == [(1, 0), (2, 1)] and um['gen'] == [0] and um['proven'] == []
    with pytest.raises(ValueError):
        cmpset.role_pairs(g, ['VA0', 'STREAM', 'SCISSOR'], p)            # without allow_extra an unmatched generated segment is refused


def test_a_heap_pairs_with_another_size():
    g = C.Container(bytes(2512), [_seg(1 << 40, 0x10000, C.K_HEAP, b'\1' * 16)], [])
    p = C.Container(bytes(2512), [_seg(1 << 40, 0x3c000, C.K_HEAP, b'\1' * 16)], [])
    pairs, _ = cmpset.role_pairs(g, ['USC_HEAP'], p)
    assert pairs == [(0, 0)]


@needs_data
def test_a_lossy_target_pool_is_mapped():
    """audit finding: gen_fbclossy (m3d) did not map the user-driver pool 0x10000058000 although the lossy render target lives at +0x800 and the proven set's pointers name it"""
    import pack
    import scenedesc
    import scoreboard as SB
    d = scenedesc.load(os.path.join(SB.SCENES, 'r3_fbc_lossy.json'))
    b = B.build(d, store())
    pk = pack.make_container(b, 'x')
    assert any(s.gpu == 0x10000058000 for s in pk.container.segments) and 'DRVPOOL58' in pk.segroles
    plain = B.build(scenedesc.load(os.path.join(SB.SCENES, 'r_tri.json')), store())
    assert not any(s.gpu == 0x10000058000 for s in pack.make_container(plain, 'y').container.segments)      # every other pass leaves it unmapped


@needs_data
def test_audit_finds_the_broken_set_on_disk_and_passes_a_good_one():
    import audit
    if not os.path.exists('./scratch/agxgen/m3a/gen_2draw.rpl'):
        pytest.skip('sets not staged')
    idx = {gensets.gen_name(p): (p, sc, t) for p, sc, t in gensets.proven_index()}
    bad = audit.audit_m3('gen_2draw', 'm3a', store(), idx)
    assert bad['dangling'] == 3 and audit.verdict(bad).startswith('hold')
    good = audit.audit_m3('gen_cullb', 'm3a', store(), idx)
    assert audit.verdict(good) == 'ok' and good['compared'] == 'yes' and good['wrong'] == 0

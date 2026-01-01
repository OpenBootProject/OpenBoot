# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1 stage S1b2: a fragment code record of ANOTHER size goes through the M3f chain allocator (rule usc_chain); pointers are re-resolved, the size class follows the rule."""
import copy
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))

from tools.agxgen import blobstore, build as B, pack, scenedesc, s1  # noqa: E402

need_store = pytest.mark.skipif(not os.path.isdir(blobstore.PAYLOAD_DIR), reason='blob store payloads absent')
SCENES = os.path.join(blobstore.SCENES_DIR)


class Case(object):
    """one base scene, its plain build, the captured fragment record split into preamble / main"""
    def __init__(self, scene):
        self.scene = scene
        self.path = os.path.join(SCENES, scene + '.json')
        self.store = blobstore.Store().load()
        self.b0 = B.build(scenedesc.load(self.path), self.store)
        self.pk0 = pack.make_container(self.b0, scene)
        self.donor = self.b0.donor
        sc = self.store.scenes[self.donor]
        self.code_local = sc['pipelines'][0]['fs_code']
        self.rec = self.store.payload(sc['items'][self.code_local]['name'])
        self.pre, self.main = s1.split_record(self.rec)

    def record(self, grow):
        """the captured main program with `grow` bytes of nops in front of its end (same function, longer record)"""
        return s1.code_record(self.main[:-4] + s1.NOP * (grow // 2) + self.main[-4:], self.pre)

    def build(self, record, force=False, tag='t'):
        st = s1.OverlayStore(self.store)
        d = s1.description_from(self.path, 's1x_' + tag, 'fs_s1x_' + tag, 'fragment float4 fs_s1x_%s() { return float4(0); }' % tag, 'test')
        a = s1.substitute_fragment(st, self.donor, 's1x_' + tag, d, record, force_rechain=force)
        props, _ = s1.aliased_props(st)
        with s1.descriptions_visible(st):
            b = B.build(scenedesc.from_dict(copy.deepcopy(d)), st, props=props)
        return st, a, b, pack.make_container(b, 's1x')


@pytest.fixture(scope='module', params=['r2_t0', 'r_vary', 'r_dep_d32'])
def case(request):
    if not os.path.isdir(blobstore.PAYLOAD_DIR):
        pytest.skip('blob store payloads absent')
    return Case(request.param)


@need_store
def test_same_size_record_through_the_allocator_reproduces_the_plain_build(case):
    st, a, b, pk = case.build(case.rec, force=True, tag='same')
    assert a['chain']['moved'] == {} and a['chain']['trimmed_tail'] == 0
    assert pk.container.to_bytes() == case.pk0.container.to_bytes()


@need_store
@pytest.mark.parametrize('grow', [0x40, 0x80, 0x100])
def test_bigger_record_moves_exactly_the_later_records_and_the_pointers_to_them(case, grow):
    rec = case.record(grow)
    assert len(rec) == len(case.rec) + grow
    st, a, b, pk = case.build(rec, tag='g%x' % grow)
    ch = a['chain']
    old = ch['old_tokens']
    k = [i for i, (o, sz) in enumerate(old) if sz == len(case.rec) and o == st.scenes[case.donor]['items'][case.code_local]['offset']][0]
    assert all(ch['tokens'][i][0] == old[i][0] for i in range(k + 1))                      # nothing before / at the fragment record moves
    assert all(ch['tokens'][i][0] == old[i][0] + grow for i in range(k + 1, len(old)))    # everything behind it moves by the growth
    assert a['class_byte'] == s1.class_byte(len(rec))
    exp, bad = s1.explain_chain_diff(case.b0, b, ch)
    assert not bad, bad
    assert exp                                                                             # something did move: the pointers are listed
    # reached records: the same bytes at the moved offsets (the USC pool of the new build)
    from tools.agxgen import layout as L
    import tools.agxgen.pack as P
    pi0 = P.pool_image(case.b0, case.b0.addr_map())
    pi1 = P.pool_image(b, b.addr_map())
    u0, u1 = pi0.pools[L.USC_HEAP], pi1.pools[L.USC_HEAP]
    conv = s1.chain_conv(ch)
    for local, d in st.scenes[case.donor]['items'].items():
        if d['role'] == 'USC' and d['offset'] >= blobstore.USC_PREFIX and d['offset'] != st.scenes[case.donor]['items'][case.code_local]['offset']:
            n = d['length']
            assert bytes(u1[conv(d['offset']):conv(d['offset']) + n]) == bytes(u0[d['offset']:d['offset'] + n]), local


@need_store
def test_chain_that_outgrows_the_heap_trims_only_the_unreached_tail_or_refuses():
    c = Case('r_vary')
    st, a, b, pk = c.build(c.record(0x80), tag='big')
    assert a['chain']['trimmed_tail'] in (0x40, 0x80)
    end = a['chain']['tokens'][-1][0] + a['chain']['tokens'][-1][1]
    assert end <= st.scenes[c.donor]['roles']['USC']['size']
    with pytest.raises(ValueError):
        c.build(c.record(0x4000), tag='huge')              # more than the unreached tail can give: refused, not silently overlapped


@need_store
def test_standard_checks_pass_for_a_synthetic_bigger_record(tmp_path):
    c = Case('r2_t0')
    st, a, b, pk = c.build(c.record(0x80), tag='chk')
    from tools.agxgen import decode as DEC, reach as RCH, shifted as SH
    R, R0 = RCH.built_reach(b, pk.pools), RCH.built_reach(c.b0, c.pk0.pools)
    assert not RCH.new_dangling(R, R0) and not RCH.container_dangling(pk.container, c.pk0.container, RCH.runtime_ranges(b))
    img, p2, amap = SH.built_roundtrip(b)
    assert not DEC.diff_pass(SH.masked(b.pass_), SH.masked(p2), ignore=())

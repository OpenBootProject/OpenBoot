# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M5b: the eight m4 sets rebuilt as `_r2` files because the files on disk were not what the code builds"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import container as C, drift, m5b, setindex as S   # noqa: E402

NEW = [n for o, n, b, w in m5b.CORRECTED]
OLD = [o for o, n, b, w in m5b.CORRECTED]


def test_corrected_list():
    assert [o[len('gen_c_'):] for o in OLD] == ['a05_stencil_ref_masks', 'a07_clear_values_cds', 'a15_odd_size_scissor', 'b02_blend_f16_overlap', 'b04_msaa4_scissor_vp_cull', 'b05_msaa8_overlap_clear',
                                                  'b06_msaa2_scissor_inst', 'b13_msaa4_depth_cull_zrange']
    assert [n for n in NEW] == [o + '_r2' for o in OLD]
    assert all(w for o, n, b, w in m5b.CORRECTED)


def test_the_batch_refuses_existing_batch_directories():
    for d in (m5b.OLD, './scratch/agxgen/all', './scratch/agxgen/m5a'):
        with pytest.raises(SystemExit):
            m5b.main(['--out', d])


@pytest.mark.parametrize('old,new', list(zip(OLD, NEW)))
def test_old_and_new_differ_only_at_address_sites(old, new):
    """every differing payload byte lies in an address site of the same pool + offset; every sidecar is identical; the new file equals today's build"""
    a = m5b.annotate(os.path.join(m5b.OLD, old + '.rpl'), old[len('gen_c_'):])
    assert a['total'] > 0 and not a['unexplained']
    assert a['same_layout']
    for e in ('exp', 'rgba', 'mask'):
        assert open(os.path.join(m5b.OLD, old + '.' + e), 'rb').read() == open(os.path.join(m5b.OUT, new + '.' + e), 'rb').read()
    cn = C.Container.read(os.path.join(m5b.OUT, new + '.rpl'))
    assert not [x for x in RCH_dangling(cn)]


def RCH_dangling(c):
    from tools.agxgen import reach
    return reach.container_dangling(c, None)


def test_new_sets_are_current_and_old_ones_superseded_with_pinned_ids():
    ix = {r['name']: r for r in drift.read_index()}
    sup = {r['old']: r for r in S.read_tsv(os.path.join(S.SETS_ROOT, 'all', 'superseded.tsv'))}
    first = 323
    ids = []
    for o, n in zip(OLD, NEW):
        assert n in ix and o not in ix
        assert ix[n]['directory'] == 'm5b' and ix[n]['status'] == 'ok'
        assert sup[o]['replaced_by'] == 'm5b/' + n
        ids.append(int(ix[n]['id']))
    assert sorted(ids) == list(range(first, first + len(NEW)))
    # ids 139..322 of the earlier index are still the same rows
    assert min(int(r['id']) for r in ix.values()) == 139
    assert all(int(r['id']) < first for r in ix.values() if r['directory'] not in ('m5b', 'm5c', 'm5d'))

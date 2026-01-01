# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3 scoreboard: every scene of corpus 3 is GENERATED / DIFF / UNSUPPORTED / ERROR; the GENERATED set may only grow, no scene is ERROR."""
import os

import pytest

import scoreboard as SB
from corpus import needs_data

_R = {}


def results():
    if 'r' not in _R:
        _R['r'] = SB.run()
    return _R['r']


def snapshot():
    return [x for x in open(SB.SNAPSHOT).read().split() if x]


def test_proven_sets_parse():
    m = SB.proven_sets()
    if not m:
        pytest.skip('replay INDEX files absent')
    assert m['r_tri'] == ['g12_rtri']
    assert 'g12_cullb' in m['r2_t_cull_back_ccwfront']
    assert sum(len(v) for v in m.values()) == 130


def test_group_of_drops_indices():
    assert SB.group_of('stream[12].record', 'cull.cull_front') == 'stream[].record.cull.cull_front'
    assert SB.group_of('obj:D1 set at +0x300', 'tex[0].base') == 'D1 set at +0x300.tex[].base'


def test_every_scene_has_a_description():
    assert len(SB.scene_names()) == 271


@needs_data
def test_no_scene_is_an_error():
    bad = [(r['scene'], r['reasons']) for r in results() if r['status'] == 'ERROR']
    assert bad == []


@needs_data
def test_statuses_are_known_and_unsupported_names_a_feature():
    for r in results():
        assert r['status'] in ('GENERATED', 'DIFF', 'UNSUPPORTED', 'ERROR')
        if r['status'] == 'UNSUPPORTED':
            assert r['features'] and r['reasons']
        if r['status'] == 'GENERATED':
            assert r['n'] == 0


@needs_data
def test_generated_set_only_grows():
    snap = snapshot()
    assert snap
    now = set(SB.generated(results()))
    dropped = {l.split('\t')[0] for l in open(os.path.join(os.path.dirname(SB.SNAPSHOT), 'm3_generated_dropped.txt')).read().splitlines() if l.strip() and not l.startswith('#')}
    lost = [s for s in snap if s not in now and s not in dropped]
    assert lost == [], 'scenes that were GENERATED in the committed snapshot and are not now (a scene may only leave for a reason listed in tests/data/m3_generated_dropped.txt): %s' % lost
    new = sorted(now - set(snap))
    assert new == [], 'scenes GENERATED now but missing from the snapshot (run: python3 -m tools.agxgen.scoreboard --snapshot): %s' % new

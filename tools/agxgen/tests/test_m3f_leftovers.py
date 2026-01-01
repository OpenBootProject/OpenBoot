# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3f leftovers: r3_ms4_store (the harness's unattached 1x texture is in the description), r2_clrdraw_C_S (tests/test_prefill.py), the occlusion-query scenes (refused with their exact reason)."""
import copy
import json
import os

import pytest

import blobstore
import build as B
import scenedesc
import scoreboard as SB
from corpus import needs_data

_S = {}


def store():
    if 'st' not in _S:
        _S['st'] = blobstore.Store().load()
    return _S['st']


def desc_dict(name):
    with open(os.path.join(SB.SCENES, name + '.json')) as f:
        return json.load(f)


def test_the_unattached_resolve_texture_is_in_the_description_of_r3_ms4_store_only():
    d = scenedesc.load(os.path.join(SB.SCENES, 'r3_ms4_store.json'))
    c = d.targets.color[0]
    assert c.store == 'store' and c.resolve is None
    assert c.spare_resolve is not None and (c.spare_resolve.samples, c.spare_resolve.width, c.spare_resolve.format) == (1, 64, 'rgba8_unorm')
    with_spare = [n for n in SB.scene_names() if any(x.get('spare_resolve') for x in desc_dict(n)['targets']['color'])]
    assert with_spare == ['r3_ms4_store']
    assert scenedesc.load(os.path.join(SB.SCENES, 'r3_ms4_resolve.json')).targets.color[0].spare_resolve is None


@needs_data
def test_r3_ms4_store_is_generated_with_zero_overrides():
    r = SB.evaluate('r3_ms4_store', store(), indep=False)
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], dict(r['groups']), r['reasons'])


@needs_data
def test_a_description_that_does_not_carry_the_unattached_texture_is_still_refused():
    """without spare_resolve the allocation of the capture has no role in the layout: refused as before, never built to a different layout"""
    d = desc_dict('r3_ms4_store')
    for c in d['targets']['color']:
        c.pop('spare_resolve', None)
    with pytest.raises(B.NotSupported) as e:
        B.build(scenedesc.from_dict(d), store())
    assert 'unreferenced 1x render-target allocation' in e.value.reason


@needs_data
def test_the_unattached_texture_has_its_own_allocation_in_the_built_layout():
    b = B.build(scenedesc.load(os.path.join(SB.SCENES, 'r3_ms4_store.json')), store())
    roles = {o.role for o in b.layout.objects} | set(b.layout.addr_map())
    assert 'RT_COLOR0' in roles and 'RT_MS0' in roles


@needs_data
@pytest.mark.parametrize('name', ['r_occl', 'r3_occl_bool', 'r3_occl_count'])
def test_occlusion_query_scenes_are_refused_with_the_exact_reason(name):
    """UNSUPPORTED, not guessed: the pass needs a driver pre-draw kernel launch, two stream records without a rule and the visibility-buffer trailer entry (Q19 B); three captures, no census"""
    r = SB.evaluate(name, store(), indep=False)
    assert r['status'] == 'UNSUPPORTED' and 'occlusion query' in r['features'] and 'visibility buffer / layers' in r['features'], (r['status'], r['features'])
    assert 'Q19 B' in r['reasons'][0] and 'PppFr2' in r['reasons'][0] or 'Q19 B' in r['reasons'][0]

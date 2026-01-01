# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4 reach: what the blob store admits.  Free properties build with the SAME store items as the unmodified captured scene; bound properties are refused (no donor) or pick another donor."""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import blobstore                       # noqa: E402
from tools.agxgen.m4 import make, missing, mutate, probe, reach   # noqa: E402

from corpus import needs_data                            # noqa: E402


def status(scene, mutation):
    d0 = probe.scene_dict(scene)
    st, det, donor, sig = probe.try_build(d0)
    assert st == 'OK', (scene, st, det)
    x = mutate.apply(d0, mutation)
    assert x is not None
    return probe.try_build(x, sig)[0]


@needs_data
@pytest.mark.parametrize('scene,mut', [('r_dep_d32', 'cull_back_ccw'), ('r_dep_d32', 'viewport_depth_range'), ('r_dep_d32', 'depth_compare_greater'), ('r_dep_d32', 'clear_depth'), ('r3_st_inc_store', 'stencil_masks'),
                                       ('r_tri', 'scissor_unaligned'), ('r_tri', 'clear_color'), ('r_tri', 'size_96x80'), ('r_tri', 'vertex_data'), ('r_ms4', 'scissor_aligned'), ('r_dep_d32', 'draw2_bias'),
                                       ('r_inst', 'instance_count_2'), ('r_dep_d32', 'add_draw'), ('r_tri', 'primitive_lines')])          # M3f: draw count and primitive type are no program keys
def test_free_property_builds_with_the_same_store_items(scene, mut):
    assert status(scene, mut) == 'OK'


@needs_data
@pytest.mark.parametrize('scene,mut', [('r_tri', 'write_mask_rb'), ('r_dep_d32', 'draw2_cull'), ('r_ms4', 'size_128')])
def test_bound_property_is_refused(scene, mut):
    assert status(scene, mut) in ('REFUSED', 'OK_OTHER_ITEMS')
    assert status(scene, mut) != 'OK'


@needs_data
def test_reach_numbers_of_the_store():
    n = reach.numbers(reach.census())
    assert n['scenes'] == 271 and n['pipeline_keys'] == 100 and n['pass_program_keys'] == 75
    assert n['cross_product'] == 100 * 75 and n['pipeline_pass_pairs'] == 111
    assert n['jointly_usable'] <= n['scene_keys'] and n['generated'] >= 222


@needs_data
def test_tier_c_missing_parts_are_named():
    parts = missing.store_parts()
    r = {n: missing.analyse(n, parts) for n, c in make.COMBOS.items() if c.tier == 'C'}
    assert r['c01_depth_blend_2draw']['pipes_missing'] and 'blend' in r['c01_depth_blend_2draw']['pipes_missing'][0] and 'depth32_float' in r['c01_depth_blend_2draw']['pipes_missing'][0]
    assert r['c07_depth_cmp3']['struct_missing'] and not r['c07_depth_cmp3']['pipes_missing'] and not r['c07_depth_cmp3']['pass_missing']
    assert 'BUILT since M3f' in missing.blobs_text(r['c13_strip_depth'])
    assert r['c04_mrt4_writemasks']['pipes_missing'] and 'mask=rb' in r['c04_mrt4_writemasks']['pipes_missing'][0]
    assert not any(x['key_in_store'] for x in r.values())
    assert [n for n, x in r.items() if x['builder'] == 'BUILT'] == ['c07_depth_cmp3', 'c08_bias_equal3', 'c13_strip_depth']          # the other ten name a missing item and are refused


@needs_data
def test_the_six_refrast_combinations_are_classified():
    rows = {n: t for n, t, st, donor, det in missing.classify_six(missing.store_parts())}
    assert rows['combo_scissor_cull_viewport'] == 'A'
    assert [rows[n] for n in ('combo_depth_blend_2draw', 'combo_stencil_mask_then_draw', 'combo_msaa4_depth', 'combo_mrt_writemask', 'combo_bias_equal')] == ['C'] * 5

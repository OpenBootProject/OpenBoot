# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3: families of scenes that flip from UNSUPPORTED / DIFF to GENERATED, the precise NotSupported reasons of what the builder refuses, the rules of rules.py."""
import os

import pytest

import blobstore
import build as B
import rules
import scenedesc
import scoreboard as SB
from corpus import needs_data

_S = {}


def store():
    if 'st' not in _S:
        _S['st'] = blobstore.Store().load()
    return _S['st']


def ev(name):
    return SB.evaluate(name, store(), indep=False)


FAMILIES = {
    'raster': ['r2_t_cull_back_ccwfront', 'r2_t_cull_none_cw', 'r2_t_scis32', 'r2_t_scis48', 'r2_t_scis64', 'r2_t_scis128', 'r2_t_scis256', 'r2_t_scissor', 'r2_t_vp_scissor', 'r2_t_vp_depth',
               'r_viewport', 'r_tri50', 'r2_t_wmask0', 'r_bl_mask', 'r3_depthclamp', 'r3_depthclip'],
    'draws': ['r2_t_2draw', 'r2_t_2pso_aba', 'r2_t_2pso_both', 'r2_t_2pso_fs', 'r2_t_2pso_same', 'r2_t_2pso_vs', 'r_inst', 'r_points', 'r_idx16', 'r_idx32', 'r3_restart16', 'r3_restart32',
              'r3_basevertex', 'r2_t_vsbuf', 'r2_t_vbo16', 'r2_t_vbo64', 'r2_t_vbo256', 'r_cull'],
    'depth': ['r2_t_depth0', 'r_dep_d32', 'r_depth_equal', 'r_depth_nowrite', 'r_depth_bias', 'r2_t_bias_const', 'r2_t_bias_slope_clamp', 'r_dep_d32s8', 'r_st_repl_ne', 'r_st_twosided', 'r3_st_inc_store',
              'r3_st_repl_store'],
    'blend': ['r_bl_add', 'r_bl_alpha', 'r_bl_const', 'r_bl_dual', 'r_bl_max', 'r_bl_min', 'r_bl_mult', 'r_bl_premul', 'r_bl_revsub', 'r_discard'],
    'varyings_and_geometry': ['r2_f_interp_flat', 'r2_f_interp_noperspective', 'r2_f_bary', 'r2_f_dfdx', 'r2_f_front', 'r2_geo_1k', 'r2_geo_4m', 'r3_geo_10k_256', 'r2_geo_partial'],
}


@needs_data
@pytest.mark.parametrize('family,name', [(f, n) for f, v in FAMILIES.items() for n in v])
def test_family_scene_is_generated_with_zero_overrides(family, name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6], r['features'])
    assert r['n'] == 0


@needs_data
@pytest.mark.parametrize('name', ['r_lines', 'r_lstrip', 'r_tstrip', 'r_wire', 'r2_t_vp', 'r2_t_scis16', 'r_depth_always'])
def test_placement_only_scenes_differ_only_in_the_heap_offset_of_the_pass_programs(name):
    r = ev(name)
    assert r['status'] in ('DIFF', 'GENERATED')
    if r['status'] == 'DIFF':
        assert r['placement'] and len(r['groups']) == 1, r['groups']


REFUSALS = {
    'r_tess': 'tessellation draw', 'r_mesh': 'mesh draw', 'r_occl': 'occlusion query',   # r3_ms4_depth, r3_fbc_lossy, r3_vbuf_multi, r3_scis_array are GENERATED since M3d (tests/test_build_m3d.py)

}


@needs_data
@pytest.mark.parametrize('name,feature', sorted(REFUSALS.items()))
def test_builder_refuses_with_a_precise_feature(name, feature):
    r = ev(name)
    assert r['status'] == 'UNSUPPORTED', (r['status'], r['groups'])
    assert feature in r['features'], r['features']


def test_rule_table_has_status_and_evidence_for_every_rule():
    for k, (st, text, ev_) in rules.RULES.items():
        assert st in ('P', 'H', 'C'), k
        assert text and ev_, k
    for k in ('scissor_region_clip', 'primitive_class', 'fill_lines', 'indexed_draw', 'depth_attachment', 'stencil_attachment', 'depth_bias', 'blend_constant', 'const_region',
              'tile_bg_program_flag', 'output_select_varyings', 'fragment_control2'):
        assert k in rules.RULES, k


class _Pl(object):
    """just enough of Plan for the geometry rules"""
    def __init__(self, w, h, vp, scissors=()):
        class R(object):
            pass
        self.raster = R()
        self.raster.viewports = [vp]
        self.raster.scissors = list(scissors)
        self.width, self.height = w, h


def _vp(x, y, w, h):
    return scenedesc.Viewport(x=x, y=y, w=w, h=h, znear=0.0, zfar=1.0)


def test_tile_aligned_scissor_uses_the_region_clip_only():
    R = scenedesc.Rect
    for sw in (32, 64, 128, 256):
        pl = _Pl(256, 256, _vp(0, 0, 256, 256), [R(x=0, y=0, w=sw, h=sw)])
        assert rules.scissor_entry(pl) is None
        assert rules.region_clip(pl) == {'region_clip.min_x': 0, 'region_clip.min_y': 0, 'region_clip.max_x': sw // 32 - 1, 'region_clip.max_y': sw // 32 - 1}
    for sw in (16, 48):
        pl = _Pl(256, 256, _vp(0, 0, 256, 256), [R(x=0, y=0, w=sw, h=sw)])
        assert rules.scissor_entry(pl) == {'min_x': 0, 'min_y': 0, 'max_x': sw, 'max_y': sw}
        assert rules.region_clip(pl)['region_clip.max_x'] == (sw - 1) // 32
    pl = _Pl(64, 64, _vp(8, 8, 48, 40), [R(x=16, y=16, w=32, h=32)])
    assert rules.scissor_entry(pl) == {'min_x': 16, 'min_y': 16, 'max_x': 48, 'max_y': 48}


def test_zls_layout_of_the_64x64_planes():
    import formats
    assert formats.zls_layout('depth32_float', 64, 64) == (0x4000, 0x80, None, 0, 0, 0x8000)
    d, t, so, sd, st, alloc = formats.zls_layout('depth32_float_stencil8', 64, 64)
    assert (so, sd, st, alloc) == (0x8000, 0x1000, 0x80, 0xc000)


def test_not_supported_is_a_value_error_with_feature_keys():
    e = rules.NotSupported('x (detail)', ['f1', 'f2'])
    assert isinstance(e, ValueError) and e.features == ['f1', 'f2'] and e.reason == 'x (detail)'
    assert issubclass(B.NeedsRule, B.NotSupported) and B.Unsupported is B.NotSupported


@needs_data
@pytest.mark.parametrize('name', ['r2_t_vp', 'r2_t_scis16', 'r_tri2', 'r_vary', 'r_wire'])
def test_placement_scenes_compare_as_item_and_offset(name):
    """item 1b: pointers into the USC heap are compared as (item, offset inside the item): GENERATED with the placement flag set"""
    r = ev(name)
    assert r['status'] == 'GENERATED' and r['placement'] and r['n'] == 0, (r['status'], dict(r['groups']))


@needs_data
def test_a_pointer_to_another_item_is_not_placement():
    import copy as _copy
    import scenecache
    import decode as DEC
    import build as B
    import scenedesc
    st = SB.blobstore.Store().load()
    name = 'r2_t_vp'
    d = scenedesc.load(os.path.join(SB.SCENES, name + '.json'))
    cap = DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], name)), canonical=True)
    built = B.build(d, st, ctx=B.ctx_of(cap))
    assert SB.placement_same_items(built, cap, name, st)
    x = [b for b in built.pass_.blobs if b.how == 'user.eot_a_va'][0]
    i = [k for k, s in enumerate(x.sites) if s.form == 'shdr'][0]
    s2 = _copy.copy(x.sites[i])
    x.sites[i] = type(s2)(s2.offset, s2.form, s2.va, type(s2.sym)('USC_HEAP', s2.sym.offset + 4))
    assert not SB.placement_same_items(built, cap, name, st)


def test_a_colour_format_without_a_row_is_refused():
    """the formats with a row in formats.TILE_FORMAT_WORD are built; any other colour format is refused by name"""
    d = scenedesc.to_dict(scenedesc.load(os.path.join(SB.SCENES, 'r_tri.json')))
    d['targets']['color'][0]['format'] = 'bc1_rgba'
    d['targets']['color'][0]['texture']['format'] = 'bc1_rgba'
    with pytest.raises(B.NotSupported) as e:
        B.build(scenedesc.from_dict(d), store(), policy='inline')
    assert 'colour format other than rgba8_unorm / bgra8_unorm' in e.value.features

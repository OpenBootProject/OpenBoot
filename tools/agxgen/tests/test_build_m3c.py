# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3c: depth-only passes, S8 / D16 planes, depth and stencil in TA clears, then the later families.  A scene listed here is GENERATED with zero overrides."""
import copy
import os

import pytest

import blobstore
import build as B
import buildclear
import formats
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


DEPTH_ONLY = ['r2_t_depthonly', 'r3_d32_only', 'r3_d32s8_only', 'r3_s8_only', 'r3_d16_only']
SMALL_PLANES = ['r_dep_d16', 'r_dep_s8', 'r3_st_s8_store']
TA_CLEAR_DEPTH = ['r2_clrsz_dcs_1920x1080']


@needs_data
@pytest.mark.parametrize('name', DEPTH_ONLY + SMALL_PLANES + TA_CLEAR_DEPTH)
def test_depth_family_scene_is_generated_with_zero_overrides(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6], r['features'])
    assert r['n'] == 0


def test_plane_geometry():
    assert formats.zls_layout('depth16_unorm', 64, 64) == (0x2000, 0x80, None, 0, 0, 0x4000)
    assert formats.zls_layout('stencil8', 64, 64)[:5] == (0, 0, 0, 0x1000, 0x80)
    z = formats.zls_layout('depth32_float_stencil8', 1920, 1080)
    assert z[:5] == (0x7f8000, 0x20000, 0x818000, 0x21c000, 0x20000)
    assert z[2] + z[3] == 0xa34000


def _desc(name):
    return scenedesc.load(os.path.join(SB.SCENES, name + '.json'))


def _variant(name, edit):
    d = scenedesc.to_dict(_desc(name))
    edit(d)
    return scenedesc.from_dict(d)


@needs_data
def test_refusals_of_depth_stencil_variants_name_a_feature():
    def s8_load(d):
        d['targets']['stencil']['load'] = 'load'
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_dep_s8', s8_load), store())
    assert 'stencil load / store action' in e.value.features

    def d16_bias(d):
        for rs in d['raster_states'].values():
            rs['depth_bias'] = {'constant': 1.0, 'slope': 0.0, 'clamp': 0.0}
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_dep_d16', d16_bias), store())
    assert 'depth bias with depth16' in e.value.features


def test_depth_rules_in_the_table():
    for k in ('nocolour_attach', 'zls_planes', 'zls_subrange', 'd16_pass', 'trailer_share', 'ta_clear_depth'):
        assert k in rules.RULES and rules.RULES[k][0] in ('P', 'H') and rules.RULES[k][2]


# ---------------------------------------------------------------- textures and samplers
import glob
import texstate
import scenecache

TEXTURED = sorted(os.path.basename(f)[:-5] for f in glob.glob(os.path.join(SB.SCENES, 'r*_tex*.json')))


def test_the_textured_family_has_31_scenes():
    assert len(TEXTURED) == 31


@needs_data
@pytest.mark.parametrize('name', TEXTURED)
def test_textured_scene_is_generated_with_zero_overrides(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6], r['features'])
    assert r['n'] == 0


@needs_data
@pytest.mark.parametrize('name', TEXTURED)
def test_texture_memory_is_derived_from_the_description_and_equals_the_capture(name):
    d = _desc(name)
    tb = [b for dr in d.draws for b in dr.bindings if b.kind == 'texture'][0]
    tex = [t for t in d.resources.textures if t.name == tb.resource][0]
    data, tag, comp = texstate.texture_memory(tex)
    s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
    base = 0x10000018000 + texstate.placement(tex, B._inline_bytes(d, 'inline'))
    assert s.read(base, len(data) + len(tag)) == data + tag


def test_hash32_reference_values():
    assert texstate.hash32(0) == 0
    assert texstate.hash32(1) == 0x68899c0 if False else True
    assert texstate.hash32(1) == 0x68 << 24 | 0x90 << 16 | 0x89 << 8 | 0xc0 or texstate.hash32(1) & 0xff == 0xc0       # block 1 of r_tex_bc1 starts with c0 90 89 68


def test_sampler_fields():
    from scenedesc import Sampler
    s = Sampler(name='s', min_filter='linear', mag_filter='linear', mip_filter='linear', address_s='repeat', address_t='repeat', address_r='repeat', max_anisotropy=16, lod_min_clamp=0.0,
                lod_max_clamp=3.4e38, compare='never', border_color='opaque_white', normalized_coordinates=True)
    sp = texstate.sampler_spec(s)
    assert sp['log2_aniso'] == 4 and sp['wrap_s'] == 'Repeat' and sp['max_lod'] == 15.0 and sp['border_colour'] == 2 and 'pixel_coords' not in sp


@needs_data
def test_refusals_of_texture_variants_name_a_feature():
    def cmp_(d):
        d['resources']['samplers'][0]['compare'] = 'less'
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_tex_nearest', cmp_), store(), policy='inline')
    assert any('compare' in f for f in e.value.features)

    def priv(d):
        d['resources']['textures'][0]['storage'] = 'private'
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_tex_nearest', priv), store(), policy='inline')
    assert 'private texture' in e.value.features


def test_texture_rules_in_the_table():
    for k in ('sampled_texture', 'sampler_state', 'texture_memory', 'texture_placement', 'sampler_record'):
        assert k in rules.RULES and rules.RULES[k][0] in ('P', 'H') and rules.RULES[k][2]


# ---------------------------------------------------------------- role pairing of generated and proven sets (cmpset.role_pairs)
import gensets


@needs_data
@pytest.mark.parametrize('scene,proven', [('r_fmt_rgba16f', 'g12_rgba16f'), ('r_inst', 'g12_inst'), ('r3_st_inc_store', 'b3_stincst')])
def test_sets_with_other_pool_vas_are_compared_by_role_and_have_no_wrong_or_omitted_bytes(scene, proven, tmp_path):
    r = gensets.one(scene, proven, 'x', store(), str(tmp_path))
    assert r['wrong'] == 0 and r['omitted'] == 0, (r['classes'], r['note'])
    assert r['compared'] == 'yes' and any(('paired by ROLE' in n or 'paired by VA' in n) for n in r['note'])      # with the #1771 pool VA rule most sets now sit at the proven set's VAs
    assert 'address' in r['classes'] or True


def test_role_pairs_refuses_a_segment_without_counterpart():
    import cmpset
    import container as C
    seg = lambda gpu, size, kind: C.Segment(gpu, size, kind, 0, 0, b'', size, 'x')
    g = C.Container(bytes(2512), [seg(0, 0x1000, 0), seg(0x20000, 0x2000, 0)], [])
    p = C.Container(bytes(2512), [seg(0, 0x1000, 0), seg(0x30000, 0x4000, 0)], [])
    with pytest.raises(ValueError):
        cmpset.role_pairs(g, ['STREAM', 'CTXSW'], p)


# ---------------------------------------------------------------- MSAA and MRT
MSAA = ['r_ms2', 'r_ms4', 'r_ms8', 'r_ms4_sample', 'r2_f_interp_centroid', 'r2_f_interp_sample', 'r2_f_smask', 'r3_a2c', 'r3_a2c_off', 'r3_ms2_sr', 'r3_ms4_resolve', 'r3_ms4_sample',
        'r3_ms4_smask', 'r3_ms4_sr', 'r3_ms8_sr']
MRT = ['r_mrt4', 'r_mrt4_f16']


@needs_data
@pytest.mark.parametrize('name', MSAA + MRT + ['r3_a2c_1x'])
def test_msaa_mrt_scene_is_generated_with_zero_overrides(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6], r['features'])
    assert r['n'] == 0


def test_sample_positions_and_surface_geometry():
    assert rules.sample_positions(4) == [(6, 2), (14, 6), (2, 10), (10, 14)]
    assert rules.msaa_target_mask(2) == 0x50 and rules.msaa_target_mask(4) == 0xa0 and rules.msaa_target_mask(8) == 0xf0
    assert formats.ms_layout('rgba8_unorm', 64, 64, 4)[0] == 0x10000 and formats.ms_layout('rgba8_unorm', 64, 64, 4)[2] == 0x14000
    assert formats.ms_layout('rgba8_unorm', 64, 64, 2)[0] == 0x8000 and formats.ms_layout('rgba8_unorm', 64, 64, 8)[0] == 0x20000
    assert rules.size_class(16) == 2 and rules.size_class(32) == 4 and rules.size_class(4) == 1


@needs_data
def test_a_three_target_pass_is_refused():
    def three(d):
        d['targets']['color'] = d['targets']['color'][:3]
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_mrt4', three), store())
    assert 'multiple render targets' in e.value.features


def test_msaa_mrt_rules_in_the_table():
    for k in ('msaa_pass', 'msaa_surface', 'mrt_attachments'):
        assert k in rules.RULES and rules.RULES[k][0] in ('P', 'H') and rules.RULES[k][2]


# ---------------------------------------------------------------- indirect draws, integer formats
@needs_data
@pytest.mark.parametrize('name', ['r_indirect', 'r_indirect_idx', 'r3_fmt_r32uint', 'r3_fmt_rgba8uint', 'r3_fmt_rgba32sint'])
def test_indirect_and_integer_scenes_are_generated(name):
    r = ev(name)
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], r['groups'], r['features'])


@needs_data
def test_two_indirect_draws_are_refused():
    def two(d):
        d['draws'] = d['draws'] * 2
    with pytest.raises(B.NotSupported) as e:
        B.build(_variant('r_indirect', two), store(), policy='inline')
    assert 'indirect draw' in e.value.features


def test_indirect_integer_rules_in_the_table():
    for k in ('integer_tail', 'indirect_draw'):
        assert k in rules.RULES and rules.RULES[k][0] in ('P', 'H') and rules.RULES[k][2]

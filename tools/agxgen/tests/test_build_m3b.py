# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3b: TA-kernel clears (no-draw passes), later families.  A scene listed here is GENERATED with zero overrides (the leaf diff, the byte level and the shifted-address round trip all hold)."""
import pytest

import blobstore
import build as B
import buildclear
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


TA_CLEAR = ['r2_clrsz_33x33', 'r2_clrsz_64x64', 'r2_clrsz_65x65', 'r2_clrsz_100x100', 'r2_clrsz_255x255', 'r2_clrsz_256x256', 'r2_clrsz_257x257', 'r2_clrsz_1000x600', 'r2_clrsz_1920x1080',
            'r2_clrsz_3840x2160', 'r2_clrfmt_bgra8', 'r2_clrfmt_bgra8_1920x1080', 'r2_t_nodraw_plain', 'r2_t_nodraw_vp', 'r_clear', 'r_clear50']
TA_CLEAR_FORMATS = ['r2_clrsz_31x31', 'r2_clrfmt_r8', 'r2_clrfmt_rg8', 'r2_clrfmt_r16f', 'r2_clrfmt_r32f', 'r2_clrfmt_rg16f', 'r2_clrfmt_rgb10a2', 'r2_clrfmt_rgba16f', 'r2_clrfmt_rgba16u',
                     'r2_clrfmt_rgba32f', 'r2_clrfmt_srgb8', 'r2_clrfmt_rgba16f_1920x1080']


@needs_data
@pytest.mark.parametrize('name', TA_CLEAR + TA_CLEAR_FORMATS)
def test_ta_clear_scene_is_generated_with_zero_overrides(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6])
    assert r['n'] == 0


def test_ta_clear_formulas():
    assert buildclear.ceil_div(65, 32) == 3
    assert buildclear.packed_colour('rgba8_unorm', (17 / 255.0, 34 / 255.0, 51 / 255.0, 68 / 255.0)) == 0x44332211
    assert buildclear.packed_colour('bgra8_unorm', (17 / 255.0, 34 / 255.0, 51 / 255.0, 68 / 255.0)) == 0x44112233


@pytest.mark.parametrize('name,feature', [('r2_clrd_C_S', 'depth / stencil in a TA clear pass')])
def test_ta_clear_refusals_name_a_feature(name, feature):
    import os
    d = scenedesc.load(os.path.join(SB.SCENES, name + '.json'))
    with pytest.raises(B.NotSupported) as e:
        B.build(d, store())
    assert feature in e.value.features


def test_ta_clear_rules_in_the_table():
    for k in ('ta_clear_stream', 'ta_clear_d0', 'ta_clear_pass', 'ta_clear_formats', 'subrange_target'):
        assert k in rules.RULES and rules.RULES[k][0] in ('P', 'H') and rules.RULES[k][2]


def test_clear_words_per_format():
    c = (17 / 255.0, 34 / 255.0, 51 / 255.0, 68 / 255.0)
    w = buildclear.clear_words
    assert w('r8_unorm', c)[0] == 0x11111111 and w('rg8_unorm', c)[0] == 0x22112211
    assert w('r16_float', c)[0] == 0x2c442c44 and w('rg16_float', c)[0] == 0x30442c44 and w('rgba16_float', c)[:2] == [0x30442c44, 0x34443266]
    assert w('rgb10a2_unorm', c)[0] == 0x4cd22044 and w('rgba8_unorm_srgb', c)[0] == 0x447c6649
    assert w('rgba32_float', c) == [0x3d888889, 0x3e088889, 0x3e4ccccd, 0x3e888889]


def test_rt_layout_matches_captured_allocations():
    import formats
    assert formats.rt_layout('r8_unorm', 64, 64)[:2] == (0x1000, 0x80) and formats.is_subrange('r8_unorm', 64, 64)
    assert formats.rt_layout('rgba8_unorm', 31, 31)[:2] == (0x1000, 0x80) and formats.is_subrange('rgba8_unorm', 31, 31)
    assert formats.rt_layout('rgba32_float', 64, 64)[:2] == (0x10000, 0x100) and not formats.is_subrange('rgba8_unorm', 64, 64)
    assert formats.rt_layout('rgba16_float', 1920, 1080)[:2] == (0xff0000, 0x20000)


DRAW_FORMATS = ['r_fmt_r8', 'r_fmt_rg8', 'r_fmt_r16f', 'r_fmt_r32f', 'r_fmt_rg16f', 'r_fmt_rgb10a2', 'r_fmt_rgba16f', 'r_fmt_rgba16u', 'r_fmt_rgba32f', 'r_fmt_srgb8', 'r_bl_f16', 'r3_fmt_r16unorm',
                'r3_fmt_rg11b10f', 'r3_fmt_rg16unorm', 'r3_fmt_rgba16unorm', 'r3_fmt_rgba8snorm']


@needs_data
@pytest.mark.parametrize('name', DRAW_FORMATS)
def test_draw_with_other_colour_format_is_generated(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6])
    assert r['n'] == 0


@needs_data
@pytest.mark.parametrize('name', ['r3_fmt_r32uint', 'r3_fmt_rgba8uint', 'r3_fmt_rgba32sint'])
def test_integer_formats_were_refused_in_m3b_and_are_generated_in_m3c(name):
    """M3b refused them with 'integer colour format (end-of-tile descriptor block at D1+0x8c0)'; M3c derives the second descriptor set (rule integer_tail): GENERATED with zero overrides"""
    r = ev(name)
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], r['groups'], r['features'])


@needs_data
def test_an_integer_format_without_a_row_is_still_refused_by_name():
    import os
    d = scenedesc.to_dict(scenedesc.load(os.path.join(SB.SCENES, 'r3_fmt_r32uint.json')))
    d['targets']['color'][0]['format'] = 'rg8_uint'
    d['targets']['color'][0]['texture']['format'] = 'rg8_uint'
    for p in d['pipelines']:
        for c_ in p['color_attachments']:
            c_['format'] = 'rg8_uint'
    try:
        dd = scenedesc.from_dict(d)
    except Exception:
        pytest.skip('rg8_uint is not a description format')
    with pytest.raises(B.NotSupported):
        B.build(dd, store())


def test_attach_tail_follows_the_format():
    import formats
    t = {n: rules.attach_tail(n)[0][1] for n in formats.TILE_FORMAT_WORD}
    assert t['rgba8_unorm'][13] == 0x03 and t['rgba8_unorm'][15] == 0x10 and t['rgb10a2_unorm'][13] == 0x13 and t['r32_float'][13] == 0x11 and t['rg8_unorm'][15] == 0x08
    assert rules.attach_tail('rgba32_float')[1][1][4:6] == bytes([1, 1]) and rules.attach_tail('rgba8_unorm')[1][1][4:6] == bytes([0x81, 0x00])
    assert rules.attach_clear('r32_uint', (0.1, 0.2, 0.3, 0.4)) == [0.0] * 4


@needs_data
@pytest.mark.parametrize('name', ['r3_baseinst', 'r3_vattr16', 'r3_fbc_off'])
def test_cheap_draw_families_are_generated(name):
    """base instance (D0 +0x8c), a second vertex buffer (D0 +0xa8), an uncompressed target (no tag plane, compression words off)"""
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6])
    assert r['n'] == 0


def _edit(d, edit):
    edit(d)
    return d


def test_lossy_variants_and_a_nil_slot_zero_stay_refused():
    """M3d built the one lossy scene (64x64 rgba8) and the nil slot 1 of r3_vbuf_multi (tests/test_build_m3d.py); another lossy format and a nil slot 0 are still refused"""
    import os

    def lossy_r16(d):
        d['targets']['color'][0]['format'] = 'rgba16_float'
        d['targets']['color'][0]['texture']['format'] = 'rgba16_float'

    def nil_slot0(d):
        for dr in d['draws']:
            for b in dr['bindings']:
                if b['slot'] == 0:
                    b['resource'] = None
                    b['unknown'] = True
    for name, edit, feat in (('r3_fbc_lossy', lossy_r16, 'uncompressed / lossy colour target'), ('r3_vbuf_multi', nil_slot0, 'nil / unknown buffer binding')):
        d = scenedesc.from_dict(_edit(scenedesc.to_dict(scenedesc.load(os.path.join(SB.SCENES, name + '.json'))), edit))
        with pytest.raises(B.NotSupported) as e:
            B.build(d, store())
        assert feat in e.value.features, (name, e.value.features)

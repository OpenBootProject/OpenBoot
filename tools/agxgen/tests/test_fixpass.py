# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests of the corrections of the m1 fix pass (review findings, static analysis..Q9): each asserts the CORRECTED meaning."""
import os
import struct

import pytest

import capture
import decode as DEC
import desc
import packrt
import ppp
import scenecache
import unknowns
import userblock
from corpus import needs_data, scene3
from passes import all_passes
from gen import agx3_pack as P, agx3_user_pack as U, agx3_desc_pack as D


@needs_data
def test_ipf_words_are_addresses_of_the_arrays():
    """Q3 / hardware fact: word 2 / word 4 of the per-draw record are one address field each: (D10 role + offset) / (D4 role + offset), 0 = none"""
    n = 0
    for name, s, r, p in all_passes():
        u = p.submit.user
        for b in p.stream.pairs():
            rec = b.record
            if type(rec).__name__ != 'PppIpf':
                continue
            for valid, x, base in ((rec.depth_bias_valid, rec.depth_bias_entry, u.depth_bias_array_va), (rec.scissor_valid, rec.scissor_entry, u.scissor_array_va)):
                if valid:
                    assert isinstance(x, packrt.Sym) and x.role == base.role and x.offset >= base.offset, (name, x, base)
                    n += 1
                else:
                    assert x == 1 << 40, (name, x)             # raw 0: none, never symbolised
    assert n > 200


@needs_data
def test_ipf_selection_drives_the_array_entries():
    s = scene3('r2_t_scissor')
    p = DEC.decode_pass(s)
    assert [o.offset for o in p.objects if o.kind == 'ScissorEntry'] == [0, 0x10]
    p2 = DEC.decode_pass(scene3('r2_t0'))
    assert [o.offset for o in p2.objects if o.kind == 'DepthBiasEntry'] == [0]      # selected by depth_bias_valid, not by a bit of the array address


@needs_data
def test_pass_state_records_and_their_order():
    """Q2 / Q6 (hardware fact): PppPassInit is a constant block, the two full-state records follow it in this order in every pass"""
    c = P.PppPassInit()
    assert struct.unpack('<6I', c.pack()) == (1, 0x7aa, 0xe2e00000, 0xf0c00000, 0x23020, 0x1ffff)
    assert P.PppFullState().header == 'Second' and struct.unpack_from('<I', P.PppFullState(header='First').pack())[0] == 0x13d03762
    assert ppp.PASS_STATE_RECORD_ORDER == (0x00000001, 0x13d03762, 0x13d03760)
    for name, s, r, p in all_passes():
        first = []
        for b in p.stream.pairs():
            rec = b.record
            hv = {'PppPassInit': 1, 'PppFullState': P.ENUMS['FullStateToken'].get(rec.header, rec.header) if type(rec).__name__ == 'PppFullState' else 0}[type(rec).__name__] if type(rec).__name__ in ('PppPassInit', 'PppFullState') else None
            if hv is not None and hv not in first:
                first.append(hv)
        assert tuple(first) == ppp.PASS_STATE_RECORD_ORDER, name
        assert all(rec.__class__ is not P.PppPassInit or rec == P.PppPassInit() for rec in [b.record for b in p.stream.pairs()]), name


def test_viewport_header_follows_the_count():
    assert ppp.viewport_header(1) == 0x3000 and ppp.viewport_header(2) == 0x7000
    with pytest.raises(ppp.PppError):
        ppp.viewport_header(3)
    assert P.PppViewport().header == 'OneViewport' and P.PppViewportArray2().header == 'TwoViewports'
    assert struct.unpack_from('<I', P.PppViewportArray2().pack())[0] == 0x7000


@needs_data
def test_fragment_record_cf_bindings():
    """Q4 / hardware fact: bit 8 of word 1 = has_cf_bindings = (cf_binding_count > 0); word 2 is an address into the USC heap, 0 = none"""
    n = 0
    for name, s, r, p in all_passes():
        for b in p.stream.pairs():
            rec = b.record
            if isinstance(rec, P.PppFs):
                assert rec.has_cf_bindings == (rec.cf_binding_count > 0), name
                if rec.has_cf_bindings:
                    assert isinstance(rec.cf_bindings, packrt.Sym) and rec.cf_bindings.role.startswith('X10000000000'), (name, rec.cf_bindings)
                else:
                    assert rec.cf_bindings == 1 << 40
                n += 1
    assert n > 200


@needs_data
def test_varying_counts_record():
    """Q6 / hardware fact: smooth 7:0, flat 15:8, noperspective 23:16"""
    def vc(name):
        p = DEC.decode_pass(scene3(name))
        return [b.record for b in p.stream.pairs() if isinstance(b.record, P.PppVaryingCounts)][0]
    v = vc('r2_f_interp_flat')
    assert (v.smooth, v.flat, v.noperspective) == (0, 4, 0)
    v = vc('r2_f_interp_noperspective')
    assert (v.smooth, v.flat, v.noperspective) == (0, 0, 4)
    v = vc('r2_geo8_1k')
    assert (v.smooth, v.flat, v.noperspective) == (0x20, 0, 0)
    assert P.PppVaryingCounts.fields()[1]['name'] == 'smooth'


@needs_data
def test_trailer_entries_size_and_share():
    """finding 1: size in 128-byte units, share in percent (the shares of a pass add up to about 100)"""
    for name, s, r, p in all_passes():
        e = p.submit.entries
        tot = sum(x.share_pct for x in e)
        assert 95 <= tot <= 105, (name, [x.share_pct for x in e])
        assert all(x.unk_flag_24 for x in e) and all(x.unk_a8 == 0 and x.unk_a25 == 0 for x in e), name
    for name, size in (('r2_clrfmt_r8', 32), ('r2_clrfmt_rgba32f', 512), ('r2_clrsz_1x1', 1), ('r2_clrsz_1920x1080', 65280), ('r3_d32_only', 128)):
        pp = DEC.decode_pass(scene3(name))
        assert pp.submit.entries[0].size_128b == size, name
        assert pp.submit.entries[0].share_pct == 0x64


@needs_data
def test_colour_mask_word():
    """finding 2: bits 16:4 follow RT0's mask (0x1fff when any channel is written), they are not per-RT masks"""
    for name, s, r, p in all_passes():
        for b in p.stream.pairs():
            if isinstance(b.record, P.PppFr2):
                cm = b.record.colour_mask
                assert cm.rt0_written_ext == (0x1fff if cm.rt0_mask else 0), name


@needs_data
def test_visibility_buffer_does_not_take_a_render_target_role():
    """finding 24: the trailer of r3_occl_* lists the visibility buffer first; it is VIS0 and the render targets keep RT0.."""
    s = scene3('r3_occl_bool')
    assert 'VIS0' in s._byrole and s.records[0].rts[0][0] == struct.unpack_from('<Q', s.records[0].user, 0x6c0)[0]
    p = DEC.decode_pass(scene3('r3_occl_bool'))
    d0 = [o for o in p.objects if o.kind == 'D0DrawVis'][0].value
    assert d0.visibility_buffer_va.role == 'VIS0' and d0.vertex_buffer_va.role == 'VIS0'
    assert [e.va.role for e in p.submit.entries if hasattr(e.va, 'role')].count('RT0') == 1


@needs_data
def test_one_symbolisation_policy():
    s = scene3('r2_t0')
    assert s.symbolize(0) is None and s.symbolize(0x1c0) is not None and s.symbolize(0x1c0)[1] == 0x1c0
    assert userblock.symbolizer(s)(0x1c0) is not None and userblock.symbolizer(s)(0) is None
    assert desc._sym(s, 0x1c0) == s.symbolize(0x1c0)
    import stream
    assert stream.make_symbolizer(s)(0x1c0) == P.Sym(*s.symbolize(0x1c0))


@needs_data
def test_samplers_of_the_attachment_sets_are_decoded_once():
    p = DEC.decode_pass(scene3('r2_t0'))
    assert not [o for o in p.objects if o.kind == 'Sampler' and 'D1' in o.how]
    d1 = [o for o in p.objects if o.kind.startswith('AttachSet')][0].value
    assert isinstance(d1.sampler_0, P.Sampler) and isinstance(d1.sampler_1, P.Sampler)


@needs_data
def test_multisample_texture_type_and_sample_code():
    for name, code in (('r_ms2', 0), ('r_ms4', 1), ('r_ms8', 2)):
        p = DEC.decode_pass(scene3(name))
        sets = [o.value for o in p.objects if o.kind.startswith('AttachSet') and o.kind != 'AttachSet0']
        assert sets and all(t.type == 'Tex2DMS' and t.sample_code == code for v in sets for t in v.tex), name
        w = [o.value for o in p.objects if o.kind.startswith('StoreSet')]
        assert w and all(t.type == 'Tex2DMS' for v in w for t in v.write_state)


@needs_data
def test_layer_count_is_user_word_0x898():
    f = {x['name']: x for x in U.UserBlock.fields()}['layer_count']
    assert f['start'] // 8 == 0x898 and f['status'] == 'P' and 'hardware fact' in f['evidence']
    assert DEC.decode_pass(scene3('r2_f_layered')).submit.user.layer_count == 4


def test_width_is_one_field():
    f = {x['name']: x for x in D.TexStateRead.fields()}
    assert f['width_m1']['size'] == 15 and 'width_m1_lo' not in f
    assert {x['name']: x for x in D.TexStateWrite.fields()}['width_m1']['size'] == 15
    t = D.TexStateRead(type='Tex2D', width_m1=0x1abc, format_lo=0x0a)
    assert D.TexStateRead.unpack(t.pack()).width_m1 == 0x1abc
    assert D.ENUMS['TexType']['Tex2DMS'] == 36


def test_pass_id_is_u_and_ignored_by_default():
    f = {x['name']: x for x in U.UserBlock.fields()}['pass_id']
    assert f['status'] == 'U' and 'pass_id' in DEC.DEFAULT_IGNORE


def test_unknowns_report_the_scenes_it_cannot_use(tmp_path, monkeypatch):
    bad = tmp_path / 'r_bad'
    bad.mkdir()
    good = scenecache.ROOTS['3'] + '/r2_t0'
    monkeypatch.setattr(scenecache, 'scene_dirs', lambda ids=None: [('3', str(bad)), ('3', good)] if os.path.isdir(good) else [('3', str(bad))])
    vals, scenes = unknowns.collect(['3'])
    assert [x[1] for x in unknowns.skipped] == ['r_bad'] and 'no render record' in unknowns.skipped[0][2]
    assert scenes <= {'r2_t0'}


def test_desc_has_no_missing_codec_fallback():
    assert desc.D is not None and desc.D.__name__.endswith('agx3_desc_pack')
    assert not any(l.strip() == 'D = None' for l in open(desc.__file__))


def test_status_changes_of_the_review():
    """findings 5, 6, 7, 8, 9, 12, 13, 18, 20: the statuses and names the review proposed"""
    ub = {x['name']: x for x in U.UserBlock.fields()}
    for n in ('zls_pass_654', 'pass_flag_7dc', 'zls_no_colour_with_depth', 'z_tag_plane', 's_tag_plane', 'd5_fragment_data_va', 'render_width', 'render_height',
              'depth_load_va', 'depth_store_va', 'stencil_load_va', 'stencil_load_tag_va', 'stencil_store_va', 'pass_flag_7d8_b3'):
        assert ub[n]['status'] == 'H', n
    assert ub['stencil_store_tag_va']['status'] == 'P' and 'hardware fact' in ub['stencil_store_tag_va']['evidence'] and ub['stencil_store_tag_va']['start'] // 8 == 0x478
    for n in ('eot_a_word1', 'eot_b_word1', 'partial_eot_a_word1', 'partial_eot_b_word1', 'user4b_a738_flag', 'pass_id'):
        assert ub[n]['status'] == 'U', n
    for n in ('no_colour_attachment', 'zls_attachment_count', 'stencil_plane_present', 'stencil_b_tag_va', 'context_switch_data_va'):
        assert n not in ub, n
    sf = {x['name']: x for x in P.StencilFace.fields()}
    assert sf['depth_fail_op']['status'] == 'H' and sf['stencil_fail_op']['status'] == 'H'
    tess = {x['name']: x for x in P.VdmTessellation.fields()}
    assert all(tess[n]['status'] == 'H' for n in ('step_mode', 'fp32_factors', 'ccw'))
    assert P.ENUM_STATUS['StencilOp'] == {'Zero': 'H', 'DecrClamp': 'H'} and P.ENUMS['MipFilter']['Nearest'] == 1 and P.ENUMS['TessPartition']['Integer'] == 1

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3e: passes that follow an earlier render pass (prefill.py).  The scene description names the earlier pass (setup step, transcribed from the Metal source); the stale bytes of the earlier pass come out of
building it, never from the capture.  Every scene listed in GENERATED_AFTER_EARLIER is built == captured under the strict checks of the scoreboard (leaf diff, blobs, byte level with reachability,
dangling pointers, shifted round trip) with zero overrides."""
import copy
import os

import pytest

import blobstore
import buildclear
import build as B
import bytecov
import decode as DEC
import fbc
import prefill
import rules
import scenecache
import scenedesc
import scoreboard as SB
from corpus import needs_data

_S = {}

GENERATED_AFTER_EARLIER = ['r2_clr_C_S', 'r2_clr_C_D', 'r2_clr_D_S', 'r2_clr_D_D', 'r2_clr_L_S', 'r2_clr_L_D', 'r2_clrdraw_D_S', 'r2_clrdraw_L_S', 'r2_f_fbfetch']          # the colour passes after a prefill pass: the TA-clear class, the background-path class, the draw class
NO_DRAW_BACKGROUND_PATH = ['r2_clrsz_1x1'] + GENERATED_AFTER_EARLIER[1:6]


def store():
    if 'st' not in _S:
        _S['st'] = blobstore.Store().load()
    return _S['st']


def desc_of(name):
    return scenedesc.load(os.path.join(SB.SCENES, name + '.json'))


@needs_data
@pytest.mark.parametrize('name', GENERATED_AFTER_EARLIER)
def test_scene_after_an_earlier_pass_is_generated_with_zero_overrides(name):
    r = SB.evaluate(name, store(), indep=False)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:8], r['features'])
    assert r['n'] == 0


def test_earlier_pass_description_comes_from_the_setup_step_alone():
    d = desc_of('r2_clr_C_S')
    d1 = prefill.earlier_pass_description(d)
    c, c0 = d1.targets.color[0], d.targets.color[0]
    assert d1.setup == [] and d.setup                          # the earlier pass has no earlier pass of its own, the input is not modified
    assert (c.load, c.store) == ('clear', 'store')
    assert c.clear == [0.9, 0.1, 0.3, 0.7] != c0.clear      # the step's value, not the captured pass's own
    assert (c0.load, c0.store) == ('clear', 'store') and c0.clear[0] == pytest.approx(17 / 255)
    assert (c.width, c.height, c.format) == (c0.width, c0.height, c0.format)


@needs_data
def test_stale_bytes_are_the_earlier_pass_built_not_the_capture():
    """the stale regions of the built image equal the bytes of the earlier pass's own image where the later pass wrote nothing; with another prefill colour in the description they follow it"""
    d = desc_of('r2_clr_C_S')
    st = store()
    b = prefill.build(d, st)
    am = b.layout.addr_map()
    import pack
    img = pack.pool_image(b, am)
    e = pack.pool_image(b.earlier, am)
    stale = [r for r in b.regions if r.how == 'stale bytes of the earlier pass']
    assert stale and any(any(r.data) for r in stale) and all(r.role not in prefill.DEVICE_ROLES for r in stale)
    for r in stale:
        assert bytes(img.pools[r.role][r.offset:r.offset + len(r.data)]) == bytes(e.pools[r.role][r.offset:r.offset + len(r.data)])
    d2 = copy.deepcopy(d)
    d2.setup[0].detail['attachments'][0]['clear'] = [0.2, 0.4, 0.6, 0.8]
    b2 = prefill.build(d2, st)
    i2 = pack.pool_image(b2, am)
    assert bytes(i2.pools['ATTACH'][0x160:0x200]) != bytes(img.pools['ATTACH'][0x160:0x200])          # the earlier colour sits in the stale +0x170 words


@needs_data
def test_target_after_the_earlier_pass_is_the_codec_image_of_the_clear_colour():
    s = scenecache.load(os.path.join(scenecache.ROOTS['3'], 'r2_clr_C_S'))
    d = desc_of('r2_clr_C_S')
    b = prefill.build(d, store())
    rt = s.read(0x10000080000, 0x8000)                        # the capture's target before the pass (the earlier pass's result)
    pre = b.pre_images['RT_COLOR0']
    assert bytes(pre) == rt[:len(pre)] and not any(rt[len(pre):])
    img = bytes.fromhex('e51a4db2') * 64 * 64
    assert pre == fbc.encode(img, 64, 64, 70)


def test_clear_colour_conversion_uses_the_single_precision_value():
    f = buildclear._u8
    assert [f(x) for x in (0.9, 0.1, 0.3, 0.7)] == [0xe5, 0x1a, 0x4d, 0xb2]
    assert [f(k / 255.0) for k in range(256)] == list(range(256))            # every k / 255 maps back to k
    assert f(0.0) == 0 and f(1.0) == 255 and f(2.0) == 255 and f(-1.0) == 0


def test_rules_of_the_earlier_pass_have_status_and_evidence():
    for k in ('earlier_pass_overlay', 'prefill_compact_sets', 'ta_clear_float32', 'prefill_eot_args', 'bg_words', 'nodraw_pass', 'va0_slots'):
        status, text, evidence = rules.RULES[k]
        assert status == ('P' if k == 'ta_clear_float32' else 'H') and text and evidence          # ta_clear_float32: P since answer Q18 E (hardware fact)


@needs_data
def test_a_description_without_a_prefill_step_never_takes_this_path():
    d = desc_of('r2_clrsz_64x64')
    assert not prefill.is_after_render_pass(d)
    b = B.build(d, store())
    assert not hasattr(b, 'earlier')


@needs_data
def test_1x1_clear_is_generated_with_zero_overrides():
    r = SB.evaluate('r2_clrsz_1x1', store(), indep=False)
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], r['reasons'], list(r['groups'].items())[:6])


@needs_data
def test_background_path_census_of_the_user_words_that_follow_the_load_action():
    """rules.load_flags and rules.background_words against every no-draw background-path scene of corpus 3 (decode of the captures, not the builder)"""
    import passes
    seen = set()
    for name, scene, rec, p in passes.all_passes():
        if name not in NO_DRAW_BACKGROUND_PATH:
            continue
        d = desc_of(name)
        c = d.targets.color[0]
        u = p.submit.user
        fl = rules.load_flags(c.load)
        assert (u.pass_flag_7d8_b0, u.flag_63c_b9) == (fl['pass_flag_7d8_b0'], fl['flag_63c_b9']), name
        assert (u.background_program_word, u.partial_background_word) == rules.background_words(c.load, bool(d.setup)), name
        seen.add(name)
    assert seen == set(NO_DRAW_BACKGROUND_PATH)


def test_carried_user_words_of_the_class_are_listed():
    """the program properties of a background-path build are the carried words (Built.carried); the background words come from a rule, not from the props table (their key conflicts over the corpus)"""
    d = desc_of('r2_clr_C_D')
    b = prefill.build(d, store())
    groups = {g for g, _, _, _ in b.carried}
    assert groups and 'bgword' not in groups and 'pbgword' not in groups
    assert b.prov.get(b.pass_.submit.user, 'background_program_word') == 'rule:bg_words'


@needs_data
def test_clrdraw_C_S_is_generated_the_d0_copy_follows_the_b_program_variant():
    """M3f (Q18 A2): the D0-header copy lies at +0x50 of the B program's argument block for the 0xc0-byte B program (one argument pointer: r2_clrdraw_D_S / L_S, r2_f_fbfetch, r3_rt_3d2) and at +0xd8
    for the 0x140-byte B program that has a constants-record pointer at ESL +0x10 (a site into ETAB) (r2_clrdraw_C_S, r3_rt_mip1 / cube3 / slice1): 8 of 8 scenes of the corpus"""
    r = SB.evaluate('r2_clrdraw_C_S', store(), indep=False)
    assert r['status'] == 'GENERATED' and r['n'] == 0, (r['status'], dict(r['groups']))


def test_the_d0_copy_offset_rule_has_census_support_in_the_captures():
    """census over the captures (decode, not the builder): the copy sits at block + 0x50 or + 0xd8 by whether the B program's ESL block has a pointer into the constants records (ETAB) at +0x10 (the 0x140-byte variant)"""
    import struct
    import os
    import decode as DEC
    import layout as L
    import scenecache
    seen = collections_counter()
    for name in ('r2_clrdraw_C_S', 'r2_clrdraw_D_S', 'r2_clrdraw_L_S', 'r2_f_fbfetch', 'r3_rt_3d2', 'r3_rt_cube3', 'r3_rt_mip1', 'r3_rt_slice1'):
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
        cap = DEC.decode_pass(s)
        x = cap.submit.user.ctxsw_base_va
        ds = (x if isinstance(x, int) else s._byrole[x.role].gpu + x.offset) & 0xffffffff
        pat = struct.pack('<5I', ds, ds, 0x60000000, 0, ds)
        rm = L.canon_roles(s, cap)
        al = [a for a in s.allocs if a.role == [k for k, v in rm.items() if v == 'ATTACH'][0]][0]
        data = s.read(al.gpu, al.size)
        pos = [i for i in range(0, len(data) - 0x14, 4) if data[i:i + 0x14] == pat]
        m = store().scenes[name]
        loc = [l for l in m['items'] if l.endswith('partial_eot_b')][0]
        tg = {int(o): t for o, t in m['site_targets'][loc].items()}
        two = tg.get(0x10) is not None and m['items'][loc]['length'] == 0x140
        assert len(pos) == 1, name
        seen[(two, pos[0] - tg[0])] += 1
    assert dict(seen) == {(False, 0x50): 4, (True, 0xd8): 4}, dict(seen)


def collections_counter():
    import collections
    return collections.Counter()


@needs_data
@pytest.mark.parametrize('name,feature', [('r2_clrd_C_S', 'depth / stencil in a TA clear pass'), ('r2_clrcds', 'setup steps (a pass with an earlier pass)'), ('r3_rt_mip1', 'several earlier render passes')])
def test_scenes_after_an_earlier_pass_that_are_not_built_name_their_feature(name, feature):
    r = SB.evaluate(name, store(), indep=False)
    assert r['status'] == 'UNSUPPORTED' and feature in r['features'], (r['status'], r['features'])


def test_framebuffer_fetch_is_an_input_not_an_output_colour():
    """a [[color(n)]] in an output struct (r2_f_smask, r_mrt4, r_depth_out) is no framebuffer fetch; only a fragment parameter is (r2_f_fbfetch)"""
    import types
    def pl_of(src):
        sh = types.SimpleNamespace(source=src, entry='f')
        return types.SimpleNamespace(pipeline=types.SimpleNamespace(fs='f'), desc=types.SimpleNamespace(shaders={'f': sh}))
    assert rules.reads_framebuffer(pl_of('fragment float4 f(VOut in [[stage_in]], float4 prev [[color(0)]]) { return prev; }'))
    assert not rules.reads_framebuffer(pl_of('struct FOut { float4 c [[color(0)]]; }; fragment FOut f(VOut in [[stage_in]]) { FOut o; return o; }'))
    assert not rules.reads_framebuffer(types.SimpleNamespace(pipeline=types.SimpleNamespace(fs=None), desc=None))


@needs_data
def test_pool_holding_a_live_and_a_stale_blob_is_named_esl_vf_like_the_decoders_vocabulary():
    d = desc_of('r2_clrdraw_L_S')
    b = prefill.build(d, store())
    assert 'ESL_VF' in b.layout.roles() and 'ESL_V' not in b.layout.roles()
    assert {x.role for x in b.pass_.blobs} >= {'ESL_VF', 'ESL_F'}
    assert b.earlier.donor and b.earlier.plan.desc.draws == [] and b.earlier.plan.desc.setup == []          # the earlier pass is an empty render encoder built from the setup step
    assert all(isinstance(f, tuple) and len(f) == 3 for f in b.stale_unrelocated)

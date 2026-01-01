# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Batch sz (target-size ladder): the rules that derive every size-dependent value are tested against captures of several sizes BEFORE the ladder sets are built from them;
the sets themselves: control == gen_t0, every difference to gen_t0 is classified, no dangling pointer, expectations add up, the diff table is machine-generated.
Written first (the module tools/agxgen/sz.py did not exist when these tests were written)."""
import collections
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import blobstore, build as B, decode as DEC, fbc, formats, layout as L, pack, scenecache, scenedesc, sz   # noqa: E402
from tools.agxgen.m4 import checks                                                                                        # noqa: E402

from corpus import needs_data                                                                                              # noqa: E402

M2 = './scratch/agxgen/m2'


@pytest.fixture(scope='module')
def store():
    return blobstore.Store().load()


@pytest.fixture(scope='module')
def sets(store):
    """name -> Result of sz.make (nothing written)"""
    return {n: sz.make(sp, store) for n, sp in sz.SPECS.items() if sp.skip is None}


# ---------------------------------------------------------------- the set list
def test_the_ladder_is_the_requested_one():
    names = set(sz.SPECS)
    for s in (64, 96, 128, 160, 192, 224, 256):
        assert 'gen_sz_%dx%d' % (s, s) in names
    for w, h in ((256, 64), (64, 256), (128, 64), (64, 128), (512, 64), (248, 248), (255, 255), (257, 257)):
        assert 'gen_sz_%dx%d' % (w, h) in names
    for v in ('tl64', 'draw0', 'scis48'):
        assert 'gen_sz_256x256_' + v in names
    assert 'gen_sz_128x128_scis48' in names and 'gen_sz_256x256_tl64scis' in names


def test_run_order_starts_64_128_256_and_ids_start_at_146():
    ro = sz.run_order()
    assert ro[:3] == ['gen_sz_64x64', 'gen_sz_128x128', 'gen_sz_256x256']
    assert sorted(ro) == sorted(n for n, sp in sz.SPECS.items() if sp.skip is None)
    assert sz.FIRST_ID == 146 and sz.expected_id('gen_sz_64x64') == 146


def test_a_set_whose_expectation_exceeds_the_monitor_limit_is_skipped_with_the_reason():
    sp = sz.SPECS['gen_sz_257x257']
    d, t, a = formats.rt_layout('rgba8_unorm', 257, 257)
    assert d + t > 0x50000                                      # the .exp holds data + tag plane; the monitor loads at most 0x50000 bytes
    assert sp.skip and '0x50000' in sp.skip
    for n in ('gen_sz_512x64', 'gen_sz_255x255', 'gen_sz_256x256', 'gen_sz_248x248'):
        assert sz.SPECS[n].skip is None
        d, t, a = formats.rt_layout('rgba8_unorm', sz.SPECS[n].w, sz.SPECS[n].h)
        assert d + t <= 0x50000


# ---------------------------------------------------------------- the control
@needs_data
def test_control_is_byte_identical_to_gen_t0(sets):
    r = sets['gen_sz_64x64']
    pk = pack.make_container(r.built, 'gen_t0')
    assert pk.container.to_bytes() == open(os.path.join(M2, 'gen_t0.rpl'), 'rb').read()
    from tools.agxgen import container as C
    assert C.crc_text(pk.container.to_bytes()) == open(os.path.join(M2, 'gen_t0.crc')).read()
    assert r.exp_bytes == open(os.path.join(M2, 'gen_t0.exp'), 'rb').read()
    assert r.rows == []                                          # no difference to itself


# ---------------------------------------------------------------- the rules against captures of several sizes
EVIDENCE = ['r2_t0', 'r_tri50', 'r2_t_scis256', 'r2_geo_1k', 'r2_geo_partial']       # draw passes: 64x64, 50x37, 256x256, 2048x2048, 4096x4096
CLEAR_EVIDENCE = ['r2_clrsz_65x65', 'r2_clrsz_100x100', 'r2_clrsz_255x255', 'r2_clrsz_256x256', 'r2_clrsz_257x257', 'r2_clrsz_1000x600', 'r2_clrsz_1920x1080', 'r2_clrsz_3840x2160']


def test_evidence_scenes_have_the_sizes_the_report_claims():
    sizes = {n: (sz.scene_size(n)) for n in EVIDENCE + CLEAR_EVIDENCE}
    assert sizes['r2_t0'] == (64, 64) and sizes['r_tri50'] == (50, 37) and sizes['r2_t_scis256'] == (256, 256)
    assert sizes['r2_geo_1k'] == (2048, 2048) and sizes['r2_geo_partial'] == (4096, 4096)
    assert len(set(sizes.values())) == 12                          # 256x256 is both a draw (r2_t_scis256) and a clear (r2_clrsz_256x256) scene


@needs_data
@pytest.mark.parametrize('scene', EVIDENCE)
def test_size_derived_leaves_equal_the_capture_in_draw_passes(store, scene):
    """every leaf the rule table calls size-derived is equal in the built pass and in the capture (the builder reproduces the scene at its own size)"""
    d = scenedesc.load(os.path.join(sz.SCENES, scene + '.json'))
    built = B.build(d, store)
    cap = DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], scene)), canonical=True)
    left = [(p, f) for p, f, a, b in B.leaf_diff(built.pass_, cap) if sz.classify_size_leaf(p, f) is not None]
    assert left == []
    assert sz.size_leaves(cap)                                    # and the table does match leaves of this capture (it is not vacuous)


@needs_data
@pytest.mark.parametrize('scene', CLEAR_EVIDENCE)
def test_size_derived_leaves_equal_the_capture_in_clear_passes(store, scene):
    d = scenedesc.load(os.path.join(sz.SCENES, scene + '.json'))
    built = B.build(d, store)
    cap = DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], scene)), canonical=True)
    left = [(p, f) for p, f, a, b in B.leaf_diff(built.pass_, cap) if sz.classify_size_leaf(p, f) is not None]
    assert left == []
    assert sz.size_leaves(cap)


def test_rules_have_evidence_scenes_at_several_sizes():
    for r in sz.RULES.values():
        if r.status == 'derived':
            assert len(set(sz.scene_size(n) for n in r.evidence)) >= 3, r.id


@needs_data
def test_render_target_layout_equals_every_captured_allocation(store):
    """data plane / tag plane / allocation of rt_layout against the capture's trailer size word and render-target allocation, for every captured colour target of a 4-byte format and all sizes"""
    n = 0
    for scene in EVIDENCE + CLEAR_EVIDENCE + ['r2_clrsz_33x33', 'r2_clrsz_31x31', 'r2_clrsz_64x64', 'r2_clrsz_1x1']:
        w, h = sz.scene_size(scene)
        d, t, a = formats.rt_layout('rgba8_unorm', w, h)
        cap = DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], scene)), canonical=True)
        e = cap.submit.entries[-1]
        assert e.size_128b == d // 128, scene
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], scene))
        rt = [x for x in s.allocs if x.role == 'RT0']
        if rt and w * h * 4 >= 0x4000 and d + t >= 0x4000:
            assert rt[0].size == a, scene
        n += 1
    assert n >= 12


def test_pool_va_rule_depends_only_on_the_size_residue():
    """next = align_up(end + 0x4000, 0x8000): the gap after the render target is 0x8000 for a size that is a multiple of 0x8000 and 0x4000 for one that is 0x4000 past it; both residues occur among the captured
    render-target allocations that are followed by the pipeline heap (0x8000 at 64x64, 0x44000 at 256x256, 0x1020000 at 2048x2048)"""
    caps = {}
    for scene, want in (('r2_t0', 0x8000), ('r2_t_scis256', 0x44000), ('r2_geo_1k', 0x1020000)):
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], scene))
        al = sorted(s.allocs, key=lambda a: a.gpu)
        i = [k for k, a in enumerate(al) if a.role == 'RT0'][0]
        caps[al[i].size % 0x8000] = (al[i + 1].gpu, al[i].gpu + al[i].size)
        assert al[i].size == want and al[i + 1].gpu == L.next_va(al[i].gpu, al[i].size)
    assert set(caps) == {0, 0x4000}
    for w, h in ((96, 96), (128, 128), (160, 160), (192, 192), (224, 224), (256, 256), (256, 64), (128, 64), (512, 64), (248, 248), (255, 255)):
        d, t, a = formats.rt_layout('rgba8_unorm', w, h)
        assert a % 0x8000 in (0, 0x4000)


@needs_data
def test_carried_program_words_are_size_independent_in_the_corpus(store):
    """the memory-request words carried with the programs (uma3d_* / ta_uma_* / pipeline_class_838) of the r2_t0 program class have the same value at every captured size (50x37, 64, 256, 2048, 4096)"""
    vals = {}
    for scene in EVIDENCE:
        cap = DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], scene)), canonical=True)
        u = cap.submit.user
        vals[scene] = tuple(getattr(u, f) for f in sz.CARRIED_WORDS)
    assert vals['r2_t0'][0] == 10616832 and vals['r2_t0'][4] == 8290304
    assert len({v for k, v in vals.items() if k != 'r2_geo_1k'}) == 1
    # r2_geo_1k is another program class (vertex loads): it differs in the uma3d words only, the ta words are equal
    assert vals['r2_geo_1k'][4:] == vals['r2_t0'][4:]


# ---------------------------------------------------------------- the sets
@needs_data
def test_every_difference_to_gen_t0_is_classified(sets):
    for n, r in sets.items():
        for row in r.rows:
            assert row['rule'] and row['rule'] != 'UNCLASSIFIED', (n, row)
            assert row['source'], (n, row)


@needs_data
def test_a_difference_without_a_rule_is_refused(store):
    with pytest.raises(sz.Unclassified):
        sz.classify_rows([dict(kind='typed', path='submit.user', field='f247_flag', a='1', b='0', obj='submit.user', where='', off='')], sz.SPECS['gen_sz_128x128'])


@needs_data
def test_square_sets_differ_only_in_size_words(sets):
    for s in (96, 128, 160, 192, 224, 256):
        r = sets['gen_sz_%dx%d' % (s, s)]
        rules = {row['rule'] for row in r.rows}
        assert rules <= {'target_size', 'trailer_size', 'region_clip', 'viewport', 'scissor_entry0', 'attach_size', 'attach_tag', 'rt_alloc', 'pool_va'}, rules
        fields = {(row['obj'], row['field']) for row in r.rows if row['kind'] == 'typed'}
        assert ('submit.user', 'render_width') in fields and ('submit.entry[0]', 'size_128b') in fields


@needs_data
def test_non_square_sets_change_only_their_own_axis(sets):
    w = {(row['obj'], row['field']) for row in sets['gen_sz_256x64'].rows if row['kind'] == 'typed'}
    h = {(row['obj'], row['field']) for row in sets['gen_sz_64x256'].rows if row['kind'] == 'typed'}
    assert ('submit.user', 'render_width') in w and ('submit.user', 'render_height') not in w
    assert ('submit.user', 'render_height') in h and ('submit.user', 'render_width') not in h


@needs_data
def test_values_of_the_ladder(sets):
    def val(set_, obj, field):
        return [row['b'] for row in sets[set_].rows if row['obj'] == obj and row['field'] == field][0]
    assert val('gen_sz_256x256', 'submit.user', 'render_width') == '0x100'
    assert val('gen_sz_256x256', 'submit.entry[0]', 'size_128b') == '0x800'          # 0x40000 / 128, as r2_t_scis256 (2048 in the field description)
    assert val('gen_sz_128x128', 'submit.entry[0]', 'size_128b') == '0x200'
    assert val('gen_sz_192x192', 'submit.entry[0]', 'size_128b') == '0x480'          # 3 x 3 tiles of 0x4000
    rc = [row for row in sets['gen_sz_256x256'].rows if row['field'] == 'region_clip.max_x'][0]
    assert rc['b'] == '7'
    assert [row['b'] for row in sets['gen_sz_512x64'].rows if row['field'] == 'region_clip.max_x'] == ['0xf']


@needs_data
def test_tl64_region_clip_follows_the_viewport_by_driver_code_and_the_scissor_variant_is_derived(sets):
    tl = sets['gen_sz_256x256_tl64']
    rc = [row for row in tl.rows if row['field'].startswith('region_clip')]
    # M5a (answer Q17 item 1, hardware fact): the viewport narrows the region clip; the handed-over file sz/gen_sz_256x256_tl64 (max 7) is superseded by m5a/gen_sz_256x256_tl64_r2 (max 1)
    # the new value (max 1) is gen_t0's own, so no row differs; the built record carries tiles 0..1
    assert not rc and not any('region_clip' in f for f in tl.not_derived)
    vp = [b.record for b in tl.built.pass_.stream.blocks if type(b.record).__name__ == 'PppViewport'][0]
    assert (vp.region_clip.min_x, vp.region_clip.max_x, vp.region_clip.min_y, vp.region_clip.max_y) == (0, 1, 0, 1)
    assert sz.RULES['region_clip_viewport'].status == 'code'
    assert not [row for row in tl.rows if row['field'].startswith('viewport.')]          # the viewport 64x64 at the origin is the same record as gen_t0's
    sc = sets['gen_sz_256x256_tl64scis']
    assert not any('region_clip' in f for f in sc.not_derived)
    # scissor 64x64 at the origin: tile-aligned, region clip tiles 0..1 = gen_t0's value, no scissor entry (r2_t_scis64: region clip 1, scissor_enable off)
    assert not [row for row in sc.rows if row['kind'] == 'typed' and (row['field'].startswith('region_clip') or 'scissor' in row['field'] or 'entry 1' in row['obj'])]
    assert sc.counts['triangle'] == tl.counts['triangle'] == sets['gen_sz_64x64'].counts['triangle']


@needs_data
def test_scis48_sets_have_a_scissor_entry_and_the_expected_picture_is_background(sets):
    for n in ('gen_sz_256x256_scis48', 'gen_sz_128x128_scis48'):
        r = sets[n]
        assert any(row['obj'].startswith('ScissorEntry array entry 1') for row in r.rows)
        assert r.counts['triangle'] == 0                         # the vs_min triangle does not reach the 48x48 corner: the pass structure is the test, not the picture
    assert sets['gen_sz_256x256_scis48'].counts['edge'] == 0


@needs_data
def test_draw0_changes_only_the_index_count(sets):
    base = {(r['obj'], r['field']) for r in sets['gen_sz_256x256'].rows}
    d0 = {(r['obj'], r['field']) for r in sets['gen_sz_256x256_draw0'].rows}
    assert len(d0 - base) == 1 and not (base - d0)
    assert [r for r in sets['gen_sz_256x256_draw0'].rows if r['field'] == 'count'][0]['rule'] == 'index_count'


@needs_data
def test_non_square_allocation_does_not_depend_on_the_unproven_tag_plane_layout():
    """the one thing taken from fbc.Layout without a captured equal: the tag plane of a grid whose two dimensions differ.  Whatever it is (one record per unit of the product, of the larger side squared, or
    the minimum of 128), the allocation (data + tag rounded up to 0x4000) is the same, so the pool layout and every VA stand"""
    for w, h in ((256, 64), (64, 256), (128, 64), (64, 128), (512, 64)):
        d, t, a = formats.rt_layout('rgba8_unorm', w, h)
        mw, mh = sz._grid(w), sz._grid(h)
        for alt in (mw * mh * 8, max(mw, mh) ** 2 * 8, 128):
            assert (d + alt + 0x3fff) // 0x4000 * 0x4000 == a, (w, h, alt)


@needs_data
def test_no_dangling_pointer_and_shifted_round_trip(sets):
    for n, r in sets.items():
        assert r.dangling == [], n
        assert r.shifted_ok, n
        assert r.blob_diffs == [], n                              # pass programs and ESL blocks are the donor's, byte for byte, at every size


@needs_data
def test_expected_pixel_counts_add_up(sets):
    for n, r in sets.items():
        sp = sz.SPECS[n]
        tot = sum(r.counts['classes'].values())
        assert tot == sp.w * sp.h, n
        assert r.counts['background'] + r.counts['triangle'] + r.counts['edge'] == sp.w * sp.h, n
    assert sets['gen_sz_256x256_draw0'].counts['triangle'] == 0 and sets['gen_sz_256x256_draw0'].counts['edge'] == 0
    assert sets['gen_sz_64x64'].counts['triangle'] > 1000


@needs_data
def test_files_written_for_a_set(sets, tmp_path):
    r = sets['gen_sz_128x64']
    files = sz.write_set(r, str(tmp_path))
    for ext in ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask'):
        assert os.path.getsize(os.path.join(str(tmp_path), 'gen_sz_128x64' + ext)) > 0
    import struct
    b = open(os.path.join(str(tmp_path), 'gen_sz_128x64.rgba'), 'rb').read()
    assert struct.unpack_from('<6I', b, 8)[1:3] == (128, 64)


@needs_data
def test_diff_table_is_machine_generated_and_reproducible(sets, tmp_path):
    txt = sz.diff_tsv(sets)
    lines = txt.rstrip('\n').split('\n')
    assert lines[0].split('\t')[:4] == ['set', 'kind', 'object', 'at']
    assert len(lines) > 100
    assert all(l.split('\t')[0] != 'gen_sz_64x64' for l in lines[1:])
    row = [l for l in lines if l.startswith('gen_sz_128x128\ttyped\tsubmit.user') and '\trender_width\t' in l][0].split('\t')
    assert row[-4:-3] == ['0x80'] or '0x80' in row
    assert sz.diff_tsv(sets) == txt


def test_patch_text_has_one_hunk_and_continues_after_145():
    names = ['gen_sz_64x64', 'gen_sz_128x128']
    p = sz.patch_text(names, open_source='<repo>/openboot/src/agx_rplfile.c')
    assert p.count('\n@@ ') == 1
    assert '-    S1("gen_t0_cc2");' in p and '+    S1("gen_t0_cc2")' in p
    assert '+    S1("gen_sz_128x128");' in p


@needs_data
@pytest.mark.parametrize('scene', ['r2_t_scis48', 'r2_t_scis16', 'r2_t_scis64', 'r2_t_scis256', 'r2_t_draw0', 'r_tri50'] + CLEAR_EVIDENCE + ['r2_clrsz_33x33', 'r2_clrsz_31x31'])
def test_the_captured_scenes_the_ladder_rests_on_are_generated_now(store, scene):
    """r2_t_scis48 is the scene of g12_scis48 (256x256, the captured failing set): the builder regenerates it, and every clear scene of the size series, with all checks (leaf diff, blobs, bytes, dangling, round trip)"""
    from tools.agxgen import scoreboard as SB
    ev = SB.evaluate(scene, store, indep=False)
    assert ev['status'] == 'GENERATED', (scene, ev['status'], ev['reasons'], dict(ev['groups']))


@needs_data
def test_full_run_writes_every_file_the_patch_and_the_handover(tmp_path):
    out = str(tmp_path)
    assert sz.main(['--out', out]) == 0
    names = sz.run_order()
    for n in names:
        for ext in ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask'):
            assert os.path.getsize(os.path.join(out, n + ext)) > 0, (n, ext)
    assert not os.path.exists(os.path.join(out, 'gen_sz_257x257.rpl'))                # skipped, with the reason in the hand-over
    ho = open(os.path.join(out, 'handover.md')).read()
    assert 'gen_sz_257x257' in ho and '0x50000' in ho and ho.rstrip().endswith('### Verdicts sz (hardware run writes here)')
    for n in names:
        assert n in ho
    patch = open(os.path.join(out, 'sets.patch')).read()
    assert patch.count('\n@@ ') == 1 and patch.index('S1("gen_sz_64x64")') < patch.index('S1("gen_sz_128x128")') < patch.index('S1("gen_sz_256x256")')
    tsv = open(os.path.join(out, 'diff-vs-gen_t0.tsv')).read()
    assert tsv == sz.diff_tsv({n: sz.make(sz.SPECS[n]) for n in names})                # reproducible
    for n in ('gen_sz_64x64',):
        for ext in ('rpl', 'crc', 'exp'):
            assert open(os.path.join(out, n + '.' + ext), 'rb').read() == open(os.path.join(M2, 'gen_t0.' + ext), 'rb').read()


def test_no_captured_target_or_texture_has_unequal_metadata_grid_dimensions():
    """the claim of Q17 item 2: the tag plane of a non-square metadata grid is unevidenced because every one of the corpus-3 targets and textures has a square power-of-two grid"""
    import glob
    import json
    n = 0
    for f in glob.glob(os.path.join(sz.SCENES, '*.json')):
        d = json.load(open(f))
        t = d['targets']
        sizes = [(t['width'], t['height'])] + [(c['width'], c['height']) for c in t.get('color') or []] + [(t[k]['width'], t[k]['height']) for k in ('depth', 'stencil') if t.get(k)]
        sizes += [(x['width'], x['height']) for x in d['resources'].get('textures', [])]
        for w, h in sizes:
            n += 1
            assert sz._grid(w) == sz._grid(h), (f, w, h)
    assert n > 500


@needs_data
def test_short_section_ends_with_the_verdict_heading(sets):
    from tools.agxgen import sz_report
    txt = sz_report.short_section(sets, {n: s.skip for n, s in sz.SPECS.items() if s.skip})
    assert txt.startswith('## Batch sz') and txt.rstrip().endswith('### Verdicts sz (hardware run writes here)')
    assert 'Per set: every field' not in txt and '### Run order' in txt


@needs_data
def test_control_legend_counts_are_the_ones_the_hardware_decode_showed(sets):
    """HANDOVER-FOR-HW.md RESULTS batch m2: gen_t0_cc2 (same triangle, other clear colour) decoded as 2744 background and 1352 triangle pixels on the real GPU"""
    c = sets['gen_sz_64x64'].counts
    assert (c['background_all'], c['triangle_all']) == (2744, 1352)

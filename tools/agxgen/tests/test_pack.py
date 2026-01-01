# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""pack.py (M2): the built pass as a replay set, the monitor's limits, the comparison with the hardware-proven g12_rtri, the two deliberate variants."""
import os

import pytest

import blobstore
import build as B
import cmpset
import container as C
import decode as DEC
import pack
from corpus import needs_data, scene3
from test_build_m2 import desc_of, store, SCENES

PROVEN = './scratch/agxcap-m5-2026-11-20/replay12/g12_rtri'


def _post(name, built):
    return pack.post_image(scene3(name).path, built)


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_tri'])
def test_set_files_obey_the_monitor_limits_and_read_back(name, tmp_path):
    built = B.build(desc_of(name), store())
    paths = pack.write_set(built, str(tmp_path), 'gen_x', _post(name, built))
    rpl, crc, exp, txt = [open(p, 'rb').read() for p in paths]
    assert len(rpl) <= 0x100000 and len(exp) <= 0x50000
    c = C.Container.from_bytes(rpl)                    # strict: the layout of gen_replay.pack
    assert c.to_bytes() == rpl and len(c.segments) <= 40
    assert crc.decode() == C.crc_text(rpl)
    e = C.Expected.from_bytes(exp)                     # strict: the layout of mkset14.pack_exp
    t = e.targets[0]
    assert t.gpu == built.addr_map()['RT_COLOR0'] and (t.w, t.h, t.fmt, t.samples) == (64, 64, 70, 1)
    assert t.runs == [(0x4000, 0x80, 0x7f)] and len(t.post) == 0x8000
    header, scene, metas, sites = C.parse_listing(txt.decode())
    assert len(metas) == len(c.segments) and len(sites) == len(c.relocs)


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_tri'])
def test_every_site_comes_from_the_encoder_and_survives_a_monitor_rebase(name):
    built = B.build(desc_of(name), store())
    pk = pack.make_container(built, 'gen_x')
    c = pk.container
    assert len(c.relocs) == len(pk.pools.sites) - len(pk.skipped)
    for x in c.relocs:
        assert c.site_va(x) == x.target, x
        b, o = c.site_buf(x)
        bb = bytearray(b)
        C.PUT[x.kind](bb, o, C.GET[x.kind](bb, o))
        assert bytes(bb) == bytes(b), x
        assert c.segments[c.seg_of(x.target)].contains(x.target)
    d = c.rebase(0x2000000, 0x10040000000)
    for x in d.relocs:
        assert d.site_va(x) == x.target
    assert d.normalize() == c.normalize()
    # what the container cannot hold: the 32-bit heap-relative words of the per-draw record (header and trailer words are built by the monitor)
    assert {(s.where, s.field) for s in pk.skipped} == {('DRAWREC', 'depth_bias_entry'), ('command', 'va')}


@needs_data
def test_generated_rtri_against_the_hardware_proven_g12_rtri():
    """segment by segment, byte by byte, site by site; the proven set is from corpus 1 (the corpus-3 capture of the same scene is the third witness)"""
    s = scene3('r_tri')
    cap = DEC.decode_pass(s, canonical=True)
    built = B.build(desc_of('r_tri'), store(), policy='inline', ctx=B.Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id))
    pk = pack.make_container(built, 'gen_rtri')
    proven = C.Container.read(PROVEN + '.rpl', strict=False)
    written = {}
    for r, w in pk.pools.written.items():
        seg = [x for x in pk.container.segments if x.gpu == pk.addr_map[r]][0]
        written[seg.gpu] = bytes(w[:seg.size]) + bytes(max(0, seg.size - len(w)))
    cm = cmpset.compare(pk.container, proven, s, written)
    tot = {}
    for sg in cm.segments:
        for k, v in sg['counts'].items():
            tot[k] = tot.get(k, 0) + v
    assert tot.get('wrong', 0) == 0 and tot.get('omitted', 0) == 0, tot       # a real omission would be a failed test
    assert set(tot) <= {'corpus', 'unreached', 'both_unreached'}
    assert [f for f, a, b in cm.user] == ['pass_id']
    # the sites: the proven set also has (sh4 into the render target from the unreached constants blocks; shdr targets of the corpus-1 heap placement) what ours lacks, and the
    # generated one has the sites the value search of the old tool did not find
    assert [(k[0], k[2]) for k in cm.sites['proven_only']] == [(8, 'sh4')] * 4 + [(15, 'shdr')] * 2
    assert sorted((k[0], k[2]) for k in cm.sites['gen_only']) == sorted([(1, 'u32'), (5, 'vdm6'), (12, 'u32'), (12, 'u32'), (12, 'u32'), (15, 'shdr'), (15, 'shdr')])
    assert len(cm.sites['both']) == 59
    print('\n'.join(cmpset.report(cm)))


@needs_data
def test_the_viewport_variant_equals_the_build_of_r2_t_vp():
    base = desc_of('r2_t0')
    var = pack.apply_overrides(base, viewport=(8, 8, 48, 40))
    b1 = B.build(var, store())
    b2 = B.build(desc_of('r2_t_vp'), store())
    assert b1.donor == b2.donor
    assert DEC.diff_pass(b1.pass_, b2.pass_, ignore=()) == []
    k1, k2 = pack.make_container(b1, 'a').container, pack.make_container(b2, 'a').container
    assert k1.to_bytes() == k2.to_bytes()
    assert B.leaf_diff(b1.pass_, b2.pass_) == []


@needs_data
def test_the_clear_colour_variant_changes_exactly_the_two_attachment_sets():
    base = desc_of('r2_t0')
    var = pack.apply_overrides(base, clear=(0.0, 0.0, 0.0, 1.0))
    a, b = B.build(base, store()), B.build(var, store())
    diff = B.leaf_diff(a.pass_, b.pass_)
    assert {(p, f.split('[')[0]) for p, f, _, _ in diff} == {('obj:D1 set at +0x0', 'clear_colour'), ('obj:D1 set at +0x300', 'clear_colour')}
    ka, kb = pack.make_container(a, 'a').container, pack.make_container(b, 'a').container
    nd = sum(1 for s, t in zip(ka.segments, kb.segments) if s.body != t.body)
    assert nd == 1 and ka.rec == kb.rec and ka.relocs == kb.relocs


@needs_data
def test_cli_builds_a_set(tmp_path):
    rc = pack.main([os.path.join(SCENES, 'r_tri.json'), '--out', str(tmp_path), '--name', 'gen_t'])
    assert rc == 0
    for e in ('rpl', 'crc', 'exp', 'txt'):
        assert os.path.getsize(tmp_path / ('gen_t.' + e)) > 0


@needs_data
def test_hedge_variant_carries_the_unreached_content_as_named_items():
    """gen_rtri_dev = gen_rtri + the capture's unreached device bytes (kind "unreached", provenance in the listing, real sh4 sites to the render target):
    against g12_rtri the 'unreached' difference class drops to zero; what remains is the corpus-1 / corpus-3 difference and two shdr sites"""
    s = scene3('r_tri')
    cap = DEC.decode_pass(s, canonical=True)
    built = B.build(desc_of('r_tri'), store(), policy='inline', ctx=B.Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id))
    plain = pack.make_container(built, 'a').container
    dev_b = pack.with_unreached(built, s, cap.rolemap)
    items = [r for r in dev_b.regions if r.tag == 'unreached']
    assert items and all('sha256' in r.how and 'scene r_tri' in r.how for r in items)
    assert sum(r.length for r in items) > 18000
    pk = pack.make_container(dev_b, 'gen_rtri_dev')
    assert len(pk.container.relocs) == len(plain.relocs) + 4 and len(pk.container.segments) == len(plain.segments)
    sh4 = [r for r in pk.container.relocs if r.kind == C.R_SH4 and r.seg == 8]
    assert len(sh4) == 4 and {r.target - 0x10000080000 for r in sh4} == {0, 0x4000}
    proven = C.Container.read(PROVEN + '.rpl', strict=False)
    written = {}
    for r, w in pk.pools.written.items():
        seg = [x for x in pk.container.segments if x.gpu == pk.addr_map[r]][0]
        written[seg.gpu] = bytes(w[:seg.size]) + bytes(max(0, seg.size - len(w)))
    cm = cmpset.compare(pk.container, proven, s, written)
    tot = {}
    for sg in cm.segments:
        for k, v in sg['counts'].items():
            tot[k] = tot.get(k, 0) + v
    assert set(tot) == {'corpus'}, tot
    assert [(k[0], k[2]) for k in cm.sites['proven_only']] == [(15, 'shdr')] * 2
    for x in pk.container.relocs:
        assert pk.container.site_va(x) == x.target
    d = pk.container.rebase(0x2000000, 0x10040000000)
    assert d.normalize() == pk.container.normalize()


@needs_data
def test_clear_colour_2_is_a_codec_computed_expectation(tmp_path):
    rc = pack.main([os.path.join(SCENES, 'r2_t0.json'), '--out', str(tmp_path), '--name', 'gen_c2', '--clear', '0.25,0.5,0.75,1.0', '--exp-from-codec', '17,34,51,68:64,128,191,255'])
    assert rc == 0
    import fbc, struct, zlib
    e = C.Expected.read(str(tmp_path / 'gen_c2.exp'))
    img, _ = fbc.decode(e.targets[0].post, 64, 64, 70)
    px = [img[i:i + 4] for i in range(0, len(img), 4)]
    assert set(px) == {bytes([64, 128, 191, 255]), bytes([255, 128, 64, 255])}
    r = open(tmp_path / 'gen_c2.rgba', 'rb').read()
    assert r[:8] == b'AGXRGB01' and struct.unpack_from('<6I', r, 8) == (1, 64, 64, 0, 0x20, zlib.crc32(r[0x20:]) & 0xffffffff) and r[0x20:] == img
    assert 'CAVEAT' in open(tmp_path / 'gen_c2.txt').read()
    # float -> unorm8: Metal's rule rint(c * 255), ties to even
    assert [round(v * 255) for v in (0.25, 0.5, 0.75, 1.0)] == [64, 128, 191, 255]
    built = B.build(pack.apply_overrides(desc_of('r2_t0'), clear=(0.25, 0.5, 0.75, 1.0)), store())
    assert list(built.pass_.objects[2].value.clear_colour[:4]) == [0.25, 0.5, 0.75, 1.0]

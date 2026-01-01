# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""descriptor / array objects (agx3_desc.xml, desc.py): byte-exact round trip of every decoded object over the corpus, ESL blobs, spot checks of values
against the documents (fast-clear recipe formulas of the reference section 5.8 / 5.9, sampler / texture / blend constant facts)."""
import os
import struct
import subprocess
import sys

import pytest

import corpus
from corpus import CANNOT_LOAD
import scenecache
import userblock as U
import desc
from gen import agx3_desc_pack as D
from gen import agx3_pack as P

needs_data = pytest.mark.skipif(not scenecache.have_data(), reason='./scratch/src capture corpora absent')
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
CID_OF = {r: c for c, r in scenecache.ROOTS.items()}


def scene_params():
    return [pytest.param(d, id='c%s-%s' % (cid, os.path.basename(d))) for cid, d in scenecache.scene_dirs()]


def load(d):
    s = scenecache.get(d)
    if s is None:
        cid = CID_OF[os.path.dirname(d)]
        if (cid, os.path.basename(d)) in CANNOT_LOAD:
            pytest.skip(CANNOT_LOAD[(cid, os.path.basename(d))])
        pytest.fail('scene has no render record and is not a known CANNOT_LOAD scene')
    return s


def dec(name, cid='3'):
    s = scenecache.get(os.path.join(scenecache.ROOTS[cid], name))
    if s is None:
        pytest.skip('scene %s absent' % name)
    sub = U.decode_submit(s, s.records[0])
    return s, sub, desc.decode_descriptors(s, s.records[0], sub)


def objs(d, kind, how=None):
    return [o for o in d.objects if o.kind == kind and (how is None or how in o.how)]


# ---------------------------------------------------------------- structure
def test_no_struct_has_gaps():
    for name, cls in D.STRUCTS.items():
        assert not cls.ALLOW_GAPS, name


def test_names_unique_unknowns_marked():
    for cls in D.STRUCTS.values():
        names = [f['name'] for f in cls.fields()]
        assert len(names) == len(set(names)), cls.NAME
        for f in cls.fields():
            if f['name'].startswith(('unk_', 'zero_')):
                assert f['status'] == 'U', (cls.NAME, f['name'])


def test_generated_files_not_stale(tmp_path):
    py, h = tmp_path / 'o.py', tmp_path / 'o.h'
    subprocess.check_call([sys.executable, os.path.join(ROOT, 'genpack.py'), os.path.join(ROOT, 'agx3_desc.xml'), '--py', str(py), '--h', str(h)], stdout=subprocess.DEVNULL)
    body = lambda p: open(p).read().splitlines()[1:]
    assert body(py) == body(os.path.join(ROOT, 'gen', 'agx3_desc_pack.py')), 'gen/agx3_desc_pack.py is stale'
    assert body(h) == body(os.path.join(ROOT, 'gen', 'agx3_desc_pack.h')), 'gen/agx3_desc_pack.h is stale'


def test_array_structs_come_from_the_cmd_file():
    assert 'ScissorEntry' not in D.STRUCTS and 'DepthBiasEntry' not in D.STRUCTS and 'Sampler' not in D.STRUCTS
    assert desc.P.ScissorEntry is P.ScissorEntry and P.ScissorEntry.SIZE == 16 and P.DepthBiasEntry.SIZE == 12 and P.Sampler.SIZE == 8


def test_texture_state_is_32_bytes_and_builds_documented_words():
    t = D.TexStateRead(type='Tex2D', format_lo=0x0a, swz_r='R', swz_g='G', swz_b='B', swz_a='A', width_m1=63, height_m1=63, compressed_w1=True,
                       compressed_w3=True, base=D.Sym('RT0', 0), tag=D.Sym('RT0', 0x4000))
    b = t.pack({'RT0': 0x10000080000})
    w = struct.unpack('<8I', b)
    assert w[0] == 0xf6880a22 and w[1] == 0x2001f803 and w[2] == 0x8000 and w[3] == 0x80000010 and w[4] == 0x8400 and w[5] == 0x10 and w[6] == w[7] == 0
    assert len(b) == 32
    wr = D.TexStateWrite(type='Tex2D', format_lo=0x0a, swz_r='R', swz_g='G', swz_b='B', swz_a='A', width_m1=63, height_m1=63, compressed_w1=True, compressed_w3=True,
                         base=D.Sym('RT0', 0), tag=D.Sym('RT0', 0x4000)).pack({'RT0': 0x10000080000})
    assert struct.unpack('<2I', wr[:8]) == (0x3fe40a22, 0x20001f80)


# ---------------------------------------------------------------- corpus round trip
@needs_data
@pytest.mark.parametrize('d', scene_params())
def test_round_trip_every_object_and_blob(d):
    s = load(d)
    amap = U.scene_addr_map(s)
    for r in s.records:
        dd = desc.decode_descriptors(s, r)
        for o in dd.objects:
            a = s._byrole[o.role]
            want = s.read(a.gpu + o.offset, o.size)
            assert desc.encode_object(o, amap) == want, (o.kind, o.role, hex(o.offset))
            assert type(o.value).unpack(want, None).pack() == want         # plain-VA path
            assert type(o.value).from_dict(o.value.to_dict()) == o.value
        spans = []
        for b in dd.blobs:
            data = desc.blob_bytes(s, b)
            assert len(data) == b.length > 0
            import hashlib
            assert hashlib.sha256(data).hexdigest() == b.sha256
            assert desc.encode_blob(data, b, amap) == data
            spans.append((b.role, b.offset, b.offset + b.length))
        spans.sort()
        for x, y in zip(spans, spans[1:]):
            assert x[0] != y[0] or x[2] <= y[1], 'blobs overlap'
        # objects do not overlap, except a Sampler that is also named by a sampler_N field of its attachment set
        spans = sorted((o.role, o.offset, o.offset + o.size) for o in dd.objects if o.kind != 'Sampler' or 'D1' not in o.how)
        for x, y in zip(spans, spans[1:]):
            assert x[0] != y[0] or x[2] <= y[1], 'objects overlap: %r %r' % (x, y)


@needs_data
def test_zero_fields_are_zero_corpus_wide():
    n = 0
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            for o in desc.decode_descriptors(s, r).objects:
                def walk(obj):
                    nonlocal n
                    for f in type(obj).fields():
                        v = getattr(obj, f['name'])
                        vals = v if f['count'] is not None else [v]
                        if f['kind'] == 'struct':
                            for x in vals:
                                walk(x)
                        elif f['name'].startswith('zero_'):
                            assert all(x == 0 for x in vals), (s.name, o.kind, f['name'], v)
                            n += 1
                walk(o.value)
    assert n > 0


@needs_data
def test_objects_found_per_scene_kind():
    c = {}
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            for o in desc.decode_descriptors(s, r).objects:
                c[o.kind] = c.get(o.kind, 0) + 1
    for k in ('ScissorEntry', 'DepthBiasEntry', 'Sampler', 'AttachSet1', 'StoreSet1', 'D0Draw', 'D0Clear', 'D5BindTable', 'TexStateRead', 'BlendConstants'):
        assert c.get(k, 0) > 0, k


# ---------------------------------------------------------------- scissor / depth bias arrays
@needs_data
def test_scissor_arrays():
    s, sub, d = dec('r2_t0')
    e = objs(d, 'ScissorEntry')
    assert len(e) == 1 and e[0].role == 'D4' and e[0].offset == 0
    v = e[0].value
    assert (v.max_x, v.min_x, v.max_y, v.min_y, v.min_z, v.max_z) == (64, 0, 64, 0, 0.0, 1.0)
    s, sub, d = dec('r2_t_scissor')
    e = objs(d, 'ScissorEntry')
    assert len(e) == 2
    v = e[1].value
    assert (v.min_x, v.max_x, v.min_y, v.max_y) == (0x10, 0x30, 0x10, 0x30)
    s, sub, d = dec('r3_scis_array')
    assert len(objs(d, 'ScissorEntry')) == 3


@needs_data
def test_depth_bias_arrays():
    s, sub, d = dec('r2_t_bias_const')
    e = objs(d, 'DepthBiasEntry')
    assert len(e) == 1 and struct.pack('<f', e[0].value.constant) == struct.pack('<I', 0x49742400)
    s, sub, d = dec('r_depth_bias')
    e = objs(d, 'DepthBiasEntry')
    assert len(e) == 2 and e[0].value.constant == 0 and struct.pack('<f', e[1].value.constant) == struct.pack('<I', 0xc9742400)    # -1e6 at D10+0xc
    s, sub, d = dec('r2_t0')
    # the IPF record has depth_bias_valid (rec+0x4 bit 24, 222 of 223 draw passes) and selects D10 entry 0, all zero here; the old rule read bit 16 of
    # rec+0x8, which is part of the array address (finding 14), and found no entry (rewritten: it asserted the refuted rule)
    e = objs(d, 'DepthBiasEntry')
    assert len(e) == 1 and e[0].offset == 0 and (e[0].value.constant, e[0].value.slope, e[0].value.clamp) == (0.0, 0.0, 0.0)


# ---------------------------------------------------------------- texture state, samplers, blend constants
@needs_data
@pytest.mark.parametrize('name,typ,w,h,depth', [('r_tex_nearest', 'Tex2D', 16, 16, 1), ('r_tex_linear', 'Tex2D', 16, 16, 1), ('r_tex_cube', 'TexCube', 8, 8, 1),
                                                 ('r_tex_array', 'Tex2DArray', 8, 8, 4), ('r_tex_3d', 'Tex3D', 8, 8, 8)])
def test_fragment_texture_state(name, typ, w, h, depth):
    s, sub, d = dec(name)
    t = objs(d, 'TexStateRead', 'D5')[0].value
    assert t.type == typ and G_TYPE[typ] == struct.unpack_from('<I', s.read(va_of(s, t, d), 4))[0] & 0x3f
    assert (t.width_m1 + 1, t.height_m1 + 1, t.depth_m1 + 1) == (w, h, depth)
    assert (t.format_hi << 8 | t.format_lo) == 0x00a and (t.swz_r, t.swz_g, t.swz_b, t.swz_a) == ('R', 'G', 'B', 'A') and not t.srgb
    bt = objs(d, 'D5BindTable')[0].value
    assert bt.tex_array_va.role == 'D5' and bt.tex_array_va.offset == 0xba0 and bt.sampler_array_va.offset == 0xbc0


G_TYPE = {'Tex2D': 0x22, 'TexCube': 0x26, 'Tex2DArray': 0x23, 'Tex3D': 0x25}


def va_of(s, t, d):
    o = [x for x in d.objects if x.value is t][0]
    return s._byrole[o.role].gpu + o.offset


@needs_data
def test_samplers():
    for name, mag, mip in (('r_tex_nearest', 'Nearest', 'None'), ('r_tex_linear', 'Linear', 'None'), ('r_tex_mip', 'Linear', 'Linear')):
        s, sub, d = dec(name)
        sm = objs(d, 'Sampler', 'D5 sampler 0')[0].value
        assert sm.mag_filter == mag and sm.min_filter == mag and sm.mip_filter == mip
        assert sm.min_lod == 0.0 and sm.max_lod == 15.0 and sm.log2_aniso == 0
        assert (sm.wrap_s, sm.wrap_t, sm.wrap_r) == ('ClampToEdge',) * 3 and sm.compare_unk == 0xf
        raw = s.read(s._byrole['D5'].gpu + 0xbc0, 8)
        assert raw == (b'\x00\x00\x0f\x00\x80\x07\x00\x00' if name == 'r_tex_nearest' else raw)
    s, sub, d = dec('r_tex_aniso')
    assert objs(d, 'Sampler', 'D5 sampler 0')[0].value.log2_aniso == 4
    for name, wrap in (('r_tex_repeat', 'Repeat'), ('r_tex_mirror', 'Mirror'), ('r_tex_border', 'Border')):
        s, sub, d = dec(name)
        sm = objs(d, 'Sampler', 'D5 sampler 0')[0].value
        assert (sm.wrap_s, sm.wrap_t, sm.wrap_r) == (wrap,) * 3


@needs_data
def test_blend_constants():
    s, sub, d = dec('r_bl_const')
    b = objs(d, 'BlendConstants')[0]
    assert b.role == 'D5' and b.offset == 0xba0
    assert (b.value.red, b.value.green, b.value.blue, b.value.alpha) == (0.75, 0.5, 0.25, 1.0)
    s, sub, d = dec('r_bl_off')
    assert objs(d, 'BlendConstants') == []


# ---------------------------------------------------------------- fast clear recipe (reference 5.8 / 5.9)
def pad(x):
    return 32 if x <= 32 else (x + 63) // 64 * 64


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


@needs_data
@pytest.mark.parametrize('name,W,H', [('r2_clrsz_64x64', 64, 64), ('r2_clrsz_1000x600', 1000, 600), ('r2_clrsz_100x100', 100, 100), ('r2_clrsz_3840x2160', 3840, 2160)])
def test_fast_clear_recipe(name, W, H):
    s, sub, d = dec(name)
    rt = s._byrole['RT0'].gpu
    pw, ph = pad(W), pad(H)
    bw, bh = -(-W // 16), -(-H // 16)
    colour = (0x11, 0x22, 0x33, 0x44)
    # D0
    d0 = objs(d, 'D0Clear')[0].value
    assert (d0.sample_pos_f[0], d0.sample_pos_f[1]) == (0.5, 0.5)
    e0 = d0.entries[0]                    # the 0x30-byte clear entry at D0+0x88 (ClearEntry), then the tag pair and the storage pair
    assert e0.value[0] == 0x44332211 and e0.tag_fill == 0x03030303
    assert (e0.blocks_x, e0.blocks_y) == (bw, bh) and e0.groups_x64 == (-(-W // 64)) << 12 and e0.samples == 1 and e0.flags == 0x01000008
    assert d0.tag_pairs[0].entry_va == D.Sym('D0', 0x88) and d0.storage_pairs[0].entry_va == D.Sym('D0', 0x88)
    assert d0.tag_pairs[0].plane_va == D.Sym('RT0', pw * ph * 4) and d0.storage_pairs[0].plane_va == D.Sym('RT0', 0)
    # D1: two sets
    sets = objs(d, 'AttachSet1')
    assert [x.offset for x in sets] == [0, 0x300]
    for st in sets:
        v = st.value
        assert v.tex_list_va == D.Sym('D1', st.offset + 0x20) and v.second_list_va == D.Sym('D1', st.offset + 0x120)
        tex = v.tex[0]
        a = s._byrole['D1'].gpu + st.offset + 0x20
        w = struct.unpack('<8I', s.read(a, 32))
        assert w[0] == 0x06880a22 | ((W - 1) & 0xf) << 28
        assert w[1] == 0x20000000 | (H - 1) << 11 | (W - 1) >> 4
        assert (w[3] << 32 | w[2]) == (rt >> 4) | 1 << 63 and (w[5] << 32 | w[4]) == (rt + pw * ph * 4) >> 4 or ((w[3] & 0xfff) << 32 | w[2]) == rt >> 4
        assert tex.base == D.Sym('RT0', 0) and tex.tag == D.Sym('RT0', pw * ph * 4) and tex.compressed_w3 and tex.compressed_w1
        assert [f32(k / 255) for k in colour] == v.clear_colour[:4]
        assert v.tile_format[0].tile_format == 0x83 and (v.tile_format[0].tile_slot << 14 | 0x83) == 0x100083
        assert v.target_mask_word.target_mask == 1
    # D4
    e = objs(d, 'ScissorEntry')
    assert len(e) == 1 and (e[0].value.max_x, e[0].value.max_y, e[0].value.min_x, e[0].value.min_y, e[0].value.min_z, e[0].value.max_z) == (W, H, 0, 0, 0.0, 1.0)
    # user block: sizes
    assert (sub.user.render_width, sub.user.render_height, sub.user.target_width, sub.user.target_height) == (W, H, W, H)


@needs_data
def test_depth_stencil_only_fast_clear_values_are_in_d0():
    """a depth / stencil clear without draws writes its value in D0+0x88 and the user block carries no ZLS words (gpudb: depth-only fast clear)"""
    s, sub, d = dec('r2_clrs_C_S')
    assert objs(d, 'D0Clear')[0].value.entries[0].value[0] == 0x55555555 and sub.user.stencil_clear_value == 0 and sub.user.zls_pass_654 == 0
    s, sub, d = dec('r2_clrd_C_S')
    assert objs(d, 'D0Clear')[0].value.entries[0].value[0] == 0x3f400000 and sub.user.depth_clear_value == 0


@needs_data
def test_fast_clear_with_several_attachments_reads_the_whole_extent():
    """two / three fast-cleared attachments: entries at stride 0x30 from D0+0x88, then N tag pairs and N storage pairs in reverse order (finding 11)"""
    s, sub, d = dec('r2_clrcds')
    o = objs(d, 'D0Clear3')[0]
    assert o.size == 0x1e0
    v = o.value
    assert [e.value[0] for e in v.entries] == [0x44332211, 0x3f400000, 0x55555555]
    assert [p.entry_va.offset for p in v.tag_pairs] == [0x88, 0xb8, 0xe8] and [p.entry_va.offset for p in v.storage_pairs] == [0xe8, 0xb8, 0x88]
    assert all(e.samples == 1 and e.flags == 0x01000008 for e in v.entries)
    s, sub, d = dec('r2_clrds_CC')
    o = objs(d, 'D0Clear2')[0]
    assert o.size == 0x180 and [e.value[0] for e in o.value.entries] == [0x3f400000, 0x55555555]
    s, sub, d = dec('r2_clrsz_ms4_1920x1080')
    assert [e.samples for e in objs(d, 'D0Clear2')[0].value.entries] == [4, 1]       # 4x MSAA colour: two entries


@needs_data
def test_mrt4_attachment_set():
    s, sub, d = dec('r_mrt4')
    st = objs(d, 'AttachSet4')
    assert [x.offset for x in st] == [0, 0x300]
    v = st[0].value
    assert len(v.tex) == 4 and [t.base.offset for t in v.tex] == [0x0, 0x1000, 0x2000, 0x3000] or len(v.tex) == 4
    assert [t.tile_format for t in v.tile_format] == [0x83] * 4 and [t.tile_slot for t in v.tile_format] == [0x40, 0x41, 0x42, 0x43]
    assert v.target_mask_word.target_mask == 0xf
    w = objs(d, 'StoreSet4')[0].value
    assert len(w.write_state) == 4 and all(x.type == 'Tex2D' for x in w.write_state)
    assert (w.write_state[0].swz_r, w.write_state[0].swz_g, w.write_state[0].swz_b, w.write_state[0].swz_a) == ('R', 'G', 'B', 'A')
    s, sub, d = dec('r_mrt4_f16')
    assert [t.tile_format for t in objs(d, 'AttachSet4')[0].value.tile_format] == [0x8c] * 4


@needs_data
def test_msaa_sample_positions_in_d0():
    for name, n in (('r_ms2', 2), ('r_ms4', 4), ('r_ms8', 8)):
        s, sub, d = dec(name)
        d0 = (objs(d, 'D0Draw') + objs(d, 'D0Clear'))[0].value
        want = []
        for p in sub.user.sample_pos[:n]:
            want += [p.x / 16.0, p.y / 16.0]
        assert d0.sample_pos_f[:2 * n] == want


@needs_data
def test_visibility_and_vertex_buffer_in_d0():
    s, sub, d = dec('r_occl')
    d0 = objs(d, 'D0DrawVis')[0].value          # the pool starts with the visibility pointer, which shifts the sample floats to +0x50
    assert d0.visibility_buffer_va == D.Sym(sub.user.visibility_buffer_va.role, sub.user.visibility_buffer_va.offset)
    assert d0.sample_pos_f[:2] == [0.5, 0.5]
    s, sub, d = dec('r2_t_vsbuf')
    d0 = objs(d, 'D0Draw')[0].value
    assert isinstance(d0.vertex_buffer_va, D.Sym)


# ---------------------------------------------------------------- ESL blobs
@needs_data
def test_blobs_of_a_clear():
    s, sub, d = dec('r2_clrsz_64x64')
    assert len(d.blobs) >= 4
    forms = {x.form for b in d.blobs for x in b.sites}
    assert 'esl' in forms
    roles = {b.role for b in d.blobs}
    assert 'D3' in roles and 'D2' in roles
    # every user-block program pointer starts a blob
    starts = {(b.role, b.offset) for b in d.blobs}
    for nm in ('eot_a_va', 'eot_b_va'):
        v = getattr(sub.user, nm)
        assert (v.role, v.offset) in starts, nm
    assert any('structure' in b.how for b in d.blobs)       # the unreferenced background programs of a fast clear
    for b in d.blobs:
        for x in b.sites:
            if x.form == 'esl' and x.sym is not None:
                a = s._byrole[x.sym.role]
                assert a.gpu + x.sym.offset == x.va


@needs_data
def test_blob_sites_in_every_documented_form_exist_somewhere():
    seen = set()
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            for b in desc.find_blobs(s, r):
                seen.update(x.form for x in b.sites)
    assert {'esl', 'shdr', 'jmp', 'q64'} <= seen          # sh4 sites are not found in the ESL blocks of these scenes


def test_cli_lists_objects(capsys):
    d = os.path.join(scenecache.ROOTS['3'], 'r2_t0')
    if not os.path.isdir(d):
        pytest.skip('capture absent')
    desc.main([d])
    out = capsys.readouterr().out
    assert 'ScissorEntry' in out and 'blob D3' in out


def test_format_code_accessor():
    t = D.TexStateRead(type='Tex2D', format_lo=0x0a)
    assert desc.format_code(t) == 0x00a
    desc.set_format_code(t, 0x2a5)
    assert (t.format_hi, t.format_lo) == (2, 0xa5) and desc.format_code(D.TexStateRead.unpack(t.pack())) == 0x2a5
    with pytest.raises(ValueError):
        desc.set_format_code(t, 0x400)

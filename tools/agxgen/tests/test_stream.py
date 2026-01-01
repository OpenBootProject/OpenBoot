# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Typed VDM stream / PPP record decoder and encoder: byte-exact round trip over the capture corpora and spot checks of decoded values."""
import json
import os
import struct
import xml.etree.ElementTree as ET

import pytest

import corpus
from corpus import corpus_scenes, needs_data, scene3
import capture, walk, stream, ppp
from gen import agx3_pack as P

HERE = os.path.dirname(os.path.abspath(__file__))
CMD_XML = os.path.join(HERE, '..', 'agx3_cmd.xml')

_decoded = {}


def decoded(scene):
    """[(record, PassStream)] of a scene, decoded once per session"""
    k = scene.path
    if k not in _decoded:
        _decoded[k] = [(r, stream.decode_stream(scene, r)) for r in scene.records]
    return _decoded[k]


def addr_map(scene):
    return {a.role: a.gpu for a in scene.allocs}


# ---------------------------------------------------------------- structure

def test_no_struct_allows_gaps():
    root = ET.parse(CMD_XML).getroot()
    bad = [s.get('name') for s in root.iter('struct') if s.get('allow_gaps', 'false').lower() == 'true']
    assert not bad, 'structs with allow_gaps: %s' % bad


def test_every_ppp_record_struct_is_registered():
    names = set(ppp.RECORDS.values())
    assert names <= set(P.STRUCTS)
    assert len(ppp.RECORDS) == 16


def test_block_header_defaults_pack_to_walk_headers():
    assert P.Barrier().pack() == struct.pack('<I', 0x20000182)
    assert P.Terminator().pack() == struct.pack('<I', 0xc0000000)
    assert P.VdmStateHeader(restart_index=True).pack() == struct.pack('<I', 0x40000001)
    h = P.VdmStateHeader(vs_b1=True, vs_b2=True, vs_b3=True, vs_b5=True)
    assert h.pack() == struct.pack('<I', 0x4000002e)
    assert P.MeshLaunch(primitive='Triangles').pack()[:4] == struct.pack('<I', 0x70000600)
    assert P.Tessellate().pack()[:4] == struct.pack('<I', 0xb2f00c00)


def test_pair_packs_size_and_split_address():
    pair = P.PppPair(size_words=6, record=P.Sym('L4', 0))
    b, rel = pair.pack_ex({'L4': 0x58000})
    assert b == struct.pack('<II', 0x600, 0x58000)
    assert rel[0].field == 'record' and rel[0].va == 0x58000


def test_decode_block_length_mismatch_raises():
    with pytest.raises(stream.StreamError):
        stream.decode_block((0x40000001,), None)            # restart-index block needs its word
    with pytest.raises(stream.StreamError):
        stream.decode_block((0x40000040, 0), None)          # bit 6 never seen


# ---------------------------------------------------------------- round trip over the corpora

@needs_data
@pytest.mark.parametrize('path', corpus_scenes())
def test_round_trip(path):
    s = corpus.load_scene(path)
    assert s.records, 'no render record'
    amap = addr_map(s)
    for r, ps in decoded(s):
        w = walk.walk_record(s, r)
        raw = struct.pack('<%dI' % w.length_words, *w.words[:w.length_words])
        enc = stream.encode_stream(ps, amap)
        assert enc.stream == raw, 'stream bytes differ'
        for b in ps.pairs():
            va = amap[b.header.record.role] + b.header.record.offset if isinstance(b.header.record, P.Sym) else b.header.record
            orig = s.read(va, b.header.size_words * 4)
            assert enc.records[va] == orig, 'record at %x differs' % va
        assert set(enc.records) == {amap[b.header.record.role] + b.header.record.offset for b in ps.pairs()}
        # dict form (through JSON text)
        ps2 = stream.PassStream.from_dict(json.loads(json.dumps(ps.to_dict())))
        assert ps2 == ps
        enc2 = stream.encode_stream(ps2, amap)
        assert enc2.stream == enc.stream and enc2.records == enc.records


@needs_data
def test_relocations_name_every_symbol_field():
    s = scene3('r2_t0')
    ps = decoded(s)[0][1]
    enc = stream.encode_stream(ps, addr_map(s))
    stream_rel = [r for r in enc.relocs if r.container == ('stream',)]
    # 14 PPP pairs (split address) + vertex shader pointer
    assert sum(1 for r in stream_rel if r.field == 'record') == 14
    assert any(r.field == 'shader' and r.sym == P.Sym('D2', 0) for r in stream_rel)
    rec_rel = [r for r in enc.relocs if r.container[0] == 'record']
    assert any(r.field == 'shader' and r.sym == P.Sym('D3', 0x700) for r in rec_rel)
    am = addr_map(s)
    for r in enc.relocs:
        assert isinstance(r.sym, P.Sym) and r.va == am[r.sym.role] + r.sym.offset


# ---------------------------------------------------------------- decoded values (spot checks, corpus 3 scene names)

def draws(ps):
    """[(block, state)] for every draw-like block (index list, mesh launch, tessellate); state = latest record object per struct name"""
    st, out = {}, []
    for b in ps.blocks:
        if b.kind == 'ppp':
            st[type(b.record).__name__] = b.record
        elif b.kind in ('index_list', 'mesh_launch', 'tessellate'):
            out.append((b, dict(st)))
        elif b.kind == 'vdm_state':
            for p in b.parts[1:]:
                st[type(p).__name__] = p
    return out


def parts(b):
    return {type(p).__name__: p for p in b.parts}


def scene_draws(name, i=0):
    s = scene3(name)
    return draws(decoded(s)[i][1])


@needs_data
def test_r2_t0_draw():
    s = scene3('r2_t0')
    ps = decoded(s)[0][1]
    (b, st), = draws(ps)
    assert b.kind == 'index_list'
    assert b.header.primitive == 'Triangles'
    p = parts(b)
    assert p['IndexCount'].count == 3 and p['IndexInstances'].instances == 1 and p['IndexStart'].start == 0
    # fragment shader record -> D3+0x700, vertex launch -> D2
    assert st['PppFs'].shader == P.Sym('D3', 0x700)
    assert st['VdmVertexShader'].shader == P.Sym('D2', 0)
    assert ps.blocks[-1].kind == 'end'


@needs_data
def test_counts_and_instances():
    (b, _), = scene_draws('r2_t_2tri')
    assert parts(b)['IndexCount'].count == 6
    (b, _), = scene_draws('r_inst')
    assert parts(b)['IndexInstances'].instances == 3
    d = scene_draws('r2_t_2draw')
    assert [parts(b)['IndexStart'].start for b, _ in d] == [0, 3]


@needs_data
def test_index_size_and_restart_index():
    for name, size, restart in (('r_idx16', 'U16', 0xffff), ('r_idx32', 'U32', 0xffffffff)):
        s = scene3(name)
        ps = decoded(s)[0][1]
        idx = [b for b in ps.blocks if b.kind == 'index_list' and b.header.has_index_buffer]
        assert idx and all(b.header.index_size == size for b in idx)
        rs = [b for b in ps.blocks if b.kind == 'vdm_state' and b.header.restart_index]
        assert rs and all(parts(b)['VdmRestartIndex'].index == restart for b in rs)


@needs_data
@pytest.mark.parametrize('name,prim', [('r_points', 'Points'), ('r_lines', 'Lines'), ('r_lstrip', 'LineStrip'),
                                       ('r_tstrip', 'TriangleStrip'), ('r2_t0', 'Triangles')])
def test_primitive_enum(name, prim):
    d = scene_draws(name)
    assert d[-1][0].header.primitive == prim


@needs_data
@pytest.mark.parametrize('name,front,back,ccw', [
    ('r2_t_cull_none_ccw', False, False, True), ('r2_t_cull_front_cwfront', True, False, False),
    ('r2_t_cull_front_ccwfront', True, False, True), ('r2_t_cull_back_cwfront', False, True, False),
    ('r2_t_cull_back_ccwfront', False, True, True)])
def test_cull(name, front, back, ccw):
    (b, st), = scene_draws(name)
    c = st['PppCull'].cull
    assert (c.cull_front, c.cull_back, c.front_face_ccw) == (front, back, ccw)
    assert c.depth_clip is True and c.depth_clamp is False


@needs_data
def test_depth_clamp_scene():
    (b, st), = scene_draws('r3_depthclamp')
    assert st['PppCull'].cull.depth_clamp is True and st['PppCull'].cull.depth_clip is False
    (b, st), = scene_draws('r3_depthclip')
    assert st['PppCull'].cull.depth_clip is True


@needs_data
@pytest.mark.parametrize('name,func,nowrite', [
    ('r_dep_d32', 'Less', False), ('r_depth_equal', 'Equal', True), ('r_depth_greater', 'Greater', False),
    ('r_depth_always', 'Always', False), ('r_depth_nowrite', 'Less', True)])
def test_depth_state(name, func, nowrite):
    d = scene_draws(name)
    fr = d[-1][1]['PppFr']                  # r_depth_equal: draw 0 writes depth (Always), draw 1 tests Equal
    assert fr.front_face.depth_function == func
    assert fr.front_face.depth_write_disable is nowrite


@needs_data
def test_stencil_repl_ne():
    d = scene_draws('r_st_repl_ne')
    fr = d[0][1]['PppFr']                       # draw 0: Replace with compare Always writes the reference 5; draw 1 tests NotEqual
    assert fr.fragment_control.stencil_test_enable and fr.fragment_control.two_sided_stencil
    assert fr.front_face.stencil_ref == 5
    assert fr.front_stencil.depth_pass_op == 'Replace' and fr.back_stencil.depth_pass_op == 'Replace'
    fr1 = d[1][1]['PppFr']
    assert fr1.front_stencil.compare == 'NotEqual' and fr1.back_stencil.compare == 'NotEqual' and fr1.front_face.stencil_ref == 5


@needs_data
def test_stencil_twosided():
    fr = scene_draws('r_st_twosided')[0][1]['PppFr']
    assert fr.front_stencil.depth_pass_op == 'IncrWrap' and fr.back_stencil.depth_pass_op == 'DecrWrap'


@needs_data
def test_wireframe_polygon_mode():
    d = scene_draws('r_wire')
    st = d[-1][1]
    assert st['PppFr'].front_face.polygon_mode == 'Line'
    assert st['PppFr'].fragment_control.disable_tri_merging
    assert st['PppFr2'].front_face.object_type == 'LineFilledTriangle'
    assert scene_draws('r2_t0')[0][1]['PppFr'].front_face.polygon_mode == 'Fill'


@needs_data
def test_viewport_and_scissor_records():
    vp = scene_draws('r2_t_vp')[0][1]['PppViewport'].viewport
    assert (vp.scale_x, vp.translate_y, vp.scale_y) == (24.0, 28.0, -20.0)      # DB row "viewport transform": r2_t_vp (24, 28, -20)
    z = scene_draws('r2_t_vp_depth')[0][1]['PppViewport'].viewport
    assert (z.translate_z, z.scale_z) == (0.25, 0.5)
    t0 = scene_draws('r2_t0')[0][1]
    v0 = t0['PppViewport'].viewport
    assert (v0.translate_x, v0.scale_x, v0.translate_y, v0.scale_y, v0.translate_z, v0.scale_z) == (32.0, 32.0, 32.0, -32.0, 0.0, 1.0)


@needs_data
def test_scissor_enable_and_ipf_offset():
    (b, st), = scene_draws('r2_t_scissor')
    assert st['PppFr'].fragment_control.scissor_enable is True
    assert st['PppIpf'].scissor_valid is True and st['PppIpf'].scissor_entry == P.Sym('D4', 0x10)      # one address field: the D4 array + offset 0x10 (Q3)
    (b, st), = scene_draws('r2_t0')
    assert st['PppFr'].fragment_control.scissor_enable is False and st['PppIpf'].scissor_valid is False


@needs_data
def test_depth_bias():
    d = scene_draws('r_depth_bias')
    assert len(d) == 2
    assert d[0][1]['PppFr'].fragment_control.depth_bias_enable is False
    assert d[1][1]['PppFr'].fragment_control.depth_bias_enable is True
    assert d[1][1]['PppIpf'].depth_bias_entry == P.Sym('D10', 0xc)
    assert d[0][1]['PppIpf'].depth_bias_entry == P.Sym('D10', 0)


@needs_data
def test_pass_types():
    assert scene_draws('r_bl_alpha')[-1][1]['PppFr2'].fragment_control.pass_type == 'Translucent'
    assert scene_draws('r_discard')[-1][1]['PppFr2'].fragment_control.pass_type == 'PunchThrough'
    assert scene_draws('r2_t0')[0][1]['PppFr2'].fragment_control.pass_type == 'Opaque'


@needs_data
def test_occlusion_query():
    d = scene_draws('r_occl')
    fcs = [(st['PppFr'].fragment_control.visibility_mode, st['PppFr'].occlusion.query_index) for _, st in d]
    assert ('Counting', 1) in fcs
    assert all(m in ('None', 'Counting') for m, _ in fcs)
    assert scene_draws('r3_occl_bool')[-1][1]['PppFr'].fragment_control.visibility_mode == 'Boolean'


@needs_data
def test_colour_write_mask():
    assert scene_draws('r2_t_wmask0')[0][1]['PppFr2'].colour_mask.rt0_mask == 0
    assert scene_draws('r2_t0')[0][1]['PppFr2'].colour_mask.rt0_mask == 0xf


@needs_data
def test_tessellate_and_mesh_and_indirect():
    s = scene3('r_tess')
    ps = decoded(s)[0][1]
    t = [b for b in ps.blocks if b.kind == 'tessellate']
    assert len(t) == 1 and t[0].header.patch_count == 1
    ts = [p for b in ps.blocks if b.kind == 'vdm_state' for p in b.parts if isinstance(p, P.VdmTessellation)]
    assert ts and ts[0].partition == 'Pow2' and ts[0].max_factor == 16 and ts[0].ccw and ts[0].scale_f16 == 0x3c00
    assert scene3('r3_tess_frac_odd') and \
        [p for b in decoded(scene3('r3_tess_frac_odd'))[0][1].blocks for p in b.parts if isinstance(p, P.VdmTessellation)][0].partition == 'FractionalOdd'
    ps = decoded(scene3('r_mesh'))[0][1]
    assert [b.kind for b in ps.blocks].count('mesh_launch') == 1
    ps = decoded(scene3('r_indirect_idx'))[0][1]
    ind = [b for b in ps.blocks if b.kind == 'index_list' and b.header.has_indirect]
    assert len(ind) == 1 and isinstance(parts(ind[0])['IndexIndirect'].buffer, P.Sym)


@needs_data
def test_dump_is_readable():
    s = scene3('r2_t0')
    txt = stream.format_stream(decoded(s)[0][1], 'r2_t0')
    lines = txt.splitlines()
    assert 'D3+0x700' in txt and 'D2+0x0' in txt and 'L4+0x0' in txt
    assert any('index_list' in l and 'primitive=Triangles' in l for l in lines)
    assert any(l.split()[1:2] == ['end'] for l in lines)


# ---------------------------------------------------------------- unknown-field report

@needs_data
def test_unknown_field_report_rows():
    import unknowns
    meta = unknowns.uh_fields()
    assert ('VdmVertexShader', 'driver_kernel_tag') in meta and ('PppFr', 'header') not in meta
    s = scene3('r2_t0')
    vals = {}
    for r, ps in decoded(s):
        for b in ps.blocks:
            for p in b.parts + ([b.record] if b.record is not None else []):
                unknowns.walk_obj(p, lambda k, v: vals.setdefault(k, {}).setdefault(v, set()).add('r2_t0'))
    rows = unknowns.rows(vals, {'r2_t0'})
    assert rows and all(len(r) == 10 for r in rows)
    assert any(r[0] == 'VdmVertexShader' and r[1] == 'driver_kernel_tag' and r[7] == '0x0' for r in rows)

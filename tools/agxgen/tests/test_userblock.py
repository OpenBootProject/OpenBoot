# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""submit header / user block / trailer: typed decode and encode (agx3_user.xml), byte-exact round trip over the capture corpus (corpus 3 by default,
AGXGEN_CORPORA=1,2,3 adds the others), spot checks of decoded values against documented facts."""
import json
import os
import struct
import subprocess
import sys

import pytest

import corpus
from corpus import CANNOT_LOAD
import scenecache
import userblock as U
from gen import agx3_user_pack as G

needs_data = pytest.mark.skipif(not scenecache.have_data(), reason='./scratch/src capture corpora absent')
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
CID_OF = {r: c for c, r in scenecache.ROOTS.items()}


def scene_params():
    out = []
    for cid, d in scenecache.scene_dirs():
        out.append(pytest.param(d, id='c%s-%s' % (cid, os.path.basename(d))))
    return out


def load(d):
    s = scenecache.get(d)
    if s is None:
        cid = CID_OF[os.path.dirname(d)]
        if (cid, os.path.basename(d)) in CANNOT_LOAD:
            pytest.skip(CANNOT_LOAD[(cid, os.path.basename(d))])
        pytest.fail('scene has no render record and is not a known CANNOT_LOAD scene')
    return s


def scene(name, cid='3'):
    s = scenecache.get(os.path.join(scenecache.ROOTS[cid], name))
    if s is None:
        pytest.skip('scene %s/%s absent' % (cid, name))
    return s


def sub(name, cid='3'):
    s = scene(name, cid)
    return s, U.decode_submit(s, s.records[0])


# ---------------------------------------------------------------- structure (no data)
def test_no_struct_has_gaps_and_sizes():
    for name, cls in G.STRUCTS.items():
        assert not cls.ALLOW_GAPS, name
    assert G.STRUCTS['UserBlock'].SIZE == 0x9d0 and G.STRUCTS['SubmitHeader'].SIZE == 0xc8
    assert G.STRUCTS['TrailerEntry'].SIZE == 24 and G.STRUCTS['TrailerHeader'].SIZE == 16


def test_generated_files_not_stale(tmp_path):
    py, h = tmp_path / 'o.py', tmp_path / 'o.h'
    subprocess.check_call([sys.executable, os.path.join(ROOT, 'genpack.py'), os.path.join(ROOT, 'agx3_user.xml'), '--py', str(py), '--h', str(h)],
                          stdout=subprocess.DEVNULL)
    gen = os.path.join(ROOT, 'gen')
    body = lambda p: open(p).read().splitlines()[1:]          # the first line names the input file
    assert body(py) == body(os.path.join(gen, 'agx3_user_pack.py')), 'gen/agx3_user_pack.py is stale: rerun genpack.py'
    assert body(h) == body(os.path.join(gen, 'agx3_user_pack.h')), 'gen/agx3_user_pack.h is stale: rerun genpack.py'


def test_status_bit_totals_partition_the_user_block():
    tot = {}
    for f in G.UserBlock.fields():
        n = f['size'] * (f['count'] or 1)
        k = 'zero' if f['name'].startswith('zero_') else f['status']
        if f['kind'] == 'struct':
            continue
        tot[k] = tot.get(k, 0) + n
    tot['P'] += 8 * 64     # sample_pos: 8 nested SamplePos of 64 bits
    assert sum(tot.values()) == 0x9d0 * 8, tot


def test_names_are_unique_and_unknowns_are_marked():
    for cls in G.STRUCTS.values():
        names = [f['name'] for f in cls.fields()]
        assert len(names) == len(set(names)), cls.NAME
        for f in cls.fields():
            if f['name'].startswith(('unk_', 'zero_')):
                assert f['status'] == 'U', (cls.NAME, f['name'])


def test_synthetic_round_trip_and_dict():
    ub = G.UserBlock(stream_va=G.Sym('L0', 0), sample_count=4, render_width=50, render_height=37, z_format='D16', depth_clear_value=0xffff)
    b, rel = ub.pack_ex({'L0': 0x18000})
    assert struct.unpack_from('<Q', b, 0)[0] == 0x18000 and len(b) == 0x9d0
    assert rel[0].offset == 0 and rel[0].sym == G.Sym('L0', 0)
    back = G.UserBlock.unpack(b, lambda v: G.Sym('L0', v - 0x18000) if v == 0x18000 else None)
    assert back == ub
    assert G.UserBlock.from_dict(json.loads(json.dumps(back.to_dict()))) == ub
    assert back.pack({'L0': 0x18000}) == b


# ---------------------------------------------------------------- corpus round trip
@needs_data
@pytest.mark.parametrize('d', scene_params())
def test_round_trip_every_record(d):
    s = load(d)
    amap = U.scene_addr_map(s)
    for r in s.records:
        raw = struct.pack('<II', 0x10000, r.S) + r.header + r.user + r.trailer
        sb = U.decode_submit(s, r)
        enc = U.encode_submit(sb, amap)
        assert enc.data == raw, 'command bytes differ'
        # without the symbols (plain VAs) the bytes are the same
        assert U.encode_submit(U.decode_raw(raw[:U.HDR_SIZE], r.user, r.trailer, None)).data == raw
        # every relocation site decodes to the VA it records
        for site in enc.sites:
            if site.form == 'va64':
                assert struct.unpack_from('<Q', raw, site.offset)[0] == site.va
        # dict round trip (JSON-able)
        d2 = json.loads(json.dumps(sb.to_dict()))
        assert U.Submit.from_dict(d2) == sb
        assert U.encode_submit(U.Submit.from_dict(d2), amap).data == raw


@needs_data
def test_zero_fields_are_zero_corpus_wide():
    n = 0
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            sb = U.decode_submit(s, r)
            for obj in [sb.header, sb.user, sb.trailer_header] + sb.entries:
                for f in type(obj).fields():
                    if f['name'].startswith('zero_'):
                        v = getattr(obj, f['name'])
                        vals = v if f['count'] is not None else [v]
                        assert all(x == 0 for x in vals), (s.name, type(obj).NAME, f['name'], v)
                        n += 1
    assert n > 0


@needs_data
def test_header_relations():
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            sb = U.decode_submit(s, r)
            assert sb.header.magic == 0x10000 and sb.header.cmd_size == r.S
            assert sb.header.user_block_size == 0x9d0
            assert sb.header.trailer_bytes == 24 * sb.trailer_header.count
            assert r.S == 8 + 0xc0 + 0x9d0 + 16 + 24 * sb.trailer_header.count


# ---------------------------------------------------------------- spot checks against documented facts
def f32(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


@needs_data
def test_r2_t0_basics():
    s, b = sub('r2_t0')
    u = b.user
    assert (u.render_width, u.render_height) == (64, 64)
    assert (u.target_width, u.target_height) == (64, 64)
    assert (u.tile_width, u.tile_height) == (32, 32)
    assert u.sample_count == 1 and u.layer_count == 1
    assert u.stream_va == G.Sym('L0', 0)
    assert b.trailer_header.count == 1
    assert (b.entries[0].share_pct, b.entries[0].size_128b, b.entries[0].unk_flag_24) == (0x64, 128, True) and b.entries[0].va == G.Sym('RT0', 0)    # size in 128-byte units, share in percent (rewritten: it asserted a 'format code')
    assert u.eot_a_va == G.Sym('D3', 0x400) or u.eot_a_va.role == 'D3'
    assert u.scissor_array_va.role == 'D4' and u.depth_bias_array_va.role == 'D10'
    assert u.process_tiles is True


@needs_data
@pytest.mark.parametrize('name,n,pos,tile,mode', [
    ('r_ms2', 2, [(12, 12), (4, 4)], (32, 32), 0x20000),
    ('r_ms4', 4, [(6, 2), (14, 6), (2, 10), (10, 14)], (32, 16), 0x40000),
    ('r_ms8', 8, [(9, 5), (7, 11)], (16, 16), 0x40000)])
def test_msaa(name, n, pos, tile, mode):
    s, b = sub(name)
    u = b.user
    assert u.sample_count == n
    got = [(p.x, p.y) for p in u.sample_pos[:len(pos)]]
    assert got == pos
    assert all((p.x, p.y) == (0, 0) for p in u.sample_pos[n:])
    assert (u.tile_width, u.tile_height) == tile
    assert u.msaa_mode == mode
    assert b.trailer_header.count == 2 and b.entries[1].slot_id == 0x16 and b.entries[1].size_128b == 0x80 * n    # the MSAA entry is n times the 64x64 rgba8 surface in 128-byte units


def zls_word(u):
    """the ZLS control word rebuilt from the named bits"""
    w = 0
    for bit, nm in ((0, 'zls_no_colour_with_depth'), (2, 'unk_3c8_b2'), (4, 'unk_3c8_b4'), (6, 'z_tag_plane'), (8, 's_tag_plane'),
                    (18, 's_store'), (19, 'z_store')):
        w |= int(getattr(u, nm)) << bit
    zf = u.z_format
    w |= (zf if isinstance(zf, int) else G.ENUMS['ZlsFormat'][zf]) << 25
    return w


@needs_data
def test_depth_d32():
    s, b = sub('r_dep_d32')
    u = b.user
    assert struct.unpack_from('<I', s.records[0].user, 0x3c8)[0] == 0x00080044 == zls_word(u)
    assert (u.unk_3c8_b2, u.z_tag_plane, u.z_store) == (True, True, True)
    assert not (u.unk_3c8_b4 or u.s_tag_plane or u.s_store or u.zls_no_colour_with_depth)
    assert u.z_format == 'D32F'
    assert f32(u.depth_clear_value) == 1.0
    assert (u.zls_width_m1, u.zls_height_m1) == (63, 63)
    for data, tag in ((u.depth_load_va, u.depth_load_tag_va), (u.depth_store_va, u.depth_store_tag_va), (u.depth_copy_va, u.depth_copy_tag_va)):
        assert data.role == tag.role and tag.offset == data.offset + 0x4000
    assert u.zls_pass_654 == 2      # a depth store happens (rewritten: it asserted an attachment count)
    assert b.entries[0].share_pct == 0x32


@needs_data
def test_depth_d16():
    s, b = sub('r_dep_d16')
    u = b.user
    assert struct.unpack_from('<I', s.records[0].user, 0x3c8)[0] == 0x04080044 == zls_word(u)
    assert u.z_format == 'D16' and G.ENUMS['ZlsFormat']['D16'] == 2
    assert u.depth_clear_value == 0xffff
    assert u.depth_load_tag_va.offset == u.depth_load_va.offset + 0x2000
    assert b.entries[0].share_pct == 0x21


@needs_data
def test_depth_d32s8_and_stencil_s8():
    s, b = sub('r_dep_d32s8')
    u = b.user
    assert struct.unpack_from('<I', s.records[0].user, 0x3c8)[0] == 0x00080154 == zls_word(u)
    assert u.unk_3c8_b4 and u.s_tag_plane and u.pass_flag_7dc == 1
    assert u.stencil_load_va.offset == u.depth_load_va.offset + 0x8000 and u.stencil_load_tag_va.offset == u.stencil_load_va.offset + 0x1000
    s, b = sub('r_dep_s8')
    u = b.user
    assert struct.unpack_from('<I', s.records[0].user, 0x3c8)[0] == 0x110 == zls_word(u)
    assert u.zls_pass_654 == 1      # draws, no ZLS store (S8 DontCare)
    assert u.stencil_load_tag_va.offset == u.stencil_load_va.offset + 64 * 64
    assert b.entries[0].share_pct == 0x14 and b.entries[0].size_128b == 0x20


@needs_data
@pytest.mark.parametrize('name', ['r2_clrs_D_S', 'r2_clrs_L_S'])
def test_stencil_clear_value(name):
    s, b = sub(name, '3')
    assert b.user.stencil_clear_value == 0x55
    assert b.user.flag_63c_b8 is True


@needs_data
def test_mrt4_trailer_has_four_targets():
    s, b = sub('r_mrt4')
    assert b.trailer_header.count == 4 and len(b.entries) == 4
    assert [e.share_pct for e in b.entries] == [0x19] * 4 and [e.size_128b for e in b.entries] == [128] * 4
    assert sorted(e.slot_id for e in b.entries) == [21, 22, 23, 24]


@needs_data
def test_size_words_follow_the_target():
    for name, w, h in (('r2_clrsz_64x64', 64, 64), ('r2_clrsz_1000x600', 1000, 600), ('r2_clrsz_257x257', 257, 257)):
        s, b = sub(name)
        u = b.user
        assert (u.render_width, u.render_height, u.target_width, u.target_height) == (w, h, w, h)


@needs_data
def test_addresses_are_symbols():
    s, b = sub('r2_t0')
    for nm in ('stream_va', 'ctxsw_state_va', 'ctxsw_second_va', 'ctxsw_base_va', 'eot_a_va', 'eot_b_va', 'scissor_array_va', 'depth_bias_array_va',
               'd5_fragment_data_va', 'background_args_va'):
        assert isinstance(getattr(b.user, nm), G.Sym), nm


def test_cli_dump_skips_zero_fields(capsys):
    d = os.path.join(scenecache.ROOTS['3'], 'r2_t0')
    if not os.path.isdir(d):
        pytest.skip('capture absent')
    assert U.main([d]) == 0
    out = capsys.readouterr().out
    assert 'stream_va' in out and 'L0+0x0' in out and 'zero_' not in out

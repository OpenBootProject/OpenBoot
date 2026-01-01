# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""blobpack: the program pack (format BLOBPACK.md).  Needs the generated s3 batch (python3 -m tools.agxgen.s3 build --out ./scratch/agxgen/s3); skipped otherwise."""
import json
import os
import struct
import sys
import zlib

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))
sys.path.insert(0, HERE)
from tools.agx3c.asm import blackbox as BB  # noqa: E402
from tools.agxgen import blobpack, bscene, layout as L, pack as P  # noqa: E402

S3 = './scratch/agxgen/s3'
ok_bb, why_bb = BB.available()
pytestmark = pytest.mark.skipif(not (os.path.exists(os.path.join(S3, 'packs')) and ok_bb), reason='the s3 batch (with packs) is not generated, or the black box is unavailable')
SETS = ['s3_two_tris_own', 's3_idx16_own', 's3_depth_a_own', 's3_tex_own', 's3_idx16_ctl', 's3_depth_b_ctl']


@pytest.fixture(autouse=True, scope='module')
def _registry_restored():
    from tools.agxgen.refrast import shaders as RS
    saved = {n: dict(e) for n, e in RS.REGISTRY.items()}
    yield
    RS.REGISTRY.clear()
    RS.REGISTRY.update(saved)


@pytest.fixture(scope='module')
def table():
    return bscene.ShaderTable.load(S3)


def scene(name):
    return json.load(open(os.path.join(S3, name + '.scene.json')))


def pack_of(name):
    with open(os.path.join(S3, 'packs', name + '.pack'), 'rb') as f:
        return f.read()


@pytest.mark.parametrize('name', SETS)
def test_building_through_the_pack_is_the_set_byte_for_byte(name, table):
    got = blobpack.build_rpl(scene(name), table, os.path.join(S3, 'packs', name + '.pack'))
    assert got == open(os.path.join(S3, name + '.rpl'), 'rb').read()


@pytest.mark.parametrize('name', SETS)
def test_header_sections_and_key(name, table):
    data = pack_of(name)
    pk = blobpack.Pack(data)
    magic, version, hsize, size, crc, nsec = struct.unpack_from('<8sIIIII', data, 0)
    assert magic == b'AGXBPACK' and version == 1 and hsize == 0x50 and size == len(data) and crc == zlib.crc32(data[0x18:]) and nsec == 8
    key = json.loads(pk.key)
    assert pk.key == json.dumps(key, sort_keys=True, separators=(',', ':'))
    assert key['format'] == 'agxgen-blobpack-key' and key['samples'] == 1 and key['launches'] == 1
    sd = scene(name)
    assert key['texture'] == (sd['texture'] is not None) and key['indexed'] == (sd['index_buffer'] is not None) and (key['depth'] is not None) == (sd['target']['depth'] is not None)
    assert pk.key == blobpack.pack_key(sd, table, key['donor'], pk.inline_end)
    assert key['donor'] == table[sd['pipeline']['vs']]['donor'] and pk.inline_end == key['inline_end']
    # every section 16-byte aligned, inside the file
    tab = struct.unpack_from('<I', data, 0x1c)[0]
    for i in range(8):
        sid, off, sz, cnt = struct.unpack_from('<4I', data, tab + 16 * i)
        assert off % 16 == 0 and off + sz <= len(data) and 1 <= sid <= 8


def test_items_are_the_builders_and_complete(table):
    pk = blobpack.Pack(pack_of('s3_tex_own'))
    locs = [it['local'] for it in pk.items]
    assert len(locs) == len(set(locs))
    for need in ('template.va0', 'device.heap_%s' % '', 'device.usc_prefix', 'device.etab_prefix', 'pipeline0.vs_esl', 'pipeline0.fs_esl', 'pass_program.eot_a', 'pass_program.background_args'):
        if need == 'device.heap_':
            assert any(l.startswith('device.heap_') for l in locs)
        else:
            assert need in locs
    fam = {it['family'] for it in pk.items}
    assert {'heap', 'prefix_usc', 'prefix_etab', 'code', 'const', 'esl', 'va0', 'ctable'} <= fam
    assert not any(s['role'].startswith('GAP') for s in pk.sites)
    assert pk.pipes[0]['fragment_record']['words'] and len(pk.pipes[0]['fragment_record']['words']) == 7
    assert set(pk.props) == {'uma3d', 'uma_ta', 'f838', 'bgword', 'pbgword'}


def test_bundle_items_keep_their_identity(table):
    """the reader rebuilds every item with the stored content name: payload, sites and store holes round-trip"""
    pk = blobpack.Pack(pack_of('s3_depth_a_own'))
    bun = pk.bundle()
    for it in pk.items:
        assert bun.items[it['local']].name == it['name']


def test_corruption_is_refused():
    data = bytearray(pack_of('s3_idx16_own'))
    bad = bytearray(data)
    bad[len(bad) // 2] ^= 1
    with pytest.raises(blobpack.PackError):
        blobpack.Pack(bytes(bad))
    bad = bytearray(data)
    bad[0] = ord('X')
    with pytest.raises(blobpack.PackError):
        blobpack.Pack(bytes(bad))
    bad = bytearray(data)
    struct.pack_into('<I', bad, 8, 2)
    struct.pack_into('<I', bad, 0x14, zlib.crc32(bytes(bad[0x18:])))
    with pytest.raises(blobpack.PackError):
        blobpack.Pack(bytes(bad))
    with pytest.raises(blobpack.PackError):
        blobpack.Pack(bytes(data[:-16]))


def test_packs_of_one_class_are_equal_apart_from_the_donor_name():
    """depth_a and depth_b differ only in vertex data: the class pack is the same (own, and control)"""
    for side in ('own', 'ctl'):
        a, b = blobpack.Pack(pack_of('s3_depth_a_%s' % side)), blobpack.Pack(pack_of('s3_depth_b_%s' % side))
        assert a.key == b.key and a.inline_end == b.inline_end
        assert [(i['local'], i['name'], i['payload']) for i in a.items] == [(i['local'], i['name'], i['payload']) for i in b.items]
        assert a.sites == b.sites and a.pipes == b.pipes and a.props == b.props
    own, ctl = blobpack.Pack(pack_of('s3_depth_a_own')), blobpack.Pack(pack_of('s3_depth_a_ctl'))
    assert own.key != ctl.key                                  # the program identity is in the key


@pytest.mark.parametrize('name', ['s3_idx16_own', 's3_tex_own', 's3_depth_a_ctl', 's3_two_tris_own'])
def test_place_reproduces_the_bytes_the_builder_puts_into_the_pools(name, table):
    """blobpack.place(item) with the layout of the built pass == the bytes of the pool image, outside the ranges the builder writes itself (holes)"""
    sd = scene(name)
    pk = blobpack.Pack(pack_of(name))
    r = bscene.build(sd, table)
    built = r.built
    img = P.pool_image(built)
    am = built.addr_map()
    role_va = {}
    for s in pk.sites:
        t = L.store_role(s['role'])
        if t in am:
            role_va[s['role']] = am[t]
    record_va = {}
    multi = {}
    for it in pk.items:
        lr, off = built.item_places[it['local']]
        multi[it['name']] = multi.get(it['name'], 0) + 1
        record_va[it['name']] = am[lr] + off
    checked = 0
    for it in pk.items:
        lr, off = built.item_places[it['local']]
        exp = bytes(img.pools[lr][off:off + it['length']])
        got = blobpack.place(pk, it, role_va, record_va)
        mask = set()
        for h in pk.item_holes(it):
            mask |= set(range(h['offset'], h['offset'] + h['length']))
        diff = [i for i in range(len(exp)) if exp[i] != got[i] and i not in mask]
        assert not diff, (it['local'], diff[:8])
        checked += 1
    assert checked == len(pk.items)
    assert any(h['kind'] == 'va0.entry_record' for h in pk.holes) and (name != 's3_tex_own' or any(h['kind'] == 'sampler_record' for h in pk.holes))


def test_build_scene_cli_through_the_pack(tmp_path):
    from tools.agxgen import __main__ as M
    out = str(tmp_path / 'p.rpl')
    assert M.main(['build-scene', os.path.join(S3, 's3_tex_own.scene.json'), out, '--pack', os.path.join(S3, 'packs', 's3_tex_own.pack')]) == 0
    assert open(out, 'rb').read() == open(os.path.join(S3, 's3_tex_own.rpl'), 'rb').read()


@pytest.mark.skipif(not os.path.exists('./scratch/agxgen/s2/s2_r5_mrt_own.rpl'), reason='the s2 sets are not generated')
@pytest.mark.parametrize('name', ['s2_r6_both_own', 's2_r5_mrt_own'])
def test_packs_of_the_plain_and_the_four_target_class(name, table):
    pk = blobpack.Pack(pack_of(name))
    key = json.loads(pk.key)
    assert len(key['targets']) == (4 if 'mrt' in name else 1)
    assert blobpack.build_rpl(scene(name), table, os.path.join(S3, 'packs', name + '.pack')) == open('./scratch/agxgen/s2/%s.rpl' % name, 'rb').read()

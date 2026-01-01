# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""blob store tests (blobstore.py, BLOBS.md).

  (a) every corpus-3 scene: placing every item at the capture's own addresses reproduces the captured bytes exactly
  (b) placing at shifted addresses (every role by a distinct 64 KiB multiple; USC heap and VA 0 fixed): container.GET reads the shifted targets back;
      every site target resolves to a known role (inside its allocation) and every linked record exists
  (c) site census against the 130 hardware-proven containers (replay12 / 13 / 14): esl / shdr / jmp sites inside the items equal the container's
  (d) the sharing statistics table is a snapshot (tests/data/blobstore_stats.txt; regenerate: AGXGEN_UPDATE_SNAPSHOT=1 pytest tests/test_blobstore.py -k snapshot)
Scene tests skip when ./scratch/src is absent.  The manifests under blobs/ are committed; the payloads live in ./scratch/agxgen/blobs (outside git).
"""
import os
import sys
import pytest
import blobstore
import container
import scenecache
from corpus import needs_data, corpus_scenes

HERE = os.path.dirname(os.path.abspath(__file__))
SNAPSHOT = os.path.join(HERE, 'data', 'blobstore_stats.txt')
have_manifests = os.path.exists(os.path.join(blobstore.MANIFEST_DIR, 'items.json'))
needs_manifests = pytest.mark.skipif(not have_manifests, reason='blobs/items.json absent (python3 -m tools.agxgen.blobstore extract-all)')


def shifted_map(bun):
    m, k = {}, 1
    for role in sorted(bun.roles):
        gpu = bun.addr_map[role]
        if role in ('USC', 'VA0'):
            m[role] = gpu
        else:
            m[role] = gpu + 0x10000 * k
            k += 1
    return m


def _bundle(path):
    scene = scenecache.load(path)
    if not scene.records:
        pytest.skip('no render record')
    return scene, blobstore.extract(scene)


@needs_data
@pytest.mark.parametrize('path', corpus_scenes())
def test_place_at_capture_and_shifted(path):
    scene, bun = _bundle(path)
    assert bun.items, 'no items'
    names = {it.name for it in bun.items.values()}
    # roles: unique canonical names, one VA each
    assert len(set(bun.addr_map)) == len(bun.addr_map)
    for local, it in bun.items.items():
        # (a) the capture's own addresses reproduce the captured bytes
        want = scene.read(bun.addr_map[it.role] + it.offset, it.length)
        assert want is not None and len(want) == it.length, local
        got = blobstore.place(it, bun.addr_map, bun.params.get(local))
        assert got == want, '%s: placed bytes differ from the capture' % local
        # (b) shifted
        m = shifted_map(bun)
        placed = blobstore.place(it, m, bun.params.get(local))
        for s in it.sites:
            assert s.role in bun.roles, '%s +0x%x: unknown role %s' % (local, s.offset, s.role)
            assert 0 <= s.target < bun.roles[s.role]['size'], '%s +0x%x: target 0x%x outside %s' % (local, s.offset, s.target, s.role)
            if s.item is not None:
                assert s.item in names and s.item_off >= 0
            assert container.GET[blobstore.FORM_KIND[s.kind]](placed, s.offset) == m[s.role] + s.target, '%s +0x%x %s' % (local, s.offset, s.kind)
        # sites are the only bytes that move (holes aside)
        moved = {i for s in it.sites for i in range(s.offset, s.offset + container.SITE_WIDTH[blobstore.FORM_KIND[s.kind]])}
        assert all(a == b for i, (a, b) in enumerate(zip(got, placed)) if i not in moved), '%s: bytes outside the sites changed' % local


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_mrt4', 'r2_clr_C_S', 'r3_rt_frag', 'r2_t_2pso_same', 'r2_clrfmt_rgba16f'])
def test_store_roundtrip(name, tmp_path):
    path = os.path.join(scenecache.ROOTS['3'], name)
    if not os.path.isdir(path):
        pytest.skip('scene absent')
    scene, bun = _bundle(path)
    st = blobstore.Store(str(tmp_path / 'payload'), str(tmp_path / 'manifest'))
    st.add(bun)
    st.write_manifests()
    st2 = blobstore.Store(str(tmp_path / 'payload'), str(tmp_path / 'manifest')).load()
    b2 = st2.bundle(name)
    assert sorted(b2.items) == sorted(bun.items)
    for local, it in bun.items.items():
        o = b2.items[local]
        assert o.payload == it.payload and o.name == it.name
        assert blobstore.place(o, b2.addr_map, b2.params.get(local)) == blobstore.place(it, bun.addr_map, bun.params.get(local))
    # a second add of the same scene stores nothing new
    n = len(os.listdir(str(tmp_path / 'payload')))
    st.add(bun)
    assert len(os.listdir(str(tmp_path / 'payload'))) == n == len({it.sha256 for it in bun.items.values()})


@needs_data
def test_extract_is_deterministic():
    path = os.path.join(scenecache.ROOTS['3'], 'r2_f_bary')
    if not os.path.isdir(path):
        pytest.skip('scene absent')
    scene = scenecache.load(path)
    a, b = blobstore.extract(scene), blobstore.extract(scene)
    assert [(l, it.name) for l, it in a.items.items()] == [(l, it.name) for l, it in b.items.items()]
    assert a.to_dict() == b.to_dict()


def _sets():
    return [pytest.param(name, rpl, src, id=name) for name, rpl, src in blobstore.list_sets()]


@needs_data
@pytest.mark.parametrize('name,rpl,src', _sets())
def test_site_census_against_containers(name, rpl, src):
    if not src or not os.path.isdir(src):
        pytest.skip('source scene %s absent' % src)
    scene = scenecache.load(src)
    if not scene.records:
        pytest.skip('no render record')
    bun = blobstore.extract(scene)
    c = container.Container.read(rpl)
    ncomp, only_c, only_m, notin = blobstore.census(bun, c)
    assert ncomp > 0
    assert not only_c, 'sites the container lists inside an item and the item lacks: %s' % only_c[:5]
    assert not only_m, 'item sites (target inside a container segment) the container does not list: %s' % only_m[:5]


def test_census_set_list():
    if not os.path.isdir(blobstore.SET_DIRS[0]):
        pytest.skip('./scratch/src absent')
    assert len(blobstore.list_sets()) == 130


@needs_manifests
def test_stats_snapshot():
    text = blobstore.stats_text(blobstore.Store(manifest_dir=blobstore.MANIFEST_DIR).load())
    if os.environ.get('AGXGEN_UPDATE_SNAPSHOT'):
        with open(SNAPSHOT, 'w') as f:
            f.write(text)
    with open(SNAPSHOT) as f:
        want = f.read()
    assert text == want


@needs_manifests
def test_manifests_consistent():
    st = blobstore.Store(manifest_dir=blobstore.MANIFEST_DIR).load()
    assert len(st.scenes) == 271
    used = set()
    for sc, d in st.scenes.items():
        for local, v in d['items'].items():
            m = st.items[v['name']]
            assert sc in m['scenes'], (sc, local)
            assert m['length'] == v['length'] == v['length']
            used.add(v['name'])
        for pl in d['pipelines']:
            for part in ('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'cf_table', 'vs_const', 'fs_const'):
                if part in pl:
                    assert pl[part] in d['items']
    assert used == set(st.items)
    for name, m in st.items.items():
        assert name.startswith(m['family'] + '/')
        assert m['scenes'] == sorted(set(m['scenes']))
        for off, kind, role, target, item, item_off in m['sites']:
            assert kind in blobstore.FORM_KIND
            assert off + container.SITE_WIDTH[blobstore.FORM_KIND[kind]] <= m['length']
            assert (target is None) == (not blobstore.is_static(role) or item is not None)


@needs_manifests
def test_device_prefixes_are_one_item_but_one_scene():
    st = blobstore.Store(manifest_dir=blobstore.MANIFEST_DIR).load()
    for fam, length in (('prefix_usc', blobstore.USC_PREFIX), ('prefix_etab', blobstore.ETAB_PREFIX)):
        items = sorted((m for m in st.items.values() if m['family'] == fam), key=lambda m: -len(m['scenes']))
        assert items[0]['length'] == length and len(items[0]['scenes']) == 270
        assert len(items) == 2 and items[1]['scenes'] == ['r3_rt_frag']


def test_canonical_base():
    assert blobstore.canonical_base('USC') == 1 << 40 and blobstore.canonical_base('VA0') == 0
    b = blobstore.canonical_base('ESLF')
    assert 0x40000000000 <= b < 0x40000000000 + 1024 * 0x10000000 and b % 0x10000 == 0
    assert (b + 0x10000000) >> 4 < 1 << 40                      # fits the sh4 field

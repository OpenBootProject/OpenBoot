# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M5a: the corrected set gen_sz_256x256_tl64_r2 and the id stability of the set index"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import m5a, setindex as S   # noqa: E402

OLD = os.path.join(m5a.HANDED, 'gen_sz_256x256_tl64.rpl')
NEW = os.path.join(m5a.OUT, 'gen_sz_256x256_tl64_r2.rpl')


def test_corrected_list_names_old_and_new_with_a_reason():
    assert [(o, n) for o, n, b, w in m5a.CORRECTED] == [('gen_sz_256x256_tl64', 'gen_sz_256x256_tl64_r2'), ('gen_c_a10_many_tris_depth', 'gen_c_a10_many_tris_depth_r2'),
                                                        ('gen_c2_g03_strip_depth_two_draws_cull', 'gen_c2_g03_strip_depth_two_draws_cull_r2')]
    assert all(w for o, n, b, w in m5a.CORRECTED)
    sp = m5a.specs()['gen_sz_256x256_tl64_r2']
    assert (sp.w, sp.h, sp.variant, sp.scene) == (256, 256, 'tl64', 'sz_256x256_tl64_r2')


def test_the_batch_refuses_to_write_into_an_existing_batch_directory():
    with pytest.raises(SystemExit):
        m5a.main(['--out', m5a.HANDED])
    with pytest.raises(SystemExit):
        m5a.main(['--out', './scratch/agxgen/all'])


@pytest.mark.skipif(not (os.path.exists(OLD) and os.path.exists(NEW)), reason='sets absent')
def test_the_corrected_set_differs_from_the_old_one_in_the_region_clip_words_only():
    a, b = open(OLD, 'rb').read(), open(NEW, 'rb').read()
    assert len(a) == len(b)
    assert [i for i in range(len(a)) if a[i] != b[i]] == [0x25d4, 0x25d8]
    assert (a[0x25d4], b[0x25d4], a[0x25d8], b[0x25d8]) == (7, 1, 7, 1)
    for ext in ('exp', 'rgba', 'mask'):
        assert open(OLD[:-3] + ext, 'rb').read() == open(NEW[:-3] + ext, 'rb').read()


@pytest.mark.skipif(not os.path.exists(S.DEFAULT_PIN), reason='index absent')
def test_the_live_index_keeps_ids_139_to_319_and_appends_after():
    rows = S.read_tsv(S.DEFAULT_PIN)
    ids = {r['name']: int(r['id']) for r in rows}
    assert ids['gen_t0'] == 139 and ids['gen_geo1m'] == 319 and ids['gen_c2_h08_fspos_then_min_two_joins'] < 319
    assert (ids['gen_sz_256x256_tl64_r2'], ids['gen_c_a10_many_tris_depth_r2'], ids['gen_c2_g03_strip_depth_two_draws_cull_r2']) == (320, 321, 322)
    assert not {'gen_sz_256x256_tl64', 'gen_c_a10_many_tris_depth', 'gen_c2_g03_strip_depth_two_draws_cull'} & set(ids)
    assert len(ids) == 181 and sorted(ids.values())[:3] == [139, 140, 141] and max(ids.values()) == 332       # superseded rows are slots without an index line; m5b appended 323..330, m5c 331, m5d 332
    sup = {r['old']: r for r in S.read_tsv(os.path.join(os.path.dirname(S.DEFAULT_PIN), 'superseded.tsv'))}
    assert sup['gen_sz_256x256_tl64']['replaced_by'] == 'm5a/gen_sz_256x256_tl64_r2'


@pytest.mark.parametrize('old,new', [(os.path.join('./scratch/agxgen/m4', 'gen_c_a10_many_tris_depth'), os.path.join(m5a.OUT, 'gen_c_a10_many_tris_depth_r2')),
                                     (os.path.join('./scratch/agxgen/m4b', 'gen_c2_g03_strip_depth_two_draws_cull'), os.path.join(m5a.OUT, 'gen_c2_g03_strip_depth_two_draws_cull_r2'))])
@pytest.mark.skipif(not os.path.exists(os.path.join(m5a.OUT, 'gen_c_a10_many_tris_depth_r2.rpl')), reason='m5a sets absent')
def test_the_flag_corrected_combinations_differ_in_the_tile_background_flag_byte_only(old, new):
    """rules.tile_bg_program_flag (hardware fact): a pass with >= 5 primitives has the flag False; the handed-over file has True"""
    a, b = open(old + '.rpl', 'rb').read(), open(new + '.rpl', 'rb').read()
    assert len(a) == len(b) and [(i, a[i], b[i]) for i in range(len(a)) if a[i] != b[i]] == [(0xec0, 1, 0)]
    for ext in ('exp', 'rgba', 'mask', 'depth.bin', 'depth.mask'):
        assert open(old + '.' + ext, 'rb').read() == open(new + '.' + ext, 'rb').read(), ext

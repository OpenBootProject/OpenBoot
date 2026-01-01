# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s3 batch: the rung table and the geometry (no black box needed); the built sets are checked by test_bscene / test_blobpack."""
import copy
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))
sys.path.insert(0, HERE)
from tools.agxgen import blobstore, s3  # noqa: E402


def desc(scene):
    return json.load(open(os.path.join(blobstore.SCENES_DIR, scene + '.json')))


def floats(d, buf=0):
    b = d['resources']['buffers'][buf]
    return list(b['contents'][0]['f32'])


def test_ids_are_proposed_above_every_taken_id():
    ids = [i for r in s3.RUNGS for i in r.ids]
    assert ids == list(range(525, 525 + len(ids))) and len(ids) == 2 * len(s3.RUNGS)
    assert min(ids) > 524 and not any(500 <= i <= 524 or 6 <= i <= 402 for i in ids)


def test_rung_names():
    names = [n for r in s3.RUNGS for (n, side, k) in r.names()]
    assert names == ['s3_two_tris_ctl', 's3_two_tris_own', 's3_idx16_ctl', 's3_idx16_own', 's3_depth_a_ctl', 's3_depth_a_own', 's3_depth_b_ctl', 's3_depth_b_own', 's3_tex_ctl', 's3_tex_own']


def test_edits_do_not_touch_their_input_and_keep_the_buffer_layout():
    for key, scene, size in (('two_tris', 'r_vary', 288), ('idx16', 'r_idx16', 192), ('depth_a', 'r_dep_d32', 288), ('depth_b', 'r_dep_d32', 288), ('tex', 'r_tex_nearest', 288)):
        r = [x for x in s3.RUNGS if x.key == key][0]
        d0 = desc(scene)
        keep = copy.deepcopy(d0)
        d1 = r.edit(d0)
        assert d0 == keep
        assert d1['resources']['buffers'][0]['size'] == size == 4 * len(floats(d1))
        for i in range(0, len(floats(d1)), 12):                 # every vertex inside the viewport as stored (the controls draw it unscaled)
            assert all(abs(x) <= 0.95 for x in floats(d1)[i:i + 2])


def test_two_triangles_overlap_and_differ():
    d = s3.edit_two_tris(desc('r_vary'))
    assert [(x['first_vertex'], x['vertex_count']) for x in d['draws']] == [(0, 3), (3, 3)]
    f = floats(d)
    a, b = f[:36], f[36:]
    assert a != b and {tuple(a[i + 4:i + 8]) for i in range(0, 36, 12)} != {tuple(b[i + 4:i + 8]) for i in range(0, 36, 12)}


def test_depth_variants_are_the_same_triangles_in_the_other_order():
    a, b = floats(s3.edit_depth_a(desc('r_dep_d32'))), floats(s3.edit_depth_b(desc('r_dep_d32')))
    assert a[:36] == b[36:] and a[36:] == b[:36] and a[:36] != a[36:]
    assert a[2] > a[38]                                         # draw 0 of variant a is the far triangle (larger z), less test: the near one wins


def test_index_data_is_a_shuffled_quad():
    d = s3.edit_idx16(desc('r_idx16'))
    idx = d['resources']['buffers'][1]['contents'][0]['u16']
    assert idx == [0, 2, 1, 0, 1, 3] and sorted(set(idx)) == [0, 1, 2, 3]


def test_mrt4_is_not_duplicated():
    assert '374' in s3.MRT_NOTE and '377' in s3.MRT_NOTE and not any('mrt' in r.key for r in s3.RUNGS)

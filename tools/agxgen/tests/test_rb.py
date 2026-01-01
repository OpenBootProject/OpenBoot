# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rb.py: replay sets of the render-speed benchmark captures (scenes5)"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import rb   # noqa: E402

have_cap = os.path.isdir(os.path.join(rb.CAPS, 'rb_geo_1m_256')) and os.path.isdir(os.path.join(rb.TRUNK, 'tools', 'agxtri'))
needs_cap = pytest.mark.skipif(not have_cap, reason='scenes5 capture or the trunk worktree absent')

TABLE = """### warm

| scene | rc | repeats 1..8 GPU ms | min | median (all 8) | steady median (2..8) |
|---|---|---|---|---|---|
| rb_fill_4k_ov16 | 0 | 5.004 5.623 2.573 0.749 1.221 0.747 0.753 0.748 | 0.747 | 0.987 | 0.753 |

### cold (2 s gap)

| scene | rc | repeats 1..8 GPU ms | min | median (all 8) | steady median (2..8) |
|---|---|---|---|---|---|
| rb_fill_4k_ov16 | 0 | 3.489 3.493 3.493 3.492 3.489 3.496 3.485 3.487 | 3.485 | 3.490 | 3.492 |
"""


def test_the_timing_tables_parse_into_warm_and_cold_rows():
    r = rb.parse_results(TABLE)
    assert r['warm']['rb_fill_4k_ov16'] == dict(reps=[5.004, 5.623, 2.573, 0.749, 1.221, 0.747, 0.753, 0.748], min=0.747, median=0.987, steady=0.753)
    assert r['cold']['rb_fill_4k_ov16']['median'] == 3.49 and len(r['cold']['rb_fill_4k_ov16']['reps']) == 8


@pytest.mark.skipif(not os.path.exists(rb.RESULTS), reason='RESULTS.md absent')
def test_the_real_results_file_has_all_twelve_scenes_in_both_series():
    r = rb.parse_results(open(rb.RESULTS).read())
    assert set(r) == {'warm', 'cold'} and set(r['warm']) == set(rb.ALL) == set(r['cold'])
    assert r['warm']['rb_geo_1m_1080p']['steady'] == 3.645 and r['cold']['rb_geo_1m_1080p']['median'] == 12.298


def test_scene_lists_are_the_five_priority_scenes_then_the_other_seven():
    assert len(rb.PRIORITY) == 5 and len(rb.OTHERS) == 7 and len(set(rb.ALL)) == 12
    assert rb.PRIORITY[0] == 'rb_fill_4k_ov16' and 'rb_geo_1m_1080p' in rb.PRIORITY


def test_overlap_detection_and_arena_windows():
    assert rb.overlaps([(0x10000, 0x8000), (0x20000, 0x8000)]) == []
    assert rb.overlaps([(0x10000, 0x20000), (0x20000, 0x8000)]) == [((0x10000, 0x20000), (0x20000, 0x8000))]
    assert rb.arena_status([(0x0, 0x10000), (1 << 40, 0x10000)])[0]
    ok, why = rb.arena_status([(1 << 40, 0x600000)])
    assert not ok and 'own buffer' in why
    assert not rb.arena_status([(0x10000000000 + 0xa80000, 0x8000)])[0]


def test_a_missing_capture_is_refused_not_guessed(tmp_path):
    if not os.path.isdir(os.path.join(rb.TRUNK, 'tools', 'agxtri')):
        pytest.skip('trunk worktree absent')
    with pytest.raises(rb.Refuse):
        rb.build('rb_no_such_scene', str(tmp_path))


@pytest.fixture(scope='module')
def small(tmp_path_factory):
    out = tmp_path_factory.mktemp('rb_small')
    host = out / 'host'
    info = rb.build('rb_geo_1m_256', str(out), str(host))
    return str(out), str(host), info


@needs_cap
def test_the_smallest_scene_builds_and_every_offline_check_passes(small):
    out, host, info = small
    assert info['target']['w'] == info['target']['h'] == 256 and info['target']['fmt'] == 70 and info['ntargets'] == 1
    r = rb.check('rb_geo_1m_256', out, host)
    assert r['problems'] == []
    assert r['container']['roundtrip'] and r['container']['crc'] and r['container']['dangling'] == 0 and r['container']['overlaps'] == []
    assert r['expected']['targets'][0]['table_equal'] and r['expected']['targets'][0]['tags_equal']
    assert r['picture'] == (65536, 0) and r['shifted'][0]
    names = sorted(os.listdir(out))
    assert {'rb_geo_1m_256.rpl', 'rb_geo_1m_256.crc', 'rb_geo_1m_256.exp', 'rb_geo_1m_256.txt', 'rb_geo_1m_256.json'} <= set(names)
    assert open(os.path.join(out, 'rb_geo_1m_256.exp'), 'rb').read(8) == b'AGXEXP03'


@needs_cap
def test_a_flipped_container_byte_is_found(small, tmp_path):
    out, host, info = small
    for ext in ('rpl', 'crc', 'exp', 'json'):
        open(tmp_path / ('rb_geo_1m_256.' + ext), 'wb').write(open(os.path.join(out, 'rb_geo_1m_256.' + ext), 'rb').read())
    b = bytearray(open(tmp_path / 'rb_geo_1m_256.rpl', 'rb').read())
    b[-1] ^= 1
    open(tmp_path / 'rb_geo_1m_256.rpl', 'wb').write(bytes(b))
    r = rb.check_container(str(tmp_path / 'rb_geo_1m_256.rpl'))
    assert not r['crc'] and any('.crc' in p for p in r['problems'])


@needs_cap
def test_a_wrong_checksum_table_or_post_image_is_found(small, tmp_path):
    out, host, info = small
    exp = os.path.join(out, 'rb_geo_1m_256.exp')
    post = bytearray(open(os.path.join(host, 'rb_geo_1m_256.post'), 'rb').read())
    segs = rb.check_container(os.path.join(out, 'rb_geo_1m_256.rpl'))['segs']
    assert rb.check_expected(exp, segs, bytes(post))['problems'] == []
    tag = rb.shared()['E3'].parse_exp3(open(exp, 'rb').read())[0]['tag_pos']
    post[tag + 8] ^= 0xff
    r = rb.check_expected(exp, segs, bytes(post))
    assert any('differ' in p for p in r['problems'])
    b = bytearray(open(exp, 'rb').read())
    b[0x100] ^= 1
    open(tmp_path / 'bad.exp', 'wb').write(bytes(b))
    assert rb.check_expected(str(tmp_path / 'bad.exp'), segs)['problems']


@needs_cap
def test_limits_name_the_arena_and_the_pool(small):
    out, host, info = small
    r = rb.check('rb_geo_1m_256', out, host, with_picture=False, with_shifted=False)
    rows = dict((k.split(' (')[0], (v, w)) for k, v, w in r['limits'])
    assert rows['AGX_RPLF_MAX 0x100000'][1] == 'ok'
    assert any('EL2 GPU pool' in k for k in (x[0] for x in r['limits']))


@needs_cap
def test_the_depth_only_prepass_builds_with_an_informational_picture_mismatch(tmp_path):
    out, host = str(tmp_path), str(tmp_path / 'host')
    info = rb.build('rb_dpre_a_1080p', out, host)
    assert info['target']['fmt'] == 252 and (info['target']['w'], info['target']['h']) == (1920, 1080) and info['ntargets'] == 1
    r = rb.check('rb_dpre_a_1080p', out, host, with_shifted=False)
    assert r['problems'] == [] and r['picture'][1] == 274 and '274 of 2073600' in r['picture_note']


@needs_cap
def test_the_shading_pass_over_a_prepass_image_is_refused_by_the_expectation_format(tmp_path):
    with pytest.raises(rb.Refuse) as e:
        rb.build('rb_dpre_b_1080p', str(tmp_path))
    assert 'AGXEXP03' in str(e.value) and 'flags 1' in str(e.value)

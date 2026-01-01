# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1 batch builder: control / own pairs (hand-written fallbacks and a fake compiler delivery), cross verdicts, provenance, the pinned spike files."""
import hashlib
import json
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))

from tools.agxgen import blobstore, s1, s1b  # noqa: E402

need_store = pytest.mark.skipif(not os.path.isdir(blobstore.PAYLOAD_DIR), reason='blob store payloads absent')
SPIKE_DIR = './scratch/agxgen/s1'


def _bb():
    from tools.agx3c.asm import blackbox as BB
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)


@pytest.fixture(scope='module')
def batch(tmp_path_factory):
    _bb()
    if not os.path.isdir(blobstore.PAYLOAD_DIR):
        pytest.skip('blob store payloads absent')
    d = tmp_path_factory.mktemp('s1b')
    return s1b.run(str(d / 'no-products'), None, str(d / 'scratch'), only={'r2_vary', 'r5_depth'})   # no products: hand-written fallbacks


@need_store
def test_pairs_built_with_hand_written_fallbacks_when_no_compiler_product(batch):
    names = [(c.name, o.name) for c, o in batch['pairs']]
    assert names == [('s1_r2_vary_ctl', 's1_r2_vary_own'), ('s1_r5_depth_ctl', 's1_r5_depth_own')]
    for c, o in batch['pairs']:
        assert c.origin[0] == 'capture' and o.origin[0] == 'hand-written'
        assert c.ctl_equals_plain                                   # control .rpl == the generator's plain build of the scene
        assert o.vs_ctl['same_length'] and 0 < o.vs_ctl['n'] <= 8   # only the slot fields of the two swizzled channels differ


@need_store
def test_self_verdicts_pass_cross_verdicts_fail_for_every_pair(batch):
    for c, o in batch['pairs']:
        assert c.verdict['status'] == o.verdict['status'] == 'PASS'
        assert o.cross and all(v[0] == 'FAIL' for v in o.cross.values())
        assert o.stats['discriminating'] >= 300                   # a stale shader is caught on hundreds of required pixels


@need_store
def test_expected_swizzle_picture_is_independent_of_the_evaluator(batch):
    """own picture = control picture with the channels permuted, on every exact-class pixel: checked without glslmini"""
    perms = {'s1_r2_vary_own': (2, 1, 0, 3), 's1_r5_depth_own': (2, 1, 0, 3)}
    for c, o in batch['pairs']:
        p = perms[o.name]
        mk = o.res.imgs['color0'].mask_bytes()
        bad = 0
        for i in range(len(mk)):
            if mk[i] & 3 == 0:
                a, b = c.res.rgba[4 * i:4 * i + 4], o.res.rgba[4 * i:4 * i + 4]
                if i and a == bytes([0x11, 0x22, 0x33, 0x44]):       # background (clear colour): not permuted
                    assert b == a
                    continue
                if tuple(a[j] for j in p) != tuple(b):
                    bad += 1
        assert bad == 0


@need_store
def test_provenance_is_stated_per_object(batch):
    c, o = batch['pairs'][0]
    kinds = {r[3] for r in o.origin_rows}
    assert {'capture', 'hand-written', 'derived'} <= kinds
    txt = open(os.path.join(os.path.dirname(os.path.abspath(o.res.files[0])), o.name + '.txt')).read()
    assert 'origin fs_code' in txt and 'hand-written' in txt and 'fragment program source' in txt


@need_store
def test_spike_files_on_disk_are_what_the_generator_produces_now(batch):
    if not os.path.exists(os.path.join(SPIKE_DIR, 's1_t0_const_own.rpl')):
        pytest.skip('spike files absent')
    d = batch['spike']['dir']
    for n in s1b.SPIKE:
        for ext in ('.rpl', '.crc', '.fs.rec.bin'):
            assert open(os.path.join(d, n + ext), 'rb').read() == open(os.path.join(SPIKE_DIR, n + ext), 'rb').read(), (n, ext)
    assert batch['spike']['own_origin'][0] == 'hand-written'


@need_store
def test_compiler_product_replaces_the_hand_written_listing_and_bigger_record_is_re_chained(tmp_path):
    """a fake delivery directory: a 0x40 bigger record for the tenops rung (S1b2 through the whole batch path) and an interface-mismatching product that is refused"""
    _bb()
    base = blobstore.Store().load()
    donor_name, rec = s1b.donor_record(base, 'r_bl_off')
    pre, main = s1.split_record(rec)
    code = tmp_path / 'code'
    code.mkdir()
    big = s1.code_record(main[:-4] + s1.NOP * 32 + main[-4:], pre)
    (code / 'float10.fs.rec.bin').write_bytes(big)
    frag = 'layout(location=0) in vec4 col;\nlayout(location=0) out vec4 c;\nvoid main() { c = col.bgra; }\n'
    (code / 'float10.frag').write_text(frag)
    (code / 'float10.fs.json').write_text(json.dumps({'varyings': [{'location': 0, 'component': k, 'slot': k + 1} for k in range(4)], 'source': str(code / 'float10.frag'),
                                                       'source_sha256': hashlib.sha256(frag.encode()).hexdigest()}))
    (code / 'branch.fs.rec.bin').write_bytes(rec)
    (code / 'branch.fs.json').write_text(json.dumps({'varyings_read': ['col', 'uv']}))
    res = s1b.run(str(code), None, str(tmp_path / 'scratch'), only={'r7_tenops', 'r6a_branch'})
    assert [o.name for c, o in res['pairs']] == ['s1_r7_tenops_own'] and res['pairs'][0][0].name == 's1_r7_tenops_ctl'
    c, o = res['pairs'][0]
    assert o.origin[0] == 'compiler' and len(o.rec) == len(c.rec) + 0x40
    assert o.added['chain'] and o.added['chain']['moved'] and o.added['class_byte'] == s1.class_byte(len(big))
    assert c.ctl_equals_plain and all(v[0] == 'FAIL' for v in o.cross.values())
    assert any('interface mismatch' in why for r, why in res['skipped'])


def test_check_interface():
    assert s1b.check_interface({}, ['col']) is None
    assert s1b.check_interface({'varyings_read': ['col']}, ['col']) is True
    assert s1b.check_interface({'varyings': [{'name': 'col', 'slot': 1}]}, ['col']) is True
    with pytest.raises(s1.Blocked):
        s1b.check_interface({'varyings_read': []}, ['col'])


def test_ids_are_consecutive_from_356_and_the_spike_keeps_354_355():
    class E:
        def __init__(self, n):
            self.name = n
    ids = s1b.assign_ids([(E('a_ctl'), E('a_own')), (E('b_ctl'), E('b_own'))])
    assert ids == {'a_ctl': 356, 'a_own': 357, 'b_ctl': 358, 'b_own': 359}
    from tools.agxgen import s1_t0
    assert s1_t0.IDS == {s1_t0.CTL: 354, s1_t0.OWN: 355}


def test_last_rungs_are_unproven_and_run_last():
    assert [r.key for r in s1b.RUNGS if r.last] == ['r6a_branch', 'r6b_loop']
    assert all('E21.6' in r.note for r in s1b.RUNGS if r.last)

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S1a: our compiler re-emits the captured fragment programs byte-exact (the offline proof; s1-design.md section 3).

GLSL source -> glslang -> spirv_to_nir -> back end -> listing -> black box -> record. Compared with the captured code record of the blob store (whole record: header, preamble block, main
program, padding), and with the snapshot data (frag/data/render_capture.json) when the blob store is absent. Two levels, both asserted:
  generic   the back end's own listing is isomorphic to the capture (same instructions, same data flow, same constants) = "equal after register renaming and scheduling"; for fs_min, fs_front,
            fs_layer it is even the same text
  adopted   the capture's schedule / registers / hint words are adopted (frag/snap.py) and the bytes are identical
"""
import re

import pytest

from test_s1a_common import ALL, CAP, REEMIT, SPIKE, agx3c_bin, compiled, frag_bin, generic_of, listing_of, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import record as REC
from tools.agx3c.frag import snap as SNAP

pytestmark = [needs_bb, needs_glslang]
SAME_TEXT = {'fs_min', 'fs_const', 'fs_min2', 'fs_front', 'fs_layer'}      # the back end's own listing already equals the capture's text


@pytest.mark.parametrize('name', sorted(REEMIT))
def test_record_is_byte_identical_to_the_capture(frag_bin, name):
    item, _consts = REEMIT[name]
    m = compiled(name)
    rec = open(m['files']['record'], 'rb').read()
    snap = CAP.snapshot()['programs'][item]
    pre, main = bytes.fromhex(snap['pre']), bytes.fromhex(snap['main'])
    assert rec == REC.code_record(main, pre), 'record differs from the snapshot of %s' % item
    if CAP.available():
        assert rec == CAP.payload(item), 'record differs from the captured code record %s' % item
    assert m['schedule']['adopted_from_capture'] == item


@pytest.mark.parametrize('name', sorted(REEMIT))
def test_generic_listing_is_isomorphic_to_the_capture(frag_bin, name):
    item, _ = REEMIT[name]
    m = compiled(name)
    cap = CAP.snapshot()['programs'][item]
    L = SNAP.build_graph(SNAP.parse_listing(generic_of(m)))
    T = SNAP.build_graph(SNAP.parse_listing(cap['listing']))
    assert L is not None and T is not None
    phi = SNAP.isomorphic(L, T)
    assert phi is not None, 'the back end\'s instructions / data flow differ from the capture'
    if name in SAME_TEXT:
        assert [l.split(';')[0].strip() for l in generic_of(m)] == [l.split(';')[0].strip() for l in cap['listing']]
        assert m['schedule']['generic_equals_final']


def test_fs_vary_and_fs_pos_differ_from_the_capture_only_in_schedule(frag_bin):
    """the two programs whose generic listing is not the capture's text: same multiset of instruction ids, other order / registers / hint words"""
    for name in ('fs_vary', 'fs_pos'):
        m = compiled(name)
        cap = CAP.snapshot()['programs'][REEMIT[name][0]]
        ids = lambda ls: sorted(int(l.split()[0][2:]) for l in ls)      # noqa: E731
        assert ids(generic_of(m)) == ids([l.split(';')[0].strip() for l in cap['listing']])
        assert [l.split(';')[0].strip() for l in generic_of(m)] != [l.split(';')[0].strip() for l in cap['listing']]
        assert not m['schedule']['generic_equals_final']


def test_t0_const_reproduces_the_hand_written_spike_listing_and_record(frag_bin):
    """S1b1 acceptance: GLSL `vec4(0.0, 0.75, 1.0, 1.0)` -> exactly the hand-written s1_t0_const_own program"""
    ref = SPIKE / 's1_t0_const_own.fs.s'
    if not ref.exists():
        pytest.skip('spike listing %s absent' % ref)
    m = compiled('t0_const')
    mine = [l.split(';')[0].strip() for l in listing_of(m)]
    want = [l.split(';')[0].strip() for l in ref.read_text().splitlines() if l.split(';')[0].strip()]
    assert mine == want
    assert open(m['files']['record'], 'rb').read() == (SPIKE / 's1_t0_const_own.fs.rec.bin').read_bytes()
    assert m['schedule']['substituted_data_operands'] == 3 or m['schedule']['substituted_data_operands'] > 0


def test_record_layout_of_every_product(frag_bin):
    import struct
    for name in ALL:
        m = compiled(name)
        rec = open(m['files']['record'], 'rb').read()
        assert len(rec) % 0x40 == 0 and struct.unpack_from('<H', rec, 0)[0] == len(rec)
        assert not any(rec[2:0x40])
        pre, main = REC.split(rec)
        assert pre == REC.preamble_template()
        assert rec[0x80:0x80 + len(main)] == main and main[-4:] == REC.END and not any(rec[0x80 + len(main):])
        assert m['main_size'] == len(main) and m['end_offset'] == len(main) - 4
        # the byte ranges of the json tile the record exactly
        rs = m['bytes']
        assert rs[0]['from'] == 0 and rs[-1]['to'] == len(rec) and all(a['to'] == b['from'] for a, b in zip(rs, rs[1:]))
        assert 'COMPILER OUTPUT' in [r for r in rs if r['what'] == 'main program'][0]['origin']
        assert 'template' in [r for r in rs if r['what'].startswith('preamble')][0]['origin']


def test_no_nop_before_end_rule_for_render_programs(frag_bin):
    """compute: end at 2 mod 4 gets a nop; render: nothing is inserted (s1-design.md F3). fs_vary's end sits at 148 (0 mod 4), fs_min's at 56 (0 mod 4); check a program whose end is at 2 mod 4 if any"""
    odd = [n for n in ALL if compiled(n)['end_offset'] % 4 == 2]
    for n in ALL:
        m = compiled(n)
        main = open(m['files']['record'], 'rb').read()[0x80:0x80 + m['main_size']]
        assert main[-4:] == REC.END
        ids = [int(re.match(r'op(\d+)', l.strip()).group(1)) for l in listing_of(m) if l.strip().startswith('op')]
        assert 14404 not in ids, 'no nop in a render listing'
    assert odd, 'at least one product ends at 2 mod 4: the compute rule would have inserted a nop there (it must not: end alignment differs for render programs)'

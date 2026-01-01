# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PPP record decoder: dispatch by header, struct sizes, and the header presence-mask fit."""
import struct
from fractions import Fraction

import pytest

import corpus
from corpus import corpus_scenes, needs_data, scene3
import ppp, stream
from gen import agx3_pack as P

# header -> total words, as in inventory/ppp.tsv
SIZES = {0x1: 6, 0xe1: 10, 0x300: 5, 0x400: 3, 0x3000: 10, 0x7000: 18, 0x840001: 5, 0x840002: 3, 0x800000: 2, 0x1000000: 7,
         0x2000062: 5, 0x20000e0: 7, 0xc280000: 5, 0x10100000: 5, 0x13d03760: 33, 0x13d03762: 33}


def test_struct_sizes_match_inventory():
    assert set(SIZES) == set(ppp.RECORDS)
    for h, n in SIZES.items():
        assert ppp.record_class(h).SIZE == 4 * n, '%08x' % h


def test_defaults_carry_their_header():
    for h, name in ppp.RECORDS.items():
        o = getattr(P, name)()
        if name == 'PppFullState': continue          # 0x13d03760 default; ...62 is the same struct
        assert struct.unpack_from('<I', o.pack(), 0)[0] == h, name
    assert struct.unpack_from('<I', P.PppFullState(header=0x13d03762).pack(), 0)[0] == 0x13d03762


def test_unknown_header_and_size_mismatch_raise():
    with pytest.raises(ppp.PppError):
        ppp.decode_record(struct.pack('<2I', 0x12345678, 0))
    with pytest.raises(ppp.PppError):
        ppp.decode_record(struct.pack('<3I', 0x800000, 0x480, 0))      # CULL record is 2 words


def test_decode_cull_values():
    c = ppp.decode_record(struct.pack('<2I', 0x800000, 0x10482))
    assert (c.cull.cull_front, c.cull.cull_back, c.cull.front_face_ccw, c.cull.depth_clip) == (False, True, True, True)
    assert ppp.decode_record(struct.pack('<2I', 0x800000, 0x880)).cull.depth_clamp is True


def test_fr_words():
    w = (0x20000e0, 0x50200, 0x7200f05, 0x7200f05, 0x0a00ffff, 0x0e06ffff, 0x20000)
    fr = ppp.decode_record(struct.pack('<7I', *w))
    assert fr.fragment_control.scissor_enable and fr.fragment_control.stencil_test_enable and not fr.fragment_control.depth_bias_enable
    assert fr.front_face.stencil_ref == 5 and fr.front_face.depth_function == 'Always' and fr.front_face.line_width == 15
    assert fr.front_stencil.compare == 'NotEqual' and fr.back_stencil.depth_pass_op == 'IncrWrap' and fr.back_stencil.write_mask == 0xff
    assert fr.occlusion.query_index == 1
    assert fr.pack() == struct.pack('<7I', *w)


# ---- the presence-mask fit (no data) ----

def test_fit_is_consistent_without_840001_and_contradicted_with_it():
    obs = {h: n for h, n in SIZES.items() if h != 0x840001}
    solved, residual = ppp.fit_presence_weights(obs)
    assert residual == []
    assert solved == {k: Fraction(v) for k, v in ppp.WEIGHT_GROUPS.items()}
    obs[0x840001] = SIZES[0x840001]
    _s, residual = ppp.fit_presence_weights(obs)
    assert residual, 'header 0x00840001 (bits 0+18+23, 4 payload words) contradicts bit 0 = 5 words'


def test_fit_is_not_overdetermined():
    """15 headers fix 15 independent group sums: every equation is used up, so consistency proves nothing (the model is untestable)"""
    obs = {h: n for h, n in SIZES.items() if h != 0x840001}
    solved, _ = ppp.fit_presence_weights(obs)
    assert len(solved) == len(obs) == 15


def test_same_bits_different_meaning():
    """FR (0x020000e0) and FR2 (0x02000062) share header bits 5, 6 and 25 but their first words are different structs"""
    assert (0x20000e0 & 0x2000062) == (1 << 5 | 1 << 6 | 1 << 25)
    assert P.PppFr.fields()[1]['struct'] == 'FragmentControl' and P.PppFr2.fields()[1]['struct'] == 'FragmentControl2'


# ---- corpus ----

@needs_data
@pytest.mark.parametrize('path', corpus_scenes())
def test_corpus_records_in_table(path):
    s = corpus.load_scene(path)
    assert s.records, 'no render record'
    import walk
    for r in s.records:
        w = walk.walk_record(s, r)
        for blk, rec in w.pairs:
            assert rec.header in ppp.RECORDS, '%08x' % rec.header
            assert rec.size == SIZES[rec.header]

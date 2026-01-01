# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os, struct, pytest
import corpus
from corpus import corpus_scenes, needs_data
import capture, walk

R2_T0 = corpus.R2_T0

@pytest.fixture(scope='module')
def r2_t0():
    if not os.path.isdir(R2_T0): pytest.skip('r2_t0 capture absent')
    s = capture.Scene(R2_T0)
    yield s
    s.close()


# ---- pure unit tests (no data) ----

def test_block_words_table():
    assert walk.block_words(0x20000182) == 1
    assert walk.block_words(0xc0000000) == 1
    assert walk.block_words(0x40000001) == 2
    assert walk.block_words(0x4000002e) == 7
    assert walk.block_words(0x40000090) == 3
    assert walk.block_words(0x40000d2c) == 14
    assert walk.block_words(0x69c40600) == 5
    assert walk.block_words(0x69f40600) == 8
    assert walk.block_words(0x69f20600) == 8
    assert walk.block_words(0x6c040600) == 4
    assert walk.block_words(0x6c320600) == 7
    assert walk.block_words(0x70000600) == 7
    assert walk.block_words(0xb2f00c00) == 9


def test_unknown_headers_raise():
    for h in (0x40000040, 0x40000100, 0x80000000, 0xa0000000, 0xc0000001, 0x69a40600):
        with pytest.raises(walk.UnknownBlock):
            walk.block_words(h)


def test_rule_equations():
    """the identified sums of the fit (module docstring) hold for the weight table"""
    V = walk.VDM_BITS
    assert V[0] == 1
    assert V[1] + V[2] + V[3] + V[5] == 6
    assert V[4] + V[7] == 2
    assert V[2] + V[3] + V[5] + walk.VDM_GROUP_MESH[1] == 13
    I = walk.IDX_BITS
    assert I[22] + I[23] + I[24] + I[27] == 4
    assert I[26] + I[27] == 3
    assert I[22] + I[23] + I[24] + I[27] + walk.IDX_GROUP_BUF[1] == 7


# ---- r2_t0 ----

@needs_data
def test_r2_t0_walk(r2_t0):
    w = walk.walk_record(r2_t0, r2_t0.records[0])
    assert w.terminated and w.stream_va == 0x18000
    assert w.blocks[-1].header == 0xc0000000
    # draw block 0x69c40600 3 1 0 7
    draws = [b for b in w.blocks if b.type == 3]
    assert len(draws) == 1 and draws[0].words == (0x69c40600, 3, 1, 0, 7)
    # vertex launch 0x4000002e
    vs = [b for b in w.blocks if b.header == 0x4000002e]
    assert len(vs) == 1 and len(vs[0].words) == 7
    assert vs[0].words[3] == 0x4a00                   # (ESL VA - 2^40) >> 6 low word, reference 5.2
    # viewport pair {0xa00, L5+0x1e80}
    vp = [(b, r) for b, r in w.pairs if b.words == (0xa00, 0x69e80)]
    assert len(vp) == 1
    b, r = vp[0]
    assert r.size == 10 and r.sym == ('L5', 0x1e80) and r.readable
    assert r.header == 0x3000 and len(r.words) == 10
    assert w.length_words == 41 and len(w.pairs) == 14
    assert [b.type for b in w.blocks].count(0) == 14
    # every pair record is readable and lives in a role
    assert all(r.readable and r.sym for _, r in w.pairs)
    # first pair: 6 words at L4+0
    assert w.pairs[0][0].words == (0x600, 0x58000) and w.pairs[0][1].sym == ('L4', 0)
    # blocks are contiguous
    off = 0
    for b in w.blocks:
        assert b.offset == off and b.va == 0x18000 + off
        off += 4 * len(b.words)


@needs_data
def test_walk_error_carries_partial(r2_t0, monkeypatch):
    monkeypatch.setattr(walk, 'TESS_WORDS', 9)
    monkeypatch.setitem(walk.VDM_BITS, 5, 3)          # break the rule: stream no longer lands on valid headers
    with pytest.raises(walk.UnknownBlock) as e:
        walk.walk_record(r2_t0, r2_t0.records[0])
    assert e.value.walk is not None and e.value.walk.blocks


# ---- corpus ----

@needs_data
@pytest.mark.parametrize('path', corpus_scenes())
def test_corpus_walks(path):
    s = corpus.load_scene(path)
    if True:
        assert s.records, 'no render record'
        for r in s.records:
            w = walk.walk_record(s, r)             # raises UnknownBlock on an unclassified block / missing terminator
            assert w.terminated and w.blocks[-1].header == walk.TERMINATOR
            assert all(b.type in (0, 1, 2, 3, 5, 6) for b in w.blocks)
            for blk, rec in w.pairs:
                assert rec.readable, 'PPP record %x not readable' % rec.va

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os, struct, pytest
import corpus
from corpus import corpus_scenes, needs_data
import capture

pytestmark = needs_data

R2_T0 = corpus.R2_T0

@pytest.fixture(scope='module')
def r2_t0():
    if not os.path.isdir(R2_T0): pytest.skip('r2_t0 capture absent')
    s = capture.Scene(R2_T0)
    yield s
    s.close()



def test_r2_t0_record(r2_t0):
    s = r2_t0
    assert s.name == 'r2_t0'
    assert len(s.records) == 1
    r = s.records[0]
    assert r.kind == 'render'
    assert len(r.header) == 0xc0 and len(r.user) == 0x9d0 and len(r.trailer) == 0x28
    assert r.S == 0xac0
    assert struct.unpack_from('<Q', r.user, 0)[0] == 0x18000          # stream VA


def test_r2_t0_roles(r2_t0):
    s = r2_t0
    assert s.roles[0x18000] == 'L0' and s.roles[0x68000] == 'L5' and s.roles[0x58000] == 'L4'
    names = set(s.roles.values())
    assert {'L%d' % i for i in range(6)} <= names and {'D%d' % i for i in range(11)} <= names and 'RT0' in names
    assert s.sym(0x68000 + 0x1e80) == ('L5', 0x1e80)
    assert s.sym(0x18000) == ('L0', 0)
    assert s.sym(1 << 60) is None
    a = [x for x in s.allocs if x.role == 'L5'][0]
    assert a.is_pool and a.gpu == 0x68000


def test_r2_t0_read(r2_t0):
    s = r2_t0
    b = s.read(0x18000, 8)
    assert struct.unpack('<II', b) == (0x600, 0x58000)
    assert s.read(1 << 60, 8) is None
    # before-pass dump: the stream is already in place; after-complete dump exists for corpus 2
    assert s.cap_after is not None
    # a region present in both dumps agrees on the stream head (the GPU does not rewrite the control stream)
    ba = s.read_after(0x18000, 8)
    assert ba is None or ba == b


def test_read_after_absent_returns_none():
    import glob
    ds = [d for d in sorted(glob.glob('./scratch/agxcap-m5-2026-11-20/scenes2/r2_*'))
          if os.path.isdir(d) and not os.path.isdir(os.path.join(d, 'd001')) and os.path.isdir(os.path.join(d, 'd000'))]
    if not ds: pytest.skip('no scene without d001')
    s = capture.Scene(ds[0])
    try:
        assert s.records and s.cap_after is None
        assert s.read_after(0x18000, 8) is None
        assert s.read(0x18000, 4) is not None
    finally:
        s.close()


@pytest.mark.parametrize('path', corpus_scenes())
def test_corpus_loads(path):
    s = corpus.load_scene(path)
    if True:
        assert s.records, 'no render record found'
        for r in s.records:
            assert r.kind in ('render', 'fast', 'render-big')
            assert len(r.header) == 0xc0 and len(r.trailer) >= 0x28
            assert len(r.user) in (0x9d0, 0x490, 0x1460)
        r = s.records[0]
        sva = struct.unpack_from('<Q', r.user, 0)[0]
        assert s.sym(sva) is not None, 'stream VA not in an allocation'
        assert any(a.role.startswith('L') for a in s.allocs)

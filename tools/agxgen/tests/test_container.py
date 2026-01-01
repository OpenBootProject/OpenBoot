# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests of tools/agxgen/container.py: synthetic containers through the API, and the 130 hardware-proven sets (skipped when ./scratch/src is absent)."""
import glob
import os
import struct
import sys
import zlib

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
import container as C   # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
DIRS = ['./scratch/agxcap-m5-2026-11-20/replay12', './scratch/agxcap-m5-2026-11-20/replay13', './scratch/agxcap-m5-2026-11-21/replay14']
EXPECT_N = {DIRS[0]: 28, DIRS[1]: 40, DIRS[2]: 62}
SETS = sorted(f[:-4] for d in DIRS for f in glob.glob(d + '/*.rpl'))
have_data = pytest.mark.skipif(not SETS, reason='./scratch/src replay sets absent')


def sid(p): return os.path.basename(os.path.dirname(p)) + '/' + os.path.basename(p)


# ------------------------------------------------------------------ synthetic
def synth():
    """one site of each kind; segments: 0 low data (VA 0x20000), 1 zero fill, 2 render target, 3 USC code heap at 2^40, 4 gap, 5 high data"""
    heap = bytearray(0x1000)
    c = C.Container()
    rec = bytearray(0x9d0)
    hi = 0x10000040000
    struct.pack_into('<Q', rec, 0x10, hi + 0x40)                                   # q64 into segment 5
    body0 = bytearray(0x1000)
    struct.pack_into('<II', body0, 0x0, 0x40, 0x28800)                             # u32 at +4 -> segment 1 + 0x800
    C.esl_put(body0, 0x20, hi + 0x100)                                             # esl (16 bytes)
    body0[0x40:0x48] = bytes([0xff, 0xff, 0, 0, 0, 0, 0, 0])                        # vdm6 command header word, then:
    struct.pack_into('<I', body0, 0x40, 0x4000002e)
    C.vdm6_put(body0, 0x48, (1 << 40) + 0x400)                                     # vdm6 at +8 of the command -> heap + 0x400
    body5 = bytearray(0x2000)
    struct.pack_into('<Q', body5, 0x10, 0)                                         # sh4: bits 39:0 = VA >> 4; upper bits kept
    C.sh4_put(body5, 0x10, hi + 0x1000)
    body5[0x17] = 0xab
    body5[0x100:0x10a] = bytes([0x07, 0, 0x40, 0x0e, 0, 0, 0, 0, 0, 0])             # shdr
    C.shdr_put(body5, 0x100, (1 << 40) + 0x80)
    body5[0x200:0x20a] = bytes([0x5e, 0, 0x11, 0x0e, 0, 0, 0, 0, 0x20, 0])           # jmp (any bits; get / put are bit maps)
    C.jmp_put(body5, 0x200, (1 << 40) + 0x300)
    c.rec = bytes(rec)
    c.segments = [
        C.Segment(0x20000, 0x8000, C.K_DATA, 7, 0, bytes(body0)),
        C.Segment(0x28000, 0x8000, C.K_ZERO, 8),
        C.Segment(0x10000000000 + 0x100000, 0x10000, C.K_RT, 9),
        C.Segment(1 << 40, 0x10000, C.K_HEAP, 3, 0, bytes(heap)),
        C.Segment(0x110000, 0x8000, C.K_GAP, 0),
        C.Segment(hi, 0x10000, C.K_DATA, 11, 0x1000, bytes(body5)),
    ]
    c.relocs = [C.Reloc(-1, 0x10, C.R_Q64, hi + 0x40),
                C.Reloc(0, 0x4, C.R_U32, 0x28800),
                C.Reloc(0, 0x20, C.R_ESL, hi + 0x100),
                C.Reloc(0, 0x48, C.R_VDM6, (1 << 40) + 0x400),
                C.Reloc(5, 0x1010, C.R_SH4, hi + 0x1000),
                C.Reloc(5, 0x1100, C.R_SHDR, (1 << 40) + 0x80),
                C.Reloc(5, 0x1200, C.R_JMP, (1 << 40) + 0x300)]
    return c


def test_synth_layout_by_hand():
    c = synth()
    b = c.to_bytes()
    assert b[:8] == b'AGXRPL01'
    ver, flags, nseg, nrel, rec_off, rec_len, seg_off, rel_off, total, z = struct.unpack_from('<10I', b, 8)
    assert (ver, flags, nseg, nrel, seg_off) == (1, 0, 6, 7, 0x40)
    assert rel_off == 0x40 + 6 * 32 and rec_off == rel_off + 7 * 24 and rec_len == 0x9d0 and total == len(b) and z == 0
    assert b[0x2c:0x40] == bytes(0x14)
    first = (rec_off + rec_len + 0xfff) & ~0xfff
    gpu, size, doff, dlen, dstart, kind, call = struct.unpack_from('<QIIIIII', b, seg_off)
    assert (gpu, size, doff, dlen, dstart, kind, call) == (0x20000, 0x8000, first, 0x1000, 0, 0, 7)
    assert struct.unpack_from('<QIIIIII', b, seg_off + 32)[3] == 0 and struct.unpack_from('<QIIIIII', b, seg_off + 32)[2] == 0
    assert struct.unpack_from('<IIIIQ', b, rel_off) == (0xffffffff, 0x10, 0, 0, 0x10000040040)
    assert b[rec_off + rec_len:first] == bytes(first - rec_off - rec_len)
    assert b[first:first + 0x1000] == c.segments[0].body
    assert C.Container.from_bytes(b).to_bytes() == b


def test_synth_every_kind_present_and_roundtrip(tmp_path):
    c = synth()
    assert sorted(x.kind for x in c.relocs) == list(range(7))
    assert sorted(s.kind for s in c.segments) == [0, 0, 1, 2, 3, 4]
    p = tmp_path / 'x.rpl'
    c.write(str(p))
    d = C.Container.read(str(p))
    assert d.segments == c.segments and d.relocs == c.relocs and d.rec == c.rec
    assert d.to_bytes() == p.read_bytes()
    for x in d.relocs: assert d.site_va(x) == x.target


@pytest.mark.parametrize('kind', range(7))
def test_get_put_identity_and_bits(kind):
    # put(get()) is the identity on any bytes whose address bits are canonical; put of a new VA decodes back
    import random
    rnd = random.Random(kind)
    w = C.SITE_WIDTH[kind]
    va_ok = {C.R_Q64: lambda: rnd.randrange(1 << 40, 1 << 41) & ~7, C.R_ESL: lambda: rnd.randrange(1 << 40, 1 << 41), C.R_U32: lambda: rnd.randrange(1, 1 << 32),
             C.R_SH4: lambda: rnd.randrange(1 << 40, 1 << 41) & ~0xf, C.R_VDM6: lambda: (1 << 40) + (rnd.randrange(1 << 28) << 6),
             C.R_SHDR: lambda: rnd.randrange(1 << 40, 1 << 41) & ~0x3f, C.R_JMP: lambda: rnd.randrange(1 << 40, 1 << 41) & ~1}[kind]
    for _ in range(200):
        buf = bytearray(rnd.randrange(256) for _ in range(w + 4))
        va = va_ok()
        C.PUT[kind](buf, 2, va)
        assert C.GET[kind](buf, 2) == va
        snap = bytes(buf)
        C.PUT[kind](buf, 2, C.GET[kind](buf, 2))
        assert bytes(buf) == snap
        assert snap[:2] == bytes(buf[:2]) and len(buf) == w + 4


def test_kind_specific_bits():
    b = bytearray(16)
    C.esl_put(b, 0, 0x1_2345_6789)
    assert b[1] & 0x80 and b[9] & 0x80 and C.esl_get(b, 0) == 0x1_2345_6789
    b = bytearray(10)
    C.shdr_put(b, 0, 0x1000000ac0)
    assert b[0] == 0xc0 and b[1] == 0x0a and struct.unpack_from('<I', b, 6)[0] == 0x100000 and C.shdr_get(b, 0) == 0x1000000ac0
    b = bytearray(8)
    C.vdm6_put(b, 0, (1 << 40) + 0x12340)
    assert b[:4] == bytes(4) and struct.unpack_from('<I', b, 4)[0] == 0x12340 >> 6
    b = bytearray(8)
    C.sh4_put(b, 0, 0x10000012300)
    assert struct.unpack_from('<Q', b, 0)[0] == 0x10000012300 >> 4
    b = bytearray(10)
    C.jmp_put(b, 0, 2)
    assert b[0] == 0x80 and not any(b[1:])      # address bit 1 is instruction bit 7


def test_apply_relocation_moves_everything_consistently():
    c = synth()
    d = c.rebase(0x1000000, 0x10020000000)
    assert d.segments[3].gpu == 1 << 40                       # the heap at 2^40 is pinned
    assert d.segments[0].gpu == 0x1000000 and d.segments[1].gpu == 0x1008000 and d.segments[4].gpu == 0x1000000 + 0x110000 - 0x20000
    for x in d.relocs:
        assert d.site_va(x) == x.target
        assert d.seg_of(x.target) is not None
    # distances inside a class are kept (monitor rule), not packed
    assert d.segments[5].gpu - d.segments[2].gpu == c.segments[5].gpu - c.segments[2].gpu
    # identity map is a no-op
    e, st = c.apply_relocation([s.gpu for s in c.segments])
    assert e.to_bytes() == c.to_bytes() and st.bad == 0 and st.relocs == len(c.relocs)


def test_apply_refuses_like_the_monitor():
    c = synth()
    _, st = c.apply_relocation([0x20000, 0x1_0000_0000, 0x10000100000, 1 << 40, 0x110000, 0x10000040000])
    assert st.bad == 1 and st.bad_first == 1                  # u32 would overflow 32 bits
    c = synth()
    c.relocs.append(C.Reloc(0, 0x60, C.R_Q64, 0xdead0000000))   # target in no segment
    _, st = c.apply_relocation([s.gpu for s in c.segments])
    assert st.unresolved == 1


def test_normalize_ignores_placement_only():
    c = synth()
    a = c.normalize()
    assert c.rebase(0x3000000, 0x10080000000).normalize() == a
    d = synth()
    d.segments[0].call, d.segments[1].call = 99, 98
    assert d.normalize() == a                                  # capture call numbers are not content
    d.segments[0].body = d.segments[0].body[:-1] + b'\x01'
    assert d.normalize() != a


def test_validate_refuses_what_agx_rpl_open_refuses():
    for mut in (lambda c: setattr(c.segments[0], 'size', 0x1234), lambda c: setattr(c.segments[0], 'kind', 5),
                lambda c: setattr(c.segments[0], 'gpu', 0x20001), lambda c: c.relocs.append(C.Reloc(1, 0, C.R_Q64, 0x20000)),
                lambda c: c.relocs.append(C.Reloc(-1, 0x9d0 - 4, C.R_Q64, 0x20000)), lambda c: c.relocs.append(C.Reloc(9, 0, C.R_Q64, 0))):
        c = synth()
        mut(c)
        with pytest.raises(C.FormatError):
            C.Container.from_bytes(c.to_bytes())


def test_synth_listing_and_c_array():
    c = synth()
    t = c.listing('/x/scene', ['hello'])
    h, scene, metas, sites = C.parse_listing(t)
    assert h == ['hello'] and scene == '/x/scene' and len(metas) == 6 and len(sites) == 7
    assert sites[0] == (-1, 0x10, 'q64', 0x10000040040, 5, 0x40)
    assert t.endswith('\n') and '6 segments, 7 relocation sites, user block 2512 bytes' in t
    src = c.c_array()
    assert src.count('0x') >= len(c.to_bytes()) and 'agx_replay_data' in src


def test_synth_expectation_roundtrip(tmp_path):
    t0 = C.Target(0x10000080000, bytes(range(256)) * 4, 16, 16, 70, 1, [(0x400, 0x20, 0x7f)], 0, 'color0')
    pre = bytes([i * 7 & 0xff for i in range(0x300)])
    t1 = C.Target(0x1000011a000, bytes(0x300), 0, 0, 0, 1, [], C.F_PREIMG, 'depth', pre)
    t2 = C.Target(0x10000018000, b'\x01\x02\x03\x04', 0, 0, 0, 0, [], C.F_EXTRA, 'visibility')
    e = C.Expected([t0, t1, t2])
    b = e.to_bytes()
    assert b[:8] == b'AGXEXP02' and struct.unpack_from('<IIII', b, 8) == (2, 3, len(b), zlib.crc32(b[0x40:]) & 0xffffffff)
    d = C.Expected.from_bytes(b)
    assert d.targets == e.targets and d.targets[1].pre_image() == pre and d.targets[0].pre_image()[0x400:0x420] == b'\x7f' * 0x20
    assert d.to_bytes() == b
    p = tmp_path / 'x.exp'
    e.write(str(p))
    assert C.Expected.read(str(p)).to_bytes() == b
    bad = bytearray(b)
    bad[-1] ^= 1
    with pytest.raises(C.FormatError): C.Expected.from_bytes(bytes(bad))


def test_crc_sidecar():
    assert C.crc_text(b'abc') == '352441c2\n'
    assert C.parse_crc(b'352441C2 name') == 0x352441c2
    with pytest.raises(C.FormatError): C.parse_crc(b'zz')


# ------------------------------------------------------------------ the set table (needs openboot/src/agx_rplfile.c of the worktree)
TABLE = os.path.join(REPO, 'openboot', 'src', 'agx_rplfile.c')


@pytest.mark.skipif(not os.path.exists(TABLE), reason='monitor source absent')
def test_set_table_parse_and_append():
    src = open(TABLE).read()
    ids = C.parse_set_table(src)
    assert ids['r2_clrsz_64x64'] == 1 and ids['tri'] == 6 and ids['trifs'] == 8 and ids['g12_rtri'] == 9
    n = len(ids)
    new = C.append_set_row(src, 'agxgen_probe')
    ids2 = C.parse_set_table(new)
    assert ids2['agxgen_probe'] == n + 1 and {k: v for k, v in ids2.items() if k != 'agxgen_probe'} == ids
    assert new.count('S1("') == src.count('S1("') + 1 and '#undef S1' in new
    with pytest.raises(ValueError): C.append_set_row(src, 'g12_rtri')


@have_data
@pytest.mark.skipif(not os.path.exists(TABLE), reason='monitor source absent')
def test_table_ids_equal_index_txt():
    ids = C.parse_set_table(open(TABLE).read())
    for d in DIRS:
        idx = open(d + '/INDEX.txt').read()
        names = [os.path.basename(f)[:-4] for f in glob.glob(d + '/*.rpl')]
        for n in names:
            assert C.index_row_id(idx, n) == ids[n], n


# ------------------------------------------------------------------ the 130 sets
@have_data
def test_set_counts():
    for d in DIRS:
        assert len(glob.glob(d + '/*.rpl')) == EXPECT_N[d]
    assert len(SETS) == 130


@have_data
@pytest.mark.parametrize('base', SETS, ids=sid)
def test_container_roundtrip_crc_sites(base):
    raw = open(base + '.rpl', 'rb').read()
    c = C.Container.from_bytes(raw)
    assert c.to_bytes() == raw
    assert open(base + '.crc').read() == C.crc_text(raw)
    assert C.parse_crc(open(base + '.crc', 'rb').read()) == zlib.crc32(raw) & 0xffffffff
    for x in c.relocs:
        assert c.site_va(x) == x.target, x
        b, o = c.site_buf(x)
        snap = bytes(b)
        bb = bytearray(b)
        C.PUT[x.kind](bb, o, C.GET[x.kind](bb, o))
        assert bytes(bb) == snap, x                                   # put(get()) is the identity
        ti = c.seg_of(x.target)
        assert ti is not None, x
        assert c.segments[ti].contains(x.target)
    # monitor rebasing: every site decodes, nothing refused; normalized form is placement independent
    d = c.rebase(0x2000000, 0x10040000000)
    for x in d.relocs: assert d.site_va(x) == x.target
    assert d.normalize() == c.normalize()
    assert c.rebase(0, 0).to_bytes() == raw


@have_data
@pytest.mark.parametrize('base', SETS, ids=sid)
def test_listing_names_the_segments(base):
    raw = open(base + '.rpl', 'rb').read()
    c = C.Container.from_bytes(raw)
    text = open(base + '.txt').read()
    header, scene, metas, sites = C.parse_listing(text)
    assert len(metas) == len(c.segments) and len(sites) == len(c.relocs)
    for s, (full, why) in zip(c.segments, metas):
        s.full, s.why = full, why
    for x, (seg, off, kn, target, tseg, toff) in zip(c.relocs, sites):
        assert (x.seg, x.off, C.KNAMES[x.kind], x.target) == (seg, off, kn, target)
        s = c.segments[tseg]
        assert s.gpu <= x.target < s.gpu + s.size and x.target - s.gpu == toff     # the target lies in the segment the listing names
        assert c.seg_of(x.target) == tseg
    assert c.listing(scene, header) == text                             # the writer reproduces the listing text


@have_data
@pytest.mark.parametrize('base', SETS, ids=sid)
def test_expectation_roundtrip(base):
    raw = open(base + '.exp', 'rb').read()
    e = C.Expected.from_bytes(raw)
    assert e.to_bytes() == raw
    c = C.Container.read(base + '.rpl')
    for t in e.targets:                                                  # every compared range lies inside one replay segment (the monitor finds it by VA)
        assert any(s.gpu <= t.gpu and t.gpu + len(t.post) <= s.gpu + s.size for s in c.segments), hex(t.gpu)
        assert len(t.pre_image()) == len(t.post)


@have_data
def test_c_array_equals_existing_generated_files():
    d = './scratch/agxcap-m5-2026-11-20/replay'
    for n in ('r2_clrsz_64x64', 'r2_t0_heap', 'r2_t0'):
        f = '%s/%s_replay_data.c' % (d, n)
        if os.path.exists(f):
            assert C.c_array(open('%s/%s.rpl' % (d, n), 'rb').read()) == open(f).read()

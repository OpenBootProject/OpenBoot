# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""decode_pass / encode_pass / diff_pass (decode.py): every decoded byte range re-encodes exactly, one symbol type, field-level diff."""
import json
import os
import struct
import subprocess
import sys

import pytest

import corpus
from corpus import corpus_scenes, needs_data, scene3
import decode as DEC
import packrt
import walk

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


@needs_data
@pytest.mark.parametrize('path', corpus_scenes())
def test_encode_pass_reproduces_every_decoded_range(path):
    s = corpus.load_scene(path)
    assert s.records, 'no render record'
    amap = DEC.scene_addr_map(s)
    for r in s.records:
        p = DEC.decode_pass(s, r)
        img = DEC.encode_pass(p, amap)
        assert img.command == struct.pack('<II', 0x10000, r.S) + r.header + r.user + r.trailer
        for o in p.objects:                                    # descriptor objects
            a = s._byrole[o.role]
            assert img.read(o.role, o.offset, o.size) == s.read(a.gpu + o.offset, o.size), (o.kind, o.how)
        for b in p.blobs:                                      # opaque ESL blobs
            a = s._byrole[b.role]
            assert img.read(b.role, b.offset, b.length) == s.read(a.gpu + b.offset, b.length), b.how
        w = walk.walk_record(s, r)                             # stream and PPP records
        raw = struct.pack('<%dI' % w.length_words, *w.words[:w.length_words])
        role, off = p.stream.stream.role, p.stream.stream.offset
        assert img.read(role, off, len(raw)) == raw
        for blk in p.stream.pairs():
            sym = blk.header.record
            n = blk.header.size_words * 4
            assert img.read(sym.role, sym.offset, n) == s.read(amap[sym.role] + sym.offset, n)
        # relocation sites: one symbol type, the VA is base + offset, and a plain 64-bit site holds exactly that VA
        assert img.sites
        for st in img.sites:
            if st.sym is not None:
                assert type(st.sym) is packrt.Sym and st.va == amap[st.sym.role] + st.sym.offset
            if st.form == 'va64':
                blob = img.command if st.where == 'command' else img.read(st.where, st.offset, 8)
                pos = st.offset if st.where == 'command' else 0
                assert struct.unpack_from('<Q', blob, pos)[0] == st.va
        # dict form through JSON text
        p2 = DEC.Pass.from_dict(json.loads(json.dumps(p.to_dict())))
        assert p2 == p and p2.name == p.name and p2.index == p.index
        img2 = DEC.encode_pass(p2, amap)
        assert img2.pieces() == img.pieces() and img2.command == img.command and img2.sites == img.sites
        assert DEC.diff_pass(p, p) == [] and DEC.diff_pass(p, p2) == []


@needs_data
def test_rebased_address_map_moves_the_sites():
    s = scene3('r2_t0')
    p = DEC.decode_pass(s)
    amap = DEC.scene_addr_map(s)
    base = DEC.encode_pass(p, amap)
    moved = dict(amap)
    moved['D1'] += 0x400000
    img = DEC.encode_pass(p, moved)
    d1 = [(a, b) for a, b in zip(base.sites, img.sites) if a.sym is not None and a.sym.role == 'D1']
    assert d1 and all(b.va == a.va + 0x400000 for a, b in d1)
    assert all(a.va == b.va for a, b in zip(base.sites, img.sites) if a.sym is not None and a.sym.role != 'D1')
    pointers = [st for st in img.sites if st.sym is not None and st.sym.role == 'D1' and st.form == 'va64']
    assert pointers
    for st in pointers:                      # the bytes follow the address map
        raw = img.command[st.offset:st.offset + 8] if st.where == 'command' else img.read(st.where, st.offset, 8)
        assert struct.unpack('<Q', raw)[0] == st.va
    assert DEC.encode_pass(p, amap).pieces() == base.pieces()


@needs_data
def test_one_symbol_type_across_submit_stream_descriptors():
    s = scene3('r2_t0')
    p = DEC.decode_pass(s)
    assert isinstance(p.submit.user.stream_va, packrt.Sym) and isinstance(p.stream.stream, packrt.Sym)
    assert p.submit.user.stream_va == p.stream.stream
    d1 = next(o for o in p.objects if o.kind.startswith('AttachSet'))
    assert isinstance(d1.value.tex_list_va, packrt.Sym) and d1.value.tex_list_va.role == d1.role


# ---------------------------------------------------------------- diff
def lines(a, b):
    sa, sb = scene3(a), scene3(b)
    return DEC.diff_pass(DEC.decode_pass(sa), DEC.decode_pass(sb), ignore=())


@needs_data
def test_diff_cull_and_front_face():
    d = lines('r2_t0', 'r2_t_cull_back_ccwfront')
    assert sorted((x.path, x.field, x.a, x.b) for x in d) == [
        ('stream[12].record(PppCull)', 'cull.cull_back', 'F', 'T'),
        ('stream[12].record(PppCull)', 'cull.front_face_ccw', 'F', 'T'),
        ('submit.user', 'pass_id', '0xa0509af', '0x12051075')]


@needs_data
def test_diff_vertex_count():
    d = lines('r2_t0', 'r2_t_2tri')
    assert sorted((x.path, x.field, x.a, x.b) for x in d) == [
        ('stream[15].IndexCount', 'count', '3', '6'),
        ('submit.user', 'pass_id', '0xa0509af', '0xc050b61')]


def test_diff_format_and_unit():
    from gen import agx3_pack as P
    a, b = P.Barrier(), P.Barrier()
    out = []
    DEC._diff_struct('x', a, b, out)
    assert out == []
    c = P.Sampler(max_lod=3.5)
    e = []
    DEC._diff_struct('s', P.Sampler(), c, e)
    assert e == [DEC.Diff('s', 'max_lod', '0', '3.5')]
    text = DEC.format_diff([DEC.Diff('a.b', 'f', '1', '2'), DEC.Diff('long.path', 'field_x', 'T', 'F')])
    assert text == ['a.b        f        1 -> 2', 'long.path  field_x  T -> F']
    assert DEC.format_diff([]) == []
    # addresses compare as symbols: equal symbols from different modules, different offsets differ
    x, y = P.PppPair(record=packrt.Sym('D1', 0x10)), P.PppPair(record=packrt.Sym('D1', 0x20))
    out = []
    DEC._diff_struct('p', x, y, out)
    assert [(d.field, d.a, d.b) for d in out] == [('record', 'D1+0x10', 'D1+0x20')]
    out = []
    DEC._diff_struct('p', x, P.PppPair(record=packrt.Sym('D1', 0x10)), out)
    assert out == []


@needs_data
def test_diff_ignore_field():
    sa, sb = scene3('r2_t0'), scene3('r2_t_2tri')
    a, b = DEC.decode_pass(sa), DEC.decode_pass(sb)
    d = DEC.diff_pass(a, b, ignore=('pass_id',))
    assert [(x.path, x.field) for x in d] == [('stream[15].IndexCount', 'count')]
    assert DEC.diff_pass(a, b, ignore=('count',)) != DEC.diff_pass(a, b)
    assert [(x.path, x.field) for x in DEC.diff_pass(a, b)] == [('stream[15].IndexCount', 'count')]      # pass_id is in the default ignore list
    assert ('submit.user', 'pass_id') in [(x.path, x.field) for x in DEC.diff_pass(a, b, ignore=())]
    env = {k: v for k, v in os.environ.items() if k not in ('PYTHONPATH', 'AGXGEN_CORPORA', 'AGXGEN_ALL_CORPORA')}
    r = subprocess.run([sys.executable, '-m', 'tools.agxgen', 'diff', 'r2_t0', 'r2_t_2tri', '--ignore', 'pass_id'], cwd=REPO, env=env, capture_output=True, text=True)
    assert r.returncode == 1 and r.stdout.splitlines() == ['stream[15].IndexCount  count  3 -> 6']


@needs_data
def test_diff_cli_by_scene_name():
    env = {k: v for k, v in os.environ.items() if k not in ('PYTHONPATH', 'AGXGEN_CORPORA', 'AGXGEN_ALL_CORPORA')}
    r = subprocess.run([sys.executable, '-m', 'tools.agxgen', 'diff', 'r2_t0', 'r2_t_2tri', '--no-default-ignore'], cwd=REPO, env=env, capture_output=True, text=True)
    assert r.returncode == 1, r.stderr
    out = r.stdout.splitlines()
    assert len(out) == 2 and out[0].split()[:2] == ['submit.user', 'pass_id'] and out[1].split()[:2] == ['stream[15].IndexCount', 'count'] and out[1].endswith('3 -> 6')
    r = subprocess.run([sys.executable, '-m', 'tools.agxgen', 'diff', 'r2_t0', 'r2_t0'], cwd=REPO, env=env, capture_output=True, text=True)
    assert r.returncode == 0 and r.stdout == ''
    r = subprocess.run([sys.executable, '-m', 'tools.agxgen', 'diff', 'r2_t0'], cwd=REPO, env=env, capture_output=True, text=True)
    assert r.returncode == 2 and 'usage' in r.stderr
    r = subprocess.run([sys.executable, '-m', 'tools.agxgen', 'diff', 'r2_t0', 'no_such_scene'], cwd=REPO, env=env, capture_output=True, text=True)
    assert r.returncode == 2 and 'no scene' in r.stderr

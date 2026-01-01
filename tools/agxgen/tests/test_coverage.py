# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""coverage: every non-zero byte of the pages a pass reaches is classified as field / opaque / unknown / walked / data."""
import collections
import os
import re
import struct

import pytest

import scenecache
import userblock as U
import desc
import coverage as C
import walk

needs_data = pytest.mark.skipif(not scenecache.have_data(), reason='./scratch/src capture corpora absent')
CACHE = {}


def cov(name, cid='3', **kw):
    s = scenecache.get(os.path.join(scenecache.ROOTS[cid], name))
    if s is None:
        pytest.skip('scene absent')
    key = (cid, name, tuple(sorted(kw.items())))
    if key not in CACHE:
        CACHE[key] = (s, C.classify_pass(s, s.records[0], **kw))
    return CACHE[key]


def test_claim_priority_and_runs():
    al = C._Alloc(None, bytes([0, 1, 1, 0, 2, 2, 2, 0, 3]))
    al.claim(0, 9, C.DECL_U, 'u')
    al.claim(1, 3, C.FIELD, 'f')
    assert list(al.code) == [C.DECL_U, C.FIELD, C.FIELD, C.DECL_U, C.DECL_U, C.DECL_U, C.DECL_U, C.DECL_U, C.DECL_U]
    al.claim(4, 5, C.DECL_U, 'forced', force=True)
    assert C._label_at(al, 1) == 'f' and C._label_at(al, 4) == 'forced'
    assert C._runs(al.data) == [(1, 3), (4, 7), (8, 9)]


@needs_data
def test_rows_add_up_and_cover_every_nonzero_byte():
    for name in ('r2_clrsz_64x64', 'r2_t0', 'r_ms4', 'r_dep_d32s8', 'r_tex_cube', 'r_mrt4'):
        s, c = cov(name)
        for r in c.rows:
            assert r.nonzero == r.field + r.opaque + r.unknown + r.walked + r.data, (name, r.role)
            assert r.declared_u <= r.unknown
        # independent count of the command words
        rec = s.records[0]
        head, user, trailer = U.split_command(rec)
        want = {'hdr': len(head) - head.count(0), 'user': len(user) - user.count(0), 'trailer': len(trailer) - trailer.count(0)}
        got = {r.role: r.nonzero for r in c.rows}
        for k, v in want.items():
            assert got[k] == v, (name, k)
        # independent count over every allocation named by a row
        for r in c.rows:
            if r.role in want:
                continue
            ranges = [x for x in c.ranges if x.role == r.role]
            assert sum(x.end - x.start for x in ranges) == r.nonzero


@needs_data
def test_command_words_are_all_declared_fields():
    """header, user block and trailer: every bit is a declared field, so nothing is unclaimed; the unknown bytes sit in declared U fields"""
    for name in ('r2_t0', 'r_ms8', 'r_dep_d16'):
        s, c = cov(name)
        for r in c.rows:
            if r.role in ('hdr', 'user', 'trailer'):
                assert r.unknown == r.declared_u, (name, r.role)
                assert r.field > 0


@needs_data
def test_fast_clear_pass():
    s, c = cov('r2_clrsz_64x64')
    rows = {r.role: r for r in c.rows}
    assert rows['L0'].field == rows['L0'].nonzero > 0 and 'stream' in rows['L0'].structs
    assert rows['L4'].field == rows['L4'].nonzero > 0 and 'ppp record' in rows['L4'].structs
    assert rows['D4'].field == 4 and 'ScissorEntry' in rows['D4'].structs
    assert 'D0Clear' in rows['D0'].structs and 'AttachSet1' in rows['D1'].structs
    assert rows['D2'].opaque == rows['D2'].nonzero > 0 and rows['D3'].opaque > 0
    assert rows['RT0'].data == rows['RT0'].nonzero > 0
    assert 'D5' in rows and 'D10' in rows


@needs_data
def test_walked_when_the_stream_decoder_is_not_used():
    s, c = cov('r2_t0', use_stream=False)
    rows = {r.role: r for r in c.rows}
    assert rows['L0'].walked == rows['L0'].nonzero > 0 and rows['L0'].field == 0
    assert rows['L4'].walked > 0


@needs_data
def test_logical_roles_follow_the_pass_not_the_pool_order():
    # the compute prelude of these passes shifts the pool numbering: the end-of-tile blocks sit in the capture's D10 / D9 but are the pass's D3
    for name in ('r3_rt_frag', 'r3_tess_gpu_factors'):
        s, c = cov(name)
        roles = [r.role for r in c.rows]
        assert 'D3' in roles and roles.count('D3') == 1, (name, roles)


@needs_data
def test_stale_pool_bytes_are_not_hidden():
    s, c = cov('r3_rt_frag')
    assert any(x.cls == 'unknown' for x in c.ranges)


@needs_data
def test_scene_table_and_total():
    s, c = cov('r2_t0')
    t = c.total()
    lines = C.scene_table(c)
    assert lines[0].startswith('role') and lines[-1].startswith('total')
    assert t['nonzero'] == t['field'] + t['opaque'] + t['unknown'] + t['walked'] + t['data']
    assert str(t['nonzero']) in lines[-1]


@needs_data
def test_cli_prints_the_table(capsys):
    assert C.main([os.path.join(scenecache.ROOTS['3'], 'r2_t0')]) == 0
    out = capsys.readouterr().out
    assert 'D3' in out and 'total' in out and 'ScissorEntry' in out


@needs_data
def test_corpus_report_files(tmp_path):
    rows, ranges = C.corpus_report_with_bytes(str(tmp_path))
    n_scenes = len({sn for sn, r in rows})
    assert n_scenes == len(list(scenecache.iter_scenes()))      # scene names repeat across corpora: the report prefixes them with cN:
    cv = open(tmp_path / 'coverage.tsv').read().splitlines()
    assert cv[0].split('\t')[:6] == ['scene', 'role', 'nonzero_bytes', 'field', 'opaque', 'unknown']
    assert len(cv) == 1 + len(rows)
    for line in cv[1:]:
        f = line.split('\t')
        assert int(f[2]) == int(f[3]) + int(f[4]) + int(f[5]) + int(f[6]) + int(f[7])
    ur = open(tmp_path / 'unknown-ranges.tsv').read().splitlines()
    assert ur[0].split('\t') == ['role', 'offset_range', 'scenes', 'example_scenes', 'example_bytes']
    for line in ur[1:]:
        f = line.split('\t')
        assert re.match(r'0x[0-9a-f]+-0x[0-9a-f]+$', f[1]) and int(f[2]) >= 1 and f[3] and re.match(r'[0-9a-f]*$', f[4])
    # sorted by scene count, descending
    counts = [int(l.split('\t')[2]) for l in ur[1:]]
    assert counts == sorted(counts, reverse=True)

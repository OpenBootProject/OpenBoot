# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""layout.py (M2): the role vocabulary, the capture-role mapping, the pool model."""
import pytest

import decode as DEC
import layout as L
from corpus import needs_data, scene3

EXPECTED = {'XL0': 'VA0', 'X10000000000': 'USC_HEAP', 'X10000018000': 'CONST_TABLE', 'X10000040000': 'ETAB', 'X10000058000': 'DRVPOOL58', 'L0': 'STREAM', 'L1': 'SCRATCH_LOW0',
            'L2': 'SCRATCH_LOW1', 'L3': 'DRAWREC', 'L4': 'STATE', 'L5': 'CTXSW', 'RT0': 'RT_COLOR0', 'X10000090000': 'PIPE_HEAP', 'D0': 'DESC', 'D1': 'ATTACH', 'D2': 'ESL_V',
            'D3': 'ESL_F', 'D4': 'SCISSOR', 'D5': 'BIND', 'D6': 'SCRATCH_HIGH0', 'D7': 'SCRATCH_HIGH1', 'D8': 'SCRATCH_HIGH2', 'D9': 'SCRATCH_HIGH3', 'D10': 'DEPTHBIAS'}


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_tri', 'r2_t_vp'])
def test_capture_roles_map_to_the_vocabulary(name):
    s = scene3(name)
    p = DEC.decode_pass(s, canonical=True)
    assert p.rolemap == EXPECTED


@needs_data
def test_the_vocabulary_is_stable_where_the_pool_numbering_shifts():
    """the capture numbers pools in allocation order (a depth pass puts RT / pools elsewhere); the vocabulary names them by what they hold"""
    s = scene3('r_dep_d32')
    p = DEC.decode_pass(s, canonical=True)
    roles = set(p.rolemap.values())
    assert {'STREAM', 'STATE', 'ATTACH', 'ESL_F', 'ESL_V', 'DESC', 'CTXSW'} <= roles
    assert 'RT_DEPTH' in roles or 'RT_COLOR0' in roles


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_tri'])
def test_canonical_decode_encodes_to_the_captured_bytes(name):
    """renaming roles changes no byte: the canonical pass at the capture's own map (in the vocabulary) is the capture"""
    s = scene3(name)
    p0 = DEC.decode_pass(s)
    p1 = DEC.decode_pass(s, canonical=True)
    i0 = DEC.encode_pass(p0, DEC.scene_addr_map(s))
    i1 = DEC.encode_pass(p1, L.canon_addr_map(s, p1.rolemap))
    assert i0.command == i1.command
    assert {p1.rolemap[r]: m for r, m in i0.allocs.items()} == i1.allocs
    assert DEC.diff_pass(p1, p1) == []


@needs_data
@pytest.mark.parametrize('name', ['r2_t0', 'r_tri', 'r2_t_vp'])
def test_layout_reproduces_the_pool_addresses_of_macos(name):
    s = scene3(name)
    p = DEC.decode_pass(s, canonical=True)
    cap = L.canon_addr_map(s, p.rolemap)
    rt = [a for a in s.allocs if a.role == 'RT0'][0]
    lay = L.Layout([('RT_COLOR0', rt.size)])
    m = lay.addr_map()
    assert {r: v for r, v in m.items()} == {r: cap[r] for r in m}
    assert set(cap) - set(m) == set()          # every allocation of the capture is a role of the layout


def test_semantic_placements_are_pinned():
    m = L.Layout([('RT_COLOR0', 0x8000)]).addr_map()
    assert m[L.VA0] == 0 and m[L.USC_HEAP] == 1 << 40


def test_layout_bump_alignment_and_overflow():
    lay = L.Layout([('RT_COLOR0', 0x8000)])
    assert lay.reserve(L.ESL_F, 0x170, 0x80, 'a') == 0
    assert lay.reserve(L.ESL_F, 0x170, 0x80, 'b') == 0x180
    assert lay.reserve(L.ESL_F, 0x10, 0x80, 'c') == 0x300
    with pytest.raises(L.LayoutError):
        lay.reserve(L.ESL_F, 0x8000, 1, 'too big')
    lay.fixed(L.CTXSW, 0x1e80, 0x28, 'viewport')
    with pytest.raises(L.LayoutError):
        lay.fixed(L.CTXSW, 0x1e90, 0x28, 'overlap')
    assert [o.key for o in lay.objects_of(L.ESL_F)] == ['a', 'b', 'c']

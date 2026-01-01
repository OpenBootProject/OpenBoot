# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shifted-address test (m1 review finding 23, task E): decode with the capture's map, encode with a DIFFERENT map (every role moved by its own distinct offset), decode the
image again with the new map, and compare; the relocation sites of encode are exactly the address-valued fields; no capture VA survives in the encoded bytes."""
import collections

import pytest

import decode as DEC
import shifted as SH
from corpus import needs_data, scene3
from passes import all_passes


def test_shifted_map_moves_every_role_by_its_own_offset():
    class A:
        def __init__(self, role, gpu, size): self.role, self.gpu, self.size = role, gpu, size
    class S:
        allocs = [A('XL0', 0, 0x10000), A('L0', 0x18000, 0x8000), A('L1', 0x28000, 0x8000), A('X1', 1 << 40, 0x30000), A('D0', (1 << 40) + 0x40000, 0x8000), A('D1', (1 << 40) + 0x50000, 0x8000)]
    m = SH.shifted_map(S)
    assert m['XL0'] == 0 and m['X1'] == 1 << 40
    moved = [m[a.role] - a.gpu for a in S.allocs if a.role not in ('XL0', 'X1')]
    assert len(set(moved)) == len(moved) and all(x and x % 0x10000 == 0 for x in moved)
    assert all(m[a.role] < (1 << 32) for a in S.allocs if a.gpu < (1 << 32)) and all(m[a.role] < (1 << 41) for a in S.allocs)
    ranges = sorted((m[a.role], m[a.role] + a.size) for a in S.allocs)
    assert all(a[1] <= b[0] for a, b in zip(ranges, ranges[1:]))


@needs_data
def test_a_shifted_pass_decodes_to_the_same_pass():
    s = scene3('r2_t0')
    p = DEC.decode_pass(s)
    img, p2, amap = SH.roundtrip(s, s.records[0], p)
    assert amap != DEC.scene_addr_map(s)
    assert DEC.diff_pass(SH.masked(p), SH.masked(p2), ignore=()) == []
    assert DEC.diff_pass(p, p2, ignore=()) != []         # the blob bytes themselves differ at the sites


@needs_data
def test_every_scene_survives_a_shifted_address_map():
    n = 0
    bad = []
    for name, s, r, p in all_passes():
        amap0 = DEC.scene_addr_map(s)
        img, p2, amap = SH.roundtrip(s, r, p)
        n += 1
        d = DEC.diff_pass(SH.masked(p), SH.masked(p2), ignore=())
        if d:
            bad.append((name, DEC.format_diff(d)[:3]))
            continue
        # the relocation sites of encode are exactly the address-valued fields
        want = SH.expected_site_fields(p)
        got = collections.Counter(st.field for st in img.sites)
        if want != got:
            bad.append((name, 'sites', sorted((want - got).items())[:4], sorted((got - want).items())[:4]))
        # no capture VA survives in the encoded bytes
        sv = SH.survivors(s, img, amap)
        if sv:
            bad.append((name, 'survivors', sv[:3]))
    assert n >= 271
    assert not bad, bad[:6]

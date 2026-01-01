# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Defaults (m1 fix pass, task D): an object built from ONLY its non-default fields reproduces the captured bytes, and the fields that are not constant
over the corpus are listed (inventory/varying-fields.tsv)."""
import os
import struct

import pytest

import varying
from corpus import needs_data
from passes import all_passes
import decode as DEC


_BASE = {}


def _minimal(obj):
    """the object rebuilt from the fields that differ from the struct default (nested structs recursively)"""
    cls = type(obj)
    base = _BASE.get(cls)
    if base is None:
        base = _BASE[cls] = cls()
    kw = {}
    for f in cls.fields():
        v = getattr(obj, f['name'])
        if f['kind'] == 'struct':
            if f['count']:
                sub = [_minimal(o) for o in v]
                if any(s != b for s, b in zip(sub, getattr(base, f['name']))):
                    kw[f['name']] = sub
            else:
                m = _minimal(v)
                if m != getattr(base, f['name']):
                    kw[f['name']] = m
        elif v != getattr(base, f['name']) or type(v) is not type(getattr(base, f['name'])):
            kw[f['name']] = v
    return cls(**kw)


@needs_data
def test_objects_built_from_their_non_default_fields_reproduce_the_bytes():
    n = 0
    seen = {}
    for name, s, r, p in all_passes():
        amap = DEC.scene_addr_map(s)
        for ctx, o in varying.objects_of(p):
            m = _minimal(o)
            assert m == o, (name, ctx)
            assert m.pack(amap) == o.pack(amap), (name, ctx)
            n += 1
            seen[type(o).NAME] = seen.get(type(o).NAME, 0) + 1
    assert n > 10000 and len(seen) > 40


@needs_data
def test_constant_fields_carry_their_constant_as_default():
    """a field that takes one value in every instance of a struct that occurs in at least 10 scenes has that value as its default (scalars; arrays with equal elements)"""
    vals, occurs, meta = varying.fields((n, p) for n, s, r, p in all_passes())
    bad = []
    for (sn, fn), d in sorted(vals.items()):
        f = meta[(sn, fn)]
        if f['kind'] == 'address' or len(d) != 1 or len(occurs[sn]) < 10:
            continue
        cls = [c for m in (varying.packrt,) for c in ()] or None
        (k, scenes), = d.items()
        if f['count']:
            if len(set(k)) != 1:
                continue
            k = k[0]
        import gen.agx3_pack as P, gen.agx3_user_pack as U, gen.agx3_desc_pack as D
        c = (P.ALL_STRUCTS.get(sn) or U.STRUCTS.get(sn) or D.ALL_STRUCTS.get(sn))
        dflt = getattr(c(), fn)
        if f['count']:
            dflt = dflt[0]
        if varying._key(dflt) != k:
            bad.append((sn, fn, k, varying._key(dflt)))
    assert not bad, bad[:10]


@needs_data
def test_non_constant_fields_are_listed(tmp_path):
    ps = [(n, p) for n, s, r, p in all_passes()]
    rows = varying.write_tsv(ps, str(tmp_path / 'v.tsv'))
    assert len(rows) > 100
    assert all(r[3] >= 2 and r[2] in ('P', 'H', 'U') for r in rows)
    byfield = {(r[0], r[1]) for r in rows}
    # known varying and known constant fields
    assert ('PppFs', 'cf_binding_count') in byfield and ('UserBlock', 'sample_count') in byfield
    assert ('PppPassInit', 'unk_1') not in byfield and ('UserBlock', 'u17_w0') not in byfield
    # the real list for, written when the inventory directory exists
    out = os.environ.get('AGXGEN_VARYING_TSV', varying.DEFAULT_TSV)
    if os.path.isdir(os.path.dirname(out)):
        varying.write_tsv(ps, out)
        assert os.path.getsize(out) > 0


def test_non_indexed_draws_carry_u32_by_default():
    import gen.agx3_pack as P
    assert P.IndexListHeader().index_size == 'U32'
    assert struct.unpack('<I', P.IndexListHeader(primitive='Triangles', has_count=True, has_instances=True, has_start=True, has_extra=True).pack())[0] == 0x69c40600

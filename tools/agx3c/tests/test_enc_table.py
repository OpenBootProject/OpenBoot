# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S3: the table model (enc/table.py) and the provenance of its data files."""
import hashlib
import os
import re

import pytest

from tools.agx3c.enc import table as T

DATA = T.DATA
SRC = '2026-11-21-agxgen'
FILES = ['agx3-encodings.tsv', 'agx3-encodings.forms.tsv', 'agx3-encodings.verify.tsv']


def sha(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()


def provenance():
    out = {}
    for ln in open(os.path.join(DATA, 'PROVENANCE.txt')):
        if ln.startswith('#') or not ln.strip():
            continue
        name, digest, mtime, src = ln.split()
        out[name] = (digest, src)
    return out


def test_provenance_header_matches_the_copies():
    p = provenance()
    assert sorted(p) == sorted(FILES)
    for f in FILES:
        assert sha(os.path.join(DATA, f)) == p[f][0], f


@pytest.mark.parametrize('f', FILES)
def test_copies_equal_the_source_when_the_source_is_present(f):
    src = os.path.join(SRC, f)
    if not os.path.exists(src):
        pytest.skip('source %s absent (the copy in enc/data is authoritative)' % src)
    assert sha(src) == sha(os.path.join(DATA, f)), 'source changed: re-copy, update data/PROVENANCE.txt and re-run the status script'


def test_table_counts_match_the_readme():
    t = T.default_table()
    assert len(t.ids) == 84
    assert sum(len(v) for v in t.ids.values()) == 988
    assert len(T.load_forms()) == 486
    assert len(T.load_verify()) == 84


def test_variants_sorted_shortest_first_and_lengths_even():
    for op, vs in T.default_table().ids.items():
        keys = [(v.fi, v.length, v.index) for v in vs]
        assert keys == sorted(keys), op
        assert all(2 <= v.length <= 18 and v.length % 2 == 0 for v in vs), op


def test_opcode_value_is_inside_its_mask_and_equals_base_there():
    for op, vs in T.default_table().ids.items():
        for v in vs:
            assert v.opval & ~v.opmask == 0
            assert v.base & v.opmask == v.opval, (op, v.index)


def test_operand_count_is_the_same_in_every_variant_of_an_id():
    t = T.default_table()
    for op, vs in t.ids.items():
        assert len({v.nops for v in vs}) == 1, op


def test_every_forms_tuple_has_the_arity_of_its_id():
    t = T.default_table()
    for (op, key) in T.load_forms():
        assert len(key) == t.arity(op), (op, key)


def test_field_kinds_are_known_and_registers_have_domains():
    for vs in T.default_table().ids.values():
        for v in vs:
            for f in v.fields:
                if isinstance(f, T.Field):
                    assert f.kind in ('imm', 'reg', 'uexpr', 'table')
                    if f.kind == 'reg':
                        assert f.dom and f.hbits >= 0     # hbits 0: the variant fixes the register (domain {0})
                    if f.kind == 'imm':
                        assert f.mask >= 0


def test_design_table_ids_are_all_in_the_table():
    from tools.agx3c.enc.decode import DESIGN_IDS
    t = T.default_table()
    assert DESIGN_IDS <= set(t.ids)

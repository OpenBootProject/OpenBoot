# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Own encoder against the black box, instruction by instruction (asm/compare.py): classes same / own-refuses / DIFFERENT.
Skips when the tool is absent or the hand-over directory (outside the repository) is."""
import os
from collections import Counter

import pytest

from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import kernelbytes as observation

ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or 'black box present'),
              pytest.mark.skipif(not os.path.isdir(observation.HANDOVER), reason='hand-over directory %s absent' % observation.HANDOVER)]


@pytest.fixture(scope='module')
def rows():
    from tools.agx3c.asm import compare as C
    return C.all_rows_final()


def test_no_instruction_is_encoded_differently_by_a_table_usable_id(rows):
    """DIFFERENT would be a table error (own bytes with confidence exact / table-usable that differ from the black box): none"""
    assert [r for r in rows if r.cls == 'DIFFERENT'] == []


def test_class_counts(rows):
    ho = [r for r in rows if not r.kernel.startswith('ktab:')]
    kt = [r for r in rows if r.kernel.startswith('ktab:')]
    assert Counter(r.cls for r in ho) == Counter({'same': 270, 'own-refuses': 226})
    assert Counter(r.cls for r in kt) == Counter({'same': 1842, 'own-refuses': 617})
    assert len(ho) == 496 and len(kt) == 2459


def test_refusals_are_the_gate_or_a_source_register_outside_the_need_domain(rows):
    from tools.agx3c.asm import compare as C
    props = Counter()
    for r in rows:
        if r.cls == 'own-refuses':
            p = C.refusal_property(r.own)
            props['gate' if p.startswith('id not table-usable') else 'source register outside the need domain' if 'outside the need domain' in p else p] += 1
    assert props == Counter({'gate': 761, 'source register outside the need domain': 82}), props


def test_gate_off_the_table_differs_from_the_black_box_only_in_ids_with_failures():
    """the reason for the gate: without it 171 of 2459 corpus instructions come out different (all in ids that verify.tsv lists with failures)"""
    from tools.agx3c.asm import compare as C
    from tools.agx3c.enc import encode as E
    enc = E.default_encoder()
    rows = C.ktab_rows(enc, 'generic', False)
    diff = [r for r in rows if r.cls == 'DIFFERENT']
    assert len(diff) == 171
    assert all(not enc.table_usable(r.op) for r in diff)


def test_tsv_rows_have_every_column(rows, tmp_path):
    from tools.agx3c.asm import compare as C
    p = tmp_path / 'x.tsv'
    C.write_tsv(rows, str(p))
    lines = [l for l in p.read_text().splitlines() if not l.startswith('#')]
    assert lines[0].split('\t') == ['kernel', 'index', 'id', 'operands', 'blackbox_hex', 'own_hex_or_refusal', 'class', 'confidence']
    assert len(lines) == 1 + len(rows) and all(len(l.split('\t')) == 8 for l in lines)

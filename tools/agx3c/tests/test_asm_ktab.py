# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""(c) The black box against the 223 hardware-run kernels (asm/ktabcheck.py), and the own encoder on the black box's clean operands (numbers).
Instruction by instruction through the tool with a cache (cold cache: a few minutes, warm: seconds). Skips when the tool is absent."""
import re
from collections import Counter

import pytest

from tools.agx3c.asm import blackbox as B
from tools.agx3c.enc import encode as E

ok, why = B.available()
pytestmark = pytest.mark.skipif(not ok, reason=why or 'black box present')


@pytest.fixture(scope='module')
def rows():
    from tools.agx3c.asm import ktabcheck as KC
    return KC.collect()


def test_black_box_reproduces_the_hardware_bytes_from_its_own_dis(rows):
    """dis of the REAL bytes -> one line per instruction -> assembled again: 2400 of 2459 instructions are byte-exact; the 59 others are all id 12715 (ldimm of a small value) that the
    corpus holds in its 8-byte form while the tool, like Apple's emitter, emits the canonical 2 bytes. 173 of 223 kernels are byte-exact whole."""
    from tools.agx3c.asm import ktabcheck as KC
    s = KC.summarize(rows)
    assert (s['kernels'], s['instructions']) == (223, 2459)
    assert (s['dis_instr_exact'], s['dis_kernels_exact'], s['dis_refused']) == (2400, 173, 0)
    bad = [r for r in rows if r.dis_bytes != r.real]
    assert len(bad) == 59 and {r.op for r in bad} == {12715} and all(len(r.real) == 8 and len(r.dis_bytes) == 2 for r in bad)


def test_the_interpreters_exemplar_text_is_noisier_than_the_dis(rows):
    """the exemplar operand text of the interpreter's decoder: 2371 of 2459 exact (161 kernels), 21 refused by the tool (`?` operands); where it differs and dis is exact:
    14206 9, 10919 5, 12634 3, 10915 3, 11082 2, 12667 2 and one each of 11758 17339 12299 17333 11080"""
    from tools.agx3c.asm import ktabcheck as KC
    s = KC.summarize(rows)
    assert (s['ex_instr_exact'], s['ex_kernels_exact'], s['ex_refused']) == (2371, 161, 21)
    better = Counter(r.op for r in rows if r.exemplar_bytes != r.real and r.dis_bytes == r.real)
    assert better == Counter({14206: 9, 10919: 5, 12634: 3, 10915: 3, 11082: 2, 12667: 2, 11758: 1, 17339: 1, 12299: 1, 17333: 1, 11080: 1})
    # the other way round: the tool's dis names a layout sibling (14209 / 13237) where the interpreter names the original id; both assemble to the same bytes... except the exemplar is exact
    worse = Counter(r.op for r in rows if r.exemplar_bytes == r.real and r.dis_bytes != r.real)
    assert sum(worse.values()) == 59 - sum(1 for r in rows if r.dis_bytes != r.real and r.exemplar_bytes != r.real)


def test_black_box_numbers_of_the_own_encoder_under_the_zero_mismatch_rule(rows):
    """operands = the black box's dis of the real bytes (clean: no `?`), reference = the real bytes. The delivery's own check of its table is 2215 exact + 59 with length + 185 fail:
    the port of the table reproduces it exactly (generic, lenient, no gate). With the gate (table-usable ids only, table only): 1783 exact + 59 with length, 617 refused, 0 wrong."""
    enc = E.default_encoder()
    toks = []
    for r in rows:
        m = re.match(r'op(\d+)\s*(.*)$', r.dis)
        toks.append((int(m.group(1)), [t.strip() for t in m.group(2).split(',')] if m.group(2).strip() else [], r.real))

    def run(mode, restrict, strict):
        c = Counter()
        for op, tk, real in toks:
            c['total'] += 1
            try:
                x = enc.encode(op, tk, mode, strict=strict, restrict=restrict)
            except E.Unencodable:
                c['refused'] += 1
                continue
            if x.data == real:
                c['exact'] += 1
                continue
            try:
                if enc.encode(op, tk, mode, length=len(real), strict=strict, restrict=restrict).data == real:
                    c['with_length'] += 1
                    continue
            except E.Unencodable:
                pass
            c['bad'] += 1
        return dict(c)
    assert run('generic', False, False) == {'total': 2459, 'exact': 2215, 'with_length': 59, 'bad': 185}
    assert run('generic', True, True) == {'total': 2459, 'exact': 1783, 'with_length': 59, 'refused': 617}
    assert run('exact-first', True, True) == {'total': 2459, 'exact': 2400, 'with_length': 59}

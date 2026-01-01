# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The render validator (frag/validate.py): the render-specific rules and the existing checks on listings of render programs."""
import pytest

from test_s1a_common import REEMIT, CAP, agx3c_bin, frag_bin  # noqa: F401
from tools.agx3c.frag import validate as V

GOOD = '\n'.join(CAP.snapshot()['programs']['code/691bc61bec028d0a']['listing']) + '\n'
VARY = '\n'.join(CAP.snapshot()['programs']['code/e903c53751da5bb3']['listing']) + '\n'


def rules(text, **kw):
    return sorted({f.rule for f in V.check(text, **kw)})


def test_captured_programs_pass_the_render_rules():
    for item in REEMIT.values():
        text = '\n'.join(CAP.snapshot()['programs'][item[0]]['listing']) + '\n'
        assert V.check(text, bytes.fromhex(CAP.snapshot()['programs'][item[0]]['main'])) == [], item


def test_captured_programs_pass_the_existing_checks(frag_bin):
    for item in REEMIT.values():
        text = '\n'.join(CAP.snapshot()['programs'][item[0]]['listing']) + '\n'
        assert V.existing_checks(text, str(frag_bin)) == [], item


def mutate(text, old, new):
    assert old in text
    return text.replace(old, new, 1)


def test_epilogue_rules():
    assert rules(mutate(GOOD, 'op14764 #0x0, #0x1, #0x200\n', '')) == ['epilogue']
    assert rules(mutate(GOOD, 'op14763 #0x0, #0x20c\n', '')) == ['epilogue']
    assert 'epilogue' in rules(mutate(GOOD, 'op14764 #0x0, #0x2, #0xc\n', 'op14764 #0x0, #0x2, #0xc\nop14764 #0x0, #0x2, #0xc\n'))
    swapped = mutate(mutate(GOOD, 'op14764 #0x0, #0x1, #0x200', 'XX'), 'op14764 #0x0, #0x2, #0xc', 'op14764 #0x0, #0x1, #0x200').replace('XX', 'op14764 #0x0, #0x2, #0xc')
    assert 'epilogue' in rules(swapped)


def test_output_count_and_mask():
    assert 'outputs' in rules(mutate(GOOD, 'op14763', 'op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0\nop14763'), nrt=1)
    assert 'outputs' in rules(mutate(GOOD, '#0xf0, #0x0, #0x1', '#0x30, #0x0, #0x1'))
    assert rules(GOOD, nrt=2) == ['outputs']


def test_first_instruction_flag():
    assert rules(mutate(GOOD, 'op10256 R0L, #0x40,', 'op10256 R0L, #0x0,')) == ['first']


def test_end_rules():
    assert 'end' in rules(GOOD + 'op706 #0x0\n')
    assert 'end' in rules(GOOD.replace('op706 #0x0', 'op14404 #0x0'))
    assert V.check(GOOD, b'\x0e\x00\x00') and 'end' in rules(GOOD, main_bytes=b'\x00\x00\x00')


def test_uniform_destination_and_stack_and_register_rules():
    assert 'noU' in rules(mutate(GOOD, 'op14763', 'op612 U0/4, #0x0, R0, #0x0\nop14763'))
    assert 'noU' in rules(mutate(GOOD, 'op14763', 'op12717 U2/4, #0x0, #0x300000, #0x3f000000\nop14763'))
    assert 'nostack' in rules(mutate(GOOD, 'op14763', 'op14982 R1, #0x800000, #0x2, #0x0, #0x800000\nop14763'))
    assert 'regs' in rules(mutate(GOOD, 'op14763', 'op574 R127, #0x0\nop14763'))


def test_existing_checks_catch_a_read_after_last_use_and_a_missing_wait(frag_bin):
    bad = mutate(VARY, 'op10246 R0L, #0x0, #0x4, R0, #0x10, R4, #0x10', 'op10246 R0L, #0x0, #0x4, R0, #0x10, R4, #0x10\nop10246 R0L, #0x0, #0x4, R0, #0x10, R4, #0x10')
    assert V.existing_checks(bad, str(frag_bin)), 'a register read after its last-use read must be found'
    pos = '\n'.join(CAP.snapshot()['programs']['code/b350b6bfe17f3b02']['listing']) + '\n'
    nowait = mutate(pos, 'op12104 R0, #0x1000020,', 'op12104 R0, #0x20,')
    assert V.existing_checks(nowait, str(frag_bin)), 'a read of a pending rld result without its wait bit must be found'


def test_the_stack_reload_gap_rule_applies_to_a_render_listing(frag_bin):
    """spill-validate refuses a reload within the gap after the store of its web (k25: hardware distance 1 failed, 5 passed; default gap 4): the same check runs on render listings;
    and a stack instruction in a render program is a finding of its own (no captured fragment program spills)"""
    from test_s6_negative import vreload, vstore
    fill = 'op12715 R3, #0x0, #0x7\n'
    for dist, ok in ((1, False), (4, False), (5, True)):
        text = 'frame 4\nop12715 R0, #0x0, #0x1234\n' + vstore('0x2', 0, 0) + '\n' + fill * (dist - 1) + vreload(2, '0x2', 0) + '\n' + GOOD
        f = [x for x in V.existing_checks(text, str(frag_bin)) if x.rule == 'agx3c spill-validate']
        assert bool(f) == (not ok), (dist, f)
        if not ok:
            assert 'after its store' in f[0].message
    assert 'nostack' in rules(text)

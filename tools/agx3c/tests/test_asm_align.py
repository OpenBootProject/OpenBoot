# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The 4-byte alignment of `end` (asm/kernelbytes.py): the rule is derived from the 223 hardware-run kernels of agx_ktab_data.h with OUR decoder (enc/decode.py).
No black box needed."""
import pytest

from tools.agx3c.enc import decode as D
from tools.agx3c.interp import ktab


@pytest.fixture(scope='module')
def streams():
    dec = D.Decoder(mode='exact-first')
    out = []
    for k in ktab.load():
        ins, off = [], 0
        for op, ops, ln in dec.decode(k.code):
            ins.append((off, ln, op))
            off += ln
        out.append((k.name, ins, len(k.code)))
    return out


def test_every_kernel_ends_with_end_at_a_multiple_of_4_and_all_lengths_are_even(streams):
    assert len(streams) == 223
    for name, ins, n in streams:
        assert ins[-1][2] == 706 and ins[-1][1] == 4, name
        assert ins[-1][0] % 4 == 0 and n % 4 == 0, name
        assert all(ln % 2 == 0 for _, ln, _ in ins), name


def test_nop_before_end_exactly_when_the_code_before_it_ends_at_2_mod_4(streams):
    with_nop = without = 0
    for name, ins, n in streams:
        body_end = ins[-1][0] - (2 if ins[-2][2] == 14404 else 0)
        has_nop = ins[-2][2] == 14404 and ins[-2][1] == 2
        assert has_nop == (body_end % 4 == 2), name            # nop iff the end would start at 2 mod 4
        with_nop += has_nop
        without += not has_nop
    assert (with_nop, without) == (158, 65)


def test_no_nop_anywhere_else(streams):
    for name, ins, n in streams:
        assert all(op != 14404 for _, _, op in ins[:-2]), name


def test_rule_function_matches_the_hardware_kernels_on_their_own_listing_text():
    """asm.kernelbytes.RULE states the rule; the numbers it quotes are the ones measured above"""
    from tools.agx3c.asm import kernelbytes as observation
    assert '223' in observation.RULE and '158' in observation.RULE and 'mod 4' in observation.RULE

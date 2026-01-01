# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Operand roles of the instructions of fragment programs (pattern letters as interp/layout.py: d dest + flags next, s source + modifier next, S store data (flags next), # immediate, r SR name).

`interp/layout.py` stays as it is (compute): it has 3320 as 'd#s##', which is the wrong shape for the captured `op3320 R0, #0x20, #0x1, R0, #0x10` (d # # s #). The render ids and the
captured shapes of other ids used here are listed explicitly and take precedence."""
import os
import re
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
from tools.agx3c.interp import layout as _L  # noqa: E402

RENDER = {
    2550: 'd##', 3664: 'd#s##', 2559: 'd##', 3248: 'd#s#s###', 10246: 'd##s#s#', 10256: 'd####', 10248: 'd##s##', 10251: 'd##s#s#', 10245: 'd##s#',
    13971: 'S#######', 14764: '###', 14763: '##', 1028: 'd##s#', 3320: 'd##s#', 12416: 'd##s####', 14981: 'd#r#', 14980: 'd#r#',
}
PATTERN = dict(_L.LAYOUT)
PATTERN.update(RENDER)

# operands that are DATA of the program, not of the form: replaced when a capture's schedule is adopted for a program with other constants
DATA = {10256: {3, 4}, 10248: {5}, 12715: {2}}
# instructions whose relative order is observable (pixel order, store, end): kept as a chain
SIDE = {14764, 13971, 14763, 706}
RENDER_IDS = frozenset(RENDER) - {14980}

_REG = re.compile(r'^R(\d+)(?:_R\d+)*([LH]?)$')


def pattern(op, ntok):
    p = PATTERN.get(op)
    if p is None or len(p) != ntok:
        return None
    return p


def halves(tok):
    """register token -> list of half indices (2n = low, 2n + 1 = high); [] for anything that is not a general register"""
    m = re.match(r'^R(\d+)((?:_R\d+)*)([LH]?)$', tok.strip())
    if not m:
        return []
    n0 = int(m.group(1))
    nreg = 1 + m.group(2).count('_R')
    if nreg > 1:
        return [h for k in range(nreg) for h in (2 * (n0 + k), 2 * (n0 + k) + 1)]
    return [2 * n0] if m.group(3) == 'L' else [2 * n0 + 1] if m.group(3) == 'H' else [2 * n0, 2 * n0 + 1]


def is_reg(tok):
    return bool(re.match(r'^R\d+(?:_R\d+)*[LH]?$', tok.strip()))

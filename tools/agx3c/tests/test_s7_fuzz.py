# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 differential fuzz (tools/agx3c/fuzz7.py, `agx3c fuzz7`): random NIR programs -> back end (per-program register limit, spilling, raw-slot arguments, structured control flow)
-> listing -> STRICT interpreter, against the NIR evaluator's words. 300 programs by default; 10^4 with `-m slow`. Every program is compiled or refused with a one-line reason from the
known set; a mismatch is a failure (no mismatch is known at the time of writing; see the report for any xfail)."""
import json
import os
import re
import sys
from pathlib import Path

import pytest

from test_s1_common import agx3c_bin  # noqa: F401
from tools.agx3c import fuzz7

SCRATCH = Path('./scratch/agx3c-scratch-s7/pytest')
KNOWN = (r'out of registers even with spilling', r'unsupported: else arm at nest', r'unsupported: if with memory access in an arm inside a loop')


def check(t, n):
    print('\nfuzz7: %d programs x %d input sets: %d compiled (%d with spills, %d with kernel arguments, %d with a loop, largest frame %d words, largest program %d instructions), '
          '%d refused %s, %d mismatches' % (n, t['seeds_per_program'], t['ok'], t['spilled'], t['args'], t['loops'], t['frames'], t['max_instr'], t['refused_total'], t['refused'], len(t['mismatch'])))
    assert t['abort'] == 0
    assert t['ok'] + t['refused_total'] == n
    for r in t['refused']:
        assert any(re.search(k, r) for k in KNOWN), r
    assert t['mismatch'] == [], t['mismatch'][:5]
    assert t['spilled'] > t['ok'] // 4 and t['args'] > t['ok'] // 5 and t['loops'] > t['ok'] // 4


def test_fuzz7_default_300(agx3c_bin):
    t = fuzz7.run(0, 300, str(SCRATCH / 'f300'), jobs=8)
    check(t, 300)
    assert t['ok'] >= 240


@pytest.mark.slow
def test_fuzz7_10000(agx3c_bin):
    t = fuzz7.run(0, 10000, str(SCRATCH / 'f10000'), jobs=int(os.environ.get('AGX3C_JOBS', '16')))
    check(t, 10000)
    assert t['ok'] >= 8000

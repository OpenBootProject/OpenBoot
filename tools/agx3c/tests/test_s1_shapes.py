# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shape test (task S1.2, rewritten in fix pass 1): every instruction the back end emits for k01..k07 is looked up in the strict precedent database (asm/precedent.py: the black box `dis` of
the kernel-table kernels with a PASS / RETRY_PASS verdict; key = id, operand kinds, ENCODED LENGTH, modifier per operand position, wait / token fields, semantic immediates). The old test
compared (id, kinds) only, built its corpus from ALL 223 kernels (including failed ones) with our own decoder, and two of its census tests only printed.

What must hold: no instruction without a precedent of its id and kinds; the counts per verdict never get worse than tests/data/precedent_baseline.json (made deliberately by
`python3 -m tools.agx3c.asm.precedent baseline`); `copy` is reproduced exactly. Run with -s to print the table."""
import json
from pathlib import Path

import pytest

from test_s1_common import S1_KERNELS, agx3c_bin, compile_kernel  # noqa: F401
from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import precedent as P
from tools.agx3c.interp import decoder, ktab, textasm

ok, why = B.available()
pytestmark = pytest.mark.skipif(not ok, reason=why or "")
BASE = json.load(open(Path(__file__).resolve().parent / "data" / "precedent_baseline.json"))


def rows(agx3c_bin, k):
    text, _d, _r = compile_kernel(agx3c_bin, k)
    return P.tsv_rows(P.listing_bytes(text))


def test_every_emitted_instruction_has_a_precedent_of_its_id_and_kinds(agx3c_bin):
    for k in S1_KERNELS:
        bad = [r for r in rows(agx3c_bin, k) if r[3] == "no precedent"]
        assert bad == [], (k, bad[:3])


def test_verdict_counts_do_not_get_worse_than_the_baseline(agx3c_bin):
    for k in S1_KERNELS:
        s = P.summary_counts(P.listing_bytes(compile_kernel(agx3c_bin, k)[0]))
        b = BASE["compact"][k]
        print("%s: %s (baseline %s)" % (k, s, b))
        assert s["exact"] >= b["exact"] and s["none"] <= b["none"] and s["immediate_issues"] <= b["immediate_issues"] and s["modifier_issues"] <= b["modifier_issues"], (k, s, b)


def test_copy_is_reproduced_exactly(agx3c_bin):
    text, _d, _r = compile_kernel(agx3c_bin, "k01")
    hwk = ktab.by_name()["copy"]
    norm = lambda i: (i.op, [("R",) if o[0] == "R" else o for o in i.ops[1:]])     # register numbers differ (R0/R1 swapped)
    ours = [norm(i) for i in textasm.load(text) if i.op != 14980]
    theirs = [norm(i) for i in decoder.decode(hwk.code) if i.op != 14980]
    assert [o for o in ours if o[0] != 706] == [o for o in theirs if o[0] != 706]

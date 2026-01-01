# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5 shape test (rewritten in fix pass 1): every instruction the back end emits for k13..k22 is looked up in the strict precedent database (asm/precedent.py; see test_s1_shapes.py). The old
test compared (id, kinds) with a census that included passed REPLAYS (Apple code) and our own decoder; the database has the kernel-table kernels only, so a form that exists only in a replay
now shows as without precedent: that is the point (review F1). The ids new in S5 must have a precedent of their id and kinds EXCEPT those listed in KNOWN_NONE with the reason."""
import json
from pathlib import Path

import pytest

from test_s5_common import S5_KERNELS, agx3c_bin, compile_k, textasm  # noqa: F401
from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import precedent as P

ok, why = B.available()
pytestmark = pytest.mark.skipif(not ok, reason=why or "")
BASE = json.load(open(Path(__file__).resolve().parent / "data" / "precedent_baseline.json"))
NEW_IDS = {575, 11084, 13231, 13237, 13519, 13564, 13582, 14203, 14209, 14981, 15311, 16957, 17297, 17342, 17360, 466, 10914}
# (id, operand kinds) with no passed kernel-table kernel (only a replay or nothing): none for the S5 kernels today
KNOWN_NONE = {}


def verdicts(agx3c_bin, k):
    text, _d, _r = compile_k(agx3c_bin, k)
    return P.classify_bytes(P.listing_bytes(text))


def test_no_instruction_without_a_precedent_of_its_id_and_kinds(agx3c_bin):
    for k in S5_KERNELS:
        bad = {}
        for x, v in verdicts(agx3c_bin, k):
            if v.verdict == "no precedent":
                bad[(x.op, " ".join(P.kinds(x.toks)))] = v.detail
        for key in bad:
            assert key in KNOWN_NONE, (k, key, bad[key])


def test_new_ids_precedent_table(agx3c_bin):
    """printed with -s: per new id, how many instructions of S5 kernels have exact precedent / another length / another modifier"""
    seen = {}
    for k in S5_KERNELS:
        for x, v in verdicts(agx3c_bin, k):
            if x.op in NEW_IDS:
                seen.setdefault(x.op, {}).setdefault(v.verdict, 0)
                seen[x.op][v.verdict] += 1
    for op, d in sorted(seen.items()):
        print("op%-5d %s" % (op, d))
    assert set(seen) >= {575, 11084, 13231, 14203, 13519, 13564, 13582, 14981, 15311, 16957, 17297, 17342, 17360, 466, 10914}


def test_verdict_counts_do_not_get_worse_than_the_baseline(agx3c_bin):
    for k in S5_KERNELS:
        s = P.summary_counts(P.listing_bytes(compile_k(agx3c_bin, k)[0]))
        b = BASE["compact"][k]
        print("%s: %s (baseline %s)" % (k, s, b))
        assert s["exact"] >= b["exact"] and s["none"] <= b["none"] and s["immediate_issues"] <= b["immediate_issues"] and s["modifier_issues"] <= b["modifier_issues"], (k, s, b)

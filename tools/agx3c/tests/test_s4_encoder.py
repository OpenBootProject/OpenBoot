# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S4 how far does allocation alone move the compiler's output into the encodable set? For k01..k11 under each policy (trivial = the S1/S2
allocation, compact, corpus) the instructions are classified by the byte encoder (tools/agx3c/enc, the optional S1 path of test_s1_encoder.py):
exact / single-operand-proven / unverified-combination / REFUSED. The histogram is printed (-s) and written to $AGX3C_S4_SCRATCH/pytest/enc-histogram.txt.
The assertions are about the direction (corpus < compact <= trivial refusals), not about exact counts: the encoder's table is still growing."""
from collections import Counter

import pytest

from test_s1_encoder import HAVE, classify
from test_s4_common import K_ALL, SCRATCH, agx3c_bin, compile_any  # noqa: F401

if HAVE:
    from tools.agx3c.enc import encode as E

POLS = {"trivial": "--ra-policy=trivial", "compact": "--ra-policy=compact", "corpus": "--ra-policy=corpus"}
ORDER = ["exact", "single-operand-proven", "unverified-combination", "REFUSED"]


@pytest.mark.skipif(not HAVE, reason="tools/agx3c/enc is not importable")
def test_encoder_confidence_histogram_per_policy(agx3c_bin):
    out, tot, refusals = [], {}, {}
    for pol, flag in POLS.items():
        tot[pol] = Counter()
        out.append("policy %s" % pol)
        for k in K_ALL:
            text, _d, r = compile_any(agx3c_bin, "compile", k, flag)
            assert r.returncode == 0, r.stderr
            prog, _labels = E.parse_listing(text)
            c = Counter()
            for op, toks, ln, _f in prog:
                cls, _n, why = classify(op, toks)
                assert cls in ORDER
                c[cls] += 1
                if cls == "REFUSED":
                    refusals.setdefault(pol, Counter())[why[:70]] += 1
            tot[pol].update(c)
            out.append("  %s  %s" % (k, "  ".join("%s %d" % (n.split("-")[0], c[n]) for n in ORDER)))
        out.append("  total %s" % "  ".join("%s %d" % (n, tot[pol][n]) for n in ORDER))
    for pol in POLS:
        out.append("most common refusals under %s: %s" % (pol, refusals.get(pol, Counter()).most_common(4)))
    SCRATCH.mkdir(parents=True, exist_ok=True)
    (SCRATCH / "enc-histogram.txt").write_text("\n".join(out) + "\n")
    print("\n" + "\n".join(out))
    assert tot["corpus"]["REFUSED"] < tot["compact"]["REFUSED"] <= tot["trivial"]["REFUSED"]
    good = {p: tot[p]["exact"] + tot[p]["single-operand-proven"] for p in POLS}
    assert good["corpus"] > good["compact"] >= good["trivial"] - 10 and good["corpus"] > good["trivial"]

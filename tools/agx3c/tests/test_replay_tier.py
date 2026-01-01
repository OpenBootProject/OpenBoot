# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The second precedent tier (asm/precedent.py, tests/data/replay_precedent.json): each entry cites an analysis result (E19.x) of the open-questions list; a form is promoted only where the answer states
exactly it; the answer's `not passed` forms stay unpromoted; tier 1 is unchanged when replay is off."""
import json
import re
from pathlib import Path

import pytest

from tools.agx3c.asm import precedent as P

QFR = Path("the open-questions list")
DATA = json.loads(Path(P.REPLAY_PATH).read_text())


def ins(text, length):
    m = re.match(r"op(\d+)\s*(.*)$", text)
    return P.Ins(int(m.group(1)), tuple(t.strip() for t in m.group(2).split(",")), length)


def test_every_entry_cites_an_answer_and_quotes_it():
    assert DATA["entries"] and all(e["answer"] in ("E19.1", "E19.2", "E19.4", "E19.6") for e in DATA["entries"])
    for e in DATA["entries"]:
        assert e.get("quote") and e.get("shape_basis"), e
        assert (e.get("text") or (e.get("id") and e.get("kinds"))), e
        if e.get("promote", True) and not e.get("text"):
            assert e["length"], "a promoted shape entry states its length: %s" % e
    if QFR.exists():
        t = QFR.read_text()
        a = t[t.index("ANSWER (static analysis 3, 2026-11-21T15:41Z) to E19."):]
        for e in DATA["entries"]:
            tag = "* %s:" % e["answer"]
            assert tag in a, tag
            if e.get("kernel"):
                assert e["kernel"] in a, e
            for tok in re.findall(r"op\d+ #?[A-Za-z0-9_]+(?:, [#A-Za-z0-9_/]+)*", e.get("text", ""))[:1]:
                assert tok.split(",")[0] in t, tok


@pytest.mark.parametrize("text,length,tier1,tier2", [
    ("op12715 R8, #0x0, #0x3", 2, "other length", "replay precedent"),                                                       # E19.2
    ("op12715 R8, #0x0, #0x3", 8, "exact precedent", "exact precedent"),
    ("op14496 R2, #0x0, R6, #0x10, R2, #0x10", 4, "other length", "replay precedent"),
    ("op602 #0x80000000, FLAG0, #0x1", 6, "other length", "replay precedent"),                                              # E19.1
    ("op602 #0x80000000, FLAGTRUE, #0x1", 6, "other length", "other length"),                                              # the answer names FLAG0 only
    ("op13555 R1, #0x800000, #0x20000812, U4/8, #0x0, R0, #0x10, #0x0, #0x4", 14, "other modifier", "replay precedent"),     # E19.4
    ("op615 #0x2, #0x0, #0x80100000, R3, #0x10", 10, "no precedent", "no precedent"),                                      # E19.6: no length stated, not promoted
])
def test_promotion_only_where_the_answer_says(text, length, tier1, tier2):
    x = ins(text, length)
    assert P.classify(x).verdict == tier1
    v = P.classify(x, replay=True)
    assert v.verdict == tier2, v
    if tier2 == "replay precedent":
        assert re.search(r"replay precedent by analysis result \(E19\.\d, ", v.detail)


@pytest.mark.parametrize("text,length", [
    ("op13582 Rx4, #0x0, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4", 8),       # E19.2: only 14 B passes
    ("op13519 RL, #0x0, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4", 10),       # E19.2: 8 and 14 pass
    ("op14203 R1, #0x0, #0x20000812, #0x0, R0L, #0x0, #0x0, #0x4", 8),             # E19.2: only 14 B
])
def test_forms_the_answer_calls_not_passed_stay_unpromoted(text, length):
    assert P.classify(ins(text, length), replay=True).verdict in ("other length", "no precedent")


def test_tier_one_is_unchanged_when_replay_is_off():
    base = json.loads(Path(P.DB_PATH).read_text())
    x = ins("op12715 R8, #0x0, #0x3", 2)
    assert P.classify(x, base).verdict == "other length"
    assert P.load_db()["forms"] == base["forms"], "the augmented copy must not write into the tier-1 database"
    # an instruction with exact tier-1 precedent keeps its kernel-table citation under replay=True
    y = ins("op12715 R8, #0x0, #0x3", 8)
    assert P.classify(y, replay=True) == P.classify(y)


def test_summary_counts_with_replay_adds_a_column_only_then():
    from tools.agx3c.asm import blackbox as B
    ok, why = B.available()
    if not ok:
        pytest.skip(why)
    k6 = Path("./scratch/agxgen/k6/compact/k03.bin")
    if not k6.exists():
        pytest.skip("k6 absent")
    d = k6.read_bytes()
    a, b = P.summary_counts(d), P.summary_counts(d, replay=True)
    assert "replay" not in a and b["replay"] >= 2
    assert b["exact"] == a["exact"] and b["other_length"] + b["replay"] == a["other_length"]
    assert b["exact"] + b["replay"] + b["other_length"] + b["other_modifier"] + b["other_immediate"] + b["none"] == b["instructions"]

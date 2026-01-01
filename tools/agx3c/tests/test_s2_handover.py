# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The hand-over directory ./scratch/agxgen/k2 (k08..k11 listings + json, the unproven k12, three probes): files exist, the listings are the
compiler's current output, every probe runs on the interpreter with strict last use and reproduces its "expw_A", the structure
validator accepts the probes with --unproven (and rejects them without it), the json carries the kernel-table field names.
Skipped when the directory is absent (it is outside the repository)."""
import json
from pathlib import Path

import pytest

from test_s2_common import PROVEN_CF, agx3c_bin, compile_k, run_bin, run_words  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

K2 = Path("./scratch/agxgen/k2")
PROBES = ["e4_break_in_if", "e6_depth4_if", "e6_nested_loops"]

pytestmark = pytest.mark.skipif(not K2.is_dir(), reason="hand-over directory ./scratch/agxgen/k2 absent")


@pytest.mark.parametrize("k", PROVEN_CF)
def test_handed_over_listing_is_the_current_compiler_output(agx3c_bin, k):
    # S4: k2/ is the S2 hand-over with the trivial allocation; the S4 allocation is handed over in k2-ra/ (tests/test_s4_handover.py)
    text, _d, _r = compile_k(agx3c_bin, k, "--ra-policy=trivial", "--precedent=off")
    assert (K2 / (k + ".agx3s")).read_text() == text
    d = json.loads((K2 / (k + ".json")).read_text())
    assert d["name"] == k and d["bytes"] is None and d["cfg"]["nout"] == 64
    assert "inp" in d and "expw" in d and len(d["seeds"]) == 4


def test_k12_unproven_is_flagged():
    text = (K2 / "unproven" / "k12.agx3s").read_text()
    assert "; UNPROVEN" in text


@pytest.mark.parametrize("name", PROBES)
def test_probe_runs_and_matches_hypothesis_a(agx3c_bin, name):
    text = (K2 / "probes" / (name + ".agx3s")).read_text()
    d = json.loads((K2 / "probes" / (name + ".json")).read_text())
    assert text.startswith("; PROBE " + name) and "hypothesis A" in text and "hypothesis B" in text
    assert d["kind"] == "probe" and d["expw_A"] != d["expw_B"] and d["bytes"] is None
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    m, out = run_words(prog, d["inp"], nout=d["cfg"]["nout"], strict=True)
    assert out[:d["cfg"]["nout"]] == d["expw_A"] and not m.violations
    r = run_bin(agx3c_bin, "validate", K2 / "probes" / (name + ".agx3s"), "--waits", "--unproven")
    assert r.returncode == 0, r.stderr
    r = run_bin(agx3c_bin, "validate", K2 / "probes" / (name + ".agx3s"))
    assert r.returncode == 1                                   # without --unproven they are refused: they are not compiler output

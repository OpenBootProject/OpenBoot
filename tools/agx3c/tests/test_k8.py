# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""k8 (./scratch/agxgen/k8, asm/k8.py; skipped when absent): k7 (`--precedent=replay`) with the k25 fix. The listings are the compiler's current output under replay, the bytes are the black box's,
no listing has a store -> reload pair within the gap (statically and on the strict interpreter, also with the device model stack_lag = 4), k8 differs from k7 only in compact/k25 and compact/k26, the README
table (differs from k6 yes/no, inherited verdict, smallest distance) agrees with the files, and the k6 / k7 directories are untouched."""
import json
import re
from pathlib import Path

import pytest

from test_s2_common import agx3c_bin, compile_k  # noqa: F401
from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import k8 as K8
from tools.agx3c.interp import stackgap

R = {n: Path("./scratch/agxgen/" + n) for n in ("k6", "k7", "k8")}
ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or ""), pytest.mark.skipif(not (R["k8"] / "README.md").exists(), reason="k8 not generated: python3 -m tools.agx3c.asm.k8")]
LISTINGS = sorted(R["k8"].glob("*/*.agx3s"))
ID = lambda p: "%s/%s" % (p.parent.name, p.stem)    # noqa: E731
CHANGED_VS_K7 = {"compact/k25", "compact/k26"}      # the store -> reload gap: k25 (distance 1, hardware FAIL), k26 (distance 3)


def test_inventory_same_52_kernels_as_k7():
    assert [ID(p) for p in LISTINGS] == [ID(p) for p in sorted(R["k7"].glob("*/*.agx3s"))] and len(LISTINGS) == 52
    for p in LISTINGS:
        for ext in (".json", ".bin", ".hex", ".bytes.json", ".pipeline.json", ".precedent.tsv"):
            assert Path(str(p)[:-6] + ext).exists(), (p, ext)


@pytest.mark.parametrize("p", LISTINGS, ids=ID)
def test_no_pair_within_the_gap_and_k7_equality(p):
    t = p.read_text()
    d = stackgap.min_distance(t)
    assert d is None or d > stackgap.GAP, (p, d)
    k7 = R["k7"] / p.parent.name / p.name
    same = k7.read_text() == t
    assert same == (ID(p) not in CHANGED_VS_K7), ID(p)
    if same:
        assert (R["k7"] / p.parent.name / (p.stem + ".bin")).read_bytes() == p.with_suffix(".bin").read_bytes()
        assert json.loads(k7.with_suffix(".json").read_text()) == json.loads(p.with_suffix(".json").read_text())


@pytest.mark.parametrize("k", ["k25", "k26"])
def test_the_two_changed_kernels_are_the_compilers_current_output(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k, "--ra-policy=compact", "--precedent=replay", seeds=4)
    assert (R["k8"] / "compact" / (k + ".agx3s")).read_text() == text
    assert json.loads((R["k8"] / "compact" / (k + ".json")).read_text()) == d


def test_readme_table_agrees_with_the_files():
    t = (R["k8"] / "README.md").read_text()
    rows = {}
    for m in re.finditer(r"^\| (\w+/\w+) \| (PASS|FAIL) \| (yes|no) \| (yes|no) \| (yes|no) \| ([^|]+) \| ([-\d]+) \| ([-\d]+) \| (\d+) \| (\d+) \| (yes|no) \|$", t, re.M):
        rows[m.group(1)] = m.groups()[1:]
    assert set(rows) == {ID(p) for p in LISTINGS}
    for p in LISTINGS:
        hw, dl6, db6, dl7, verdict, st, dy, _stores, _fwd, lag4 = rows[ID(p)]
        k6l, k6b = R["k6"] / p.parent.name / p.name, R["k6"] / p.parent.name / (p.stem + ".bin")
        assert dl6 == ("no" if k6l.read_text() == p.read_text() else "yes")
        assert db6 == ("no" if k6b.read_bytes() == p.with_suffix(".bin").read_bytes() else "yes")
        assert dl7 == ("yes" if ID(p) in CHANGED_VS_K7 else "no")
        assert (hw == "FAIL") == (ID(p) == "compact/k25") and lag4 == "yes"
        assert verdict.startswith("inherits the k6 PASS") == (dl6 == "no" and db6 == "no" and hw == "PASS"), (ID(p), verdict)
        sd = stackgap.min_distance(p.read_text())
        assert st == ("-" if sd is None else str(sd)) and (dy == "-") == (sd is None)
        if sd is not None:
            assert int(dy) > stackgap.GAP
    assert rows["compact/k25"][4].startswith("k6 FAILED") and rows["compact/k26"][4].startswith("differs from k6")
    assert sum(1 for r in rows.values() if r[4].startswith("inherits")) >= 44


def test_old_sets_are_untouched_by_k8():
    k6, k7 = R["k6"], R["k7"]
    assert "k8" not in (k6 / "README.md").read_text()[:400]
    assert (k6 / "compact" / "k25.agx3s").read_text().splitlines()[5].startswith("op615") and stackgap.min_distance((k6 / "compact" / "k25.agx3s").read_text()) == 1
    assert stackgap.min_distance((k7 / "compact" / "k25.agx3s").read_text()) == 1          # k7 still carries the failing pair: it is the hardware record of what was generated


@pytest.mark.parametrize("p", [p for p in LISTINGS if ID(p) in CHANGED_VS_K7], ids=ID)
def test_forwarded_store_has_the_plain_modifier(p):
    """the forwarded store carries #0x0 (never the near hint #0x20, which no hardware kernel shows)"""
    t = p.read_text()
    assert not re.search(r"^op615 .*, #0x20  ;", t, re.M)
    assert re.search(r"^op615 .*, #0x0  ;", t, re.M)

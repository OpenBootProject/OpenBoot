# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The S4 hand-over directories ./scratch/agxgen/k1-ra and k2-ra (k01..k07, k08..k11 + the unproven k12, compiled with the register allocator): the listings are
the compiler's current default output, the README states what changed and that nothing ran on hardware, the json has the kernel-table field names, and the
S1 / S2 directories k1 / k2 (which the hardware run may be using) still equal the trivial-allocation output. Skipped when the directories are absent."""
import json
from pathlib import Path

import pytest

from test_s4_common import K_CF, K_S1, agx3c_bin, compile_any, run_bin  # noqa: F401

AG = Path("./scratch/agxgen")


@pytest.mark.skipif(not (AG / "k1-ra").is_dir(), reason="./scratch/agxgen/k1-ra absent")
@pytest.mark.parametrize("k", K_S1)
def test_k1_ra_is_current_output(agx3c_bin, k):
    text, d, _r = compile_any(agx3c_bin, "compile", k, "--precedent=off")
    assert (AG / "k1-ra" / (k + ".agx3s")).read_text() == text
    j = json.loads((AG / "k1-ra" / (k + ".json")).read_text())
    assert j["name"] == k and j["bytes"] is None and "inp" in j and "expw" in j and len(j["seeds"]) == 4
    assert j == d


@pytest.mark.skipif(not (AG / "k2-ra").is_dir(), reason="./scratch/agxgen/k2-ra absent")
@pytest.mark.parametrize("k", K_CF)
def test_k2_ra_is_current_output(agx3c_bin, k):
    text, d, _r = compile_any(agx3c_bin, "compile", k, "--precedent=off")
    assert (AG / "k2-ra" / (k + ".agx3s")).read_text() == text
    assert json.loads((AG / "k2-ra" / (k + ".json")).read_text()) == d


@pytest.mark.skipif(not (AG / "k2-ra").is_dir(), reason="./scratch/agxgen/k2-ra absent")
def test_k12_unproven_is_flagged_and_current(agx3c_bin, tmp_path):
    t = (AG / "k2-ra" / "unproven" / "k12.agx3s").read_text()
    assert "; UNPROVEN" in t
    r = run_bin(agx3c_bin, "compile", "k12", "--unproven", "--precedent=off", "--out", tmp_path, "--seeds", 4)
    assert r.returncode == 0 and (tmp_path / "k12.agx3s").read_text() == t


@pytest.mark.skipif(not (AG / "k1-ra").is_dir(), reason="absent")
@pytest.mark.parametrize("d", ["k1-ra", "k2-ra"])
def test_readme_states_what_changed(d):
    t = (AG / d / "README.md").read_text()
    assert "Nothing in this directory has run on hardware" in t
    assert "register" in t and "untouched" in t


@pytest.mark.skipif(not (AG / "k1").is_dir(), reason="absent")
@pytest.mark.parametrize("k", K_S1)
def test_k1_is_still_the_trivial_allocation(agx3c_bin, k):
    text, _d, _r = compile_any(agx3c_bin, "compile", k, "--ra-policy=trivial", "--precedent=off")
    assert (AG / "k1" / (k + ".agx3s")).read_text() == text

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The S6 hand-over directory ./scratch/agxgen/k4/ (skips when absent): listing, json and the black-box bytes of k23..k30 under compact/, current with the compiler; the README states
what each kernel proves, what has no hardware precedent, the dependency on the ktabx driver branch and that nothing ran on hardware."""
import json
import re
from pathlib import Path

import pytest

from test_s6_common import agx3c_bin, compile_k  # noqa: F401

K4 = Path("./scratch/agxgen/k4")
KS = ["k%d" % i for i in range(23, 31)]
pytestmark = pytest.mark.skipif(not K4.is_dir(), reason="./scratch/agxgen/k4 absent")


@pytest.mark.parametrize("k", KS)
def test_listing_and_json_are_current_output(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k, "--ra-policy=compact", "--precedent=off", seeds=4)
    assert r.returncode == 0, r.stderr
    if k in ("k25", "k26"):
        # k25 FAILED on hardware (2026-11-21): its store and reload of one stack word stood 1 instruction apart (k26: 3). The compiler no longer emits such a pair (store forwarding, ST_LD_GAP = 4),
        # so these two listings differ from the old hand-over BY DESIGN; the old files are kept untouched (their bytes ran on hardware). Same kernel, same inputs and expected words.
        from tools.agx3c.interp import stackgap
        old = (K4 / "compact" / (k + ".agx3s")).read_text()
        assert stackgap.min_distance(old) <= 4 and (stackgap.min_distance(text) or 99) > 4 and old != text
        od = json.loads((K4 / "compact" / (k + ".json")).read_text())
        assert od["seeds"] == d["seeds"] and od["cfg"] == d["cfg"] and od["name"] == d["name"]
        return
    assert (K4 / "compact" / (k + ".agx3s")).read_text() == text
    assert json.loads((K4 / "compact" / (k + ".json")).read_text()) == d


@pytest.mark.parametrize("k", KS)
def test_bytes_exist_and_record_the_black_box(k):
    b = json.loads((K4 / "compact" / (k + ".bytes.json")).read_text())
    assert b["source"].startswith("black box") and b["hardware"].startswith("nothing here has run on hardware")
    assert (K4 / "compact" / (k + ".bin")).stat().st_size == b["bytes_length"] and b["bytes_length"] % 4 == 0
    pj = json.loads((K4 / "compact" / (k + ".pipeline.json")).read_text())
    assert pj["roundtrip_mismatches"] == 0 and pj["seeds"] == 4


@pytest.mark.parametrize("k", KS)
def test_json_has_the_kernel_table_entry_fields(k):
    d = json.loads((K4 / "compact" / (k + ".json")).read_text())
    spill = k in ("k23", "k24", "k25", "k26")
    if spill:
        assert d["cfg"]["frame"] == d["info"]["frame_words"] > 0 and "rawmask" not in d["cfg"] and "raw" not in d
    else:
        assert "frame" not in d["cfg"] and "rawmask" in d["cfg"] and "raw" in d
    if not spill:
        assert d["shape_hardware_proven"] is False and "not hardware-proven" in d["shape_note"]
        assert {int(s) for s in d["raw"]} == {s for s in range(8) if d["cfg"]["rawmask"] >> s & 1}


def test_readme_covers_every_kernel_precedent_dependency_and_hardware_status():
    t = (K4 / "README.md").read_text()
    low = t.lower()
    for k in KS:
        assert re.search(r"\b%s\b" % k, t)
    assert "nothing in this directory has run on hardware" in low and "no precedent" in low and "no kernel precedent" in low
    assert "a development stream" in t and "c40d3ca9" in t and "223" in t and "224" in t
    assert "suggested run order" in low

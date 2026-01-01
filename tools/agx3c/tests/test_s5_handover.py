# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The S5 hand-over directory ./scratch/agxgen/k3/ (skips when absent): per policy a listing, json and the black-box bytes of every kernel, current with the compiler."""
import json
from pathlib import Path

import pytest

from test_s5_common import S5_KERNELS, agx3c_bin, compile_k  # noqa: F401

K3 = Path("./scratch/agxgen/k3")
pytestmark = pytest.mark.skipif(not K3.is_dir(), reason="./scratch/agxgen/k3 absent")


@pytest.mark.parametrize("policy", ["trivial", "compact"])
@pytest.mark.parametrize("k", S5_KERNELS)
def test_listing_and_json_are_current_output(agx3c_bin, policy, k):
    if policy == "trivial" and k == "k16":
        assert not (K3 / "trivial" / "k16.agx3s").exists()       # 126 registers are not enough for one register per value
        return
    text, d, r = compile_k(agx3c_bin, k, "--ra-policy=" + policy, "--precedent=off", seeds=4)
    assert r.returncode == 0, r.stderr
    assert (K3 / policy / (k + ".agx3s")).read_text() == text
    assert json.loads((K3 / policy / (k + ".json")).read_text()) == d


@pytest.mark.parametrize("policy", ["trivial", "compact"])
@pytest.mark.parametrize("k", [k for k in S5_KERNELS if k != "k16"] + ["k16"])
def test_bytes_exist_and_record_the_black_box(policy, k):
    if policy == "trivial" and k == "k16":
        return
    b = json.loads((K3 / policy / (k + ".bytes.json")).read_text())
    assert b["source"].startswith("black box") and b["hardware"].startswith("nothing here has run on hardware")
    assert (K3 / policy / (k + ".bin")).stat().st_size == b["bytes_length"]
    # every end is on a 4-byte boundary (alignment rule of docs/BYTES.md)
    assert b["bytes_length"] % 4 == 0
    pj = json.loads((K3 / policy / (k + ".pipeline.json")).read_text())
    assert pj["roundtrip_mismatches"] in (0, 6) and pj["seeds"] == 4


def test_readme_lists_every_kernel_and_what_has_no_hardware_precedent():
    t = (K3 / "README.md").read_text()
    for k in S5_KERNELS:
        assert k in t
    assert "nothing in this directory has run on hardware" in t.lower() and "no hardware precedent" in t.lower()

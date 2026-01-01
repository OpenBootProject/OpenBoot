# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, item E: the hand-over set ./scratch/agxgen/k6 (asm/k6.py, skipped when absent): the listings are the compiler's CURRENT default (strict precedent) output, the bytes are the black
box's, X.precedent.tsv is what the database says about those bytes, the README run order covers every kernel, and the older sets are untouched (no X.precedent.tsv written there)."""
import json
import re
from pathlib import Path

import pytest

from test_s2_common import compile_k, agx3c_bin  # noqa: F401
from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import kernelbytes as observation
from tools.agx3c.asm import precedent as P

K6 = Path("./scratch/agxgen/k6")
ok, why = B.available()
pytestmark = [pytest.mark.skipif(not ok, reason=why or ""), pytest.mark.skipif(not (K6 / "README.md").exists(), reason="k6 not generated: make handover-k6")]
LISTINGS = sorted(K6.glob("*/*.agx3s"))


def test_inventory():
    assert len(LISTINGS) >= 50
    for p in LISTINGS:
        base = str(p)[:-6]
        for ext in (".json", ".bin", ".hex", ".bytes.json", ".pipeline.json", ".precedent.tsv"):
            assert Path(base + ext).exists(), (p, ext)


@pytest.mark.parametrize("p", LISTINGS, ids=lambda p: "%s/%s" % (p.parent.name, p.stem))
def test_bytes_and_precedent_file_are_current(p):
    base = str(p)[:-6]
    rec = observation.bytes_record(str(p), root=str(K6))
    assert Path(base + ".bin").read_bytes() == rec["data"]
    assert json.loads(Path(base + ".bytes.json").read_text())["source"] == "black box agx3mcasm.py asm"
    rows = P.tsv_rows(rec["data"])
    lines = Path(base + ".precedent.tsv").read_text().splitlines()
    assert lines[0].startswith("index\tinstruction\tkey\tverdict") and len(lines) == len(rows) + 1
    assert [ln.split("\t")[3] for ln in lines[1:]] == [r[3] for r in rows]


@pytest.mark.parametrize("k", ["k%02d" % i for i in (1, 3, 9, 10, 13, 15, 22)])
def test_compact_listing_is_current_default_output(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k, "--ra-policy=compact", seeds=4)
    assert (K6 / "compact" / (k + ".agx3s")).read_text() == text
    assert json.loads((K6 / "compact" / (k + ".json")).read_text()) == d


def test_k25_listing_differs_from_k6_exactly_because_of_the_store_reload_gap(agx3c_bin):
    """k6's k25 (bytes run on hardware: FAIL, 116 of 128 words wrong, 2026-11-21) has its reload of stack word 1 one instruction after the store; the compiler now forwards the register
    (ST_LD_GAP = 4). The k6 files stay as they ran (they are the hardware record); the same kernel, inputs and expected words, a different listing: only the stack pair differs."""
    text, d, r = compile_k(agx3c_bin, "k25", "--ra-policy=compact", seeds=4)
    old = (K6 / "compact" / "k25.agx3s").read_text()
    assert text != old
    od = json.loads((K6 / "compact" / "k25.json").read_text())
    assert od["seeds"] == d["seeds"] and od["cfg"] == d["cfg"]
    o, n = old.splitlines(), text.splitlines()
    assert o[5].startswith("op615 #0x2,") and o[6].startswith("op14982 R0, #0x800000, #0x2,")            # k6: store, reload next to it
    assert n[5].startswith("op615 #0x2,") and not n[6].startswith("op14982")                          # now: no reload next to the store


def test_readme_run_order_covers_every_kernel_and_names_the_corrections():
    t = (K6 / "README.md").read_text()
    rows = re.findall(r"^\| (\d+) \| (\w+) \| (\w+) \|", t, re.M)
    assert len(rows) == len(LISTINGS)
    assert {(s, k) for _n, s, k in rows} == {(p.parent.name, p.stem) for p in LISTINGS}
    for needle in ("op602 #0x80000000", "op14203", "There are no bytes", "27", "black box chooses the encoded length"):
        assert needle in t, needle
    # no kernel without any precedent before one that has all its forms covered
    order = [(s, k) for _n, s, k in rows]
    assert order[0] == ("compact", "k01") and order[-1][0] == "unproven"


def test_older_sets_are_untouched():
    for d in ("k1", "k2", "k1-ra", "k2-ra", "k3", "k4", "k5"):
        base = K6.parent / d
        if base.is_dir():
            assert not list(base.rglob("*.precedent.tsv")), d

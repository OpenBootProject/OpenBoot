# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Twin bytes (asm/twin.py): X.own.bin / X.own.hex / X.own.bytes.json next to the black box's files in ./scratch/agxgen/k6 (k7 and k8), skipped when the set is absent.
The four proofs are recomputed from the written files; the black-box files are checked untouched (hash recorded in X.bytes.json)."""
import hashlib
import json
import re
from pathlib import Path

import pytest

from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import precedent as P
from tools.agx3c.asm import twin as TW

ok, why = B.available()
pytestmark = pytest.mark.skipif(not ok, reason=why or "")
SETS = [Path("./scratch/agxgen/k6"), Path("./scratch/agxgen/k7"), Path("./scratch/agxgen/k8")]
LISTINGS = [p for s in SETS if (s / "README.md").exists() for p in sorted(s.glob("*/*.agx3s"))]
SECTION = "Twin bytes (own encoder)"


def _id(p):
    return "%s/%s/%s" % (p.parent.parent.name, p.parent.name, p.stem)


@pytest.mark.parametrize("p", LISTINGS, ids=_id)
def test_black_box_files_untouched_and_twin_is_consistent(p):
    base = str(p)[:-6]
    bj = json.loads(Path(base + ".bytes.json").read_text())
    assert hashlib.sha256(Path(base + ".bin").read_bytes()).hexdigest() == bj["bytes_sha256"]
    readme = (p.parent.parent / "README.md").read_text()
    assert SECTION in readme
    if not Path(base + ".own.bin").exists():
        assert not Path(base + ".own.hex").exists() and not Path(base + ".own.bytes.json").exists()
        assert re.search(r"%s/%s.*twin not written" % (p.parent.name, p.stem), readme, re.S), "README must say that the twin of %s is not written" % p.stem
        return
    data = Path(base + ".own.bin").read_bytes()
    assert Path(base + ".own.hex").read_text().strip() == data.hex()
    js = json.loads(Path(base + ".own.bytes.json").read_text())
    assert js["bytes_sha256"] == hashlib.sha256(data).hexdigest() and js["bytes_length"] == len(data)
    assert all(js["proofs"]["proof%d" % i]["ok"] for i in (1, 2, 3, 4)) and js["proofs"]["ok"]
    assert all(e["source"] in (TW.OWN, TW.BB) and hashlib.sha256(bytes.fromhex(e["hex"])).hexdigest() == e["sha256"] for e in js["instructions"])
    assert sum(e["length"] for e in js["instructions"]) == len(data)
    assert len(data) % 4 == 0 and js["instructions"][-1]["op"] == 706 and js["instructions"][-1]["offset"] % 4 == 0
    # at least one long form, and only ids with zero mismatches are own-encoded
    own = [e for e in js["instructions"] if e["source"] == TW.OWN]
    assert any(e["length"] != e["black_box_length"] for e in own)
    enc = TW.enc()
    assert all(enc.table_usable(e["op"]) for e in own)
    # the control and the test differ only in the own-encoded instructions and the jump bytes: same listing instruction sequence
    assert [e["op"] for e in js["instructions"] if e["form"] != "inserted nop"] == [e["op"] for e in bj["instructions"] if not e["inserted"]]


@pytest.mark.parametrize("p", LISTINGS, ids=_id)
def test_proofs_recomputed_from_the_files(p):
    base = str(p)[:-6]
    if not Path(base + ".own.bin").exists():
        pytest.skip("no twin written")
    k = TW.load_kernel(base)
    tw = TW.load_twin(base)
    rec = TW.prove(k, tw, interp=len(k["items"]) < 400)
    assert rec["proof1"]["ok"], rec["proof1"]
    assert rec["proof2"]["ok"], rec["proof2"]
    assert rec["proof4"]["ok"], rec["proof4"]
    if len(k["items"]) < 400:
        assert rec["proof3"]["ok"], rec["proof3"]


def test_jumps_and_alignment_are_recomputed_for_the_twin():
    """kernels with a jump: the displacement in the twin is the byte distance to the target in the twin's layout (not the black box's)"""
    shown = 0
    for p in LISTINGS:
        base = str(p)[:-6]
        if not Path(base + ".own.bin").exists():
            continue
        k = TW.load_kernel(base)
        if not any(it.jump for it in k["items"]):
            continue
        js = json.loads(Path(base + ".own.bytes.json").read_text())
        dis = B.tool_dis(Path(base + ".own.bin").read_bytes())
        prog, labels = B.parse(TW.load_twin(base).listing)
        for i, (ln, dl) in enumerate(zip(prog, dis)):
            for t, d in zip(ln.tokens, dl.operands):
                if t.startswith("@"):
                    disp = int(d[1:], 0)
                    disp = disp - (1 << 64) if disp >> 63 else disp
                    tgt = labels[t[1:]]
                    want = (dis[tgt].offset if tgt < len(dis) else len(Path(base + ".own.bin").read_bytes())) - dis[i].offset
                    assert disp == want
                    shown += 1
    if not shown and not any(Path(str(p)[:-6] + ".own.bin").exists() for p in LISTINGS):
        pytest.skip("no twins")
    assert shown


def test_a_bad_twin_fails_the_proofs():
    """negative control: flip a displacement / replace an own-encoded instruction by a different one and the proofs must fail"""
    for p in LISTINGS:
        base = str(p)[:-6]
        if not Path(base + ".own.bin").exists():
            continue
        k = TW.load_kernel(base)
        tw = TW.load_twin(base)
        own = [e for e in tw.instrs if e["source"] == TW.OWN and e["length"] != e["black_box_length"]]
        if not own:
            continue
        e = own[0]
        data = bytearray(tw.data)
        data[e["offset"] + 2] ^= 0x40                        # a bit inside the operands of the first long form
        bad = TW.Twin(bytes(data), tw.instrs, tw.listing, tw.nop_inserted)
        rec = TW.prove(k, bad, interp=False)
        assert not rec["ok"]
        return
    pytest.skip("no twins")

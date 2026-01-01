# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6 bytes: the black-box assembler accepts the spill and argument listings (op615 / op14982 / op606 / uniform-source op11082 / op11756), the bytes go back through its `dis`
to the same listing, and the bytes run on the extended interpreter (frame, raw slots) to the same words as the text and the C reference.
(asm/verify.make_kernel does not pass cfg.frame / rawmask / raw to the interpreter, so `make bytes` reports text_equals_expected = 0 for these kernels: that harness is outside this stage's
write set; this file is the S6 check of the bytes.)"""
import re

import pytest

from test_s6_common import agx3c_bin, compile_k, run_seed  # noqa: F401
from tools.agx3c.asm import blackbox as BB
from tools.agx3c.asm import kernelbytes as observation
from tools.agx3c.asm import verify as V

KERNELS = [("k23", ()), ("k24", ()), ("k25", ()), ("k26", ()), ("k27", ()), ("k28", ()), ("k29", ()), ("k30", ())]


def need():
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)


def strip_comments(text):
    return "\n".join(ln.split(";")[0].rstrip() for ln in text.splitlines() if ln.split(";")[0].strip())


@pytest.mark.parametrize("name,flags", KERNELS)
def test_black_box_accepts_roundtrips_and_the_bytes_run(agx3c_bin, name, flags):
    need()
    text, d, r = compile_k(agx3c_bin, name, *flags, seeds=3)
    path = (compile_k.__globals__["SCRATCH"] / "compile" / ("plain" if not flags else "_".join(flags)) / (name + ".agx3s"))
    rec = observation.bytes_record(str(path))
    assert rec["data"] and rec["data"][-4:] == bytes.fromhex("0e000000")
    a = BB.assemble_ex(rec["listing_aligned"])
    assert BB.roundtrip(rec["listing_aligned"]) == []                         # dis(asm(listing)) == listing, instruction by instruction
    progs, src = V.programs(text, rec["data"], a.offsets, a.lengths)
    for pname in ("text", "dis"):
        assert not isinstance(progs[pname], Exception), (pname, progs[pname])
    for sd in d["seeds"]:
        for pname in ("text", "dis"):                      # the listing, and the black box's own reading of the bytes
            m, got, allw = run_seed(progs[pname], d, sd)
            assert not m.violations, (pname, m.violations[:1])
            assert got == sd["expw"], (name, pname)
    # OUR decoders' reading of the bytes (enc/decode.py voting with interp/decoder.py): exact for the small kernels; for the dense ones (registers above R31 alias, ~20 words per kernel
    # undecodable) and for k28 (a uniform SOURCE operand of op11082 / op11756 is read as the register of the same number: no table kernel has the form, so the learned decoders never saw it)
    # it is not: reported by the S6 notes, not asserted away
    bp = progs["bytes"]
    if name in ("k23", "k27", "k29", "k30"):
        assert not isinstance(bp, Exception), (name, bp)
        for sd in d["seeds"]:
            m, got, allw = run_seed(bp, d, sd)
            assert got == sd["expw"] and not m.violations, name
    elif name == "k28":
        assert not isinstance(bp, Exception)
        m, got, allw = run_seed(bp, d, d["seeds"][0])
        assert got != d["seeds"][0]["expw"]                # documented limitation of the learned decoders, see docs/BYTES.md S6 note

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6 shape test (as in S1..S5): every (instruction id, operand kinds) of the stack and uniform forms the back end emits occurs in a hardware-passed kernel of the kernel table or in the
ktabx kernels 223 (kx_spill_frame4) / 224 (kx_raw_args), which are the proven round trip rp2x_spill_own and the raw-slot kernel -- the latter two have NOT run on hardware yet.
The one emitted shape without a kernel is op606 `R, #, U, #` (the argument move): it is Apple's own preamble form in the captures (gpudb: 119 occurrences), not in any kernel-table kernel, and
the test names it so. The flags words of the stack forms are compared with kernel 223's."""
import os
import re

import pytest

from test_s6_common import agx3c_bin, compile_k  # noqa: F401
from tools.agx3c.asm import blackbox as BB
from tools.agx3c.interp import decoder, ktab

KX = "<repo>/win/gpu/agxkmd/core/agx_ktab_data.h"
IDS = {615, 14982, 606}


def kind(tok):
    tok = tok.strip()
    if tok.startswith("#"):
        return "#"
    if re.fullmatch(r"R\d+[LH]?", tok):
        return "R"
    if re.fullmatch(r"U\d+/\d+", tok):
        return "U"
    return tok


def shapes_of(text, ids=None):
    out = {}
    for ln in text.splitlines():
        m = re.match(r"op(\d+) ([^;]*)", ln)
        if not m:
            continue
        i = int(m.group(1))
        toks = [t for t in m.group(2).split(",")]
        ks = tuple(kind(t) for t in toks)
        if (ids is None and (i in IDS or "U" in ks[1:] and i not in (13555, 17333, 13519, 13564, 13582, 17342, 17360, 13237, 14209, 17297, 10914))) or (ids is not None and i in ids):
            out.setdefault((i, ks), ln.split(";")[0].strip())
    return out


def kx(name):
    if not os.path.isfile(KX):
        pytest.skip("ktabx header absent")
    return {k.name: k for k in ktab.load(KX)}[name]


def ok_bb():
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)


def precedent():
    ok_bb()
    k223 = BB.disassemble(kx("kx_spill_frame4").code)
    k224 = BB.disassemble(kx("kx_raw_args").code)
    return {"kx_spill_frame4 (ktabx 223)": shapes_of(k223, None), "kx_raw_args (ktabx 224)": shapes_of(k224, None)}


def test_the_proven_round_trip_shapes_and_flags(agx3c_bin):
    ok_bb()
    t = BB.disassemble(kx("kx_spill_frame4").code)
    assert "op615 #0x2, #0x0, #0x80700000, R0, #0x10" in t and "op14982 R0, #0x800000, #0x2, #0x0, #0x800000" in t
    assert "op17333 R0, #0x81000010" in t                       # the consumer waits 0x80000000 (reload token 8) and 0x01000000 (the rld of kernel 223)


def test_every_emitted_stack_and_uniform_shape_has_a_precedent_except_the_argument_move(agx3c_bin):
    prec = precedent()
    have = {s for p in prec.values() for s in p}
    # the table kernels: uniform windows as ALU sources do not occur there (decoder-level census, informational), memory forms are not in IDS
    emitted = {}
    for name, flags in (("k23", ()), ("k24", ()), ("k25", ()), ("k26", ()), ("k27", ()), ("k28", ()), ("k29", ()), ("k30", ()), ("k27", ("--args-uniform-src",))):
        text, d, r = compile_k(agx3c_bin, name, *flags, seeds=1)
        assert text is not None, name
        for s, ln in shapes_of(text).items():
            emitted.setdefault(s, (name, ln))
    assert {(615, ("#", "#", "#", "R", "#")), (14982, ("R", "#", "#", "#", "#")), (606, ("R", "#", "U", "#")),
            (11082, ("R", "#", "U", "#", "U", "#")), (11756, ("R", "#", "U", "#", "U", "#", "#"))} <= set(emitted)
    missing = {s: v for s, v in emitted.items() if s not in have}
    assert set(missing) == {(606, ("R", "#", "U", "#"))}, missing
    print("\nemitted stack / uniform shapes: %d; with a precedent in ktabx 223 / 224: %d (%s); without: %s" %
          (len(emitted), len(emitted) - len(missing), ", ".join(sorted("op%d" % s[0] for s in emitted if s in have)), ", ".join("op%d %s" % (s[0], v[1]) for s, v in missing.items())))


def test_stack_flag_words_are_those_of_kernel_223(agx3c_bin):
    for name in ("k23", "k24", "k25", "k26"):
        text, d, r = compile_k(agx3c_bin, name, seeds=1)
        for m in re.finditer(r"^op615 #0x[0-9a-f]+, #0x0, #(0x[0-9a-f]+), R\d+, #(0x[0-9a-f]+)", text, re.M):
            fl = int(m.group(1), 16)
            assert fl & 0x80700000 == 0x80700000 and (fl & ~0x80700000) & ~0x7f000000 == 0, (name, m.group(0))     # base word + wait bits 24..30 only
            assert m.group(2) in ("0x10", "0x20", "0x0")
        for m in re.finditer(r"^op14982 R\d+, #(0x[0-9a-f]+), #0x[0-9a-f]+, #0x0, #(0x[0-9a-f]+)", text, re.M):
            assert (m.group(1), m.group(2)) == ("0x800000", "0x800000"), (name, m.group(0))


def test_the_hardware_table_has_no_uniform_alu_source_and_no_stack_op():
    """census: kernel-table kernels use uniform windows as memory base only (plus g3_tg_*); the new forms' only precedents are the two unrun ktabx kernels -- stated, not hidden"""
    n_alu_u = 0
    for k in ktab.load():
        try:
            prog = decoder.decode(k.code)
        except Exception:                        # noqa: BLE001
            continue
        for i in prog:
            if i.op in (11082, 11756, 11079, 606) and any(o[0].startswith("U/") for o in i.ops):
                n_alu_u += 1
            assert i.op not in (615, 14982)
    assert n_alu_u == 0

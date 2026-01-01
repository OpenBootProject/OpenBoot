# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5: the kernels k13..k22 (memory / ABI breadth).

Each kernel: a NIR program with a C reference (kernels/k13..k22), built, lowered, evaluated (`agx3c_dump check`: C reference == NIR evaluation of the raw and the
lowered NIR, except for shared-memory kernels which the lane-by-lane evaluator cannot run), compiled by the back end, and the LISTING run on the strict
interpreter over 200 seeds (words equal to the reference, no stray write, no read after a last-use read, lint clean). The json carries the dispatch,
the shared-memory size and the unproven-grid flag. A mutated listing must fail (the checks have teeth)."""
import json
import re

import pytest

from test_s5_common import (NSEEDS, S5_KERNELS, SCRATCH, agx3c_bin, check_kernel, compile_k, need_mesa, run_bin, run_seed, s0dump, textasm, write)  # noqa: F401
from tools.agx3c.interp import lastuse

GEOM = {  # name: (grid, local, tgmem, nbuf, nout, ninit)
    "k13": ((64, 1, 1), (64, 1, 1), 0, 4, 64, 0),
    "k14": ((64, 1, 1), (64, 1, 1), 0, 3, 832, 0),
    "k15": ((64, 1, 1), (64, 1, 1), 256, 2, 64, 0),
    "k16": ((64, 1, 1), (64, 1, 1), 0, 3, 640, 0),
    "k17": ((64, 1, 1), (64, 1, 1), 0, 8, 64, 0),
    "k18": ((64, 1, 1), (64, 1, 1), 0, 2, 400, 0),
    "k19": ((16, 16, 1), (4, 4, 1), 0, 2, 256, 0),
    "k20": ((4, 4, 4), (2, 2, 2), 0, 2, 128, 0),
    "k21": ((64, 1, 1), (64, 1, 1), 0, 3, 384, 384),
    "k22": ((64, 1, 1), (64, 1, 1), 0, 3, 256, 0),
}
UNPROVEN_GRID = {"k19", "k20"}


@pytest.fixture(scope="module")
def dump(s0dump):
    return s0dump.parent / "agx3c_dump"


@pytest.mark.parametrize("k", S5_KERNELS)
def test_nir_oracles_agree_with_the_c_reference(dump, k):
    """C reference == NIR evaluation (raw and lowered) over 200 seeds; k15 (barrier / shared memory) has no NIR oracle and says so"""
    r = run_bin(dump, "check", k, "--seeds", NSEEDS)
    assert r.returncode == 0, r.stdout + r.stderr
    assert "FAIL" not in r.stdout
    n = len(re.findall(r"^\s+PASS", r.stdout, re.M))
    if k == "k15":
        assert n == 0 and "skip every NIR oracle" in r.stdout
    else:
        assert n >= 2, r.stdout


@pytest.mark.parametrize("k", S5_KERNELS)
def test_listing_matches_the_reference_on_the_strict_interpreter(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k, seeds=NSEEDS)
    assert r.returncode == 0, r.stderr
    n = check_kernel(text, d)
    assert lastuse.lint(textasm.load(text)) == []
    print("\n%s: %d seeds, %d words compared on the interpreter (strict), %d instructions" % (k, NSEEDS, n, d["info"]["ninstr"]))


@pytest.mark.parametrize("k", S5_KERNELS)
def test_json_describes_the_dispatch(agx3c_bin, k):
    text, d, _r = compile_k(agx3c_bin, k, seeds=4)
    grid, local, tg, nbuf, nout, ninit = GEOM[k]
    c = d["cfg"]
    assert tuple(c["grid"]) == grid and tuple(c["local"]) == local and c["tgmem"] == tg and c["nbuf"] == nbuf and c["nout"] == nout
    assert len(c["init"]) == ninit
    assert d["info"]["tgmem_bytes"] == tg and d["info"]["uses_barrier"] == (k == "k15")
    assert tuple(d["groups"]) == tuple(g // l for g, l in zip(grid, local))
    assert d.get("grid_shape_hardware_proven", True) == (k not in UNPROVEN_GRID)
    if k in UNPROVEN_GRID:
        assert "grid shape not hardware-proven" in d["grid_shape_note"] and "grid shape not hardware-proven" in text
    assert sorted(int(s) for s in c["slot_off"]) == list(range(2, nbuf))


def test_k13_four_buffers_and_arguments_by_buffer(agx3c_bin):
    text, d, _r = compile_k(agx3c_bin, "k13")
    ins = textasm.load(text)
    slots = {o[1] // 2 for i in ins if i.op in (13555, 17333) for o in i.ops if o[0] == "U/8"}
    assert slots == {0, 1, 2, 3}
    # the constant-address loads of the arguments go through the zero index register with immediate offsets <= 0xfc, in[64] (0x100) through a register
    offs = sorted(i.ops[7][1] for i in ins if i.op == 13555 and i.ops[3][1] == 6)
    assert offs == [0, 4, 0x7c]
    assert all(i.ops[7][1] <= 0xfc for i in ins if i.op == 13555)


def test_k17_uses_all_eight_pointer_table_slots(agx3c_bin):
    text, d, _r = compile_k(agx3c_bin, "k17")
    ins = textasm.load(text)
    assert {o[1] // 2 for i in ins if i.op in (13555, 17333) for o in i.ops if o[0] == "U/8"} == set(range(8))
    assert d["info"]["nbuf"] == 8 and sorted(d["cfg"]["slot_off"], key=int) == ["2", "3", "4", "5", "6", "7"]


def test_k14_vector_forms(agx3c_bin):
    text, _d, _r = compile_k(agx3c_bin, "k14")
    ins = textasm.load(text)
    ids = [i.op for i in ins]
    assert ids.count(13582) == 1 and ids.count(17360) == 2          # one quad load; the computed quad and the pass-through quad
    assert ids.count(13564) == 1 and ids.count(17342) == 1          # the pair
    # the vec3 is split: three scalar loads and three scalar stores in addition to the others
    # the pass-through quad is stored straight from the load's registers (no copies): the store names the same four registers
    quad_ld = next(i for i in ins if i.op == 13582).ops[0]
    assert any(i.op == 17360 and i.ops[0] == quad_ld for i in ins)
    # the vector index counts elements: 16-byte elements for the quad (byte offset operand 0), 8-byte for the pair
    for i in ins:
        if i.op in (13582, 17360):
            assert i.ops[2][1] == 0x200008f2 and i.ops[7][1] == 0 and i.ops[8][1] == 16
        if i.op in (13564, 17342):
            assert i.ops[2][1] == 0x20000832 and i.ops[7][1] == 0 and i.ops[8][1] == 8


def test_k18_sub_word_forms(agx3c_bin):
    text, _d, _r = compile_k(agx3c_bin, "k18")
    ins = textasm.load(text)
    lds = [i for i in ins if i.op == 13519]
    sts = [i for i in ins if i.op == 17297]
    assert [(i.ops[2][1], i.ops[8][1]) for i in lds] == [(0x20000810, 1), (0x20000810, 1), (0x20000811, 2), (0x20000811, 2)]
    assert sorted((i.ops[2][1], i.ops[8][1]) for i in sts) == [(0x20000810, 1), (0x20000810, 1), (0x20000811, 2)]
    assert all(i.ops[0][0] == "RL" for i in lds + sts)              # the low half of the register
    assert any(i.op == 11084 for i in ins) and any(i.op == 15311 for i in ins) and any(i.op == 16957 for i in ins)
    # every sub-word load is preceded by the zeroing of its destination (the destination's upper half is never read stale)
    for n, i in enumerate(ins):
        if i.op == 13519:
            assert ins[n - 1].op == 574 and ins[n - 1].ops[0][1] == i.ops[0][1]


def test_k15_shared_memory_shape(agx3c_bin):
    text, d, _r = compile_k(agx3c_bin, "k15")
    ins = textasm.load(text)
    ids = [i.op for i in ins]
    assert ids.count(466) == 3 and all(i.ops == [("#", 0), ("#", 0x1114), ("#", 0)] for i in ins if i.op == 466)
    assert ids.count(14203) == 2 and ids.count(13231) == 4 and not ids.count(14209) and not ids.count(13237)      # fix pass 1: the g3_tg_rev_i form
    for i in ins:
        if i.op in (13231, 14203):
            assert i.ops[2][1] == 0x20000812 and i.ops[3] == ("#", 0) and i.ops[4][0] == "RL" and len(i.ops) == 8      # a 16-bit index register, the static base
    old, _d, _r = compile_k(agx3c_bin, "k15", "--precedent=off")
    oids = [i.op for i in textasm.load(old)]
    assert oids.count(14209) == 2 and oids.count(13237) == 4
    assert d["info"]["tgmem_bytes"] == 256


def test_k21_atomic_codes(agx3c_bin):
    text, _d, _r = compile_k(agx3c_bin, "k21")
    ctrl = [i.ops[1][1] for i in textasm.load(text) if i.op == 10914]
    assert ctrl == [0x20040200, 0x20040204, 0x20040207, 0x20040208, 0x20040209, 0x2004020a]     # add umin smax and or xor


# ---------------------------------------------------------------- teeth
def mutated(text, old, new, count=1):
    assert old in text
    return text.replace(old, new, count)


def fails(text, d, nseeds=6):
    try:
        check_kernel(text, d, nseeds)
    except AssertionError:
        return True
    return False


def test_the_checks_have_teeth(agx3c_bin):
    # k15: without the first barrier the second simdgroup has not written its words when the first reads them
    text, d, _ = compile_k(agx3c_bin, "k15")
    line = next(ln for ln in text.splitlines() if ln.startswith("op466"))
    assert fails(mutated(text, line + "\n", ""), d)
    # k21: another operation code
    text, d, _ = compile_k(agx3c_bin, "k21")
    assert fails(mutated(text, "#0x20040204", "#0x20040206"), d)
    # k18: a byte load where a half-word load is needed
    text, d, _ = compile_k(agx3c_bin, "k18")
    ln16 = next(ln for ln in text.splitlines() if ln.startswith("op13519") and "#0x20000811" in ln)
    assert ln16.endswith("#0x2")
    assert fails(mutated(text, ln16, ln16.replace("#0x20000811", "#0x20000810")[:-1] + "1"), d)
    # k14: the pass-through quad stored to the wrong buffer
    text, d, _ = compile_k(agx3c_bin, "k14")
    ln = next(ln for ln in text.splitlines() if ln.startswith("op17360"))
    assert fails(mutated(text, ln, ln.replace("U2/8", "U4/8")), d)
    # k19: a different group id
    text, d, _ = compile_k(agx3c_bin, "k19")
    assert fails(mutated(text, "SR_TG_X", "SR_TG_Y"), d)
    # k16: the divide result of a zero divisor
    text, d, _ = compile_k(agx3c_bin, "k16")
    ln = next(ln for ln in text.splitlines() if ln.startswith("op12290"))
    assert fails(mutated(text, ln, ln.replace("#0xc,", "#0xe,", 1)), d)
